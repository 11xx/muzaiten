#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static void maybe_fetch_queue_slice(mzt_ui *ui, mzt_ipc *ipc) {
    if (ui == NULL || ipc == NULL) return;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st == NULL || st->conn != MZT_CONN_CONNECTED || st->queue_total <= 0) return;
    int first = (int)floor(ui->queue_scroll_y / (double)TABLE_ROW_H);
    int limit = (int)llround(ui->slice_numeric.value);
    if (limit < 20) limit = 20;
    if (limit > 500) limit = 500;
    int margin = limit / 4;
    if (first < st->queue_slice_offset + margin ||
        first + 32 > st->queue_slice_offset + (int)st->queue_count - margin) {
        int req_off = first - margin;
        if (req_off < 0) req_off = 0;
        mzt_ipc_fetch_queue(ipc, req_off, limit, false);
    }
}

static void scroll_by_rows(mzt_ui *ui, mzt_ipc *ipc, double delta_rows) {
    double row_px = (ui->view == MZT_VIEW_SEARCH) ? (double)SEARCH_CARD_H : (double)TABLE_ROW_H;
    double delta_px = delta_rows * row_px;
    if (ui->view == MZT_VIEW_LIBRARY) {
        gishur_box asb = {0};
        if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_ARTIST_SIDEBAR, &asb) &&
            mzt_point_in_box(ui->mouse_x, ui->mouse_y, &asb)) {
            ui->facet_scroll_y += delta_rows * (double)FACET_ROW_H;
            if (ui->facet_scroll_y < 0.0) ui->facet_scroll_y = 0.0;
            return;
        }
        ui->library_scroll_y += delta_px;
        if (ui->library_scroll_y < 0.0) ui->library_scroll_y = 0.0;
    } else if (ui->view == MZT_VIEW_QUEUE) {
        ui->queue_scroll_y += delta_px;
        if (ui->queue_scroll_y < 0.0) ui->queue_scroll_y = 0.0;
        maybe_fetch_queue_slice(ui, ipc);
    } else if (ui->view == MZT_VIEW_SEARCH) {
        ui->search_scroll_y += delta_px;
        if (ui->search_scroll_y < 0.0) ui->search_scroll_y = 0.0;
    } else {
        ui->library_scroll_y += delta_px;
        if (ui->library_scroll_y < 0.0) ui->library_scroll_y = 0.0;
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
    /* Send closest runtime-compatible shuffle mode ("radio" maps cleanly or passes directly) */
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

static void execute_menu_action(mzt_ui *ui, int action_id, mzt_ipc *ipc, SDL_Window *win) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    switch (action_id) {
    case 101: ui->view = MZT_VIEW_FILES; ui->files_freeroam = true; ui->files_current_path[0] = '\0'; break;
    case 108: ui->menu_show_guessed_meta = !ui->menu_show_guessed_meta; return;
    case 201: ui->layout.show_nav_bar = !ui->layout.show_nav_bar; return;
    case 202: mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win); break;
    case 203: ui->layout.show_right_track_info = !ui->layout.show_right_track_info; return;
    case 208: mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win); break;
    case 209: mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, false); break;
    case 210: mzt_ui_set_theme(ui, ui->layout.theme == MZT_THEME_LIGHT ? MZT_THEME_DARK : MZT_THEME_LIGHT); break;
    case 211: mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true); break;
    case 301: ui->view = MZT_VIEW_QUEUE; break;
    case 303: mzt_ipc_queue_clear(ipc); break;
    case 304: {
        char sname[64];
        snprintf(sname, sizeof(sname), "Saved Queue %d", ++ui->live_playlist_create_seq);
        mzt_ipc_snapshot_save_as(ipc, sname);
        break;
    }
    case 401: ui->view = MZT_VIEW_PLAYLISTS; break;
    case 402: {
        char pname[64];
        snprintf(pname, sizeof(pname), "New Playlist %d", ++ui->live_playlist_create_seq);
        mzt_ipc_playlist_create(ipc, pname, "");
        break;
    }
    case 404:
        if (st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                  st->playlists[ui->selected_playlist].core_id, 0);
        }
        break;
    case 405:
        if (st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[ui->selected_playlist].id,
                                     st->playlists[ui->selected_playlist].core_id, true);
        }
        break;
    case 406:
        if (st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[ui->selected_playlist].id,
                                     st->playlists[ui->selected_playlist].core_id, false);
        }
        break;
    case 409:
        if (st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
            char rname[224];
            snprintf(rname, sizeof(rname), "%s (renamed)", st->playlists[ui->selected_playlist].name);
            mzt_ipc_playlist_rename(ipc, st->playlists[ui->selected_playlist].id,
                                    st->playlists[ui->selected_playlist].core_id, rname);
        }
        break;
    case 411:
        if (st != NULL && ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
            (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_delete(ipc, st->playlists[ui->selected_playlist].id,
                                    st->playlists[ui->selected_playlist].core_id);
        }
        break;
    case 501: {
        const mzt_cat_track *act = mzt_resolve_active_track(ui, st);
        ui->view = MZT_VIEW_LIBRARY;
        if (act != NULL) {
            cat_copy(ui->selected_facet, sizeof(ui->selected_facet), act->artist);
            cat_copy(ui->selected_album, sizeof(ui->selected_album), act->album);
        }
        break;
    }
    case 504:
        mzt_ipc_stop_after_set(ipc, (st != NULL && st->stop_after_active) ? "none" : "completions", 1);
        break;
    case 505:
        ui->shuffle_select.selected_index = 2U;
        mzt_ipc_shuffle(ipc, "library");
        break;
    case 601:
        ui->shuffle_select.selected_index = 3U;
        mzt_ipc_start_radio(ipc, st != NULL ? st->current_path : NULL);
        break;
    case 602:
        ui->shuffle_select.selected_index = 3U;
        if (st != NULL && st->current_artist[0] != '\0') {
            mzt_ipc_start_artist_radio(ipc, st->current_artist);
        } else {
            mzt_ipc_start_radio(ipc, st != NULL ? st->current_path : NULL);
        }
        break;
    case 603:
        mzt_ipc_stop_radio(ipc);
        cycle_shuffle(ui, ipc, true);
        break;
    case 606: ui->menu_adventurous = !ui->menu_adventurous; return;
    case 701: ui->view = MZT_VIEW_HISTORY; ui->history_subtab = 0; break;
    case 702: ui->view = MZT_VIEW_HISTORY; ui->history_subtab = 1; break;
    case 801: mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win); break;
    case 802: ui->view = MZT_VIEW_EXTENSIONS; ui->ext_subtab = 0; break;
    case 803: ui->view = MZT_VIEW_EXTENSIONS; ui->ext_subtab = 1; break;
    case 804: ui->view = MZT_VIEW_EXTENSIONS; ui->ext_subtab = 2; break;
    case 901: mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win); break;
    case 904: ui->menu_compact_menu = !ui->menu_compact_menu; return;
    case 905: ui->menu_tray_icon = !ui->menu_tray_icon; return;
    case 1001:
        ui->view = MZT_VIEW_DIAGNOSTICS;
        mzt_ipc_fetch_diagnostics(ipc);
        break;
    case 1002:
        ui->details_dialog_open = true;
        break;
    default:
        break;
    }
    ui->open_menu_idx = -1;
}

static bool handle_floating_popups_click(mzt_ui *ui, float mx, float my, mzt_ipc *ipc, SDL_Window *win) {
    /* 1. Details dialog */
    if (ui->details_dialog_open) {
        if (mzt_point_in_popup(mx, my, &ui->popup_details_close_rect) ||
            !mzt_point_in_popup(mx, my, &ui->popup_details_rect)) {
            ui->details_dialog_open = false;
        }
        return true;
    }

    /* 2. Open top menu dropdown */
    if (ui->open_menu_idx >= 0 && ui->popup_menu_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_menu_rect)) {
            const mzt_menu_def *md = mzt_get_menu_def(ui->open_menu_idx);
            if (md != NULL) {
                float cy = ui->popup_menu_rect.y + 4.0f;
                for (int i = 0; i < md->count; ++i) {
                    if (md->entries[i].is_sep) {
                        cy += 9.0f;
                        continue;
                    }
                    if (my >= cy && my < cy + 24.0f) {
                        execute_menu_action(ui, md->entries[i].action_id, ipc, win);
                        return true;
                    }
                    cy += 24.0f;
                }
            }
            return true;
        }
        /* Allow clicking directly onto menu bar to switch/close */
        gishur_box mb = {0};
        if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_MENU_STRIP, &mb) &&
            mzt_point_in_box(mx, my, &mb)) {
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
        /* Allow clicking the volume icon itself to toggle mute */
        gishur_box vb = {0};
        if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_BTN_VOL_ICON, &vb) &&
            mzt_point_in_box(mx, my, &vb)) {
            return false; /* fall through to mute toggle */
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
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Switched theme to Light (Qt Classic).");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_THEME_DARK, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_theme(ui, MZT_THEME_DARK);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Switched theme to Dark (Adwaita).");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_PRESET_CLASSIC, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Applied Classic preset.");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_PRESET_QUEUE, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_apply_preset(ui, MZT_PRESET_QUEUE_FOCUS, true);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Applied Queue Focus preset.");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_PRESET_COMPACT, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_apply_preset(ui, MZT_PRESET_COMPACT, true);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Applied Compact preset.");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_MENU, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_menu_bar = !ui->layout.show_menu_bar; return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_NAV, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_nav_bar = !ui->layout.show_nav_bar; return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_ARTIST, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_artist_sidebar = !ui->layout.show_artist_sidebar; return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_ALBUM, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_album_grid = !ui->layout.show_album_grid; return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_RIGHT, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_right_sidebar = !ui->layout.show_right_sidebar; return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TOG_STATUS, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.show_status_bar = !ui->layout.show_status_bar; return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_COL_ALBUM_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.col_album = !ui->layout.col_album; return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_COL_RATING_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->layout.col_rating = !ui->layout.col_rating; return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TAB_LEFT_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            if (mzt_layout_move_tab(&ui->layout, ui->view, -1)) {
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Moved %s tab left.", mzt_view_label(ui->view));
            }
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_TAB_RIGHT_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            if (mzt_layout_move_tab(&ui->layout, ui->view, 1)) {
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Moved %s tab right.", mzt_view_label(ui->view));
            }
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_BTN_RESET_LAYOUT, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            snprintf(ui->settings_status, sizeof(ui->settings_status), "Layout reset to Classic defaults.");
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_BTN_SAVE_LAYOUT, &b) && mzt_point_in_box(mx, my, &b)) {
            char err[128] = "";
            if (ui->layout_path[0] != '\0' && mzt_layout_save_json_file(&ui->layout, ui->layout_path, err, sizeof(err))) {
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Layout saved cleanly.");
            } else {
                snprintf(ui->settings_status, sizeof(ui->settings_status), "Save failed: %s", err[0] ? err : "no path");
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

bool mzt_ui_handle_event(mzt_ui *ui, const SDL_Event *ev, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ev == NULL || ipc == NULL) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);

    switch (ev->type) {
    case SDL_EVENT_MOUSE_MOTION: {
        ui->mouse_x = ev->motion.x;
        ui->mouse_y = ev->motion.y;
        /* Hover-across menu switching while a top menu dropdown is open */
        if (ui->active_sheet == MZT_SHEET_NONE && ui->open_menu_idx >= 0 && ui->has_gframe) {
            for (int i = 0; i < 10; ++i) {
                gishur_box mb = {0};
                if (mzt_find_box(&ui->last_gframe, (uint64_t)(ID_MENU_ITEM_BASE + i), &mb) &&
                    mzt_point_in_box(ui->mouse_x, ui->mouse_y, &mb)) {
                    ui->open_menu_idx = i;
                    break;
                }
            }
        }
        /* Hover-to-open vertical volume slider popover (and auto-close when cursor leaves both button & popover) */
        if (ui->active_sheet == MZT_SHEET_NONE && ui->open_menu_idx < 0 &&
            !ui->ext_dropdown_open && !ui->heart_menu_open && !ui->details_dialog_open && ui->has_gframe) {
            gishur_box vb = {0};
            if (mzt_find_box(&ui->last_gframe, ID_BTN_VOL_ICON, &vb)) {
                bool on_btn = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &vb);
                bool on_pop = ui->volume_popover_open && mzt_point_in_popup(ui->mouse_x, ui->mouse_y, &ui->popup_vol_rect);
                if (on_btn) ui->volume_popover_open = true;
                else if (ui->volume_popover_open && !on_pop) {
                    /* Keep open in small vertical bridge gap between button and card */
                    bool in_bridge = (ui->mouse_x >= vb.x - 4.0f && ui->mouse_x <= vb.x + vb.width + 4.0f &&
                                      ui->mouse_y >= vb.y && ui->mouse_y <= vb.y + vb.height + 8.0f);
                    if (!in_bridge) ui->volume_popover_open = false;
                }
            }
        }
        return true;
    }

    case SDL_EVENT_MOUSE_WHEEL:
        if (ui->active_sheet != MZT_SHEET_NONE) return false;
        scroll_by_rows(ui, ipc, -(double)ev->wheel.y * 3.0);
        return true;

    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        float mx = ev->button.x;
        float my = ev->button.y;
        ui->mouse_x = mx;
        ui->mouse_y = my;

        /* Right-click handling on Repeat / Shuffle (reset to Off) & Volume (toggle popover) */
        if (ev->button.button == SDL_BUTTON_RIGHT) {
            if (ui->active_sheet != MZT_SHEET_NONE || !ui->has_gframe) return false;
            uint64_t rhit = 0ULL;
            if (mzt_ui_hit_test_node(ui, mx, my, &rhit, NULL)) {
                if (rhit == ID_BTN_REPEAT) { cycle_repeat(ui, ipc, true); return true; }
                if (rhit == ID_BTN_SHUFFLE) { cycle_shuffle(ui, ipc, true); return true; }
                if (rhit == ID_BTN_VOL_ICON) { ui->volume_popover_open = !ui->volume_popover_open; return true; }
            }
            return false;
        }

        if (ev->button.button != SDL_BUTTON_LEFT) return false;

        if (ui->active_sheet != MZT_SHEET_NONE) {
            return handle_sheet_pointer_down(ui, mx, my, ipc, win);
        }
        if (handle_floating_popups_click(ui, mx, my, ipc, win)) {
            return true;
        }
        if (!ui->has_gframe) return false;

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
        if (hit_id == ID_SEARCH_BOX) {
            set_search_focus(ui, true, win);
            return true;
        }
        if (hit_id == ID_EXT_SEARCH_BOX) {
            set_ext_search_focus(ui, true, win);
            return true;
        }
        set_search_focus(ui, false, win);
        set_ext_search_focus(ui, false, win);

        /* Interactive 10-menu top bar */
        if (hit_id >= ID_MENU_ITEM_BASE && hit_id < ID_MENU_ITEM_BASE + 10U) {
            int i = (int)(hit_id - ID_MENU_ITEM_BASE);
            mzt_close_all_popups(ui);
            ui->open_menu_idx = i;
            return true;
        }

        /* NavigationBar tabs (with YouTube Music split chevron & Library/Files submode toggles) */
        if (hit_id >= ID_NAV_TAB_BASE && hit_id < ID_NAV_TAB_BASE + MZT_NAV_TAB_COUNT) {
            mzt_view target = (mzt_view)(hit_id - ID_NAV_TAB_BASE);
            if (target == MZT_VIEW_EXTENSIONS && mx >= hit_rect.x + hit_rect.width - 22.0f) {
                ui->ext_dropdown_open = !ui->ext_dropdown_open;
                return true;
            }
            if (target == MZT_VIEW_LIBRARY && ui->view == MZT_VIEW_LIBRARY) {
                ui->library_music_explorer = !ui->library_music_explorer;
            } else if (target == MZT_VIEW_FILES && ui->view == MZT_VIEW_FILES) {
                ui->files_freeroam = !ui->files_freeroam;
                ui->files_current_path[0] = '\0';
            } else {
                ui->view = target;
            }
            ui->selected_row = -1;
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
            /* 10 interactive half-star hit zones (10..100) */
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
            return true;
        }
        if (hit_id == ID_CHK_LIVE_MIRROR) {
            ui->queue_live_mirror = !ui->queue_live_mirror;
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

        /* Extension Catalogue controls */
        if (hit_id == ID_EXT_BACK) {
            if (st != NULL && st->ext_route_open && st->ext_in_detail) {
                mzt_ipc_ext_catalogue_browse(ipc, st->ext_destination, NULL);
            } else {
                ui->view = MZT_VIEW_LIBRARY;
            }
            return true;
        }
        if (hit_id >= ID_EXT_PILL_BASE && hit_id < ID_EXT_PILL_BASE + 3U) {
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
        if (hit_id >= ID_EXT_CARD_0_BASE && hit_id < ID_EXT_CARD_0_BASE + 6U) {
            int k = (int)(hit_id - ID_EXT_CARD_0_BASE);
            ui->ext_selected_card[0] = k;
            ui->ext_selected_card[1] = -1;
            if (st != NULL && st->ext_route_open && st->ext_section_count > 0U &&
                k < st->ext_sections[0].row_count) {
                int ridx = st->ext_sections[0].row_indices[k];
                if (ridx >= 0 && (size_t)ridx < st->ext_item_count) {
                    const mzt_ext_item *it = &st->ext_items[ridx];
                    if (it->playable && strcmp(it->kind, "track") == 0) {
                        mzt_ipc_ext_catalogue_direct_action(ipc, "play_now", it->row_index, st->ext_in_detail);
                    } else if (it->key[0] != '\0') {
                        mzt_ipc_ext_catalogue_detail(ipc, it->service, it->item_type, it->key, it->kind);
                    }
                }
            }
            return true;
        }
        if (hit_id >= ID_EXT_CARD_1_BASE && hit_id < ID_EXT_CARD_1_BASE + 5U) {
            ui->ext_selected_card[0] = -1;
            ui->ext_selected_card[1] = (int)(hit_id - ID_EXT_CARD_1_BASE);
            return true;
        }
        if (hit_id >= ID_EXT_MIX_ROW_BASE && hit_id < ID_EXT_MIX_ROW_BASE + 12U) {
            int m = (int)(hit_id - ID_EXT_MIX_ROW_BASE);
            if (st != NULL && st->ext_route_open && (size_t)m < st->ext_item_count) {
                const mzt_ext_item *it = &st->ext_items[m];
                if (it->playable) {
                    mzt_ipc_ext_catalogue_direct_action(ipc, "play_now", it->row_index, st->ext_in_detail);
                } else if (it->key[0] != '\0') {
                    mzt_ipc_ext_catalogue_detail(ipc, it->service, it->item_type, it->key, it->kind);
                }
            }
            return true;
        }
        if (hit_id == ID_EXT_ACCT_BTN || hit_id == ID_EXT_MORE_BTN) {
            mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
            return true;
        }

        /* Playlists toolbar actions (Play/Restore, New, Rename, Delete/Remove) */
        if (hit_id >= ID_PL_BTN_BASE && hit_id < ID_PL_BTN_BASE + 4U) {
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

        /* ArtistSidebar rows (clicking selected artist clears filter) */
        if (hit_id >= ID_AS_ROW_BASE && hit_id < ID_AS_ROW_BASE + (uint64_t)ui->vis_facet_count) {
            int i = (int)(hit_id - ID_AS_ROW_BASE);
            int fidx = ui->vis_facet_indices[i];
            if (fidx >= 0 && fidx < ui->catalog.facet_count) {
                const char *lbl = ui->catalog.facets[fidx].label;
                if (strcmp(ui->selected_facet, lbl) == 0) ui->selected_facet[0] = '\0';
                else cat_copy(ui->selected_facet, sizeof(ui->selected_facet), lbl);
            }
            ui->selected_album[0] = '\0';
            ui->library_scroll_y = 0.0;
            return true;
        }

        /* Playlists sidebar */
        if (hit_id == ID_SEC_AUTOSAVED_HDR) {
            ui->playlists_autosaved_collapsed = !ui->playlists_autosaved_collapsed;
            return true;
        }
        if (hit_id >= ID_SEC_ITEM_BASE && hit_id < ID_SEC_ITEM_BASE + 22U) {
            int idx = (int)(hit_id - ID_SEC_ITEM_BASE);
            ui->selected_playlist = idx;
            return true;
        }

        /* AlbumGrid tiles (rating star band, or select in Panels / toggle drawer in Explorer) */
        if (hit_id >= ID_ALBUM_TILE_BASE && hit_id < ID_ALBUM_TILE_BASE + (uint64_t)ui->vis_album_count) {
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
                if (ui->library_music_explorer) {
                    if (strcmp(ui->explorer_expanded_album, alb) == 0) ui->explorer_expanded_album[0] = '\0';
                    else cat_copy(ui->explorer_expanded_album, sizeof(ui->explorer_expanded_album), alb);
                } else {
                    if (strcmp(ui->selected_album, alb) == 0) ui->selected_album[0] = '\0';
                    else cat_copy(ui->selected_album, sizeof(ui->selected_album), alb);
                    ui->library_scroll_y = 0.0;
                }
            }
            return true;
        }

        /* LibraryMusicExplorer drawer track rows */
        if (hit_id >= ID_EXPLORER_ROW_BASE && hit_id < ID_EXPLORER_ROW_BASE + (uint64_t)ui->vis_drawer_row_count) {
            int dt = (int)(hit_id - ID_EXPLORER_ROW_BASE);
            if (ui->vis_drawer_rows[dt].occurrence_id[0] != '\0' || ui->vis_drawer_rows[dt].global_index >= 0) {
                mzt_ipc_queue_jump(ipc, ui->vis_drawer_rows[dt].occurrence_id, ui->vis_drawer_rows[dt].global_index);
            } else if (ui->vis_drawer_rows[dt].path[0] != '\0') {
                mzt_ipc_play_file(ipc, ui->vis_drawer_rows[dt].path);
            }
            return true;
        }

        /* RightSidebar compact queue rows */
        if (hit_id >= ID_RS_QUEUE_ROW_BASE && hit_id < ID_RS_QUEUE_ROW_BASE + (uint64_t)ui->vis_rs_row_count) {
            int i = (int)(hit_id - ID_RS_QUEUE_ROW_BASE);
            mzt_ipc_queue_jump(ipc, ui->vis_rs_rows[i].occurrence_id, ui->vis_rs_rows[i].global_index);
            return true;
        }

        /* Main table / Search / Files rows */
        if (hit_id >= ID_ROW_BASE && hit_id < ID_SH_ROOT) {
            uint64_t off = hit_id - ID_ROW_BASE;
            int slot = (int)(off / 16ULL);
            int col_off = (int)(off % 16ULL);
            if (slot >= 0 && slot < ui->vis_row_count) {
                if (ui->view == MZT_VIEW_FILES) {
                    int fidx = ui->vis_rows[slot].global_index;
                    if (fidx >= 0 && fidx < ui->files_entry_count) {
                        if (ui->files_entries[fidx].is_dir) {
                            cat_copy(ui->files_current_path, sizeof(ui->files_current_path),
                                     ui->files_entries[fidx].full_path);
                            ui->selected_row = -1;
                        } else {
                            ui->selected_row = fidx;
                            mzt_ipc_play_file(ipc, ui->files_entries[fidx].full_path);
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
                if (ui->view == MZT_VIEW_QUEUE) {
                    if (ui->vis_rows[slot].occurrence_id[0] != '\0' || ui->vis_rows[slot].global_index >= 0) {
                        mzt_ipc_queue_jump(ipc, ui->vis_rows[slot].occurrence_id, ui->vis_rows[slot].global_index);
                    }
                } else if (ui->view == MZT_VIEW_PLAYLISTS && st != NULL && st->conn == MZT_CONN_CONNECTED &&
                           ui->selected_playlist >= 0 && ui->selected_playlist < 12 &&
                           (size_t)ui->selected_playlist < st->playlist_count) {
                    mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                          st->playlists[ui->selected_playlist].core_id, slot);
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

        /* Escape closes any floating popup or dialog first */
        if (key == SDLK_ESCAPE && (ui->open_menu_idx >= 0 || ui->ext_dropdown_open ||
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
            if (key == SDLK_ESCAPE) { set_search_focus(ui, false, win); return true; }
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                if (ui->view == MZT_VIEW_SEARCH) {
                    ui->live_search_dirty = false;
                    cat_copy(ui->live_search_sent, sizeof(ui->live_search_sent), ui->search_input);
                    mzt_ipc_search_v2(ipc, ui->search_input, ui->live_search_fuzzy, 0, 100);
                }
                set_search_focus(ui, false, win);
                return true;
            }
            if (key == SDLK_BACKSPACE) {
                size_t len = strlen(ui->search_input);
                while (len > 0U) {
                    len--;
                    unsigned char ch = (unsigned char)ui->search_input[len];
                    ui->search_input[len] = '\0';
                    if ((ch & 0xC0U) != 0x80U) break;
                }
                ui->live_search_dirty = true;
                ui->live_search_dirty_ms = mzt_now_ms();
                return true;
            }
            return false;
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
            if (ui->view != MZT_VIEW_QUEUE) ui->view = MZT_VIEW_SEARCH;
            set_search_focus(ui, true, win);
            return true;
        }
        if (key == SDLK_SLASH) {
            if (ui->view != MZT_VIEW_QUEUE) ui->view = MZT_VIEW_SEARCH;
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
            const mzt_cat_track *act = mzt_resolve_active_track(ui, st);
            ui->view = MZT_VIEW_LIBRARY;
            if (act != NULL) {
                cat_copy(ui->selected_facet, sizeof(ui->selected_facet), act->artist);
                cat_copy(ui->selected_album, sizeof(ui->selected_album), act->album);
            }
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
