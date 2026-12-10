#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum mzt_ctx_action {
    CTX_NONE = 0,
    /* Table header */
    CTX_COL_TOGGLE,
    CTX_ART_MODE_SEPARATE,
    CTX_ART_MODE_INLINE,
    CTX_ART_FIT,
    CTX_COL_RESET,
    /* Artists sidebar */
    CTX_ARTIST_PLAY_ALL,
    CTX_ARTIST_ADD_QUEUE,
    CTX_ARTIST_RADIO,
    CTX_GROUP_BY,
    CTX_ARTIST_SHOW_COUNTS,
    CTX_ARTIST_RESET_LAYOUT,
    /* Albums / Explorer */
    CTX_ALBUM_PLAY,
    CTX_ALBUM_PLAY_NEXT,
    CTX_ALBUM_ADD_QUEUE,
    CTX_ALBUM_ADD_PLAYLIST,
    CTX_ALBUM_RADIO,
    CTX_ALBUM_SORT,
    CTX_ALBUM_SORT_DESC,
    CTX_ALBUM_CLEAR_RATING,
    /* Track rows */
    CTX_TRACK_PLAY,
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
    /* Queue rows / empty */
    CTX_Q_PLAY,
    CTX_Q_MOVE_TOP,
    CTX_Q_MOVE_BOTTOM,
    CTX_Q_REMOVE,
    CTX_Q_TOGGLE_AUTOPLAY,
    CTX_Q_UNDO,
    CTX_Q_REDO,
    CTX_Q_DEDUP,
    CTX_Q_CLEAR_PN,
    CTX_Q_CLEAR,
    CTX_Q_SAVE_AS,
    /* Playlists sidebar */
    CTX_PL_PLAY,
    CTX_PL_PLAY_NEXT,
    CTX_PL_ADD_QUEUE,
    CTX_PL_NEW,
    CTX_PL_RENAME,
    CTX_PL_DELETE,
    CTX_PL_RESTORE_SNAP,
    CTX_PL_REMOVE_SNAP,
    /* NavigationBar */
    CTX_NAV_CUSTOMIZE,
    CTX_NAV_HIDE,
    /* PlayerBar */
    CTX_PB_FIND_LIBRARY,
    CTX_PB_RATING_PREF,
    CTX_PB_PROPERTIES,
    CTX_STOP_AFTER_MIN,
    CTX_STOP_AFTER_SONGS,
    CTX_STOP_AFTER_CANCEL,
    /* Extensions catalogue items & hub/detail menus */
    CTX_EXT_PLAY,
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
    CTX_EXT_RATE_DETAIL,
    CTX_EXT_HUB_REFRESH,
    CTX_EXT_HUB_CUSTOMIZE_TABS,
    CTX_EXT_HUB_CUSTOMIZE_SHELVES,
    CTX_EXT_HUB_EXT_ACTION,
    CTX_EXT_HUB_MANAGE,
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
    }
    mzt_sync_text_input_mode(ui, win);
}

static bool commit_text_prompt_modal(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ui->active_modal != MZT_MODAL_TEXT_PROMPT) return false;
    const char *raw = p6_text_input_text(&ui->modal_text_input);
    const char *s = raw;
    while (*s == ' ' || *s == '\t') s++;
    size_t len = strlen(s);
    while (len > 0U && (s[len - 1U] == ' ' || s[len - 1U] == '\t')) len--;
    if (len == 0U) {
        mzt_ui_set_notice(ui, "Name cannot be empty");
        return true;
    }
    char *trimmed = (char *)malloc(len + 1U);
    if (trimmed == NULL) return false;
    memcpy(trimmed, s, len);
    trimmed[len] = '\0';

    mzt_prompt_action act = ui->prompt_action;
    int64_t pl_id = ui->prompt_target_pl_id;
    char pl_core[128];
    cat_copy(pl_core, sizeof(pl_core), ui->prompt_target_pl_core_id);

    switch (act) {
    case MZT_PROMPT_NEW_PLAYLIST:
        if (ipc != NULL) (void)mzt_ipc_playlist_create(ipc, trimmed, "");
        mzt_ui_set_notice(ui, "Playlist created");
        break;
    case MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS: {
        size_t pc = (size_t)(ui->modal_add_pl_path_count > 0 ? ui->modal_add_pl_path_count : 0);
        const char **ptrs = pc > 0U ? (const char **)malloc(pc * sizeof(*ptrs)) : NULL;
        if (ptrs != NULL) {
            for (size_t k = 0U; k < pc; ++k) ptrs[k] = ui->modal_add_pl_paths[k];
        }
        if (ipc != NULL) {
            (void)mzt_ipc_playlist_create_with_paths(ipc, trimmed, "", ptrs, ptrs != NULL ? pc : 0U);
        }
        free((void *)ptrs);
        mzt_ui_set_notice(ui, "Playlist created");
        break;
    }
    case MZT_PROMPT_RENAME_PLAYLIST:
        if (ipc != NULL) (void)mzt_ipc_playlist_rename(ipc, pl_id, pl_core, trimmed);
        mzt_ui_set_notice(ui, "Playlist renamed");
        break;
    case MZT_PROMPT_SAVE_QUEUE_AS:
        if (ipc != NULL) (void)mzt_ipc_snapshot_save_as(ipc, trimmed);
        mzt_ui_set_notice(ui, "Saved current queue");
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

static const char *resolve_row_path(const mzt_ui *ui, const mzt_ipc_state *st, int row) {
    if (ui == NULL || row < 0) return NULL;
    for (int s = 0; s < ui->vis_row_count; ++s) {
        if (ui->vis_rows[s].global_index == row && ui->vis_rows[s].path[0] != '\0') {
            return ui->vis_rows[s].path;
        }
    }
    if (ui->view == MZT_VIEW_LIBRARY) {
        if (row < ui->catalog.filtered_count) {
            int ci = ui->catalog.filtered_indices[row];
            if (ci >= 0 && ci < ui->catalog.track_count) return ui->catalog.tracks[ci].path;
        }
    } else if (ui->view == MZT_VIEW_QUEUE) {
        if (st != NULL && st->conn == MZT_CONN_CONNECTED) {
            const mzt_track *qt = mzt_ipc_queue_item_at(st, row);
            if (qt != NULL && qt->path[0] != '\0') return qt->path;
        } else if (row < ui->catalog.track_count) {
            return ui->catalog.tracks[row].path;
        }
    } else if (ui->view == MZT_VIEW_PLAYLISTS) {
        if (st != NULL && st->conn == MZT_CONN_CONNECTED) {
            if (ui->selected_is_snapshot) {
                if ((size_t)row < st->snapshot_track_count) return st->snapshot_tracks[row].path;
            } else if ((size_t)row < st->playlist_track_count) {
                return st->playlist_tracks[row].track.path;
            }
        } else if (row < ui->catalog.track_count) {
            return ui->catalog.tracks[row].path;
        }
    } else if (ui->view == MZT_VIEW_SEARCH) {
        if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->protocol_version >= 2) {
            if ((size_t)row < st->search_hit_count) return st->search_hits[row].track.path;
        } else if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->search_count > 0U) {
            if ((size_t)row < st->search_count) return st->search_items[row].path;
        } else if (row < ui->catalog.track_count) {
            return ui->catalog.tracks[row].path;
        }
    } else if (ui->view == MZT_VIEW_HISTORY) {
        if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->history_loaded) {
            if ((size_t)row < st->history_count) return st->history_rows[row].track.path;
        } else if (row < ui->catalog.track_count) {
            return ui->catalog.tracks[row].path;
        }
    } else if (ui->view == MZT_VIEW_FILES) {
        if (row < ui->files_entry_count && !ui->files_entries[row].is_dir) {
            return ui->files_entries[row].full_path;
        }
    }
    return NULL;
}

static size_t collect_selected_paths(const mzt_ui *ui, const mzt_ipc_state *st,
                                     const char *fallback_path, const char ***out_paths) {
    *out_paths = NULL;
    if (ui == NULL) return 0U;
    size_t cap = (size_t)(ui->selected_row_count > 0 ? ui->selected_row_count : 1);
    const char **arr = (const char **)malloc(cap * sizeof(*arr));
    if (arr == NULL) return 0U;
    size_t n = 0U;
    if (ui->selected_row_count > 0) {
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

static bool remove_selected_queue_rows(mzt_ui *ui, mzt_ipc *ipc,
                                       const char *fallback_occ, int fallback_row) {
    if (ui == NULL || ipc == NULL) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int cnt = ui->selected_row_count;
    if (cnt <= 0) {
        if ((fallback_occ != NULL && fallback_occ[0] != '\0') || fallback_row >= 0) {
            bool ok = mzt_ipc_queue_remove(ipc, fallback_occ, fallback_row);
            mzt_sel_clear(ui);
            return ok;
        }
        return false;
    }
    const char **occs = (const char **)calloc((size_t)cnt, sizeof(*occs));
    int *rows = (int *)calloc((size_t)cnt, sizeof(*rows));
    if (occs == NULL || rows == NULL) {
        free((void *)occs);
        free(rows);
        return false;
    }
    size_t n = 0U;
    for (int i = 0; i < cnt; ++i) {
        int r = ui->selected_rows[i];
        if (r < 0) continue;
        const char *occ = NULL;
        for (int s = 0; s < ui->vis_row_count; ++s) {
            if (ui->vis_rows[s].global_index == r && ui->vis_rows[s].occurrence_id[0] != '\0') {
                occ = ui->vis_rows[s].occurrence_id;
                break;
            }
        }
        if (occ == NULL && st != NULL) {
            const mzt_track *qt = mzt_ipc_queue_item_at(st, r);
            if (qt != NULL && qt->occurrence_id[0] != '\0') occ = qt->occurrence_id;
        }
        occs[n] = occ;
        rows[n] = r;
        n++;
    }
    bool ok = (n > 0U) && mzt_ipc_queue_remove_many(ipc, occs, rows, n);
    free((void *)occs);
    free(rows);
    if (ok) {
        mzt_sel_clear(ui);
        mzt_ui_set_notice(ui, n > 1U ? "Removed selected tracks from queue" : "Removed track from queue");
    }
    return ok;
}

static bool remove_selected_playlist_rows(mzt_ui *ui, mzt_ipc *ipc, int fallback_row) {
    if (ui == NULL || ipc == NULL || ui->selected_is_snapshot) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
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
        if (r < 0 || (size_t)r >= st->playlist_track_count) continue;
        iids[n] = st->playlist_tracks[r].item_id;
        occs[n] = st->playlist_tracks[r].occurrence_id;
        n++;
    }
    bool ok = (n > 0U) && mzt_ipc_playlist_remove_items(ipc, pl->id, pl->core_id, iids, occs, n);
    free(iids);
    free((void *)occs);
    if (ok) {
        mzt_sel_clear(ui);
        mzt_ui_set_notice(ui, n > 1U ? "Removed selected tracks from playlist" : "Removed track from playlist");
    }
    return ok;
}

static bool commit_playlist_row_reorder(mzt_ui *ui, mzt_ipc *ipc, int src_row, int dst_row) {
    if (ui == NULL || ipc == NULL || ui->selected_is_snapshot) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st == NULL || ui->selected_playlist < 0 || (size_t)ui->selected_playlist >= st->playlist_count) {
        return false;
    }
    size_t total = st->playlist_track_count;
    if (total < 2U || src_row < 0 || (size_t)src_row >= total) return false;
    if (dst_row < 0) dst_row = 0;
    if ((size_t)dst_row > total) dst_row = (int)total;
    if (dst_row == src_row || dst_row == src_row + 1) return false;

    int64_t *iids = (int64_t *)calloc(total, sizeof(*iids));
    const char **occs = (const char **)calloc(total, sizeof(*occs));
    if (iids == NULL || occs == NULL) {
        free(iids);
        free((void *)occs);
        return false;
    }
    size_t w = 0U;
    for (size_t i = 0U; i < total; ++i) {
        if (i == (size_t)dst_row) {
            iids[w] = st->playlist_tracks[src_row].item_id;
            occs[w] = st->playlist_tracks[src_row].occurrence_id;
            w++;
        }
        if (i == (size_t)src_row) continue;
        iids[w] = st->playlist_tracks[i].item_id;
        occs[w] = st->playlist_tracks[i].occurrence_id;
        w++;
    }
    if ((size_t)dst_row == total && w < total) {
        iids[w] = st->playlist_tracks[src_row].item_id;
        occs[w] = st->playlist_tracks[src_row].occurrence_id;
        w++;
    }
    const mzt_playlist_info *pl = &st->playlists[ui->selected_playlist];
    bool ok = (w == total) && mzt_ipc_playlist_reorder_items(ipc, pl->id, pl->core_id, iids, occs, w);
    free(iids);
    free((void *)occs);
    if (ok) {
        int new_pos = (dst_row > src_row) ? (dst_row - 1) : dst_row;
        mzt_sel_set_single(ui, new_pos);
        mzt_ui_set_notice(ui, "Reordered playlist track");
    }
    return ok;
}

static void table_ensure_row_visible(mzt_ui *ui, mzt_ipc *ipc, int row) {
    if (ui == NULL || row < 0) return;
    int rh = (ui->view == MZT_VIEW_SEARCH) ? mzt_ui_current_search_card_height(ui) : mzt_ui_current_row_height(ui);
    if (rh < 16) rh = 16;
    double *scroll_ref = (ui->view == MZT_VIEW_QUEUE) ? &ui->queue_scroll_y
                       : (ui->view == MZT_VIEW_SEARCH ? &ui->search_scroll_y : &ui->library_scroll_y);
    double vp_h = ui->last_list_viewport_h > 40.0f ? (double)ui->last_list_viewport_h : 400.0;
    double top = (double)row * (double)rh;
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
            return mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                         st->playlists[ui->selected_playlist].core_id, row);
        }
    }
    if (ui->view == MZT_VIEW_FILES && row < ui->files_entry_count) {
        if (ui->files_entries[row].is_dir) {
            cat_copy(ui->files_current_path, sizeof(ui->files_current_path), ui->files_entries[row].full_path);
            mzt_sel_clear(ui);
            return true;
        }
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

static void find_current_track_in_library(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL) return;
    ui->view = MZT_VIEW_LIBRARY;
    if (st != NULL && (st->current_artist[0] != '\0' || st->current_album[0] != '\0')) {
        if (st->current_artist[0] != '\0') {
            cat_copy(ui->selected_facet, sizeof(ui->selected_facet), st->current_artist);
        }
        if (st->current_album[0] != '\0') {
            cat_copy(ui->selected_album, sizeof(ui->selected_album), st->current_album);
            ui->selected_album_key[0] = '\0';
        }
        return;
    }
    const mzt_cat_track *act = mzt_resolve_active_track(ui, st);
    if (act != NULL) {
        cat_copy(ui->selected_facet, sizeof(ui->selected_facet), act->artist);
        cat_copy(ui->selected_album, sizeof(ui->selected_album), act->album);
        ui->selected_album_key[0] = '\0';
    }
}

static void lookup_track_flags(const mzt_ipc_state *st, const char *path,
                               bool *out_never_radio, bool *out_no_learn) {
    if (out_never_radio != NULL) *out_never_radio = false;
    if (out_no_learn != NULL) *out_no_learn = false;
    if (st == NULL || path == NULL || path[0] == '\0') return;
    if (st->track_details.loaded && strcmp(st->track_details.path, path) == 0) {
        if (out_never_radio != NULL) *out_never_radio = st->track_details.never_radio;
        if (out_no_learn != NULL) *out_no_learn = st->track_details.no_learn;
        return;
    }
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
        ui->library_scroll_y += delta_px;
        if (ui->library_scroll_y < 0.0) ui->library_scroll_y = 0.0;
        if (ui->library_scroll_y > ui->last_list_max_scroll) ui->library_scroll_y = ui->last_list_max_scroll;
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
    if (focus) {
        mzt_blur_all_text_inputs(ui);
        p6_text_input_set_focused(&ui->ext_search_input, true, (uint64_t)mzt_now_ms());
    } else {
        p6_text_input_set_focused(&ui->ext_search_input, false, 0ULL);
    }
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

    ui->view = MZT_VIEW_EXTENSIONS;
    ui->ext_subtab = resolved_idx;
    cat_copy(ui->ext_active_dest, sizeof(ui->ext_active_dest), resolved_dest);
    ui->ext_scroll_y = 0.0;
    mzt_smooth_cancel(&ui->ext_smooth);
    mzt_ext_sel_clear(ui);
    ui->ext_sort_col = MZT_CK_TRACK;
    ui->ext_sort_desc = false;
    ui->ext_auto_paginated_cursor[0] = '\0';
    mzt_ext_nav_clear(ui);

    if (ipc != NULL && st != NULL && st->conn == MZT_CONN_CONNECTED && target_ext != NULL) {
        if (!st->ext_route_open || strcmp(st->ext_active_id, target_ext->id) != 0) {
            cat_copy(ui->live_ext_opened_id, sizeof(ui->live_ext_opened_id), target_ext->id);
            cat_copy(ui->live_ext_dest_sent, sizeof(ui->live_ext_dest_sent), resolved_dest);
            (void)mzt_ipc_ext_catalogue_open(ipc, target_ext->id, resolved_dest);
            (void)mzt_ipc_ext_accounts_list(ipc, target_ext->id);
        } else {
            cat_copy(ui->live_ext_dest_sent, sizeof(ui->live_ext_dest_sent), resolved_dest);
            (void)mzt_ipc_ext_catalogue_browse(ipc, resolved_dest, NULL);
        }
    }
}

static void ext_open_item_detail(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                 const mzt_ext_item *it) {
    if (ui == NULL || it == NULL) return;
    bool already_same_root = (st != NULL && st->ext_in_detail && st->ext_has_detail_root &&
                              it->key[0] != '\0' &&
                              strcmp(st->ext_detail_root.key, it->key) == 0 &&
                              strcmp(st->ext_detail_root.item_type, it->item_type) == 0 &&
                              strcmp(st->ext_detail_root.service, it->service) == 0);
    if (!already_same_root) {
        mzt_ext_nav_entry nav;
        memset(&nav, 0, sizeof(nav));
        nav.is_detail = true;
        cat_copy(nav.extension_id, sizeof(nav.extension_id),
                 (st != NULL && st->ext_active_id[0] != '\0') ? st->ext_active_id : ui->live_ext_opened_id);
        cat_copy(nav.destination, sizeof(nav.destination),
                 ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest : (st != NULL ? st->ext_destination : "home"));
        cat_copy(nav.service, sizeof(nav.service), it->service);
        cat_copy(nav.item_type, sizeof(nav.item_type), it->item_type);
        cat_copy(nav.key, sizeof(nav.key), it->key);
        cat_copy(nav.kind, sizeof(nav.kind), it->kind);
        cat_copy(nav.title, sizeof(nav.title), it->title[0] != '\0' ? it->title : "Details");
        (void)mzt_ext_nav_push(ui, &nav);
    }
    ui->ext_scroll_y = 0.0;
    mzt_smooth_cancel(&ui->ext_smooth);
    mzt_ext_sel_clear(ui);
    ui->ext_sort_col = MZT_CK_TRACK;
    ui->ext_sort_desc = false;
    ui->ext_auto_paginated_cursor[0] = '\0';
    if (ipc != NULL && st != NULL && st->ext_route_open && it->key[0] != '\0') {
        (void)mzt_ipc_ext_catalogue_detail(ipc, it->service, it->item_type, it->key, it->kind);
    }
}

static void ext_navigate_back(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st) {
    if (ui == NULL) return;
    if (ui->ext_nav_count > 1) {
        (void)mzt_ext_nav_pop(ui, NULL);
        const mzt_ext_nav_entry *top = &ui->ext_nav_stack[ui->ext_nav_count - 1];
        ui->ext_scroll_y = 0.0;
        mzt_smooth_cancel(&ui->ext_smooth);
        mzt_ext_sel_clear(ui);
        ui->ext_sort_col = MZT_CK_TRACK;
        ui->ext_sort_desc = false;
        ui->ext_auto_paginated_cursor[0] = '\0';
        if (ipc != NULL && st != NULL && st->ext_route_open && top->key[0] != '\0') {
            (void)mzt_ipc_ext_catalogue_detail(ipc, top->service, top->item_type, top->key, top->kind);
        }
        return;
    }
    if (ui->ext_nav_count == 1 || (st != NULL && st->ext_in_detail)) {
        mzt_ext_nav_clear(ui);
        ui->ext_scroll_y = 0.0;
        mzt_smooth_cancel(&ui->ext_smooth);
        mzt_ext_sel_clear(ui);
        ui->ext_sort_col = MZT_CK_TRACK;
        ui->ext_sort_desc = false;
        ui->ext_auto_paginated_cursor[0] = '\0';
        if (ipc != NULL && st != NULL && st->ext_route_open) {
            if (st->ext_search_active_query[0] != '\0') {
                (void)mzt_ipc_ext_catalogue_search(ipc, st->ext_search_active_query, NULL);
            } else {
                const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest
                                : (st->ext_destination[0] != '\0' ? st->ext_destination : "home");
                (void)mzt_ipc_ext_catalogue_browse(ipc, dst, NULL);
            }
        }
        return;
    }
    ui->view = MZT_VIEW_LIBRARY;
}

static void ext_paginate_cursor(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, const char *cursor) {
    if (ui == NULL || ipc == NULL || st == NULL || !st->ext_route_open) return;
    const char *cur = (cursor != NULL && cursor[0] != '\0') ? cursor : st->ext_next_cursor;
    if (cur == NULL || cur[0] == '\0') return;
    if (st->ext_in_detail) {
        if (ui->ext_nav_count > 0) {
            const mzt_ext_nav_entry *top = &ui->ext_nav_stack[ui->ext_nav_count - 1];
            (void)mzt_ipc_ext_catalogue_detail_ex(ipc, top->service, top->item_type, top->key,
                                                  top->kind, cur);
        } else if (st->ext_detail_root.key[0] != '\0') {
            (void)mzt_ipc_ext_catalogue_detail_ex(ipc, st->ext_detail_root.service,
                                                  st->ext_detail_root.item_type,
                                                  st->ext_detail_root.key,
                                                  st->ext_detail_root.kind, cur);
        }
    } else if (st->ext_search_active_query[0] != '\0') {
        (void)mzt_ipc_ext_catalogue_search(ipc, st->ext_search_active_query, cur);
    } else {
        const char *dst = st->ext_destination[0] != '\0' ? st->ext_destination : "home";
        (void)mzt_ipc_ext_catalogue_browse(ipc, dst, cur);
    }
}

static bool ext_play_loaded_tracks_from(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                        int clicked_item_idx) {
    if (ui == NULL || ipc == NULL || st == NULL || !st->ext_route_open || st->ext_item_count == 0U) {
        return false;
    }
    int *rows = (int *)malloc(st->ext_item_count * sizeof(*rows));
    if (rows == NULL) return false;
    size_t count = 0U;
    int start_idx = 0;
    bool found_start = false;
    if (ui->ext_vis_order_count > 0 && st->ext_in_detail && !st->ext_detail_has_shelves) {
        for (int i = 0; i < ui->ext_vis_order_count; ++i) {
            int ri = ui->ext_vis_order[i];
            if (ri < 0 || (size_t)ri >= st->ext_item_count) continue;
            if (!st->ext_items[ri].playable) continue;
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
            if (!st->ext_items[i].playable) continue;
            if ((int)i == clicked_item_idx) {
                start_idx = (int)count;
                found_start = true;
            }
            rows[count++] = st->ext_items[i].row_index >= 0 ? st->ext_items[i].row_index : (int)i;
        }
    }
    if (!found_start) start_idx = 0;
    bool ok = false;
    if (count > 0U) {
        ok = mzt_ipc_ext_catalogue_direct_action_rows(ipc, "play_now", rows, count,
                                                      st->ext_in_detail, start_idx, true);
    }
    free(rows);
    return ok;
}

static void ext_trigger_quick_play(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, int item_idx) {
    if (ui == NULL) return;
    if (st == NULL || item_idx < 0 || (size_t)item_idx >= st->ext_item_count) {
        mzt_ui_set_notice(ui, "Playing item");
        return;
    }
    const mzt_ext_item *it = &st->ext_items[item_idx];
    if (it->playable) {
        if (ipc != NULL && st->ext_route_open) {
            if ((st->ext_in_detail && !st->ext_detail_has_shelves) ||
                (!st->ext_in_detail && strcmp(st->ext_destination, "liked") == 0)) {
                if (ext_play_loaded_tracks_from(ui, ipc, st, item_idx)) {
                    mzt_ui_set_notice(ui, "Playing item");
                    return;
                }
            }
            (void)mzt_ipc_ext_catalogue_direct_action_item(ipc, "play_now", it, st->ext_in_detail);
        }
        mzt_ui_set_notice(ui, "Playing item");
        return;
    }
    if (mzt_ext_item_is_playable_collection(it)) {
        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
        if (aext == NULL || mzt_ext_has_catalogue_action(aext, "play-collection")) {
            if (ipc != NULL && st->ext_route_open) {
                (void)mzt_ipc_ext_catalogue_direct_action_item(ipc, "play-collection", it, st->ext_in_detail);
            }
            mzt_ui_set_notice(ui, "Playing collection");
        }
    }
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
            (void)p6_text_input_set_text(&ui->ext_search_input, act->target);
            mzt_ext_nav_clear(ui);
            ui->ext_scroll_y = 0.0;
            mzt_smooth_cancel(&ui->ext_smooth);
            mzt_ext_sel_clear(ui);
            if (ipc != NULL && st != NULL && st->ext_route_open) {
                (void)mzt_ipc_ext_catalogue_search(ipc, act->target, NULL);
            }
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
    mzt_sync_text_input_mode(ui, win);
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

static void apply_settings_side_effects(mzt_ui *ui, mzt_ipc *ipc,
                                        uint32_t old_rep, uint32_t old_shuf,
                                        double old_vol, double old_slice, bool old_follow) {
    if (ui->repeat_select.selected_index != old_rep && ui->repeat_select.selected_index < 3U) {
        const char *mode = MZT_REPEAT_MODES[ui->repeat_select.selected_index];
        snprintf(ui->last_synced_repeat, sizeof(ui->last_synced_repeat), "%s", mode);
        if (ipc != NULL) mzt_ipc_repeat(ipc, mode);
        snprintf(ui->settings_status, sizeof(ui->settings_status), "Repeat mode set to %s.",
                 MZT_REPEAT_OPTIONS[ui->repeat_select.selected_index].label);
    }
    if (ui->shuffle_select.selected_index != old_shuf && ui->shuffle_select.selected_index < 4U) {
        const char *mode = MZT_SHUFFLE_MODES[ui->shuffle_select.selected_index];
        snprintf(ui->last_synced_shuffle, sizeof(ui->last_synced_shuffle), "%s", mode);
        if (ipc != NULL) mzt_ipc_shuffle(ipc, mode);
        snprintf(ui->settings_status, sizeof(ui->settings_status), "Shuffle mode set to %s.",
                 MZT_SHUFFLE_OPTIONS[ui->shuffle_select.selected_index].label);
    }
    if (fabs(ui->volume_numeric.value - old_vol) > 0.01) {
        ui->last_synced_volume = ui->volume_numeric.value;
        if (ipc != NULL) mzt_ipc_volume(ipc, ui->volume_numeric.value);
        snprintf(ui->settings_status, sizeof(ui->settings_status), "Volume set to %.0f%%.", ui->volume_numeric.value);
    }
    if (fabs(ui->slice_numeric.value - old_slice) > 0.01) {
        int lim = (int)llround(ui->slice_numeric.value);
        if (ipc != NULL) mzt_ipc_fetch_queue(ipc, 0, lim, false);
        snprintf(ui->settings_status, sizeof(ui->settings_status), "Queue slice size set to %d rows.", lim);
    }
    if (ui->follow_toggle.checked != old_follow) {
        snprintf(ui->settings_status, sizeof(ui->settings_status),
                 "Follow Playing Track %s.", ui->follow_toggle.checked ? "enabled" : "disabled");
    }
}

/* ==================== Wheel & All 10 Ctrl+Scroll Zoom Handlers ==================== */

bool mzt_ui_handle_wheel(mzt_ui *ui, float mx, float my, float wheel_y,
                         bool ctrl, bool is_precise, mzt_ipc *ipc) {
    if (ui == NULL || fabsf(wheel_y) < 1e-4f) return false;
    ui->mouse_x = mx;
    ui->mouse_y = my;

    double step_px = is_precise ? (-(double)wheel_y * 32.0) : (-(double)wheel_y * MZT_SCROLL_WHEEL_STEP_PX);
    if (ui->active_sheet == MZT_SHEET_AUTH) {
        if (ctrl || !ui->has_sheet_gframe) return false;
        double now_sh = mzt_now_ms();
        gishur_box sb = {0};
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_LIST_VP, &sb) && mzt_point_in_box(mx, my, &sb)) {
            (void)mzt_smooth_apply_wheel(&ui->ext_mgr_list_smooth, &ui->ext_mgr_list_scroll_y,
                                         step_px, is_precise, ui->ext_mgr_list_max_scroll, now_sh);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_DETAIL_VP, &sb) && mzt_point_in_box(mx, my, &sb)) {
            (void)mzt_smooth_apply_wheel(&ui->ext_mgr_detail_smooth, &ui->ext_mgr_detail_scroll_y,
                                         step_px, is_precise, ui->ext_mgr_detail_max_scroll, now_sh);
            return true;
        }
        return false;
    }
    if (ui->active_sheet != MZT_SHEET_NONE) return false;
    if (ui->dlg.active != MZT_DLG_NONE) {
        return mzt_dialogs_handle_wheel(ui, mx, my, wheel_y, is_precise);
    }
    if (ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST &&
        mzt_point_in_popup(mx, my, &ui->popup_add_pl_list_rect)) {
        ui->add_pl_scroll_y += step_px;
        if (ui->add_pl_scroll_y < 0.0) ui->add_pl_scroll_y = 0.0;
        if (ui->add_pl_scroll_y > ui->add_pl_max_scroll) ui->add_pl_scroll_y = ui->add_pl_max_scroll;
        return true;
    }
    if ((ui->active_modal == MZT_MODAL_QUEUE_DIFF || ui->diff_modal_open) &&
        mzt_point_in_popup(mx, my, &ui->popup_diff_list_rect)) {
        ui->diff_modal_scroll_y += step_px;
        if (ui->diff_modal_scroll_y < 0.0) ui->diff_modal_scroll_y = 0.0;
        if (ui->diff_modal_scroll_y > ui->diff_modal_max_scroll) ui->diff_modal_scroll_y = ui->diff_modal_max_scroll;
        return true;
    }
    if (ui->files_root_dropdown_open &&
        mzt_point_in_popup(mx, my, &ui->popup_files_root_rect)) {
        ui->files_root_scroll_y += step_px;
        if (ui->files_root_scroll_y < 0.0) ui->files_root_scroll_y = 0.0;
        if (ui->files_root_scroll_y > ui->files_root_max_scroll) ui->files_root_scroll_y = ui->files_root_max_scroll;
        return true;
    }
    if (ui->active_modal != MZT_MODAL_NONE || ui->diff_modal_open) return false;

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

    /* Non-Ctrl wheel: exact Qt SmoothScroller glide or precision touchpad bypass. */
    double now = mzt_now_ms();
    double delta_px = is_precise
        ? (-(double)wheel_y * 32.0)
        : (-(double)wheel_y * MZT_SCROLL_WHEEL_STEP_PX);
    gishur_box b = {0};

    if (ui->view == MZT_VIEW_LIBRARY && ui->has_gframe &&
        mzt_find_box(&ui->last_gframe, ID_ARTIST_SIDEBAR, &b) && mzt_point_in_box(mx, my, &b)) {
        (void)mzt_smooth_apply_wheel(&ui->facet_smooth, &ui->facet_scroll_y, delta_px, is_precise,
                                     ui->last_facet_max_scroll, now);
        return true;
    }
    if (ui->view == MZT_VIEW_LIBRARY && ui->has_gframe &&
        mzt_find_box(&ui->last_gframe, ID_ALBUM_PANE, &b) && mzt_point_in_box(mx, my, &b)) {
        (void)mzt_smooth_apply_wheel(&ui->album_smooth, &ui->album_scroll_y, delta_px, is_precise,
                                     ui->last_album_max_scroll, now);
        return true;
    }
    if (ui->view == MZT_VIEW_PLAYLISTS && ui->has_gframe &&
        mzt_find_box(&ui->last_gframe, ID_SEC_SIDEBAR, &b) && mzt_point_in_box(mx, my, &b)) {
        (void)mzt_smooth_apply_wheel(&ui->pl_sb_smooth, &ui->playlist_sidebar_scroll_y, delta_px, is_precise,
                                     ui->last_playlist_sidebar_max_scroll, now);
        return true;
    }
    if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_RS_QUEUE_PANE, &b) &&
        mzt_point_in_box(mx, my, &b)) {
        (void)mzt_smooth_apply_wheel(&ui->rs_queue_smooth, &ui->rs_queue_scroll_y, delta_px, is_precise,
                                     ui->last_rs_queue_max_scroll, now);
        return true;
    }

    if (ui->view == MZT_VIEW_EXTENSIONS) {
        (void)mzt_smooth_apply_wheel(&ui->ext_smooth, &ui->ext_scroll_y, delta_px, is_precise,
                                     ui->last_ext_max_scroll, now);
        return true;
    }

    double *list_ref = (ui->view == MZT_VIEW_QUEUE) ? &ui->queue_scroll_y
                     : (ui->view == MZT_VIEW_SEARCH ? &ui->search_scroll_y : &ui->library_scroll_y);
    (void)mzt_smooth_apply_wheel(&ui->list_smooth, list_ref, delta_px, is_precise,
                                 ui->last_list_max_scroll, now);
    if (ui->view == MZT_VIEW_QUEUE) {
        maybe_fetch_queue_slice(ui, ipc);
    }
    return true;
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
    mzt_ctx_menu_add_header(ui, "Visible columns");
    static const struct {
        mzt_col_kind kind;
        const char *label;
    } col_defs[9] = {
        {MZT_CK_TRACK,    "Track"},
        {MZT_CK_COVER,    "Art"},
        {MZT_CK_TITLE,    "Title"},
        {MZT_CK_ALBUM,    "Album"},
        {MZT_CK_ARTIST,   "Artist"},
        {MZT_CK_DURATION, "Duration"},
        {MZT_CK_YEAR,     "Year"},
        {MZT_CK_DATE,     "Date"},
        {MZT_CK_RATING,   "Rating"},
    };
    for (int i = 0; i < 9; ++i) {
        int ti = mzt_col_table_find_kind(&ui->layout.track_cols, col_defs[i].kind);
        bool vis = (ti >= 0) ? ui->layout.track_cols.cols[ti].visible : true;
        mzt_ctx_menu_add_check(ui, col_defs[i].label, vis, CTX_COL_TOGGLE, (int)col_defs[i].kind, NULL);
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
    mzt_ctx_menu_add_item(ui, "Reset table layout to defaults", NULL, CTX_COL_RESET, 0, NULL);
}

static void open_artist_ctx_menu(mzt_ui *ui, float mx, float my, const char *artist_label) {
    mzt_ctx_menu_begin(ui, mx, my);
    if (artist_label != NULL && artist_label[0] != '\0') {
        cat_copy(ui->ctx_menu.target_artist, sizeof(ui->ctx_menu.target_artist), artist_label);
        mzt_ctx_menu_add_item(ui, "Play all by artist", NULL, CTX_ARTIST_PLAY_ALL, 0, artist_label);
        mzt_ctx_menu_add_item(ui, "Add all to queue", NULL, CTX_ARTIST_ADD_QUEUE, 0, artist_label);
        mzt_ctx_menu_add_item(ui, "Start Artist Radio", NULL, CTX_ARTIST_RADIO, 0, artist_label);
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_header(ui, "Group by");
    static const struct { const char *mode; const char *label; } grp[6] = {
        {"album_artist",          "Album Artist"},
        {"album_artist_combined", "Album Artist (Combined)"},
        {"track_artist",          "Track Artist"},
        {"genre",                 "Genre"},
        {"year",                  "Year"},
        {"composer",              "Composer"},
    };
    for (int i = 0; i < 6; ++i) {
        bool chk = strcmp(ui->layout.artists_group_by, grp[i].mode) == 0;
        mzt_ctx_menu_add_check(ui, grp[i].label, chk, CTX_GROUP_BY, 0, grp[i].mode);
    }
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_check(ui, "Show album count", ui->layout.artists_show_counts, CTX_ARTIST_SHOW_COUNTS, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Reset sidebar layout", NULL, CTX_ARTIST_RESET_LAYOUT, 0, NULL);
}

static void open_album_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_cat_album *al) {
    mzt_ctx_menu_begin(ui, mx, my);
    if (al != NULL) {
        cat_copy(ui->ctx_menu.target_artist, sizeof(ui->ctx_menu.target_artist), al->artist);
        cat_copy(ui->ctx_menu.target_album, sizeof(ui->ctx_menu.target_album), al->album);
        cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), al->sample_path);
        mzt_ctx_menu_add_item(ui, "Play Album", NULL, CTX_ALBUM_PLAY, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Play Next", NULL, CTX_ALBUM_PLAY_NEXT, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Add to Queue", NULL, CTX_ALBUM_ADD_QUEUE, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Add to Playlist...", NULL, CTX_ALBUM_ADD_PLAYLIST, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Start Radio from Album", NULL, CTX_ALBUM_RADIO, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_header(ui, "Sort by");
    static const struct { const char *key; const char *label; } srts[5] = {
        {"title",       "Title"},
        {"year",        "Year"},
        {"artist",      "Artist"},
        {"rating",      "Rating"},
        {"track_count", "Track Count"},
    };
    for (int i = 0; i < 5; ++i) {
        bool chk = strcmp(ui->layout.albums_sort, srts[i].key) == 0;
        mzt_ctx_menu_add_check(ui, srts[i].label, chk, CTX_ALBUM_SORT, 0, srts[i].key);
    }
    mzt_ctx_menu_add_check(ui, "Descending", ui->layout.albums_sort_desc, CTX_ALBUM_SORT_DESC, 0, NULL);
    if (al != NULL) {
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Clear album rating override", NULL, CTX_ALBUM_CLEAR_RATING, 0, NULL);
    }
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
    mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_TRACK_PLAY, 0, NULL);
    mzt_ctx_menu_add_item(ui, lbl_pn, "N", CTX_TRACK_PLAY_NEXT, 0, NULL);
    mzt_ctx_menu_add_item(ui, lbl_aq, NULL, CTX_TRACK_ADD_QUEUE, 0, NULL);
    mzt_ctx_menu_add_item(ui, lbl_ap, NULL, CTX_TRACK_ADD_PLAYLIST, 0, NULL);
    if (ui->view == MZT_VIEW_PLAYLISTS && !ui->selected_is_snapshot) {
        mzt_ctx_menu_add_item(ui, sel_n > 1 ? "Remove selected from Playlist" : "Remove from Playlist",
                              "Del", CTX_TRACK_REMOVE_FROM_PL, 0, NULL);
    }
    mzt_ctx_menu_add_item(ui, "Start Radio", NULL, CTX_TRACK_RADIO, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_check(ui, "Never play on radio", cur_never_radio, CTX_TRACK_NEVER_RADIO,
                           cur_never_radio ? 0 : 1, NULL);
    mzt_ctx_menu_add_check(ui, "Don't learn from this", cur_no_learn, CTX_TRACK_NO_LEARN,
                           cur_no_learn ? 0 : 1, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_header(ui, "Rating and preference");
    mzt_ctx_menu_add_item(ui, "Clear rating", NULL, CTX_TRACK_RATE, 0, NULL);
    mzt_ctx_menu_add_item(ui, "1 star", NULL, CTX_TRACK_RATE, 20, NULL);
    mzt_ctx_menu_add_item(ui, "2 stars", NULL, CTX_TRACK_RATE, 40, NULL);
    mzt_ctx_menu_add_item(ui, "3 stars", NULL, CTX_TRACK_RATE, 60, NULL);
    mzt_ctx_menu_add_item(ui, "4 stars", NULL, CTX_TRACK_RATE, 80, NULL);
    mzt_ctx_menu_add_item(ui, "5 stars", NULL, CTX_TRACK_RATE, 100, NULL);
    mzt_ctx_menu_add_item(ui, "Like", NULL, CTX_TRACK_LIKE, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Dislike", NULL, CTX_TRACK_DISLIKE, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Copy path", NULL, CTX_TRACK_COPY_PATH, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Properties...", "Alt+Enter", CTX_TRACK_PROPERTIES, 0, NULL);
}

static void open_queue_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_visible_row_meta *rm) {
    mzt_ctx_menu_begin(ui, mx, my);
    int sel_n = ui->selected_row_count;
    if (rm != NULL) {
        ui->ctx_menu.target_row = rm->global_index;
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), rm->occurrence_id);
        cat_copy(ui->ctx_menu.target_title, sizeof(ui->ctx_menu.target_title), rm->title);
        cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), rm->path);
        mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_Q_PLAY, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Move to top", NULL, CTX_Q_MOVE_TOP, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Move to bottom", NULL, CTX_Q_MOVE_BOTTOM, 0, NULL);
        mzt_ctx_menu_add_item(ui, sel_n > 1 ? "Add selected to Playlist..." : "Add to Playlist...",
                              NULL, CTX_TRACK_ADD_PLAYLIST, 0, NULL);
        mzt_ctx_menu_add_item(ui, sel_n > 1 ? "Remove selected" : "Remove", "Del", CTX_Q_REMOVE, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_check(ui, "Autoplay", ui->autoplay_enabled, CTX_Q_TOGGLE_AUTOPLAY, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Undo queue edit", "Ctrl+Z", CTX_Q_UNDO, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Redo queue edit", "Ctrl+Shift+Z", CTX_Q_REDO, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Remove duplicates", NULL, CTX_Q_DEDUP, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Clear play next priority", NULL, CTX_Q_CLEAR_PN, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Clear queue", NULL, CTX_Q_CLEAR, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Save queue as...", NULL, CTX_Q_SAVE_AS, 0, NULL);
}

static void open_playlist_ctx_menu(mzt_ui *ui, float mx, float my, bool is_snap,
                                   int pl_idx, const char *snap_key) {
    mzt_ctx_menu_begin(ui, mx, my);
    ui->ctx_menu.target_playlist_idx = pl_idx;
    if (snap_key != NULL) {
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), snap_key);
    }
    if (is_snap) {
        mzt_ctx_menu_add_item(ui, "Load into Queue", NULL, CTX_PL_RESTORE_SNAP, pl_idx, snap_key);
        mzt_ctx_menu_add_item(ui, "Delete Snapshot", NULL, CTX_PL_REMOVE_SNAP, pl_idx, snap_key);
    } else {
        mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_PL_PLAY, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Play Next", NULL, CTX_PL_PLAY_NEXT, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Add to Queue", NULL, CTX_PL_ADD_QUEUE, pl_idx, NULL);
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "New Playlist...", NULL, CTX_PL_NEW, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Rename", NULL, CTX_PL_RENAME, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Delete", NULL, CTX_PL_DELETE, pl_idx, NULL);
    }
}

static void open_navbar_ctx_menu(mzt_ui *ui, float mx, float my) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_ctx_menu_add_item(ui, "Customize tabs...", NULL, CTX_NAV_CUSTOMIZE, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Hide tab bar", NULL, CTX_NAV_HIDE, 0, NULL);
}

static void open_playerbar_info_ctx_menu(mzt_ui *ui, float mx, float my) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_ctx_menu_add_item(ui, "Find in library", "O", CTX_PB_FIND_LIBRARY, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Rating and preference", NULL, CTX_PB_RATING_PREF, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Properties", NULL, CTX_PB_PROPERTIES, 0, NULL);
}

static void open_playerbar_timeline_ctx_menu(mzt_ui *ui, float mx, float my) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_ctx_menu_add_header(ui, "Stop after");
    mzt_ctx_menu_add_item(ui, "15 minutes", NULL, CTX_STOP_AFTER_MIN, 15, NULL);
    mzt_ctx_menu_add_item(ui, "30 minutes", NULL, CTX_STOP_AFTER_MIN, 30, NULL);
    mzt_ctx_menu_add_item(ui, "1 hour", NULL, CTX_STOP_AFTER_MIN, 60, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Current song", NULL, CTX_STOP_AFTER_SONGS, 1, NULL);
    mzt_ctx_menu_add_item(ui, "3 songs", NULL, CTX_STOP_AFTER_SONGS, 3, NULL);
    mzt_ctx_menu_add_item(ui, "5 songs", NULL, CTX_STOP_AFTER_SONGS, 5, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Cancel Stop after", NULL, CTX_STOP_AFTER_CANCEL, 0, NULL);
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
        int ti = mzt_col_table_find_kind(&ui->ext_track_cols, cols[i].kind);
        bool vis = (ti >= 0) ? ui->ext_track_cols.cols[ti].visible : true;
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

static void open_ext_hub_overflow_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_ctx_menu_add_item(ui, "Refresh", NULL, CTX_EXT_HUB_REFRESH, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Customize extension tabs...", NULL, CTX_EXT_HUB_CUSTOMIZE_TABS, 0, NULL);
    if ((st == NULL || !st->ext_in_detail) && ui->ext_disc_shelf_count > 0) {
        mzt_ctx_menu_add_item(ui, "Customize page shelves...", NULL, CTX_EXT_HUB_CUSTOMIZE_SHELVES, 0, NULL);
    }
    const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
    if (aext != NULL && aext->action_count > 0) {
        bool added_sep = false;
        for (int ai = 0; ai < aext->action_count; ++ai) {
            const mzt_ext_action_def *ad = &aext->actions[ai];
            if (ad->id[0] == '\0' || ad->label[0] == '\0') continue;
            if (strcmp(ad->placement, "extensions-menu") == 0) {
                if (!added_sep) {
                    mzt_ctx_menu_add_sep(ui);
                    added_sep = true;
                }
                mzt_ctx_menu_add_item(ui, ad->label, NULL, CTX_EXT_HUB_EXT_ACTION, ai, ad->id);
            }
        }
    }
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Manage extensions...", NULL, CTX_EXT_HUB_MANAGE, 0, NULL);
}

static void open_ext_detail_overflow_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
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
    if (st->ext_detail_root.release_key[0] != '\0' || st->ext_detail_root.artist_key[0] != '\0') {
        if (ui->ctx_menu.count > 0) mzt_ctx_menu_add_sep(ui);
        if (st->ext_detail_root.release_key[0] != '\0') {
            mzt_ctx_menu_add_item(ui, "Go to album", NULL, CTX_EXT_GO_TO_ALBUM, -1, NULL);
        }
        if (st->ext_detail_root.artist_key[0] != '\0') {
            mzt_ctx_menu_add_item(ui, "Go to artist", NULL, CTX_EXT_GO_TO_ARTIST, -1, NULL);
        }
    }
    if (st->ext_detail_root.playable) {
        if (ui->ctx_menu.count > 0) mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Rate 5 stars", NULL, CTX_EXT_RATE_DETAIL, 100, NULL);
        mzt_ctx_menu_add_item(ui, "Rate 4 stars", NULL, CTX_EXT_RATE_DETAIL, 80, NULL);
        mzt_ctx_menu_add_item(ui, "Clear rating", NULL, CTX_EXT_RATE_DETAIL, 0, NULL);
    }
    if (ui->ctx_menu.count > 0) mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Refresh", NULL, CTX_EXT_REFRESH_DETAIL, 0, NULL);
}

static void open_ext_item_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st, int item_idx) {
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
    mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_EXT_PLAY, item_idx, NULL);
    mzt_ctx_menu_add_item(ui, "Play Next", NULL, CTX_EXT_PLAY_NEXT, item_idx, NULL);
    mzt_ctx_menu_add_item(ui, "Add to Queue", NULL, CTX_EXT_ENQUEUE, item_idx, NULL);
    mzt_ctx_menu_add_item(ui, "Add to Playlist...", NULL, CTX_EXT_ADD_TO_PLAYLIST, item_idx, NULL);
    mzt_ctx_menu_add_item(ui, "Start Radio", NULL, CTX_EXT_RADIO, item_idx, NULL);
    if (!multi && (it == NULL || mzt_ext_item_is_browsable(it))) {
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Open Details", NULL, CTX_EXT_DETAIL, item_idx, NULL);
    }
    if (!multi && it != NULL && (it->release_key[0] != '\0' || it->artist_key[0] != '\0')) {
        mzt_ctx_menu_add_sep(ui);
        if (it->release_key[0] != '\0') {
            mzt_ctx_menu_add_item(ui, "Go to album", NULL, CTX_EXT_GO_TO_ALBUM, item_idx, NULL);
        }
        if (it->artist_key[0] != '\0') {
            mzt_ctx_menu_add_item(ui, "Go to artist", NULL, CTX_EXT_GO_TO_ARTIST, item_idx, NULL);
        }
    }
    if (!multi && st != NULL) {
        bool added_ext_sep = false;
        for (size_t ai = 0U; ai < st->ext_action_count; ++ai) {
            const mzt_ext_comp_action *act = &st->ext_actions[ai];
            if (act->action_row == item_idx && act->label[0] != '\0') {
                if (!added_ext_sep) {
                    mzt_ctx_menu_add_sep(ui);
                    added_ext_sep = true;
                }
                mzt_ctx_menu_add_item(ui, act->label, NULL, CTX_EXT_COMP_ACTION, (int)ai, act->action);
            }
        }
        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
        if (aext != NULL && aext->action_count > 0) {
            for (int ai = 0; ai < aext->action_count; ++ai) {
                const mzt_ext_action_def *ad = &aext->actions[ai];
                if (ad->id[0] == '\0' || ad->label[0] == '\0') continue;
                if (strcmp(ad->placement, "item") == 0 || strcmp(ad->placement, "context") == 0 ||
                    strcmp(ad->placement, "catalogue") == 0 || strcmp(ad->placement, "catalogue-item") == 0) {
                    if (!added_ext_sep) {
                        mzt_ctx_menu_add_sep(ui);
                        added_ext_sep = true;
                    }
                    mzt_ctx_menu_add_item(ui, ad->label, NULL, CTX_EXT_COMP_ACTION, -1, ad->id);
                }
            }
        }
    }
}

bool mzt_ui_open_context_menu_at(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    if (ui == NULL || !ui->has_gframe || ui->active_sheet != MZT_SHEET_NONE) return false;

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

    /* 1. Table Headers (TrackTable, QueueTable, Playlists items, Extensions catalogue) */
    if (rhit == ID_TABLE_HEADER || (rhit >= ID_TH_BASE && rhit < ID_TH_BASE + 12U) ||
        rhit == ID_EXPLORER_HDR || rhit == ID_EXT_MIX_HDR) {
        open_table_header_ctx_menu(ui, mx, my);
        return true;
    }

    /* 2. NavigationBar */
    if (rhit == ID_NAV_BAR || (rhit >= ID_NAV_TAB_BASE && rhit < ID_NAV_TAB_BASE + MZT_NAV_TAB_COUNT)) {
        open_navbar_ctx_menu(ui, mx, my);
        return true;
    }

    /* 3. PlayerBar */
    if (rhit == ID_SEEK_TRACK || rhit == ID_PB_TIMELINE_ROW ||
        rhit == ID_TIME_ELAPSED || rhit == ID_TIME_TOTAL) {
        open_playerbar_timeline_ctx_menu(ui, mx, my);
        return true;
    }
    if (rhit == ID_PB_MINI_ART || rhit == ID_PB_TITLE_GRP || rhit == ID_PB_META_ROW ||
        rhit == ID_PB_TITLE || rhit == ID_PB_SUBTITLE || rhit == ID_PLAYER_BAR) {
        open_playerbar_info_ctx_menu(ui, mx, my);
        return true;
    }

    /* 4. Library Artists sidebar */
    if (ui->view == MZT_VIEW_LIBRARY &&
        rhit >= ID_AS_ROW_BASE && rhit < ID_AS_ROW_BASE + (uint64_t)ui->vis_facet_count) {
        int i = (int)(rhit - ID_AS_ROW_BASE);
        int fidx = ui->vis_facet_indices[i];
        const char *lbl = (fidx >= 0 && fidx < ui->catalog.facet_count) ? ui->catalog.facets[fidx].label : "";
        open_artist_ctx_menu(ui, mx, my, lbl);
        return true;
    }
    if (ui->view == MZT_VIEW_LIBRARY && (rhit == ID_ARTIST_SIDEBAR || rhit == ID_AS_VIEWPORT)) {
        open_artist_ctx_menu(ui, mx, my, "");
        return true;
    }

    /* 5. Library Albums / Explorer */
    if (ui->view == MZT_VIEW_LIBRARY &&
        rhit >= ID_ALBUM_TILE_BASE && rhit < ID_ALBUM_TILE_BASE + (uint64_t)ui->vis_album_count) {
        int i = (int)(rhit - ID_ALBUM_TILE_BASE);
        int aidx = ui->vis_album_indices[i];
        const mzt_cat_album *al = (aidx >= 0 && aidx < ui->catalog.album_count) ? &ui->catalog.albums[aidx] : NULL;
        open_album_ctx_menu(ui, mx, my, al);
        return true;
    }
    if (ui->view == MZT_VIEW_LIBRARY && (rhit == ID_ALBUM_PANE || rhit == ID_ALBUM_GRID)) {
        open_album_ctx_menu(ui, mx, my, NULL);
        return true;
    }

    /* 6. Playlists sidebar (uncapped virtualized playlists + 3-group saved queues drawer) */
    if (ui->view == MZT_VIEW_PLAYLISTS &&
        rhit >= ID_PL_SB_ROW_BASE && rhit < ID_PL_SB_ROW_BASE + (uint64_t)ui->vis_pl_sb_count) {
        int slot = (int)(rhit - ID_PL_SB_ROW_BASE);
        int eidx = ui->vis_pl_sb_indices[slot];
        if (eidx >= 0 && eidx < ui->pl_sb_count) {
            const mzt_pl_sb_entry *ent = &ui->pl_sb_entries[eidx];
            if (ent->kind == MZT_PL_SB_PLAYLIST) {
                ui->selected_is_snapshot = false;
                ui->selected_playlist = ent->index;
                ui->selected_snapshot_key[0] = '\0';
                open_playlist_ctx_menu(ui, mx, my, false, ent->index, NULL);
                return true;
            }
            if (ent->kind == MZT_PL_SB_SNAPSHOT) {
                ui->selected_is_snapshot = true;
                ui->selected_playlist = ent->index;
                cat_copy(ui->selected_snapshot_key, sizeof(ui->selected_snapshot_key), ent->key);
                open_playlist_ctx_menu(ui, mx, my, true, ent->index, ent->key);
                return true;
            }
        }
        return false;
    }
    if (ui->view == MZT_VIEW_PLAYLISTS && (rhit == ID_SEC_SIDEBAR || rhit == ID_PL_SB_VIEWPORT)) {
        open_playlist_ctx_menu(ui, mx, my, ui->selected_is_snapshot, ui->selected_playlist,
                               ui->selected_is_snapshot ? ui->selected_snapshot_key : NULL);
        return true;
    }

    /* 7. RightSidebar compact queue */
    if (rhit >= ID_RS_QUEUE_ROW_BASE && rhit < ID_RS_QUEUE_ROW_BASE + (uint64_t)ui->vis_rs_row_count) {
        int i = (int)(rhit - ID_RS_QUEUE_ROW_BASE);
        open_queue_ctx_menu(ui, mx, my, &ui->vis_rs_rows[i]);
        return true;
    }
    if (rhit == ID_RS_QUEUE_PANE || rhit == ID_RS_QUEUE_LIST) {
        open_queue_ctx_menu(ui, mx, my, NULL);
        return true;
    }

    /* 8. Explorer drawer rows */
    if (ui->view == MZT_VIEW_LIBRARY &&
        rhit >= ID_EXPLORER_ROW_BASE && rhit < ID_EXPLORER_ROW_BASE + (uint64_t)ui->vis_drawer_row_count) {
        int dt = (int)(rhit - ID_EXPLORER_ROW_BASE);
        open_track_ctx_menu(ui, mx, my, &ui->vis_drawer_rows[dt], st);
        return true;
    }

    /* 9. Main rows (Queue vs Track views; preserve multi-select if right-clicked row is selected) */
    if (ui->vis_row_count > 0 && rhit >= ID_ROW_BASE && rhit < ID_ROW_BASE + (uint64_t)ui->vis_row_count * 16ULL) {
        int slot = (int)((rhit - ID_ROW_BASE) / 16ULL);
        const mzt_visible_row_meta *rm = (slot >= 0 && slot < ui->vis_row_count) ? &ui->vis_rows[slot] : NULL;
        if (rm != NULL && rm->global_index >= 0 && !mzt_sel_contains(ui, rm->global_index)) {
            mzt_sel_set_single(ui, rm->global_index);
        }
        if (ui->view == MZT_VIEW_QUEUE) {
            open_queue_ctx_menu(ui, mx, my, rm);
        } else {
            open_track_ctx_menu(ui, mx, my, rm, st);
        }
        return true;
    }
    if (rhit == ID_LIST_VIEWPORT || rhit == ID_LIST_ROW_AREA || rhit == ID_TABLE_PANE) {
        if (ui->view == MZT_VIEW_QUEUE) {
            open_queue_ctx_menu(ui, mx, my, NULL);
            return true;
        }
    }

    return false;
}

bool mzt_ui_invoke_ctx_action(mzt_ui *ui, int item_idx, mzt_ipc *ipc, SDL_Window *win) {
    (void)win;
    if (ui == NULL || !ui->ctx_menu.open || item_idx < 0 || item_idx >= ui->ctx_menu.count) return false;
    const mzt_ctx_item it = ui->ctx_menu.items[item_idx];
    if (it.is_sep || it.is_header || it.disabled) return false;

    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    char t_path[512], t_title[192], t_occ[128], t_artist[128], t_album[128];
    cat_copy(t_path, sizeof(t_path), ui->ctx_menu.target_path);
    cat_copy(t_title, sizeof(t_title), ui->ctx_menu.target_title);
    cat_copy(t_occ, sizeof(t_occ), ui->ctx_menu.target_occ);
    cat_copy(t_artist, sizeof(t_artist), ui->ctx_menu.target_artist);
    cat_copy(t_album, sizeof(t_album), ui->ctx_menu.target_album);
    int t_row = ui->ctx_menu.target_row;
    int t_pl = ui->ctx_menu.target_playlist_idx;

    mzt_ctx_menu_close(ui);

    switch ((mzt_ctx_action)it.action_id) {
    case CTX_COL_TOGGLE: {
        int ti = mzt_col_table_find_kind(&ui->layout.track_cols, (mzt_col_kind)it.arg_int);
        if (ti >= 0) {
            ui->layout.track_cols.cols[ti].visible = !ui->layout.track_cols.cols[ti].visible;
            mzt_layout_sync_cols_from_table(&ui->layout);
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    }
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
        mzt_col_table_init_tracks(&ui->layout.track_cols);
        ui->layout.tracks_art_mode = MZT_ART_SEPARATE;
        ui->layout.tracks_art_fit = MZT_ART_FIT;
        mzt_layout_sync_cols_from_table(&ui->layout);
        mzt_ui_persist_workspace_runtime(ui);
        mzt_ui_set_notice(ui, "Reset table columns to defaults");
        return true;

    case CTX_ARTIST_PLAY_ALL:
        for (int i = 0; i < ui->catalog.track_count; ++i) {
            if (strcmp(ui->catalog.tracks[i].artist, t_artist) == 0 && ui->catalog.tracks[i].path[0] != '\0') {
                if (ipc != NULL) mzt_ipc_play_file(ipc, ui->catalog.tracks[i].path);
                break;
            }
        }
        return true;
    case CTX_ARTIST_ADD_QUEUE:
        for (int i = 0; i < ui->catalog.track_count; ++i) {
            if (strcmp(ui->catalog.tracks[i].artist, t_artist) == 0 && ui->catalog.tracks[i].path[0] != '\0') {
                if (ipc != NULL) mzt_ipc_queue_append_path(ipc, ui->catalog.tracks[i].path);
            }
        }
        return true;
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
        cat_copy(ui->layout.artists_group_by, sizeof(ui->layout.artists_group_by), "album_artist");
        ui->sidebar_tab = MZT_SIDEBAR_ARTISTS;
        ui->live_lib_init_requested = false;
        mzt_ui_persist_workspace_runtime(ui);
        return true;

    case CTX_ALBUM_PLAY:
        if (ipc != NULL && t_path[0] != '\0') mzt_ipc_play_file(ipc, t_path);
        return true;
    case CTX_ALBUM_PLAY_NEXT:
        if (ipc != NULL && t_path[0] != '\0') mzt_ipc_queue_play_next_path(ipc, t_path);
        return true;
    case CTX_ALBUM_ADD_QUEUE: {
        const char **paths = NULL;
        size_t cap = 16U, n = 0U;
        paths = (const char **)malloc(cap * sizeof(*paths));
        if (paths != NULL) {
            for (int i = 0; i < ui->catalog.track_count; ++i) {
                if (strcmp(ui->catalog.tracks[i].album, t_album) == 0 && ui->catalog.tracks[i].path[0] != '\0') {
                    if (n >= cap) {
                        cap *= 2U;
                        const char **np = (const char **)realloc((void *)paths, cap * sizeof(*np));
                        if (np == NULL) break;
                        paths = np;
                    }
                    paths[n++] = ui->catalog.tracks[i].path;
                }
            }
            if (n == 0U && t_path[0] != '\0') paths[n++] = t_path;
            if (ipc != NULL && n > 0U) mzt_ipc_queue_append_paths(ipc, paths, n);
            free((void *)paths);
            if (n > 0U) mzt_ui_set_notice(ui, "Added album to queue");
        }
        return true;
    }
    case CTX_ALBUM_ADD_PLAYLIST: {
        const char **paths = NULL;
        size_t cap = 16U, n = 0U;
        paths = (const char **)malloc(cap * sizeof(*paths));
        if (paths != NULL) {
            for (int i = 0; i < ui->catalog.track_count; ++i) {
                if (strcmp(ui->catalog.tracks[i].album, t_album) == 0 && ui->catalog.tracks[i].path[0] != '\0') {
                    if (n >= cap) {
                        cap *= 2U;
                        const char **np = (const char **)realloc((void *)paths, cap * sizeof(*np));
                        if (np == NULL) break;
                        paths = np;
                    }
                    paths[n++] = ui->catalog.tracks[i].path;
                }
            }
            if (n == 0U && t_path[0] != '\0') paths[n++] = t_path;
            (void)mzt_ui_set_add_pl_paths(ui, paths, (int)n);
            free((void *)paths);
        }
        ui->add_pl_scroll_y = 0.0;
        ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
        if (ipc != NULL && st != NULL && !st->playlists_loaded) mzt_ipc_fetch_playlists(ipc);
        return true;
    }
    case CTX_ALBUM_RADIO:
        if (ipc != NULL) mzt_ipc_start_radio(ipc, t_path[0] ? t_path : NULL);
        return true;
    case CTX_ALBUM_SORT:
        apply_library_album_sort(ui, it.arg_str);
        return true;
    case CTX_ALBUM_SORT_DESC:
        ui->layout.albums_sort_desc = !ui->layout.albums_sort_desc;
        ui->live_lib_init_requested = false;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case CTX_ALBUM_CLEAR_RATING:
        if (ipc != NULL && t_album[0] != '\0') mzt_ipc_rate_album(ipc, t_artist, t_album, 0, true);
        return true;

    case CTX_TRACK_PLAY:
        if (ipc != NULL) {
            if (t_path[0] != '\0') mzt_ipc_play_file(ipc, t_path);
            else if (t_occ[0] != '\0' || t_row >= 0) mzt_ipc_queue_jump(ipc, t_occ, t_row);
        }
        return true;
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
        (void)mzt_ui_set_add_pl_paths(ui, paths, (int)n);
        free((void *)paths);
        ui->add_pl_scroll_y = 0.0;
        ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
        if (ipc != NULL && st != NULL && !st->playlists_loaded) mzt_ipc_fetch_playlists(ipc);
        return true;
    }
    case CTX_TRACK_REMOVE_FROM_PL:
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
    case CTX_TRACK_RATE:
        if (t_title[0] != '\0') cat_set_rating(&ui->catalog, t_title, it.arg_int);
        if (ipc != NULL) mzt_ipc_rate_track(ipc, t_path[0] ? t_path : NULL, it.arg_int, it.arg_int == 0);
        return true;
    case CTX_TRACK_LIKE:
        ui->track_preference = 1;
        if (ipc != NULL) mzt_ipc_prefer_track(ipc, t_path[0] ? t_path : NULL, "like");
        return true;
    case CTX_TRACK_DISLIKE:
        ui->track_preference = -1;
        if (ipc != NULL) mzt_ipc_prefer_track(ipc, t_path[0] ? t_path : NULL, "dislike");
        return true;
    case CTX_TRACK_COPY_PATH:
        if (t_path[0] != '\0') {
            (void)SDL_SetClipboardText(t_path);
            mzt_ui_set_notice(ui, "Copied path to clipboard");
        }
        return true;
    case CTX_TRACK_PROPERTIES:
        mzt_dialogs_open_track_properties(ui, t_path[0] ? t_path : (st != NULL ? st->current_path : NULL), ipc, win);
        return true;

    case CTX_Q_PLAY:
        if (ipc != NULL) mzt_ipc_queue_jump(ipc, t_occ, t_row);
        return true;
    case CTX_Q_MOVE_TOP:
        if (ipc != NULL) mzt_ipc_queue_move(ipc, t_occ, t_row, 0);
        return true;
    case CTX_Q_MOVE_BOTTOM:
        if (ipc != NULL) {
            int dst = (st != NULL && st->queue_total > 0) ? st->queue_total : ui->catalog.track_count;
            mzt_ipc_queue_move(ipc, t_occ, t_row, dst);
        }
        return true;
    case CTX_Q_REMOVE:
        (void)remove_selected_queue_rows(ui, ipc, t_occ, t_row);
        return true;
    case CTX_Q_TOGGLE_AUTOPLAY:
        ui->autoplay_enabled = !ui->autoplay_enabled;
        if (ipc != NULL) mzt_ipc_queue_set_autoplay(ipc, ui->autoplay_enabled);
        mzt_ui_set_notice(ui, ui->autoplay_enabled ? "Autoplay enabled" : "Autoplay disabled");
        return true;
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
        if (ipc != NULL) mzt_ipc_queue_clear(ipc);
        return true;
    case CTX_Q_SAVE_AS:
        open_text_prompt_modal(ui, MZT_PROMPT_SAVE_QUEUE_AS, "Save Queue As",
                               "Enter a name for the saved queue:", "Saved queue name",
                               "Save", "", false, 0, NULL, win);
        return true;

    case CTX_PL_PLAY:
        if (ipc != NULL && st != NULL && t_pl >= 0 && (size_t)t_pl < st->playlist_count) {
            mzt_ipc_playlist_play(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id, 0);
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
        open_text_prompt_modal(ui, MZT_PROMPT_NEW_PLAYLIST, "New Playlist",
                               "Enter a name for the new playlist:", "Playlist name",
                               "Create", "", false, 0, NULL, win);
        return true;
    case CTX_PL_RENAME:
        if (st != NULL && t_pl >= 0 && (size_t)t_pl < st->playlist_count) {
            open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename Playlist",
                                   "Enter a new name for this playlist:", "Playlist name",
                                   "Rename", st->playlists[t_pl].name, true,
                                   st->playlists[t_pl].id, st->playlists[t_pl].core_id, win);
        } else if (t_pl >= 0 && t_pl < 5) {
            open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename Playlist",
                                   "Enter a new name for this playlist:", "Playlist name",
                                   "Rename", mzt_demo_playlist_name(t_pl), true,
                                   (int64_t)(t_pl + 1), NULL, win);
        }
        return true;
    case CTX_PL_DELETE:
        if (ipc != NULL && st != NULL && t_pl >= 0 && (size_t)t_pl < st->playlist_count) {
            mzt_ipc_playlist_delete(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id);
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
        if (ipc != NULL && skey[0] != '\0') {
            mzt_ipc_snapshot_remove(ipc, skey);
            mzt_ui_set_notice(ui, "Deleted snapshot");
        }
        return true;
    }

    case CTX_NAV_CUSTOMIZE:
        ui->active_modal = MZT_MODAL_CUSTOMIZE_TABS;
        return true;
    case CTX_NAV_HIDE:
        ui->layout.show_nav_bar = false;
        mzt_ui_persist_workspace_runtime(ui);
        return true;

    case CTX_PB_FIND_LIBRARY:
        find_current_track_in_library(ui, st);
        return true;
    case CTX_PB_RATING_PREF:
    case CTX_PB_PROPERTIES:
        ui->details_dialog_open = true;
        if (ipc != NULL && st != NULL && st->current_path[0] != '\0') {
            mzt_ipc_fetch_track_details(ipc, st->current_path);
        }
        return true;
    case CTX_STOP_AFTER_MIN:
        if (ipc != NULL) mzt_ipc_stop_after_set(ipc, "minutes", it.arg_int);
        mzt_ui_set_notice(ui, "Stop after timer set");
        return true;
    case CTX_STOP_AFTER_SONGS:
        if (ipc != NULL) mzt_ipc_stop_after_set(ipc, "completions", it.arg_int);
        mzt_ui_set_notice(ui, "Stop after tracks set");
        return true;
    case CTX_STOP_AFTER_CANCEL:
        if (ipc != NULL) mzt_ipc_stop_after_set(ipc, "none", 0);
        mzt_ui_set_notice(ui, "Stop after cancelled");
        return true;

    case CTX_EXT_PLAY:
    case CTX_EXT_PLAY_NEXT:
    case CTX_EXT_ENQUEUE:
    case CTX_EXT_RADIO: {
        const char *act_name = "play_now";
        const char *notice = "Playing item";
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
                    (void)mzt_ipc_ext_catalogue_direct_action_rows(ipc, act_name, ipc_rows, out_n,
                                                                   st->ext_in_detail, 0, false);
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
        if (it.action_id == CTX_EXT_PLAY) {
            ext_trigger_quick_play(ui, ipc, st, target_idx);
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
                char (*uri_bufs)[512] = (char (*)[512])calloc(n_rows > 0U ? n_rows : 1U, 512U);
                const char **ptrs = (const char **)calloc(n_rows > 0U ? n_rows : 1U, sizeof(*ptrs));
                size_t n_uris = 0U;
                if (uri_bufs != NULL && ptrs != NULL) {
                    for (size_t k = 0U; k < n_rows; ++k) {
                        int r = rows[k];
                        if (r < 0 || (size_t)r >= st->ext_item_count) continue;
                        const mzt_ext_item *eitem = &st->ext_items[r];
                        const char *dk = eitem->delivering_key[0] != '\0' ? eitem->delivering_key : eitem->key;
                        if (eid[0] != '\0' && dk[0] != '\0') {
                            mzt_ext_format_media_uri(eid, dk, uri_bufs[n_uris], 512U);
                            if (uri_bufs[n_uris][0] != '\0') {
                                ptrs[n_uris] = uri_bufs[n_uris];
                                n_uris++;
                            }
                        }
                    }
                    if (n_uris > 0U) {
                        (void)mzt_ui_set_add_pl_paths(ui, ptrs, (int)n_uris);
                        ui->add_pl_scroll_y = 0.0;
                        ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
                        if (ipc != NULL && !st->playlists_loaded) mzt_ipc_fetch_playlists(ipc);
                    } else {
                        mzt_ui_set_notice(ui, "No playable items in selection");
                    }
                }
                free(uri_bufs);
                free((void *)ptrs);
                free(rows);
            }
        }
        return true;
    }
    case CTX_EXT_DETAIL: {
        int idx = it.arg_int >= 0 ? it.arg_int : t_row;
        if (st != NULL && idx >= 0 && (size_t)idx < st->ext_item_count) {
            ext_open_item_detail(ui, ipc, st, &st->ext_items[idx]);
        } else {
            mzt_ext_item demo_it;
            memset(&demo_it, 0, sizeof(demo_it));
            cat_copy(demo_it.title, sizeof(demo_it.title), t_title[0] != '\0' ? t_title : "Details");
            cat_copy(demo_it.kind, sizeof(demo_it.kind), "album");
            ext_open_item_detail(ui, ipc, st, &demo_it);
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
                    ext_open_item_detail(ui, ipc, st, &nav_it);
                } else if (it.action_id == CTX_EXT_GO_TO_ARTIST && src->artist_key[0] != '\0') {
                    cat_copy(nav_it.service, sizeof(nav_it.service), src->artist_service);
                    cat_copy(nav_it.item_type, sizeof(nav_it.item_type), src->artist_item);
                    cat_copy(nav_it.key, sizeof(nav_it.key), src->artist_key);
                    cat_copy(nav_it.kind, sizeof(nav_it.kind), "artist");
                    cat_copy(nav_it.title, sizeof(nav_it.title),
                             src->artist_name[0] != '\0' ? src->artist_name : "Artist");
                    ext_open_item_detail(ui, ipc, st, &nav_it);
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
                (void)mzt_ipc_rate_track(ipc, uri, it.arg_int, it.arg_int == 0);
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
        if (ipc != NULL && st != NULL && st->ext_route_open && it.arg_str[0] != '\0') {
            (void)mzt_ipc_ext_catalogue_direct_action(ipc, it.arg_str, 0, st->ext_in_detail);
        }
        return true;
    case CTX_EXT_HUB_MANAGE:
        mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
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
            int ti = mzt_col_table_find_kind(&ui->ext_track_cols, ck);
            if (ti >= 0) {
                ui->ext_track_cols.cols[ti].visible = !ui->ext_track_cols.cols[ti].visible;
            }
        }
        return true;
    }

    default:
        return false;
    }
}

/* ==================== Top 10 Menus Action Dispatch ==================== */

bool mzt_ui_execute_menu_action(mzt_ui *ui, mzt_menu_action action_id, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || action_id == MZT_ACT_NONE) return false;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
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
        mzt_dialogs_open(ui, MZT_DLG_AUDIO_ANALYSIS, ipc, win);
        break;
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
        return true;
    case MZT_ACT_LIB_OPEN_DIR:
        ui->view = MZT_VIEW_FILES;
        ui->files_freeroam = true;
        ui->files_current_path[0] = '\0';
        break;
    case MZT_ACT_LIB_RATING_TAGS:
        mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win);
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
    case MZT_ACT_VIEW_COLUMN_OPTIONS:
        mzt_dialogs_open(ui, MZT_DLG_COLUMN_OPTIONS, ipc, win);
        break;
    case MZT_ACT_VIEW_TRACK_INFO:
        ui->layout.show_right_track_info = !ui->layout.show_right_track_info;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_VIEW_TRACK_INFO_PANEL:
        mzt_dialogs_open_track_properties(ui, st != NULL ? st->current_path : NULL, ipc, win);
        break;
    case MZT_ACT_VIEW_ART_RES:
        ui->active_modal = MZT_MODAL_ART_RES;
        break;
    case MZT_ACT_VIEW_ART_SEPARATE:
        toggle_tracks_art_separate(ui);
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
        ui->files_freeroam = false;
        mzt_ui_persist_workspace_runtime(ui);
        mzt_ui_set_notice(ui, "Reset all view preferences");
        break;

    /* Queue */
    case MZT_ACT_QUEUE_SHOW:
        ui->view = MZT_VIEW_QUEUE;
        break;
    case MZT_ACT_QUEUE_CLEAR_PLAY_NEXT:
        if (ipc != NULL) mzt_ipc_queue_collapse_play_next(ipc);
        break;
    case MZT_ACT_QUEUE_DEDUPE:
        if (ipc != NULL) mzt_ipc_queue_deduplicate(ipc);
        break;
    case MZT_ACT_QUEUE_CLEAR:
        if (ipc != NULL) mzt_ipc_queue_clear(ipc);
        break;
    case MZT_ACT_QUEUE_SAVE_AS:
        open_text_prompt_modal(ui, MZT_PROMPT_SAVE_QUEUE_AS, "Save Queue As",
                               "Enter a name for the saved queue:", "Saved queue name",
                               "Save", "", false, 0, NULL, win);
        break;
    case MZT_ACT_QUEUE_RESTORE:
        if (ipc != NULL && st != NULL && st->snapshot_count > 0U) {
            mzt_ipc_snapshot_restore(ipc, st->snapshots[0].key, -1);
            mzt_ui_set_notice(ui, "Restored saved queue");
        } else {
            ui->view = MZT_VIEW_PLAYLISTS;
            ui->saved_queue_group_open[0] = true;
        }
        break;

    /* Playlists */
    case MZT_ACT_PL_SHOW:
        ui->view = MZT_VIEW_PLAYLISTS;
        break;
    case MZT_ACT_PL_NEW:
        open_text_prompt_modal(ui, MZT_PROMPT_NEW_PLAYLIST, "New Playlist",
                               "Enter a name for the new playlist:", "Playlist name",
                               "Create", "", false, 0, NULL, win);
        break;
    case MZT_ACT_PL_IMPORT:
        mzt_dialogs_open(ui, MZT_DLG_PLAYLIST_IMPORT, ipc, win);
        break;
    case MZT_ACT_PL_PLAY:
        if (ipc != NULL && st != NULL && !ui->selected_is_snapshot &&
            ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                  st->playlists[ui->selected_playlist].core_id, 0);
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
        if (!ui->selected_is_snapshot && st != NULL &&
            ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename Playlist",
                                   "Enter a new name for this playlist:", "Playlist name",
                                   "Rename", st->playlists[ui->selected_playlist].name, true,
                                   st->playlists[ui->selected_playlist].id,
                                   st->playlists[ui->selected_playlist].core_id, win);
        } else if (!ui->selected_is_snapshot && ui->selected_playlist >= 0 && ui->selected_playlist < 5) {
            open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename Playlist",
                                   "Enter a new name for this playlist:", "Playlist name",
                                   "Rename", mzt_demo_playlist_name(ui->selected_playlist), true,
                                   (int64_t)(ui->selected_playlist + 1), NULL, win);
        }
        break;
    case MZT_ACT_PL_DELETE:
        if (ipc != NULL && st != NULL && !ui->selected_is_snapshot &&
            ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_delete(ipc, st->playlists[ui->selected_playlist].id,
                                    st->playlists[ui->selected_playlist].core_id);
        }
        break;

    /* Playback */
    case MZT_ACT_PB_FIND_LIBRARY:
        find_current_track_in_library(ui, st);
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
    case MZT_ACT_PB_STOP_AFTER_DLG:
        mzt_dialogs_open(ui, MZT_DLG_STOP_AFTER, ipc, win);
        break;
    case MZT_ACT_PB_RESUME:
        mzt_dialogs_open(ui, MZT_DLG_PLAYBACK_RESUME, ipc, win);
        break;
    case MZT_ACT_PB_STOP_AFTER_1:
        if (ipc != NULL) mzt_ipc_stop_after_set(ipc, "completions", 1);
        break;
    case MZT_ACT_PB_STOP_AFTER_15M:
        if (ipc != NULL) mzt_ipc_stop_after_set(ipc, "minutes", 15);
        break;
    case MZT_ACT_PB_STOP_AFTER_30M:
        if (ipc != NULL) mzt_ipc_stop_after_set(ipc, "minutes", 30);
        break;
    case MZT_ACT_PB_STOP_AFTER_60M:
        if (ipc != NULL) mzt_ipc_stop_after_set(ipc, "minutes", 60);
        break;
    case MZT_ACT_PB_STOP_AFTER_CANCEL:
        if (ipc != NULL) mzt_ipc_stop_after_set(ipc, "none", 0);
        break;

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

    /* History & Scrobblers */
    case MZT_ACT_HIST_LOG:
        ui->view = MZT_VIEW_HISTORY;
        ui->history_subtab = 0;
        break;
    case MZT_ACT_HIST_SCROBBLERS:
        ui->view = MZT_VIEW_HISTORY;
        ui->history_subtab = 1;
        if (ipc != NULL) (void)mzt_ipc_fetch_scrobblers(ipc);
        break;
    case MZT_ACT_HIST_ADD_SCROBBLER:
        mzt_dialogs_open_scrobble_creds(ui, NULL, ipc, win);
        break;
    case MZT_ACT_HIST_BACKFILL:
        ui->view = MZT_VIEW_HISTORY;
        ui->history_subtab = 1;
        if (ipc != NULL) {
            (void)mzt_ipc_fetch_scrobblers(ipc);
            if (st == NULL || !st->scrobbler_backfill.running) {
                (void)mzt_ipc_scrobbler_backfill_start(ipc, ui->scrobbler_backfill_svc_idx == 1 ? "lastfm" : "listenbrainz");
            }
        }
        break;
    case MZT_ACT_HIST_OFFLINE:
        ui->scrobbler_offline_mode = !ui->scrobbler_offline_mode;
        if (ipc != NULL) mzt_ipc_scrobblers_set_offline(ipc, ui->scrobbler_offline_mode);
        return true;

    /* Extensions */
    case MZT_ACT_EXT_CATALOGUE:
        ext_select_destination(ui, ipc, st, NULL, 0, "home");
        break;
    case MZT_ACT_EXT_MANAGE:
        mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
        break;
    case MZT_ACT_EXT_YTM_LIBRARY:
        ext_select_destination(ui, ipc, st, NULL, 1, "library");
        break;
    case MZT_ACT_EXT_YTM_PLAYLISTS:
        ext_select_destination(ui, ipc, st, NULL, 2, "playlists");
        break;

    /* Settings */
    case MZT_ACT_SET_PREFS:
        mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win);
        break;
    case MZT_ACT_SET_KEYBINDINGS:
        mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, win);
        break;
    case MZT_ACT_SET_ARTWORK_CACHE:
        mzt_dialogs_open(ui, MZT_DLG_ARTWORK_CACHE, ipc, win);
        break;
    case MZT_ACT_SET_THEME:
        mzt_ui_set_theme(ui, ui->layout.theme == MZT_THEME_LIGHT ? MZT_THEME_DARK : MZT_THEME_LIGHT);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_SET_COMPACT_MENU:
        ui->menu_compact_menu = !ui->menu_compact_menu;
        ui->compact_menu_open = false;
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
        ui->view = MZT_VIEW_DIAGNOSTICS;
        if (ipc != NULL) mzt_ipc_fetch_diagnostics(ipc);
        break;
    case MZT_ACT_HELP_ABOUT:
        ui->active_modal = MZT_MODAL_ABOUT;
        break;
    case MZT_ACT_NONE:
    default:
        return false;
    }
    ui->open_menu_idx = -1;
    ui->compact_menu_open = false;
    return true;
}

static bool handle_modal_click(mzt_ui *ui, float mx, float my, mzt_ipc *ipc, SDL_Window *win) {
    if (ui->active_modal == MZT_MODAL_NONE && !ui->diff_modal_open) return false;
    mzt_modal_kind mk = (ui->active_modal != MZT_MODAL_NONE) ? ui->active_modal : MZT_MODAL_QUEUE_DIFF;
    if (mk == MZT_MODAL_TEXT_PROMPT) {
        if (mzt_point_in_popup(mx, my, &ui->popup_prompt_ok_rect)) {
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

    if (mzt_point_in_popup(mx, my, &ui->popup_modal_close_rect) ||
        !mzt_point_in_popup(mx, my, &ui->popup_modal_rect)) {
        ui->active_modal = MZT_MODAL_NONE;
        ui->diff_modal_open = false;
        return true;
    }

    float bx = ui->popup_modal_rect.x;
    float by = ui->popup_modal_rect.y;
    float bw = ui->popup_modal_rect.w;

    if (ui->active_modal == MZT_MODAL_CUSTOMIZE_TABS) {
        float ry = by + 48.0f;
        for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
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
        int rows_vis = n < 10 ? n : 10;
        float bh = ui->popup_modal_rect.h;
        float ry = by + 48.0f;
        for (int i = 0; i < rows_vis; ++i) {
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
        int rows_vis = n < 10 ? n : 10;
        float bh = ui->popup_modal_rect.h;
        float ry = by + 48.0f;
        for (int i = 0; i < rows_vis; ++i) {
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
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        bool use_ipc_pl = (st != NULL && (st->playlists_loaded || st->playlist_count > 0U));
        int n = use_ipc_pl ? (int)st->playlist_count : 5;
        if (mzt_point_in_popup(mx, my, &ui->popup_add_pl_new_rect)) {
            open_text_prompt_modal(ui, MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS, "New Playlist",
                                   "Enter a name for the new playlist:", "Playlist name",
                                   "Create", "", false, 0, NULL, win);
            return true;
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_add_pl_list_rect) && n > 0) {
            double rel_y = (double)(my - ui->popup_add_pl_list_rect.y) + ui->add_pl_scroll_y;
            int idx = (int)floor(rel_y / 30.0);
            if (idx >= 0 && idx < n) {
                if (ipc != NULL && use_ipc_pl && (size_t)idx < st->playlist_count) {
                    if (ui->modal_add_pl_path_count > 0 && ui->modal_add_pl_paths != NULL) {
                        size_t pc = (size_t)ui->modal_add_pl_path_count;
                        const char **ptrs = (const char **)malloc(pc * sizeof(*ptrs));
                        if (ptrs != NULL) {
                            for (size_t k = 0U; k < pc; ++k) ptrs[k] = ui->modal_add_pl_paths[k];
                            mzt_ipc_playlist_add_items(ipc, st->playlists[idx].id, st->playlists[idx].core_id, ptrs, pc);
                            free((void *)ptrs);
                        }
                    } else if (ui->modal_add_pl_path[0] != '\0') {
                        mzt_ipc_playlist_add_item(ipc, st->playlists[idx].id, st->playlists[idx].core_id, ui->modal_add_pl_path);
                    }
                }
                mzt_ui_set_notice(ui, ui->modal_add_pl_path_count > 1
                                      ? "Added selected tracks to playlist"
                                      : "Added track to playlist");
                ui->active_modal = MZT_MODAL_NONE;
                return true;
            }
        }
        return true;
    }

    if (mk == MZT_MODAL_QUEUE_DIFF) {
        if (mzt_point_in_popup(mx, my, &ui->popup_diff_btn_update_rect)) {
            if (ipc != NULL) mzt_ipc_queue_playlist_sync(ipc, "queue_to_playlist");
            mzt_ui_set_notice(ui, "Updated playlist from queue");
            ui->active_modal = MZT_MODAL_NONE;
            ui->diff_modal_open = false;
            return true;
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_diff_btn_reset_rect)) {
            if (ipc != NULL) mzt_ipc_queue_playlist_sync(ipc, "playlist_to_queue");
            mzt_ui_set_notice(ui, "Reset queue to playlist");
            ui->active_modal = MZT_MODAL_NONE;
            ui->diff_modal_open = false;
            return true;
        }
        return true;
    }

    return true;
}

static bool handle_floating_popups_click(mzt_ui *ui, float mx, float my, mzt_ipc *ipc, SDL_Window *win) {
    /* Dismiss bottom-left floating toast bubble on click */
    if (ui->popup_toast_rect.visible && mzt_point_in_popup(mx, my, &ui->popup_toast_rect)) {
        ui->status_notice[0] = '\0';
        ui->status_notice_until_ms = 0.0;
        ui->status_notice_is_error = false;
        ui->status_notice_is_warning = false;
        ui->popup_toast_rect.visible = false;
        return true;
    }

    /* 0. Anchored right-click context menu */
    if (ui->ctx_menu.open && ui->ctx_menu.rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->ctx_menu.rect)) {
            float cy = ui->ctx_menu.rect.y + 4.0f;
            for (int i = 0; i < ui->ctx_menu.count; ++i) {
                const mzt_ctx_item *it = &ui->ctx_menu.items[i];
                float h = it->is_sep ? 9.0f : (it->is_header ? 20.0f : 24.0f);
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

    /* 0b. Local modal */
    if (ui->active_modal != MZT_MODAL_NONE || ui->diff_modal_open) {
        return handle_modal_click(ui, mx, my, ipc, win);
    }

    /* 0c. Library Group By 6-mode dropdown */
    if (ui->group_by_dropdown_open && ui->popup_group_by_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_group_by_rect)) {
            static const char *const gkeys[6] = {
                "album_artist", "album_artist_combined", "track_artist", "genre", "year", "composer"
            };
            int row = (int)floorf((my - (ui->popup_group_by_rect.y + 4.0f)) / 24.0f);
            if (row >= 0 && row < 6) {
                apply_library_group_mode(ui, gkeys[row]);
            }
        }
        ui->group_by_dropdown_open = false;
        return true;
    }

    /* 0d. Library Albums Sort 5-mode dropdown */
    if (ui->album_sort_dropdown_open && ui->popup_album_sort_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_album_sort_rect)) {
            static const char *const skeys[5] = {"title", "year", "artist", "rating", "track_count"};
            int row = (int)floorf((my - (ui->popup_album_sort_rect.y + 4.0f)) / 24.0f);
            if (row >= 0 && row < 5) {
                apply_library_album_sort(ui, skeys[row]);
            }
        }
        ui->album_sort_dropdown_open = false;
        return true;
    }

    /* 0e. Files Root Selector dropdown */
    if (ui->files_root_dropdown_open && ui->popup_files_root_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_files_root_rect)) {
            const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
            size_t rc = (st != NULL) ? st->files_root_count : 0U;
            bool has_home = (st != NULL && st->files_home_dir[0] != '\0');
            int total_r = (int)rc + (has_home ? 1 : 0);
            if (total_r == 0) total_r = 2;
            double rel_y = (double)(my - (ui->popup_files_root_rect.y + 4.0f)) + ui->files_root_scroll_y;
            int idx = (int)floor(rel_y / 24.0);
            if (idx >= 0 && idx < total_r) {
                const char *rpath = NULL;
                if (st != NULL && (rc > 0U || has_home)) {
                    rpath = ((size_t)idx < rc) ? st->files_roots[idx] : st->files_home_dir;
                } else {
                    rpath = (idx == 0) ? "Library/music" : "/music";
                }
                if (rpath != NULL && rpath[0] != '\0') {
                    cat_copy(ui->files_current_path, sizeof(ui->files_current_path), rpath);
                    ui->live_files_list_requested = false;
                    mzt_sel_clear(ui);
                }
            }
        }
        ui->files_root_dropdown_open = false;
        return true;
    }

    /* 1. Details dialog */
    if (ui->details_dialog_open) {
        if (mzt_point_in_popup(mx, my, &ui->popup_details_close_rect) ||
            !mzt_point_in_popup(mx, my, &ui->popup_details_rect)) {
            ui->details_dialog_open = false;
        }
        return true;
    }

    /* 2. Open top menu dropdown and/or compact menu picker */
    if ((ui->open_menu_idx >= 0 && ui->popup_menu_rect.visible) ||
        (ui->compact_menu_open && ui->popup_compact_picker_rect.visible)) {
        if (ui->open_menu_idx >= 0 && ui->popup_menu_rect.visible &&
            mzt_point_in_popup(mx, my, &ui->popup_menu_rect)) {
            const mzt_menu_def *md = mzt_get_menu_def(ui->open_menu_idx);
            if (md != NULL) {
                float cy = ui->popup_menu_rect.y + 4.0f;
                for (int i = 0; i < md->count; ++i) {
                    if (md->entries[i].is_sep) {
                        cy += 9.0f;
                        continue;
                    }
                    if (my >= cy && my < cy + 24.0f) {
                        (void)mzt_ui_execute_menu_action(ui, md->entries[i].action_id, ipc, win);
                        return true;
                    }
                    cy += 24.0f;
                }
            }
            return true;
        }
        if (ui->compact_menu_open && ui->popup_compact_picker_rect.visible &&
            mzt_point_in_popup(mx, my, &ui->popup_compact_picker_rect)) {
            int row = (int)floorf((my - (ui->popup_compact_picker_rect.y + 4.0f)) / 24.0f);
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
                ui->compact_menu_open = false;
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
        ui->open_menu_idx = -1;
        ui->compact_menu_open = false;
        return true;
    }

    /* 3. NavigationBar Extensions dynamic uncapped dropdown */
    if (ui->ext_dropdown_open && ui->popup_ext_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_ext_rect)) {
            const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
            float cy = ui->popup_ext_rect.y + 4.0f;
            for (int i = 0; i < ui->ext_drop_count; ++i) {
                const mzt_ext_drop_item *di = &ui->ext_drop_items[i];
                if (di->is_sep) { cy += 9.0f; continue; }
                if (di->is_header) { cy += 20.0f; continue; }
                if (my >= cy && my < cy + 26.0f) {
                    ui->ext_dropdown_open = false;
                    if (di->is_manage) {
                        mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                    } else {
                        int didx = -1;
                        if (st != NULL) {
                            for (size_t ei = 0U; ei < st->extension_count; ++ei) {
                                if (di->extension_id[0] == '\0' ||
                                    strcmp(st->extensions[ei].id, di->extension_id) == 0) {
                                    didx = mzt_ext_find_dest_index(&st->extensions[ei], di->destination_id);
                                    if (didx >= 0) break;
                                }
                            }
                        }
                        ext_select_destination(ui, ipc, st, di->extension_id, didx >= 0 ? didx : i, di->destination_id);
                    }
                    return true;
                }
                cy += 26.0f;
            }
            ui->ext_dropdown_open = false;
            return true;
        }
        ui->ext_dropdown_open = false;
        return true;
    }

    /* 3b. Extensions Account Picker popover */
    if (ui->ext_acct_popover_open && ui->popup_ext_acct_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_ext_acct_rect)) {
            const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
            size_t acnt = st != NULL ? st->ext_account_count : 0U;
            float cy = ui->popup_ext_acct_rect.y + 4.0f;
            float row_h = 30.0f;
            if (acnt == 0U) {
                cy += row_h;
            } else {
                for (size_t ai = 0U; ai < acnt; ++ai) {
                    if (my >= cy && my < cy + row_h) {
                        const mzt_ext_account *acc = &st->ext_accounts[ai];
                        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
                        const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : st->ext_active_id;
                        if (ipc != NULL && eid[0] != '\0') {
                            (void)mzt_ipc_ext_account_switch(ipc, eid, acc->id, acc->label, acc->handle);
                        }
                        ui->ext_acct_popover_open = false;
                        return true;
                    }
                    cy += row_h;
                }
            }
            cy += 9.0f;
            if (my >= cy && my < cy + 28.0f) {
                ui->ext_acct_popover_open = false;
                mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                return true;
            }
            ui->ext_acct_popover_open = false;
            return true;
        }
        ui->ext_acct_popover_open = false;
        return true;
    }

    /* 3c. Extensions Destination Overflow popover */
    if (ui->ext_dest_overflow_open && ui->popup_ext_dest_overflow_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_ext_dest_overflow_rect)) {
            const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
            const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
            static const char *const demo_ids[7] = {
                "home", "mixes", "explore", "library", "playlists", "liked", "history"
            };
            int row = (int)floorf((my - (ui->popup_ext_dest_overflow_rect.y + 4.0f)) / 26.0f);
            if (row >= 0 && row < ui->ext_dest_overflow_count) {
                int di = ui->ext_dest_overflow_ids[row];
                if (aext != NULL && di >= 0 && di < aext->destination_count) {
                    ext_select_destination(ui, ipc, st, aext->id, di, aext->destinations[di].id);
                } else if (di >= 0 && di < 7) {
                    ext_select_destination(ui, ipc, st, NULL, di, demo_ids[di]);
                }
            }
        }
        ui->ext_dest_overflow_open = false;
        return true;
    }

    /* 4. Heart preference menu */
    if (ui->heart_menu_open && ui->popup_heart_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_heart_rect)) {
            int row = (int)floorf((my - (ui->popup_heart_rect.y + 4.0f)) / 26.0f);
            if (row == 0) {
                ui->track_preference = 1;
                mzt_ipc_prefer_track(ipc, NULL, "like");
            } else if (row == 1) {
                ui->track_preference = -1;
                mzt_ipc_prefer_track(ipc, NULL, "dislike");
            } else if (row == 2) {
                ui->track_preference = 0;
                mzt_ipc_prefer_track(ipc, NULL, "clear");
            }
            ui->heart_menu_open = false;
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
            return false;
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

    if (ui->active_sheet == MZT_SHEET_SETTINGS) {
        uint32_t old_rep = ui->repeat_select.selected_index;
        uint32_t old_shuf = ui->shuffle_select.selected_index;
        double old_vol = ui->volume_numeric.value;
        double old_slice = ui->slice_numeric.value;
        bool old_follow = ui->follow_toggle.checked;

        if (ui->repeat_select.expanded || ui->shuffle_select.expanded) {
            p6_select *sel = ui->repeat_select.expanded ? &ui->repeat_select : &ui->shuffle_select;
            uint64_t trig_id = ui->repeat_select.expanded ? ID_SH_REP_TRIG : ID_SH_SHUF_TRIG;
            gishur_box tb = {0}, pb = {0};
            p6_rect opt_rects[P6_SELECT_MAX_OPTIONS];
            uint32_t oc = sel->option_count < P6_SELECT_MAX_OPTIONS ? sel->option_count : P6_SELECT_MAX_OPTIONS;
            for (uint32_t i = 0U; i < oc; ++i) {
                gishur_box ob = {0};
                (void)mzt_find_box(&ui->last_sheet_gframe, (uint64_t)ID_SH_POP_OPT_BASE + (uint64_t)i, &ob);
                opt_rects[i] = mzt_box_to_p6_rect(&ob);
            }
            (void)mzt_find_box(&ui->last_sheet_gframe, trig_id, &tb);
            (void)mzt_find_box(&ui->last_sheet_gframe, ID_SH_POPOVER, &pb);
            if (p6_select_handle_pointer(sel, mzt_box_to_p6_rect(&tb), mzt_box_to_p6_rect(&pb), opt_rects, oc, mx, my, true)) {
                if (!sel->expanded) sel->popover_flipped = false;
                apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
                mzt_sync_text_input_mode(ui, win);
                return true;
            }
        }

        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_CLOSE, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_CARD, &b) && !mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
            return true;
        }

        gishur_box fb = {0}, db = {0}, ib = {0};
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VOL_FIELD, &fb) &&
            mzt_find_box(&ui->last_sheet_gframe, ID_SH_VOL_DEC, &db) &&
            mzt_find_box(&ui->last_sheet_gframe, ID_SH_VOL_INC, &ib) &&
            p6_numeric_handle_pointer(&ui->volume_numeric, mzt_box_to_p6_rect(&fb),
                                      mzt_box_to_p6_rect(&db), mzt_box_to_p6_rect(&ib), mx, my, true)) {
            mzt_clear_settings_focus(ui);
            p6_numeric_set_focused(&ui->volume_numeric, true);
            apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VOL_SLIDER, &b) && mzt_point_in_box(mx, my, &b) && b.width > 1.0f) {
            double pct = ((double)(mx - b.x) / (double)b.width) * 100.0;
            if (pct < 0.0) pct = 0.0;
            if (pct > 100.0) pct = 100.0;
            (void)p6_numeric_set_value(&ui->volume_numeric, floor(pct + 0.5));
            apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_SLICE_FIELD, &fb) &&
            mzt_find_box(&ui->last_sheet_gframe, ID_SH_SLICE_DEC, &db) &&
            mzt_find_box(&ui->last_sheet_gframe, ID_SH_SLICE_INC, &ib) &&
            p6_numeric_handle_pointer(&ui->slice_numeric, mzt_box_to_p6_rect(&fb),
                                      mzt_box_to_p6_rect(&db), mzt_box_to_p6_rect(&ib), mx, my, true)) {
            mzt_clear_settings_focus(ui);
            p6_numeric_set_focused(&ui->slice_numeric, true);
            apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_FOLLOW_ROW, &b) &&
            p6_toggle_handle_pointer(&ui->follow_toggle, mzt_box_to_p6_rect(&b), mx, my, true)) {
            mzt_clear_settings_focus(ui);
            p6_toggle_set_focused(&ui->follow_toggle, true);
            apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_BOTTOM_ROW, &b) &&
            p6_toggle_handle_pointer(&ui->bottom_bar_toggle, mzt_box_to_p6_rect(&b), mx, my, true)) {
            mzt_clear_settings_focus(ui);
            p6_toggle_set_focused(&ui->bottom_bar_toggle, true);
            ui->layout.player_bar_bottom = ui->bottom_bar_toggle.checked;
            mzt_ui_persist_workspace_runtime(ui);
            snprintf(ui->settings_status, sizeof(ui->settings_status),
                     "Player bar moved to %s.", ui->layout.player_bar_bottom ? "bottom" : "top");
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_REP_TRIG, &b) &&
            p6_select_handle_pointer(&ui->repeat_select, mzt_box_to_p6_rect(&b), (p6_rect){0}, NULL, 0U, mx, my, true)) {
            mzt_clear_settings_focus(ui);
            p6_select_set_focused(&ui->repeat_select, true);
            p6_select_set_expanded(&ui->shuffle_select, false);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_SHUF_TRIG, &b) &&
            p6_select_handle_pointer(&ui->shuffle_select, mzt_box_to_p6_rect(&b), (p6_rect){0}, NULL, 0U, mx, my, true)) {
            mzt_clear_settings_focus(ui);
            p6_select_set_focused(&ui->shuffle_select, true);
            p6_select_set_expanded(&ui->repeat_select, false);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }

        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_THEME_LIGHT, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
            mzt_ui_persist_workspace_runtime(ui);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Switched theme to Light.");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_THEME_DARK, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_theme(ui, MZT_THEME_DARK);
            mzt_ui_persist_workspace_runtime(ui);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Switched theme to Dark.");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_PRESET_CLASSIC, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            mzt_ui_persist_workspace_runtime(ui);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Applied Classic preset.");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_PRESET_QUEUE, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_apply_preset(ui, MZT_PRESET_QUEUE_FOCUS, true);
            mzt_ui_persist_workspace_runtime(ui);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Applied Queue Focus preset.");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_PRESET_COMPACT, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_apply_preset(ui, MZT_PRESET_COMPACT, true);
            mzt_ui_persist_workspace_runtime(ui);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Applied Compact preset.");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_MENU, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_menu_bar = !ui->layout.show_menu_bar; mzt_ui_persist_workspace_runtime(ui); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_NAV, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_nav_bar = !ui->layout.show_nav_bar; mzt_ui_persist_workspace_runtime(ui); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_ARTIST, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_artist_sidebar = !ui->layout.show_artist_sidebar; mzt_ui_persist_workspace_runtime(ui); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_ALBUM, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_album_grid = !ui->layout.show_album_grid; mzt_ui_persist_workspace_runtime(ui); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_RIGHT, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_right_sidebar = !ui->layout.show_right_sidebar; mzt_ui_persist_workspace_runtime(ui); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_STATUS, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_status_bar = !ui->layout.show_status_bar; mzt_ui_persist_workspace_runtime(ui); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_COL_ALBUM_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.col_album = !ui->layout.col_album;
            mzt_layout_sync_table_from_legacy_cols(&ui->layout);
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_COL_RATING_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.col_rating = !ui->layout.col_rating;
            mzt_layout_sync_table_from_legacy_cols(&ui->layout);
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TAB_LEFT_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            if (mzt_layout_move_tab(&ui->layout, ui->view, -1)) {
                mzt_ui_persist_workspace_runtime(ui);
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Moved %s tab left.", mzt_view_label(ui->view));
            }
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TAB_RIGHT_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            if (mzt_layout_move_tab(&ui->layout, ui->view, 1)) {
                mzt_ui_persist_workspace_runtime(ui);
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Moved %s tab right.", mzt_view_label(ui->view));
            }
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_BTN_RESET_LAYOUT, &b) && mzt_point_in_box(mx, my, &b)) {
            char err[128] = "";
            if (mzt_ui_reset_layout_to_base(ui, err, sizeof(err))) {
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Layout reset to base config.");
            } else {
                mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Layout reset to Classic defaults.");
            }
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_BTN_SAVE_LAYOUT, &b) && mzt_point_in_box(mx, my, &b)) {
            char err[128] = "";
            if (mzt_ui_save_layout_to_config(ui, err, sizeof(err))) {
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Saved .layout to config cleanly.");
            } else {
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Save failed: %s", err[0] ? err : "error");
            }
            return true;
        }
        return true;
    }

    if (ui->active_sheet == MZT_SHEET_AUTH) {
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_CLOSE, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_CARD, &b) && !mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win); return true;
        }

        /* Top bar: Check updates, Online release checks, Install input + button */
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_CHECK_UPD, &b) && mzt_point_in_box(mx, my, &b)) {
            if (ipc != NULL) (void)mzt_ipc_ext_check_updates(ipc, NULL);
            snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Checking for extension updates...");
            ui->auth_notice_is_error = false;
            return true;
        }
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
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_CAPTION);
            (void)p6_text_input_mouse_down(&ui->ext_install_input, mx - tb.x, tb.width, shift,
                                           (uint64_t)mzt_now_ms(), &geom);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_INSTALL_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            const char *src = p6_text_input_text(&ui->ext_install_input);
            if (src[0] == '\0') {
                snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Enter an extension archive path or URL first.");
                ui->auth_notice_is_error = true;
                focus_auth_sheet_input(ui, 1, win);
            } else {
                if (ipc != NULL) (void)mzt_ipc_ext_install(ipc, src);
                (void)p6_text_input_clear(&ui->ext_install_input);
                snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Installing extension...");
                ui->auth_notice_is_error = false;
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

        /* Dynamic hits inside Installed Extensions list, Connections inspector, and Sign-In panel */
        const mzt_ext_mgr_hit *mh = mzt_ext_mgr_hit_at(ui, mx, my);
        if (mh != NULL) {
            const mzt_ext_info *ext = (st != NULL && mh->ext_index >= 0 &&
                                       (size_t)mh->ext_index < st->extension_count)
                ? &st->extensions[mh->ext_index] : NULL;
            switch (mh->kind) {
            case MZT_MGR_HIT_EXT_ROW:
                ui->ext_mgr_selected = mh->ext_index;
                ui->ext_mgr_detail_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->ext_mgr_detail_smooth);
                return true;
            case MZT_MGR_HIT_EXT_TOGGLE:
                if (ipc != NULL && ext != NULL) {
                    (void)mzt_ipc_ext_set_enabled(ipc, ext->id, !ext->enabled, false);
                }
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
                    (void)mzt_ipc_ext_remove_connection(ipc, ext->id, cn->connection, cn->generation);
                }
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
        return true;
    }
    return false;
}

static void move_ctx_hover(mzt_ui *ui, int dir) {
    if (!ui->ctx_menu.open || ui->ctx_menu.count <= 0) return;
    int start = ui->ctx_menu.hover_idx;
    for (int step = 0; step < ui->ctx_menu.count; ++step) {
        int cand = (start < 0)
            ? (dir > 0 ? step : ui->ctx_menu.count - 1 - step)
            : ((start + dir * (step + 1) + ui->ctx_menu.count * 4) % ui->ctx_menu.count);
        const mzt_ctx_item *it = &ui->ctx_menu.items[cand];
        if (!it->is_sep && !it->is_header && !it->disabled) {
            ui->ctx_menu.hover_idx = cand;
            return;
        }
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

static void search_ensure_row_visible(mzt_ui *ui, int row) {
    if (ui == NULL || row < 0) return;
    int rh = mzt_ui_current_search_card_height(ui);
    double vp_h = ui->last_list_viewport_h > 40.0f ? (double)ui->last_list_viewport_h : 400.0;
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

static bool handle_search_view_nav_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod,
                                       mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ui->view != MZT_VIEW_SEARCH) return false;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
    bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    bool alt = (mod & SDL_KMOD_ALT) != 0;
    int total = search_result_count(ui, st);
    int rh = mzt_ui_current_search_card_height(ui);
    int page = ui->last_list_viewport_h > 40.0f ? (int)floorf(ui->last_list_viewport_h / (float)rh) : 5;
    if (page < 1) page = 1;

    const char *sq = p6_text_input_text(&ui->search_input);
    if (ctrl && key == SDLK_F) {
        ui->live_search_fuzzy = !ui->live_search_fuzzy;
        ui->live_search_dirty = false;
        (void)mzt_str_assign(&ui->live_search_sent, sq);
        ui->live_search_fuzzy_sent = ui->live_search_fuzzy;
        ui->live_search_req_off = 0;
        ui->search_scroll_y = 0.0;
        if (ipc != NULL) {
            mzt_ipc_search_v2(ipc, sq, ui->live_search_fuzzy, 0, 200);
        }
        mzt_ui_set_notice(ui, ui->live_search_fuzzy ? "Search mode: Fuzzy" : "Search mode: Exact");
        return true;
    }
    if (key == SDLK_ESCAPE) {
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
    if (key == SDLK_DOWN || (ctrl && key == SDLK_N)) {
        if (total > 0) {
            int cur = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
            int next = (cur < 0) ? 0 : (cur + 1);
            if (next >= total) next = total - 1;
            if (shift) {
                int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : (cur >= 0 ? cur : 0);
                mzt_sel_set_range(ui, anchor, next);
            } else {
                mzt_sel_set_single(ui, next);
            }
            search_ensure_row_visible(ui, next);
        }
        return true;
    }
    if (key == SDLK_UP || (ctrl && key == SDLK_P)) {
        if (total > 0) {
            int cur = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
            int next = (cur < 0) ? 0 : (cur - 1);
            if (next < 0) next = 0;
            if (shift) {
                int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : (cur >= 0 ? cur : 0);
                mzt_sel_set_range(ui, anchor, next);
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
        if (total > 0 && ipc != NULL) {
            int cur = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
            int row = (cur >= 0 && cur < total) ? cur : 0;
            if (!alt && ui->selected_row_count > 1) {
                const char **paths = NULL;
                size_t n = collect_selected_paths(ui, st, NULL, &paths);
                if (n > 0U) {
                    mzt_ipc_queue_append_paths(ipc, paths, n);
                    mzt_ui_set_notice(ui, "Added selected tracks to queue");
                }
                free((void *)paths);
                return true;
            }
            mzt_sel_set_single(ui, row);
            const char *path = search_result_path_at(ui, st, row);
            if (path != NULL && path[0] != '\0') {
                if (alt) {
                    mzt_ipc_play_file(ipc, path);
                } else {
                    mzt_ipc_queue_append_path(ipc, path);
                }
            }
        }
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
        ext_open_item_detail(ui, ipc, st, it);
    } else if (it->playable) {
        ext_trigger_quick_play(ui, ipc, st, item_idx);
    }
}

static void ext_ensure_vis_pos_visible(mzt_ui *ui, const mzt_ipc_state *st, int vis_pos) {
    if (ui == NULL || vis_pos < 0 || vis_pos >= ui->ext_vis_order_count) return;
    double iy = (double)ui->ext_vis_order_y[vis_pos];
    double ih = (double)ui->ext_vis_order_h[vis_pos];
    double vp_h = ui->ext_last_vp_h > 40.0f ? (double)ui->ext_last_vp_h : 400.0;
    double top_pad = (st != NULL && st->ext_in_detail && !st->ext_detail_has_shelves) ? 28.0 : 4.0;
    if (iy < ui->ext_scroll_y + top_pad) {
        ui->ext_scroll_y = iy - top_pad;
    } else if (iy + ih > ui->ext_scroll_y + vp_h - 4.0) {
        ui->ext_scroll_y = iy + ih - vp_h + 4.0;
    }
    if (ui->ext_scroll_y < 0.0) ui->ext_scroll_y = 0.0;
    if (ui->ext_scroll_y > ui->last_ext_max_scroll) ui->ext_scroll_y = ui->last_ext_max_scroll;
    mzt_smooth_cancel(&ui->ext_smooth);
}

bool mzt_ui_handle_event(mzt_ui *ui, const SDL_Event *ev, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ev == NULL || ipc == NULL) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);

    switch (ev->type) {
    case SDL_EVENT_MOUSE_MOTION: {
        float mx = ev->motion.x;
        float my = ev->motion.y;
        ui->mouse_x = mx;
        ui->mouse_y = my;

        /* 0. Active p6_text_input drag selection */
        {
            uint32_t ti_style = STYLE_SMALL;
            gishur_box ti_tb = {0};
            p6_text_input *active_ti = mzt_active_text_input(ui, &ti_style, &ti_tb);
            if (active_ti != NULL && active_ti->dragging && ti_tb.width > 1.0f) {
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, ti_style);
                (void)p6_text_input_mouse_move(active_ti, mx - ti_tb.x, ti_tb.width, &geom);
                mzt_ui_sync_cursor(ui, 3);
                return true;
            }
        }

        if (ui->dlg.active != MZT_DLG_NONE) {
            if (mzt_dialogs_handle_mouse_move(ui, mx, my)) return true;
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
            if (ui->row_drag_active && ui->has_gframe) {
                gishur_box lvb = {0};
                if (mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &lvb)) {
                    double sy = (ui->view == MZT_VIEW_QUEUE) ? ui->queue_scroll_y : ui->library_scroll_y;
                    int rh = mzt_ui_current_row_height(ui);
                    if (rh < 1) rh = 28;
                    double rel_y = (double)(my - lvb.y) + sy;
                    int drop = (int)llround(rel_y / (double)rh);
                    if (drop < 0) drop = 0;
                    if (drop > ui->last_table_total_rows) drop = ui->last_table_total_rows;
                    ui->row_drag_drop_row = drop;
                }
            }
            return true;
        }

        /* 1. Active OverlayScrollBar thumb drag */
        {
            bool sb_redraw = false;
            if (ui->list_sb.dragging) {
                double *ref = (ui->view == MZT_VIEW_QUEUE) ? &ui->queue_scroll_y
                            : (ui->view == MZT_VIEW_SEARCH ? &ui->search_scroll_y : &ui->library_scroll_y);
                (void)mzt_overlay_sb_mouse_move(&ui->list_sb, &ui->list_smooth, ref, mx, my, true, &sb_redraw);
                if (ui->view == MZT_VIEW_QUEUE) maybe_fetch_queue_slice(ui, ipc);
                return true;
            }
            if (ui->facet_sb.dragging) {
                (void)mzt_overlay_sb_mouse_move(&ui->facet_sb, &ui->facet_smooth, &ui->facet_scroll_y, mx, my, true, &sb_redraw);
                return true;
            }
            if (ui->pl_sb_sb.dragging) {
                (void)mzt_overlay_sb_mouse_move(&ui->pl_sb_sb, &ui->pl_sb_smooth,
                                                &ui->playlist_sidebar_scroll_y, mx, my, true, &sb_redraw);
                return true;
            }
            if (ui->album_sb.dragging) {
                (void)mzt_overlay_sb_mouse_move(&ui->album_sb, &ui->album_smooth, &ui->album_scroll_y, mx, my, true, &sb_redraw);
                return true;
            }
            if (ui->rs_queue_sb.dragging) {
                (void)mzt_overlay_sb_mouse_move(&ui->rs_queue_sb, &ui->rs_queue_smooth, &ui->rs_queue_scroll_y, mx, my, true, &sb_redraw);
                maybe_fetch_queue_slice(ui, ipc);
                return true;
            }
            if (ui->ext_sb.dragging) {
                (void)mzt_overlay_sb_mouse_move(&ui->ext_sb, &ui->ext_smooth, &ui->ext_scroll_y, mx, my, true, &sb_redraw);
                return true;
            }
        }

        /* 2. Active splitter drag */
        if (ui->drag_splitter != MZT_SPLIT_NONE) {
            update_splitter_drag(ui, mx, my);
            mzt_ui_sync_cursor(ui, splitter_is_horizontal_bar(ui->drag_splitter) ? 2 : 1);
            return true;
        }

        /* 3. Active NeighborColumnResizer trade drag (1:1 from drag-start solved snapshot) */
        if (ui->drag_col_handle >= 0) {
            ui->layout.track_cols = ui->drag_col_start_table;
            mzt_col_solved tmp_solved = ui->drag_col_start_solved;
            (void)mzt_columns_trade_resize(&ui->layout.track_cols, &tmp_solved,
                                           ui->drag_col_handle, mx - ui->drag_col_start_x);
            mzt_ui_sync_cursor(ui, 1);
            return true;
        }

        /* 4. Active column header drag-to-reorder with hysteresis */
        if (ui->drag_col_reorder_vis >= 0) {
            if (!ui->drag_col_reorder_active && fabsf(mx - ui->drag_col_reorder_start_x) > 8.0f) {
                ui->drag_col_reorder_active = true;
            }
            if (ui->drag_col_reorder_active) {
                int idx = ui->drag_col_reorder_vis;
                bool allow_left = (ui->drag_col_last_swap_dir != 1) || (mx <= ui->drag_col_last_swap_x - 14.0f);
                bool allow_right = (ui->drag_col_last_swap_dir != -1) || (mx >= ui->drag_col_last_swap_x + 14.0f);
                if (idx > 0 && allow_left &&
                    mx < ui->last_col_x[idx - 1] + ui->last_col_w[idx - 1] * 0.35f) {
                    int ta = ui->last_solved_cols.col_indices[idx];
                    int tb = ui->last_solved_cols.col_indices[idx - 1];
                    if (mzt_col_table_swap(&ui->layout.track_cols, ta, tb)) {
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
                } else if (idx + 1 < ui->active_col_count && allow_right &&
                           mx > ui->last_col_x[idx + 1] + ui->last_col_w[idx + 1] * 0.65f) {
                    int ta = ui->last_solved_cols.col_indices[idx];
                    int tb = ui->last_solved_cols.col_indices[idx + 1];
                    if (mzt_col_table_swap(&ui->layout.track_cols, ta, tb)) {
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
        if (ui->active_modal == MZT_MODAL_TEXT_PROMPT &&
            mzt_point_in_popup(mx, my, &ui->popup_prompt_input_rect)) {
            want_cursor = 3;
        } else if (!mzt_has_any_overlay(ui) && ui->has_gframe) {
            mzt_splitter_id hs = hit_splitter_at(ui, mx, my);
            if (hs != MZT_SPLIT_NONE) {
                ui->hover_splitter = hs;
                want_cursor = splitter_is_horizontal_bar(hs) ? 2 : 1;
            } else if (mzt_ui_is_col_table_responsive_view(ui->view)) {
                gishur_box thb = {0};
                if (mzt_find_box(&ui->last_gframe, ID_TABLE_HEADER, &thb) && mzt_point_in_box(mx, my, &thb)) {
                    int hh = mzt_columns_hit_handle(ui->last_col_x, ui->last_col_w,
                                                    ui->active_col_count, mx);
                    if (hh >= 0) {
                        ui->hover_col_handle = hh;
                        want_cursor = 1;
                    }
                }
            }
            if (want_cursor == 0) {
                uint64_t hover_id = 0ULL;
                if (mzt_ui_hit_test_node(ui, mx, my, &hover_id, NULL) &&
                    (hover_id == ID_SEARCH_BOX || hover_id == ID_EXT_SEARCH_BOX ||
                     hover_id == ID_AS_FILTER_BOX || hover_id == ID_ALBUM_FILTER_BOX ||
                     hover_id == ID_TRACK_FILTER_BOX)) {
                    want_cursor = 3;
                }
            }
        }
        mzt_ui_sync_cursor(ui, want_cursor);

        /* Hover-across menu switching while a top menu dropdown or compact picker is open */
        if (ui->active_sheet == MZT_SHEET_NONE && ui->compact_menu_open &&
            ui->popup_compact_picker_rect.visible &&
            mzt_point_in_popup(mx, my, &ui->popup_compact_picker_rect)) {
            int row = (int)floorf((my - (ui->popup_compact_picker_rect.y + 4.0f)) / 24.0f);
            if (row >= 0 && row < 10) {
                ui->compact_picker_hover = row;
                ui->open_menu_idx = row;
            }
        } else if (ui->active_sheet == MZT_SHEET_NONE && ui->open_menu_idx >= 0 &&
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
            bool only_vol_or_none = !mzt_has_any_overlay(ui) ||
                (ui->volume_popover_open && ui->active_sheet == MZT_SHEET_NONE &&
                 ui->open_menu_idx < 0 && !ui->compact_menu_open && !ui->ctx_menu.open &&
                 ui->active_modal == MZT_MODAL_NONE && !ui->diff_modal_open &&
                 !ui->ext_dropdown_open && !ui->ext_acct_popover_open && !ui->ext_dest_overflow_open &&
                 !ui->heart_menu_open && !ui->details_dialog_open &&
                 !ui->group_by_dropdown_open && !ui->album_sort_dropdown_open &&
                 !ui->files_root_dropdown_open);
            if (only_vol_or_none && ui->has_gframe) {
                gishur_box vb = {0};
                if (mzt_find_box(&ui->last_gframe, ID_BTN_VOL_ICON, &vb)) {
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
        /* Mouse Back button navigates up the Extensions detail stack */
        if (ev->button.button == SDL_BUTTON_X1) {
            if (ui->view == MZT_VIEW_EXTENSIONS && !mzt_has_any_overlay(ui)) {
                ext_navigate_back(ui, ipc, st);
                return true;
            }
            return false;
        }

        if (ev->button.button != SDL_BUTTON_LEFT) return false;
        bool handled = false;

        if (p6_text_input_mouse_up(&ui->search_input)) handled = true;
        if (p6_text_input_mouse_up(&ui->ext_search_input)) handled = true;
        if (p6_text_input_mouse_up(&ui->ext_install_input)) handled = true;
        if (p6_text_input_mouse_up(&ui->ext_signin_text_input)) handled = true;
        if (p6_text_input_mouse_up(&ui->filter_artists_input)) handled = true;
        if (p6_text_input_mouse_up(&ui->filter_albums_input)) handled = true;
        if (p6_text_input_mouse_up(&ui->filter_tracks_input)) handled = true;
        if (p6_text_input_mouse_up(&ui->modal_text_input)) handled = true;
        if (mzt_dialogs_handle_mouse_up(ui)) handled = true;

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
            if (active && src >= 0 && drop >= 0 && drop != src && drop != src + 1) {
                if (dv == MZT_VIEW_QUEUE) {
                    const char *occ = "";
                    for (int s = 0; s < ui->vis_row_count; ++s) {
                        if (ui->vis_rows[s].global_index == src) {
                            occ = ui->vis_rows[s].occurrence_id;
                            break;
                        }
                    }
                    if (occ[0] == '\0' && st != NULL) {
                        const mzt_track *qt = mzt_ipc_queue_item_at(st, src);
                        if (qt != NULL) occ = qt->occurrence_id;
                    }
                    mzt_ipc_queue_move(ipc, occ, src, drop);
                    int new_pos = (drop > src) ? (drop - 1) : drop;
                    mzt_sel_set_single(ui, new_pos);
                    mzt_ui_set_notice(ui, "Reordered queue track");
                } else if (dv == MZT_VIEW_PLAYLISTS && !ui->selected_is_snapshot) {
                    (void)commit_playlist_row_reorder(ui, ipc, src, drop);
                }
                handled = true;
            }
        }

        if (mzt_overlay_sb_mouse_up(&ui->list_sb)) handled = true;
        if (mzt_overlay_sb_mouse_up(&ui->facet_sb)) handled = true;
        if (mzt_overlay_sb_mouse_up(&ui->pl_sb_sb)) handled = true;
        if (mzt_overlay_sb_mouse_up(&ui->album_sb)) handled = true;
        if (mzt_overlay_sb_mouse_up(&ui->rs_queue_sb)) handled = true;
        if (mzt_overlay_sb_mouse_up(&ui->ext_sb)) handled = true;

        if (ui->drag_splitter != MZT_SPLIT_NONE) {
            commit_splitter_drag(ui);
            mzt_ui_sync_cursor(ui, 0);
            handled = true;
        }
        if (ui->drag_col_handle >= 0) {
            ui->drag_col_handle = -1;
            mzt_ui_sync_cursor(ui, 0);
            mzt_ui_persist_workspace_runtime(ui);
            handled = true;
        }
        if (ui->drag_col_reorder_vis >= 0) {
            bool moved = ui->drag_col_reorder_active;
            ui->drag_col_reorder_vis = -1;
            ui->drag_col_reorder_active = false;
            ui->drag_col_last_swap_dir = 0;
            if (moved) mzt_ui_persist_workspace_runtime(ui);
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
                /* Execute normal tab click when not dragged */
                mzt_view target = (mzt_view)tv_i;
                if (target == MZT_VIEW_LIBRARY && ui->view == MZT_VIEW_LIBRARY) {
                    ui->library_music_explorer = !ui->library_music_explorer;
                    mzt_ui_persist_workspace_runtime(ui);
                } else if (target == MZT_VIEW_FILES && ui->view == MZT_VIEW_FILES) {
                    ui->files_freeroam = !ui->files_freeroam;
                    ui->files_current_path[0] = '\0';
                    mzt_ui_persist_workspace_runtime(ui);
                } else {
                    ui->view = target;
                }
                mzt_sel_clear(ui);
                set_lib_filter_focus(ui, -1, win);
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
                double dx = fabsf(wx) > 0.01f ? ((double)wx * 72.0) : (-(double)wy * 120.0);
                double cur_sx = mzt_ext_sec_get_scroll_x(ui, csec);
                double max_sx = mzt_ext_sec_get_max_scroll_x(ui, csec);
                mzt_ext_sec_set_scroll_x(ui, csec, cur_sx + dx, max_sx);
                return true;
            }
        }
        return mzt_ui_handle_wheel(ui, ev->wheel.mouse_x, ev->wheel.mouse_y, wy, ctrl, is_precise, ipc);
    }

    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        float mx = ev->button.x;
        float my = ev->button.y;
        ui->mouse_x = mx;
        ui->mouse_y = my;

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
                if (rhit == ID_BTN_VOL_ICON) { ui->volume_popover_open = !ui->volume_popover_open; return true; }
            }
            return mzt_ui_open_context_menu_at(ui, mx, my, st);
        }

        /* Mouse Back button navigates up the Extensions detail stack */
        if (ev->button.button == SDL_BUTTON_X1) {
            if (ui->view == MZT_VIEW_EXTENSIONS && !mzt_has_any_overlay(ui)) {
                ext_navigate_back(ui, ipc, st);
                return true;
            }
            return false;
        }

        if (ev->button.button != SDL_BUTTON_LEFT) return false;

        if (ui->active_sheet != MZT_SHEET_NONE) {
            return handle_sheet_pointer_down(ui, mx, my, ipc, win);
        }
        if (ui->dlg.active != MZT_DLG_NONE) {
            return mzt_dialogs_handle_pointer_down(ui, mx, my, ipc, win);
        }
        if (handle_floating_popups_click(ui, mx, my, ipc, win)) {
            return true;
        }
        if (!ui->has_gframe) return false;

        /* Check Splitter handle drag BEFORE OverlayScrollBar so scrollbar ghost zones never steal splitter grabs */
        mzt_splitter_id hit_sp = hit_splitter_at(ui, mx, my);
        if (hit_sp != MZT_SPLIT_NONE) {
            begin_splitter_drag(ui, hit_sp, mx, my);
            mzt_ui_sync_cursor(ui, splitter_is_horizontal_bar(hit_sp) ? 2 : 1);
            return true;
        }

        /* Check OverlayScrollBar thumb drag or track click-jump */
        {
            double *list_ref = (ui->view == MZT_VIEW_QUEUE) ? &ui->queue_scroll_y
                             : (ui->view == MZT_VIEW_SEARCH ? &ui->search_scroll_y : &ui->library_scroll_y);
            if (mzt_overlay_sb_mouse_down(&ui->list_sb, &ui->list_smooth, list_ref, mx, my)) {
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
                maybe_fetch_queue_slice(ui, ipc);
                return true;
            }
            if (ui->view == MZT_VIEW_EXTENSIONS &&
                mzt_overlay_sb_mouse_down(&ui->ext_sb, &ui->ext_smooth, &ui->ext_scroll_y, mx, my)) {
                return true;
            }
        }

        /* Check Table Header handle resize or column reorder */
        if (mzt_ui_is_col_table_responsive_view(ui->view)) {
            gishur_box thb = {0};
            if (mzt_find_box(&ui->last_gframe, ID_TABLE_HEADER, &thb) && mzt_point_in_box(mx, my, &thb)) {
                int hh = mzt_columns_hit_handle(ui->last_col_x, ui->last_col_w, ui->active_col_count, mx);
                if (hh >= 0) {
                    ui->drag_col_handle = hh;
                    ui->drag_col_start_x = mx;
                    ui->drag_col_start_table = ui->layout.track_cols;
                    ui->drag_col_start_solved = ui->last_solved_cols;
                    mzt_ui_sync_cursor(ui, 1);
                    return true;
                }
                for (int c = 0; c < ui->active_col_count; ++c) {
                    if (mx >= ui->last_col_x[c] && mx <= ui->last_col_x[c] + ui->last_col_w[c]) {
                        ui->drag_col_reorder_vis = c;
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
        if (!mzt_ui_hit_test_node(ui, mx, my, &hit_id, &hit_rect)) {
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
            set_ext_search_focus(ui, true, win);
            gishur_box tb = ui->last_ext_search_text_box;
            if (tb.width <= 1.0f) {
                tb = (gishur_box){hit_rect.x + 8.0f, hit_rect.y, hit_rect.width - 16.0f, hit_rect.height,
                                  gishur_attach_idx_invalid(), 0U};
            }
            bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            (void)p6_text_input_mouse_down(&ui->ext_search_input, mx - tb.x, tb.width, shift,
                                           (uint64_t)mzt_now_ms(), &geom);
            mzt_sync_text_input_mode(ui, win);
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

        /* NavigationBar tabs (arm drag-to-reorder; click executes on mouse-up, chevron opens immediately) */
        if (hit_id >= ID_NAV_TAB_BASE && hit_id < ID_NAV_TAB_BASE + MZT_NAV_TAB_COUNT) {
            mzt_view target = (mzt_view)(hit_id - ID_NAV_TAB_BASE);
            if (target == MZT_VIEW_EXTENSIONS && mx >= hit_rect.x + hit_rect.width - 22.0f) {
                ui->ext_dropdown_open = !ui->ext_dropdown_open;
                return true;
            }
            ui->drag_tab_view = (int)target;
            ui->drag_tab_start_x = mx;
            ui->drag_tab_active = false;
            ui->drag_tab_last_swap_dir = 0;
            return true;
        }

        /* PlayerBar controls */
        if (hit_id == ID_PB_DETAILS_BTN) {
            mzt_close_all_popups(ui);
            ui->details_dialog_open = true;
            if (st != NULL && st->conn == MZT_CONN_CONNECTED) {
                const mzt_cat_track *act = mzt_resolve_active_track(ui, st);
                const char *dp = st->current_path[0] ? st->current_path
                               : (act != NULL ? act->path : "");
                if (dp[0] != '\0') mzt_ipc_fetch_track_details(ipc, dp);
            }
            return true;
        }
        if (hit_id == ID_STATUS_LAYOUT) {
            mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win);
            return true;
        }
        if (hit_id == ID_PB_FAV_BTN) {
            if (mx >= hit_rect.x + 28.0f) {
                ui->heart_menu_open = !ui->heart_menu_open;
            } else {
                ui->track_preference = (ui->track_preference > 0) ? 0 : 1;
                mzt_ipc_prefer_track(ipc, NULL, ui->track_preference > 0 ? "like" : "clear");
            }
            return true;
        }
        if (hit_id == ID_PB_DISLIKE_BTN) {
            ui->track_preference = 0;
            mzt_ipc_prefer_track(ipc, NULL, "clear");
            return true;
        }
        if (hit_id == ID_BTN_PLAY) { mzt_ipc_play_pause(ipc); return true; }
        if (hit_id == ID_BTN_PREV) { mzt_ipc_prev(ipc); return true; }
        if (hit_id == ID_BTN_NEXT) { mzt_ipc_next(ipc); return true; }
        if (hit_id == ID_BTN_SHUFFLE) { cycle_shuffle(ui, ipc, false); return true; }
        if (hit_id == ID_BTN_REPEAT) { cycle_repeat(ui, ipc, false); return true; }
        if (hit_id == ID_BTN_RADIO_IND) {
            mzt_ipc_radio_toggle(ipc, NULL, st != NULL ? st->current_path : NULL);
            return true;
        }
        if (hit_id == ID_BTN_VOL_ICON) {
            double cur = (st != NULL && (st->conn == MZT_CONN_CONNECTED || st->conn == MZT_CONN_DEMO))
                ? st->volume_percent : ui->volume_numeric.value;
            double next_v = (cur > 0.5) ? 0.0 : (ui->last_nonzero_volume > 1.0 ? ui->last_nonzero_volume : 76.0);
            if (cur > 0.5) ui->last_nonzero_volume = cur;
            (void)p6_numeric_set_value(&ui->volume_numeric, next_v);
            ui->last_synced_volume = next_v;
            mzt_ipc_volume(ipc, next_v);
            return true;
        }
        if (hit_id == ID_PB_RATING_STRIP) {
            int half_step = (int)floorf((mx - (hit_rect.x + 5.0f)) / 9.0f) + 1;
            if (half_step < 1) half_step = 1;
            if (half_step > 10) half_step = 10;
            const mzt_cat_track *act = mzt_resolve_active_track(ui, st);
            if (act != NULL) cat_set_rating(&ui->catalog, act->title, half_step * 10);
            mzt_ipc_rate_track(ipc, NULL, half_step * 10, false);
            return true;
        }
        if (hit_id == ID_SEEK_TRACK && hit_rect.width > 1.0f) {
            double frac = (double)(mx - hit_rect.x) / (double)hit_rect.width;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            ui->seek_dragging = true;
            ui->seek_drag_ratio = frac;
            return true;
        }

        /* Queue & RightSidebar controls */
        if (hit_id == ID_CHK_AUTOPLAY || hit_id == ID_RS_AUTOPLAY) {
            ui->autoplay_enabled = !ui->autoplay_enabled;
            mzt_ipc_queue_set_autoplay(ipc, ui->autoplay_enabled);
            mzt_ui_set_notice(ui, ui->autoplay_enabled ? "Autoplay enabled" : "Autoplay disabled");
            return true;
        }
        if (hit_id == ID_CHK_LIVE_MIRROR) {
            ui->queue_live_mirror = !ui->queue_live_mirror;
            mzt_ipc_set_live_mirror(ipc, ui->queue_live_mirror);
            return true;
        }
        if (hit_id == ID_BTN_LOAD_MORE) {
            mzt_ipc_queue_load_more(ipc);
            mzt_ui_set_notice(ui, "Loading more tracks...");
            return true;
        }
        if (hit_id == ID_BTN_QUEUE_DIFF) {
            mzt_close_all_popups(ui);
            ui->active_modal = MZT_MODAL_QUEUE_DIFF;
            ui->diff_modal_open = true;
            ui->diff_modal_scroll_y = 0.0;
            mzt_ipc_fetch_queue_playlist_diff(ipc);
            return true;
        }

        /* Files toolbar mode switcher, root selector, and Up button */
        if (hit_id == ID_FILES_MODE_LIB) {
            if (ui->files_freeroam) {
                ui->files_freeroam = false;
                ui->files_current_path[0] = '\0';
                ui->live_files_dir_sent[0] = '\0';
                ui->files_root_dropdown_open = false;
                mzt_sel_clear(ui);
                ui->library_scroll_y = 0.0;
                mzt_ui_persist_workspace_runtime(ui);
            }
            return true;
        }
        if (hit_id == ID_FILES_MODE_SYS) {
            if (!ui->files_freeroam) {
                ui->files_freeroam = true;
                ui->files_current_path[0] = '\0';
                ui->live_files_dir_sent[0] = '\0';
                ui->files_root_dropdown_open = false;
                mzt_sel_clear(ui);
                ui->library_scroll_y = 0.0;
                mzt_ui_persist_workspace_runtime(ui);
            }
            return true;
        }
        if (hit_id == ID_FILES_ROOT_BTN) {
            bool was_open = ui->files_root_dropdown_open;
            mzt_close_all_popups(ui);
            ui->files_root_dropdown_open = !was_open;
            ui->files_root_scroll_y = 0.0;
            if (ui->files_root_dropdown_open && st != NULL && st->conn == MZT_CONN_CONNECTED && !st->files_roots_loaded) {
                mzt_ipc_fetch_files_roots(ipc);
            }
            return true;
        }
        if (hit_id == ID_BTN_FILES_UP) {
            if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->files_loaded) {
                cat_copy(ui->files_current_path, sizeof(ui->files_current_path), st->files_parent_directory);
            } else if (!ui->files_freeroam) {
                char *sl = strrchr(ui->files_current_path, '/');
                if (sl != NULL) *sl = '\0';
            } else {
                if (strcmp(ui->files_current_path, "/") != 0) {
                    char *sl = strrchr(ui->files_current_path, '/');
                    if (sl == ui->files_current_path) ui->files_current_path[1] = '\0';
                    else if (sl != NULL) *sl = '\0';
                }
            }
            mzt_sel_clear(ui);
            return true;
        }

        /* History & Scrobblers controls */
        if (hit_id == ID_HIST_TAB_LOG) { ui->history_subtab = 0; mzt_sel_clear(ui); return true; }
        if (hit_id == ID_HIST_TAB_SCROB) { ui->history_subtab = 1; mzt_sel_clear(ui); return true; }
        if (hit_id == ID_HIST_DEST_BTN) {
            int max_dest = (st != NULL && st->conn == MZT_CONN_CONNECTED && st->scrobblers_loaded)
                ? ((int)st->scrobbler_count + 1) : 4;
            if (max_dest < 1) max_dest = 1;
            ui->history_dest_filter = (ui->history_dest_filter + 1) % max_dest;
            return true;
        }
        if (ui->view == MZT_VIEW_HISTORY && ui->history_subtab == 0 &&
            hit_id >= ID_HIST_BTN_BASE && hit_id < ID_HIST_BTN_BASE + 5U) {
            int hact = (int)(hit_id - ID_HIST_BTN_BASE);
            if (hact == 0) {
                int row = (ui->focused_row >= 0) ? ui->focused_row : (ui->selected_row >= 0 ? ui->selected_row : 0);
                if (play_row_in_active_view(ui, ipc, row)) {
                    mzt_ui_set_notice(ui, "Playing history track");
                }
            } else if (hact == 1) {
                int fb = (ui->focused_row >= 0) ? ui->focused_row : (ui->selected_row >= 0 ? ui->selected_row : 0);
                const char *fb_path = resolve_row_path(ui, st, fb);
                const char **paths = NULL;
                size_t n = collect_selected_paths(ui, st, fb_path, &paths);
                if (n > 0U) {
                    mzt_ipc_queue_append_paths(ipc, paths, n);
                    mzt_ui_set_notice(ui, n > 1U ? "Added selected history tracks to queue" : "Added to queue");
                }
                free((void *)paths);
            } else if (hact == 2) {
                if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->history_has_more && !st->history_loading) {
                    const char *dest_id = "";
                    if (ui->history_dest_filter > 0 && (size_t)(ui->history_dest_filter - 1) < st->scrobbler_count) {
                        dest_id = st->scrobblers[ui->history_dest_filter - 1].id;
                    }
                    int next_off = (int)st->history_count;
                    ui->live_history_req_off = next_off;
                    mzt_ipc_fetch_history(ipc, next_off, 200, "", dest_id);
                    mzt_ui_set_notice(ui, "Loading more history...");
                } else {
                    mzt_ui_set_notice(ui, "All history entries loaded");
                }
            } else if (hact == 3) {
                mzt_close_all_popups(ui);
                mzt_ipc_fetch_history_stats(ipc);
                ui->active_modal = MZT_MODAL_HISTORY_STATS;
            } else if (hact == 4) {
                ui->live_history_requested = false;
                ui->live_history_req_off = 0;
                mzt_ui_set_notice(ui, "Refreshing history");
            }
            return true;
        }
        if (ui->view == MZT_VIEW_HISTORY && ui->history_subtab == 1) {
            if (hit_id == ID_HIST_BTN_BASE + 0U) {
                mzt_dialogs_open_scrobble_creds(ui, NULL, ipc, win);
                return true;
            }
            if (hit_id == ID_HIST_BTN_BASE + 1U) {
                ui->scrobbler_offline_mode = !ui->scrobbler_offline_mode;
                (void)mzt_ipc_scrobblers_set_offline(ipc, ui->scrobbler_offline_mode);
                return true;
            }
            if (hit_id == ID_HIST_BTN_BASE + 2U) {
                (void)mzt_ipc_scrobbler_lastfm_auth_begin(ipc);
                char url[512] = "";
                mzt_ipc_scrobbler_take_auth_url(ipc, url, sizeof(url));
                if (url[0] != '\0') (void)SDL_OpenURL(url);
                return true;
            }
            if (hit_id == ID_SCROB_BF_SVC) {
                ui->scrobbler_backfill_svc_idx = (ui->scrobbler_backfill_svc_idx + 1) % 2;
                return true;
            }
            if (hit_id == ID_SCROB_BF_START) {
                const char *svc = ui->scrobbler_backfill_svc_idx == 1 ? "lastfm" : "listenbrainz";
                (void)mzt_ipc_scrobbler_backfill_start(ipc, svc);
                return true;
            }
            if (hit_id == ID_SCROB_BF_CANCEL) {
                (void)mzt_ipc_scrobbler_backfill_cancel(ipc);
                return true;
            }
            if (hit_id == ID_SCROB_BF_RESET) {
                const char *svc = ui->scrobbler_backfill_svc_idx == 1 ? "lastfm" : "listenbrainz";
                (void)mzt_ipc_scrobbler_backfill_reset(ipc, svc);
                return true;
            }
            if (hit_id >= ID_SCROB_ROW_BASE) {
                uint64_t soff = hit_id - ID_SCROB_ROW_BASE;
                int r = (int)(soff / 10ULL);
                int col = (int)(soff % 10ULL);
                if (st != NULL && r >= 0 && (size_t)r < st->scrobbler_count) {
                    const mzt_scrobbler_dest *sd = &st->scrobblers[r];
                    if (col == 1) {
                        (void)mzt_ipc_scrobbler_set_enabled(ipc, sd->id, !sd->enabled);
                    } else if (col == 4) {
                        mzt_dialogs_open_scrobble_creds(ui, sd, ipc, win);
                    } else if (col == 7) {
                        (void)mzt_ipc_scrobbler_test(ipc, sd->id);
                    } else if (col == 8 && !sd->reserved) {
                        (void)mzt_ipc_scrobbler_remove(ipc, sd->id);
                    }
                }
                return true;
            }
        }

        /* Extension Catalogue controls (strictly guarded by MZT_VIEW_EXTENSIONS) */
        if (ui->view == MZT_VIEW_EXTENSIONS) {
            if (hit_id == ID_EXT_BACK) {
                ext_navigate_back(ui, ipc, st);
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
                (void)p6_text_input_clear(&ui->ext_search_input);
                mzt_ext_nav_clear(ui);
                ui->ext_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->ext_smooth);
                if (st != NULL && st->ext_route_open) {
                    const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest
                                    : (st->ext_destination[0] != '\0' ? st->ext_destination : "home");
                    (void)mzt_ipc_ext_catalogue_browse(ipc, dst, NULL);
                }
                set_ext_search_focus(ui, true, win);
                return true;
            }
            if (hit_id == ID_EXT_SEARCH_BTN) {
                const char *eq = p6_text_input_text(&ui->ext_search_input);
                mzt_ext_nav_clear(ui);
                ui->ext_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->ext_smooth);
                if (st != NULL && st->ext_route_open) {
                    if (eq[0] != '\0') {
                        (void)mzt_ipc_ext_catalogue_search(ipc, eq, NULL);
                    } else {
                        const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest
                                        : (st->ext_destination[0] != '\0' ? st->ext_destination : "home");
                        (void)mzt_ipc_ext_catalogue_browse(ipc, dst, NULL);
                    }
                }
                return true;
            }
            if (hit_id == ID_EXT_ACCT_BTN) {
                bool was_open = ui->ext_acct_popover_open;
                mzt_close_all_popups(ui);
                ui->ext_acct_popover_open = !was_open;
                if (ui->ext_acct_popover_open && st != NULL && st->conn == MZT_CONN_CONNECTED) {
                    const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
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
                    open_ext_hub_overflow_menu(ui, mb.x, mb.y + mb.height + 2.0f, st);
                } else {
                    open_ext_hub_overflow_menu(ui, mx, my, st);
                }
                return true;
            }
            if (hit_id == ID_EXT_NEXT_PAGE) {
                ext_paginate_cursor(ui, ipc, st, st != NULL ? st->ext_next_cursor : "");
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
                    if (eh->index < 0) {
                        mzt_ext_nav_clear(ui);
                        ui->ext_scroll_y = 0.0;
                        mzt_smooth_cancel(&ui->ext_smooth);
                        mzt_ext_sel_clear(ui);
                        ui->ext_sort_col = MZT_CK_TRACK;
                        ui->ext_sort_desc = false;
                        ui->ext_auto_paginated_cursor[0] = '\0';
                        if (st != NULL && st->ext_route_open) {
                            const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest
                                            : (st->ext_destination[0] != '\0' ? st->ext_destination : "home");
                            (void)mzt_ipc_ext_catalogue_browse(ipc, dst, NULL);
                        }
                    } else if (eh->index < ui->ext_nav_count) {
                        mzt_ext_nav_truncate(ui, eh->index + 1);
                        const mzt_ext_nav_entry *top = &ui->ext_nav_stack[eh->index];
                        ui->ext_scroll_y = 0.0;
                        mzt_smooth_cancel(&ui->ext_smooth);
                        mzt_ext_sel_clear(ui);
                        ui->ext_sort_col = MZT_CK_TRACK;
                        ui->ext_sort_desc = false;
                        ui->ext_auto_paginated_cursor[0] = '\0';
                        if (st != NULL && st->ext_route_open && top->key[0] != '\0') {
                            (void)mzt_ipc_ext_catalogue_detail(ipc, top->service, top->item_type,
                                                               top->key, top->kind);
                        }
                    }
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
                case MZT_EXT_HIT_CAROUSEL_PREV: {
                    double cur_sx = mzt_ext_sec_get_scroll_x(ui, eh->index);
                    double max_sx = mzt_ext_sec_get_max_scroll_x(ui, eh->index);
                    mzt_ext_sec_set_scroll_x(ui, eh->index, cur_sx - 420.0, max_sx);
                    return true;
                }
                case MZT_EXT_HIT_CAROUSEL_NEXT: {
                    double cur_sx = mzt_ext_sec_get_scroll_x(ui, eh->index);
                    double max_sx = mzt_ext_sec_get_max_scroll_x(ui, eh->index);
                    mzt_ext_sec_set_scroll_x(ui, eh->index, cur_sx + 420.0, max_sx);
                    return true;
                }
                case MZT_EXT_HIT_EMPTY_RESTORE_SHELVES:
                    ui->active_modal = MZT_MODAL_EXT_CUSTOMIZE_SHELVES;
                    return true;
                case MZT_EXT_HIT_SEC_LOAD_MORE:
                    if (st != NULL && eh->index >= 0 && (size_t)eh->index < st->ext_section_count) {
                        ext_paginate_cursor(ui, ipc, st, st->ext_sections[eh->index].next_cursor);
                    }
                    return true;
                case MZT_EXT_HIT_PAGE_LOAD_MORE:
                    ext_paginate_cursor(ui, ipc, st, st != NULL ? st->ext_next_cursor : "");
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
                        if (st->ext_items[eh->index].rating == new_rating) new_rating = 0;
                        mzt_ipc_ext_item_set_rating(ipc, eh->index, new_rating);
                        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
                        const char *eid = (st->ext_active_id[0] != '\0') ? st->ext_active_id
                                        : (aext != NULL ? aext->id : "");
                        const char *dk = st->ext_items[eh->index].delivering_key[0] != '\0'
                            ? st->ext_items[eh->index].delivering_key : st->ext_items[eh->index].key;
                        char uri[512];
                        mzt_ext_format_media_uri(eid, dk, uri, sizeof(uri));
                        if (uri[0] != '\0') {
                            (void)mzt_ipc_rate_track(ipc, uri, new_rating, new_rating == 0);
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
                                          st->playlists[ui->selected_playlist].core_id, 0);
                } else if (is_snap && skey[0] != '\0') {
                    mzt_ipc_snapshot_restore(ipc, skey, -1);
                }
            } else if (act == 1) {
                open_text_prompt_modal(ui, MZT_PROMPT_NEW_PLAYLIST, "New Playlist",
                                       "Enter a name for the new playlist:", "Playlist name",
                                       "Create", "", false, 0, NULL, win);
            } else if (act == 2) {
                if (!is_snap && st != NULL && ui->selected_playlist >= 0 &&
                    (size_t)ui->selected_playlist < st->playlist_count) {
                    open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename Playlist",
                                           "Enter a new name for this playlist:", "Playlist name",
                                           "Rename", st->playlists[ui->selected_playlist].name, true,
                                           st->playlists[ui->selected_playlist].id,
                                           st->playlists[ui->selected_playlist].core_id, win);
                } else if (!is_snap && ui->selected_playlist >= 0 && ui->selected_playlist < 5) {
                    open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename Playlist",
                                           "Enter a new name for this playlist:", "Playlist name",
                                           "Rename", mzt_demo_playlist_name(ui->selected_playlist), true,
                                           (int64_t)(ui->selected_playlist + 1), NULL, win);
                }
            } else if (act == 3) {
                if (!is_snap && st != NULL && ui->selected_playlist >= 0 &&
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

        /* Uncapped scrollable Playlists & 3-group Saved Queues sidebar */
        if (ui->view == MZT_VIEW_PLAYLISTS &&
            hit_id >= ID_PL_SB_ROW_BASE && hit_id < ID_PL_SB_ROW_BASE + (uint64_t)ui->vis_pl_sb_count) {
            int slot = (int)(hit_id - ID_PL_SB_ROW_BASE);
            int eidx = ui->vis_pl_sb_indices[slot];
            if (eidx >= 0 && eidx < ui->pl_sb_count) {
                const mzt_pl_sb_entry *ent = &ui->pl_sb_entries[eidx];
                if (ent->kind == MZT_PL_SB_GROUP_HDR) {
                    if (ent->index >= 0 && ent->index < 3) {
                        ui->saved_queue_group_open[ent->index] = !ui->saved_queue_group_open[ent->index];
                    }
                } else if (ent->kind == MZT_PL_SB_PLAYLIST) {
                    ui->selected_is_snapshot = false;
                    ui->selected_playlist = ent->index;
                    ui->selected_snapshot_key[0] = '\0';
                    mzt_sel_clear(ui);
                    ui->library_scroll_y = 0.0;
                } else if (ent->kind == MZT_PL_SB_SNAPSHOT) {
                    ui->selected_is_snapshot = true;
                    ui->selected_playlist = ent->index;
                    cat_copy(ui->selected_snapshot_key, sizeof(ui->selected_snapshot_key), ent->key);
                    mzt_sel_clear(ui);
                    ui->library_scroll_y = 0.0;
                    if (ent->key[0] != '\0') {
                        cat_copy(ui->live_snapshot_key_sent, sizeof(ui->live_snapshot_key_sent), ent->key);
                        mzt_ipc_fetch_queue_snapshot_tracks(ipc, ent->key, 0, 0);
                    }
                }
            }
            return true;
        }

        /* AlbumGrid tiles */
        if (ui->view == MZT_VIEW_LIBRARY &&
            hit_id >= ID_ALBUM_TILE_BASE && hit_id < ID_ALBUM_TILE_BASE + (uint64_t)ui->vis_album_count) {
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
                    float star_x0 = floorf(tile_b.x + (tile_b.width - 78.0f) * 0.5f);
                    int half_step = (int)floorf((mx - star_x0) / 8.0f) + 1;
                    if (half_step >= 1 && half_step <= 10) {
                        ui->catalog.albums[aidx].avg_rating = half_step * 10;
                        mzt_ipc_rate_album(ipc, al->artist, al->album, half_step * 10, false);
                        return true;
                    }
                }
                const char *alb = al->album;
                const char *akey = al->selection_key;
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
            int dt = (int)(hit_id - ID_EXPLORER_ROW_BASE);
            if (ev->button.clicks >= 2) {
                if (ui->vis_drawer_rows[dt].occurrence_id[0] != '\0' || ui->vis_drawer_rows[dt].global_index >= 0) {
                    mzt_ipc_queue_jump(ipc, ui->vis_drawer_rows[dt].occurrence_id, ui->vis_drawer_rows[dt].global_index);
                } else if (ui->vis_drawer_rows[dt].path[0] != '\0') {
                    mzt_ipc_play_file(ipc, ui->vis_drawer_rows[dt].path);
                }
            }
            return true;
        }

        /* RightSidebar compact queue rows */
        if (hit_id >= ID_RS_QUEUE_ROW_BASE && hit_id < ID_RS_QUEUE_ROW_BASE + (uint64_t)ui->vis_rs_row_count) {
            int i = (int)(hit_id - ID_RS_QUEUE_ROW_BASE);
            if (ev->button.clicks >= 2) {
                mzt_ipc_queue_jump(ipc, ui->vis_rs_rows[i].occurrence_id, ui->vis_rs_rows[i].global_index);
            }
            return true;
        }

        /* Main table / Search / Files rows (single click selects / arms drag; double click plays or navigates) */
        if (ui->vis_row_count > 0 && hit_id >= ID_ROW_BASE && hit_id < ID_ROW_BASE + (uint64_t)ui->vis_row_count * 16ULL) {
            uint64_t off = hit_id - ID_ROW_BASE;
            int slot = (int)(off / 16ULL);
            int col_off = (int)(off % 16ULL);
            bool is_dbl = (ev->button.clicks >= 2);
            SDL_Keymod row_mods = SDL_GetModState();
            bool row_ctrl = (row_mods & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
            bool row_shift = (row_mods & SDL_KMOD_SHIFT) != 0;
            if (slot >= 0 && slot < ui->vis_row_count) {
                int gidx = ui->vis_rows[slot].global_index;
                if (ui->view == MZT_VIEW_FILES) {
                    if (gidx >= 0 && gidx < ui->files_entry_count) {
                        if (ui->files_entries[gidx].is_dir) {
                            if (is_dbl) {
                                cat_copy(ui->files_current_path, sizeof(ui->files_current_path),
                                         ui->files_entries[gidx].full_path);
                                mzt_sel_clear(ui);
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
                if (ui->view == MZT_VIEW_LIBRARY) ui->lib_last_panel = 2;
                if (ui->rating_col_slot >= 0 && col_off == ui->rating_col_slot + 1) {
                    gishur_box cell_b = {0};
                    float cell_x = mzt_find_box(&ui->last_gframe, hit_id, &cell_b) ? cell_b.x : hit_rect.x;
                    int half_step = (int)floorf((mx - (cell_x + 6.0f)) / 9.0f) + 1;
                    if (half_step < 1) half_step = 1;
                    if (half_step > 10) half_step = 10;
                    cat_set_rating(&ui->catalog, ui->vis_rows[slot].title, half_step * 10);
                    mzt_ipc_rate_track(ipc, ui->vis_rows[slot].path, half_step * 10, false);
                    return true;
                }
                if (!is_dbl) {
                    if (row_shift) {
                        int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : gidx;
                        mzt_sel_set_range(ui, anchor, gidx);
                    } else if (row_ctrl) {
                        mzt_sel_toggle(ui, gidx);
                    } else {
                        mzt_sel_set_single(ui, gidx);
                        if (ui->view == MZT_VIEW_QUEUE ||
                            (ui->view == MZT_VIEW_PLAYLISTS && !ui->selected_is_snapshot)) {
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
                    if (ui->selected_is_snapshot) {
                        const char *skey = ui->selected_snapshot_key;
                        if (skey[0] == '\0' && ui->selected_playlist >= 0 &&
                            (size_t)ui->selected_playlist < st->snapshot_count) {
                            skey = st->snapshots[ui->selected_playlist].key;
                        }
                        if (skey[0] != '\0') {
                            mzt_ipc_snapshot_restore(ipc, skey, gidx);
                        }
                    } else if (ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
                        mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                              st->playlists[ui->selected_playlist].core_id, gidx);
                    }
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
        if (ui->active_sheet == MZT_SHEET_AUTH) {
            if (ui->auth_password.focused) {
                p6_status ps = p6_password_insert_utf8(&ui->auth_password, ev->text.text, add);
                if (ps == P6_ERR_NO_CAPACITY) {
                    snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                             "Token buffer reached capacity (%zu bytes).", sizeof(ui->auth_token_buf));
                    ui->auth_notice_is_error = true;
                }
                return true;
            }
            if (ui->ext_install_input.focused) {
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
            return false;
        }
        if (ui->active_sheet == MZT_SHEET_SETTINGS) {
            if (ui->volume_numeric.focused) {
                if (!ui->volume_numeric.editing) (void)p6_numeric_set_text(&ui->volume_numeric, ev->text.text, add);
                else (void)p6_numeric_insert_utf8(&ui->volume_numeric, ev->text.text, add);
                return true;
            }
            if (ui->slice_numeric.focused) {
                if (!ui->slice_numeric.editing) (void)p6_numeric_set_text(&ui->slice_numeric, ev->text.text, add);
                else (void)p6_numeric_insert_utf8(&ui->slice_numeric, ev->text.text, add);
                return true;
            }
            return false;
        }
        if (ui->dlg.active != MZT_DLG_NONE) {
            return mzt_dialogs_handle_text_input(ui, ev->text.text, add);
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
            mzt_sel_set_single(ui, 0);
            ui->search_scroll_y = 0.0;
            ui->live_search_dirty = true;
            ui->live_search_dirty_ms = mzt_now_ms();
        }
        mzt_sync_text_input_mode(ui, win);
        return true;
    }

    case SDL_EVENT_KEY_DOWN: {
        SDL_Keycode key = ev->key.key;
        SDL_Keymod mod = ev->key.mod;
        bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
        bool shift = (mod & SDL_KMOD_SHIFT) != 0;

        if (ctrl && !shift && key == SDLK_COMMA) {
            mzt_ui_set_sheet(ui, ui->active_sheet == MZT_SHEET_SETTINGS ? MZT_SHEET_NONE : MZT_SHEET_SETTINGS, win);
            return true;
        }
        if (ctrl && shift && key == SDLK_A) {
            mzt_ui_set_sheet(ui, ui->active_sheet == MZT_SHEET_AUTH ? MZT_SHEET_NONE : MZT_SHEET_AUTH, win);
            return true;
        }
        if (ctrl && shift && key == SDLK_T) {
            mzt_ui_set_theme(ui, ui->layout.theme == MZT_THEME_LIGHT ? MZT_THEME_DARK : MZT_THEME_LIGHT);
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }

        if (ui->active_sheet == MZT_SHEET_SETTINGS) {
            p6_key_event pev = sdl_to_p6_key_event(key, mod);
            uint32_t old_rep = ui->repeat_select.selected_index;
            uint32_t old_shuf = ui->shuffle_select.selected_index;
            double old_vol = ui->volume_numeric.value;
            double old_slice = ui->slice_numeric.value;
            bool old_follow = ui->follow_toggle.checked;

            if (key == SDLK_ESCAPE) {
                if (ui->repeat_select.expanded) {
                    (void)p6_select_handle_key(&ui->repeat_select, pev);
                    ui->repeat_select.popover_flipped = false;
                    return true;
                }
                if (ui->shuffle_select.expanded) {
                    (void)p6_select_handle_key(&ui->shuffle_select, pev);
                    ui->shuffle_select.popover_flipped = false;
                    return true;
                }
                if (ui->volume_numeric.editing) { p6_numeric_cancel_edit(&ui->volume_numeric); return true; }
                if (ui->slice_numeric.editing) { p6_numeric_cancel_edit(&ui->slice_numeric); return true; }
                mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
                return true;
            }
            if (ui->repeat_select.expanded) {
                if (p6_select_handle_key(&ui->repeat_select, pev)) {
                    if (!ui->repeat_select.expanded) ui->repeat_select.popover_flipped = false;
                    apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
                }
                return true;
            }
            if (ui->shuffle_select.expanded) {
                if (p6_select_handle_key(&ui->shuffle_select, pev)) {
                    if (!ui->shuffle_select.expanded) ui->shuffle_select.popover_flipped = false;
                    apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
                }
                return true;
            }
            if (key == SDLK_TAB) {
                int cur_slot = mzt_current_settings_focus_slot(ui);
                if (cur_slot < 0) cur_slot = 0;
                int next_slot = (cur_slot + (shift ? 5 : 1)) % 6;
                mzt_set_settings_focus_slot(ui, next_slot, win);
                return true;
            }
            if (ui->volume_numeric.focused) {
                (void)p6_numeric_handle_key(&ui->volume_numeric, pev);
                apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
                return true;
            }
            if (ui->slice_numeric.focused) {
                (void)p6_numeric_handle_key(&ui->slice_numeric, pev);
                apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
                return true;
            }
            if (ui->follow_toggle.focused && p6_toggle_handle_key(&ui->follow_toggle, pev)) {
                apply_settings_side_effects(ui, ipc, old_rep, old_shuf, old_vol, old_slice, old_follow);
                return true;
            }
            if (ui->bottom_bar_toggle.focused && p6_toggle_handle_key(&ui->bottom_bar_toggle, pev)) {
                ui->layout.player_bar_bottom = ui->bottom_bar_toggle.checked;
                mzt_ui_persist_workspace_runtime(ui);
                snprintf(ui->settings_status, sizeof(ui->settings_status),
                         "Player bar moved to %s.", ui->layout.player_bar_bottom ? "bottom" : "top");
                return true;
            }
            if (ui->repeat_select.focused && p6_select_handle_key(&ui->repeat_select, pev)) {
                if (ui->repeat_select.expanded) p6_select_set_expanded(&ui->shuffle_select, false);
                return true;
            }
            if (ui->shuffle_select.focused && p6_select_handle_key(&ui->shuffle_select, pev)) {
                if (ui->shuffle_select.expanded) p6_select_set_expanded(&ui->repeat_select, false);
                return true;
            }
            return true;
        }

        if (ui->active_sheet == MZT_SHEET_AUTH) {
            p6_key_event pev = sdl_to_p6_key_event(key, mod);
            if (key == SDLK_ESCAPE) { mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win); return true; }
            if (ui->ext_install_input.focused) {
                if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                    const char *src = p6_text_input_text(&ui->ext_install_input);
                    if (src[0] != '\0') {
                        (void)mzt_ipc_ext_install(ipc, src);
                        (void)p6_text_input_clear(&ui->ext_install_input);
                        snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Installing extension...");
                        ui->auth_notice_is_error = false;
                    }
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
                bool next_pw = !ui->auth_password.focused;
                p6_text_input_set_focused(&ui->ext_install_input, false, 0ULL);
                p6_text_input_set_focused(&ui->ext_signin_text_input, false, 0ULL);
                p6_password_set_focused(&ui->auth_password, next_pw);
                p6_toggle_set_focused(&ui->auth_reveal_toggle, !next_pw);
                mzt_sync_text_input_mode(ui, win);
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
            return mzt_dialogs_handle_key(ui, key, mod, ipc, win);
        }

        /* Keyboard navigation inside open context menu (Esc / Up / Down / Enter) */
        if (ui->ctx_menu.open) {
            if (key == SDLK_ESCAPE) { mzt_ctx_menu_close(ui); return true; }
            if (key == SDLK_UP) { move_ctx_hover(ui, -1); return true; }
            if (key == SDLK_DOWN) { move_ctx_hover(ui, 1); return true; }
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                if (ui->ctx_menu.hover_idx >= 0) {
                    (void)mzt_ui_invoke_ctx_action(ui, ui->ctx_menu.hover_idx, ipc, win);
                } else {
                    mzt_ctx_menu_close(ui);
                }
                return true;
            }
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
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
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

        /* Escape closes local modals or any floating popup / dropdown */
        if (key == SDLK_ESCAPE && mzt_has_any_overlay(ui)) {
            mzt_close_all_popups(ui);
            mzt_sync_text_input_mode(ui, win);
            return true;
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

        if (ui->ext_search_input.focused) {
            if (key == SDLK_ESCAPE) {
                if (ui->ext_search_input.preedit_len > 0U) {
                    p6_text_input_clear_preedit(&ui->ext_search_input);
                } else {
                    set_ext_search_focus(ui, false, win);
                }
                return true;
            }
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                const char *eq = p6_text_input_text(&ui->ext_search_input);
                mzt_ext_nav_clear(ui);
                ui->ext_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->ext_smooth);
                if (st != NULL && st->ext_route_open) {
                    if (eq[0] != '\0') {
                        (void)mzt_ipc_ext_catalogue_search(ipc, eq, NULL);
                    } else {
                        const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest
                                        : (st->ext_destination[0] != '\0' ? st->ext_destination : "home");
                        (void)mzt_ipc_ext_catalogue_browse(ipc, dst, NULL);
                    }
                }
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

        if (ui->search_input.focused) {
            if (key == SDLK_ESCAPE && ui->search_input.preedit_len > 0U) {
                p6_text_input_clear_preedit(&ui->search_input);
                return true;
            }
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            float vw_in = ui->last_search_text_box.width > 1.0f ? ui->last_search_text_box.width : 360.0f;
            bool changed = false;
            if (p6_text_input_handle_key(&ui->search_input, key, mod,
                                         (uint64_t)mzt_now_ms(), vw_in, &geom, &changed)) {
                if (changed) {
                    mzt_sel_set_single(ui, 0);
                    ui->search_scroll_y = 0.0;
                    ui->live_search_dirty = true;
                    ui->live_search_dirty_ms = mzt_now_ms();
                }
                mzt_sync_text_input_mode(ui, win);
                return true;
            }
            if (handle_search_view_nav_key(ui, key, mod, ipc, win)) {
                return true;
            }
            if (key == SDLK_ESCAPE) { set_search_focus(ui, false, win); return true; }
            return false;
        }

        if ((mod & SDL_KMOD_ALT) != 0 && (key == SDLK_RETURN || key == SDLK_KP_ENTER) &&
            !mzt_has_any_overlay(ui)) {
            int fb = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
            const char *p = (fb >= 0) ? resolve_row_path(ui, st, fb) : NULL;
            if (p == NULL || p[0] == '\0') p = (st != NULL && st->current_path[0] != '\0') ? st->current_path : NULL;
            mzt_dialogs_open_track_properties(ui, p, ipc, win);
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
                    int fb = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
                    const char *p = (fb >= 0) ? resolve_row_path(ui, st, fb) : NULL;
                    if (p == NULL || p[0] == '\0') p = (st != NULL && st->current_path[0] != '\0') ? st->current_path : NULL;
                    mzt_dialogs_open_track_properties(ui, p, ipc, win);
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

        if (ui->view == MZT_VIEW_EXTENSIONS && (mod & SDL_KMOD_ALT) != 0 && key == SDLK_LEFT &&
            !mzt_has_any_overlay(ui)) {
            ext_navigate_back(ui, ipc, st);
            return true;
        }

        if (ctrl && !shift && key == SDLK_A && !mzt_has_any_overlay(ui)) {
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

        if (ui->view == MZT_VIEW_SEARCH && handle_search_view_nav_key(ui, key, mod, ipc, win)) {
            return true;
        }

        if (key == SDLK_DELETE || key == SDLK_BACKSPACE) {
            int fb = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
            if (ui->view == MZT_VIEW_QUEUE) {
                if (remove_selected_queue_rows(ui, ipc, NULL, fb)) return true;
            } else if (ui->view == MZT_VIEW_PLAYLISTS && !ui->selected_is_snapshot) {
                if (remove_selected_playlist_rows(ui, ipc, fb)) return true;
            }
        }
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            if (ui->view == MZT_VIEW_EXTENSIONS && !mzt_has_any_overlay(ui)) {
                int frow = mzt_ext_sel_focus(ui);
                if (frow < 0 && ui->ext_vis_order_count > 0) frow = ui->ext_vis_order[0];
                if (frow >= 0) {
                    ext_activate_item(ui, ipc, st, frow);
                    return true;
                }
            }
            int row = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
            if (row < 0 && ui->last_table_total_rows > 0) row = 0;
            if (row >= 0 && play_row_in_active_view(ui, ipc, row)) return true;
        }
        if (!ctrl && key == SDLK_N && (ui->selected_row >= 0 || ui->selected_row_count > 0)) {
            int fb = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
            const char *fb_path = resolve_row_path(ui, st, fb);
            const char **paths = NULL;
            size_t n = collect_selected_paths(ui, st, fb_path, &paths);
            if (n > 0U) {
                mzt_ipc_queue_play_next_paths(ipc, paths, n);
                mzt_ui_set_notice(ui, n > 1U ? "Queued selected tracks to play next" : "Queued to play next");
            }
            free((void *)paths);
            if (n > 0U) return true;
        }

        if (ctrl && key == SDLK_Z) {
            if (shift) mzt_ipc_queue_redo(ipc);
            else mzt_ipc_queue_undo(ipc);
            return true;
        }
        if (ctrl && key == SDLK_F) {
            if (ui->view == MZT_VIEW_LIBRARY) {
                int panel = ui->lib_last_panel;
                if (panel < 0 || panel > 2) panel = 2;
                set_lib_filter_focus(ui, panel, win);
                p6_text_input *ti = lib_filter_input_at(ui, panel);
                if (ti != NULL) p6_text_input_select_all(ti);
                return true;
            }
            ui->view = MZT_VIEW_SEARCH;
            set_search_focus(ui, true, win);
            p6_text_input_select_all(&ui->search_input);
            return true;
        }
        if (key == SDLK_SLASH) {
            ui->view = MZT_VIEW_SEARCH;
            set_search_focus(ui, true, win);
            return true;
        }
        if (key == SDLK_SPACE) { mzt_ipc_play_pause(ipc); return true; }
        if (key == SDLK_LEFTBRACKET) { mzt_ipc_prev(ipc); return true; }
        if (key == SDLK_RIGHTBRACKET) { mzt_ipc_next(ipc); return true; }
        if (key == SDLK_1) { ui->view = MZT_VIEW_QUEUE; mzt_sel_clear(ui); return true; }
        if (key == SDLK_2) {
            if (ui->view == MZT_VIEW_LIBRARY) ui->library_music_explorer = !ui->library_music_explorer;
            else ui->view = MZT_VIEW_LIBRARY;
            mzt_sel_clear(ui);
            return true;
        }
        if (key == SDLK_3) { ui->view = MZT_VIEW_PLAYLISTS; mzt_sel_clear(ui); return true; }
        if (key == SDLK_4) { ui->view = MZT_VIEW_SEARCH; mzt_sel_clear(ui); return true; }
        if (key == SDLK_5) {
            if (ui->view == MZT_VIEW_FILES) {
                ui->files_freeroam = !ui->files_freeroam;
                ui->files_current_path[0] = '\0';
            } else {
                ui->view = MZT_VIEW_FILES;
            }
            mzt_sel_clear(ui);
            return true;
        }
        if (key == SDLK_6) { ui->view = MZT_VIEW_HISTORY; mzt_sel_clear(ui); return true; }
        if (key == SDLK_7) { ui->view = MZT_VIEW_EXTENSIONS; mzt_sel_clear(ui); return true; }
        if (!ctrl && key == SDLK_O) {
            find_current_track_in_library(ui, st);
            return true;
        }
        if (!ctrl && key == SDLK_R) { cycle_repeat(ui, ipc, false); return true; }
        if (!ctrl && key == SDLK_S) { cycle_shuffle(ui, ipc, false); return true; }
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
            int page = 10;
            int next_pos = cur_pos;
            if (key == SDLK_DOWN) next_pos = (cur_pos < 0) ? 0 : (cur_pos + 1);
            else if (key == SDLK_UP) next_pos = (cur_pos < 0) ? 0 : (cur_pos - 1);
            else if (key == SDLK_PAGEDOWN) next_pos = (cur_pos < 0) ? (page - 1) : (cur_pos + page);
            else if (key == SDLK_PAGEUP) next_pos = (cur_pos < 0) ? 0 : (cur_pos - page);
            else if (key == SDLK_HOME) next_pos = 0;
            else if (key == SDLK_END) next_pos = n - 1;
            if (next_pos < 0) next_pos = 0;
            if (next_pos >= n) next_pos = n - 1;
            int next_row = ui->ext_vis_order[next_pos];
            size_t total = (st != NULL && st->ext_item_count > 0U) ? st->ext_item_count : (size_t)n;
            if (shift) {
                int anchor = mzt_ext_sel_anchor(ui);
                if (anchor < 0) anchor = (cur_row >= 0) ? cur_row : ui->ext_vis_order[0];
                mzt_ext_sel_range_visual(ui, anchor, next_row, total, false);
            } else {
                mzt_ext_sel_set_single(ui, next_row, total);
            }
            ext_ensure_vis_pos_visible(ui, st, next_pos);
            return true;
        }
        if ((key == SDLK_UP || key == SDLK_DOWN || key == SDLK_PAGEUP ||
             key == SDLK_PAGEDOWN || (!ctrl && key == SDLK_HOME) || (!ctrl && key == SDLK_END)) &&
            ui->last_table_total_rows > 0 &&
            (ui->view == MZT_VIEW_LIBRARY || ui->view == MZT_VIEW_QUEUE ||
             ui->view == MZT_VIEW_PLAYLISTS || ui->view == MZT_VIEW_HISTORY ||
             ui->view == MZT_VIEW_FILES)) {
            int total = ui->last_table_total_rows;
            int rh = mzt_ui_current_row_height(ui);
            if (rh < 1) rh = 28;
            int page = ui->last_list_viewport_h > 40.0f
                ? (int)floorf(ui->last_list_viewport_h / (float)rh) : 10;
            if (page < 1) page = 1;
            int cur = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
            int next = cur;
            if (key == SDLK_DOWN) next = (cur < 0) ? 0 : (cur + 1);
            else if (key == SDLK_UP) next = (cur < 0) ? 0 : (cur - 1);
            else if (key == SDLK_PAGEDOWN) next = (cur < 0) ? (page - 1) : (cur + page);
            else if (key == SDLK_PAGEUP) next = (cur < 0) ? 0 : (cur - page);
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
            return true;
        }
        if (key == SDLK_UP) { scroll_by_rows(ui, ipc, -1.0); return true; }
        if (key == SDLK_DOWN) { scroll_by_rows(ui, ipc, 1.0); return true; }
        if (key == SDLK_PAGEUP) { scroll_by_rows(ui, ipc, -10.0); return true; }
        if (key == SDLK_PAGEDOWN) { scroll_by_rows(ui, ipc, 10.0); return true; }
        return false;
    }

    default:
        return false;
    }
}
