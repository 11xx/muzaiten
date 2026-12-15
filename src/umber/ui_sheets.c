#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <strings.h>

const char *const mzt_vault_labels[3] = {"OS keyring", "Memory for this session", "Passphrase vault"};

int mzt_vault_choice(const char *backend) {
    if (!strcasecmp(backend, "memory") || !strcasecmp(backend, "session-memory")) return 1;
    return !strcasecmp(backend, "passphrase") ? 2 : 0;
}

const char *mzt_ext_toggle_label(const mzt_ipc_state *state, bool enabled) {
    if (mzt_ext_storage_waiting(state))
        return state->ext_storage_error[0] ? "Storage unavailable" : "Waiting for storage...";
    return enabled ? "Disable" : "Enable";
}

static const char *ext_friendly_status_label(const mzt_ext_info *ex) {
    if (ex == NULL) return "Unavailable";
    if (ex->update_available) return "Update ready";
    const char *st = ex->state;
    if (st[0] == '\0') return ex->enabled ? "Ready" : "Disabled";
    if (strcasecmp(st, "disabled") == 0) return "Disabled";
    if (strcasecmp(st, "needs-update") == 0 || strcasecmp(st, "needs_update") == 0) return "Needs an update";
    if (strcasecmp(st, "needs-approval") == 0 || strcasecmp(st, "needs_approval") == 0) return "Needs approval";
    if (strcasecmp(st, "stopped") == 0) return "Ready (idle)";
    if (strcasecmp(st, "starting") == 0) return "Starting...";
    if (strcasecmp(st, "crashed") == 0) return "Crashed";
    if (strcasecmp(st, "refused") == 0) return "Unavailable";
    if (strcasecmp(st, "needs-sign-in") == 0 || strcasecmp(st, "needs_sign_in") == 0) return "Needs sign-in";
    if (strcasecmp(st, "needs-attention") == 0 || strcasecmp(st, "needs_attention") == 0) return "Needs attention";
    if (strcasecmp(st, "ready") == 0 || strcasecmp(st, "connected") == 0) return "Ready";
    return "Unavailable";
}

static uint32_t ext_state_badge_bg(const mzt_theme *th, const char *state) {
    if (state == NULL || state[0] == '\0') return th->btn_normal;
    if (strcasecmp(state, "ready") == 0 || strcasecmp(state, "ready (idle)") == 0 ||
        strcasecmp(state, "connected") == 0) return th->ok_bg;
    if (strcasecmp(state, "crashed") == 0 || strcasecmp(state, "refused") == 0 ||
        strcasecmp(state, "unavailable") == 0 || strcasecmp(state, "error") == 0) return th->err_bg;
    if (strcasecmp(state, "needs-sign-in") == 0 || strcasecmp(state, "needs_sign_in") == 0 ||
        strcasecmp(state, "needs sign-in") == 0 || strcasecmp(state, "update ready") == 0 ||
        strcasecmp(state, "needs approval") == 0 || strcasecmp(state, "needs-approval") == 0 ||
        strcasecmp(state, "needs-attention") == 0 || strcasecmp(state, "needs_attention") == 0 ||
        strcasecmp(state, "needs attention") == 0 || strcasecmp(state, "starting") == 0 ||
        strcasecmp(state, "starting...") == 0) return th->info_bg;
    return th->btn_normal;
}

static uint32_t ext_state_badge_fg(const mzt_theme *th, const char *state) {
    if (state == NULL || state[0] == '\0') return th->text_muted;
    if (strcasecmp(state, "ready") == 0 || strcasecmp(state, "ready (idle)") == 0 ||
        strcasecmp(state, "connected") == 0) return th->ok_text;
    if (strcasecmp(state, "crashed") == 0 || strcasecmp(state, "refused") == 0 ||
        strcasecmp(state, "unavailable") == 0 || strcasecmp(state, "error") == 0) return th->err_text;
    if (strcasecmp(state, "needs-sign-in") == 0 || strcasecmp(state, "needs_sign_in") == 0 ||
        strcasecmp(state, "needs sign-in") == 0 || strcasecmp(state, "update ready") == 0 ||
        strcasecmp(state, "needs approval") == 0 || strcasecmp(state, "needs-approval") == 0 ||
        strcasecmp(state, "needs-attention") == 0 || strcasecmp(state, "needs_attention") == 0 ||
        strcasecmp(state, "needs attention") == 0 || strcasecmp(state, "starting") == 0 ||
        strcasecmp(state, "starting...") == 0) return th->info_text;
    return th->text_secondary;
}

static void ext_mgr_push_clipped(mzt_ui *ui, mzt_ext_mgr_hit_kind kind, const gishur_box *rect,
                                 const gishur_box *vp, int ext_idx, int aux_idx) {
    if (ui == NULL || rect == NULL || vp == NULL) return;
    float x0 = rect->x > vp->x ? rect->x : vp->x;
    float y0 = rect->y > vp->y ? rect->y : vp->y;
    float x1 = (rect->x + rect->width) < (vp->x + vp->width) ? (rect->x + rect->width) : (vp->x + vp->width);
    float y1 = (rect->y + rect->height) < (vp->y + vp->height) ? (rect->y + rect->height) : (vp->y + vp->height);
    if (x1 <= x0 + 1.0f || y1 <= y0 + 1.0f) return;
    gishur_box cb = {x0, y0, x1 - x0, y1 - y0, gishur_attach_idx_invalid(), 0U};
    (void)mzt_ext_mgr_hits_push(ui, kind, &cb, ext_idx, aux_idx);
}

static void report_button(mzt_ui *ui, const gishur_box *vp, uint16_t clip, bool blocked, int index,
                          const mzt_report_group *group, mzt_ext_mgr_hit_kind kind, const char *label,
                          float x, float y, float width) {
    gishur_box b = {.x = x, .y = y, .width = width, .height = 25.0f};
    const bool focused = kind == ui->report_focus_kind && strcmp(group->target, ui->report_focus) == 0;
    const bool hover = !blocked && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp) &&
                       mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
    mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &b, label, false, focused, hover, clip);
    int before = ui->ext_mgr_hit_count;
    ext_mgr_push_clipped(ui, kind, &b, vp, ui->ext_mgr_selected, index);
    if (before < ui->ext_mgr_hit_count)
        snprintf(ui->ext_mgr_hits[before].report_target, sizeof(ui->ext_mgr_hits[before].report_target),
                 "%s", group->target);
}

static const char *report_reason(const mzt_report_group *group) {
    if (strcmp(group->reason, "unbound") == 0) return "Held, original account unknown";
    if (strcmp(group->reason, "retired") == 0) return "Held, retired connection";
    if (strcmp(group->reason, "disconnected") == 0) return "Held, reconnect the original account";
    if (strcmp(group->reason, "pending") == 0) return "Waiting for acknowledgement";
    return "Held, reporting unavailable";
}

static void report_rows(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_ext_info *ext,
                        const gishur_box *vp, uint16_t clip, bool blocked, float *y) {
    bool available = ipc->conn == MZT_CONN_CONNECTED && !mzt_ext_storage_waiting(ipc);
    bool confirming = false;
    for (size_t i = 0; i < ext->report_count; ++i) {
        const mzt_report_group *group = &ext->reports[i];
        const bool confirm = available && strcmp(ui->report_confirm, group->target) == 0;
        confirming |= confirm;
        const float top = *y;
        *y += 76.0f;
        if (top + 76.0f < vp->y || top > vp->y + vp->height) continue;
        const float x = vp->x + 8.0f;
        gishur_box line = {.x = x, .y = top, .width = vp->width - 20.0f, .height = 20.0f};
        const char *title = mzt_arena_printf(ui, "%s%lld report%s · %.8s%s%s",
            confirm ? "Discard " : "", (long long)group->count, group->count == 1 ? "" : "s",
            group->connection, group->connection[0] ? " · " : "", report_reason(group));
        mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &line, mzt_arena_ellipsize(ui, title, line.width, STYLE_SMALL),
                      STYLE_SMALL, confirm ? ui->theme->err_text : ui->theme->text_primary, false, false, clip);
        line.y += 20.0f;
        const char *note = confirm ? "Stops local retries. Keeps listening history." :
            (!available ? "Reconnect to manage reports." :
             (group->visible == 0 ? "Warning hidden. Reports retained." :
              (group->can_retry ? "Retry uses the same destination. Hide keeps reports." :
                                  "Hide keeps reports. Discard stops local retries.")));
        if (!confirm && available && group->visible > 0 && group->visible < group->count)
            note = mzt_arena_printf(ui, "%lld hidden. Discard covers all %lld reports in this group.",
                (long long)(group->count - group->visible), (long long)group->count);
        mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &line, mzt_arena_ellipsize(ui, note, line.width, STYLE_CAPTION),
                      STYLE_CAPTION, ui->theme->text_secondary, false, false, clip);
        if (!available) continue;
        float bx = x;
        const float by = top + 42.0f;
        if (confirm) {
            report_button(ui, vp, clip, blocked, (int)i, group, MZT_MGR_HIT_REPORT_CANCEL, "Cancel", bx + 108, by, 76);
            report_button(ui, vp, clip, blocked, (int)i, group, MZT_MGR_HIT_REPORT_CONFIRM, "Discard", bx, by, 96);
        } else {
            if (group->can_retry) {
                report_button(ui, vp, clip, blocked, (int)i, group, MZT_MGR_HIT_REPORT_RETRY, "Retry", bx, by, 58);
                bx += 64;
            }
            if (group->visible) {
                report_button(ui, vp, clip, blocked, (int)i, group, MZT_MGR_HIT_REPORT_HIDE, "Hide warning", bx, by, 104);
                bx += 110;
            }
            report_button(ui, vp, clip, blocked, (int)i, group, MZT_MGR_HIT_REPORT_DISCARD, "Discard...", fmaxf(bx, x + 108), by, 82);
        }
    }
    if (!confirming) ui->report_confirm[0] = '\0';
}

static float ext_pref_row_height(const mzt_ext_setting_field *f, const mzt_ext_pref_draft_val *dv) {
    float h = 28.0f;
    if (f->type == MZT_EXT_SETTING_BOOL) h = 26.0f;
    else if (f->type == MZT_EXT_SETTING_TEXT) h = 46.0f;
    if (f->description[0] != '\0') h += 16.0f;
    if (dv->err[0] != '\0') h += 16.0f;
    return h + 8.0f;
}

static void ext_mgr_render_prefs_editor(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_ext_info *sel,
                                        const gishur_box *card, uint16_t dclip, float dy,
                                        bool popup_blocks_hover) {
    const mzt_theme *th = ui->theme;
    const mzt_ext_settings_state *es = &ipc->ext_settings;
    bool busy = es->loading || es->saving;

    /* Sub-header: title + scope/restart note */
    gishur_box sh_l = {card->x + 14.0f, dy, 96.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &sh_l, "Preferences", STYLE_SMALL_BOLD,
                  th->text_primary, false, false, dclip);
    gishur_box sh_r = {card->x + 114.0f, dy, card->width - 128.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
    if (sh_r.width > 40.0f) {
        const char *scope_note = "Extension-global · Applies after helper restart";
        mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &sh_r,
                      mzt_arena_ellipsize(ui, scope_note, sh_r.width, STYLE_CAPTION),
                      STYLE_CAPTION, th->text_secondary, false, false, dclip);
    }
    dy += 20.0f;

    /* Restart-required indicator banner */
    if (es->restart_required) {
        gishur_box rban = {card->x + 12.0f, dy, card->width - 24.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, ID_SH_EXT_DETAIL_VP, &rban, 4.0f, th->info_bg, dclip);
        mzt_emit_border(ui, ID_SH_EXT_DETAIL_VP, &rban, 4.0f, 1.0f, th->status_warn, dclip);
        gishur_box rtxt = {rban.x + 8.0f, rban.y, rban.width - 16.0f, rban.height, gishur_attach_idx_invalid(), 0U};
        const char *rmsg = "Restart required: restart the extension helper to apply saved changes.";
        mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &rtxt,
                      mzt_arena_ellipsize(ui, rmsg, rtxt.width, STYLE_CAPTION),
                      STYLE_CAPTION, th->info_text, false, false, dclip);
        if (ui->hover_deadline_ms > 0.0 && mzt_hover_hit(ui, &rban, !popup_blocks_hover &&
            mzt_point_in_box(ui->mouse_x, ui->mouse_y, card))) {
            ui->hover_text = rmsg;
        }
        dy += 26.0f;
    }

    /* Validation / save / host error notice */
    const char *pmsg = ui->ext_mgr_prefs_notice[0] != '\0'
        ? ui->ext_mgr_prefs_notice
        : (es->has_error && es->error[0] != '\0' ? es->error : "");
    bool perr = ui->ext_mgr_prefs_notice[0] != '\0'
        ? ui->ext_mgr_prefs_notice_is_error
        : es->has_error;
    if (pmsg[0] != '\0') {
        gishur_box nban = {card->x + 12.0f, dy, card->width - 24.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, ID_SH_EXT_DETAIL_VP, &nban, 4.0f, perr ? th->err_bg : th->ok_bg, dclip);
        mzt_emit_border(ui, ID_SH_EXT_DETAIL_VP, &nban, 4.0f, 1.0f, perr ? th->err_red : th->ok_green, dclip);
        gishur_box ntxt = {nban.x + 8.0f, nban.y, nban.width - 16.0f, nban.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &ntxt,
                      mzt_arena_ellipsize(ui, pmsg, ntxt.width, STYLE_CAPTION),
                      STYLE_CAPTION, perr ? th->err_text : th->ok_text, false, false, dclip);
        if (ui->hover_deadline_ms > 0.0 && mzt_hover_hit(ui, &nban, !popup_blocks_hover &&
            mzt_point_in_box(ui->mouse_x, ui->mouse_y, card))) {
            ui->hover_text = pmsg;
        }
        dy += 26.0f;
    }

    /* Scrollable form viewport */
    float act_bar_h = 38.0f;
    float prefs_h = (card->y + card->height - act_bar_h - 6.0f) - dy;
    if (prefs_h < 48.0f) prefs_h = 48.0f;
    gishur_box prefs_box = {card->x + 12.0f, dy, card->width - 24.0f, prefs_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_SH_EXT_DETAIL_VP, &prefs_box, 4.0f, th->surface_content, dclip);
    uint16_t pclip = mzt_push_clip_intersect(ui, &prefs_box, dclip);

    int fc = es->field_count;
    if (fc > ui->ext_mgr_prefs_field_count) fc = ui->ext_mgr_prefs_field_count;
    float total_h = 12.0f;
    for (int i = 0; i < fc; ++i) {
        total_h += ext_pref_row_height(&es->fields[i], &ui->ext_mgr_prefs_draft[i]);
    }
    double pmax = (double)total_h - (double)prefs_box.height;
    if (pmax < 0.0) pmax = 0.0;
    ui->ext_mgr_prefs_max_scroll = pmax;
    if (ui->ext_mgr_prefs_scroll_y < 0.0) ui->ext_mgr_prefs_scroll_y = 0.0;
    if (ui->ext_mgr_prefs_scroll_y > pmax) ui->ext_mgr_prefs_scroll_y = pmax;

    float fy = prefs_box.y + 6.0f - (float)ui->ext_mgr_prefs_scroll_y;
    float fx = prefs_box.x + 8.0f;
    float fw = prefs_box.width - 20.0f;
    if (fw < 80.0f) fw = 80.0f;
    bool open_choice_visible = false;

    for (int i = 0; i < fc; ++i) {
        const mzt_ext_setting_field *f = &es->fields[i];
        const mzt_ext_pref_draft_val *dv = &ui->ext_mgr_prefs_draft[i];
        float rh = ext_pref_row_height(f, dv);
        float row_top = fy;
        fy += rh;
        if (row_top + rh < prefs_box.y - 2.0f || row_top > prefs_box.y + prefs_box.height + 2.0f) {
            continue;
        }
        if (i > 0) {
            mzt_emit_fill_xywh(ui, ID_SH_EXT_DETAIL_VP, fx, row_top - 4.0f, fw, 1.0f, 0.0f,
                               th->hairline_dark, pclip);
        }

        float cy = row_top;
        bool in_vp = !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &prefs_box);
        if (f->type == MZT_EXT_SETTING_BOOL) {
            gishur_box rbox = {fx, cy, fw, 24.0f, gishur_attach_idx_invalid(), 0U};
            bool hov = in_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rbox);
            if (hov) mzt_emit_fill(ui, ID_SH_EXT_DETAIL_VP, &rbox, 4.0f, th->row_hover, pclip);
            gishur_box lb = {fx + 2.0f, cy, fw - 76.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &lb,
                          mzt_arena_ellipsize(ui, f->label, lb.width, STYLE_SMALL_BOLD),
                          STYLE_SMALL_BOLD, th->text_primary, false, false, pclip);
            gishur_box sb_txt = {fx + fw - 70.0f, cy, 28.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &sb_txt, dv->b ? "On" : "Off",
                          STYLE_CAPTION, dv->b ? th->accent : th->text_muted, true, false, pclip);
            gishur_box swb = {fx + fw - 38.0f, cy + 2.0f, 38.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_adwaita_switch(ui, ID_SH_EXT_DETAIL_VP, &swb, dv->b, false, pclip);
            if (!busy) {
                ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_BOOL, &rbox, &prefs_box, ui->ext_mgr_selected, i);
            }
            cy += 26.0f;
        } else if (f->type == MZT_EXT_SETTING_CHOICE) {
            float lbl_w = floorf(fw * 0.44f);
            if (lbl_w < 84.0f) lbl_w = 84.0f;
            float cb_w = fw - lbl_w - 8.0f;
            if (cb_w < 96.0f) cb_w = 96.0f;
            gishur_box lb = {fx + 2.0f, cy, lbl_w, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &lb,
                          mzt_arena_ellipsize(ui, f->label, lb.width, STYLE_SMALL_BOLD),
                          STYLE_SMALL_BOLD, th->text_primary, false, false, pclip);
            int cidx = (dv->choice_idx >= 0 && dv->choice_idx < f->option_count) ? dv->choice_idx : 0;
            const char *clbl = f->option_count > 0 ? f->options[cidx].label : "";
            gishur_box cbox = {fx + fw - cb_w, cy, cb_w, 24.0f, gishur_attach_idx_invalid(), 0U};
            bool is_open = (ui->ext_mgr_prefs_choice_open == i);
            mzt_emit_combo_box(ui, ID_SH_EXT_DETAIL_VP, &cbox, clbl, is_open, !busy,
                               in_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbox), pclip);
            if (is_open) {
                ui->ext_mgr_prefs_choice_anchor = cbox;
                open_choice_visible = true;
            }
            if (!busy) {
                ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_CHOICE, &cbox, &prefs_box, ui->ext_mgr_selected, i);
            }
            cy += 28.0f;
        } else if (f->type == MZT_EXT_SETTING_INT) {
            float ctrl_w = 148.0f;
            float lbl_w = fw - ctrl_w - 8.0f;
            if (lbl_w < 80.0f) lbl_w = 80.0f;
            const char *lbl_full = f->label;
            if (f->has_min && f->has_max && f->has_step && f->step_val > 1) {
                lbl_full = mzt_arena_printf(ui, "%s [%lld..%lld, step %lld]", f->label,
                                            (long long)f->min_val, (long long)f->max_val, (long long)f->step_val);
            } else if (f->has_min && f->has_max) {
                lbl_full = mzt_arena_printf(ui, "%s [%lld..%lld]", f->label,
                                            (long long)f->min_val, (long long)f->max_val);
            } else if (f->has_min) {
                lbl_full = mzt_arena_printf(ui, "%s [>= %lld]", f->label, (long long)f->min_val);
            } else if (f->has_max) {
                lbl_full = mzt_arena_printf(ui, "%s [<= %lld]", f->label, (long long)f->max_val);
            }
            gishur_box lb = {fx + 2.0f, cy, lbl_w, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &lb,
                          mzt_arena_ellipsize(ui, lbl_full, lb.width, STYLE_SMALL_BOLD),
                          STYLE_SMALL_BOLD, th->text_primary, false, false, pclip);
            float cx = fx + fw - ctrl_w;
            gishur_box bdec = {cx, cy, 24.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box ibox = {cx + 28.0f, cy, 92.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box binc = {cx + 124.0f, cy, 24.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_kv_button_ex(ui, ID_SH_EXT_DETAIL_VP, &bdec, "-", false, false, !busy,
                                  in_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bdec), pclip);
            bool focused = (ui->ext_mgr_prefs_focus_field == i && ui->ext_prefs_input.focused);
            if (focused) {
                mzt_emit_text_input(ui, ID_SH_EXT_DETAIL_VP, &ibox, &ui->ext_prefs_input,
                                    "", STYLE_SMALL, 6.0f, 6.0f, 4.0f, pclip,
                                    &ui->last_ext_prefs_text_box);
                if (dv->err[0] != '\0') {
                    mzt_emit_border(ui, ID_SH_EXT_DETAIL_VP, &ibox, 4.0f, 1.5f, th->err_red, pclip);
                }
            } else {
                mzt_emit_fill(ui, ID_SH_EXT_DETAIL_VP, &ibox, 4.0f, th->input_bg, pclip);
                mzt_emit_border(ui, ID_SH_EXT_DETAIL_VP, &ibox, 4.0f,
                                dv->err[0] != '\0' ? 1.5f : 1.0f,
                                dv->err[0] != '\0' ? th->err_red : th->btn_border, pclip);
                gishur_box itxt = {ibox.x + 6.0f, ibox.y, ibox.width - 12.0f, ibox.height,
                                   gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &itxt,
                              mzt_arena_ellipsize(ui, dv->text, itxt.width, STYLE_SMALL),
                              STYLE_SMALL, th->text_primary, false, false, pclip);
            }
            mzt_emit_kv_button_ex(ui, ID_SH_EXT_DETAIL_VP, &binc, "+", false, false, !busy,
                                  in_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &binc), pclip);
            if (!busy) {
                ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_INT_DEC, &bdec, &prefs_box, ui->ext_mgr_selected, i);
                ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_TEXT, &ibox, &prefs_box, ui->ext_mgr_selected, i);
                ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_INT_INC, &binc, &prefs_box, ui->ext_mgr_selected, i);
            }
            cy += 28.0f;
        } else {
            /* MZT_EXT_SETTING_TEXT */
            int lim = (f->has_max_length && f->max_length > 0 && f->max_length <= MZT_EXT_SETTINGS_TEXT_MAX)
                ? f->max_length : MZT_EXT_SETTINGS_TEXT_MAX;
            size_t cur_len = strlen(dv->text);
            const char *cnt_s = mzt_arena_printf(ui, "%zu/%d", cur_len, lim);
            float cnt_w = mzt_measure_text_w(ui, cnt_s, STYLE_CAPTION) + 6.0f;
            gishur_box lb = {fx + 2.0f, cy, fw - cnt_w - 6.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &lb,
                          mzt_arena_ellipsize(ui, f->label, lb.width, STYLE_SMALL_BOLD),
                          STYLE_SMALL_BOLD, th->text_primary, false, false, pclip);
            gishur_box cb = {fx + fw - cnt_w, cy, cnt_w, 18.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &cb, cnt_s, STYLE_CAPTION,
                          cur_len > (size_t)lim ? th->err_text : th->text_muted, false, true, pclip);
            gishur_box ibox = {fx, cy + 20.0f, fw, 24.0f, gishur_attach_idx_invalid(), 0U};
            bool focused = (ui->ext_mgr_prefs_focus_field == i && ui->ext_prefs_input.focused);
            if (focused) {
                mzt_emit_text_input(ui, ID_SH_EXT_DETAIL_VP, &ibox, &ui->ext_prefs_input,
                                    "Enter value...", STYLE_SMALL, 6.0f, 6.0f, 4.0f, pclip,
                                    &ui->last_ext_prefs_text_box);
                if (dv->err[0] != '\0') {
                    mzt_emit_border(ui, ID_SH_EXT_DETAIL_VP, &ibox, 4.0f, 1.5f, th->err_red, pclip);
                }
            } else {
                mzt_emit_fill(ui, ID_SH_EXT_DETAIL_VP, &ibox, 4.0f, th->input_bg, pclip);
                mzt_emit_border(ui, ID_SH_EXT_DETAIL_VP, &ibox, 4.0f,
                                dv->err[0] != '\0' ? 1.5f : 1.0f,
                                dv->err[0] != '\0' ? th->err_red : th->btn_border, pclip);
                gishur_box itxt = {ibox.x + 6.0f, ibox.y, ibox.width - 12.0f, ibox.height,
                                   gishur_attach_idx_invalid(), 0U};
                bool empty = (dv->text[0] == '\0');
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &itxt,
                              empty ? "Empty" : mzt_arena_ellipsize(ui, dv->text, itxt.width, STYLE_SMALL),
                              STYLE_SMALL, empty ? th->text_muted : th->text_primary, false, false, pclip);
            }
            if (!busy) {
                ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_TEXT, &ibox, &prefs_box, ui->ext_mgr_selected, i);
            }
            cy += 46.0f;
        }

        if (f->description[0] != '\0') {
            gishur_box db = {fx + 2.0f, cy, fw - 4.0f, 15.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &db,
                          mzt_arena_ellipsize(ui, f->description, db.width, STYLE_CAPTION),
                          STYLE_CAPTION, th->text_secondary, false, false, pclip);
            if (ui->hover_deadline_ms > 0.0 && mzt_hover_hit(ui, &db, in_vp)) {
                ui->hover_text = mzt_arena_printf(ui, "%s\n%s", f->label, f->description);
            }
            cy += 16.0f;
        }
        if (dv->err[0] != '\0') {
            gishur_box eb = {fx + 2.0f, cy, fw - 4.0f, 15.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &eb,
                          mzt_arena_ellipsize(ui, dv->err, eb.width, STYLE_CAPTION),
                          STYLE_CAPTION, th->err_text, false, false, pclip);
            if (ui->hover_deadline_ms > 0.0 && mzt_hover_hit(ui, &eb, in_vp)) {
                ui->hover_text = dv->err;
            }
        }
    }
    if (ui->ext_mgr_prefs_choice_open >= 0 && !open_choice_visible) {
        ui->ext_mgr_prefs_choice_open = -1;
    }

    mzt_emit_overlay_scrollbar_ex(ui, &ui->ext_mgr_prefs_sb, &prefs_box,
                                  ui->ext_mgr_prefs_scroll_y, pmax,
                                  (double)prefs_box.height,
                                  ID_SH_EXT_DETAIL_VP, pclip, true);

    /* Bottom pinned action bar: [Back] [Reset to defaults] ... [Save] */
    float ay = card->y + card->height - 34.0f;
    gishur_box bback = {card->x + 12.0f, ay, 62.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &bback, "Back", false, false,
                       !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bback), dclip);
    ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_BACK, &bback, card, ui->ext_mgr_selected, 0);

    gishur_box breset = {bback.x + bback.width + 8.0f, ay, 128.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_kv_button_ex(ui, ID_SH_EXT_DETAIL_VP, &breset, "Reset to defaults", false, false, !busy,
                          !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &breset), dclip);
    if (!busy) {
        ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_RESET, &breset, card, ui->ext_mgr_selected, 0);
    }

    float save_w = 78.0f;
    gishur_box bsave = {card->x + card->width - 12.0f - save_w, ay, save_w, 26.0f,
                        gishur_attach_idx_invalid(), 0U};
    mzt_emit_kv_button_ex(ui, ID_SH_EXT_DETAIL_VP, &bsave, es->saving ? "Saving..." : "Save",
                          true, false, !busy,
                          !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bsave), dclip);
    if (!busy) {
        ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_SAVE, &bsave, card, ui->ext_mgr_selected, 0);
    }
    (void)sel;
}

void mzt_ui_build_sheet_overlay(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh, umber_frame *out_frame) {
    const mzt_layout_config *cfg = &ui->layout;
    const mzt_theme *th = ui->theme;
    gishur_box b = {0};

    bool compact_h = (vh < 460.0f);
    bool is_settings = (ui->active_sheet == MZT_SHEET_SETTINGS);
    if (is_settings && ui->hub.open && ui->hub.page != MZT_SETTINGS_PLAYBACK) {
        mzt_settings_emit(ui, ipc, vw, vh);
        out_frame->count = ui->cmd_count;
        return;
    }
    float rail = is_settings ? mzt_settings_rail_width(vw) : 0;
    bool two_col = is_settings && !compact_h && vw - rail >= 740.0f;
    bool two_col_mgr = !is_settings && !compact_h && vw >= 780.0f && vh >= 520.0f;
    float card_w = is_settings ? fminf(720, vw - rail - 24) : fminf(vw - 32, two_col_mgr ? 860 : 540);
    if (card_w < 300.0f) card_w = 300.0f;

    p6_select *active_sel = NULL;
    uint64_t active_trig_id = 0ULL;
    if (is_settings) {
        if (ui->repeat_select.expanded) {
            active_sel = &ui->repeat_select;
            active_trig_id = ID_SH_REP_TRIG;
            ui->shuffle_select.popover_flipped = false;
        } else if (ui->shuffle_select.expanded) {
            active_sel = &ui->shuffle_select;
            active_trig_id = ID_SH_SHUF_TRIG;
            ui->repeat_select.popover_flipped = false;
        } else {
            ui->repeat_select.popover_flipped = false;
            ui->shuffle_select.popover_flipped = false;
        }
    }

    float left_col_w = two_col ? floorf((card_w - 40.0f - 18.0f) * 0.52f) : (card_w - 40.0f);
    float pop_w = floorf((left_col_w - 10.0f) * 0.5f);
    bool pop_flipped = false;
    gishur_frame sgf = {0};

    for (int pass = 0; pass < 2; ++pass) {
        ui->sheet_env_rev++;
        gishur_solve_config scfg = {
            .viewport_width = vw,
            .viewport_height = vh,
            .env_rev = gishur_rev_make(ui->sheet_env_rev),
            .mode_flags = GISHUR_MODE_CORE | GISHUR_MODE_POPOVER,
            .text_host = {.measure = mzt_gishur_umber_measure, .user_data = ui},
        };
        if (gishur_frame_begin(ui->sheet_gctx, &scfg) != GISHUR_OK) {
            ui->has_sheet_gframe = false;
            return;
        }

        gishur_decl sr = gishur_decl_default(gishur_id_make(ID_SH_ROOT), gishur_node_idx_invalid());
        sr.axis = GISHUR_AXIS_VERTICAL;
        sr.main_align = GISHUR_ALIGN_CENTER;
        sr.cross_align = GISHUR_ALIGN_CENTER;
        sr.width = gishur_size_fixed(vw);
        sr.height = gishur_size_fixed(vh);
        sr.padding = is_settings ? gishur_edges_make(12 + rail, 12, 8, 8)
                                 : gishur_edges_xy(16, compact_h ? 8 : 16);
        gishur_node_idx n_sroot = mzt_push_node(ui->sheet_gctx, &sr);

        gishur_decl sc = gishur_decl_default(gishur_id_make(ID_SH_CARD), n_sroot);
        sc.axis = GISHUR_AXIS_VERTICAL;
        sc.cross_align = GISHUR_ALIGN_STRETCH;
        sc.width = gishur_size_fixed(card_w);
        sc.height = is_settings && vh >= 540 ? gishur_size_fixed(fminf(vh - 24, 634))
                                              : gishur_size_fit(0.0f, 0.0f);
        sc.padding = gishur_edges_xy(20.0f, compact_h ? 10.0f : 16.0f);
        sc.gap = compact_h ? 6.0f : 10.0f;
        gishur_node_idx n_sh_card = mzt_push_node(ui->sheet_gctx, &sc);

        /* Header */
        gishur_decl shdr = gishur_decl_default(gishur_id_make(ID_SH_HDR), n_sh_card);
        shdr.axis = GISHUR_AXIS_HORIZONTAL;
        shdr.cross_align = GISHUR_ALIGN_CENTER;
        shdr.width = gishur_size_grow(0.0f, 0.0f);
        shdr.height = gishur_size_fixed(24.0f);
        shdr.gap = 8.0f;
        gishur_node_idx n_shdr = mzt_push_node(ui->sheet_gctx, &shdr);

        const char *stitle = is_settings ? "Playback and layout" : "Extensions";
        mzt_push_text_node(ui->sheet_gctx, ID_SH_TITLE, n_shdr, stitle, STYLE_HEADING,
                           gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(22.0f));
        if (is_settings) {
            gishur_decl sclose = gishur_decl_default(gishur_id_make(ID_SH_CLOSE), n_shdr);
            sclose.width = gishur_size_fixed(58.0f);
            sclose.height = gishur_size_fixed(24.0f);
            mzt_push_node(ui->sheet_gctx, &sclose);
        }

        const char *ssub = is_settings
            ? "Playback changes take effect immediately."
            : "Extensions run locally with your user permissions and are not sandboxed.";
        mzt_push_text_node(ui->sheet_gctx, ID_SH_SUBTITLE, n_sh_card, ssub, STYLE_CAPTION,
                           gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));

        gishur_node_idx n_rep_trig = gishur_node_idx_invalid();
        gishur_node_idx n_shuf_trig = gishur_node_idx_invalid();

        if (is_settings) {
            gishur_node_idx n_left = n_sh_card;
            gishur_node_idx n_right = gishur_node_idx_invalid();
            if (two_col) {
                gishur_decl cols = gishur_decl_default(gishur_id_make(ID_SH_COLUMNS), n_sh_card);
                cols.axis = GISHUR_AXIS_HORIZONTAL;
                cols.cross_align = GISHUR_ALIGN_START;
                cols.width = gishur_size_grow(0.0f, 0.0f);
                cols.height = gishur_size_fit(0.0f, 0.0f);
                cols.gap = 18.0f;
                gishur_node_idx n_cols = mzt_push_node(ui->sheet_gctx, &cols);

                gishur_decl cl = gishur_decl_default(gishur_id_make(ID_SH_COL_LEFT), n_cols);
                cl.axis = GISHUR_AXIS_VERTICAL;
                cl.cross_align = GISHUR_ALIGN_STRETCH;
                cl.width = gishur_size_fixed(left_col_w);
                cl.height = gishur_size_fit(0.0f, 0.0f);
                cl.gap = 8.0f;
                n_left = mzt_push_node(ui->sheet_gctx, &cl);

                gishur_decl cr = gishur_decl_default(gishur_id_make(ID_SH_COL_RIGHT), n_cols);
                cr.axis = GISHUR_AXIS_VERTICAL;
                cr.cross_align = GISHUR_ALIGN_STRETCH;
                cr.width = gishur_size_grow(200.0f, 0.0f);
                cr.height = gishur_size_fit(0.0f, 0.0f);
                cr.gap = 6.0f;
                n_right = mzt_push_node(ui->sheet_gctx, &cr);
            }

            if (!compact_h) {
                mzt_push_text_node(ui->sheet_gctx, ID_SH_SEC_AUDIO, n_left, "Playback", STYLE_CAPTION,
                                   gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));
            }

            /* Volume (%) numeric + slider */
            gishur_decl vg = gishur_decl_default(gishur_id_make(ID_SH_VOL_GRP), n_left);
            vg.axis = GISHUR_AXIS_VERTICAL;
            vg.cross_align = GISHUR_ALIGN_STRETCH;
            vg.width = gishur_size_grow(0.0f, 0.0f);
            vg.gap = 4.0f;
            gishur_node_idx n_vg = mzt_push_node(ui->sheet_gctx, &vg);

            mzt_push_text_node(ui->sheet_gctx, ID_SH_VOL_LBL, n_vg, "Volume (%)",
                               STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));

            gishur_decl vr = gishur_decl_default(gishur_id_make(ID_SH_VOL_ROW), n_vg);
            vr.axis = GISHUR_AXIS_HORIZONTAL;
            vr.cross_align = GISHUR_ALIGN_STRETCH;
            vr.width = gishur_size_grow(0.0f, 0.0f);
            vr.height = gishur_size_fixed(30.0f);
            vr.gap = 6.0f;
            gishur_node_idx n_vr = mzt_push_node(ui->sheet_gctx, &vr);

            gishur_decl vdec = gishur_decl_default(gishur_id_make(ID_SH_VOL_DEC), n_vr);
            vdec.width = gishur_size_fixed(32.0f);
            vdec.height = gishur_size_fixed(30.0f);
            mzt_push_node(ui->sheet_gctx, &vdec);

            gishur_decl vfld = gishur_decl_default(gishur_id_make(ID_SH_VOL_FIELD), n_vr);
            vfld.width = gishur_size_grow(70.0f, 0.0f);
            vfld.height = gishur_size_fixed(30.0f);
            mzt_push_node(ui->sheet_gctx, &vfld);

            gishur_decl vinc = gishur_decl_default(gishur_id_make(ID_SH_VOL_INC), n_vr);
            vinc.width = gishur_size_fixed(32.0f);
            vinc.height = gishur_size_fixed(30.0f);
            mzt_push_node(ui->sheet_gctx, &vinc);

            if (!compact_h) {
                gishur_decl vsl = gishur_decl_default(gishur_id_make(ID_SH_VOL_SLIDER), n_vg);
                vsl.width = gishur_size_grow(0.0f, 0.0f);
                vsl.height = gishur_size_fixed(16.0f);
                mzt_push_node(ui->sheet_gctx, &vsl);
            }

            if (ui->volume_numeric.clamp_note_len > 0U) {
                gishur_decl vnote = gishur_decl_default(gishur_id_make(ID_SH_VOL_NOTE), n_vg);
                vnote.width = gishur_size_grow(0.0f, 0.0f);
                vnote.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &vnote);
            }

            /* Queue Slice Size */
            gishur_decl sg = gishur_decl_default(gishur_id_make(ID_SH_SLICE_GRP), n_left);
            sg.axis = GISHUR_AXIS_VERTICAL;
            sg.cross_align = GISHUR_ALIGN_STRETCH;
            sg.width = gishur_size_grow(0.0f, 0.0f);
            sg.gap = 4.0f;
            gishur_node_idx n_sg = mzt_push_node(ui->sheet_gctx, &sg);

            mzt_push_text_node(ui->sheet_gctx, ID_SH_SLICE_LBL, n_sg, "Queue page size",
                               STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));

            gishur_decl srw = gishur_decl_default(gishur_id_make(ID_SH_SLICE_ROW), n_sg);
            srw.axis = GISHUR_AXIS_HORIZONTAL;
            srw.cross_align = GISHUR_ALIGN_STRETCH;
            srw.width = gishur_size_grow(0.0f, 0.0f);
            srw.height = gishur_size_fixed(30.0f);
            srw.gap = 6.0f;
            gishur_node_idx n_srw = mzt_push_node(ui->sheet_gctx, &srw);

            gishur_decl sdec = gishur_decl_default(gishur_id_make(ID_SH_SLICE_DEC), n_srw);
            sdec.width = gishur_size_fixed(32.0f);
            sdec.height = gishur_size_fixed(30.0f);
            mzt_push_node(ui->sheet_gctx, &sdec);

            gishur_decl sfld = gishur_decl_default(gishur_id_make(ID_SH_SLICE_FIELD), n_srw);
            sfld.width = gishur_size_grow(70.0f, 0.0f);
            sfld.height = gishur_size_fixed(30.0f);
            mzt_push_node(ui->sheet_gctx, &sfld);

            gishur_decl sinc = gishur_decl_default(gishur_id_make(ID_SH_SLICE_INC), n_srw);
            sinc.width = gishur_size_fixed(32.0f);
            sinc.height = gishur_size_fixed(30.0f);
            mzt_push_node(ui->sheet_gctx, &sinc);

            if (ui->slice_numeric.clamp_note_len > 0U) {
                gishur_decl snote = gishur_decl_default(gishur_id_make(ID_SH_SLICE_NOTE), n_sg);
                snote.width = gishur_size_grow(0.0f, 0.0f);
                snote.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &snote);
            }

            /* Follow Playing & Player Bar Bottom toggles */
            gishur_decl frow = gishur_decl_default(gishur_id_make(ID_SH_FOLLOW_ROW), n_left);
            frow.axis = GISHUR_AXIS_HORIZONTAL;
            frow.cross_align = GISHUR_ALIGN_CENTER;
            frow.width = gishur_size_grow(0.0f, 0.0f);
            frow.height = gishur_size_fixed(26.0f);
            frow.gap = 8.0f;
            gishur_node_idx n_frow = mzt_push_node(ui->sheet_gctx, &frow);
            mzt_push_text_node(ui->sheet_gctx, ID_SH_FOLLOW_LBL, n_frow, "Follow Playing Track",
                               STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(16.0f));
            gishur_decl fsw = gishur_decl_default(gishur_id_make(ID_SH_FOLLOW_SW), n_frow);
            fsw.width = gishur_size_fixed(42.0f);
            fsw.height = gishur_size_fixed(22.0f);
            mzt_push_node(ui->sheet_gctx, &fsw);

            gishur_decl brow = gishur_decl_default(gishur_id_make(ID_SH_BOTTOM_ROW), n_left);
            brow.axis = GISHUR_AXIS_HORIZONTAL;
            brow.cross_align = GISHUR_ALIGN_CENTER;
            brow.width = gishur_size_grow(0.0f, 0.0f);
            brow.height = gishur_size_fixed(26.0f);
            brow.gap = 8.0f;
            gishur_node_idx n_brow = mzt_push_node(ui->sheet_gctx, &brow);
            mzt_push_text_node(ui->sheet_gctx, ID_SH_BOTTOM_LBL, n_brow, "Player Bar on Bottom",
                               STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(16.0f));
            gishur_decl bsw = gishur_decl_default(gishur_id_make(ID_SH_BOTTOM_SW), n_brow);
            bsw.width = gishur_size_fixed(42.0f);
            bsw.height = gishur_size_fixed(22.0f);
            mzt_push_node(ui->sheet_gctx, &bsw);

            /* Generic queue play semantics: tracks & albums / playlists & mixes */
            if (!compact_h) {
                gishur_decl qig = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_ITEMS_GRP), n_left);
                qig.axis = GISHUR_AXIS_VERTICAL;
                qig.cross_align = GISHUR_ALIGN_STRETCH;
                qig.width = gishur_size_grow(0.0f, 0.0f);
                qig.gap = 3.0f;
                gishur_node_idx n_qig = mzt_push_node(ui->sheet_gctx, &qig);
                mzt_push_text_node(ui->sheet_gctx, ID_SH_QPLAY_ITEMS_LBL, n_qig, "Play tracks & albums",
                                   STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));
                gishur_decl qir = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_ITEMS_ROW), n_qig);
                qir.axis = GISHUR_AXIS_HORIZONTAL;
                qir.cross_align = GISHUR_ALIGN_STRETCH;
                qir.width = gishur_size_grow(0.0f, 0.0f);
                qir.height = gishur_size_fixed(24.0f);
                qir.gap = 6.0f;
                gishur_node_idx n_qir = mzt_push_node(ui->sheet_gctx, &qir);
                gishur_decl qia = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_ITEMS_APPEND), n_qir);
                qia.width = gishur_size_grow(0.0f, 0.0f);
                qia.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &qia);
                gishur_decl qip = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_ITEMS_REPLACE), n_qir);
                qip.width = gishur_size_grow(0.0f, 0.0f);
                qip.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &qip);

                gishur_decl qcg = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_COLL_GRP), n_left);
                qcg.axis = GISHUR_AXIS_VERTICAL;
                qcg.cross_align = GISHUR_ALIGN_STRETCH;
                qcg.width = gishur_size_grow(0.0f, 0.0f);
                qcg.gap = 3.0f;
                gishur_node_idx n_qcg = mzt_push_node(ui->sheet_gctx, &qcg);
                mzt_push_text_node(ui->sheet_gctx, ID_SH_QPLAY_COLL_LBL, n_qcg, "Play playlists & mixes",
                                   STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));
                gishur_decl qcr = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_COLL_ROW), n_qcg);
                qcr.axis = GISHUR_AXIS_HORIZONTAL;
                qcr.cross_align = GISHUR_ALIGN_STRETCH;
                qcr.width = gishur_size_grow(0.0f, 0.0f);
                qcr.height = gishur_size_fixed(24.0f);
                qcr.gap = 6.0f;
                gishur_node_idx n_qcr = mzt_push_node(ui->sheet_gctx, &qcr);
                gishur_decl qcp = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_COLL_REPLACE), n_qcr);
                qcp.width = gishur_size_grow(0.0f, 0.0f);
                qcp.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &qcp);
                gishur_decl qca = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_COLL_APPEND), n_qcr);
                qca.width = gishur_size_grow(0.0f, 0.0f);
                qca.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &qca);
            } else {
                gishur_decl qir = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_ITEMS_ROW), n_left);
                qir.axis = GISHUR_AXIS_HORIZONTAL;
                qir.cross_align = GISHUR_ALIGN_CENTER;
                qir.width = gishur_size_grow(0.0f, 0.0f);
                qir.height = gishur_size_fixed(24.0f);
                qir.gap = 6.0f;
                gishur_node_idx n_qir = mzt_push_node(ui->sheet_gctx, &qir);
                mzt_push_text_node(ui->sheet_gctx, ID_SH_QPLAY_ITEMS_LBL, n_qir, "Play tracks & albums",
                                   STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));
                gishur_decl qia = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_ITEMS_APPEND), n_qir);
                qia.width = gishur_size_fixed(114.0f);
                qia.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &qia);
                gishur_decl qip = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_ITEMS_REPLACE), n_qir);
                qip.width = gishur_size_fixed(104.0f);
                qip.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &qip);

                gishur_decl qcr = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_COLL_ROW), n_left);
                qcr.axis = GISHUR_AXIS_HORIZONTAL;
                qcr.cross_align = GISHUR_ALIGN_CENTER;
                qcr.width = gishur_size_grow(0.0f, 0.0f);
                qcr.height = gishur_size_fixed(24.0f);
                qcr.gap = 6.0f;
                gishur_node_idx n_qcr = mzt_push_node(ui->sheet_gctx, &qcr);
                mzt_push_text_node(ui->sheet_gctx, ID_SH_QPLAY_COLL_LBL, n_qcr, "Play playlists & mixes",
                                   STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));
                gishur_decl qcp = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_COLL_REPLACE), n_qcr);
                qcp.width = gishur_size_fixed(104.0f);
                qcp.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &qcp);
                gishur_decl qca = gishur_decl_default(gishur_id_make(ID_SH_QPLAY_COLL_APPEND), n_qcr);
                qca.width = gishur_size_fixed(114.0f);
                qca.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &qca);
            }

            /* Repeat & Shuffle selects (bottom of left column for flip test) */
            gishur_decl selrow = gishur_decl_default(gishur_id_make(ID_SH_SELECTS_ROW), n_left);
            selrow.axis = GISHUR_AXIS_HORIZONTAL;
            selrow.cross_align = GISHUR_ALIGN_STRETCH;
            selrow.width = gishur_size_grow(0.0f, 0.0f);
            selrow.height = gishur_size_fit(0.0f, 0.0f);
            selrow.gap = 10.0f;
            gishur_node_idx n_selrow = mzt_push_node(ui->sheet_gctx, &selrow);

            gishur_decl repg = gishur_decl_default(gishur_id_make(ID_SH_REP_GRP), n_selrow);
            repg.axis = GISHUR_AXIS_VERTICAL;
            repg.cross_align = GISHUR_ALIGN_STRETCH;
            repg.width = gishur_size_grow(80.0f, 0.0f);
            repg.gap = 4.0f;
            gishur_node_idx n_repg = mzt_push_node(ui->sheet_gctx, &repg);
            mzt_push_text_node(ui->sheet_gctx, ID_SH_REP_LBL, n_repg, "Repeat Mode", STYLE_SMALL_BOLD,
                               gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));
            gishur_decl rtrig = gishur_decl_default(gishur_id_make(ID_SH_REP_TRIG), n_repg);
            rtrig.width = gishur_size_grow(0.0f, 0.0f);
            rtrig.height = gishur_size_fixed(30.0f);
            n_rep_trig = mzt_push_node(ui->sheet_gctx, &rtrig);

            gishur_decl shufg = gishur_decl_default(gishur_id_make(ID_SH_SHUF_GRP), n_selrow);
            shufg.axis = GISHUR_AXIS_VERTICAL;
            shufg.cross_align = GISHUR_ALIGN_STRETCH;
            shufg.width = gishur_size_grow(80.0f, 0.0f);
            shufg.gap = 4.0f;
            gishur_node_idx n_shufg = mzt_push_node(ui->sheet_gctx, &shufg);
            mzt_push_text_node(ui->sheet_gctx, ID_SH_SHUF_LBL, n_shufg, "Shuffle Mode", STYLE_SMALL_BOLD,
                               gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));
            gishur_decl strig = gishur_decl_default(gishur_id_make(ID_SH_SHUF_TRIG), n_shufg);
            strig.width = gishur_size_grow(0.0f, 0.0f);
            strig.height = gishur_size_fixed(30.0f);
            n_shuf_trig = mzt_push_node(ui->sheet_gctx, &strig);

            if (two_col) {
                mzt_push_text_node(ui->sheet_gctx, ID_SH_SEC_LAYOUT, n_right, "Layout",
                                   STYLE_CAPTION, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));

                gishur_decl th_row = gishur_decl_default(gishur_id_make(ID_SH_THEME_ROW), n_right);
                th_row.axis = GISHUR_AXIS_HORIZONTAL;
                th_row.cross_align = GISHUR_ALIGN_STRETCH;
                th_row.width = gishur_size_grow(0.0f, 0.0f);
                th_row.height = gishur_size_fixed(26.0f);
                th_row.gap = 6.0f;
                gishur_node_idx n_th_row = mzt_push_node(ui->sheet_gctx, &th_row);
                gishur_decl ts = gishur_decl_default(gishur_id_make(ID_SH_THEME_SYSTEM), n_th_row);
                ts.width = gishur_size_grow(0.0f, 0.0f);
                ts.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &ts);
                gishur_decl tl = gishur_decl_default(gishur_id_make(ID_SH_THEME_LIGHT), n_th_row);
                tl.width = gishur_size_grow(0.0f, 0.0f);
                tl.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &tl);
                gishur_decl td = gishur_decl_default(gishur_id_make(ID_SH_THEME_DARK), n_th_row);
                td.width = gishur_size_grow(0.0f, 0.0f);
                td.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &td);

                gishur_decl skb = gishur_decl_default(gishur_id_make(ID_SH_SKIN_BTN), n_right);
                skb.width = gishur_size_grow(0.0f, 0.0f);
                skb.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &skb);

                gishur_decl prow = gishur_decl_default(gishur_id_make(ID_SH_PRESET_ROW), n_right);
                prow.axis = GISHUR_AXIS_HORIZONTAL;
                prow.cross_align = GISHUR_ALIGN_STRETCH;
                prow.width = gishur_size_grow(0.0f, 0.0f);
                prow.height = gishur_size_fixed(26.0f);
                prow.gap = 6.0f;
                gishur_node_idx n_prow = mzt_push_node(ui->sheet_gctx, &prow);

                uint64_t pids[3] = {ID_SH_PRESET_CLASSIC, ID_SH_PRESET_QUEUE, ID_SH_PRESET_COMPACT};
                for (int p = 0; p < 3; ++p) {
                    gishur_decl pb = gishur_decl_default(gishur_id_make(pids[p]), n_prow);
                    pb.width = gishur_size_grow(0.0f, 0.0f);
                    pb.height = gishur_size_fixed(26.0f);
                    mzt_push_node(ui->sheet_gctx, &pb);
                }

                uint64_t tids[6] = {
                    ID_SH_TOG_MENU, ID_SH_TOG_NAV, ID_SH_TOG_ARTIST,
                    ID_SH_TOG_ALBUM, ID_SH_TOG_RIGHT, ID_SH_TOG_STATUS
                };
                for (int ti = 0; ti < 6; ++ti) {
                    gishur_decl tr = gishur_decl_default(gishur_id_make(tids[ti]), n_right);
                    tr.width = gishur_size_grow(0.0f, 0.0f);
                    tr.height = gishur_size_fixed(22.0f);
                    mzt_push_node(ui->sheet_gctx, &tr);
                }

                gishur_decl crow = gishur_decl_default(gishur_id_make(ID_SH_COL_ROW), n_right);
                crow.axis = GISHUR_AXIS_HORIZONTAL;
                crow.cross_align = GISHUR_ALIGN_STRETCH;
                crow.width = gishur_size_grow(0.0f, 0.0f);
                crow.height = gishur_size_fixed(26.0f);
                crow.gap = 6.0f;
                gishur_node_idx n_crow = mzt_push_node(ui->sheet_gctx, &crow);
                gishur_decl cab = gishur_decl_default(gishur_id_make(ID_SH_COL_ALBUM_BTN), n_crow);
                cab.width = gishur_size_grow(0.0f, 0.0f);
                cab.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &cab);
                gishur_decl crb = gishur_decl_default(gishur_id_make(ID_SH_COL_RATING_BTN), n_crow);
                crb.width = gishur_size_grow(0.0f, 0.0f);
                crb.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &crb);

                gishur_decl trow = gishur_decl_default(gishur_id_make(ID_SH_TAB_ROW), n_right);
                trow.axis = GISHUR_AXIS_HORIZONTAL;
                trow.cross_align = GISHUR_ALIGN_STRETCH;
                trow.width = gishur_size_grow(0.0f, 0.0f);
                trow.height = gishur_size_fixed(26.0f);
                trow.gap = 6.0f;
                gishur_node_idx n_trow = mzt_push_node(ui->sheet_gctx, &trow);
                gishur_decl tlb = gishur_decl_default(gishur_id_make(ID_SH_TAB_LEFT_BTN), n_trow);
                tlb.width = gishur_size_grow(0.0f, 0.0f);
                tlb.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &tlb);
                gishur_decl trb = gishur_decl_default(gishur_id_make(ID_SH_TAB_RIGHT_BTN), n_trow);
                trb.width = gishur_size_grow(0.0f, 0.0f);
                trb.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &trb);

                gishur_decl arow = gishur_decl_default(gishur_id_make(ID_SH_LAYOUT_ACTIONS), n_right);
                arow.axis = GISHUR_AXIS_HORIZONTAL;
                arow.cross_align = GISHUR_ALIGN_STRETCH;
                arow.width = gishur_size_grow(0.0f, 0.0f);
                arow.height = gishur_size_fixed(28.0f);
                arow.gap = 8.0f;
                gishur_node_idx n_arow = mzt_push_node(ui->sheet_gctx, &arow);
                gishur_decl brst = gishur_decl_default(gishur_id_make(ID_SH_BTN_RESET_LAYOUT), n_arow);
                brst.width = gishur_size_grow(0.0f, 0.0f);
                brst.height = gishur_size_fixed(28.0f);
                mzt_push_node(ui->sheet_gctx, &brst);
                gishur_decl bsav = gishur_decl_default(gishur_id_make(ID_SH_BTN_SAVE_LAYOUT), n_arow);
                bsav.width = gishur_size_grow(0.0f, 0.0f);
                bsav.height = gishur_size_fixed(28.0f);
                mzt_push_node(ui->sheet_gctx, &bsav);
            }
        } else {
            if (ipc != NULL && ipc->ext_manager_notice_rev != ui->ext_mgr_notice_seen_rev) {
                ui->ext_mgr_notice_seen_rev = ipc->ext_manager_notice_rev;
                ui->auth_notice[0] = '\0';
                ui->auth_notice_is_error = false;
            }
            bool has_signin = (ipc != NULL && (ipc->ext_signin.active || ipc->ext_signin.stage[0] != '\0'));
            bool secret_signin = (ipc != NULL && ipc->ext_signin.active &&
                                  ipc->ext_signin.can_answer && ipc->ext_signin.prompt_secret);
            bool vault_open = ui->ext_mgr_vault_expanded || secret_signin;
            bool has_notice = (ui->ext_disable_target[0] != '\0' || ui->auth_notice[0] != '\0' ||
                               (ipc != NULL && ipc->ext_manager_notice[0] != '\0'));

            /* Progressive-disclosure inline Install bar (opened via Manage -> Install from path or URL...) */
            if (ui->ext_mgr_install_open) {
                gishur_decl tbar = gishur_decl_default(gishur_id_make(ID_SH_EXT_TOPBAR), n_sh_card);
                tbar.axis = GISHUR_AXIS_HORIZONTAL;
                tbar.cross_align = GISHUR_ALIGN_CENTER;
                tbar.width = gishur_size_grow(0.0f, 0.0f);
                tbar.height = gishur_size_fixed(28.0f);
                tbar.gap = 6.0f;
                gishur_node_idx n_tbar = mzt_push_node(ui->sheet_gctx, &tbar);

                gishur_decl bins_box = gishur_decl_default(gishur_id_make(ID_SH_EXT_INSTALL_BOX), n_tbar);
                bins_box.width = gishur_size_grow(96.0f, 0.0f); bins_box.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &bins_box);

                const uint32_t browse_ids[] = {ID_SH_EXT_INSTALL_BROWSE, ID_SH_EXT_INSTALL_FOLDER};
                for (size_t i = 0U; i < sizeof(browse_ids) / sizeof(browse_ids[0]); ++i) {
                    gishur_decl browse = gishur_decl_default(gishur_id_make(browse_ids[i]), n_tbar);
                    browse.width = gishur_size_fixed(74.0f);
                    browse.height = gishur_size_fixed(26.0f);
                    mzt_push_node(ui->sheet_gctx, &browse);
                }
                gishur_decl bins_btn = gishur_decl_default(gishur_id_make(ID_SH_EXT_INSTALL_BTN), n_tbar);
                bins_btn.width = gishur_size_fixed(68.0f); bins_btn.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &bins_btn);

                gishur_decl bins_can = gishur_decl_default(gishur_id_make(ID_SH_EXT_INSTALL_CANCEL), n_tbar);
                bins_can.width = gishur_size_fixed(64.0f); bins_can.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &bins_can);
            }

            /* Clean Master (left 3-col table) + Detail Inspector (right) split matching Qt Extensions */
            float split_h = compact_h ? 96.0f
                          : ((vault_open && has_signin) ? 168.0f
                          : (vault_open ? 210.0f
                          : (has_signin ? 218.0f : 318.0f)));
            float reserve_h = vault_open ? 390.0f : (has_signin ? 310.0f : 200.0f);
            if (!compact_h && vh - reserve_h < split_h) {
                float avail_s = vh - reserve_h;
                if (avail_s < 140.0f) avail_s = 140.0f;
                if (avail_s < split_h) split_h = avail_s;
            }
            if (two_col_mgr) {
                gishur_decl cols = gishur_decl_default(gishur_id_make(ID_SH_COLUMNS), n_sh_card);
                cols.axis = GISHUR_AXIS_HORIZONTAL;
                cols.cross_align = GISHUR_ALIGN_STRETCH;
                cols.width = gishur_size_grow(0.0f, 0.0f);
                cols.height = gishur_size_fixed(split_h);
                cols.gap = 12.0f;
                gishur_node_idx n_cols = mzt_push_node(ui->sheet_gctx, &cols);

                float ext_col_w = floorf((card_w - 40.0f - 12.0f) * 0.42f);
                gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_SH_EXT_LIST_VP), n_cols);
                lvp.width = gishur_size_fixed(ext_col_w);
                lvp.height = gishur_size_grow(0.0f, 0.0f);
                lvp.flags |= GISHUR_DECL_CLIP;
                mzt_push_node(ui->sheet_gctx, &lvp);

                gishur_decl dvp = gishur_decl_default(gishur_id_make(ID_SH_EXT_DETAIL_VP), n_cols);
                dvp.width = gishur_size_grow(260.0f, 0.0f);
                dvp.height = gishur_size_grow(0.0f, 0.0f);
                dvp.flags |= GISHUR_DECL_CLIP;
                mzt_push_node(ui->sheet_gctx, &dvp);
            } else {
                gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_SH_EXT_LIST_VP), n_sh_card);
                lvp.width = gishur_size_grow(0.0f, 0.0f);
                lvp.height = gishur_size_fixed(compact_h ? 60.0f : 110.0f);
                lvp.flags |= GISHUR_DECL_CLIP;
                mzt_push_node(ui->sheet_gctx, &lvp);
            }

            /* Interactive Sign-In Panel (shown only when sign-in flow is active) */
            if (has_signin) {
                bool show_nonsecret_in = (ipc->ext_signin.can_answer && !ipc->ext_signin.prompt_secret &&
                                          ipc->ext_signin.choice_count == 0);
                float sp_h = 78.0f;
                if (ipc->ext_signin.user_code[0] != '\0') sp_h += 24.0f;
                if (ipc->ext_signin.choice_count > 0) sp_h += 26.0f;
                if (show_nonsecret_in) sp_h += 28.0f;
                gishur_decl sp = gishur_decl_default(gishur_id_make(ID_SH_SIGNIN_PANEL), n_sh_card);
                sp.axis = GISHUR_AXIS_VERTICAL;
                sp.cross_align = GISHUR_ALIGN_STRETCH;
                sp.width = gishur_size_grow(0.0f, 0.0f);
                sp.height = gishur_size_fixed(sp_h);
                sp.padding = gishur_edges_xy(8.0f, 6.0f);
                sp.gap = 4.0f;
                sp.flags |= GISHUR_DECL_CLIP;
                mzt_push_node(ui->sheet_gctx, &sp);
            }

            /* Horizontal divider below splitter */
            gishur_decl ssep = gishur_decl_default(gishur_id_make(ID_SH_EXT_STORAGE_SEP), n_sh_card);
            ssep.width = gishur_size_grow(0.0f, 0.0f);
            ssep.height = gishur_size_fixed(1.0f);
            mzt_push_node(ui->sheet_gctx, &ssep);

            /* Check GitHub Releases for extension updates checkbox */
            gishur_decl bonl = gishur_decl_default(gishur_id_make(ID_SH_EXT_ONLINE_CHK), n_sh_card);
            bonl.width = gishur_size_grow(0.0f, 0.0f);
            bonl.height = gishur_size_fixed(22.0f);
            mzt_push_node(ui->sheet_gctx, &bonl);

            /* Single clean Credential Storage footer row: Label | Combo | Description | Vault options v */
            gishur_decl vrow = gishur_decl_default(gishur_id_make(ID_SH_VAULT_ROW), n_sh_card);
            vrow.axis = GISHUR_AXIS_HORIZONTAL;
            vrow.cross_align = GISHUR_ALIGN_CENTER;
            vrow.width = gishur_size_grow(0.0f, 0.0f);
            vrow.height = gishur_size_fixed(26.0f);
            vrow.gap = 8.0f;
            gishur_node_idx n_vrow = mzt_push_node(ui->sheet_gctx, &vrow);

            mzt_push_text_node(ui->sheet_gctx, ID_SH_EXT_STORAGE_LBL, n_vrow, "Credential storage",
                               STYLE_SMALL, gishur_size_fixed(116.0f), gishur_size_fixed(20.0f));

            gishur_decl vcmb = gishur_decl_default(gishur_id_make(ID_SH_VAULT_COMBO), n_vrow);
            vcmb.width = gishur_size_fixed(172.0f);
            vcmb.height = gishur_size_fixed(26.0f);
            mzt_push_node(ui->sheet_gctx, &vcmb);

            mzt_push_text_node(ui->sheet_gctx, ID_SH_VAULT_STATUS, n_vrow, "Managed automatically",
                               STYLE_CAPTION, gishur_size_grow(80.0f, 0.0f), gishur_size_fixed(20.0f));

            gishur_decl vtog = gishur_decl_default(gishur_id_make(ID_SH_VAULT_TOGGLE), n_vrow);
            vtog.width = gishur_size_fixed(104.0f);
            vtog.height = gishur_size_fixed(24.0f);
            mzt_push_node(ui->sheet_gctx, &vtog);

            /* Expanded Vault options panel (hidden by default; revealed via Vault options v, demo state, or typing) */
            if (vault_open) {
                gishur_decl vbtns = gishur_decl_default(gishur_id_make(ID_SH_VAULT_BTNS), n_sh_card);
                vbtns.axis = GISHUR_AXIS_HORIZONTAL;
                vbtns.cross_align = GISHUR_ALIGN_CENTER;
                vbtns.width = gishur_size_grow(0.0f, 0.0f);
                vbtns.height = gishur_size_fixed(26.0f);
                vbtns.gap = 6.0f;
                gishur_node_idx n_vbtns = mzt_push_node(ui->sheet_gctx, &vbtns);
                uint64_t vbids[3] = {ID_SH_VAULT_CREATE, ID_SH_VAULT_UNLOCK, ID_SH_VAULT_LOCK};
                for (int vi = 0; vi < 3; ++vi) {
                    gishur_decl vb = gishur_decl_default(gishur_id_make(vbids[vi]), n_vbtns);
                    vb.width = gishur_size_fixed(108.0f);
                    vb.height = gishur_size_fixed(26.0f);
                    mzt_push_node(ui->sheet_gctx, &vb);
                }

                /* Protected password field (P6b hygiene preserved 100%) */
                gishur_decl pwg = gishur_decl_default(gishur_id_make(ID_SH_PW_GRP), n_sh_card);
                pwg.axis = GISHUR_AXIS_VERTICAL;
                pwg.cross_align = GISHUR_ALIGN_STRETCH;
                pwg.width = gishur_size_grow(0.0f, 0.0f);
                pwg.gap = 4.0f;
                gishur_node_idx n_pwg = mzt_push_node(ui->sheet_gctx, &pwg);
                mzt_push_text_node(ui->sheet_gctx, ID_SH_PW_LBL, n_pwg, "Vault Passphrase / Protected Credential",
                                   STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));
                gishur_decl pwf = gishur_decl_default(gishur_id_make(ID_SH_PW_FIELD), n_pwg);
                pwf.width = gishur_size_grow(0.0f, 0.0f);
                pwf.height = gishur_size_fixed(30.0f);
                mzt_push_node(ui->sheet_gctx, &pwf);

                gishur_decl abtns = gishur_decl_default(gishur_id_make(ID_SH_AUTH_BTNS), n_sh_card);
                abtns.axis = GISHUR_AXIS_HORIZONTAL;
                abtns.cross_align = GISHUR_ALIGN_CENTER;
                abtns.width = gishur_size_grow(0.0f, 0.0f);
                abtns.height = gishur_size_fixed(26.0f);
                abtns.gap = 8.0f;
                gishur_node_idx n_abtns = mzt_push_node(ui->sheet_gctx, &abtns);

                gishur_decl rrow = gishur_decl_default(gishur_id_make(ID_SH_REVEAL_ROW), n_abtns);
                rrow.axis = GISHUR_AXIS_HORIZONTAL;
                rrow.cross_align = GISHUR_ALIGN_CENTER;
                rrow.width = gishur_size_grow(160.0f, 0.0f);
                rrow.height = gishur_size_fixed(22.0f);
                rrow.gap = 8.0f;
                gishur_node_idx n_rrow = mzt_push_node(ui->sheet_gctx, &rrow);
                gishur_decl rsw = gishur_decl_default(gishur_id_make(ID_SH_REVEAL_SW), n_rrow);
                rsw.width = gishur_size_fixed(40.0f);
                rsw.height = gishur_size_fixed(20.0f);
                mzt_push_node(ui->sheet_gctx, &rsw);
                mzt_push_text_node(ui->sheet_gctx, ID_SH_REVEAL_LBL, n_rrow,
                                   "Reveal secret (visual only, snapshots stay masked)", STYLE_CAPTION,
                                   gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));

                gishur_decl bsub = gishur_decl_default(gishur_id_make(ID_SH_BTN_SUBMIT), n_abtns);
                bsub.width = gishur_size_fixed(100.0f);
                bsub.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &bsub);
            }

            if (has_notice) {
                gishur_decl nbox = gishur_decl_default(gishur_id_make(ID_SH_AUTH_NOTICE), n_sh_card);
                nbox.width = gishur_size_grow(0.0f, 0.0f);
                nbox.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->sheet_gctx, &nbox);
            }

            /* Bottom footer row: optional muted note on left, crisp [Close] on right */
            gishur_decl frow = gishur_decl_default(gishur_id_make(ID_SH_EXT_FOOTER_ROW), n_sh_card);
            frow.axis = GISHUR_AXIS_HORIZONTAL;
            frow.cross_align = GISHUR_ALIGN_CENTER;
            frow.width = gishur_size_grow(0.0f, 0.0f);
            frow.height = gishur_size_fixed(28.0f);
            frow.gap = 8.0f;
            gishur_node_idx n_frow = mzt_push_node(ui->sheet_gctx, &frow);

            mzt_push_text_node(ui->sheet_gctx, ID_SH_FOOTER, n_frow, NULL, STYLE_CAPTION,
                               gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(16.0f));
            gishur_decl bcls = gishur_decl_default(gishur_id_make(ID_SH_CLOSE), n_frow);
            bcls.width = gishur_size_fixed(74.0f);
            bcls.height = gishur_size_fixed(28.0f);
            mzt_push_node(ui->sheet_gctx, &bcls);
        }

        if (is_settings) {
            mzt_push_text_node(ui->sheet_gctx, ID_SH_FOOTER, n_sh_card, NULL, STYLE_CAPTION,
                               gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(16.0f));
        }

        if (active_sel != NULL && active_sel->option_count > 0U) {
            gishur_node_idx trig_idx = (active_trig_id == ID_SH_REP_TRIG) ? n_rep_trig : n_shuf_trig;
            gishur_attach att = {
                .kind = GISHUR_ATTACH_POPOVER,
                .flags = 0U,
                .topology = gishur_topology_empty(),
                .data.popover = {
                    .offset_x = 0.0f,
                    .offset_y = pop_flipped ? -6.0f : 6.0f,
                    .expand_x = 0.0f,
                    .expand_y = 0.0f,
                    .element_point = pop_flipped ? GISHUR_ANCHOR_LEFT_BOTTOM : GISHUR_ANCHOR_LEFT_TOP,
                    .target_point = pop_flipped ? GISHUR_ANCHOR_LEFT_TOP : GISHUR_ANCHOR_LEFT_BOTTOM,
                    .placement_flags = 0U,
                },
            };
            att.topology.anchor_target = trig_idx;
            att.topology.collision_boundary = n_sroot;
            gishur_attach_idx aidx = gishur_attach_idx_invalid();
            if (gishur_attach_push(ui->sheet_gctx, &att, &aidx) == GISHUR_OK) {
                gishur_decl pop = gishur_decl_default(gishur_id_make(ID_SH_POPOVER), n_sroot);
                pop.axis = GISHUR_AXIS_VERTICAL;
                pop.cross_align = GISHUR_ALIGN_STRETCH;
                pop.width = gishur_size_fixed(pop_w);
                pop.height = gishur_size_fit(0.0f, 0.0f);
                pop.padding = gishur_edges_all(6.0f);
                pop.gap = 3.0f;
                pop.attach = aidx;
                gishur_node_idx n_pop = mzt_push_node(ui->sheet_gctx, &pop);

                uint32_t oc = active_sel->option_count;
                if (oc > P6_SELECT_MAX_OPTIONS) oc = P6_SELECT_MAX_OPTIONS;
                for (uint32_t oi = 0U; oi < oc; ++oi) {
                    gishur_decl opt = gishur_decl_default(
                        gishur_id_make((uint64_t)ID_SH_POP_OPT_BASE + (uint64_t)oi), n_pop);
                    opt.width = gishur_size_grow(0.0f, 0.0f);
                    opt.height = gishur_size_fixed(28.0f);
                    mzt_push_node(ui->sheet_gctx, &opt);
                }
            }
        }

        if (gishur_frame_commit(ui->sheet_gctx, &sgf) != GISHUR_OK) {
            gishur_frame_abort(ui->sheet_gctx);
            ui->has_sheet_gframe = false;
            return;
        }

        if (pass == 0 && active_sel != NULL) {
            gishur_box tbox = {0};
            gishur_box pbox = {0};
            if (mzt_find_box(&sgf, active_trig_id, &tbox) && mzt_find_box(&sgf, ID_SH_POPOVER, &pbox)) {
                float down_bottom = tbox.y + tbox.height + 6.0f + pbox.height;
                if (down_bottom > vh - 4.0f && tbox.y - 6.0f - pbox.height >= 0.0f) {
                    pop_flipped = true;
                    continue;
                }
            }
        }
        break;
    }

    if (active_sel != NULL) {
        active_sel->popover_flipped = pop_flipped;
    }
    ui->last_sheet_gframe = sgf;
    ui->has_sheet_gframe = true;

    gishur_box full_vp = {0.0f, 0.0f, vw, vh, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_SH_ROOT, &full_vp, 0.0f, th->sheet_scrim, 0U);

    if (mzt_find_box(&sgf, ID_SH_CARD, &b)) {
        if (is_settings) {
            ui->hub.rail.x = b.x - rail;
            mzt_settings_rail(ui, b);
        }
        mzt_emit_shadow(ui, ID_SH_CARD, &b, 8.0f, 18.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_SH_CARD, &b, 8.0f, th->is_dark ? th->chrome_elev : th->surface_mid, 0U);
        mzt_emit_border(ui, ID_SH_CARD, &b, 8.0f, 1.0f, th->btn_border, 0U);
    }

    if (mzt_find_box(&sgf, ID_SH_TITLE, &b)) {
        const char *stitle = is_settings ? "Playback and layout" : "Extensions";
        mzt_emit_text(ui, ID_SH_TITLE, &b, stitle, STYLE_HEADING, th->text_primary, false, false, 0U);
    }
    bool sheet_hover = active_sel == NULL && !ui->ext_mgr_manage_open && !ui->ext_mgr_storage_open &&
                       ui->ext_mgr_prefs_choice_open < 0;
    if (mzt_find_box(&sgf, ID_SH_CLOSE, &b)) {
        mzt_emit_kv_button(ui, ID_SH_CLOSE, &b, "Close", false, false, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
    }
    if (mzt_find_box(&sgf, ID_SH_SUBTITLE, &b)) {
        const char *ssub = is_settings
            ? "Playback changes take effect immediately."
            : "Extensions run locally with your user permissions and are not sandboxed.";
        mzt_emit_text(ui, ID_SH_SUBTITLE, &b, ssub, STYLE_CAPTION, th->text_secondary, false, false, 0U);
    }

    if (is_settings) {
        if (mzt_find_box(&sgf, ID_SH_SEC_AUDIO, &b)) {
            mzt_emit_text(ui, ID_SH_SEC_AUDIO, &b, "Playback", STYLE_CAPTION_BOLD, th->text_secondary, false, false, 0U);
        }

        const struct {
            const p6_numeric *num;
            uint64_t lbl_id, dec_id, fld_id, inc_id, note_id;
            const char *lbl;
        } num_specs[2] = {
            {&ui->volume_numeric, ID_SH_VOL_LBL, ID_SH_VOL_DEC, ID_SH_VOL_FIELD, ID_SH_VOL_INC,
             ID_SH_VOL_NOTE, "Volume (%)"},
            {&ui->slice_numeric, ID_SH_SLICE_LBL, ID_SH_SLICE_DEC, ID_SH_SLICE_FIELD, ID_SH_SLICE_INC,
             ID_SH_SLICE_NOTE, "Queue page size"},
        };
        for (int ni = 0; ni < 2; ++ni) {
            const p6_numeric *num = num_specs[ni].num;
            if (mzt_find_box(&sgf, num_specs[ni].lbl_id, &b)) {
                mzt_emit_text(ui, (uint32_t)num_specs[ni].lbl_id, &b, num_specs[ni].lbl,
                              STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
            }
            if (mzt_find_box(&sgf, num_specs[ni].dec_id, &b)) {
                mzt_emit_kv_button(ui, (uint32_t)num_specs[ni].dec_id, &b, "-", false, false,
                                   sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, num_specs[ni].fld_id, &b)) {
                uint32_t bd = th->btn_border;
                float bw = 1.0f;
                if (num->parse_error) { bd = th->err_red; bw = 1.5f; }
                else if (num->focused || num->clamped) { bd = th->accent; bw = 1.5f; }
                mzt_emit_fill(ui, (uint32_t)num_specs[ni].fld_id, &b, 5.0f, th->input_bg, 0U);
                mzt_emit_border(ui, (uint32_t)num_specs[ni].fld_id, &b, 5.0f, bw, bd, 0U);
                gishur_box tb = {b.x + 10.0f, b.y, b.width - 20.0f, b.height, gishur_attach_idx_invalid(), 0U};
                const char *disp = num->editing
                    ? mzt_arena_printf(ui, "%s|", num->text)
                    : mzt_arena_printf(ui, "%s", num->text);
                mzt_emit_text(ui, (uint32_t)num_specs[ni].fld_id, &tb, disp, STYLE_MONO_BOLD,
                              th->text_primary, false, false, 0U);
            }
            if (mzt_find_box(&sgf, num_specs[ni].inc_id, &b)) {
                mzt_emit_kv_button(ui, (uint32_t)num_specs[ni].inc_id, &b, "+", false, false,
                                   sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (num->clamp_note_len > 0U && mzt_find_box(&sgf, num_specs[ni].note_id, &b)) {
                uint32_t bg = num->parse_error ? th->err_bg : th->info_bg;
                uint32_t bd = num->parse_error ? th->err_red : th->accent;
                uint32_t fg = num->parse_error ? th->err_text : th->info_text;
                mzt_emit_fill(ui, (uint32_t)num_specs[ni].note_id, &b, 4.0f, bg, 0U);
                mzt_emit_border(ui, (uint32_t)num_specs[ni].note_id, &b, 4.0f, 1.0f, bd, 0U);
                gishur_box nb = {b.x + 8.0f, b.y, b.width - 16.0f, b.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, (uint32_t)num_specs[ni].note_id, &nb, num->clamp_note, STYLE_CAPTION, fg, false, false, 0U);
            }
        }

        if (mzt_find_box(&sgf, ID_SH_VOL_SLIDER, &b)) {
            float vfrac = (float)(ui->volume_numeric.value / 100.0);
            if (vfrac < 0.0f) vfrac = 0.0f;
            if (vfrac > 1.0f) vfrac = 1.0f;
            float ry = floorf(b.y + (b.height - 3.0f) * 0.5f);
            mzt_emit_fill_xywh(ui, ID_SH_VOL_SLIDER, b.x, ry, b.width, 3.0f, 1.5f, th->slider_trough, 0U);
            if (vfrac > 0.001f) {
                mzt_emit_fill_xywh(ui, ID_SH_VOL_SLIDER, b.x, ry, b.width * vfrac, 3.0f, 1.5f, th->accent, 0U);
            }
            float kx = b.x + b.width * vfrac - 6.0f;
            if (kx < b.x) kx = b.x;
            if (kx > b.x + b.width - 12.0f) kx = b.x + b.width - 12.0f;
            float ky = floorf(b.y + (b.height - 12.0f) * 0.5f);
            mzt_emit_fill_xywh(ui, ID_SH_VOL_SLIDER, kx, ky, 12.0f, 12.0f, 6.0f, th->slider_knob, 0U);
            mzt_emit_border_xywh(ui, ID_SH_VOL_SLIDER, kx, ky, 12.0f, 12.0f, 6.0f, 1.0f, th->slider_knob_border, 0U);
        }

        if (mzt_find_box(&sgf, ID_SH_FOLLOW_LBL, &b)) {
            mzt_emit_text(ui, ID_SH_FOLLOW_LBL, &b, "Follow Playing Track", STYLE_SMALL, th->text_primary, false, false, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_FOLLOW_SW, &b)) {
            mzt_emit_adwaita_switch(ui, ID_SH_FOLLOW_SW, &b, ui->follow_toggle.checked, ui->follow_toggle.focused, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_BOTTOM_LBL, &b)) {
            mzt_emit_text(ui, ID_SH_BOTTOM_LBL, &b, "Player Bar on Bottom", STYLE_SMALL, th->text_primary, false, false, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_BOTTOM_SW, &b)) {
            mzt_emit_adwaita_switch(ui, ID_SH_BOTTOM_SW, &b, ui->bottom_bar_toggle.checked, ui->bottom_bar_toggle.focused, 0U);
        }

        const bool qplay_items_replace = (ipc != NULL && strcasecmp(ipc->queue_play_items, "replace") == 0);
        const bool qplay_coll_append = (ipc != NULL && strcasecmp(ipc->queue_play_collections, "append") == 0);
        if (mzt_find_box(&sgf, ID_SH_QPLAY_ITEMS_LBL, &b)) {
            mzt_emit_text(ui, ID_SH_QPLAY_ITEMS_LBL, &b, "Play tracks & albums", STYLE_SMALL_BOLD,
                          th->text_primary, false, false, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_QPLAY_ITEMS_APPEND, &b)) {
            mzt_emit_kv_button(ui, ID_SH_QPLAY_ITEMS_APPEND, &b, "Append to queue", false,
                               !qplay_items_replace, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_QPLAY_ITEMS_REPLACE, &b)) {
            mzt_emit_kv_button(ui, ID_SH_QPLAY_ITEMS_REPLACE, &b, "Replace queue", false,
                               qplay_items_replace, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_QPLAY_COLL_LBL, &b)) {
            mzt_emit_text(ui, ID_SH_QPLAY_COLL_LBL, &b, "Play playlists & mixes", STYLE_SMALL_BOLD,
                          th->text_primary, false, false, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_QPLAY_COLL_REPLACE, &b)) {
            mzt_emit_kv_button(ui, ID_SH_QPLAY_COLL_REPLACE, &b, "Replace queue", false,
                               !qplay_coll_append, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_QPLAY_COLL_APPEND, &b)) {
            mzt_emit_kv_button(ui, ID_SH_QPLAY_COLL_APPEND, &b, "Append to queue", false,
                               qplay_coll_append, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }

        const struct {
            const p6_select *sel;
            uint64_t lbl_id, trig_id;
            const char *lbl;
        } sel_specs[2] = {
            {&ui->repeat_select, ID_SH_REP_LBL, ID_SH_REP_TRIG, "Repeat Mode"},
            {&ui->shuffle_select, ID_SH_SHUF_LBL, ID_SH_SHUF_TRIG, "Shuffle Mode"},
        };
        for (int si = 0; si < 2; ++si) {
            const p6_select *sel = sel_specs[si].sel;
            if (mzt_find_box(&sgf, sel_specs[si].lbl_id, &b)) {
                mzt_emit_text(ui, (uint32_t)sel_specs[si].lbl_id, &b, sel_specs[si].lbl,
                              STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
            }
            if (mzt_find_box(&sgf, sel_specs[si].trig_id, &b)) {
                bool act = sel->focused || sel->expanded;
                mzt_emit_fill(ui, (uint32_t)sel_specs[si].trig_id, &b, 5.0f, th->input_bg, 0U);
                mzt_emit_border(ui, (uint32_t)sel_specs[si].trig_id, &b, 5.0f, act ? 1.5f : 1.0f,
                                act ? th->accent : th->btn_border, 0U);
                if (sel->options != NULL && sel->selected_index < sel->option_count) {
                    gishur_box tb = {b.x + 10.0f, b.y, b.width - 30.0f, b.height, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, (uint32_t)sel_specs[si].trig_id, &tb, sel->options[sel->selected_index].label,
                                  STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
                }
                mzt_emit_image_xywh(ui, (uint32_t)sel_specs[si].trig_id,
                                    sel->expanded ? MZT_IMG_CHEVRON_UP : MZT_IMG_CHEVRON_DOWN,
                                    b.x + b.width - 19.0f, floorf(b.y + (b.height - 11.0f) * 0.5f),
                                    11.0f, 11.0f, 0.0f, act ? th->accent : th->text_secondary, 0U);
            }
        }

        if (two_col) {
            if (mzt_find_box(&sgf, ID_SH_COL_RIGHT, &b)) {
                mzt_emit_fill_xywh(ui, ID_SH_COL_RIGHT, b.x - 9.0f, b.y, 1.0f, b.height, 0.0f, th->hairline_dark, 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_SEC_LAYOUT, &b)) {
                mzt_emit_text(ui, ID_SH_SEC_LAYOUT, &b, "Layout", STYLE_CAPTION_BOLD, th->text_secondary, false, false, 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_THEME_SYSTEM, &b)) {
                mzt_emit_kv_button(ui, ID_SH_THEME_SYSTEM, &b, "System", false,
                                   cfg->theme == MZT_THEME_SYSTEM, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_THEME_LIGHT, &b)) {
                mzt_emit_kv_button(ui, ID_SH_THEME_LIGHT, &b, "Light", false,
                                   cfg->theme == MZT_THEME_LIGHT, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_THEME_DARK, &b)) {
                mzt_emit_kv_button(ui, ID_SH_THEME_DARK, &b, "Dark", false,
                                   cfg->theme == MZT_THEME_DARK, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_SKIN_BTN, &b)) {
                const char *sn = (cfg->skin_name[0] != '\0' && strcasecmp(cfg->skin_name, "classic") != 0)
                    ? cfg->skin_name : "Classic";
                mzt_emit_kv_button(ui, ID_SH_SKIN_BTN, &b, mzt_arena_printf(ui, "Skin: %s...", sn),
                                   false, false, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }

            const struct {
                uint64_t id;
                mzt_preset pr;
                const char *lbl;
            } pbtns[3] = {
                {ID_SH_PRESET_CLASSIC, MZT_PRESET_CLASSIC, "Classic"},
                {ID_SH_PRESET_QUEUE, MZT_PRESET_QUEUE_FOCUS, "Queue Focus"},
                {ID_SH_PRESET_COMPACT, MZT_PRESET_COMPACT, "Compact"},
            };
            for (int p = 0; p < 3; ++p) {
                if (mzt_find_box(&sgf, pbtns[p].id, &b)) {
                    mzt_emit_kv_button(ui, (uint32_t)pbtns[p].id, &b, pbtns[p].lbl,
                                       false, cfg->preset == pbtns[p].pr,
                                       sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
                }
            }

            const struct {
                uint64_t id;
                const char *lbl;
                bool val;
            } ltogs[6] = {
                {ID_SH_TOG_MENU, "Show menu bar", cfg->show_menu_bar},
                {ID_SH_TOG_NAV, "Show navigation tabs", cfg->show_nav_bar},
                {ID_SH_TOG_ARTIST, "Show artist sidebar", cfg->show_artist_sidebar},
                {ID_SH_TOG_ALBUM, "Show album grid", cfg->show_album_grid},
                {ID_SH_TOG_RIGHT, "Show right sidebar", cfg->show_right_sidebar},
                {ID_SH_TOG_STATUS, "Show status bar", cfg->show_status_bar},
            };
            for (int ti = 0; ti < 6; ++ti) {
                if (mzt_find_box(&sgf, ltogs[ti].id, &b)) {
                    mzt_emit_adwaita_checkbox_row(ui, (uint32_t)ltogs[ti].id, &b, ltogs[ti].lbl, ltogs[ti].val,
                                                  sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
                }
            }

            if (mzt_find_box(&sgf, ID_SH_COL_ALBUM_BTN, &b)) {
                mzt_emit_kv_button(ui, ID_SH_COL_ALBUM_BTN, &b, cfg->col_album ? "Album Col: On" : "Album Col: Off",
                                   false, cfg->col_album, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_COL_RATING_BTN, &b)) {
                mzt_emit_kv_button(ui, ID_SH_COL_RATING_BTN, &b, cfg->col_rating ? "Rating Col: On" : "Rating Col: Off",
                                   false, cfg->col_rating, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_TAB_LEFT_BTN, &b)) {
                mzt_emit_kv_button(ui, ID_SH_TAB_LEFT_BTN, &b, "< Move Tab Left",
                                   false, false, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_TAB_RIGHT_BTN, &b)) {
                mzt_emit_kv_button(ui, ID_SH_TAB_RIGHT_BTN, &b, "Move Tab Right >",
                                   false, false, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_BTN_RESET_LAYOUT, &b)) {
                mzt_emit_kv_button(ui, ID_SH_BTN_RESET_LAYOUT, &b, "Reset Classic",
                                   false, false, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_BTN_SAVE_LAYOUT, &b)) {
                mzt_emit_kv_button(ui, ID_SH_BTN_SAVE_LAYOUT, &b, "Save Layout",
                                   true, false, sheet_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
        }

        if (mzt_find_box(&sgf, ID_SH_FOOTER, &b)) {
            const char *fmsg = ui->settings_status[0] != '\0'
                ? ui->settings_status
                : "Tab cycles controls · Up/Down step · F9 Pins · F12 Inspector · Esc closes";
            mzt_emit_text(ui, ID_SH_FOOTER, &b, fmsg, STYLE_CAPTION, th->text_secondary, false, false, 0U);
        }

        if (active_sel != NULL && mzt_find_box(&sgf, ID_SH_POPOVER, &b)) {
            mzt_emit_shadow(ui, ID_SH_POPOVER, &b, 6.0f, 14.0f, 4.0f, th->shadow_soft, 0U);
            mzt_emit_fill(ui, ID_SH_POPOVER, &b, 6.0f, th->surface_mid, 0U);
            mzt_emit_border(ui, ID_SH_POPOVER, &b, 6.0f, 1.0f, th->accent, 0U);

            uint32_t oc = active_sel->option_count;
            if (oc > P6_SELECT_MAX_OPTIONS) oc = P6_SELECT_MAX_OPTIONS;
            for (uint32_t oi = 0U; oi < oc; ++oi) {
                gishur_box ob = {0};
                if (!mzt_find_box(&sgf, (uint64_t)ID_SH_POP_OPT_BASE + (uint64_t)oi, &ob)) continue;
                bool is_hi = (oi == active_sel->highlighted_index);
                bool is_sel = (oi == active_sel->selected_index);
                bool is_hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ob);
                if (is_hi || is_hov) {
                    mzt_emit_fill(ui, (uint32_t)(ID_SH_POP_OPT_BASE + oi), &ob, 4.0f, th->accent, 0U);
                } else if (is_sel) {
                    mzt_emit_fill(ui, (uint32_t)(ID_SH_POP_OPT_BASE + oi), &ob, 4.0f, th->btn_normal, 0U);
                }
                if (is_sel) {
                    mzt_emit_fill_xywh(ui, (uint32_t)(ID_SH_POP_OPT_BASE + oi),
                                       ob.x + 8.0f, floorf(ob.y + (ob.height - 6.0f) * 0.5f),
                                       6.0f, 6.0f, 3.0f,
                                       (is_hi || is_hov) ? th->text_on_accent : th->accent, 0U);
                }
                gishur_box ot = {ob.x + 22.0f, ob.y, ob.width - 28.0f, ob.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, (uint32_t)(ID_SH_POP_OPT_BASE + oi), &ot, active_sel->options[oi].label,
                              is_sel ? STYLE_SMALL_BOLD : STYLE_SMALL,
                              (is_hi || is_hov) ? th->text_on_accent : th->text_primary, false, false, 0U);
            }
        }
    } else {
        mzt_ext_mgr_hits_clear(ui);
        size_t ext_n = (ipc != NULL) ? ipc->extension_count : 0U;
        if (ext_n == 0U) ui->ext_mgr_selected = 0;
        else if (ui->ext_mgr_selected < 0) ui->ext_mgr_selected = 0;
        else if ((size_t)ui->ext_mgr_selected >= ext_n) ui->ext_mgr_selected = (int)(ext_n - 1U);

        mzt_ext_mgr_prefs_sync_draft(ui, ipc);
        bool popup_blocks_hover = (ui->ext_mgr_manage_open || ui->ext_mgr_storage_open ||
                                   ui->ext_mgr_prefs_choice_open >= 0);

        /* Inline Install bar (shown only when opened from Manage -> Install from path or URL...) */
        if (ui->ext_mgr_install_open) {
            if (mzt_find_box(&sgf, ID_SH_EXT_INSTALL_BOX, &b)) {
                mzt_emit_text_input(ui, ID_SH_EXT_INSTALL_BOX, &b, &ui->ext_install_input,
                                    "Extension archive or folder...", STYLE_SMALL, 8.0f, 8.0f, 4.0f, 0U,
                                    &ui->last_ext_install_text_box);
            }
            if (mzt_find_box(&sgf, ID_SH_EXT_INSTALL_BROWSE, &b)) {
                mzt_emit_kv_button(ui, ID_SH_EXT_INSTALL_BROWSE, &b, "Browse...", false, false,
                                   !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_EXT_INSTALL_FOLDER, &b)) {
                mzt_emit_kv_button(ui, ID_SH_EXT_INSTALL_FOLDER, &b, "Folder...", false, false,
                                   !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_EXT_INSTALL_BTN, &b)) {
                mzt_emit_kv_button(ui, ID_SH_EXT_INSTALL_BTN, &b, "Install", true, false,
                                   !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_EXT_INSTALL_CANCEL, &b)) {
                mzt_emit_kv_button(ui, ID_SH_EXT_INSTALL_CANCEL, &b, "Cancel", false, false,
                                   !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
        }

        /* Clean 3-column master list on the left: Extension | Version | Status */
        if (mzt_find_box(&sgf, ID_SH_EXT_LIST_VP, &b)) {
            mzt_emit_fill(ui, ID_SH_EXT_LIST_VP, &b, 4.0f, th->surface_content, 0U);
            mzt_emit_border(ui, ID_SH_EXT_LIST_VP, &b, 4.0f, 1.0f, th->btn_border, 0U);
            uint16_t lclip = mzt_push_clip(ui, &b);

            float hdr_h = 24.0f;
            float col_st_w = 104.0f;
            float col_ver_w = 56.0f;
            float col_ext_w = b.width - col_st_w - col_ver_w - 20.0f;
            if (col_ext_w < 80.0f) col_ext_w = 80.0f;

            gishur_box hbar = {b.x, b.y, b.width, hdr_h, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, ID_SH_EXT_LIST_VP, &hbar, 0.0f, th->table_header_bg, lclip);
            mzt_emit_fill_xywh(ui, ID_SH_EXT_LIST_VP, b.x, b.y + hdr_h - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, lclip);
            float div1_x = b.x + col_ext_w + 10.0f;
            float div2_x = b.x + b.width - col_st_w - 8.0f;
            mzt_emit_fill_xywh(ui, ID_SH_EXT_LIST_VP, div1_x, b.y + 3.0f, 1.0f, hdr_h - 6.0f, 0.0f, th->hairline_dark, lclip);
            mzt_emit_fill_xywh(ui, ID_SH_EXT_LIST_VP, div2_x, b.y + 3.0f, 1.0f, hdr_h - 6.0f, 0.0f, th->hairline_dark, lclip);

            gishur_box h0 = {b.x + 8.0f, b.y, col_ext_w, hdr_h, gishur_attach_idx_invalid(), 0U};
            gishur_box h1 = {div1_x + 4.0f, b.y, col_ver_w, hdr_h, gishur_attach_idx_invalid(), 0U};
            gishur_box h2 = {div2_x + 6.0f, b.y, col_st_w, hdr_h, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_EXT_LIST_VP, &h0, "Extension", STYLE_CAPTION, th->text_primary, true, false, lclip);
            mzt_emit_text(ui, ID_SH_EXT_LIST_VP, &h1, "Version", STYLE_CAPTION, th->text_primary, true, false, lclip);
            mzt_emit_text(ui, ID_SH_EXT_LIST_VP, &h2, "Status", STYLE_CAPTION, th->text_primary, true, false, lclip);

            gishur_box list_body = {b.x + 1.0f, b.y + hdr_h, b.width - 2.0f,
                                    b.height > hdr_h + 1.0f ? (b.height - hdr_h - 1.0f) : 0.0f,
                                    gishur_attach_idx_invalid(), 0U};
            uint16_t lbclip = mzt_push_clip(ui, &list_body);

            if (ext_n == 0U) {
                mzt_smooth_cancel(&ui->ext_mgr_list_smooth);
                ui->ext_mgr_list_max_scroll = 0.0;
                ui->ext_mgr_list_scroll_y = 0.0;
                if (!two_col_mgr && list_body.height >= 50.0f) {
                    gishur_box em = {list_body.x + 8.0f, list_body.y + 8.0f, list_body.width - 16.0f, 18.0f,
                                     gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_LIST_VP, &em, "No extensions installed.",
                                  STYLE_SMALL, th->text_muted, true, false, lbclip);
                    gishur_box bi = {list_body.x + floorf((list_body.width - 104.0f) * 0.5f), list_body.y + 30.0f,
                                     104.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_kv_button(ui, ID_SH_EXT_LIST_VP, &bi, "Install...", true, false,
                                       !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bi), lbclip);
                    ext_mgr_push_clipped(ui, MZT_MGR_HIT_INSTALL_OPEN, &bi, &list_body, 0, 0);
                } else if (!two_col_mgr && list_body.height >= 24.0f) {
                    float btn_w = 96.0f;
                    float btn_h = list_body.height >= 28.0f ? 24.0f : (list_body.height - 4.0f);
                    float btn_y = list_body.y + floorf((list_body.height - btn_h) * 0.5f);
                    gishur_box em = {list_body.x + 10.0f, list_body.y,
                                     list_body.width - btn_w - 24.0f, list_body.height,
                                     gishur_attach_idx_invalid(), 0U};
                    if (em.width > 40.0f) {
                        mzt_emit_text(ui, ID_SH_EXT_LIST_VP, &em,
                                      mzt_arena_ellipsize(ui, "No extensions installed.", em.width, STYLE_SMALL),
                                      STYLE_SMALL, th->text_muted, false, false, lbclip);
                    }
                    gishur_box bi = {list_body.x + list_body.width - btn_w - 8.0f, btn_y,
                                     btn_w, btn_h, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_kv_button(ui, ID_SH_EXT_LIST_VP, &bi, "Install...", true, false,
                                       !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bi), lbclip);
                    ext_mgr_push_clipped(ui, MZT_MGR_HIT_INSTALL_OPEN, &bi, &list_body, 0, 0);
                } else {
                    mzt_emit_text(ui, ID_SH_EXT_LIST_VP, &list_body, "No extensions installed.",
                                  STYLE_SMALL, th->text_muted, true, false, lbclip);
                }
            } else {
                float row_h = 32.0f;
                float total_h = (float)ext_n * row_h + 4.0f;
                double max_sc = (double)total_h - (double)list_body.height;
                if (max_sc < 0.0) max_sc = 0.0;
                ui->ext_mgr_list_max_scroll = max_sc;
                if (ui->ext_mgr_list_scroll_y < 0.0) ui->ext_mgr_list_scroll_y = 0.0;
                if (ui->ext_mgr_list_scroll_y > max_sc) ui->ext_mgr_list_scroll_y = max_sc;

                float cy = list_body.y - (float)ui->ext_mgr_list_scroll_y;
                for (size_t ei = 0U; ei < ext_n; ++ei) {
                    float ry = cy + (float)ei * row_h;
                    if (ry + row_h < list_body.y - 2.0f) continue;
                    if (ry > list_body.y + list_body.height + 2.0f) break;

                    const mzt_ext_info *ex = &ipc->extensions[ei];
                    bool is_sel = ((int)ei == ui->ext_mgr_selected);
                    gishur_box rb = {list_body.x, ry, list_body.width, row_h, gishur_attach_idx_invalid(), 0U};
                    bool rhov = !popup_blocks_hover &&
                                mzt_point_in_box(ui->mouse_x, ui->mouse_y, &list_body) &&
                                mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
                    uint32_t rbg = is_sel ? th->accent
                                 : (rhov ? th->row_hover : ((ei % 2U == 1U) ? th->row_alt : th->surface_content));
                    mzt_emit_fill(ui, ID_SH_EXT_LIST_VP, &rb, 0.0f, rbg, lbclip);
                    ext_mgr_push_clipped(ui, MZT_MGR_HIT_EXT_ROW, &rb, &list_body, (int)ei, 0);

                    const char *name_s = ex->name[0] ? ex->name : ex->id;
                    const char *ver_s = ex->version[0] ? ex->version : "-";
                    const char *st_lbl = ext_friendly_status_label(ex);

                    gishur_box c0 = {b.x + 8.0f, ry, col_ext_w, row_h, gishur_attach_idx_invalid(), 0U};
                    gishur_box c1 = {div1_x + 6.0f, ry, col_ver_w - 4.0f, row_h, gishur_attach_idx_invalid(), 0U};
                    gishur_box c2 = {div2_x + 6.0f, ry, col_st_w - 4.0f, row_h, gishur_attach_idx_invalid(), 0U};
                    uint32_t fg_name = is_sel ? th->text_on_accent : th->text_primary;
                    uint32_t fg_sub  = is_sel ? th->text_on_accent : th->text_secondary;
                    mzt_emit_text(ui, ID_SH_EXT_LIST_VP, &c0, mzt_arena_ellipsize(ui, name_s, col_ext_w, STYLE_SMALL_BOLD),
                                  STYLE_SMALL_BOLD, fg_name, false, false, lbclip);
                    mzt_emit_text(ui, ID_SH_EXT_LIST_VP, &c1, ver_s, STYLE_SMALL, fg_sub, false, false, lbclip);
                    mzt_emit_text(ui, ID_SH_EXT_LIST_VP, &c2, mzt_arena_ellipsize(ui, st_lbl, col_st_w - 4.0f, STYLE_SMALL),
                                  STYLE_SMALL, is_sel ? th->text_on_accent : th->text_primary, false, false, lbclip);
                }
                mzt_emit_overlay_scrollbar_ex(ui, &ui->ext_mgr_list_sb, &list_body,
                                              ui->ext_mgr_list_scroll_y, max_sc,
                                              (double)list_body.height,
                                              ID_SH_EXT_LIST_VP, lbclip, true);
            }
        }

        /* Clean Bordered Inspector Card on the Right for Selected Extension */
        if (mzt_find_box(&sgf, ID_SH_EXT_DETAIL_VP, &b)) {
            mzt_emit_fill(ui, ID_SH_EXT_DETAIL_VP, &b, 6.0f, th->window_base, 0U);
            mzt_emit_border(ui, ID_SH_EXT_DETAIL_VP, &b, 6.0f, 1.0f, th->btn_border, 0U);
            uint16_t dclip = mzt_push_clip(ui, &b);

            if (ext_n == 0U) {
                mzt_smooth_cancel(&ui->ext_mgr_detail_smooth);
                ui->ext_mgr_detail_max_scroll = 0.0;
                ui->ext_mgr_detail_scroll_y = 0.0;
                float cy = b.y + floorf(b.height * 0.34f);
                gishur_box et = {b.x + 16.0f, cy, b.width - 32.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &et, "No extensions installed",
                              STYLE_SMALL_BOLD, th->text_primary, true, false, dclip);
                gishur_box es = {b.x + 16.0f, cy + 24.0f, b.width - 32.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &es,
                              "Install an extension from a local archive path or release URL.",
                              STYLE_CAPTION, th->text_secondary, true, false, dclip);
                float bw_ins = 112.0f;
                gishur_box bins = {b.x + floorf((b.width - bw_ins) * 0.5f), cy + 54.0f, bw_ins, 28.0f,
                                   gishur_attach_idx_invalid(), 0U};
                mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &bins, "Install...", true, ui->ext_mgr_install_open,
                                   !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bins), dclip);
                ext_mgr_push_clipped(ui, MZT_MGR_HIT_INSTALL_OPEN, &bins, &b, 0, 0);
            } else {
                const mzt_ext_info *sel = &ipc->extensions[ui->ext_mgr_selected];
                bool has_declared_prefs = mzt_ext_mgr_has_declared_prefs(ipc, sel);
                if (!has_declared_prefs) {
                    ui->ext_mgr_prefs_open = false;
                    ui->ext_mgr_prefs_choice_open = -1;
                }
                int active_conns = 0;
                int retired_conns = 0;
                for (int ci = 0; ci < sel->connection_count; ++ci) {
                    if (sel->connections[ci].retired) retired_conns++;
                    else active_conns++;
                }

                /* Top Header Row: Extension Name + muted version/trust + Status Pill */
                float dy = b.y + 12.0f;
                const char *st_lbl = ext_friendly_status_label(sel);
                float pill_w = mzt_measure_text_w(ui, st_lbl, STYLE_SMALL_BOLD) + 22.0f;
                if (pill_w < 64.0f) pill_w = 64.0f;
                if (pill_w > 136.0f) pill_w = 136.0f;
                gishur_box pill_b = {b.x + b.width - pill_w - 14.0f, dy, pill_w, 22.0f,
                                     gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, ID_SH_EXT_DETAIL_VP, &pill_b, 8.0f, ext_state_badge_bg(th, st_lbl), dclip);
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &pill_b, st_lbl, STYLE_SMALL_BOLD,
                              ext_state_badge_fg(th, st_lbl), true, false, dclip);

                const char *ename = sel->name[0] ? sel->name : sel->id;
                float ename_w = mzt_measure_text_w(ui, ename, STYLE_HEADING);
                float max_hdr_w = b.width - pill_w - 32.0f;
                if (ename_w > max_hdr_w) ename_w = max_hdr_w;
                gishur_box tb = {b.x + 14.0f, dy - 1.0f, ename_w + 4.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &tb, ename, STYLE_HEADING, th->text_primary, false, false, dclip);

                const char *ver_meta = sel->latest_version[0] && sel->update_available
                    ? mzt_arena_printf(ui, "v%s -> v%s", sel->version, sel->latest_version)
                    : (sel->publisher[0]
                        ? mzt_arena_printf(ui, "v%s · %s", sel->version[0] ? sel->version : "0.0", sel->publisher)
                        : (sel->version[0] ? mzt_arena_printf(ui, "v%s · Signed · Managed", sel->version) : "Signed · Managed"));
                float meta_x = b.x + 14.0f + ename_w + 10.0f;
                float meta_w = (pill_b.x - 8.0f) - meta_x;
                if (meta_w > 40.0f) {
                    gishur_box mb = {meta_x, dy + 2.0f, meta_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &mb, mzt_arena_ellipsize(ui, ver_meta, meta_w, STYLE_SMALL),
                                  STYLE_SMALL, th->text_secondary, false, false, dclip);
                }
                dy += 30.0f;

                if (ui->ext_mgr_prefs_open && has_declared_prefs) {
                    ext_mgr_render_prefs_editor(ui, ipc, sel, &b, dclip, dy, popup_blocks_hover);
                } else {
                /* Automatically install signed updates when idle checkbox */
                gishur_box bauto = {b.x + 12.0f, dy, b.width - 24.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_adwaita_checkbox_row(ui, ID_SH_EXT_DETAIL_VP, &bauto,
                                              "Automatically install signed updates when idle",
                                              sel->auto_update,
                                              !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b) &&
                                              mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bauto),
                                              dclip);
                ext_mgr_push_clipped(ui, MZT_MGR_HIT_EXT_AUTO_UPD, &bauto, &b, ui->ext_mgr_selected, 0);
                dy += 28.0f;

                /* Bottom pinned action bar rect inside inspector card */
                float act_bar_h = 38.0f;
                float info_h = (b.y + b.height - act_bar_h - 6.0f) - dy;
                if (info_h < 48.0f) info_h = 48.0f;
                gishur_box info_box = {b.x + 12.0f, dy, b.width - 24.0f, info_h, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, ID_SH_EXT_DETAIL_VP, &info_box, 4.0f, th->surface_content, dclip);
                uint16_t iclip = mzt_push_clip_intersect(ui, &info_box, dclip);

                /* Compute scrollable metadata content height inside info_box */
                int shown_conns = active_conns + (ui->ext_mgr_show_retired ? retired_conns : 0);
                float acct_rows_h = (shown_conns > 0 ? (float)shown_conns * 42.0f : 22.0f) + (retired_conns > 0 ? 24.0f : 0.0f);
                float ready_h = (float)sel->readiness_count * 19.0f;
                bool has_pref_err = (ipc->ext_settings.has_error && !ipc->ext_settings.unsupported &&
                                     strcmp(ipc->ext_settings.extension_id, sel->id) == 0 &&
                                     ipc->ext_settings.error[0] != '\0');
                float prefs_row_h = (has_declared_prefs || has_pref_err) ? 22.0f : 0.0f;
                float total_ih = (float)sel->report_count * 76.0f + 10.0f + acct_rows_h + 10.0f + 42.0f + ready_h +
                    22.0f + prefs_row_h + (sel->last_error[0] || sel->message[0] ? 28.0f : 0.0f);
                double dmax = (double)total_ih - (double)info_box.height;
                if (dmax < 0.0) dmax = 0.0;
                ui->ext_mgr_detail_max_scroll = dmax;
                if (ui->ext_mgr_detail_scroll_y < 0.0) ui->ext_mgr_detail_scroll_y = 0.0;
                if (ui->ext_mgr_detail_scroll_y > dmax) ui->ext_mgr_detail_scroll_y = dmax;

                float iy = info_box.y + 8.0f - (float)ui->ext_mgr_detail_scroll_y;
                float lbl_col_w = 88.0f;
                float val_x = info_box.x + lbl_col_w + 10.0f;
                float val_w = info_box.width - lbl_col_w - 18.0f;

                report_rows(ui, ipc, sel, &info_box, iclip, popup_blocks_hover, &iy);
                /* Row 1: Account */
                gishur_box albl = {info_box.x + 8.0f, iy, lbl_col_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &albl, "Account", STYLE_SMALL, th->text_secondary, false, false, iclip);
                if (shown_conns == 0) {
                    const char *acct_txt = sel->account_label[0]
                        ? (sel->account_handle[0]
                            ? mzt_arena_printf(ui, "%s (%s)", sel->account_label, sel->account_handle)
                            : sel->account_label)
                        : "Not signed in";
                    gishur_box aval = {val_x, iy, val_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &aval, acct_txt, STYLE_SMALL,
                                  sel->account_label[0] ? th->text_primary : th->text_muted, false, false, iclip);
                    iy += 22.0f;
                } else {
                    for (int pass_ret = 0; pass_ret < (ui->ext_mgr_show_retired ? 2 : 1); ++pass_ret) {
                        bool want_ret = (pass_ret == 1);
                        for (int ci = 0; ci < sel->connection_count; ++ci) {
                            const mzt_ext_conn *cn = &sel->connections[ci];
                            if (cn->retired != want_ret) continue;
                            const char *clbl = cn->account_label[0] ? cn->account_label
                                             : (cn->account_handle[0] ? cn->account_handle : cn->connection);
                            const char *cdesc = (cn->account_label[0] && cn->account_handle[0])
                                ? mzt_arena_printf(ui, "%s (%s)%s", cn->account_label, cn->account_handle,
                                                   cn->retired ? " [retired]" : "")
                                : mzt_arena_printf(ui, "%s%s", clbl, cn->retired ? " [retired]" : "");
                            float rm_w = 56.0f;
                            gishur_box aval = {val_x, iy, val_w - rm_w - 6.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
                            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &aval,
                                          mzt_arena_ellipsize(ui, cdesc, aval.width, STYLE_SMALL),
                                          STYLE_SMALL, cn->retired ? th->text_muted : th->text_primary, false, false, iclip);
                            gishur_box brm = {info_box.x + info_box.width - rm_w - 6.0f, iy, rm_w, 20.0f,
                                              gishur_attach_idx_invalid(), 0U};
                            mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &brm, "Remove", false, false,
                                               !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &info_box) &&
                                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &brm), iclip);
                            ext_mgr_push_clipped(ui, MZT_MGR_HIT_CONN_REMOVE, &brm, &info_box, ui->ext_mgr_selected, ci);
                            const char *activity = mzt_arena_printf(ui, "%s active · %s pending · %s unknown",
                                cn->work_active < 0 ? "?" : mzt_arena_printf(ui, "%d", cn->work_active),
                                cn->work_pending < 0 ? "?" : mzt_arena_printf(ui, "%d", cn->work_pending),
                                cn->work_unknown < 0 ? "?" : mzt_arena_printf(ui, "%d", cn->work_unknown));
                            gishur_box work = {val_x, iy + 20.0f, val_w, 18.0f, gishur_attach_idx_invalid(), 0U};
                            mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &work, activity, STYLE_CAPTION,
                                          th->text_secondary, false, false, iclip);
                            if (ui->hover_deadline_ms > 0.0 && mzt_hover_hit(ui, &work, !popup_blocks_hover &&
                                mzt_point_in_box(ui->mouse_x, ui->mouse_y, &info_box))) {
                                ui->hover_text = mzt_arena_printf(ui, "%s\n%s", cdesc, activity);
                            }
                            iy += 42.0f;
                        }
                    }
                }
                if (retired_conns > 0) {
                    const char *rt_lbl = ui->ext_mgr_show_retired
                        ? mzt_arena_printf(ui, "Hide retired (%d)", retired_conns)
                        : mzt_arena_printf(ui, "Show retired (%d)", retired_conns);
                    float rw = mzt_measure_text_w(ui, rt_lbl, STYLE_CAPTION) + 16.0f;
                    if (rw < 98.0f) rw = 98.0f;
                    gishur_box brt = {val_x, iy, rw, 20.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &brt, rt_lbl, false, ui->ext_mgr_show_retired,
                                       !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &info_box) &&
                                       mzt_point_in_box(ui->mouse_x, ui->mouse_y, &brt), iclip);
                    ext_mgr_push_clipped(ui, MZT_MGR_HIT_TOGGLE_RETIRED, &brt, &info_box, ui->ext_mgr_selected, 0);
                    iy += 24.0f;
                }
                iy += 8.0f;

                /* Row 2: Capabilities */
                gishur_box clbl = {info_box.x + 8.0f, iy, lbl_col_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &clbl, "Capabilities", STYLE_SMALL, th->text_secondary, false, false, iclip);
                char caps_buf[256] = "";
                if (sel->granted_count > 0 && sel->granted != NULL) {
                    size_t pos = 0U;
                    for (int gi = 0; gi < sel->granted_count && pos + 4U < sizeof(caps_buf); ++gi) {
                        pos += (size_t)snprintf(caps_buf + pos, sizeof(caps_buf) - pos, "%s%s",
                                                gi > 0 ? ", " : "", sel->granted[gi]);
                    }
                } else if (sel->has_catalogue) {
                    snprintf(caps_buf, sizeof(caps_buf), "catalogue.browse, stream.play");
                } else {
                    snprintf(caps_buf, sizeof(caps_buf), "None declared");
                }
                gishur_box cval = {val_x, iy, val_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &cval, mzt_arena_ellipsize(ui, caps_buf, val_w, STYLE_SMALL),
                              STYLE_SMALL, th->text_primary, false, false, iclip);
                iy += 20.0f;
                if (sel->has_catalogue) {
                    gishur_box csub = {val_x, iy, val_w, 18.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &csub, "Streaming: local user permissions, managed runtime",
                                  STYLE_CAPTION, th->text_secondary, false, false, iclip);
                    iy += 20.0f;
                }

                for (size_t ri = 0U; ri < sel->readiness_count; ++ri) {
                    const mzt_ext_readiness *ready = &sel->readiness[ri];
                    const char *text = mzt_arena_printf(ui, "%s: %s%s%s", ready->capability, ready->state,
                        ready->reason[0] ? " · " : "", ready->reason);
                    gishur_box row = {val_x, iy, val_w, 18.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &row, text, STYLE_CAPTION,
                                  ready->reason[0] ? th->status_warn : th->text_secondary, false, false, iclip);
                    if (ui->hover_deadline_ms > 0.0 && mzt_hover_hit(ui, &row, !popup_blocks_hover &&
                        mzt_point_in_box(ui->mouse_x, ui->mouse_y, &info_box))) {
                        ui->hover_text = ready->connection[0] ? mzt_arena_printf(ui, "%s\nAccount %s", text, ready->connection) : text;
                    }
                    iy += 19.0f;
                }
                gishur_box outbox_label = {info_box.x + 8.0f, iy, lbl_col_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &outbox_label, "Delivery", STYLE_SMALL,
                              th->text_secondary, false, false, iclip);
                const char *outbox = mzt_arena_printf(ui, "%d undelivered reports", sel->outbox_backlog);
                if (sel->oldest_unacked_ms > 0 && sel->outbox_backlog > 0) {
                    int64_t age_ms = (int64_t)time(NULL) * INT64_C(1000) - sel->oldest_unacked_ms;
                    int64_t mins = age_ms > 0 ? age_ms / INT64_C(60000) : 0;
                    outbox = mzt_arena_printf(ui, "%s · oldest %lldm", outbox, (long long)mins);
                }
                gishur_box delivery = {val_x, iy, val_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &delivery, outbox, STYLE_CAPTION,
                              sel->report_warnings > 0 ? th->status_warn : th->text_secondary, false, false, iclip);
                iy += 22.0f;

                if (has_declared_prefs || has_pref_err) {
                    gishur_box plbl = {info_box.x + 8.0f, iy, lbl_col_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &plbl, "Preferences", STYLE_SMALL,
                                  th->text_secondary, false, false, iclip);
                    const char *pval_txt = has_declared_prefs
                        ? (ipc->ext_settings.restart_required
                            ? mzt_arena_printf(ui, "%d setting%s · Restart required",
                                               ipc->ext_settings.field_count,
                                               ipc->ext_settings.field_count == 1 ? "" : "s")
                            : mzt_arena_printf(ui, "%d setting%s · Extension-global",
                                               ipc->ext_settings.field_count,
                                               ipc->ext_settings.field_count == 1 ? "" : "s"))
                        : ipc->ext_settings.error;
                    uint32_t pval_fg = has_pref_err ? th->err_text
                        : (ipc->ext_settings.restart_required ? th->status_warn : th->text_primary);
                    gishur_box pval = {val_x, iy, val_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &pval,
                                  mzt_arena_ellipsize(ui, pval_txt, val_w, STYLE_CAPTION),
                                  STYLE_CAPTION, pval_fg, false, false, iclip);
                    iy += 22.0f;
                }

                /* Row 3: Diagnostics (if error or runtime message present) */
                if (sel->last_error[0] != '\0' || sel->message[0] != '\0') {
                    iy += 6.0f;
                    gishur_box dlbl = {info_box.x + 8.0f, iy, lbl_col_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &dlbl, "Diagnostics", STYLE_SMALL, th->text_secondary, false, false, iclip);
                    const char *dmsg = sel->last_error[0] != '\0' ? sel->last_error : sel->message;
                    gishur_box dval = {val_x, iy, val_w, 20.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &dval, mzt_arena_ellipsize(ui, dmsg, val_w, STYLE_SMALL),
                                  STYLE_SMALL, sel->last_error[0] != '\0' ? th->err_text : th->text_secondary, false, false, iclip);
                }

                mzt_emit_overlay_scrollbar_ex(ui, &ui->ext_mgr_detail_sb, &info_box,
                                              ui->ext_mgr_detail_scroll_y, dmax,
                                              (double)info_box.height,
                                              ID_SH_EXT_DETAIL_VP, iclip, true);

                /* Bottom Action Bar inside Inspector Card: primary [Open] / [Sign in...] + [Manage v] */
                float ax = b.x + 12.0f;
                float ay = b.y + b.height - 34.0f;
                if (mzt_ext_can_browse(sel)) {
                    gishur_box bop = {ax, ay, 74.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &bop, "Open", true, false,
                                       !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bop), dclip);
                    ext_mgr_push_clipped(ui, MZT_MGR_HIT_EXT_OPEN, &bop, &b, ui->ext_mgr_selected, 0);
                    ax += 82.0f;
                } else {
                    gishur_box bsi = {ax, ay, 86.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &bsi, "Sign in...", true, false,
                                       !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bsi), dclip);
                    ext_mgr_push_clipped(ui, MZT_MGR_HIT_EXT_SIGNIN, &bsi, &b, ui->ext_mgr_selected, -1);
                    ax += 94.0f;
                }

                gishur_box bmgr = {ax, ay, 92.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                ui->ext_mgr_manage_anchor = bmgr;
                bool mhov = !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bmgr);
                mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &bmgr, "",
                                   false, ui->ext_mgr_manage_open, mhov, dclip);
                gishur_box mlb = {bmgr.x + 10.0f, bmgr.y, bmgr.width - 26.0f, bmgr.height,
                                  gishur_attach_idx_invalid(), 0U};
                uint32_t mfg = ui->ext_mgr_manage_open ? th->text_on_accent : th->text_primary;
                mzt_emit_text(ui, ID_SH_EXT_DETAIL_VP, &mlb, "Manage",
                              ui->ext_mgr_manage_open ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM,
                              mfg, false, false, dclip);
                mzt_emit_image_xywh(ui, ID_SH_EXT_DETAIL_VP,
                                    ui->ext_mgr_manage_open ? MZT_IMG_CHEVRON_UP : MZT_IMG_CHEVRON_DOWN,
                                    bmgr.x + bmgr.width - 17.0f, floorf(bmgr.y + (bmgr.height - 10.0f) * 0.5f),
                                    10.0f, 10.0f, 0.0f, mfg, dclip);
                ext_mgr_push_clipped(ui, MZT_MGR_HIT_MANAGE_BTN, &bmgr, &b, ui->ext_mgr_selected, 0);
                ax += 100.0f;

                if (has_declared_prefs) {
                    gishur_box bprefs = {ax, ay, 92.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &bprefs, "Preferences", false, false,
                                       !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bprefs), dclip);
                    ext_mgr_push_clipped(ui, MZT_MGR_HIT_EXT_PREFS_OPEN, &bprefs, &b, ui->ext_mgr_selected, 0);
                    ax += 100.0f;
                }

                bool needs_approval = strcasecmp(sel->state, "needs-approval") == 0 ||
                    strcasecmp(sel->state, "needs_approval") == 0;
                if (sel->update_available || needs_approval) {
                    const char *ulbl = needs_approval ? "Approve changes" : "Update";
                    float uw = needs_approval ? 120.0f : 72.0f;
                    if (ax + uw <= b.x + b.width - 8.0f) {
                        gishur_box bupd = {ax, ay, uw, 26.0f, gishur_attach_idx_invalid(), 0U};
                        mzt_emit_kv_button(ui, ID_SH_EXT_DETAIL_VP, &bupd, ulbl, true, false,
                                           !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bupd), dclip);
                        ext_mgr_push_clipped(ui, MZT_MGR_HIT_EXT_UPDATE, &bupd, &b, ui->ext_mgr_selected, 0);
                    }
                }
                }
            }
        }

        /* Interactive Sign-In Panel */
        if (ipc != NULL && (ipc->ext_signin.active || ipc->ext_signin.stage[0] != '\0') &&
            mzt_find_box(&sgf, ID_SH_SIGNIN_PANEL, &b)) {
            const mzt_ext_signin_state *si = &ipc->ext_signin;
            mzt_emit_fill(ui, ID_SH_SIGNIN_PANEL, &b, 6.0f, th->info_bg, 0U);
            mzt_emit_border(ui, ID_SH_SIGNIN_PANEL, &b, 6.0f, 1.0f, th->accent, 0U);
            uint16_t sclip = mzt_push_clip(ui, &b);

            float sy = b.y + 6.0f;
            const char *sttl = mzt_arena_printf(ui, "%s  [%s]",
                                                si->title[0] ? si->title : "Sign-In",
                                                si->stage[0] ? si->stage : "pending");
            gishur_box tbox = {b.x + 8.0f, sy, b.width - 16.0f, 16.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_SIGNIN_PANEL, &tbox, sttl, STYLE_SMALL_BOLD, th->info_text, false, false, sclip);
            sy += 18.0f;

            if (si->message[0] != '\0') {
                gishur_box mbox = {b.x + 8.0f, sy, b.width - 16.0f, 16.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_SIGNIN_PANEL, &mbox, si->message, STYLE_CAPTION, th->text_primary, false, false, sclip);
                sy += 18.0f;
            }

            if (si->user_code[0] != '\0') {
                gishur_box cbox = {b.x + 8.0f, sy, b.width - 102.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, ID_SH_SIGNIN_PANEL, &cbox, 4.0f, th->input_bg, sclip);
                mzt_emit_border(ui, ID_SH_SIGNIN_PANEL, &cbox, 4.0f, 1.0f, th->btn_border, sclip);
                mzt_emit_text(ui, ID_SH_SIGNIN_PANEL, &cbox, si->user_code, STYLE_MONO_BOLD,
                              th->text_primary, true, false, sclip);
                gishur_box cpbtn = {b.x + b.width - 88.0f, sy, 80.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_kv_button(ui, ID_SH_SIGNIN_COPY, &cpbtn, "Copy Code", false, false,
                                   !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cpbtn), sclip);
                (void)mzt_ext_mgr_hits_push(ui, MZT_MGR_HIT_SIGNIN_COPY, &cpbtn, 0, 0);
                sy += 26.0f;
            }

            if (si->choice_count > 0) {
                float cx = b.x + 8.0f;
                for (int ci = 0; ci < si->choice_count; ++ci) {
                    float cw = mzt_measure_text_w(ui, si->choices[ci].label, STYLE_SMALL) + 18.0f;
                    if (cw < 64.0f) cw = 64.0f;
                    if (cx + cw > b.x + b.width - 8.0f) break;
                    gishur_box chb = {cx, sy, cw, 22.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_kv_button(ui, ID_SH_SIGNIN_PANEL, &chb, si->choices[ci].label, false,
                                       ui->ext_signin_selected_choice == ci,
                                       !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &chb), sclip);
                    (void)mzt_ext_mgr_hits_push(ui, MZT_MGR_HIT_SIGNIN_CHOICE, &chb, 0, ci);
                    cx += cw + 6.0f;
                }
                sy += 26.0f;
            } else if (si->can_answer && !si->prompt_secret) {
                gishur_box ibox = {b.x + 8.0f, sy, b.width - 16.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text_input(ui, ID_SH_SIGNIN_INPUT, &ibox, &ui->ext_signin_text_input,
                                    "Enter response...", STYLE_SMALL, 8.0f, 8.0f, 4.0f, sclip,
                                    &ui->last_ext_signin_text_box);
                (void)mzt_ext_mgr_hits_push(ui, MZT_MGR_HIT_SIGNIN_INPUT, &ibox, 0, 0);
                sy += 28.0f;
            }

            /* Action row: Open in Browser | Submit | Cancel */
            float bx = b.x + 8.0f;
            float by = b.y + b.height - 28.0f;
            if (si->can_launch || si->verification_uri[0] != '\0') {
                gishur_box lb = {bx, by, 118.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_kv_button(ui, ID_SH_SIGNIN_LAUNCH, &lb, "Open in Browser", true, false,
                                   !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &lb), sclip);
                (void)mzt_ext_mgr_hits_push(ui, MZT_MGR_HIT_SIGNIN_LAUNCH, &lb, 0, 0);
                bx += 124.0f;
            }
            if (si->can_answer || si->choice_count > 0) {
                gishur_box sb = {bx, by, 72.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_kv_button(ui, ID_SH_SIGNIN_SUBMIT, &sb, "Submit", true, false,
                                   !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &sb), sclip);
                (void)mzt_ext_mgr_hits_push(ui, MZT_MGR_HIT_SIGNIN_SUBMIT, &sb, 0, 0);
                bx += 78.0f;
            }
            gishur_box cb = {b.x + b.width - 74.0f, by, 66.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_kv_button(ui, ID_SH_SIGNIN_CANCEL, &cb, "Cancel", false, false,
                               !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb), sclip);
            (void)mzt_ext_mgr_hits_push(ui, MZT_MGR_HIT_SIGNIN_CANCEL, &cb, 0, 0);
        }

        /* Horizontal Divider + Online Release Checks + Clean Credential Storage Row */
        if (mzt_find_box(&sgf, ID_SH_EXT_STORAGE_SEP, &b)) {
            mzt_emit_fill(ui, ID_SH_EXT_STORAGE_SEP, &b, 0.0f, th->hairline_dark, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_EXT_ONLINE_CHK, &b)) {
            mzt_emit_adwaita_checkbox_row(ui, ID_SH_EXT_ONLINE_CHK, &b,
                                          "Check GitHub Releases for extension updates",
                                          ipc != NULL && ipc->ext_online_checks,
                                          !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_EXT_STORAGE_LBL, &b)) {
            mzt_emit_text(ui, ID_SH_EXT_STORAGE_LBL, &b, "Credential storage",
                          STYLE_SMALL, th->text_primary, false, false, 0U);
        }
        const char *cur_bk = (ipc != NULL && ipc->ext_vault.backend[0] != '\0')
            ? ipc->ext_vault.backend : "keyring";
        const char *bk_lbl = mzt_vault_labels[mzt_vault_choice(cur_bk)];
        if (mzt_find_box(&sgf, ID_SH_VAULT_COMBO, &b)) {
            ui->ext_mgr_storage_anchor = b;
            mzt_emit_combo_box(ui, ID_SH_VAULT_COMBO, &b, bk_lbl, ui->ext_mgr_storage_open, true,
                               !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_VAULT_STATUS, &b)) {
            const char *vdesc = (ipc != NULL && ipc->ext_vault.description[0] != '\0')
                ? ipc->ext_vault.description
                : (strcasecmp(cur_bk, "session-memory") == 0 || strcasecmp(cur_bk, "memory") == 0
                    ? "Stored in memory for this session only."
                    : (strcasecmp(cur_bk, "passphrase") == 0
                        ? "Passphrase vault selected. Create or unlock a vault for this profile."
                        : "Managed automatically by your desktop OS keyring."));
            mzt_emit_text(ui, ID_SH_VAULT_STATUS, &b, mzt_arena_ellipsize(ui, vdesc, b.width, STYLE_CAPTION),
                          STYLE_CAPTION, th->text_secondary, false, false, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_VAULT_TOGGLE, &b)) {
            bool hov = !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
            if (hov) mzt_emit_fill(ui, ID_SH_VAULT_TOGGLE, &b, 4.0f, th->row_hover, 0U);
            mzt_emit_text(ui, ID_SH_VAULT_TOGGLE, &b,
                          ui->ext_mgr_vault_expanded ? "Vault options ^" : "Vault options v",
                          STYLE_SMALL, hov ? th->accent : th->text_primary, false, true, 0U);
        }

        /* Expanded Vault options controls (only rendered when expanded) */
        const p6_password_field *pw = &ui->auth_password;
        bool secret_signin = (ipc != NULL && ipc->ext_signin.active &&
                              ipc->ext_signin.can_answer && ipc->ext_signin.prompt_secret);
        if (mzt_find_box(&sgf, ID_SH_VAULT_CREATE, &b)) {
            mzt_emit_kv_button(ui, ID_SH_VAULT_CREATE, &b, "Create Vault", false, false,
                               !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_VAULT_UNLOCK, &b)) {
            mzt_emit_kv_button(ui, ID_SH_VAULT_UNLOCK, &b, "Unlock Vault",
                               strcasecmp(cur_bk, "passphrase") == 0 && (ipc == NULL || !ipc->ext_vault.unlocked),
                               false, !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_VAULT_LOCK, &b)) {
            mzt_emit_kv_button(ui, ID_SH_VAULT_LOCK, &b, "Lock Vault", false, false,
                               !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_PW_LBL, &b)) {
            const char *plbl = secret_signin
                ? "Sign-In Secret (masked, scrubbed on submit)"
                : (strcasecmp(cur_bk, "passphrase") == 0
                    ? "Vault Passphrase (Create / Unlock)"
                    : "Vault Passphrase / Protected Credential");
            mzt_emit_text(ui, ID_SH_PW_LBL, &b, plbl, STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_PW_FIELD, &b)) {
            mzt_emit_fill(ui, ID_SH_PW_FIELD, &b, 5.0f, th->input_bg, 0U);
            mzt_emit_border(ui, ID_SH_PW_FIELD, &b, 5.0f, pw->focused ? 1.5f : 1.0f,
                            pw->focused ? th->accent : th->btn_border, 0U);

            p6_password_snapshot psnap = {0};
            (void)p6_password_snapshot_read(pw, &psnap);

            char *render_dst = ui->text_arena + ui->text_used;
            size_t avail = TEXT_ARENA_CAP > ui->text_used ? (TEXT_ARENA_CAP - ui->text_used) : 0U;
            uint32_t render_len = 0U;
            uint32_t caret_bytes = 0U;
            uint32_t sel_start_bytes = 0U;
            uint32_t sel_end_bytes = 0U;

            if (!pw->reveal) {
                size_t mlen = 0U;
                if (avail > 16U && p6_password_format_masked(pw, render_dst, avail, &mlen) == P6_OK) {
                    render_len = (uint32_t)mlen;
                    ui->text_used += mlen + 1U;
                }
                caret_bytes = psnap.caret_index * 3U;
                sel_start_bytes = psnap.sel_start * 3U;
                sel_end_bytes = psnap.sel_end * 3U;
            } else if (pw->byte_len > 0U && avail > pw->byte_len + 1U) {
                memcpy(render_dst, pw->backing_buf, pw->byte_len);
                render_dst[pw->byte_len] = '\0';
                render_len = (uint32_t)pw->byte_len;
                ui->text_used += pw->byte_len + 1U;
                ui->text_arena_has_revealed_secret = true;
                caret_bytes = (uint32_t)pw->caret_byte;
                sel_start_bytes = (uint32_t)(pw->anchor_byte < pw->caret_byte ? pw->anchor_byte : pw->caret_byte);
                sel_end_bytes = (uint32_t)(pw->anchor_byte > pw->caret_byte ? pw->anchor_byte : pw->caret_byte);
            }

            gishur_box cbox = {b.x + 10.0f, b.y + 4.0f, b.width - 88.0f, b.height - 8.0f,
                               gishur_attach_idx_invalid(), 0U};
            uint16_t pw_clip = mzt_push_clip(ui, &cbox);
            gishur_box inner = {b.x + 12.0f, b.y, b.width - 92.0f, b.height, gishur_attach_idx_invalid(), 0U};
            mzt_text_style pst = mzt_style_info(STYLE_BODY);
            float sx = (isfinite(ui->scale_x) && ui->scale_x > 0.0f) ? ui->scale_x : 1.0f;
            float sy = (isfinite(ui->scale_y) && ui->scale_y > 0.0f) ? ui->scale_y : 1.0f;
            float phys_px = ush_snap_font_px(pst.size, sy);

            if (sel_end_bytes > sel_start_bytes && sel_end_bytes <= render_len && ui->measure_core != NULL) {
                umber_extent e0 = sel_start_bytes > 0U
                    ? umber_measure(ui->measure_core, render_dst, sel_start_bytes, phys_px, pst.weight, pst.family, 0.0f, NULL, 0U)
                    : (umber_extent){0};
                umber_extent e1 = umber_measure(ui->measure_core, render_dst, sel_end_bytes, phys_px, pst.weight, pst.family, 0.0f, NULL, 0U);
                float x0_l = e0.width / sx;
                float x1_l = e1.width / sx;
                mzt_emit_fill_xywh(ui, ID_SH_PW_FIELD, inner.x + x0_l, b.y + 6.0f,
                                   fmaxf(4.0f, x1_l - x0_l), b.height - 12.0f,
                                   3.0f, MZT_RGBA(53, 132, 228, 128), pw_clip);
            }

            if (render_len > 0U) {
                mzt_emit_text_raw(ui, ID_SH_PW_FIELD, &inner, render_dst, render_len, STYLE_BODY, th->text_primary, pw_clip);
            } else {
                const char *pph = secret_signin ? "Enter sign-in secret..." : "Enter passphrase or protected token...";
                mzt_emit_text(ui, ID_SH_PW_FIELD, &inner, pph, STYLE_SMALL, th->text_muted, false, false, pw_clip);
            }

            if (pw->focused && caret_bytes <= render_len) {
                float cx = 0.0f;
                if (caret_bytes > 0U && ui->measure_core != NULL) {
                    umber_extent ce = umber_measure(ui->measure_core, render_dst, caret_bytes, phys_px, pst.weight, pst.family, 0.0f, NULL, 0U);
                    cx = ce.width / sx;
                }
                mzt_emit_fill_xywh(ui, ID_SH_PW_FIELD, inner.x + cx, b.y + 7.0f, 1.5f, b.height - 14.0f,
                                   0.75f, th->accent, pw_clip);
            }

            gishur_box badge = {b.x + b.width - 68.0f, b.y + 4.0f, 58.0f, 22.0f,
                                gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, ID_SH_PW_FIELD, &badge, 4.0f, pw->reveal ? th->err_bg : th->info_bg, 0U);
            mzt_emit_border(ui, ID_SH_PW_FIELD, &badge, 4.0f, 1.0f, pw->reveal ? th->err_red : th->accent, 0U);
            mzt_emit_text(ui, ID_SH_PW_FIELD, &badge, pw->reveal ? "REVEAL" : "HIDDEN", STYLE_CAPTION,
                          pw->reveal ? th->err_text : th->info_text, true, false, 0U);
        }

        if (mzt_find_box(&sgf, ID_SH_REVEAL_LBL, &b)) {
            mzt_emit_text(ui, ID_SH_REVEAL_LBL, &b, "Reveal secret (visual only, snapshots stay masked)",
                          STYLE_CAPTION, th->text_primary, false, false, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_REVEAL_SW, &b)) {
            mzt_emit_adwaita_switch(ui, ID_SH_REVEAL_SW, &b, ui->auth_reveal_toggle.checked, ui->auth_reveal_toggle.focused, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_BTN_SUBMIT, &b)) {
            const char *slbl = secret_signin ? "Submit" : "Save Token";
            mzt_emit_kv_button(ui, ID_SH_BTN_SUBMIT, &b, slbl, true, false,
                               !popup_blocks_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }

        const char *notice_txt = ui->auth_notice[0] != '\0'
            ? ui->auth_notice
            : ((ipc != NULL && ipc->ext_manager_notice[0] != '\0') ? ipc->ext_manager_notice : "");
        bool notice_err = ui->auth_notice[0] != '\0'
            ? ui->auth_notice_is_error
            : (ipc != NULL && ipc->ext_manager_notice_is_error);
        bool confirm_disable = ui->ext_disable_target[0] != '\0';
        if ((confirm_disable || notice_txt[0] != '\0') && mzt_find_box(&sgf, ID_SH_AUTH_NOTICE, &b)) {
            uint32_t bg = confirm_disable ? th->surface_content : notice_err ? th->err_bg : th->ok_bg;
            uint32_t bd = confirm_disable ? th->status_warn : notice_err ? th->err_red : th->ok_green;
            uint32_t fg = confirm_disable ? th->text_primary : notice_err ? th->err_text : th->ok_text;
            mzt_emit_fill(ui, ID_SH_AUTH_NOTICE, &b, 4.0f, bg, 0U);
            mzt_emit_border(ui, ID_SH_AUTH_NOTICE, &b, 4.0f, 1.0f, bd, 0U);
            gishur_box nb = {b.x + 10.0f, b.y, b.width - 20.0f, b.height, gishur_attach_idx_invalid(), 0U};
            if (confirm_disable) {
                nb.width -= 142.0f;
                ui->ext_disable_confirm_box = (gishur_box){b.x + b.width - 142.0f, b.y, 72.0f, b.height,
                                                           gishur_attach_idx_invalid(), 0U};
                ui->ext_disable_cancel_box = (gishur_box){b.x + b.width - 64.0f, b.y, 64.0f, b.height,
                                                          gishur_attach_idx_invalid(), 0U};
                mzt_emit_kv_button_ex(ui, ID_SH_AUTH_NOTICE, &ui->ext_disable_confirm_box, "Disable", true, false,
                    !mzt_ext_storage_waiting(ipc),
                    mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ui->ext_disable_confirm_box), 0U);
                mzt_emit_kv_button(ui, ID_SH_AUTH_NOTICE, &ui->ext_disable_cancel_box, "Cancel", false, false,
                    mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ui->ext_disable_cancel_box), 0U);
                notice_txt = "Pending work will pause while the extension is disabled.";
            }
            mzt_emit_text(ui, ID_SH_AUTH_NOTICE, &nb, notice_txt, STYLE_CAPTION, fg, false, false, 0U);
        }

        if (mzt_find_box(&sgf, ID_SH_FOOTER, &b)) {
            bool vault_vis = mzt_find_box(&sgf, ID_SH_PW_FIELD, &(gishur_box){0});
            if (vault_vis) {
                mzt_emit_text(ui, ID_SH_FOOTER, &b,
                              "Protected fields scrub memory with p6_secure_zero on Submit, Unlock, Cancel, or Esc",
                              STYLE_CAPTION, th->text_muted, false, false, 0U);
            }
        }
        /* Bottom-right [Close] is rendered above via ID_SH_CLOSE (re-render with clean hover guard) */

        /* Top-most floating popover: [Manage v] dropdown menu */
        if (ui->ext_mgr_manage_open && ext_n > 0U) {
            const mzt_ext_info *sel = &ipc->extensions[ui->ext_mgr_selected];
            int retired_conns = 0;
            int active_conns = 0;
            for (int ci = 0; ci < sel->connection_count; ++ci) {
                if (sel->connections[ci].retired) retired_conns++;
                else active_conns++;
            }
            const char *items[12];
            int item_codes[12];
            bool item_danger[12];
            int n_items = 0;

            items[n_items] = active_conns > 0 ? "Re-sign in..." : "Sign in...";
            item_codes[n_items] = 0; item_danger[n_items] = false; n_items++;

            items[n_items] = retired_conns > 0
                ? (ui->ext_mgr_show_retired
                    ? mzt_arena_printf(ui, "Hide retired accounts (%d)", retired_conns)
                    : mzt_arena_printf(ui, "Accounts & retired (%d)", retired_conns))
                : mzt_arena_printf(ui, "Accounts & retired (%d)", sel->connection_count);
            item_codes[n_items] = 1; item_danger[n_items] = false; n_items++;

            bool sel_needs_approval = strcasecmp(sel->state, "needs-approval") == 0 ||
                strcasecmp(sel->state, "needs_approval") == 0;
            items[n_items] = sel_needs_approval ? "Approve local changes" : mzt_ext_toggle_label(ipc, sel->enabled);
            item_codes[n_items] = 2; item_danger[n_items] = false; n_items++;

            items[n_items] = "Check for updates";
            item_codes[n_items] = 3; item_danger[n_items] = false; n_items++;

            items[n_items] = "Install from path or URL...";
            item_codes[n_items] = 4; item_danger[n_items] = false; n_items++;

            if (sel->enabled) {
                items[n_items] = "Grant capabilities...";
                item_codes[n_items] = 5; item_danger[n_items] = false; n_items++;
                if (sel->action_count > 0) {
                    items[n_items] = "Run action...";
                    item_codes[n_items] = 6; item_danger[n_items] = false; n_items++;
                }
                if (active_conns > 0) {
                    items[n_items] = "Copy credentials...";
                    item_codes[n_items] = 7; item_danger[n_items] = false; n_items++;
                }
            }

            if (mzt_ext_mgr_has_declared_prefs(ipc, sel)) {
                items[n_items] = "Preferences...";
                item_codes[n_items] = 8; item_danger[n_items] = false; n_items++;
            }

            /* Emit explicit named per-account removal actions only for active connections */
            for (int ci = 0; ci < sel->connection_count && n_items < 12; ++ci) {
                const mzt_ext_conn *cn = &sel->connections[ci];
                if (cn->retired) continue;
                char base_lbl[192];
                if (cn->account_label[0] && cn->account_handle[0] &&
                    strcmp(cn->account_label, cn->account_handle) != 0) {
                    snprintf(base_lbl, sizeof(base_lbl), "%s (%s)", cn->account_label, cn->account_handle);
                } else if (cn->account_label[0]) {
                    snprintf(base_lbl, sizeof(base_lbl), "%s", cn->account_label);
                } else if (cn->account_handle[0]) {
                    snprintf(base_lbl, sizeof(base_lbl), "%s", cn->account_handle);
                } else {
                    snprintf(base_lbl, sizeof(base_lbl), "%s", cn->connection);
                }
                bool dup_base = false;
                for (int oj = 0; oj < sel->connection_count; ++oj) {
                    if (oj == ci || sel->connections[oj].retired) continue;
                    const mzt_ext_conn *on = &sel->connections[oj];
                    char obase[192];
                    if (on->account_label[0] && on->account_handle[0] &&
                        strcmp(on->account_label, on->account_handle) != 0) {
                        snprintf(obase, sizeof(obase), "%s (%s)", on->account_label, on->account_handle);
                    } else if (on->account_label[0]) {
                        snprintf(obase, sizeof(obase), "%s", on->account_label);
                    } else if (on->account_handle[0]) {
                        snprintf(obase, sizeof(obase), "%s", on->account_handle);
                    } else {
                        snprintf(obase, sizeof(obase), "%s", on->connection);
                    }
                    if (strcmp(base_lbl, obase) == 0) {
                        dup_base = true;
                        break;
                    }
                }
                if (dup_base && cn->connection[0]) {
                    items[n_items] = mzt_arena_printf(ui, "Remove connection: %s [%s]", base_lbl, cn->connection);
                } else {
                    items[n_items] = mzt_arena_printf(ui, "Remove connection: %s", base_lbl);
                }
                item_codes[n_items] = 100 + ci;
                item_danger[n_items] = true;
                n_items++;
            }

            float pw_pop = 224.0f;
            for (int mi = 0; mi < n_items; ++mi) {
                float lw = mzt_measure_text_w(ui, items[mi], STYLE_SMALL) + 28.0f;
                if (lw > pw_pop) pw_pop = lw;
            }
            if (pw_pop > vw - 16.0f) pw_pop = vw - 16.0f;
            float row_h = 26.0f;
            float ph_pop = (float)n_items * row_h + 10.0f;
            float px = ui->ext_mgr_manage_anchor.x;
            float py = ui->ext_mgr_manage_anchor.y + ui->ext_mgr_manage_anchor.height + 4.0f;
            if (py + ph_pop > vh - 8.0f) py = ui->ext_mgr_manage_anchor.y - ph_pop - 4.0f;
            if (px + pw_pop > vw - 8.0f) px = vw - pw_pop - 8.0f;
            if (px < 8.0f) px = 8.0f;
            if (py < 8.0f) py = 8.0f;
            gishur_box pr = {px, py, pw_pop, ph_pop, gishur_attach_idx_invalid(), 0U};
            ui->ext_mgr_manage_rect = pr;
            mzt_emit_shadow(ui, ID_SH_EXT_POPUP, &pr, 6.0f, 14.0f, 4.0f, th->shadow_soft, 0U);
            mzt_emit_fill(ui, ID_SH_EXT_POPUP, &pr, 6.0f, th->popup_bg, 0U);
            mzt_emit_border(ui, ID_SH_EXT_POPUP, &pr, 6.0f, 1.0f, th->btn_border, 0U);
            for (int mi = 0; mi < n_items; ++mi) {
                gishur_box rb = {px + 5.0f, py + 5.0f + (float)mi * row_h, pw_pop - 10.0f, row_h,
                                 gishur_attach_idx_invalid(), 0U};
                bool waiting = item_codes[mi] == 2 && mzt_ext_storage_waiting(ipc);
                bool hov = !waiting && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
                if (hov) mzt_emit_fill(ui, ID_SH_EXT_POPUP, &rb, 4.0f, th->accent, 0U);
                gishur_box rtb = {rb.x + 8.0f, rb.y, rb.width - 16.0f, rb.height, gishur_attach_idx_invalid(), 0U};
                uint32_t fg = waiting ? th->text_muted : hov ? th->text_on_accent : (item_danger[mi] ? th->err_text : th->text_primary);
                mzt_emit_text(ui, ID_SH_EXT_POPUP, &rtb, mzt_arena_ellipsize(ui, items[mi], rtb.width, STYLE_SMALL),
                              STYLE_SMALL, fg, false, false, 0U);
                (void)mzt_ext_mgr_hits_push(ui, MZT_MGR_HIT_MANAGE_ITEM, &rb, ui->ext_mgr_selected, item_codes[mi]);
            }
        }

        /* Top-most floating popover: Credential storage combo menu */
        if (ui->ext_mgr_storage_open) {
            int cur_idx = mzt_vault_choice(cur_bk);
            float pw_pop = ui->ext_mgr_storage_anchor.width > 170.0f ? ui->ext_mgr_storage_anchor.width : 190.0f;
            float row_h = 26.0f;
            float ph_pop = 3.0f * row_h + 10.0f;
            float px = ui->ext_mgr_storage_anchor.x;
            float py = ui->ext_mgr_storage_anchor.y + ui->ext_mgr_storage_anchor.height + 4.0f;
            if (py + ph_pop > vh - 8.0f) py = ui->ext_mgr_storage_anchor.y - ph_pop - 4.0f;
            if (px + pw_pop > vw - 8.0f) px = vw - pw_pop - 8.0f;
            if (px < 8.0f) px = 8.0f;
            if (py < 8.0f) py = 8.0f;
            gishur_box pr = {px, py, pw_pop, ph_pop, gishur_attach_idx_invalid(), 0U};
            ui->ext_mgr_storage_rect = pr;
            mzt_emit_shadow(ui, ID_SH_EXT_POPUP, &pr, 6.0f, 14.0f, 4.0f, th->shadow_soft, 0U);
            mzt_emit_fill(ui, ID_SH_EXT_POPUP, &pr, 6.0f, th->popup_bg, 0U);
            mzt_emit_border(ui, ID_SH_EXT_POPUP, &pr, 6.0f, 1.0f, th->accent, 0U);
            for (int si = 0; si < 3; ++si) {
                gishur_box rb = {px + 5.0f, py + 5.0f + (float)si * row_h, pw_pop - 10.0f, row_h,
                                 gishur_attach_idx_invalid(), 0U};
                bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
                bool sel_opt = (si == cur_idx);
                if (hov) mzt_emit_fill(ui, ID_SH_EXT_POPUP, &rb, 4.0f, th->accent, 0U);
                else if (sel_opt) mzt_emit_fill(ui, ID_SH_EXT_POPUP, &rb, 4.0f, th->row_selected, 0U);
                gishur_box rtb = {rb.x + 8.0f, rb.y, rb.width - 16.0f, rb.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_SH_EXT_POPUP, &rtb, mzt_vault_labels[si],
                              sel_opt ? STYLE_SMALL_BOLD : STYLE_SMALL,
                              hov ? th->text_on_accent : th->text_primary, false, false, 0U);
                (void)mzt_ext_mgr_hits_push(ui, MZT_MGR_HIT_STORAGE_ITEM, &rb, 0, si);
            }
        }

        /* Top-most floating popover: Extension preference choice menu */
        if (ui->ext_mgr_prefs_open && ui->ext_mgr_prefs_choice_open >= 0 && ipc != NULL &&
            ipc->ext_settings.loaded && ui->ext_mgr_prefs_choice_open < ipc->ext_settings.field_count) {
            int fidx = ui->ext_mgr_prefs_choice_open;
            const mzt_ext_setting_field *cf = &ipc->ext_settings.fields[fidx];
            if (cf->type == MZT_EXT_SETTING_CHOICE && cf->option_count > 0) {
                int cur_idx = ui->ext_mgr_prefs_draft[fidx].choice_idx;
                float pw_pop = ui->ext_mgr_prefs_choice_anchor.width > 160.0f
                    ? ui->ext_mgr_prefs_choice_anchor.width : 180.0f;
                for (int oi = 0; oi < cf->option_count; ++oi) {
                    float lw = mzt_measure_text_w(ui, cf->options[oi].label, STYLE_SMALL) + 28.0f;
                    if (lw > pw_pop) pw_pop = lw;
                }
                if (pw_pop > vw - 16.0f) pw_pop = vw - 16.0f;
                float row_h = 26.0f;
                float content_h = (float)cf->option_count * row_h;
                float max_pop_h = vh - 24.0f;
                if (max_pop_h > 220.0f) max_pop_h = 220.0f;
                if (max_pop_h < row_h + 10.0f) max_pop_h = row_h + 10.0f;
                float ph_pop = content_h + 10.0f;
                if (ph_pop > max_pop_h) ph_pop = max_pop_h;
                double cmax = (double)content_h - (double)(ph_pop - 10.0f);
                if (cmax < 0.0) cmax = 0.0;
                ui->ext_mgr_prefs_choice_max_scroll = cmax;
                if (ui->ext_mgr_prefs_choice_scroll_y < 0.0) ui->ext_mgr_prefs_choice_scroll_y = 0.0;
                if (ui->ext_mgr_prefs_choice_scroll_y > cmax) ui->ext_mgr_prefs_choice_scroll_y = cmax;

                float px = ui->ext_mgr_prefs_choice_anchor.x;
                float py = ui->ext_mgr_prefs_choice_anchor.y + ui->ext_mgr_prefs_choice_anchor.height + 4.0f;
                if (py + ph_pop > vh - 8.0f) py = ui->ext_mgr_prefs_choice_anchor.y - ph_pop - 4.0f;
                if (px + pw_pop > vw - 8.0f) px = vw - pw_pop - 8.0f;
                if (px < 8.0f) px = 8.0f;
                if (py < 8.0f) py = 8.0f;

                gishur_box pr = {px, py, pw_pop, ph_pop, gishur_attach_idx_invalid(), 0U};
                ui->ext_mgr_prefs_choice_rect = pr;
                mzt_emit_shadow(ui, ID_SH_EXT_POPUP, &pr, 6.0f, 14.0f, 4.0f, th->shadow_soft, 0U);
                mzt_emit_fill(ui, ID_SH_EXT_POPUP, &pr, 6.0f, th->popup_bg, 0U);
                mzt_emit_border(ui, ID_SH_EXT_POPUP, &pr, 6.0f, 1.0f, th->accent, 0U);
                gishur_box inner = {px + 4.0f, py + 5.0f, pw_pop - 8.0f, ph_pop - 10.0f,
                                    gishur_attach_idx_invalid(), 0U};
                uint16_t cclip = mzt_push_clip(ui, &inner);
                for (int oi = 0; oi < cf->option_count; ++oi) {
                    float oy = inner.y + (float)oi * row_h - (float)ui->ext_mgr_prefs_choice_scroll_y;
                    if (oy + row_h < inner.y - 1.0f || oy > inner.y + inner.height + 1.0f) continue;
                    gishur_box rb = {inner.x + 1.0f, oy, inner.width - 2.0f, row_h,
                                     gishur_attach_idx_invalid(), 0U};
                    bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &inner) &&
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
                    bool sel_opt = (oi == cur_idx);
                    if (hov) mzt_emit_fill(ui, ID_SH_EXT_POPUP, &rb, 4.0f, th->accent, cclip);
                    else if (sel_opt) mzt_emit_fill(ui, ID_SH_EXT_POPUP, &rb, 4.0f, th->row_selected, cclip);
                    gishur_box rtb = {rb.x + 8.0f, rb.y, rb.width - 16.0f, rb.height,
                                      gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_SH_EXT_POPUP, &rtb,
                                  mzt_arena_ellipsize(ui, cf->options[oi].label, rtb.width,
                                                      sel_opt ? STYLE_SMALL_BOLD : STYLE_SMALL),
                                  sel_opt ? STYLE_SMALL_BOLD : STYLE_SMALL,
                                  hov ? th->text_on_accent : th->text_primary, false, false, cclip);
                    ext_mgr_push_clipped(ui, MZT_MGR_HIT_PREF_CHOICE_ITEM, &rb, &inner, fidx, oi);
                }
            } else {
                ui->ext_mgr_prefs_choice_open = -1;
            }
        }
    }

    out_frame->count = ui->cmd_count;
    out_frame->clip_count = ui->clip_count;
}
