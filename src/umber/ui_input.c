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
    CTX_ALBUM_RADIO,
    CTX_ALBUM_SORT,
    CTX_ALBUM_SORT_DESC,
    CTX_ALBUM_CLEAR_RATING,
    /* Track rows */
    CTX_TRACK_PLAY,
    CTX_TRACK_PLAY_NEXT,
    CTX_TRACK_ADD_QUEUE,
    CTX_TRACK_ADD_PLAYLIST,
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
} mzt_ctx_action;

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void maybe_fetch_queue_slice(mzt_ui *ui, mzt_ipc *ipc) {
    mzt_ensure_queue_slice_coverage(ui, ipc);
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
    } else {
        ui->library_scroll_y += delta_px;
        if (ui->library_scroll_y < 0.0) ui->library_scroll_y = 0.0;
        if (ui->library_scroll_y > ui->last_list_max_scroll) ui->library_scroll_y = ui->last_list_max_scroll;
    }
}

static void set_search_focus(mzt_ui *ui, bool focus, SDL_Window *win) {
    ui->search_focused = focus;
    if (focus) ui->ext_search_focused = false;
    mzt_sync_text_input_mode(ui, win);
}

static void set_ext_search_focus(mzt_ui *ui, bool focus, SDL_Window *win) {
    ui->ext_search_focused = focus;
    if (focus) ui->search_focused = false;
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
    if (ui->active_sheet != MZT_SHEET_NONE || ui->active_modal != MZT_MODAL_NONE) return false;
    ui->mouse_x = mx;
    ui->mouse_y = my;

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
            if (ui->has_gframe) {
                if (mzt_find_box(&ui->last_gframe, ID_EXT_MIX_HDR, &b) && mzt_point_in_box(mx, my, &b)) {
                    over_list = true;
                }
                for (int m = 0; m < 12 && !over_list; ++m) {
                    if (mzt_find_box(&ui->last_gframe, (uint64_t)(ID_EXT_MIX_ROW_BASE + m), &b) &&
                        mzt_point_in_box(mx, my, &b)) {
                        over_list = true;
                    }
                }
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
    if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_RS_QUEUE_PANE, &b) &&
        mzt_point_in_box(mx, my, &b)) {
        (void)mzt_smooth_apply_wheel(&ui->rs_queue_smooth, &ui->rs_queue_scroll_y, delta_px, is_precise,
                                     ui->last_rs_queue_max_scroll, now);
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
    static const struct { const char *mode; const char *label; } grp[5] = {
        {"album_artist", "Album artist"},
        {"track_artist", "Track artist"},
        {"genre",        "Genre"},
        {"year",         "Year"},
        {"composer",     "Composer"},
    };
    for (int i = 0; i < 5; ++i) {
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
        mzt_ctx_menu_add_item(ui, "Play album", NULL, CTX_ALBUM_PLAY, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Play next", NULL, CTX_ALBUM_PLAY_NEXT, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Add to queue", NULL, CTX_ALBUM_ADD_QUEUE, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Start radio from album", NULL, CTX_ALBUM_RADIO, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_header(ui, "Sort by");
    static const struct { const char *key; const char *label; } srts[5] = {
        {"year",        "Original year"},
        {"title",       "Title"},
        {"rating",      "Rating"},
        {"track_count", "Track count"},
        {"recent",      "Recently added"},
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
    mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_TRACK_PLAY, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Play next", "N", CTX_TRACK_PLAY_NEXT, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Add to queue", NULL, CTX_TRACK_ADD_QUEUE, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Add to playlist...", NULL, CTX_TRACK_ADD_PLAYLIST, 0, NULL);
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
    mzt_ctx_menu_add_item(ui, "Properties", NULL, CTX_TRACK_PROPERTIES, 0, NULL);
}

static void open_queue_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_visible_row_meta *rm) {
    mzt_ctx_menu_begin(ui, mx, my);
    if (rm != NULL) {
        ui->ctx_menu.target_row = rm->global_index;
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), rm->occurrence_id);
        cat_copy(ui->ctx_menu.target_title, sizeof(ui->ctx_menu.target_title), rm->title);
        cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), rm->path);
        mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_Q_PLAY, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Move to top", NULL, CTX_Q_MOVE_TOP, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Move to bottom", NULL, CTX_Q_MOVE_BOTTOM, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Remove selected", "Del", CTX_Q_REMOVE, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_item(ui, "Undo queue edit", "Ctrl+Z", CTX_Q_UNDO, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Redo queue edit", "Ctrl+Shift+Z", CTX_Q_REDO, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Remove duplicates", NULL, CTX_Q_DEDUP, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Clear play next priority", NULL, CTX_Q_CLEAR_PN, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Clear queue", NULL, CTX_Q_CLEAR, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Save queue as...", NULL, CTX_Q_SAVE_AS, 0, NULL);
}

static void open_playlist_ctx_menu(mzt_ui *ui, float mx, float my, int pl_idx) {
    mzt_ctx_menu_begin(ui, mx, my);
    ui->ctx_menu.target_playlist_idx = pl_idx;
    bool is_snap = (pl_idx >= 12);
    if (is_snap) {
        mzt_ctx_menu_add_item(ui, "Restore saved queue", NULL, CTX_PL_RESTORE_SNAP, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Remove saved queue", NULL, CTX_PL_REMOVE_SNAP, pl_idx, NULL);
    } else {
        mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_PL_PLAY, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Play next", NULL, CTX_PL_PLAY_NEXT, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Add to queue", NULL, CTX_PL_ADD_QUEUE, pl_idx, NULL);
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "New playlist...", NULL, CTX_PL_NEW, pl_idx, NULL);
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

bool mzt_ui_open_context_menu_at(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    if (ui == NULL || !ui->has_gframe || ui->active_sheet != MZT_SHEET_NONE) return false;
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

    /* 6. Playlists sidebar */
    if (ui->view == MZT_VIEW_PLAYLISTS &&
        rhit >= ID_SEC_ITEM_BASE && rhit < ID_SEC_ITEM_BASE + 22U) {
        int idx = (int)(rhit - ID_SEC_ITEM_BASE);
        ui->selected_playlist = idx;
        open_playlist_ctx_menu(ui, mx, my, idx);
        return true;
    }
    if (ui->view == MZT_VIEW_PLAYLISTS && rhit == ID_SEC_SIDEBAR) {
        open_playlist_ctx_menu(ui, mx, my, ui->selected_playlist);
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

    /* 9. Main rows (Queue vs Track views) */
    if (ui->vis_row_count > 0 && rhit >= ID_ROW_BASE && rhit < ID_ROW_BASE + (uint64_t)ui->vis_row_count * 16ULL) {
        int slot = (int)((rhit - ID_ROW_BASE) / 16ULL);
        const mzt_visible_row_meta *rm = (slot >= 0 && slot < ui->vis_row_count) ? &ui->vis_rows[slot] : NULL;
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
        cat_copy(ui->layout.artists_group_by, sizeof(ui->layout.artists_group_by), it.arg_str);
        if (strcmp(it.arg_str, "genre") == 0) ui->sidebar_tab = MZT_SIDEBAR_GENRES;
        else if (strcmp(it.arg_str, "year") == 0) ui->sidebar_tab = MZT_SIDEBAR_YEARS;
        else ui->sidebar_tab = MZT_SIDEBAR_ARTISTS;
        ui->selected_facet[0] = '\0';
        ui->selected_album[0] = '\0';
        ui->selected_album_key[0] = '\0';
        ui->explorer_expanded_album[0] = '\0';
        ui->explorer_expanded_album_key[0] = '\0';
        ui->live_lib_init_requested = false;
        mzt_ui_persist_workspace_runtime(ui);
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
    case CTX_ALBUM_ADD_QUEUE:
        for (int i = 0; i < ui->catalog.track_count; ++i) {
            if (strcmp(ui->catalog.tracks[i].album, t_album) == 0 && ui->catalog.tracks[i].path[0] != '\0') {
                if (ipc != NULL) mzt_ipc_queue_append_path(ipc, ui->catalog.tracks[i].path);
            }
        }
        return true;
    case CTX_ALBUM_RADIO:
        if (ipc != NULL) mzt_ipc_start_radio(ipc, t_path[0] ? t_path : NULL);
        return true;
    case CTX_ALBUM_SORT:
        cat_copy(ui->layout.albums_sort, sizeof(ui->layout.albums_sort), it.arg_str);
        ui->live_lib_init_requested = false;
        mzt_ui_persist_workspace_runtime(ui);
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
    case CTX_TRACK_PLAY_NEXT:
        if (ipc != NULL && t_path[0] != '\0') mzt_ipc_queue_play_next_path(ipc, t_path);
        return true;
    case CTX_TRACK_ADD_QUEUE:
        if (ipc != NULL && t_path[0] != '\0') mzt_ipc_queue_append_path(ipc, t_path);
        return true;
    case CTX_TRACK_ADD_PLAYLIST:
        cat_copy(ui->modal_add_pl_path, sizeof(ui->modal_add_pl_path), t_path);
        ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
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
        ui->details_dialog_open = true;
        if (ipc != NULL && t_path[0] != '\0') mzt_ipc_fetch_track_details(ipc, t_path);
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
        if (ipc != NULL) mzt_ipc_queue_remove(ipc, t_occ, t_row);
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
        if (ipc != NULL) {
            char sname[64];
            snprintf(sname, sizeof(sname), "Saved Queue %d", ++ui->live_playlist_create_seq);
            mzt_ipc_snapshot_save_as(ipc, sname);
        }
        return true;

    case CTX_PL_PLAY:
        if (ipc != NULL && st != NULL && t_pl >= 0 && t_pl < 12 && (size_t)t_pl < st->playlist_count) {
            mzt_ipc_playlist_play(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id, 0);
        }
        return true;
    case CTX_PL_PLAY_NEXT:
        if (ipc != NULL && st != NULL && t_pl >= 0 && t_pl < 12 && (size_t)t_pl < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id, true);
        }
        return true;
    case CTX_PL_ADD_QUEUE:
        if (ipc != NULL && st != NULL && t_pl >= 0 && t_pl < 12 && (size_t)t_pl < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id, false);
        }
        return true;
    case CTX_PL_NEW:
        if (ipc != NULL) {
            char pname[64];
            snprintf(pname, sizeof(pname), "New Playlist %d", ++ui->live_playlist_create_seq);
            mzt_ipc_playlist_create(ipc, pname, "");
        }
        return true;
    case CTX_PL_RENAME:
        if (ipc != NULL && st != NULL && t_pl >= 0 && t_pl < 12 && (size_t)t_pl < st->playlist_count) {
            char rname[224];
            snprintf(rname, sizeof(rname), "%s (renamed)", st->playlists[t_pl].name);
            mzt_ipc_playlist_rename(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id, rname);
        }
        return true;
    case CTX_PL_DELETE:
        if (ipc != NULL && st != NULL && t_pl >= 0 && t_pl < 12 && (size_t)t_pl < st->playlist_count) {
            mzt_ipc_playlist_delete(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id);
        }
        return true;
    case CTX_PL_RESTORE_SNAP:
        if (ipc != NULL && st != NULL && t_pl >= 12 && (size_t)(t_pl - 12) < st->snapshot_count) {
            mzt_ipc_snapshot_restore(ipc, st->snapshots[t_pl - 12].key, -1);
        }
        return true;
    case CTX_PL_REMOVE_SNAP:
        if (ipc != NULL && st != NULL && t_pl >= 12 && (size_t)(t_pl - 12) < st->snapshot_count) {
            mzt_ipc_snapshot_remove(ipc, st->snapshots[t_pl - 12].key);
        }
        return true;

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
    case MZT_ACT_VIEW_TRACK_INFO:
        ui->layout.show_right_track_info = !ui->layout.show_right_track_info;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_VIEW_TRACK_INFO_PANEL:
        ui->details_dialog_open = true;
        if (ipc != NULL && st != NULL && st->current_path[0] != '\0') {
            mzt_ipc_fetch_track_details(ipc, st->current_path);
        }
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
        if (ipc != NULL) {
            char sname[64];
            snprintf(sname, sizeof(sname), "Saved Queue %d", ++ui->live_playlist_create_seq);
            mzt_ipc_snapshot_save_as(ipc, sname);
            mzt_ui_set_notice(ui, "Saved current queue");
        }
        break;
    case MZT_ACT_QUEUE_RESTORE:
        if (ipc != NULL && st != NULL && st->snapshot_count > 0U) {
            mzt_ipc_snapshot_restore(ipc, st->snapshots[0].key, -1);
            mzt_ui_set_notice(ui, "Restored saved queue");
        } else {
            ui->view = MZT_VIEW_PLAYLISTS;
            ui->playlists_autosaved_collapsed = false;
        }
        break;

    /* Playlists */
    case MZT_ACT_PL_SHOW:
        ui->view = MZT_VIEW_PLAYLISTS;
        break;
    case MZT_ACT_PL_NEW:
        if (ipc != NULL) {
            char pname[64];
            snprintf(pname, sizeof(pname), "New Playlist %d", ++ui->live_playlist_create_seq);
            mzt_ipc_playlist_create(ipc, pname, "");
        }
        break;
    case MZT_ACT_PL_PLAY:
        if (ipc != NULL && st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                  st->playlists[ui->selected_playlist].core_id, 0);
        }
        break;
    case MZT_ACT_PL_PLAY_NEXT:
        if (ipc != NULL && st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[ui->selected_playlist].id,
                                     st->playlists[ui->selected_playlist].core_id, true);
        }
        break;
    case MZT_ACT_PL_ENQUEUE:
        if (ipc != NULL && st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[ui->selected_playlist].id,
                                     st->playlists[ui->selected_playlist].core_id, false);
        }
        break;
    case MZT_ACT_PL_RENAME:
        if (ipc != NULL && st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
            char rname[224];
            snprintf(rname, sizeof(rname), "%s (renamed)", st->playlists[ui->selected_playlist].name);
            mzt_ipc_playlist_rename(ipc, st->playlists[ui->selected_playlist].id,
                                    st->playlists[ui->selected_playlist].core_id, rname);
        }
        break;
    case MZT_ACT_PL_DELETE:
        if (ipc != NULL && st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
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

    /* History */
    case MZT_ACT_HIST_LOG:
        ui->view = MZT_VIEW_HISTORY;
        ui->history_subtab = 0;
        break;
    case MZT_ACT_HIST_SCROBBLERS:
        ui->view = MZT_VIEW_HISTORY;
        ui->history_subtab = 1;
        break;
    case MZT_ACT_HIST_OFFLINE:
        ui->scrobbler_offline_mode = !ui->scrobbler_offline_mode;
        if (ipc != NULL) mzt_ipc_scrobblers_set_offline(ipc, ui->scrobbler_offline_mode);
        return true;

    /* Extensions */
    case MZT_ACT_EXT_CATALOGUE:
        ui->view = MZT_VIEW_EXTENSIONS;
        ui->ext_subtab = 0;
        break;
    case MZT_ACT_EXT_MANAGE:
        mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
        break;
    case MZT_ACT_EXT_YTM_LIBRARY:
        ui->view = MZT_VIEW_EXTENSIONS;
        ui->ext_subtab = 1;
        break;
    case MZT_ACT_EXT_YTM_PLAYLISTS:
        ui->view = MZT_VIEW_EXTENSIONS;
        ui->ext_subtab = 2;
        break;

    /* Settings */
    case MZT_ACT_SET_PREFS:
        mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win);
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

static bool handle_modal_click(mzt_ui *ui, float mx, float my, mzt_ipc *ipc) {
    if (ui->active_modal == MZT_MODAL_NONE) return false;
    if (mzt_point_in_popup(mx, my, &ui->popup_modal_close_rect) ||
        !mzt_point_in_popup(mx, my, &ui->popup_modal_rect)) {
        ui->active_modal = MZT_MODAL_NONE;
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

    if (ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST) {
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        int n = (st != NULL && st->playlists_loaded) ? (int)(st->playlist_count < 6U ? st->playlist_count : 6U) : 5;
        for (int i = 0; i < n; ++i) {
            float ry = by + 48.0f + (float)i * 30.0f;
            if (mx >= bx + 16.0f && mx < bx + bw - 16.0f && my >= ry && my < ry + 28.0f) {
                if (ipc != NULL && st != NULL && st->playlists_loaded && (size_t)i < st->playlist_count &&
                    ui->modal_add_pl_path[0] != '\0') {
                    mzt_ipc_playlist_add_item(ipc, st->playlists[i].id, st->playlists[i].core_id, ui->modal_add_pl_path);
                }
                mzt_ui_set_notice(ui, "Added track to playlist");
                ui->active_modal = MZT_MODAL_NONE;
                return true;
            }
        }
        return true;
    }

    return true;
}

static bool handle_floating_popups_click(mzt_ui *ui, float mx, float my, mzt_ipc *ipc, SDL_Window *win) {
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
    if (ui->active_modal != MZT_MODAL_NONE) {
        return handle_modal_click(ui, mx, my, ipc);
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

    /* 3. NavigationBar YouTube Music dropdown */
    if (ui->ext_dropdown_open && ui->popup_ext_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_ext_rect)) {
            float cy = ui->popup_ext_rect.y + 4.0f;
            for (int i = 0; i < 9; ++i) {
                if (i == 7) { cy += 9.0f; continue; }
                if (my >= cy && my < cy + 26.0f) {
                    ui->ext_dropdown_open = false;
                    if (i == 8) {
                        mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                    } else {
                        ui->view = MZT_VIEW_EXTENSIONS;
                        if (i == 0 || i == 1 || i == 2) ui->ext_subtab = 0;
                        else if (i == 3 || i == 5 || i == 6) ui->ext_subtab = 1;
                        else ui->ext_subtab = 2;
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
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_CLOSE, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_CARD, &b) && !mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_PW_FIELD, &b) && mzt_point_in_box(mx, my, &b)) {
            p6_password_set_focused(&ui->auth_password, true);
            p6_toggle_set_focused(&ui->auth_reveal_toggle, false);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_REVEAL_ROW, &b) &&
            p6_toggle_handle_pointer(&ui->auth_reveal_toggle, mzt_box_to_p6_rect(&b), mx, my, true)) {
            p6_password_set_focused(&ui->auth_password, false);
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
                snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Enter a service API token before saving.");
                ui->auth_notice_is_error = true;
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
    int cnt = 0;
    for (int i = 0; i < ui->catalog.track_count; ++i) {
        const mzt_cat_track *tr = &ui->catalog.tracks[i];
        if (search_str_contains_ci(tr->title, ui->search_input) ||
            search_str_contains_ci(tr->artist, ui->search_input) ||
            search_str_contains_ci(tr->album, ui->search_input) ||
            search_str_contains_ci(tr->path, ui->search_input)) {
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
    int cnt = 0;
    for (int i = 0; i < ui->catalog.track_count; ++i) {
        const mzt_cat_track *tr = &ui->catalog.tracks[i];
        if (search_str_contains_ci(tr->title, ui->search_input) ||
            search_str_contains_ci(tr->artist, ui->search_input) ||
            search_str_contains_ci(tr->album, ui->search_input) ||
            search_str_contains_ci(tr->path, ui->search_input)) {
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
    bool alt = (mod & SDL_KMOD_ALT) != 0;
    int total = search_result_count(ui, st);
    int rh = mzt_ui_current_search_card_height(ui);
    int page = ui->last_list_viewport_h > 40.0f ? (int)floorf(ui->last_list_viewport_h / (float)rh) : 5;
    if (page < 1) page = 1;

    if (ctrl && key == SDLK_F) {
        ui->live_search_fuzzy = !ui->live_search_fuzzy;
        ui->live_search_dirty = false;
        cat_copy(ui->live_search_sent, sizeof(ui->live_search_sent), ui->search_input);
        if (ipc != NULL) {
            mzt_ipc_search_v2(ipc, ui->search_input, ui->live_search_fuzzy, 0, 100);
        }
        mzt_ui_set_notice(ui, ui->live_search_fuzzy ? "Search mode: Fuzzy" : "Search mode: Exact");
        return true;
    }
    if (key == SDLK_ESCAPE) {
        if (ui->search_input[0] != '\0') {
            ui->search_input[0] = '\0';
            ui->live_search_dirty = false;
            ui->live_search_sent[0] = '\0';
            ui->selected_row = -1;
            ui->search_scroll_y = 0.0;
            if (ipc != NULL) mzt_ipc_search_v2(ipc, "", ui->live_search_fuzzy, 0, 100);
            return true;
        }
        if (ui->search_focused) {
            set_search_focus(ui, false, win);
            return true;
        }
        return false;
    }
    if (key == SDLK_DOWN || (ctrl && key == SDLK_N)) {
        if (total > 0) {
            int next = (ui->selected_row < 0) ? 0 : (ui->selected_row + 1);
            if (next >= total) next = total - 1;
            ui->selected_row = next;
            search_ensure_row_visible(ui, next);
        }
        return true;
    }
    if (key == SDLK_UP || (ctrl && key == SDLK_P)) {
        if (total > 0) {
            int next = (ui->selected_row < 0) ? 0 : (ui->selected_row - 1);
            if (next < 0) next = 0;
            ui->selected_row = next;
            search_ensure_row_visible(ui, next);
        }
        return true;
    }
    if (key == SDLK_PAGEDOWN) {
        if (total > 0) {
            int cur = ui->selected_row < 0 ? 0 : ui->selected_row;
            int next = cur + page;
            if (next >= total) next = total - 1;
            ui->selected_row = next;
            search_ensure_row_visible(ui, next);
        }
        return true;
    }
    if (key == SDLK_PAGEUP) {
        if (total > 0) {
            int cur = ui->selected_row < 0 ? 0 : ui->selected_row;
            int next = cur - page;
            if (next < 0) next = 0;
            ui->selected_row = next;
            search_ensure_row_visible(ui, next);
        }
        return true;
    }
    if (!ctrl && key == SDLK_HOME) {
        if (total > 0) {
            ui->selected_row = 0;
            search_ensure_row_visible(ui, 0);
        }
        return true;
    }
    if (!ctrl && key == SDLK_END) {
        if (total > 0) {
            ui->selected_row = total - 1;
            search_ensure_row_visible(ui, total - 1);
        }
        return true;
    }
    if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
        if (ui->live_search_dirty) {
            ui->live_search_dirty = false;
            cat_copy(ui->live_search_sent, sizeof(ui->live_search_sent), ui->search_input);
            if (ipc != NULL) {
                mzt_ipc_search_v2(ipc, ui->search_input, ui->live_search_fuzzy, 0, 100);
            }
            return true;
        }
        if (total > 0 && ipc != NULL) {
            int row = (ui->selected_row >= 0 && ui->selected_row < total) ? ui->selected_row : 0;
            ui->selected_row = row;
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

static void invoke_ext_item(mzt_ipc *ipc, const mzt_ipc_state *st, const mzt_ext_item *it) {
    if (ipc == NULL || st == NULL || it == NULL) return;
    if (strcmp(it->kind, "track") == 0 && it->playable) {
        mzt_ipc_ext_catalogue_direct_action(ipc, "play_now", it->row_index, st->ext_in_detail);
    } else if (it->key[0] != '\0') {
        mzt_ipc_ext_catalogue_detail(ipc, it->service, it->item_type, it->key, it->kind);
    }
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
            if (ui->album_sb.dragging) {
                (void)mzt_overlay_sb_mouse_move(&ui->album_sb, &ui->album_smooth, &ui->album_scroll_y, mx, my, true, &sb_redraw);
                return true;
            }
            if (ui->rs_queue_sb.dragging) {
                (void)mzt_overlay_sb_mouse_move(&ui->rs_queue_sb, &ui->rs_queue_smooth, &ui->rs_queue_scroll_y, mx, my, true, &sb_redraw);
                maybe_fetch_queue_slice(ui, ipc);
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

        /* 6. Hover cursor & handle tracking */
        ui->hover_splitter = MZT_SPLIT_NONE;
        ui->hover_col_handle = -1;
        int want_cursor = 0;
        if (ui->active_sheet == MZT_SHEET_NONE && !ui->ctx_menu.open &&
            ui->active_modal == MZT_MODAL_NONE && ui->open_menu_idx < 0 && ui->has_gframe) {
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
        /* Hover-to-open vertical volume slider popover */
        if (ui->active_sheet == MZT_SHEET_NONE && ui->open_menu_idx < 0 &&
            !ui->ext_dropdown_open && !ui->heart_menu_open && !ui->details_dialog_open &&
            !ui->ctx_menu.open && ui->active_modal == MZT_MODAL_NONE && ui->has_gframe) {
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
        return true;
    }

    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (ev->button.button != SDL_BUTTON_LEFT) return false;
        bool handled = false;

        if (mzt_overlay_sb_mouse_up(&ui->list_sb)) handled = true;
        if (mzt_overlay_sb_mouse_up(&ui->facet_sb)) handled = true;
        if (mzt_overlay_sb_mouse_up(&ui->album_sb)) handled = true;
        if (mzt_overlay_sb_mouse_up(&ui->rs_queue_sb)) handled = true;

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
                ui->selected_row = -1;
            }
            handled = true;
        }
        return handled;
    }

    case SDL_EVENT_MOUSE_WHEEL: {
        bool ctrl = (SDL_GetModState() & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
        float wy = ev->wheel.y;
        bool is_precise = (fabsf(wy - roundf(wy)) > 0.01f);
        return mzt_ui_handle_wheel(ui, ev->wheel.mouse_x, ev->wheel.mouse_y, wy, ctrl, is_precise, ipc);
    }

    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        float mx = ev->button.x;
        float my = ev->button.y;
        ui->mouse_x = mx;
        ui->mouse_y = my;

        /* Right-click handling: direct Reset on Repeat/Shuffle, toggle Volume, or open anchored Context Menu */
        if (ev->button.button == SDL_BUTTON_RIGHT) {
            if (ui->active_sheet != MZT_SHEET_NONE || ui->active_modal != MZT_MODAL_NONE || !ui->has_gframe) {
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

        if (ev->button.button != SDL_BUTTON_LEFT) return false;

        if (ui->active_sheet != MZT_SHEET_NONE) {
            return handle_sheet_pointer_down(ui, mx, my, ipc, win);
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
            if (mzt_overlay_sb_mouse_down(&ui->album_sb, &ui->album_smooth, &ui->album_scroll_y, mx, my)) {
                return true;
            }
            if (mzt_overlay_sb_mouse_down(&ui->rs_queue_sb, &ui->rs_queue_smooth, &ui->rs_queue_scroll_y, mx, my)) {
                maybe_fetch_queue_slice(ui, ipc);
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
            return false;
        }

        if (hit_id == ID_SEARCH_CLEAR) {
            ui->search_input[0] = '\0';
            ui->live_search_dirty = false;
            ui->live_search_sent[0] = '\0';
            if (ui->view == MZT_VIEW_SEARCH) {
                mzt_ipc_search_v2(ipc, "", ui->live_search_fuzzy, 0, 100);
            }
            set_search_focus(ui, true, win);
            return true;
        }
        if (hit_id == ID_SEARCH_BOX) { set_search_focus(ui, true, win); return true; }
        if (hit_id == ID_EXT_SEARCH_BOX) { set_ext_search_focus(ui, true, win); return true; }
        set_search_focus(ui, false, win);
        set_ext_search_focus(ui, false, win);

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
            float frac = (mx - hit_rect.x) / hit_rect.width;
            if (frac < 0.0f) frac = 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            double dur = (st != NULL && st->duration_sec > 0.0) ? st->duration_sec : 0.0;
            mzt_ipc_seek_ms(ipc, (int64_t)llround(dur * (double)frac * 1000.0));
            return true;
        }

        /* Queue & RightSidebar controls */
        if (hit_id == ID_CHK_AUTOPLAY || hit_id == ID_RS_AUTOPLAY) {
            ui->autoplay_enabled = !ui->autoplay_enabled;
            mzt_ipc_set_autoplay(ipc, ui->autoplay_enabled);
            return true;
        }
        if (hit_id == ID_CHK_LIVE_MIRROR) {
            ui->queue_live_mirror = !ui->queue_live_mirror;
            mzt_ipc_set_live_mirror(ipc, ui->queue_live_mirror);
            return true;
        }
        if (hit_id == ID_BTN_LOAD_MORE) {
            int lim = (int)llround(ui->slice_numeric.value);
            if (lim < 64) lim = 64;
            mzt_ipc_fetch_queue(ipc, 0, lim, false);
            return true;
        }

        /* Files Up button */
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
            ui->selected_row = -1;
            return true;
        }

        /* History & Scrobblers controls */
        if (hit_id == ID_HIST_TAB_LOG) { ui->history_subtab = 0; return true; }
        if (hit_id == ID_HIST_TAB_SCROB) { ui->history_subtab = 1; return true; }
        if (hit_id == ID_HIST_DEST_BTN) {
            int max_dest = (st != NULL && st->conn == MZT_CONN_CONNECTED && st->scrobblers_loaded)
                ? ((int)st->scrobbler_count + 1) : 4;
            if (max_dest < 1) max_dest = 1;
            ui->history_dest_filter = (ui->history_dest_filter + 1) % max_dest;
            return true;
        }
        if (ui->view == MZT_VIEW_HISTORY && ui->history_subtab == 0 && hit_id == ID_HIST_BTN_BASE + 4U) {
            ui->live_history_requested = false;
            return true;
        }
        if (ui->view == MZT_VIEW_HISTORY && ui->history_subtab == 1) {
            if (hit_id == ID_HIST_BTN_BASE + 1U) {
                ui->scrobbler_offline_mode = !ui->scrobbler_offline_mode;
                mzt_ipc_scrobblers_set_offline(ipc, ui->scrobbler_offline_mode);
                return true;
            }
            if (hit_id == ID_HIST_BTN_BASE + 2U) {
                mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                return true;
            }
            if (hit_id >= ID_SCROB_ROW_BASE && hit_id < ID_SCROB_ROW_BASE + 40U) {
                int r = (int)((hit_id - ID_SCROB_ROW_BASE) / 10ULL);
                int col = (int)((hit_id - ID_SCROB_ROW_BASE) % 10ULL);
                if (r >= 0 && r < 3) {
                    if (col == 1) ui->scrobbler_enabled[r] = !ui->scrobbler_enabled[r];
                    else if (col == 4) mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                    else if (col == 7) {
                        ui->scrobbler_enabled[r] = true;
                        snprintf(ui->scrobbler_status[r], sizeof(ui->scrobbler_status[r]), "Connected as demo");
                    }
                }
                return true;
            }
        }

        /* Extension Catalogue controls (strictly guarded by MZT_VIEW_EXTENSIONS) */
        if (ui->view == MZT_VIEW_EXTENSIONS) {
            if (hit_id == ID_EXT_BACK) {
                if (st != NULL && st->ext_route_open && st->ext_in_detail) {
                    mzt_ipc_ext_catalogue_browse(ipc, st->ext_destination, NULL);
                } else {
                    ui->view = MZT_VIEW_LIBRARY;
                }
                return true;
            }
            if (hit_id == ID_EXT_RETRY_BTN) {
                ui->live_ext_opened_id[0] = '\0';
                ui->live_ext_retry_rev = st != NULL ? (st->extensions_push_rev - 1ULL) : 0ULL;
                mzt_ipc_fetch_extensions_list(ipc);
                if (st != NULL) {
                    const mzt_ext_info *pick = NULL;
                    for (size_t i = 0U; i < st->extension_count; ++i) {
                        if (st->extensions[i].connected && st->extensions[i].has_catalogue) {
                            pick = &st->extensions[i];
                            break;
                        }
                    }
                    if (pick != NULL) {
                        const char *dst = (pick->destination_count > 0 && ui->ext_subtab >= 0 &&
                                           ui->ext_subtab < pick->destination_count)
                            ? pick->destinations[ui->ext_subtab].id
                            : "home";
                        cat_copy(ui->live_ext_opened_id, sizeof(ui->live_ext_opened_id), pick->id);
                        mzt_ipc_ext_catalogue_open(ipc, pick->id, dst);
                    }
                }
                return true;
            }
            if (hit_id >= ID_EXT_PILL_BASE && hit_id < ID_EXT_PILL_BASE + 16U) {
                ui->ext_subtab = (int)(hit_id - ID_EXT_PILL_BASE);
                return true;
            }
            if (hit_id == ID_EXT_SEARCH_BTN) {
                if (st != NULL && st->ext_route_open && ui->ext_search_input[0] != '\0') {
                    mzt_ipc_ext_catalogue_search(ipc, ui->ext_search_input, NULL);
                }
                return true;
            }
            if (hit_id == ID_EXT_NEXT_PAGE) {
                if (st != NULL && st->ext_route_open && st->ext_next_cursor[0] != '\0') {
                    mzt_ipc_ext_catalogue_browse(ipc, st->ext_destination, st->ext_next_cursor);
                }
                return true;
            }
            if (hit_id >= ID_EXT_SEC_HDR_0 && hit_id <= ID_EXT_SEC_HDR_2) {
                int s = (int)(hit_id - ID_EXT_SEC_HDR_0);
                ui->ext_sec_collapsed[s] = !ui->ext_sec_collapsed[s];
                return true;
            }
            if (hit_id >= ID_EXT_CARD_0_BASE && hit_id < ID_EXT_CARD_0_BASE + 10U) {
                int k = (int)(hit_id - ID_EXT_CARD_0_BASE);
                ui->ext_selected_card[0] = k;
                ui->ext_selected_card[1] = -1;
                if (st != NULL && st->ext_route_open) {
                    int sec_idx = -1;
                    for (size_t si = 0U; si < st->ext_section_count; ++si) {
                        if (!st->ext_sections[si].is_list && st->ext_sections[si].row_count > 0) {
                            sec_idx = (int)si;
                            break;
                        }
                    }
                    if (sec_idx >= 0 && k >= 0 && k < st->ext_sections[sec_idx].row_count) {
                        int ridx = st->ext_sections[sec_idx].row_indices[k];
                        if (ridx >= 0 && (size_t)ridx < st->ext_item_count) {
                            invoke_ext_item(ipc, st, &st->ext_items[ridx]);
                        }
                    }
                }
                return true;
            }
            if (hit_id >= ID_EXT_CARD_1_BASE && hit_id < ID_EXT_CARD_1_BASE + 10U) {
                int k = (int)(hit_id - ID_EXT_CARD_1_BASE);
                ui->ext_selected_card[0] = -1;
                ui->ext_selected_card[1] = k;
                if (st != NULL && st->ext_route_open) {
                    int sec_idx = -1;
                    int found = 0;
                    for (size_t si = 0U; si < st->ext_section_count; ++si) {
                        if (!st->ext_sections[si].is_list && st->ext_sections[si].row_count > 0) {
                            if (found == 1) { sec_idx = (int)si; break; }
                            found++;
                        }
                    }
                    if (sec_idx >= 0 && k >= 0 && k < st->ext_sections[sec_idx].row_count) {
                        int ridx = st->ext_sections[sec_idx].row_indices[k];
                        if (ridx >= 0 && (size_t)ridx < st->ext_item_count) {
                            invoke_ext_item(ipc, st, &st->ext_items[ridx]);
                        }
                    }
                }
                return true;
            }
            if (hit_id >= ID_EXT_MIX_ROW_BASE && hit_id < ID_EXT_MIX_ROW_BASE + 18U) {
                int m = (int)(hit_id - ID_EXT_MIX_ROW_BASE);
                if (st != NULL && st->ext_route_open) {
                    int list_sec = -1;
                    for (size_t si = 0U; si < st->ext_section_count; ++si) {
                        if (st->ext_sections[si].is_list && st->ext_sections[si].row_count > 0) {
                            list_sec = (int)si;
                            break;
                        }
                    }
                    int ridx = (list_sec >= 0 && m >= 0 && m < st->ext_sections[list_sec].row_count)
                        ? st->ext_sections[list_sec].row_indices[m] : m;
                    if (ridx >= 0 && (size_t)ridx < st->ext_item_count) {
                        invoke_ext_item(ipc, st, &st->ext_items[ridx]);
                    }
                }
                return true;
            }
            if (hit_id == ID_EXT_ACCT_BTN || hit_id == ID_EXT_MORE_BTN) {
                mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                return true;
            }
        }

        /* Playlists toolbar actions (strictly guarded by MZT_VIEW_PLAYLISTS) */
        if (ui->view == MZT_VIEW_PLAYLISTS && hit_id >= ID_PL_BTN_BASE && hit_id < ID_PL_BTN_BASE + 4U) {
            int act = (int)(hit_id - ID_PL_BTN_BASE);
            bool is_snap = (ui->selected_playlist >= 12);
            if (act == 0) {
                if (!is_snap && st != NULL && ui->selected_playlist >= 0 &&
                    (size_t)ui->selected_playlist < st->playlist_count) {
                    mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                          st->playlists[ui->selected_playlist].core_id, 0);
                } else if (is_snap && st != NULL &&
                           (size_t)(ui->selected_playlist - 12) < st->snapshot_count) {
                    mzt_ipc_snapshot_restore(ipc, st->snapshots[ui->selected_playlist - 12].key, -1);
                }
            } else if (act == 1) {
                char pname[64];
                snprintf(pname, sizeof(pname), "Playlist %d", ++ui->live_playlist_create_seq);
                mzt_ipc_playlist_create(ipc, pname, "");
            } else if (act == 2) {
                if (!is_snap && st != NULL && ui->selected_playlist >= 0 &&
                    (size_t)ui->selected_playlist < st->playlist_count) {
                    char rname[224];
                    snprintf(rname, sizeof(rname), "%s (renamed)", st->playlists[ui->selected_playlist].name);
                    mzt_ipc_playlist_rename(ipc, st->playlists[ui->selected_playlist].id,
                                            st->playlists[ui->selected_playlist].core_id, rname);
                }
            } else if (act == 3) {
                if (!is_snap && st != NULL && ui->selected_playlist >= 0 &&
                    (size_t)ui->selected_playlist < st->playlist_count) {
                    mzt_ipc_playlist_delete(ipc, st->playlists[ui->selected_playlist].id,
                                            st->playlists[ui->selected_playlist].core_id);
                } else if (is_snap && st != NULL &&
                           (size_t)(ui->selected_playlist - 12) < st->snapshot_count) {
                    mzt_ipc_snapshot_remove(ipc, st->snapshots[ui->selected_playlist - 12].key);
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
            return true;
        }

        /* Playlists sidebar */
        if (ui->view == MZT_VIEW_PLAYLISTS && hit_id == ID_SEC_AUTOSAVED_HDR) {
            ui->playlists_autosaved_collapsed = !ui->playlists_autosaved_collapsed;
            return true;
        }
        if (ui->view == MZT_VIEW_PLAYLISTS &&
            hit_id >= ID_SEC_ITEM_BASE && hit_id < ID_SEC_ITEM_BASE + 22U) {
            int idx = (int)(hit_id - ID_SEC_ITEM_BASE);
            ui->selected_playlist = idx;
            ui->selected_row = -1;
            ui->library_scroll_y = 0.0;
            return true;
        }

        /* AlbumGrid tiles */
        if (ui->view == MZT_VIEW_LIBRARY &&
            hit_id >= ID_ALBUM_TILE_BASE && hit_id < ID_ALBUM_TILE_BASE + (uint64_t)ui->vis_album_count) {
            int i = (int)(hit_id - ID_ALBUM_TILE_BASE);
            int aidx = ui->vis_album_indices[i];
            if (aidx >= 0 && aidx < ui->catalog.album_count) {
                const mzt_cat_album *al = &ui->catalog.albums[aidx];
                if (my >= hit_rect.y + hit_rect.height - 20.0f) {
                    float star_x0 = floorf(hit_rect.x + (hit_rect.width - 78.0f) * 0.5f);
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

        /* Main table / Search / Files rows (single click selects; double click plays or navigates) */
        if (ui->vis_row_count > 0 && hit_id >= ID_ROW_BASE && hit_id < ID_ROW_BASE + (uint64_t)ui->vis_row_count * 16ULL) {
            uint64_t off = hit_id - ID_ROW_BASE;
            int slot = (int)(off / 16ULL);
            int col_off = (int)(off % 16ULL);
            bool is_dbl = (ev->button.clicks >= 2);
            if (slot >= 0 && slot < ui->vis_row_count) {
                if (ui->view == MZT_VIEW_FILES) {
                    int fidx = ui->vis_rows[slot].global_index;
                    if (fidx >= 0 && fidx < ui->files_entry_count) {
                        if (ui->files_entries[fidx].is_dir) {
                            if (is_dbl) {
                                cat_copy(ui->files_current_path, sizeof(ui->files_current_path),
                                         ui->files_entries[fidx].full_path);
                                ui->selected_row = -1;
                            } else {
                                ui->selected_row = fidx;
                            }
                        } else {
                            ui->selected_row = fidx;
                            if (is_dbl) {
                                mzt_ipc_play_file(ipc, ui->files_entries[fidx].full_path);
                            }
                        }
                    }
                    return true;
                }
                if (ui->rating_col_slot >= 0 && col_off == ui->rating_col_slot + 1) {
                    int half_step = (int)floorf((mx - (hit_rect.x + 6.0f)) / 9.0f) + 1;
                    if (half_step < 1) half_step = 1;
                    if (half_step > 10) half_step = 10;
                    cat_set_rating(&ui->catalog, ui->vis_rows[slot].title, half_step * 10);
                    mzt_ipc_rate_track(ipc, ui->vis_rows[slot].path, half_step * 10, false);
                    return true;
                }
                ui->selected_row = ui->vis_rows[slot].global_index;
                if (!is_dbl) {
                    return true;
                }
                if (ui->view == MZT_VIEW_QUEUE) {
                    if (ui->vis_rows[slot].occurrence_id[0] != '\0' || ui->vis_rows[slot].global_index >= 0) {
                        mzt_ipc_queue_jump(ipc, ui->vis_rows[slot].occurrence_id, ui->vis_rows[slot].global_index);
                    }
                } else if (ui->view == MZT_VIEW_PLAYLISTS && st != NULL && st->conn == MZT_CONN_CONNECTED) {
                    if (ui->selected_playlist >= 12) {
                        size_t si = (size_t)(ui->selected_playlist - 12);
                        if (si < st->snapshot_count) {
                            mzt_ipc_snapshot_restore(ipc, st->snapshots[si].key, ui->vis_rows[slot].global_index);
                        }
                    } else if (ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
                        mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                              st->playlists[ui->selected_playlist].core_id,
                                              ui->vis_rows[slot].global_index);
                    }
                } else if (st != NULL && st->conn == MZT_CONN_CONNECTED && ui->vis_rows[slot].path[0] != '\0') {
                    mzt_ipc_play_file(ipc, ui->vis_rows[slot].path);
                } else if (ui->vis_rows[slot].occurrence_id[0] != '\0' || ui->vis_rows[slot].global_index >= 0) {
                    mzt_ipc_queue_jump(ipc, ui->vis_rows[slot].occurrence_id, ui->vis_rows[slot].global_index);
                }
                return true;
            }
        }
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
        if (ui->ext_search_focused) {
            size_t cur = strlen(ui->ext_search_input);
            if (cur + add + 1U < sizeof(ui->ext_search_input)) {
                memcpy(ui->ext_search_input + cur, ev->text.text, add + 1U);
                return true;
            }
            return false;
        }
        if (!ui->search_focused) return false;
        size_t cur = strlen(ui->search_input);
        if (cur + add + 1U < sizeof(ui->search_input)) {
            memcpy(ui->search_input + cur, ev->text.text, add + 1U);
            ui->selected_row = 0;
            ui->search_scroll_y = 0.0;
            ui->live_search_dirty = true;
            ui->live_search_dirty_ms = mzt_now_ms();
            return true;
        }
        return false;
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
            if (key == SDLK_TAB) {
                bool next_pw = !ui->auth_password.focused;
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

        /* Escape closes local modals or any floating popup */
        if (key == SDLK_ESCAPE && (ui->active_modal != MZT_MODAL_NONE || ui->open_menu_idx >= 0 ||
                                   ui->compact_menu_open || ui->ext_dropdown_open ||
                                   ui->volume_popover_open || ui->heart_menu_open ||
                                   ui->details_dialog_open)) {
            mzt_close_all_popups(ui);
            return true;
        }

        if (ui->ext_search_focused) {
            if (key == SDLK_ESCAPE) { set_ext_search_focus(ui, false, win); return true; }
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                if (st != NULL && st->ext_route_open && ui->ext_search_input[0] != '\0') {
                    mzt_ipc_ext_catalogue_search(ipc, ui->ext_search_input, NULL);
                }
                set_ext_search_focus(ui, false, win);
                return true;
            }
            if (key == SDLK_BACKSPACE) {
                size_t len = strlen(ui->ext_search_input);
                while (len > 0U) {
                    len--;
                    unsigned char ch = (unsigned char)ui->ext_search_input[len];
                    ui->ext_search_input[len] = '\0';
                    if ((ch & 0xC0U) != 0x80U) break;
                }
                return true;
            }
            return false;
        }

        if (ui->search_focused) {
            if (handle_search_view_nav_key(ui, key, mod, ipc, win)) {
                return true;
            }
            if (key == SDLK_ESCAPE) { set_search_focus(ui, false, win); return true; }
            if (key == SDLK_BACKSPACE) {
                size_t len = strlen(ui->search_input);
                while (len > 0U) {
                    len--;
                    unsigned char ch = (unsigned char)ui->search_input[len];
                    ui->search_input[len] = '\0';
                    if ((ch & 0xC0U) != 0x80U) break;
                }
                ui->selected_row = 0;
                ui->search_scroll_y = 0.0;
                ui->live_search_dirty = true;
                ui->live_search_dirty_ms = mzt_now_ms();
                return true;
            }
            return false;
        }

        if (ui->view == MZT_VIEW_SEARCH && handle_search_view_nav_key(ui, key, mod, ipc, win)) {
            return true;
        }

        if (key == SDLK_DELETE && ui->view == MZT_VIEW_QUEUE && ui->selected_row >= 0) {
            for (int s = 0; s < ui->vis_row_count; ++s) {
                if (ui->vis_rows[s].global_index == ui->selected_row) {
                    mzt_ipc_queue_remove(ipc, ui->vis_rows[s].occurrence_id, ui->vis_rows[s].global_index);
                    return true;
                }
            }
        }
        if (!ctrl && key == SDLK_N && ui->selected_row >= 0) {
            for (int s = 0; s < ui->vis_row_count; ++s) {
                if (ui->vis_rows[s].global_index == ui->selected_row && ui->vis_rows[s].path[0] != '\0') {
                    mzt_ipc_queue_play_next_path(ipc, ui->vis_rows[s].path);
                    return true;
                }
            }
        }

        if (ctrl && key == SDLK_Z) {
            if (shift) mzt_ipc_queue_redo(ipc);
            else mzt_ipc_queue_undo(ipc);
            return true;
        }
        if (ctrl && key == SDLK_F) {
            ui->view = MZT_VIEW_SEARCH;
            set_search_focus(ui, true, win);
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
        if (key == SDLK_1) { ui->view = MZT_VIEW_QUEUE; return true; }
        if (key == SDLK_2) {
            if (ui->view == MZT_VIEW_LIBRARY) ui->library_music_explorer = !ui->library_music_explorer;
            else ui->view = MZT_VIEW_LIBRARY;
            return true;
        }
        if (key == SDLK_3) { ui->view = MZT_VIEW_PLAYLISTS; return true; }
        if (key == SDLK_4) { ui->view = MZT_VIEW_SEARCH; return true; }
        if (key == SDLK_5) {
            if (ui->view == MZT_VIEW_FILES) {
                ui->files_freeroam = !ui->files_freeroam;
                ui->files_current_path[0] = '\0';
            } else {
                ui->view = MZT_VIEW_FILES;
            }
            return true;
        }
        if (key == SDLK_6) { ui->view = MZT_VIEW_HISTORY; return true; }
        if (key == SDLK_7) { ui->view = MZT_VIEW_EXTENSIONS; return true; }
        if (!ctrl && key == SDLK_O) {
            find_current_track_in_library(ui, st);
            return true;
        }
        if (!ctrl && key == SDLK_R) { cycle_repeat(ui, ipc, false); return true; }
        if (!ctrl && key == SDLK_S) { cycle_shuffle(ui, ipc, false); return true; }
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
