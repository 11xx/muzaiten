/* Classic category editor bodies for Source Directories, Search Ranking,
 * Checkpoint Restore & Recovery Folder, and Keybindings. */

static gishur_box dlg_ed_box(float x, float y, float w, float h) {
    if (w < 0.0f) {
        w = 0.0f;
    }
    if (h < 0.0f) {
        h = 0.0f;
    }
    return (gishur_box){x, y, w, h, gishur_attach_idx_invalid(), 0U};
}

static uint32_t dlg_ed_warning_bg(const mzt_theme *th) {
    return th->is_dark ? MZT_RGBA(72, 58, 36, 255) : MZT_RGBA(255, 245, 223, 255);
}

static uint32_t dlg_ed_keycap_bg(const mzt_theme *th, bool listening, bool hovered) {
    if (listening) {
        return th->tab_active_bg;
    }
    if (hovered) {
        return th->btn_hover;
    }
    return th->is_dark ? th->chrome_elev : th->window_base;
}

static void dlg_ed_card(mzt_ui *ui, uint32_t elem, const gishur_box *b, uint32_t border_col, uint16_t clip) {
    mzt_emit_fill(ui, elem, b, 9.0f, ui->theme->surface_content, clip);
    mzt_emit_border(ui, elem, b, 9.0f, 1.0f, border_col, clip);
}

static void dlg_ed_section_hdr(mzt_ui *ui, uint32_t elem, float x, float y, float w,
                               const char *title, const char *hint, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    float title_w = mzt_measure_text_w(ui, title, STYLE_BODY_BOLD);
    float hint_w = (hint != NULL && hint[0] != '\0') ? mzt_measure_text_w(ui, hint, STYLE_CAPTION) : 0.0f;
    bool show_hint = hint_w > 0.0f && w > title_w + hint_w + 18.0f;
    float avail_title = show_hint ? (w - hint_w - 12.0f) : w;
    gishur_box tb = dlg_ed_box(x, y, avail_title, 18.0f);
    mzt_emit_text(ui, elem, &tb, mzt_arena_ellipsize(ui, title, avail_title, STYLE_BODY_BOLD),
                  STYLE_BODY_BOLD, th->text_primary, false, false, clip);
    if (show_hint) {
        gishur_box hb = dlg_ed_box(x + w - hint_w, y + 1.0f, hint_w, 17.0f);
        mzt_emit_text(ui, elem, &hb, hint, STYLE_CAPTION, th->text_secondary, false, false, clip);
    }
}

static float dlg_ed_tabs(mzt_ui *ui, uint32_t *io_elem, float x, float y, float w,
                         const char *const *labels, int count, int active, int action_id, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    const float tab_h = 30.0f;
    const float gap = 6.0f;
    float total_w = 0.0f;
    for (int i = 0; i < count; ++i) {
        total_w += mzt_measure_text_w(ui, labels[i], STYLE_SMALL_BOLD) + 22.0f;
        if (i > 0) {
            total_w += gap;
        }
    }
    float pad_x = (total_w > w && count > 2) ? 7.0f : 11.0f;
    float tx = x;
    float ty = y;
    for (int i = 0; i < count; ++i) {
        float tw = floorf(mzt_measure_text_w(ui, labels[i], STYLE_SMALL_BOLD) + pad_x * 2.0f);
        if (tw > w) {
            tw = w;
        }
        if (tx > x && tx + tw > x + w + 0.5f) {
            mzt_emit_fill_xywh(ui, (*io_elem)++, x, ty + tab_h - 1.0f, w, 1.0f, 0.0f, th->border_subtle, clip);
            tx = x;
            ty += tab_h + 2.0f;
        }
        bool act = (active == i);
        gishur_box tb = dlg_ed_box(tx, ty, tw, tab_h);
        bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &tb);
        if (!act && hov) {
            gishur_box hb = dlg_ed_box(tb.x, tb.y + 2.0f, tb.width, tb.height - 5.0f);
            mzt_emit_fill(ui, *io_elem, &hb, 6.0f, th->row_hover, clip);
        }
        gishur_box lb = dlg_ed_box(tb.x + 2.0f, tb.y, tb.width - 4.0f, tb.height - 2.0f);
        const char *disp = mzt_arena_ellipsize(ui, labels[i], lb.width, act ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM);
        mzt_emit_text(ui, *io_elem, &lb, disp, act ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM,
                      act ? th->text_primary : th->text_secondary, true, false, clip);
        if (act) {
            mzt_emit_fill_xywh(ui, *io_elem, tb.x + 2.0f, tb.y + tab_h - 2.0f,
                               tb.width - 4.0f, 2.0f, 1.0f, th->accent, clip);
        }
        (*io_elem)++;
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TAB, &tb, action_id, i, 0, labels[i], act, true);
        tx += tw + gap;
    }
    mzt_emit_fill_xywh(ui, (*io_elem)++, x, ty + tab_h - 1.0f, w, 1.0f, 0.0f, th->border_subtle, clip);
    return (ty - y) + tab_h;
}

static void dlg_ed_pill(mzt_ui *ui, uint32_t elem, float x, float y, float max_w, float h,
                        uint32_t bg, uint32_t fg, uint32_t icon_slot, const char *text, uint16_t clip) {
    if (text == NULL || text[0] == '\0' || max_w < 24.0f) {
        return;
    }
    float icon_w = icon_slot != 0U ? 15.0f : 0.0f;
    float need_w = ceilf(mzt_measure_text_w(ui, text, STYLE_CAPTION_BOLD)) + 14.0f + icon_w;
    float pw = need_w < max_w ? need_w : max_w;
    gishur_box pb = dlg_ed_box(x, y, pw, h);
    mzt_emit_fill(ui, elem, &pb, h * 0.5f, bg, clip);
    float tx = x + 7.0f;
    if (icon_slot != 0U) {
        float iy = floorf(y + (h - 11.0f) * 0.5f);
        mzt_emit_image_xywh(ui, elem, icon_slot, tx, iy, 11.0f, 11.0f, 0.0f, fg, clip);
        tx += icon_w;
    }
    gishur_box tb = dlg_ed_box(tx, y, pw - (tx - x) - 6.0f, h);
    mzt_emit_text(ui, elem, &tb, mzt_arena_ellipsize(ui, text, tb.width, STYLE_CAPTION_BOLD),
                  STYLE_CAPTION_BOLD, fg, false, false, clip);
}

static void dlg_ed_input(mzt_ui *ui, uint32_t elem, const gishur_box *b, int slot,
                         const char *placeholder, uint32_t icon_slot, uint16_t clip) {
    float pad_l = icon_slot != 0U ? 26.0f : 9.0f;
    mzt_emit_text_input(ui, elem, b, &ui->dlg.inputs[slot], placeholder,
                        STYLE_SMALL, pad_l, 8.0f, 6.0f, clip, &ui->dlg.input_boxes[slot]);
    if (icon_slot != 0U) {
        float iy = floorf(b->y + (b->height - 14.0f) * 0.5f);
        mzt_emit_image_xywh(ui, elem, icon_slot, b->x + 8.0f, iy, 14.0f, 14.0f,
                            0.0f, ui->theme->text_secondary, clip);
    }
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_TEXT_INPUT, b, DACT_NONE, slot, 0,
                                placeholder, false, true);
}

static void dlg_ed_notice(mzt_ui *ui, uint32_t elem, float x, float y, float w,
                          const char *text, bool is_error, bool is_warn, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    uint32_t bg = is_error ? th->err_bg : (is_warn ? dlg_ed_warning_bg(th) : th->info_bg);
    uint32_t fg = is_error ? th->err_text : (is_warn ? th->status_warn : th->info_text);
    uint32_t icon = (is_error || is_warn) ? MZT_IMG_ALERT : MZT_IMG_CHECK;
    gishur_box nb = dlg_ed_box(x, y, w, 26.0f);
    mzt_emit_fill(ui, elem, &nb, 6.0f, bg, clip);
    mzt_emit_image_xywh(ui, elem, icon, x + 9.0f, y + 6.0f, 13.0f, 13.0f, 0.0f, fg, clip);
    gishur_box tb = dlg_ed_box(x + 28.0f, y, w - 36.0f, 26.0f);
    mzt_emit_text(ui, elem, &tb, mzt_arena_ellipsize(ui, text, tb.width, STYLE_CAPTION),
                  STYLE_CAPTION, fg, false, false, clip);
}

static void dlg_ed_keycap(mzt_ui *ui, uint32_t elem, const gishur_box *b, const char *text,
                          bool listening, bool hovered, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    uint32_t bg = dlg_ed_keycap_bg(th, listening, hovered);
    uint32_t bd = listening ? th->accent : th->btn_border;
    uint32_t lip = listening ? th->accent : th->hairline_dark;
    uint32_t fg = listening ? th->info_text : th->text_primary;
    mzt_emit_fill(ui, elem, b, 5.0f, bg, clip);
    mzt_emit_fill_xywh(ui, elem, b->x + 1.0f, b->y + b->height - 2.0f, b->width - 2.0f, 2.0f, 2.0f, lip, clip);
    mzt_emit_border(ui, elem, b, 5.0f, 1.0f, bd, clip);
    gishur_box tb = dlg_ed_box(b->x + 6.0f, b->y, b->width - 12.0f, b->height - 1.0f);
    uint32_t style = listening ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM;
    mzt_emit_text(ui, elem, &tb, mzt_arena_ellipsize(ui, text, tb.width, style),
                  style, fg, true, false, clip);
}

static const char *dlg_ed_format_scan_time(mzt_ui *ui, int64_t ts) {
    if (ts <= 0) {
        return "Not scanned yet";
    }
    if (ts >= 1000000000LL) {
        time_t raw = (time_t)ts;
        struct tm tm_buf;
        if (localtime_r(&raw, &tm_buf) != NULL) {
            char formatted[32];
            if (strftime(formatted, sizeof(formatted), "%Y-%m-%d %H:%M", &tm_buf) > 0U) {
                return mzt_arena_printf(ui, "%s", formatted);
            }
        }
    }
    return mzt_arena_printf(ui, "%lld", (long long)ts);
}

/* ==================== 1. Source Directories Editor ==================== */

static uint32_t dlg_emit_source_dirs_excluded(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                              float bx, float y, float bw, float by_end,
                                              const char *src_notice, bool src_err, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;

    float used_h = 0.0f;
    dlg_emit_wrapped_2lines(
        ui, elem++, bx, y, bw,
        "Directory names, globs (for example .Trash-*), or relative paths skipped during scans.",
        STYLE_SMALL, th->text_secondary, 17.0f, bclip, &used_h);
    y += used_h + 8.0f;

    float add_w = 74.0f;
    gishur_box inb = dlg_ed_box(bx, y, bw - add_w - 8.0f, 30.0f);
    dlg_ed_input(ui, elem++, &inb, 1, "Pattern or path, e.g. .Trash-* or backups/old", MZT_IMG_FILTER, bclip);
    gishur_box addb = dlg_ed_box(bx + bw - add_w, y, add_w, 30.0f);
    bool can_add_excl = p6_text_input_text(&d->inputs[1])[0] != '\0';
    dlg_emit_btn_ex(ui, elem++, &addb, "Add", true, false, can_add_excl,
                    bclip, DACT_SRC_EXCL_ADD, 0, 0, true);
    y += 38.0f;

    float notice_h = src_notice[0] != '\0' ? 32.0f : 0.0f;
    float list_h = fmaxf(28.0f, by_end - y - notice_h);
    gishur_box lbox = dlg_ed_box(bx, y, bw, list_h);
    dlg_ed_card(ui, elem++, &lbox, th->border_subtle, bclip);
    uint16_t lclip = mzt_push_clip_intersect(ui, &lbox, bclip);

    if (ipc == NULL || ipc->scan_excluded_dir_count == 0U) {
        d->max_scroll = 0.0;
        d->scroll_y = 0.0;
        gishur_box emp = dlg_ed_box(lbox.x + 12.0f, lbox.y + 12.0f, lbox.width - 24.0f, 22.0f);
        mzt_emit_text(ui, elem++, &emp,
                      "No excluded directories. All subdirectories will be scanned.",
                      STYLE_SMALL, th->text_muted, false, false, lclip);
    } else {
        const float rh = 34.0f;
        double total_h = 8.0 + (double)ipc->scan_excluded_dir_count * (double)rh;
        d->max_scroll = fmax(0.0, total_h - (double)lbox.height);
        if (d->scroll_y > d->max_scroll) {
            d->scroll_y = d->max_scroll;
        }
        if (d->scroll_y < 0.0) {
            d->scroll_y = 0.0;
        }
        float sb_pad = d->max_scroll > 0.5 ? 12.0f : 0.0f;
        float ry = lbox.y + 4.0f - (float)d->scroll_y;
        bool in_list = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &lbox);
        for (size_t i = 0U; i < ipc->scan_excluded_dir_count; ++i) {
            const char *pat = ipc->scan_excluded_dirs[i];
            if (ry + rh >= lbox.y - 2.0f && ry <= lbox.y + lbox.height + 2.0f) {
                gishur_box rb = dlg_ed_box(lbox.x + 1.0f, ry, lbox.width - 2.0f, rh);
                if (i > 0U) {
                    mzt_emit_fill_xywh(ui, elem, lbox.x + 10.0f, ry, lbox.width - 20.0f,
                                       1.0f, 0.0f, th->border_subtle, lclip);
                }
                if (in_list && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb)) {
                    mzt_emit_fill(ui, elem, &rb, 0.0f, th->row_hover, lclip);
                }
                mzt_emit_image_xywh(ui, elem, MZT_IMG_FOLDER_OUTLINE, lbox.x + 12.0f, ry + 10.0f,
                                    14.0f, 14.0f, 0.0f, th->text_secondary, lclip);
                float rm_w = 66.0f;
                gishur_box rmb = dlg_ed_box(lbox.x + lbox.width - rm_w - 10.0f - sb_pad, ry + 5.0f, rm_w, 24.0f);
                gishur_box tb = dlg_ed_box(lbox.x + 34.0f, ry, rmb.x - (lbox.x + 42.0f), rh);
                mzt_emit_text(ui, elem, &tb, mzt_arena_ellipsize(ui, pat, tb.width, STYLE_SMALL),
                              STYLE_SMALL, th->text_primary, false, false, lclip);
                bool rhov = in_list && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rmb);
                mzt_emit_kv_button_ex(ui, elem++, &rmb, "Remove", false, false, true, rhov, lclip);
                (void)dlg_hits_push_clipped_to(d, MZT_DHIT_BTN, &rmb, &lbox,
                                               DACT_SRC_EXCL_REMOVE, (int)i, 0,
                                               "Remove", false, true);
            }
            ry += rh;
        }
        mzt_emit_overlay_scrollbar_ex(ui, &d->sb, &lbox, d->scroll_y, d->max_scroll,
                                      (double)lbox.height, ID_SCROLLBAR_THUMB, lclip, true);
    }

    if (src_notice[0] != '\0') {
        dlg_ed_notice(ui, elem++, bx, lbox.y + lbox.height + 6.0f, bw, src_notice, src_err, false, bclip);
    }
    return elem;
}

static uint32_t dlg_emit_source_dirs_rows(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                          const gishur_box *rbox, float stat_x, float c_stat,
                                          float scan_x, float c_scan, float lib_x, float c_lib,
                                          uint16_t rclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    if (ipc == NULL || ipc->lib_root_count == 0U) {
        d->max_scroll = 0.0;
        d->scroll_y = 0.0;
        gishur_box emp = dlg_ed_box(rbox->x + 14.0f, rbox->y + 14.0f, rbox->width - 28.0f, 20.0f);
        mzt_emit_text(ui, elem++, &emp, "No source directories configured yet.",
                      STYLE_SMALL, th->text_muted, false, false, rclip);
        return elem;
    }

    if (d->src_selected_idx >= (int)ipc->lib_root_count) {
        d->src_selected_idx = (int)ipc->lib_root_count - 1;
    }
    if (d->src_selected_idx < 0) {
        d->src_selected_idx = 0;
    }
    const float rh = 48.0f;
    d->max_scroll = fmax(0.0, (double)ipc->lib_root_count * (double)rh - (double)rbox->height);
    d->scroll_y = fmin(fmax(d->scroll_y, 0.0), d->max_scroll);

    float sb_shift = d->max_scroll > 0.5 ? 8.0f : 0.0f;
    float ry = rbox->y - (float)d->scroll_y;
    bool in_rows = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, rbox);

    for (size_t i = 0U; i < ipc->lib_root_count; ++i) {
        const mzt_library_root *r = &ipc->lib_roots[i];
        if (ry + rh >= rbox->y - 2.0f && ry <= rbox->y + rbox->height + 2.0f) {
            bool sel = (int)i == d->src_selected_idx;
            gishur_box rb = dlg_ed_box(rbox->x, ry, rbox->width, rh);
            bool hov = in_rows && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
            if (sel) {
                mzt_emit_fill(ui, elem, &rb, 0.0f, th->album_card_selected, rclip);
                mzt_emit_fill_xywh(ui, elem, rb.x, ry, 3.0f, rh, 0.0f, th->accent, rclip);
            } else if (hov) {
                mzt_emit_fill(ui, elem, &rb, 0.0f, th->row_hover, rclip);
            }
            if (i > 0U) {
                mzt_emit_fill_xywh(ui, elem, rbox->x, ry, rbox->width, 1.0f, 0.0f, th->border_subtle, rclip);
            }

            float s_x = scan_x - sb_shift;
            float l_x = lib_x - sb_shift;
            float st_x = stat_x - sb_shift;
            gishur_box row_hit = dlg_ed_box(rb.x, ry, s_x - rb.x - 2.0f, rh);
            (void)dlg_hits_push_clipped_to(d, MZT_DHIT_ROW, &row_hit, rbox,
                                           DACT_SRC_SELECT, (int)i, 0, r->name, sel, true);

            mzt_emit_image_xywh(ui, elem, MZT_IMG_FOLDER_OUTLINE, rbox->x + 12.0f, ry + 16.0f,
                                16.0f, 16.0f, 0.0f, sel ? th->accent : th->text_secondary, rclip);
            float dir_w = st_x - (rbox->x + 38.0f) - 8.0f;
            gishur_box nb = dlg_ed_box(rbox->x + 38.0f, ry + 6.0f, dir_w, 18.0f);
            gishur_box pb = dlg_ed_box(rbox->x + 38.0f, ry + 25.0f, dir_w, 16.0f);
            const char *rname = r->name[0] != '\0' ? r->name : "Music";
            uint32_t sub_col = sel ? th->text_on_sel_secondary : th->text_secondary;
            mzt_emit_text(ui, elem, &nb, mzt_arena_ellipsize(ui, rname, nb.width, STYLE_SMALL_BOLD),
                          STYLE_SMALL_BOLD, th->text_primary, false, false, rclip);
            mzt_emit_text(ui, elem, &pb, mzt_arena_ellipsize(ui, r->path, pb.width, STYLE_CAPTION),
                          STYLE_CAPTION, sub_col, false, false, rclip);

            const char *overlap = root_overlap_warning(ipc, i);
            bool has_err = r->last_error[0] != '\0';
            bool has_warn = !has_err && overlap[0] != '\0';
            const char *status = has_err ? r->last_error : (has_warn ? overlap : "Ready");
            uint32_t p_bg = has_err ? th->err_bg : (has_warn ? dlg_ed_warning_bg(th) : th->ok_bg);
            uint32_t p_fg = has_err ? th->err_text : (has_warn ? th->status_warn : th->ok_text);
            uint32_t p_ic = (has_err || has_warn) ? MZT_IMG_ALERT : MZT_IMG_CHECK;
            dlg_ed_pill(ui, elem, st_x + 6.0f, ry + 6.0f, c_stat - 12.0f, 18.0f, p_bg, p_fg, p_ic, status, rclip);

            gishur_box lsb = dlg_ed_box(st_x + 8.0f, ry + 26.0f, c_stat - 14.0f, 16.0f);
            const char *lsc = dlg_ed_format_scan_time(ui, r->last_scanned_at);
            mzt_emit_text(ui, elem, &lsb, mzt_arena_ellipsize(ui, lsc, lsb.width, STYLE_CAPTION),
                          STYLE_CAPTION, sub_col, false, false, rclip);

            gishur_box sw_sc = dlg_ed_box(s_x + floorf((c_scan - 36.0f) * 0.5f), ry + 14.0f, 36.0f, 20.0f);
            mzt_emit_adwaita_switch(ui, elem, &sw_sc, r->scan_enabled, false, rclip);
            (void)dlg_hits_push_clipped_to(d, MZT_DHIT_TOGGLE, &sw_sc, rbox,
                                           DACT_SRC_TOGGLE_SCAN, (int)i, 0, "Scan", r->scan_enabled, true);

            gishur_box sw_lb = dlg_ed_box(l_x + floorf((c_lib - 36.0f) * 0.5f), ry + 14.0f, 36.0f, 20.0f);
            mzt_emit_adwaita_switch(ui, elem++, &sw_lb, r->library_enabled, false, rclip);
            (void)dlg_hits_push_clipped_to(d, MZT_DHIT_TOGGLE, &sw_lb, rbox,
                                           DACT_SRC_TOGGLE_LIB, (int)i, 0, "Library", r->library_enabled, true);
        }
        ry += rh;
    }
    mzt_emit_overlay_scrollbar_ex(ui, &d->sb, rbox, d->scroll_y, d->max_scroll,
                                  (double)rbox->height, ID_SCROLLBAR_THUMB, rclip, true);
    return elem;
}

static uint32_t dlg_emit_source_dirs_body(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                          float bx, float by, float bw, float bh, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const float by_end = by + bh;

    size_t excl_count = ipc != NULL ? ipc->scan_excluded_dir_count : 0U;
    const char *stabs[2] = {
        "Source directories",
        mzt_arena_printf(ui, "Excluded directories (%zu)", excl_count),
    };
    float y = by + dlg_ed_tabs(ui, &elem, bx, by, bw, stabs, 2, d->src_tab, DACT_SRC_TAB, bclip) + 10.0f;

    const char *src_notice = d->notice[0] != '\0' ? d->notice
        : ((ipc != NULL && ipc->dialog_notice[0] != '\0') ? ipc->dialog_notice : "");
    bool src_err = d->notice[0] != '\0' ? d->notice_is_error
        : (ipc != NULL && ipc->dialog_notice_is_error);

    if (d->src_tab == 1) {
        return dlg_emit_source_dirs_excluded(ui, ipc, elem, bx, y, bw, by_end, src_notice, src_err, bclip);
    }

    float used_h = 0.0f;
    dlg_emit_wrapped_2lines(
        ui, elem++, bx, y, bw,
        "Source directories are reusable shortcuts for scanning local music into the library. "
        "Disabling library access hides matching files without deleting metadata.",
        STYLE_SMALL, th->text_secondary, 17.0f, bclip, &used_h);
    y += used_h + 8.0f;

    bool scan_paused = ipc != NULL && !ipc->scan_running &&
                       ipc->scan_fill_paused && ipc->scan_pending_fill_count > 0;
    bool has_banner = (ipc != NULL && ipc->scan_running) || scan_paused || src_notice[0] != '\0';
    float add_h = d->src_add_open ? 44.0f : 0.0f;
    float stat_h = has_banner ? 32.0f : 0.0f;
    float tbl_h = fmaxf(36.0f, by_end - y - add_h - stat_h);

    gishur_box tbox = dlg_ed_box(bx, y, bw, tbl_h);
    dlg_ed_card(ui, elem++, &tbox, th->border_subtle, bclip);
    uint16_t tclip = mzt_push_clip_intersect(ui, &tbox, bclip);

    const float hdr_th = 26.0f;
    const float c_lib = 60.0f;
    const float c_scan = 56.0f;
    const float c_stat = bw >= 680.0f ? 156.0f : (bw >= 560.0f ? 136.0f : 114.0f);
    const float lib_x = tbox.x + tbox.width - c_lib - 6.0f;
    const float scan_x = lib_x - c_scan;
    const float stat_x = scan_x - c_stat;

    mzt_emit_fill_xywh(ui, elem, tbox.x + 1.0f, tbox.y + 1.0f, tbox.width - 2.0f,
                       hdr_th - 1.0f, 0.0f, th->table_header_bg, tclip);
    mzt_emit_fill_xywh(ui, elem, tbox.x + 1.0f, tbox.y + hdr_th - 1.0f, tbox.width - 2.0f,
                       1.0f, 0.0f, th->border_subtle, tclip);
    gishur_box h_dir = dlg_ed_box(tbox.x + 12.0f, tbox.y, stat_x - (tbox.x + 16.0f), hdr_th);
    gishur_box h_stat = dlg_ed_box(stat_x + 6.0f, tbox.y, c_stat - 12.0f, hdr_th);
    gishur_box h_scan = dlg_ed_box(scan_x, tbox.y, c_scan, hdr_th);
    gishur_box h_lib = dlg_ed_box(lib_x, tbox.y, c_lib, hdr_th);
    mzt_emit_text(ui, elem, &h_dir, "Directory", STYLE_CAPTION_BOLD, th->text_secondary, false, false, tclip);
    mzt_emit_text(ui, elem, &h_stat, "Status", STYLE_CAPTION_BOLD, th->text_secondary, false, false, tclip);
    mzt_emit_text(ui, elem, &h_scan, "Scan", STYLE_CAPTION_BOLD, th->text_secondary, true, false, tclip);
    mzt_emit_text(ui, elem++, &h_lib, "Library", STYLE_CAPTION_BOLD, th->text_secondary, true, false, tclip);

    gishur_box rbox = dlg_ed_box(tbox.x + 1.0f, tbox.y + hdr_th, tbox.width - 2.0f, tbox.height - hdr_th - 1.0f);
    uint16_t rclip = mzt_push_clip_intersect(ui, &rbox, tclip);
    elem = dlg_emit_source_dirs_rows(ui, ipc, elem, &rbox, stat_x, c_stat, scan_x, c_scan, lib_x, c_lib, rclip);

    y += tbl_h;
    if (d->src_add_open) {
        y += 6.0f;
        gishur_box abox = dlg_ed_box(bx, y, bw, 38.0f);
        dlg_ed_card(ui, elem++, &abox, th->accent, bclip);
        float browse_w = 80.0f;
        float add_w = 64.0f;
        float can_w = 66.0f;
        float right_w = browse_w + add_w + can_w + 18.0f;
        gishur_box inb = dlg_ed_box(bx + 6.0f, y + 5.0f, bw - right_w - 12.0f, 28.0f);
        dlg_ed_input(ui, elem++, &inb, 0, "/path/to/music/folder", MZT_IMG_FOLDER_OUTLINE, bclip);
        float rx = bx + bw - right_w;
        gishur_box browse = dlg_ed_box(rx, y + 5.0f, browse_w, 28.0f);
        dlg_emit_btn(ui, elem++, &browse, "Browse...", false, false, bclip,
                     DACT_PICK_PATH, 0, MZT_PICKER_FOLDER, true);
        gishur_box addb = dlg_ed_box(rx + browse_w + 6.0f, y + 5.0f, add_w, 28.0f);
        dlg_emit_btn(ui, elem++, &addb, "Add", true, false, bclip, DACT_SRC_ADD, 0, 0, true);
        gishur_box canb = dlg_ed_box(rx + browse_w + add_w + 12.0f, y + 5.0f, can_w, 28.0f);
        dlg_emit_btn(ui, elem++, &canb, "Cancel", false, false, bclip, DACT_SRC_TOGGLE_ADD, 0, 0, true);
        y += 38.0f;
    }

    if (ipc != NULL && ipc->scan_running) {
        dlg_ed_notice(ui, elem++, bx, y + 6.0f, bw,
                      ipc->scan_text[0] != '\0' ? ipc->scan_text : "Scanning library...", false, false, bclip);
    } else if (scan_paused) {
        const char *pmsg = mzt_arena_printf(ui, "Metadata fill paused (%d tracks remaining)",
                                            ipc->scan_pending_fill_count);
        dlg_ed_notice(ui, elem++, bx, y + 6.0f, bw, pmsg, false, true, bclip);
    } else if (src_notice[0] != '\0') {
        dlg_ed_notice(ui, elem++, bx, y + 6.0f, bw, src_notice, src_err, false, bclip);
    }
    return elem;
}

/* ==================== 2. Search Ranking Editor ==================== */

static const char *dlg_rank_rule_label(mzt_ui *ui, const mzt_rank_rule *rule, bool editing_dir) {
    const char *label = rule->kind;
    for (size_t k = 0U; k < sizeof(RANK_KINDS) / sizeof(RANK_KINDS[0]); ++k) {
        if (strcmp(rule->kind, RANK_KINDS[k].key) == 0) {
            label = RANK_KINDS[k].label;
        }
    }
    if (strcmp(rule->kind, "musicField") == 0) {
        return mzt_arena_printf(ui, "Music field: %s (%s)",
                                rule->field, rule->descending ? "descending" : "ascending");
    }
    if (strcmp(rule->kind, "preferredDirectory") == 0 && !editing_dir) {
        if (rule->param[0] != '\0') {
            return mzt_arena_printf(ui, "%s: %s", label, rule->param);
        }
        return mzt_arena_printf(ui, "%s (path required)", label);
    }
    return label;
}

static uint32_t dlg_emit_ranking_rule_row(mzt_ui *ui, uint32_t elem, size_t i, size_t count,
                                          const mzt_rank_rule *rule, float bx, float *io_ry,
                                          float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    bool directory = strcmp(rule->kind, "preferredDirectory") == 0;
    bool editing_dir = directory && d->rank_selected_idx == (int)i;
    const char *label = dlg_rank_rule_label(ui, rule, editing_dir);
    float ry = *io_ry;

    if (i > 0U) {
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
    }
    gishur_box rb = dlg_ed_box(bx + 1.0f, ry + 1.0f, bw - 2.0f, 42.0f);
    if (!d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb)) {
        mzt_emit_fill(ui, elem, &rb, 0.0f, th->row_hover, bclip);
    }

    gishur_box num = dlg_ed_box(bx + 12.0f, ry + 10.0f, 24.0f, 24.0f);
    mzt_emit_fill(ui, elem, &num, 6.0f, rule->enabled ? th->tab_active_bg : th->btn_normal, bclip);
    mzt_emit_text(ui, elem, &num, mzt_arena_printf(ui, "%zu", i + 1U), STYLE_CAPTION_BOLD,
                  rule->enabled ? th->info_text : th->text_muted, true, false, bclip);

    float cx = bx + bw - 12.0f;
    gishur_box sw = dlg_ed_box(cx - 36.0f, ry + 12.0f, 36.0f, 20.0f);
    mzt_emit_adwaita_switch(ui, elem, &sw, rule->enabled, false, bclip);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &sw, DACT_RANK_TOGGLE, (int)i, 0,
                                label, rule->enabled, true);
    cx -= 46.0f;

    gishur_box rmb = dlg_ed_box(cx - 58.0f, ry + 9.0f, 58.0f, 26.0f);
    dlg_emit_btn(ui, elem++, &rmb, "Remove", false, false, bclip, DACT_RANK_REMOVE, (int)i, 0, true);
    cx -= 63.0f;

    gishur_box dnb = dlg_ed_box(cx - 46.0f, ry + 9.0f, 46.0f, 26.0f);
    dlg_emit_btn_ex(ui, elem++, &dnb, "Down", false, false, i + 1U < count,
                    bclip, DACT_RANK_MOVE, (int)i, 1, true);
    cx -= 51.0f;

    gishur_box upb = dlg_ed_box(cx - 34.0f, ry + 9.0f, 34.0f, 26.0f);
    dlg_emit_btn_ex(ui, elem++, &upb, "Up", false, false, i > 0U,
                    bclip, DACT_RANK_MOVE, (int)i, -1, true);
    cx -= 39.0f;

    if (directory) {
        gishur_box edb = dlg_ed_box(cx - 40.0f, ry + 9.0f, 40.0f, 26.0f);
        dlg_emit_btn(ui, elem++, &edb, "Edit", false, editing_dir, bclip, DACT_RANK_SELECT, (int)i, 0, true);
        cx -= 45.0f;
    }

    gishur_box lb = dlg_ed_box(bx + 46.0f, ry, cx - (bx + 54.0f), 44.0f);
    uint32_t lstyle = rule->enabled ? STYLE_SMALL_MEDIUM : STYLE_SMALL;
    mzt_emit_text(ui, elem++, &lb, mzt_arena_ellipsize(ui, label, lb.width, lstyle),
                  lstyle, rule->enabled ? th->text_primary : th->text_muted, false, false, bclip);
    ry += 44.0f;

    if (editing_dir) {
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 40.0f, 0.0f, th->window_base, bclip);
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
        gishur_box dlbl = dlg_ed_box(bx + 14.0f, ry + 6.0f, 70.0f, 28.0f);
        mzt_emit_text(ui, elem++, &dlbl, "Directory", STYLE_CAPTION, th->text_secondary, false, false, bclip);
        gishur_box path = dlg_ed_box(bx + 88.0f, ry + 6.0f, bw - 100.0f, 28.0f);
        dlg_ed_input(ui, elem++, &path, 0, "Preferred directory path", MZT_IMG_FOLDER_OUTLINE, bclip);
        ry += 40.0f;
    }
    *io_ry = ry;
    return elem;
}

static uint32_t dlg_emit_ranking_rules_card(mzt_ui *ui, uint32_t elem, float bx, float *io_y,
                                            float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_search_ranking *cfg = &d->ranking_draft;

    const char *hint = mzt_arena_printf(ui, "%zu %s", cfg->rule_count,
                                        cfg->rule_count == 1U ? "criterion" : "criteria");
    dlg_ed_section_hdr(ui, elem++, bx, *io_y, bw, "Ranking order", hint, bclip);
    *io_y += 24.0f;

    float card_h = 44.0f + (cfg->rule_count == 0U ? 40.0f : 0.0f);
    for (size_t i = 0U; i < cfg->rule_count; ++i) {
        card_h += 44.0f;
        if (strcmp(cfg->rules[i].kind, "preferredDirectory") == 0 && d->rank_selected_idx == (int)i) {
            card_h += 40.0f;
        }
    }
    gishur_box card = dlg_ed_box(bx, *io_y, bw, card_h);
    dlg_ed_card(ui, elem++, &card, th->border_subtle, bclip);

    float ry = *io_y;
    if (cfg->rule_count == 0U) {
        gishur_box emp = dlg_ed_box(bx + 14.0f, ry + 10.0f, bw - 28.0f, 20.0f);
        mzt_emit_text(ui, elem++, &emp, "No ranking criteria configured. Add one below.",
                      STYLE_SMALL, th->text_muted, false, false, bclip);
        ry += 40.0f;
    } else {
        for (size_t i = 0U; i < cfg->rule_count; ++i) {
            elem = dlg_emit_ranking_rule_row(ui, elem, i, cfg->rule_count, &cfg->rules[i], bx, &ry, bw, bclip);
        }
    }

    mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
    float add_w = 104.0f;
    gishur_box kind = dlg_ed_box(bx + 12.0f, ry + 8.0f, bw - add_w - 32.0f, 28.0f);
    gishur_box add = dlg_ed_box(bx + bw - add_w - 12.0f, ry + 8.0f, add_w, 28.0f);
    dlg_emit_combo(ui, elem++, &kind, DCOMBO_RANK_KIND, RANK_KINDS[d->rank_add_kind].label,
                   true, bclip, DACT_RANK_KIND, 0, true);
    dlg_emit_btn(ui, elem++, &add, "Add criterion", false, false, bclip, DACT_RANK_ADD, 0, 0, true);
    *io_y += card_h;
    return elem;
}

static uint32_t dlg_emit_ranking_body(mzt_ui *ui, uint32_t elem, float bx, float *io_y,
                                      float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_search_ranking *cfg = &d->ranking_draft;

    if (!d->ranking_draft_loaded) {
        gishur_box card = dlg_ed_box(bx, *io_y, bw, 56.0f);
        dlg_ed_card(ui, elem++, &card, th->border_subtle, bclip);
        gishur_box loading = dlg_ed_box(bx + 14.0f, *io_y + 15.0f, bw - 28.0f, 26.0f);
        mzt_emit_text(ui, elem++, &loading, "Loading search ranking...",
                      STYLE_SMALL, th->text_muted, false, false, bclip);
        *io_y += 64.0f;
        return elem;
    }

    elem = dlg_emit_ranking_rules_card(ui, elem, bx, io_y, bw, bclip);
    *io_y += 18.0f;

    const char *ex_hint = mzt_arena_printf(ui, "%zu %s", cfg->exclude_count,
                                           cfg->exclude_count == 1U ? "rule" : "rules");
    dlg_ed_section_hdr(ui, elem++, bx, *io_y, bw, "Exclude from search", ex_hint, bclip);
    *io_y += 24.0f;

    float ex_rows_h = cfg->exclude_count == 0U ? 40.0f : (float)cfg->exclude_count * 38.0f;
    float ex_card_h = ex_rows_h + 44.0f;
    gishur_box ex_card = dlg_ed_box(bx, *io_y, bw, ex_card_h);
    dlg_ed_card(ui, elem++, &ex_card, th->border_subtle, bclip);

    float ry = *io_y;
    if (cfg->exclude_count == 0U) {
        gishur_box emp = dlg_ed_box(bx + 14.0f, ry + 10.0f, bw - 28.0f, 20.0f);
        mzt_emit_text(ui, elem++, &emp, "No search exclusions. Add a glob pattern below.",
                      STYLE_SMALL, th->text_muted, false, false, bclip);
        ry += 40.0f;
    } else {
        for (size_t i = 0U; i < cfg->exclude_count; ++i) {
            const mzt_rank_exclude *ex = &cfg->excludes[i];
            if (i > 0U) {
                mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
            }
            mzt_emit_image_xywh(ui, elem, MZT_IMG_FILTER, bx + 12.0f, ry + 12.0f,
                                14.0f, 14.0f, 0.0f, th->text_secondary, bclip);
            float rm_w = 66.0f;
            gishur_box rmb = dlg_ed_box(bx + bw - rm_w - 12.0f, ry + 7.0f, rm_w, 24.0f);
            gishur_box text = dlg_ed_box(bx + 34.0f, ry, rmb.x - (bx + 42.0f), 38.0f);
            const char *label = mzt_arena_printf(ui, "%s: %s", ex->any_field ? "Any field" : "Path", ex->glob);
            mzt_emit_text(ui, elem++, &text, mzt_arena_ellipsize(ui, label, text.width, STYLE_SMALL),
                          STYLE_SMALL, th->text_primary, false, false, bclip);
            dlg_emit_btn(ui, elem++, &rmb, "Remove", false, false, bclip, DACT_RANK_EXCLUDE_REMOVE, (int)i, 0, true);
            ry += 38.0f;
        }
    }

    mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
    float scope_w = 88.0f;
    float add_ex_w = 102.0f;
    gishur_box pattern = dlg_ed_box(bx + 12.0f, ry + 8.0f, bw - scope_w - add_ex_w - 40.0f, 28.0f);
    gishur_box scope = dlg_ed_box(pattern.x + pattern.width + 8.0f, ry + 8.0f, scope_w, 28.0f);
    gishur_box add_ex = dlg_ed_box(scope.x + scope.width + 8.0f, ry + 8.0f, add_ex_w, 28.0f);
    dlg_ed_input(ui, elem++, &pattern, 1, "Glob pattern", MZT_IMG_NAV_SEARCH, bclip);
    dlg_emit_btn(ui, elem++, &scope, d->rank_exclude_any ? "Any field" : "Path", false, false,
                 bclip, DACT_RANK_EXCLUDE_SCOPE, 0, 0, true);
    dlg_emit_btn(ui, elem++, &add_ex, "Add exclusion", false, false, bclip, DACT_RANK_EXCLUDE_ADD, 0, 0, true);
    *io_y += ex_card_h + 6.0f;
    return elem;
}

/* ==================== 3. Checkpoint Restore & Recovery Editor ==================== */

static float dlg_ckpt_measure_error_h(mzt_ui *ui, const char *text, float w) {
    if (text == NULL || text[0] == '\0') {
        return 0.0f;
    }
    size_t len = strlen(text);
    size_t l1 = len;
    size_t l2 = len;
    bool two_lines = mzt_wrap_two_lines(ui, text, len, w, STYLE_SMALL, &l1, &l2) && l2 < len;
    return two_lines ? 44.0f : 28.0f;
}

static uint32_t dlg_emit_ckpt_folder_card(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                          float bx, float *io_y, float bw, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    const char *rec_dir = (ipc != NULL && ipc->recovery_folder[0] != '\0') ? ipc->recovery_folder : "(not configured)";
    const mzt_recovery_status *status = ipc != NULL ? &ipc->recovery_status : NULL;

    dlg_ed_section_hdr(ui, elem++, bx, *io_y, bw, "Recovery folder",
                       bw >= 560.0f ? "Automatic verified library copies" : NULL, bclip);
    *io_y += 22.0f;

    bool show_status = status != NULL && status->known;
    /* The field below can hold another folder, so the status names its own. */
    const char *notes[2] = {NULL, NULL};
    uint32_t note_colours[2] = {0U, 0U};
    size_t note_count = 0U;
    if (show_status && ipc->recovery_folder[0] != '\0') {
        note_colours[note_count] = th->text_secondary;
        notes[note_count++] = mzt_arena_printf(ui, "Folder: %s", ipc->recovery_folder);
    }
    if (show_status && status->newer) {
        note_colours[note_count] = th->status_warn;
        notes[note_count++] = "Newer work is unprotected";
    }
    float status_h = show_status ? (note_count > 0U ? 32.0f + 16.0f * (float)note_count : 38.0f) : 0.0f;
    float err0_h = status != NULL ? dlg_ckpt_measure_error_h(ui, status->error, bw - 36.0f) : 0.0f;
    float err1_h = status != NULL ? dlg_ckpt_measure_error_h(ui, status->discovery_error, bw - 36.0f) : 0.0f;
    float dir_h = 54.0f;
    float card_h = status_h + err0_h + err1_h + dir_h;

    gishur_box card = dlg_ed_box(bx, *io_y, bw, card_h);
    dlg_ed_card(ui, elem++, &card, th->border_subtle, bclip);
    float ry = *io_y;

    if (show_status) {
        bool is_bad = status->unavailable || status->error[0] != '\0';
        bool is_ok = !is_bad && !status->canceled && status->current && !status->newer;
        const char *freshness = status->no_copies ? "No automatic copies of this library"
            : status->unavailable ? "Recovery folder unavailable"
            : status->error[0] != '\0' ? "Checkpoint update failed"
            : status->canceled ? "Checkpoint update canceled"
            : status->current ? "Current work protected"
            : status->busy ? "Updating checkpoint..."
            : "Recovery point not current";
        uint32_t m_bg = is_bad ? th->err_bg : (is_ok ? th->ok_bg : dlg_ed_warning_bg(th));
        uint32_t m_fg = is_bad ? th->err_text : (is_ok ? th->ok_text : th->status_warn);
        uint32_t m_ic = is_ok ? MZT_IMG_CHECK : MZT_IMG_ALERT;

        float my = ry + floorf((status_h - 24.0f) * 0.5f);
        mzt_emit_fill_xywh(ui, elem, bx + 12.0f, my, 24.0f, 24.0f, 12.0f, m_bg, bclip);
        mzt_emit_image_xywh(ui, elem, m_ic, bx + 18.0f, my + 6.0f, 12.0f, 12.0f, 0.0f, m_fg, bclip);

        float tx = bx + 44.0f;
        float tw = bw - 56.0f;
        gishur_box l1 = dlg_ed_box(tx, ry + (note_count > 0U ? 6.0f : 10.0f), tw, 18.0f);
        mzt_emit_text(ui, elem++, &l1, mzt_arena_ellipsize(ui, freshness, tw, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
        for (size_t i = 0U; i < note_count; ++i) {
            gishur_box note = dlg_ed_box(tx, ry + 25.0f + 16.0f * (float)i, tw, 16.0f);
            mzt_emit_text(ui, elem++, &note, mzt_arena_ellipsize(ui, notes[i], tw, STYLE_CAPTION),
                          STYLE_CAPTION, note_colours[i], false, false, bclip);
        }
        ry += status_h;
    }

    if (status != NULL && (err0_h > 0.0f || err1_h > 0.0f)) {
        const char *errors[2] = {status->error, status->discovery_error};
        float heights[2] = {err0_h, err1_h};
        for (size_t i = 0U; i < 2U; ++i) {
            if (heights[i] <= 0.0f) {
                continue;
            }
            mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, heights[i], 0.0f, th->err_bg, bclip);
            mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
            float used = 0.0f;
            dlg_emit_wrapped_2lines(ui, elem++, bx + 14.0f, ry + 5.0f, bw - 28.0f, errors[i],
                                    STYLE_SMALL, th->err_text, 17.0f, bclip, &used);
            ry += heights[i];
        }
    }

    if (ry > *io_y) {
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
    }
    gishur_box rlbl = dlg_ed_box(bx + 12.0f, ry + 4.0f, bw - 24.0f, 16.0f);
    mzt_emit_text(ui, elem++, &rlbl, "Recovery directory", STYLE_CAPTION_BOLD, th->text_secondary, false, false, bclip);
    float save_w = 92.0f;
    gishur_box rin = dlg_ed_box(bx + 12.0f, ry + 22.0f, bw - save_w - 32.0f, 26.0f);
    dlg_ed_input(ui, elem++, &rin, 0, rec_dir, MZT_IMG_FOLDER_OUTLINE, bclip);
    gishur_box rsv = dlg_ed_box(bx + bw - save_w - 12.0f, ry + 22.0f, save_w, 26.0f);
    dlg_emit_btn(ui, elem++, &rsv, "Save folder", false, false, bclip, DACT_CKPT_SAVE_FOLDER, 0, 0, true);

    *io_y += card_h;
    return elem;
}

static uint32_t dlg_emit_ckpt_points_card(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                          float bx, float *io_y, float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    bool has_points = ipc != NULL && ipc->checkpoint_count > 0U;
    const char *pt_hint = has_points
        ? mzt_arena_printf(ui, "%zu %s", ipc->checkpoint_count,
                           ipc->checkpoint_count == 1U ? "point available" : "points available")
        : (ipc != NULL && ipc->checkpoints_loaded ? "None found" : "Checking...");
    dlg_ed_section_hdr(ui, elem++, bx, *io_y, bw, "Verified recovery points", pt_hint, bclip);
    *io_y += 22.0f;

    const char *pt_lbl = ipc != NULL && ipc->checkpoints_loaded
        ? "No verified points available" : "Checking recovery points...";
    const mzt_checkpoint_entry *ce = NULL;
    if (has_points) {
        if (d->ckpt_selected_idx < 0 || (size_t)d->ckpt_selected_idx >= ipc->checkpoint_count) {
            d->ckpt_selected_idx = 0;
        }
        ce = &ipc->checkpoints[d->ckpt_selected_idx];
        /* The consent was for this point without these later parts. */
        if (strcmp(d->ckpt_drawn_id, ce->id) != 0 || strcmp(d->ckpt_accepted_through, ce->omitted_through) != 0) {
            d->ckpt_accept_prefix = false;
        }
        cat_copy(d->ckpt_drawn_id, sizeof(d->ckpt_drawn_id), ce->id);
        cat_copy(d->ckpt_drawn_through, sizeof(d->ckpt_drawn_through), ce->omitted_through);
        pt_lbl = ce->label[0] != '\0' ? ce->label
            : (ce->timestamp[0] != '\0' ? ce->timestamp : ce->id);
    }

    bool no_listener = ce != NULL && ce->no_listener;
    bool is_partial = ce != NULL && ce->partial && !no_listener;
    const char *by_command = "This older point does not say whose library it is. To restore it, run "
        "muzaiten checkpoint restore with --listener. The guide \"Your files, backups and recovery\" has the steps.";
    float command_h = no_listener
        ? 14.0f + dlg_paragraph(ui, NULL, 0.0f, 0.0f, bw - 24.0f, by_command, STYLE_SMALL, 0U, bclip) : 0.0f;
    float p_card_h = command_h + 38.0f + (has_points ? 98.0f : 38.0f) + (is_partial ? 34.0f : 0.0f);
    gishur_box pcard = dlg_ed_box(bx, *io_y, bw, p_card_h);
    dlg_ed_card(ui, elem++, &pcard, th->border_subtle, bclip);
    float ry = *io_y;

    float plbl_w = 96.0f;
    float pill_w = (has_points && bw >= 600.0f) ? 74.0f : 0.0f;
    gishur_box plbl = dlg_ed_box(bx + 12.0f, ry + 6.0f, plbl_w, 26.0f);
    mzt_emit_text(ui, elem++, &plbl, "Verified point", STYLE_SMALL_MEDIUM, th->text_primary, false, false, bclip);
    float cmb_w = bw - plbl_w - 30.0f - (pill_w > 0.0f ? (pill_w + 8.0f) : 0.0f);
    gishur_box pcmb = dlg_ed_box(bx + plbl_w + 16.0f, ry + 6.0f, cmb_w, 26.0f);
    dlg_emit_combo(ui, elem++, &pcmb, DCOMBO_CKPT_POINT, pt_lbl, has_points, bclip, DACT_CKPT_SELECT, 0, true);
    if (pill_w > 0.0f) {
        dlg_ed_pill(ui, elem++, bx + bw - pill_w - 12.0f, ry + 9.0f, pill_w, 20.0f,
                    th->ok_bg, th->ok_text, MZT_IMG_CHECK, "Verified", bclip);
    }
    ry += 38.0f;

    mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
    if (!has_points) {
        gishur_box emp = dlg_ed_box(bx + 12.0f, ry + 9.0f, bw - 24.0f, 20.0f);
        mzt_emit_text(ui, elem++, &emp, "Choose a private recovery folder to discover checkpoints.",
                      STYLE_SMALL, th->text_secondary, false, false, bclip);
        ry += 38.0f;
    } else {
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry + 1.0f, bw - 2.0f, 32.0f, 0.0f, th->window_base, bclip);
        float half = floorf((bw - 24.0f) * 0.5f);
        dlg_emit_kv_row(ui, elem++, bx + 12.0f, ry + 7.0f, half - 8.0f, 84.0f,
                        "Point kind", ce->kind[0] != '\0' ? ce->kind : "Unknown", bclip);
        mzt_emit_fill_xywh(ui, elem, bx + 12.0f + half, ry + 6.0f, 1.0f, 22.0f, 0.0f, th->border_subtle, bclip);
        dlg_emit_kv_row(ui, elem++, bx + 20.0f + half, ry + 7.0f, half - 8.0f, 76.0f,
                        "Segments", mzt_arena_printf(ui, "%d", ce->segment_count), bclip);
        ry += 33.0f;
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
        const char *labels[3] = {"Installation", "Core origin", "History origin"};
        const char *values[3] = {ce->installation, ce->core_origin, ce->history_origin};
        for (size_t i = 0U; i < 3U; ++i) {
            dlg_emit_kv_row(ui, elem++, bx + 12.0f, ry + 5.0f + (float)i * 20.0f, bw - 24.0f, 106.0f,
                            labels[i], values[i][0] != '\0' ? values[i] : "Unknown", bclip);
        }
        ry += 65.0f;
    }

    if (no_listener) {
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, command_h, 0.0f, dlg_ed_warning_bg(th), bclip);
        mzt_emit_fill_xywh(ui, elem++, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
        (void)dlg_paragraph(ui, &elem, bx + 12.0f, ry + 7.0f, bw - 24.0f, by_command, STYLE_SMALL, th->text_primary, bclip);
    }
    if (is_partial) {
        const char *consent = ce->omitted_segments > 1
            ? mzt_arena_printf(ui, "Restore without the last %d parts of the copies", ce->omitted_segments)
            : ce->omitted_segments == 1 ? "Restore without the last part of the copies"
            : "Restore only the verified prefix";
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 34.0f, 0.0f, dlg_ed_warning_bg(th), bclip);
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
        gishur_box prefix = dlg_ed_box(bx + 10.0f, ry + 5.0f, bw - 20.0f, 24.0f);
        bool prefix_hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &prefix);
        mzt_emit_adwaita_checkbox_row(ui, elem++, &prefix, consent,
                                      d->ckpt_accept_prefix, prefix_hov, bclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &prefix, DACT_CKPT_PREFIX, 0, 0,
                                    consent, d->ckpt_accept_prefix, true);
    }

    *io_y += p_card_h;
    return elem;
}

/* The databases from before an upgrade: their size, the way back and their removal. */
static uint32_t dlg_emit_older_library_card(mzt_ui *ui, const mzt_older_library *older, uint32_t elem,
                                            float bx, float *io_y, float bw, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    const float x = bx + 12.0f, w = bw - 24.0f, remove_w = 88.0f, copy_w = 118.0f;
    char size[24];
    older_library_size(older, size);
    *io_y += 4.0f;
    dlg_ed_section_hdr(ui, elem++, bx, *io_y, bw, "Older library", size, bclip);
    *io_y += 22.0f;

    const char *what = mzt_arena_printf(ui, "The databases from before the upgrade are still %s%s.%s",
        older->folders[0] ? "in " : "on this computer", older->folders,
        older->removable ? " The library you use now works without them." : "");
    const char *state = older->removing ? "Checking and removing the older library..."
        : older->message[0] ? older->message : older->reason[0] ? older->reason : NULL;
    const char *back = "To go back to them with your changes, quit Muzaiten and run this command. "
                       "With --preview at the end it only shows what goes back.";
    const float text_w = w - remove_w - 12.0f, back_w = w - copy_w - 12.0f;
    /* Measured first, because the card lies below its text. */
    float first = dlg_paragraph(ui, NULL, 0.0f, 0.0f, text_w, what, STYLE_SMALL, 0U, bclip);
    if (state != NULL) first += 4.0f + dlg_paragraph(ui, NULL, 0.0f, 0.0f, text_w, state, STYLE_SMALL_BOLD, 0U, bclip);
    const float second = older->go_back[0]
        ? 4.0f + dlg_paragraph(ui, NULL, 0.0f, 0.0f, back_w, back, STYLE_SMALL, 0U, bclip)
              + dlg_paragraph(ui, NULL, 0.0f, 0.0f, back_w, older->go_back, STYLE_SMALL_BOLD, 0U, bclip) : 0.0f;
    gishur_box card = dlg_ed_box(bx, *io_y, bw, first + 20.0f + (second > 0.0f ? second + 20.0f : 0.0f));
    dlg_ed_card(ui, elem++, &card, th->border_subtle, bclip);

    float y = dlg_paragraph(ui, &elem, x, *io_y + 10.0f, text_w, what, STYLE_SMALL, th->text_primary, bclip);
    if (state != NULL)
        (void)dlg_paragraph(ui, &elem, x, y + 4.0f, text_w, state, STYLE_SMALL_BOLD,
                            older->message[0] ? th->err_text : th->text_secondary, bclip);
    gishur_box remove = dlg_ed_box(bx + bw - remove_w - 12.0f, *io_y + 10.0f, remove_w, 26.0f);
    dlg_emit_btn_ex(ui, elem++, &remove, "Remove...", false, false, older->removable && !older->removing, bclip,
                    DACT_OLDER_REMOVE, 0, 0, true);
    if (second > 0.0f) {
        const float top = *io_y + first + 20.0f;
        mzt_emit_fill_xywh(ui, elem++, bx + 1.0f, top, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
        y = dlg_paragraph(ui, &elem, x, top + 10.0f, back_w, back, STYLE_SMALL, th->text_primary, bclip);
        (void)dlg_paragraph(ui, &elem, x, y + 4.0f, back_w, older->go_back, STYLE_SMALL_BOLD, th->text_secondary, bclip);
        gishur_box copy = dlg_ed_box(bx + bw - copy_w - 12.0f, top + 10.0f, copy_w, 26.0f);
        dlg_emit_btn_ex(ui, elem++, &copy, "Copy command", false, false, !older->removing, bclip, DACT_OLDER_COPY, 0, 0, true);
    }
    *io_y += card.height + 6.0f;
    return elem;
}

static uint32_t dlg_emit_checkpoint_restore_body(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                                 float bx, float *io_y, float bw, uint16_t bclip) {
    const mzt_theme *th = ui->theme;

    elem = dlg_emit_ckpt_folder_card(ui, ipc, elem, bx, io_y, bw, bclip);
    *io_y += 10.0f;

    elem = dlg_emit_ckpt_points_card(ui, ipc, elem, bx, io_y, bw, bclip);
    *io_y += 10.0f;

    dlg_ed_section_hdr(ui, elem++, bx, *io_y, bw, "Restore destination",
                       bw >= 560.0f ? "Blank verifies without writing files" : NULL, bclip);
    *io_y += 22.0f;

    gishur_box dcard = dlg_ed_box(bx, *io_y, bw, 54.0f);
    dlg_ed_card(ui, elem++, &dcard, th->border_subtle, bclip);
    gishur_box dest_label = dlg_ed_box(bx + 12.0f, *io_y + 4.0f, bw - 24.0f, 16.0f);
    mzt_emit_text(ui, elem++, &dest_label, "Destination directory",
                  STYLE_CAPTION_BOLD, th->text_secondary, false, false, bclip);
    float pick_w = 88.0f;
    gishur_box dest = dlg_ed_box(bx + 12.0f, *io_y + 22.0f, bw - pick_w - 32.0f, 26.0f);
    dlg_ed_input(ui, elem++, &dest, 1, "Leave blank to verify only", MZT_IMG_FOLDER_OUTLINE, bclip);
    gishur_box browse = dlg_ed_box(bx + bw - pick_w - 12.0f, *io_y + 22.0f, pick_w, 26.0f);
    dlg_emit_btn(ui, elem++, &browse, "Parent...", false, false, bclip,
                 DACT_PICK_PATH, 1, MZT_PICKER_FOLDER, true);
    *io_y += 60.0f;
    if (ipc != NULL && ipc->older.present) elem = dlg_emit_older_library_card(ui, &ipc->older, elem, bx, io_y, bw, bclip);
    return elem;
}

/* ==================== 4. Keyboard Shortcuts Editor ==================== */

static uint32_t dlg_emit_kb_scope_banner(mzt_ui *ui, uint32_t elem, float bx, float *io_y,
                                         float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;

    if (d->kb_tab == MZT_KB_SCOPE_LIBRARY) {
        bool explicit_fo = mzt_kb_has_explicit_focus_order(&ui->kb);
        mzt_lib_panel_id eff[MZT_LP_COUNT];
        int eff_cnt = mzt_kb_effective_focus_order(&ui->kb, &ui->layout, eff);
        char ord_txt[96];
        mzt_kb_format_focus_order_list(eff, eff_cnt, ord_txt, sizeof(ord_txt));

        const float banner_h = 52.0f;
        gishur_box pbox = dlg_ed_box(bx, *io_y, bw, banner_h);
        dlg_ed_card(ui, elem++, &pbox, explicit_fo ? th->accent : th->border_subtle, bclip);

        float btn_w = explicit_fo ? 136.0f : 0.0f;
        float text_w = bw - 24.0f - (explicit_fo ? (btn_w + 10.0f) : 0.0f);
        const char *line1 = explicit_fo
            ? "Panel traversal: Custom keyboard focus-order (overrides Panel Order)"
            : "Panel traversal: Automatic (follows View > Panel order)";
        const char *line2 = mzt_arena_printf(ui, "Active order: %s (hidden panes skipped)", ord_txt);

        gishur_box l1 = dlg_ed_box(bx + 12.0f, *io_y + 8.0f, text_w, 18.0f);
        gishur_box l2 = dlg_ed_box(bx + 12.0f, *io_y + 27.0f, text_w, 17.0f);
        mzt_emit_text(ui, elem++, &l1, mzt_arena_ellipsize(ui, line1, l1.width, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
        mzt_emit_text(ui, elem++, &l2, mzt_arena_ellipsize(ui, line2, l2.width, STYLE_CAPTION),
                      STYLE_CAPTION, th->text_secondary, false, false, bclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_INFO, &l1, DACT_NONE, 0, 1, line1, false, false);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_INFO, &l2, DACT_NONE, 1, 1, line2, false, false);

        if (explicit_fo) {
            gishur_box abtn = dlg_ed_box(bx + bw - btn_w - 12.0f, *io_y + 13.0f, btn_w, 26.0f);
            dlg_emit_btn_ex(ui, elem++, &abtn, "Follow Panel Order", false, false,
                            !d->kb_capturing && d->kb_conflict_idx < 0, bclip,
                            DACT_KB_FOCUS_ORDER_AUTO, 0, 0, true);
        }
        *io_y += banner_h + 8.0f;
    } else if (d->kb_tab == MZT_KB_SCOPE_EXPLORER) {
        const float banner_h = 40.0f;
        gishur_box hbox = dlg_ed_box(bx, *io_y, bw, banner_h);
        dlg_ed_card(ui, elem++, &hbox, th->border_subtle, bclip);
        gishur_box lb = dlg_ed_box(bx + 12.0f, *io_y, bw - 68.0f, banner_h);
        mzt_emit_text(ui, elem++, &lb, "Show keyboard hints in File explorer",
                      STYLE_SMALL_MEDIUM, th->text_primary, false, false, bclip);
        gishur_box sw = dlg_ed_box(bx + bw - 48.0f, *io_y + 10.0f, 36.0f, 20.0f);
        mzt_emit_adwaita_switch(ui, elem++, &sw, ui->kb.explorer_show_hints, false, bclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &sw, DACT_KB_SHOW_HINTS, 0, 0,
                                    "Show keyboard hints in File explorer",
                                    ui->kb.explorer_show_hints, true);
        *io_y += banner_h + 8.0f;
    }
    return elem;
}

static uint32_t dlg_emit_kb_chip_card(mzt_ui *ui, uint32_t elem, mzt_kb_scope sc,
                                      const mzt_kb_action_def *defs, int acnt,
                                      float bx, float chip_y, float bw, float chip_h,
                                      float by_end, uint16_t bclip) {
    if (acnt <= 0) {
        return elem;
    }
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    int sel = d->kb_selected_action;
    const mzt_kb_action_def *sdef = &defs[sel];
    bool custom = mzt_kb_action_is_customized(&ui->kb, sc, sdef->id);
    bool active_cap = d->kb_conflict_idx >= 0 || d->kb_capturing;

    gishur_box card = dlg_ed_box(bx, chip_y, bw, chip_h);
    dlg_ed_card(ui, elem++, &card, active_cap ? th->accent : th->border_subtle, bclip);

    float tag_w = custom ? 76.0f : 44.0f;
    gishur_box slbl = dlg_ed_box(bx + 12.0f, chip_y + 7.0f, bw - tag_w - 30.0f, 18.0f);
    mzt_emit_text(ui, elem++, &slbl, mzt_arena_ellipsize(ui, sdef->label, slbl.width, STYLE_SMALL_BOLD),
                  STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
    if (custom) {
        dlg_ed_pill(ui, elem++, bx + bw - tag_w - 12.0f, chip_y + 7.0f, tag_w, 18.0f,
                    th->info_bg, th->info_text, 0U, "Customized", bclip);
    } else {
        gishur_box plbl = dlg_ed_box(bx + bw - tag_w - 12.0f, chip_y + 8.0f, tag_w, 16.0f);
        mzt_emit_text(ui, elem++, &plbl, "Preset", STYLE_CAPTION, th->text_secondary, false, false, bclip);
    }

    float act_y = by_end - 32.0f;
    float mid_y = chip_y + 29.0f;
    float inner_x = bx + 12.0f;
    float inner_w = bw - 24.0f;

    if (active_cap) {
        char key[128];
        mzt_kb_format_seq(&d->kb_capture, key, sizeof(key));
        const char *prompt = d->kb_conflict_idx >= 0
            ? mzt_arena_printf(ui, "%s belongs to %s.", key, defs[d->kb_conflict_idx].label)
            : d->kb_capture.count > 0U ? mzt_arena_printf(ui, "%s, press the second key...", key)
            : d->kb_chord ? "Press the first key..." : "Press a key...";
        gishur_box callout = dlg_ed_box(inner_x, mid_y, inner_w, 34.0f);
        uint32_t c_bg = d->kb_conflict_idx >= 0 ? dlg_ed_warning_bg(th) : th->info_bg;
        uint32_t c_fg = d->kb_conflict_idx >= 0 ? th->status_warn : th->info_text;
        mzt_emit_fill(ui, elem, &callout, 6.0f, c_bg, bclip);
        gishur_box ptxt = dlg_ed_box(inner_x + 10.0f, mid_y, inner_w - 20.0f, 34.0f);
        mzt_emit_text(ui, elem++, &ptxt, mzt_arena_ellipsize(ui, prompt, ptxt.width, STYLE_SMALL_MEDIUM),
                      STYLE_SMALL_MEDIUM, c_fg, false, false, bclip);

        gishur_box bkeep = dlg_ed_box(inner_x, act_y, 74.0f, 24.0f);
        dlg_emit_btn(ui, elem++, &bkeep, d->kb_capturing ? "Stop" : "Keep", true, false, bclip,
                     DACT_KB_KEEP, sel, 0, true);
        if (d->kb_conflict_idx >= 0) {
            gishur_box bre = dlg_ed_box(inner_x + 80.0f, act_y, 100.0f, 24.0f);
            dlg_emit_btn(ui, elem++, &bre, "Reassign", false, false, bclip, DACT_KB_REASSIGN, sel, 0, true);
        }
        return elem;
    }

    mzt_key_seq seqs[MZT_KB_MAX_KEYS_PER_ACTION];
    int kcnt = mzt_kb_effective_keys(&ui->kb, sc, sdef->id, seqs, MZT_KB_MAX_KEYS_PER_ACTION);
    if (kcnt == 0) {
        gishur_box none = dlg_ed_box(inner_x, mid_y + 8.0f, inner_w, 20.0f);
        mzt_emit_text(ui, elem++, &none, "No shortcuts assigned. Use Add key or Add chord below.",
                      STYLE_SMALL, th->text_muted, false, false, bclip);
    } else {
        int cols = kcnt > 3 ? 3 : kcnt;
        float span = (inner_w + 6.0f) / (float)cols;
        for (int ki = 0; ki < kcnt; ++ki) {
            char kf[128];
            mzt_kb_format_seq(&seqs[ki], kf, sizeof(kf));
            gishur_box chb = dlg_ed_box(inner_x + span * (float)(ki % cols),
                                        mid_y + 26.0f * (float)(ki / cols),
                                        span - 6.0f, 23.0f);
            const char *label = mzt_arena_printf(ui, "%s  x",
                                                 mzt_arena_ellipsize(ui, kf, chb.width - 28.0f, STYLE_SMALL_MEDIUM));
            bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &chb);
            dlg_ed_keycap(ui, elem++, &chb, label, false, hov, bclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &chb, DACT_KB_UNBIND, sel, ki, label, false, true);
        }
    }

    bool room = kcnt < MZT_KB_MAX_KEYS_PER_ACTION;
    gishur_box badd = dlg_ed_box(inner_x, act_y, 74.0f, 24.0f);
    dlg_emit_btn_ex(ui, elem++, &badd, "Add key", false, false, room, bclip, DACT_KB_REBIND, sel, 0, true);
    gishur_box bchord = dlg_ed_box(inner_x + 80.0f, act_y, 90.0f, 24.0f);
    dlg_emit_btn_ex(ui, elem++, &bchord, "Add chord", false, false, room, bclip, DACT_KB_REBIND, sel, 1, true);
    gishur_box brst = dlg_ed_box(bx + bw - 128.0f, act_y, 116.0f, 24.0f);
    dlg_emit_btn_ex(ui, elem++, &brst, "Reset to preset", false, false, custom, bclip,
                    DACT_KB_RESET_ACTION, sel, 0, true);
    return elem;
}

static uint32_t dlg_emit_kb_editable_rows(mzt_ui *ui, uint32_t elem, const gishur_box *tbody,
                                          float act_col_w, const char *flt, uint16_t tbclip,
                                          float *io_ty, int *io_shown) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    mzt_kb_scope sc = (mzt_kb_scope)d->kb_tab;
    int acnt = 0;
    const mzt_kb_action_def *defs = mzt_kb_scope_actions(sc, &acnt);
    if (d->kb_selected_action < 0 || d->kb_selected_action >= acnt) {
        d->kb_selected_action = 0;
    }
    bool in_body = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, tbody);
    const char *last_grp = "";

    for (int i = 0; i < acnt; ++i) {
        char sc_txt[128];
        mzt_kb_format_action_keys(&ui->kb, sc, defs[i].id, sc_txt, sizeof(sc_txt));
        if (flt[0] != '\0' && !dlg_str_contains_ci(defs[i].label, flt) && !dlg_str_contains_ci(sc_txt, flt)) {
            continue;
        }
        if (defs[i].group != NULL && strcmp(defs[i].group, last_grp) != 0) {
            last_grp = defs[i].group;
            if (*io_ty + 24.0f >= tbody->y - 2.0f && *io_ty <= tbody->y + tbody->height + 2.0f) {
                gishur_box gb = dlg_ed_box(tbody->x, *io_ty, tbody->width, 24.0f);
                mzt_emit_fill(ui, elem, &gb, 0.0f, th->window_base, tbclip);
                mzt_emit_fill_xywh(ui, elem, tbody->x, *io_ty + 23.0f, tbody->width, 1.0f,
                                   0.0f, th->border_subtle, tbclip);
                gishur_box gtb = dlg_ed_box(tbody->x + 12.0f, *io_ty, tbody->width - 24.0f, 24.0f);
                mzt_emit_text(ui, elem++, &gtb, last_grp, STYLE_CAPTION_BOLD,
                              th->text_secondary, false, false, tbclip);
            }
            *io_ty += 24.0f;
        }
        bool sel = d->kb_selected_action == i;
        bool cap = d->kb_capturing && d->rebinding_idx == i;
        bool unassigned = sc_txt[0] == '\0' || strcasecmp(sc_txt, "Unassigned") == 0 ||
                          strcasecmp(sc_txt, "Unbound") == 0;
        const char *kdisp = cap ? "Press key..." : (unassigned ? "Not assigned" : sc_txt);
        const float rh = 28.0f;
        gishur_box rb = dlg_ed_box(tbody->x, *io_ty, tbody->width, rh);
        if (*io_ty + rh >= tbody->y - 2.0f && *io_ty <= tbody->y + tbody->height + 2.0f) {
            bool hov = in_body && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
            if (sel) {
                mzt_emit_fill(ui, elem, &rb, 0.0f, th->album_card_selected, tbclip);
                mzt_emit_fill_xywh(ui, elem, rb.x, *io_ty, 3.0f, rh, 0.0f, th->accent, tbclip);
            } else if (hov) {
                mzt_emit_fill(ui, elem, &rb, 0.0f, th->row_hover, tbclip);
            }
            mzt_emit_fill_xywh(ui, elem, tbody->x, *io_ty + rh - 1.0f, tbody->width, 1.0f,
                               0.0f, th->border_subtle, tbclip);
            gishur_box al = dlg_ed_box(tbody->x + 16.0f, *io_ty, act_col_w - 24.0f, rh);
            uint32_t astyle = sel ? STYLE_SMALL_BOLD : STYLE_SMALL;
            mzt_emit_text(ui, elem, &al, mzt_arena_ellipsize(ui, defs[i].label, al.width, astyle),
                          astyle, th->text_primary, false, false, tbclip);

            float key_x = tbody->x + act_col_w + 8.0f;
            float key_max_w = tbody->width - act_col_w - 22.0f;
            if (unassigned && !cap) {
                gishur_box kl = dlg_ed_box(key_x, *io_ty, key_max_w, rh);
                mzt_emit_text(ui, elem++, &kl, kdisp, STYLE_SMALL,
                              sel ? th->text_on_sel_secondary : th->text_muted, false, false, tbclip);
            } else {
                float pill_w = ceilf(mzt_measure_text_w(ui, kdisp, STYLE_SMALL_MEDIUM)) + 18.0f;
                if (pill_w > key_max_w) {
                    pill_w = key_max_w;
                }
                gishur_box kb = dlg_ed_box(key_x, *io_ty + 3.0f, pill_w, 22.0f);
                dlg_ed_keycap(ui, elem++, &kb, kdisp, cap, false, tbclip);
            }
            (void)dlg_hits_push_clipped_to(d, MZT_DHIT_ROW, &rb, tbody,
                                           DACT_KB_SELECT_ACTION, i, 0, defs[i].label, sel, true);
        }
        *io_ty += rh;
        (*io_shown)++;
    }
    return elem;
}

static uint32_t dlg_emit_kb_ref_rows(mzt_ui *ui, uint32_t elem, const gishur_box *tbody,
                                     float act_col_w, const char *flt, uint16_t tbclip,
                                     float *io_ty, int *io_shown) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    int rcnt = 0;
    const mzt_kb_ref_row *rows = d->kb_tab == 4 ? mzt_kb_search_reference(&rcnt)
        : (d->kb_tab == 5 ? mzt_kb_playlists_reference(&rcnt) : mzt_kb_global_reference(&rcnt));

    for (int i = 0; i < rcnt; ++i) {
        if (!mzt_reference_key_visible(ui, d->kb_tab, rows[i].key)) {
            continue;
        }
        if (rows[i].key == NULL || rows[i].key[0] == '\0') {
            if (*io_ty + 24.0f >= tbody->y - 2.0f && *io_ty <= tbody->y + tbody->height + 2.0f) {
                gishur_box gb = dlg_ed_box(tbody->x, *io_ty, tbody->width, 24.0f);
                mzt_emit_fill(ui, elem, &gb, 0.0f, th->window_base, tbclip);
                mzt_emit_fill_xywh(ui, elem, tbody->x, *io_ty + 23.0f, tbody->width, 1.0f,
                                   0.0f, th->border_subtle, tbclip);
                gishur_box gtb = dlg_ed_box(tbody->x + 12.0f, *io_ty, tbody->width - 24.0f, 24.0f);
                mzt_emit_text(ui, elem++, &gtb, rows[i].desc, STYLE_CAPTION_BOLD,
                              th->text_secondary, false, false, tbclip);
            }
            *io_ty += 24.0f;
            continue;
        }
        if (flt[0] != '\0' && !dlg_str_contains_ci(rows[i].desc, flt) && !dlg_str_contains_ci(rows[i].key, flt)) {
            continue;
        }
        const float rh = 26.0f;
        if (*io_ty + rh >= tbody->y - 2.0f && *io_ty <= tbody->y + tbody->height + 2.0f) {
            mzt_emit_fill_xywh(ui, elem, tbody->x, *io_ty + rh - 1.0f, tbody->width, 1.0f,
                               0.0f, th->border_subtle, tbclip);
            gishur_box al = dlg_ed_box(tbody->x + 16.0f, *io_ty, act_col_w - 24.0f, rh);
            mzt_emit_text(ui, elem, &al, mzt_arena_ellipsize(ui, rows[i].desc, al.width, STYLE_SMALL),
                          STYLE_SMALL, th->text_primary, false, false, tbclip);
            float key_x = tbody->x + act_col_w + 8.0f;
            float key_max_w = tbody->width - act_col_w - 22.0f;
            float pill_w = ceilf(mzt_measure_text_w(ui, rows[i].key, STYLE_SMALL_MEDIUM)) + 18.0f;
            if (pill_w > key_max_w) {
                pill_w = key_max_w;
            }
            gishur_box kb = dlg_ed_box(key_x, *io_ty + 2.0f, pill_w, 22.0f);
            dlg_ed_keycap(ui, elem++, &kb, rows[i].key, false, false, tbclip);
        }
        *io_ty += rh;
        (*io_shown)++;
    }
    return elem;
}

static uint32_t dlg_emit_kb_toolbar(mzt_ui *ui, uint32_t elem, bool is_editable,
                                    float bx, float y, float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const char *pnames[8];
    const char *plabels[8];
    int pcnt = is_editable ? mzt_kb_scope_profiles((mzt_kb_scope)d->kb_tab, pnames, plabels, 8) : 0;

    float right_x = bx + bw;
    if (pcnt > 1) {
        const char *cur_plbl = plabels[0];
        for (int p = 0; p < pcnt; ++p) {
            if (strcmp(ui->kb.scopes[d->kb_tab].profile, pnames[p]) == 0) {
                cur_plbl = plabels[p];
                break;
            }
        }
        float prof_w = bw >= 640.0f ? 210.0f : 156.0f;
        gishur_box pcmb = dlg_ed_box(right_x - prof_w, y, prof_w, 28.0f);
        dlg_emit_combo(ui, elem++, &pcmb, DCOMBO_KB_PROFILE, cur_plbl, true, bclip, DACT_KB_PROFILE, d->kb_tab, true);
        right_x -= prof_w + 8.0f;
        if (bw >= 680.0f) {
            gishur_box plbl = dlg_ed_box(right_x - 42.0f, y, 42.0f, 28.0f);
            mzt_emit_text(ui, elem++, &plbl, "Preset", STYLE_CAPTION, th->text_secondary, false, false, bclip);
            right_x -= 46.0f;
        }
    }

    float fk_w = 104.0f;
    gishur_box fkb = dlg_ed_box(right_x - fk_w, y, fk_w, 28.0f);
    dlg_emit_btn(ui, elem++, &fkb, d->kb_find_key_mode ? "Listening..." : "Find a key...",
                 d->kb_find_key_mode, d->kb_find_key_mode, bclip, DACT_KB_FIND_KEY, 0, 0, true);
    right_x -= fk_w + 8.0f;

    gishur_box fin = dlg_ed_box(bx, y, right_x - bx, 28.0f);
    dlg_ed_input(ui, elem++, &fin, 0,
                 d->kb_find_key_mode ? "Press a key to find..." : "Filter actions", MZT_IMG_NAV_SEARCH, bclip);
    return elem;
}

static uint32_t dlg_emit_keybindings_body(mzt_ui *ui, uint32_t elem, float bx, float by,
                                          float bw, float bh, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const float by_end = by + bh;
    static const char *const KB_TABS[7] = {
        "Navigation", "Queue", "Library", "File explorer", "Search", "Playlists", "Global"
    };

    float y = by + dlg_ed_tabs(ui, &elem, bx, by, bw, KB_TABS, 7, d->kb_tab, DACT_KB_TAB, bclip) + 10.0f;
    bool is_editable = d->kb_tab >= 0 && d->kb_tab < MZT_KB_SCOPE_COUNT;
    elem = dlg_emit_kb_toolbar(ui, elem, is_editable, bx, y, bw, bclip);
    y += 36.0f;

    elem = dlg_emit_kb_scope_banner(ui, elem, bx, &y, bw, bclip);

    const float chip_h = is_editable ? 114.0f : 0.0f;
    const float chip_y = by_end - chip_h;
    float tbl_h = fmaxf(44.0f, (is_editable ? (chip_y - 8.0f) : by_end) - y);
    if (is_editable && y + tbl_h > chip_y - 4.0f) {
        tbl_h = fmaxf(28.0f, chip_y - 4.0f - y);
    }

    gishur_box tbox = dlg_ed_box(bx, y, bw, tbl_h);
    dlg_ed_card(ui, elem++, &tbox, th->border_subtle, bclip);
    uint16_t tclip = mzt_push_clip_intersect(ui, &tbox, bclip);

    const float hdr_th = 26.0f;
    const float act_col_w = floorf(bw * 0.58f);
    mzt_emit_fill_xywh(ui, elem, tbox.x + 1.0f, tbox.y + 1.0f, tbox.width - 2.0f,
                       hdr_th - 1.0f, 0.0f, th->table_header_bg, tclip);
    mzt_emit_fill_xywh(ui, elem, tbox.x + 1.0f, tbox.y + hdr_th - 1.0f, tbox.width - 2.0f,
                       1.0f, 0.0f, th->border_subtle, tclip);
    gishur_box h0 = dlg_ed_box(tbox.x + 12.0f, tbox.y, act_col_w - 20.0f, hdr_th);
    gishur_box h1 = dlg_ed_box(tbox.x + act_col_w + 8.0f, tbox.y, tbox.width - act_col_w - 16.0f, hdr_th);
    mzt_emit_text(ui, elem, &h0, "Action", STYLE_CAPTION_BOLD, th->text_secondary, false, false, tclip);
    mzt_emit_text(ui, elem++, &h1, "Keys", STYLE_CAPTION_BOLD, th->text_secondary, false, false, tclip);

    gishur_box tbody = dlg_ed_box(tbox.x + 1.0f, tbox.y + hdr_th, tbox.width - 2.0f, tbl_h - hdr_th - 1.0f);
    uint16_t tbclip = mzt_push_clip_intersect(ui, &tbody, tclip);
    const char *flt = p6_text_input_text(&d->inputs[0]);
    float ty = tbody.y - (float)d->scroll_y;
    float ty0 = ty;
    int shown = 0;

    if (is_editable) {
        elem = dlg_emit_kb_editable_rows(ui, elem, &tbody, act_col_w, flt, tbclip, &ty, &shown);
    } else {
        elem = dlg_emit_kb_ref_rows(ui, elem, &tbody, act_col_w, flt, tbclip, &ty, &shown);
    }
    if (shown == 0 && flt[0] != '\0') {
        gishur_box emp = dlg_ed_box(tbody.x + 16.0f, tbody.y + 12.0f, tbody.width - 32.0f, 22.0f);
        mzt_emit_text(ui, elem++, &emp, "No shortcuts match that filter.",
                      STYLE_SMALL, th->text_muted, false, false, tbclip);
    }

    double kb_ch = (double)(ty - ty0);
    d->max_scroll = kb_ch > (double)tbody.height ? (kb_ch - (double)tbody.height + 6.0) : 0.0;
    if (d->scroll_y > d->max_scroll) {
        d->scroll_y = d->max_scroll;
    }
    if (d->scroll_y < 0.0) {
        d->scroll_y = 0.0;
    }
    mzt_emit_overlay_scrollbar_ex(ui, &d->sb, &tbody, d->scroll_y, d->max_scroll,
                                  (double)tbody.height, ID_DLG_BODY, tbclip, true);

    if (is_editable) {
        int acnt = 0;
        const mzt_kb_action_def *defs = mzt_kb_scope_actions((mzt_kb_scope)d->kb_tab, &acnt);
        elem = dlg_emit_kb_chip_card(ui, elem, (mzt_kb_scope)d->kb_tab, defs, acnt,
                                     bx, chip_y, bw, chip_h, by_end, bclip);
    }
    return elem;
}
