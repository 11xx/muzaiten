/* Classic-styled dialog bodies and footers for Artwork Cache, Playback Resume,
 * Audio Analysis, Radio Customization, and Track Info Settings. */

static gishur_box rdlg_box(float x, float y, float w, float h) {
    return (gishur_box){
        .x = x,
        .y = y,
        .width = w,
        .height = h,
        .attach = gishur_attach_idx_invalid(),
        .flags = 0U,
    };
}

static uint32_t rdlg_card_border(const mzt_theme *th) {
    return th->is_dark ? th->btn_border : th->hairline_dark;
}

static float rdlg_emit_section_bar(mzt_ui *ui, uint32_t *elem, float x, float y, float w,
                                   const char *title, const char *hint, bool hint_accent,
                                   uint16_t clip) {
    const mzt_theme *th = ui->theme;
    float title_w = w;
    if (hint != NULL && hint[0] != '\0') {
        float hw = mzt_measure_text_w(ui, hint, STYLE_CAPTION) + 6.0f;
        float max_hw = w * 0.55f;
        if (hw > max_hw) {
            hw = max_hw;
        }
        gishur_box hb = rdlg_box(x + w - hw, y + 1.0f, hw, 17.0f);
        mzt_emit_text(ui, (*elem)++, &hb, mzt_arena_ellipsize(ui, hint, hw, STYLE_CAPTION),
                      STYLE_CAPTION, hint_accent ? th->accent : th->text_secondary,
                      false, true, clip);
        title_w = w - hw - 8.0f;
    }
    if (title_w < 40.0f) {
        title_w = 40.0f;
    }
    gishur_box tb = rdlg_box(x, y, title_w, 18.0f);
    mzt_emit_text(ui, (*elem)++, &tb, mzt_arena_ellipsize(ui, title, title_w, STYLE_BODY_BOLD),
                  STYLE_BODY_BOLD, th->text_primary, false, false, clip);
    return y + 22.0f;
}

static void rdlg_emit_card_bg(mzt_ui *ui, uint32_t *elem, const gishur_box *card, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    mzt_emit_fill(ui, *elem, card, 8.0f, th->surface_content, clip);
    mzt_emit_border(ui, (*elem)++, card, 8.0f, 1.0f, rdlg_card_border(th), clip);
}

static void rdlg_emit_divider(mzt_ui *ui, uint32_t *elem, float x, float y, float w, uint16_t clip) {
    mzt_emit_fill_xywh(ui, (*elem)++, x + 1.0f, y, w - 2.0f, 1.0f, 0.0f, ui->theme->border_subtle, clip);
}

static void rdlg_emit_progress_bar(mzt_ui *ui, uint32_t *elem, float x, float y, float w, float h,
                                   float frac, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    float clamped = frac < 0.0f ? 0.0f : (frac > 1.0f ? 1.0f : frac);
    float rad = h * 0.5f;
    mzt_emit_fill_xywh(ui, *elem, x, y, w, h, rad, th->slider_trough, clip);
    if (clamped > 0.001f) {
        float fw = w * clamped;
        if (fw < h) {
            fw = fminf(w, h);
        }
        mzt_emit_fill_xywh(ui, (*elem)++, x, y, fw, h, rad, th->accent, clip);
    } else {
        (*elem)++;
    }
}

static float rdlg_emit_callout(mzt_ui *ui, uint32_t *elem, float x, float y, float w,
                               const char *msg, bool is_error, bool is_warn, uint16_t clip) {
    if (msg == NULL || msg[0] == '\0') {
        return y;
    }
    const mzt_theme *th = ui->theme;
    float text_x = x + (is_warn ? 32.0f : 12.0f);
    float text_w = w - (is_warn ? 44.0f : 24.0f);
    size_t len = strlen(msg);
    size_t l1 = len;
    size_t l2 = len;
    bool two_lines = mzt_wrap_two_lines(ui, msg, len, text_w, STYLE_SMALL, &l1, &l2) && l2 < len;
    float box_h = two_lines ? 44.0f : 30.0f;
    gishur_box box = rdlg_box(x, y, w, box_h);
    uint32_t bg = is_error ? th->err_bg : (is_warn ? (th->is_dark ? MZT_RGBA(66, 54, 34, 255)
                                                                  : MZT_RGBA(255, 245, 223, 255))
                                                   : th->info_bg);
    uint32_t bd = is_error ? th->err_red : (is_warn ? th->status_warn : th->border_subtle);
    uint32_t fg = is_error ? th->err_text : (is_warn ? th->text_primary : th->info_text);
    mzt_emit_fill(ui, *elem, &box, 7.0f, bg, clip);
    mzt_emit_border(ui, (*elem)++, &box, 7.0f, 1.0f, bd, clip);
    if (is_warn) {
        gishur_box badge = rdlg_box(x + 10.0f, floorf(y + (box_h - 16.0f) * 0.5f), 16.0f, 16.0f);
        mzt_emit_fill(ui, *elem, &badge, 8.0f, th->status_warn, clip);
        mzt_emit_text(ui, (*elem)++, &badge, "!", STYLE_CAPTION_BOLD,
                      th->text_on_accent, true, false, clip);
    }
    float used_h = 0.0f;
    float ty = two_lines ? (y + 5.0f) : (y + 7.0f);
    dlg_emit_wrapped_2lines(ui, (*elem)++, text_x, ty, text_w, msg, STYLE_SMALL, fg, 17.0f, clip, &used_h);
    return y + box_h + 8.0f;
}

static void rdlg_emit_fact_strip(mzt_ui *ui, uint32_t *elem, float x, float y, float w, float h,
                                 int count, const char *const *labels, const char *const *values,
                                 const uint32_t *val_colors, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    float col_w = w / (float)count;
    for (int i = 0; i < count; ++i) {
        float cx = x + col_w * (float)i;
        float cw = (i + 1 == count) ? (x + w - cx) : col_w;
        if (i > 0) {
            mzt_emit_fill_xywh(ui, *elem, cx, y + 8.0f, 1.0f, h - 16.0f, 0.0f, th->border_subtle, clip);
        }
        gishur_box lb = rdlg_box(cx + 6.0f, y + 6.0f, cw - 12.0f, 14.0f);
        gishur_box vb = rdlg_box(cx + 6.0f, y + 22.0f, cw - 12.0f, 18.0f);
        uint32_t vc = (val_colors != NULL && val_colors[i] != 0U) ? val_colors[i] : th->text_primary;
        mzt_emit_text(ui, *elem, &lb, mzt_arena_ellipsize(ui, labels[i], lb.width, STYLE_CAPTION),
                      STYLE_CAPTION, th->text_secondary, true, false, clip);
        mzt_emit_text(ui, (*elem)++, &vb, mzt_arena_ellipsize(ui, values[i], vb.width, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, vc, true, false, clip);
    }
}

static void rdlg_emit_row_labels(mzt_ui *ui, uint32_t *elem, float x, float y, float w, float h,
                                 const char *label, const char *sub, bool enabled, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    uint32_t primary = enabled ? th->text_primary : th->text_muted;
    uint32_t secondary = enabled ? th->text_secondary : th->text_muted;
    if (sub != NULL && sub[0] != '\0') {
        float ty = floorf(y + (h - 30.0f) * 0.5f);
        gishur_box lb = rdlg_box(x, ty, w, 16.0f);
        gishur_box sb = rdlg_box(x, ty + 16.0f, w, 14.0f);
        mzt_emit_text(ui, *elem, &lb, mzt_arena_ellipsize(ui, label, w, STYLE_SMALL_MEDIUM),
                      STYLE_SMALL_MEDIUM, primary, false, false, clip);
        mzt_emit_text(ui, (*elem)++, &sb, mzt_arena_ellipsize(ui, sub, w, STYLE_CAPTION),
                      STYLE_CAPTION, secondary, false, false, clip);
    } else {
        gishur_box lb = rdlg_box(x, y, w, h);
        mzt_emit_text(ui, (*elem)++, &lb, mzt_arena_ellipsize(ui, label, w, STYLE_SMALL_MEDIUM),
                      STYLE_SMALL_MEDIUM, primary, false, false, clip);
    }
}

static void rdlg_emit_switch_row(mzt_ui *ui, uint32_t *elem, float x, float y, float w, float h,
                                 const char *label, const char *sub, bool checked, bool enabled,
                                 uint16_t clip, int action_id, int index) {
    const mzt_theme *th = ui->theme;
    gishur_box row = rdlg_box(x, y, w, h);
    bool hov = enabled && !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &row);
    if (hov) {
        gishur_box hi = rdlg_box(x + 2.0f, y + 1.0f, w - 4.0f, h - 2.0f);
        mzt_emit_fill(ui, *elem, &hi, 6.0f, th->row_hover, clip);
    }
    rdlg_emit_row_labels(ui, elem, x + 12.0f, y, w - 68.0f, h, label, sub, enabled, clip);
    gishur_box sw = rdlg_box(x + w - 48.0f, floorf(y + (h - 20.0f) * 0.5f), 36.0f, 20.0f);
    mzt_emit_adwaita_switch(ui, (*elem)++, &sw, checked && enabled, false, clip);
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_TOGGLE, &row, action_id, index, 0,
                                label, checked, enabled);
}

static void rdlg_emit_stepper(mzt_ui *ui, uint32_t *elem, const gishur_box *b,
                              const char *a11y_name, const char *val_str,
                              bool dec_en, bool inc_en, uint16_t clip,
                              int dec_act, int inc_act, int idx) {
    const mzt_theme *th = ui->theme;
    bool any_en = dec_en || inc_en;
    float bw = 26.0f;
    float vw_in = b->width > (bw * 2.0f + 4.0f) ? (b->width - bw * 2.0f) : 34.0f;
    gishur_box bm = rdlg_box(b->x, b->y, bw, b->height);
    gishur_box bv = rdlg_box(b->x + bw, b->y, vw_in, b->height);
    gishur_box bp = rdlg_box(b->x + b->width - bw, b->y, bw, b->height);
    bool hov_m = dec_en && !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bm);
    bool hov_p = inc_en && !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bp);

    mzt_emit_fill(ui, *elem, b, 6.0f, any_en ? th->input_bg : th->window_base, clip);
    if (hov_m) {
        mzt_emit_fill(ui, *elem, &bm, 5.0f, th->row_hover, clip);
    }
    if (hov_p) {
        mzt_emit_fill(ui, *elem, &bp, 5.0f, th->row_hover, clip);
    }
    mzt_emit_border(ui, *elem, b, 6.0f, 1.0f, any_en ? th->btn_border : th->border_subtle, clip);
    mzt_emit_fill_xywh(ui, *elem, b->x + bw, b->y + 1.0f, 1.0f, b->height - 2.0f, 0.0f, th->border_subtle, clip);
    mzt_emit_fill_xywh(ui, *elem, b->x + b->width - bw, b->y + 1.0f, 1.0f,
                       b->height - 2.0f, 0.0f, th->border_subtle, clip);

    mzt_emit_text(ui, *elem, &bm, "-", STYLE_SMALL_BOLD,
                  dec_en ? th->text_primary : th->text_muted, true, false, clip);
    mzt_emit_text(ui, *elem, &bv, mzt_arena_ellipsize(ui, val_str, vw_in - 6.0f, STYLE_SMALL_MEDIUM),
                  STYLE_SMALL_MEDIUM, any_en ? th->text_primary : th->text_muted, true, false, clip);
    mzt_emit_text(ui, (*elem)++, &bp, "+", STYLE_SMALL_BOLD,
                  inc_en ? th->text_primary : th->text_muted, true, false, clip);

    const char *dec_lbl = (a11y_name != NULL && a11y_name[0] != '\0')
        ? mzt_arena_printf(ui, "Decrease %s", a11y_name) : "-";
    const char *inc_lbl = (a11y_name != NULL && a11y_name[0] != '\0')
        ? mzt_arena_printf(ui, "Increase %s", a11y_name) : "+";
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_BTN, &bm, dec_act, idx, -1, dec_lbl, false, dec_en);
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_BTN, &bp, inc_act, idx, 1, inc_lbl, false, inc_en);
}

static void rdlg_emit_stepper_row(mzt_ui *ui, uint32_t *elem, float x, float y, float w, float h,
                                  const char *label, const char *sub, const char *val_str,
                                  float step_w, bool dec_en, bool inc_en, uint16_t clip,
                                  int dec_act, int inc_act, int idx) {
    float lw = w - step_w - 34.0f;
    if (lw < 60.0f) {
        lw = 60.0f;
    }
    rdlg_emit_row_labels(ui, elem, x + 12.0f, y, lw, h, label, sub, dec_en || inc_en, clip);
    gishur_box sb = rdlg_box(x + w - 12.0f - step_w, floorf(y + (h - 28.0f) * 0.5f), step_w, 28.0f);
    rdlg_emit_stepper(ui, elem, &sb, label, val_str, dec_en, inc_en, clip, dec_act, inc_act, idx);
}

static void rdlg_emit_segmented(mzt_ui *ui, uint32_t *elem, const gishur_box *b,
                                int count, const char *const *labels, int selected, bool enabled,
                                uint16_t clip, int action_id, int base_idx, bool aux_mode) {
    const mzt_theme *th = ui->theme;
    mzt_emit_fill(ui, *elem, b, 7.0f, th->btn_normal, clip);
    mzt_emit_border(ui, (*elem)++, b, 7.0f, 1.0f, th->border_subtle, clip);

    float pad = 3.0f;
    float gap = 2.0f;
    float seg_w = (b->width - pad * 2.0f - gap * (float)(count - 1)) / (float)count;
    float seg_h = b->height - pad * 2.0f;
    uint32_t active_bg = th->is_dark ? th->tab_active_bg : th->surface_content;
    uint32_t active_bd = th->is_dark ? th->tab_active_border : th->btn_border;
    uint32_t active_fg = enabled ? th->text_primary : th->text_muted;

    for (int i = 0; i < count; ++i) {
        float sx = b->x + pad + (seg_w + gap) * (float)i;
        float sw = (i + 1 == count) ? (b->x + b->width - pad - sx) : seg_w;
        gishur_box sb = rdlg_box(sx, b->y + pad, sw, seg_h);
        bool is_sel = (i == selected);
        bool hov = enabled && !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &sb);
        if (is_sel) {
            mzt_emit_fill(ui, *elem, &sb, 5.0f, enabled ? active_bg : th->window_base, clip);
            mzt_emit_border(ui, *elem, &sb, 5.0f, 1.0f, enabled ? active_bd : th->border_subtle, clip);
        } else if (hov) {
            mzt_emit_fill(ui, *elem, &sb, 5.0f, th->row_hover, clip);
        }
        uint32_t fg = is_sel ? active_fg : (enabled ? (hov ? th->text_primary : th->text_secondary) : th->text_muted);
        mzt_emit_text(ui, (*elem)++, &sb, labels[i],
                      is_sel ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, fg, true, false, clip);
        int hit_idx = aux_mode ? base_idx : i;
        int hit_aux = aux_mode ? (i + 1) : 0;
        (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_BTN, &sb, action_id, hit_idx, hit_aux,
                                    labels[i], is_sel, enabled);
    }
}

static void rdlg_emit_segmented_row(mzt_ui *ui, uint32_t *elem, float x, float y, float w, float h,
                                    const char *label, const char *sub, float seg_w, int count,
                                    const char *const *labels, int selected, bool enabled,
                                    uint16_t clip, int action_id, int base_idx, bool aux_mode) {
    float lw = w - seg_w - 34.0f;
    if (lw < 60.0f) {
        lw = 60.0f;
    }
    rdlg_emit_row_labels(ui, elem, x + 12.0f, y, lw, h, label, sub, enabled, clip);
    gishur_box sb = rdlg_box(x + w - 12.0f - seg_w, floorf(y + (h - 28.0f) * 0.5f), seg_w, 28.0f);
    rdlg_emit_segmented(ui, elem, &sb, count, labels, selected, enabled, clip, action_id, base_idx, aux_mode);
}

static const char *rdlg_fmt_bytes_mib(mzt_ui *ui, int64_t bytes) {
    if (bytes <= 0) {
        return "0 MiB";
    }
    if (bytes < 1024LL * 1024LL) {
        int64_t kib = (bytes + 512LL) / 1024LL;
        if (kib < 1) {
            kib = 1;
        }
        return mzt_arena_printf(ui, "%lld KiB", (long long)kib);
    }
    return mzt_arena_printf(ui, "%lld MiB", (long long)(bytes / (1024LL * 1024LL)));
}

static const char *rdlg_fmt_elapsed(mzt_ui *ui, double secs) {
    if (secs < 0.0) {
        secs = 0.0;
    }
    long total = (long)(secs + 0.5);
    if (total >= 3600L) {
        return mzt_arena_printf(ui, "%ldh %02ldm", total / 3600L, (total % 3600L) / 60L);
    }
    if (total >= 60L) {
        return mzt_arena_printf(ui, "%ldm %02lds", total / 60L, total % 60L);
    }
    return mzt_arena_printf(ui, "%ld s", total);
}

static float rdlg_emit_artwork_cache(mzt_ui *ui, const mzt_ipc_state *ipc,
                                     float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_artwork_cache_info *ac = ipc != NULL ? &ipc->artwork_cache : NULL;
    int64_t rec_mib = (ac != NULL && ac->recommended_budget_bytes > 0)
        ? (ac->recommended_budget_bytes / (1024LL * 1024LL)) : 512;
    int album_cnt = (ipc != NULL && ipc->lib_album_total > 0) ? ipc->lib_album_total
        : (ui->catalog.album_count > 0 ? ui->catalog.album_count : 248);
    int cover_px = ui->layout.albums_art_size > 0 ? ui->layout.albums_art_size : 176;

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Cache usage",
                              ac != NULL && ac->loaded ? (ac->persistent ? "On disk" : "Session cache") : "Loading...",
                              false, clip);
    const char *desc = mzt_arena_printf(
        ui, "Holds every album at %d px plus art for the 64 most recently played albums.", cover_px);
    size_t dlen = strlen(desc);
    size_t dl1 = dlen;
    size_t dl2 = dlen;
    bool desc_two = mzt_wrap_two_lines(ui, desc, dlen, bw - 24.0f, STYLE_CAPTION, &dl1, &dl2) && dl2 < dlen;
    float desc_row_h = desc_two ? 40.0f : 28.0f;
    float c1_h = 48.0f + desc_row_h;
    gishur_box c1 = rdlg_box(bx, y, bw, c1_h);
    rdlg_emit_card_bg(ui, elem, &c1, clip);

    const char *flabels[4] = {"Cached covers", "Disk usage", "Library albums", "Recommended"};
    const char *fvals[4] = {
        mzt_arena_printf(ui, "%d", ac != NULL ? ac->entry_count : 0),
        rdlg_fmt_bytes_mib(ui, ac != NULL ? ac->disk_bytes : 0),
        mzt_arena_printf(ui, "%d", album_cnt),
        mzt_arena_printf(ui, "%lld MiB", (long long)rec_mib),
    };
    rdlg_emit_fact_strip(ui, elem, bx, y, bw, 48.0f, 4, flabels, fvals, NULL, clip);
    rdlg_emit_divider(ui, elem, bx, y + 48.0f, bw, clip);
    float desc_used = 0.0f;
    dlg_emit_wrapped_2lines(ui, (*elem)++, bx + 12.0f, y + 54.0f, bw - 24.0f, desc,
                            STYLE_CAPTION, th->text_secondary, 15.0f, clip, &desc_used);
    y += c1_h + 12.0f;

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Storage budget",
                              d->art_budget_dirty ? "Unsaved, click OK" : "Saved on OK",
                              d->art_budget_dirty, clip);
    gishur_box c2 = rdlg_box(bx, y, bw, 48.0f);
    rdlg_emit_card_bg(ui, elem, &c2, clip);

    float auto_w = 84.0f;
    float step_w = 132.0f;
    float lbl_w = bw - 24.0f - auto_w - step_w - 16.0f;
    if (lbl_w < 90.0f) {
        lbl_w = 90.0f;
    }
    const char *sub = d->art_budget_mib > 0
        ? "Fixed limit (minimum 64 MiB)"
        : "Follows recommendation automatically";
    rdlg_emit_row_labels(ui, elem, bx + 12.0f, y, lbl_w, 48.0f, "Budget", sub, true, clip);
    gishur_box bstp = rdlg_box(bx + bw - 12.0f - auto_w - 8.0f - step_w, y + 10.0f, step_w, 28.0f);
    const char *bval = d->art_budget_mib > 0 ? mzt_arena_printf(ui, "%d MiB", d->art_budget_mib) : "Auto";
    rdlg_emit_stepper(ui, elem, &bstp, "Cache budget", bval,
                      d->art_budget_mib > 0, d->art_budget_mib < 16384,
                      clip, DACT_ART_BUDGET_DEC, DACT_ART_BUDGET_INC, 0);
    gishur_box brec = rdlg_box(bx + bw - 12.0f - auto_w, y + 10.0f, auto_w, 28.0f);
    dlg_emit_btn_ex(ui, (*elem)++, &brec, "Use Auto", false, false, d->art_budget_mib > 0,
                    clip, DACT_ART_BUDGET_RECOMMENDED, 0, 0, true);
    y += 56.0f;

    if (d->art_budget_mib > 0 && d->art_budget_mib < (int)rec_mib) {
        y = rdlg_emit_callout(
            ui, elem, bx, y, bw,
            "Below the recommendation. Covers that do not fit regenerate while scrolling.",
            false, true, clip);
    }
    return y;
}

static void rdlg_emit_artwork_footer(mzt_ui *ui, const mzt_ipc_state *ipc,
                                     float lx, float *rx, float fy, float fh, uint32_t *elem) {
    bool can_clear = ipc != NULL && (ipc->artwork_cache.entry_count > 0 || ipc->artwork_cache.disk_bytes > 0);
    gishur_box bclr = rdlg_box(lx, fy, 102.0f, fh);
    dlg_emit_btn_ex(ui, (*elem)++, &bclr, "Clear Cache", false, false, can_clear,
                    0U, DACT_ART_CLEAR, 0, 0, false);
    gishur_box bok = rdlg_box(*rx - 74.0f, fy, 74.0f, fh);
    dlg_emit_btn(ui, (*elem)++, &bok, "OK", true, false, 0U, DACT_ART_BUDGET_SAVE, 0, 0, false);
    *rx -= 82.0f;
    gishur_box bcan = rdlg_box(*rx - 76.0f, fy, 76.0f, fh);
    dlg_emit_close_btn(ui, (*elem)++, &bcan, "Cancel");
    *rx -= 76.0f;
}

static float rdlg_emit_resume_saved_card(mzt_ui *ui, const mzt_playback_resume *pr,
                                         float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    gishur_box card = rdlg_box(bx, y, bw, 64.0f);
    rdlg_emit_card_bg(ui, elem, &card, clip);

    char pos_s[32] = "0:00";
    char dur_s[32] = "0:00";
    mzt_format_duration(pr->position_sec, pos_s);
    mzt_format_duration(pr->duration_sec, dur_s);
    float frac = pr->duration_sec > 0.01 ? (float)(pr->position_sec / pr->duration_sec) : 0.0f;

    const char *qinfo = pr->queue_count > 0
        ? mzt_arena_printf(ui, "Track %d of %d", pr->queue_index + 1, pr->queue_count) : "";
    float qw = qinfo[0] != '\0' ? (mzt_measure_text_w(ui, qinfo, STYLE_CAPTION) + 8.0f) : 0.0f;
    const char *title = pr->title[0] != '\0' ? pr->title : "Saved track";
    const char *headline = pr->artist[0] != '\0'
        ? mzt_arena_printf(ui, "%s · %s", title, pr->artist) : title;
    gishur_box hb = rdlg_box(bx + 12.0f, y + 8.0f, bw - 24.0f - qw, 16.0f);
    mzt_emit_text(ui, (*elem)++, &hb, mzt_arena_ellipsize(ui, headline, hb.width, STYLE_SMALL_BOLD),
                  STYLE_SMALL_BOLD, th->text_primary, false, false, clip);
    if (qw > 0.0f) {
        gishur_box qb = rdlg_box(bx + bw - 12.0f - qw, y + 9.0f, qw, 14.0f);
        mzt_emit_text(ui, (*elem)++, &qb, qinfo, STYLE_CAPTION, th->text_secondary, false, true, clip);
    }

    rdlg_emit_progress_bar(ui, elem, bx + 12.0f, y + 31.0f, bw - 24.0f, 5.0f, frac, clip);

    const char *left_s = mzt_arena_printf(ui, "Saved: %s (%s / %s)", title, pos_s, dur_s);
    const char *right_s = d->resume_restore_startup ? "Resumes on launch" : "Ready on Play";
    float rw = mzt_measure_text_w(ui, right_s, STYLE_CAPTION) + 8.0f;
    gishur_box lb = rdlg_box(bx + 12.0f, y + 42.0f, bw - 24.0f - rw, 14.0f);
    gishur_box rb = rdlg_box(bx + bw - 12.0f - rw, y + 42.0f, rw, 14.0f);
    mzt_emit_text(ui, (*elem)++, &lb, mzt_arena_ellipsize(ui, left_s, lb.width, STYLE_CAPTION),
                  STYLE_CAPTION, th->text_secondary, false, false, clip);
    mzt_emit_text(ui, (*elem)++, &rb, right_s, STYLE_CAPTION, th->text_secondary, false, true, clip);
    return y + 72.0f;
}

static float rdlg_emit_playback_resume(mzt_ui *ui, const mzt_ipc_state *ipc,
                                       float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_playback_resume *pr = ipc != NULL ? &ipc->playback_resume : NULL;

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Resume",
                              d->resume_draft_dirty ? "Unsaved, click OK" : "Saved on OK",
                              d->resume_draft_dirty, clip);
    gishur_box c1 = rdlg_box(bx, y, bw, 68.0f);
    rdlg_emit_card_bg(ui, elem, &c1, clip);
    rdlg_emit_switch_row(ui, elem, bx, y, bw, 34.0f, "Save current track position", NULL,
                         d->resume_save_pos, true, clip, DACT_RESUME_TOGGLE_SAVE, 0);
    rdlg_emit_divider(ui, elem, bx, y + 34.0f, bw, clip);
    rdlg_emit_switch_row(ui, elem, bx, y + 34.0f, bw, 34.0f, "Restore playback state on startup", NULL,
                         d->resume_restore_startup, true, clip, DACT_RESUME_TOGGLE_START, 0);
    y += 72.0f;

    gishur_box note = rdlg_box(bx + 2.0f, y, bw - 4.0f, 16.0f);
    mzt_emit_text(ui, (*elem)++, &note,
                  mzt_arena_ellipsize(ui, "Service tracks wait for Play. Local files can resume playing.",
                                      note.width, STYLE_CAPTION),
                  STYLE_CAPTION, th->text_secondary, false, false, clip);
    y += 22.0f;

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Saved queues", NULL, false, clip);
    float c2_h = 64.0f + (d->resume_unlimited[0] ? 0.0f : 34.0f) + (d->resume_unlimited[1] ? 0.0f : 34.0f);
    gishur_box c2 = rdlg_box(bx, y, bw, c2_h);
    rdlg_emit_card_bg(ui, elem, &c2, clip);
    float ry = y;
    for (int k = 0; k < 2; ++k) {
        if (k > 0) {
            rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
        }
        const char *ulbl = k == 0 ? "Unlimited saved queues" : "Unlimited saved radio queues";
        rdlg_emit_switch_row(ui, elem, bx, ry, bw, 32.0f, ulbl, NULL,
                             d->resume_unlimited[k], true, clip, DACT_RESUME_UNLIMITED, k);
        ry += 32.0f;
        if (!d->resume_unlimited[k]) {
            rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
            const char *llbl = k == 0 ? "Saved queue limit" : "Saved radio queue limit";
            rdlg_emit_stepper_row(ui, elem, bx, ry, bw, 34.0f, llbl, NULL,
                                  mzt_arena_printf(ui, "%d queues", d->resume_limits[k]),
                                  136.0f, d->resume_limits[k] > 1, d->resume_limits[k] < 10000,
                                  clip, DACT_RESUME_LIMIT, DACT_RESUME_LIMIT, k);
            ry += 34.0f;
        }
    }
    y += c2_h + 10.0f;

    if (pr != NULL && pr->available) {
        y = rdlg_emit_resume_saved_card(ui, pr, bx, y, bw, clip, elem);
    }
    return y;
}

static void rdlg_emit_resume_footer(mzt_ui *ui, const mzt_ipc_state *ipc,
                                    float lx, float *rx, float fy, float fh, uint32_t *elem) {
    if (ipc != NULL && ipc->playback_resume.available) {
        gishur_box bres = rdlg_box(lx, fy, 102.0f, fh);
        dlg_emit_btn(ui, (*elem)++, &bres, "Resume now", false, false, 0U, DACT_RESUME_APPLY, 0, 0, false);
    }
    gishur_box bok = rdlg_box(*rx - 74.0f, fy, 74.0f, fh);
    dlg_emit_btn(ui, (*elem)++, &bok, "OK", true, false, 0U, DACT_RESUME_OK, 0, 0, false);
    *rx -= 82.0f;
    gishur_box bcan = rdlg_box(*rx - 76.0f, fy, 76.0f, fh);
    dlg_emit_close_btn(ui, (*elem)++, &bcan, "Cancel");
    *rx -= 76.0f;
}

static float rdlg_emit_analysis_overview(mzt_ui *ui, const mzt_analysis_status *as,
                                         float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_theme *th = ui->theme;
    const bool loaded = as != NULL && as->loaded;
    const char *status = !loaded ? "Loading..."
        : (as->message[0] ? as->message : (as->available ? "Ready" : "Unavailable"));

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Analysis status", status,
                              loaded && as->running, clip);
    gishur_box card = rdlg_box(bx, y, bw, 130.0f);
    rdlg_emit_card_bg(ui, elem, &card, clip);

    const char *flabels[4] = {"Analyzed", "Pending", "Failed", "Elapsed"};
    const char *fvals[4] = {
        loaded ? mzt_arena_printf(ui, "%d / %d", as->analyzed, as->total) : "-",
        loaded ? mzt_arena_printf(ui, "%d", as->pending) : "-",
        loaded ? mzt_arena_printf(ui, "%d", as->failed) : "-",
        loaded ? rdlg_fmt_elapsed(ui, as->elapsed_secs) : "-",
    };
    uint32_t fcols[4] = {0U, 0U, (loaded && as->failed > 0) ? th->err_text : 0U, 0U};
    rdlg_emit_fact_strip(ui, elem, bx, y, bw, 46.0f, 4, flabels, fvals, fcols, clip);

    float progress = loaded ? (float)fmin(fmax(as->progress, 0.0), 1.0) : 0.0f;
    rdlg_emit_progress_bar(ui, elem, bx + 12.0f, y + 51.0f, bw - 68.0f, 6.0f, progress, clip);
    gishur_box pct = rdlg_box(bx + bw - 50.0f, y + 46.0f, 38.0f, 16.0f);
    mzt_emit_text(ui, (*elem)++, &pct, mzt_arena_printf(ui, "%d%%", (int)(progress * 100.0f + 0.5f)),
                  STYLE_CAPTION_BOLD, th->text_secondary, false, true, clip);

    rdlg_emit_divider(ui, elem, bx, y + 66.0f, bw, clip);
    float col_w = (bw - 32.0f) * 0.5f;
    float lx = bx + 12.0f;
    float rx_col = bx + 20.0f + col_w;
    float gy = y + 71.0f;
    const char *phase = loaded && as->phase[0] ? as->phase : (loaded && as->running ? "Running" : "Idle");
    const char *prov = loaded && as->provider[0] ? as->provider : "-";
    const char *model = loaded && as->embedding_model[0] ? as->embedding_model : "-";
    const char *groups = loaded ? mzt_arena_printf(ui, "%d", as->embedded_groups) : "-";
    const char *dsp = loaded ? mzt_arena_printf(ui, "%s (exp. %s)",
                                                as->dsp_version[0] ? as->dsp_version : "-",
                                                as->expected_dsp_version[0] ? as->expected_dsp_version : "-") : "-";
    const char *maint = !loaded ? "-" : (as->index_maintenance_running ? "Running" : "Idle");

    dlg_emit_kv_row(ui, (*elem)++, lx, gy, col_w, 72.0f, "Phase", phase, clip);
    dlg_emit_kv_row(ui, (*elem)++, rx_col, gy, col_w, 76.0f, "Provider", prov, clip);
    gy += 19.0f;
    dlg_emit_kv_row(ui, (*elem)++, lx, gy, col_w, 72.0f, "Model", model, clip);
    dlg_emit_kv_row(ui, (*elem)++, rx_col, gy, col_w, 76.0f, "Groups", groups, clip);
    gy += 19.0f;
    dlg_emit_kv_row(ui, (*elem)++, lx, gy, col_w, 72.0f, "DSP", dsp, clip);
    dlg_emit_kv_row(ui, (*elem)++, rx_col, gy, col_w, 76.0f, "Index", maint, clip);
    return y + 142.0f;
}

static float rdlg_emit_analysis_semantic(mzt_ui *ui, const mzt_ipc_state *ipc,
                                         float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_json *semantic = workflow_data(ipc, MZT_WORKFLOW_SEMANTIC_CONFIG);
    const mzt_json *provider = workflow_data(ipc, MZT_WORKFLOW_SEMANTIC_PROVIDER);
    const bool enabled = mzt_json_bool(mzt_json_get(semantic, "enabled"), false);
    const char *err = workflow_text(provider, "error");
    const char *notice = err[0] != '\0' ? err : workflow_text(semantic, "model_notice");
    const mzt_json *model = mzt_json_get(mzt_json_get(provider, "provider"), "model");
    const bool has_model = model != NULL && workflow_text(model, "source")[0] != '\0';
    const bool wide = bw >= 590.0f;
    float prov_h = wide ? 46.0f : 78.0f;
    float card_h = 40.0f + prov_h + (has_model ? 128.0f : 0.0f);

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Semantic features", "Applies immediately", false, clip);
    gishur_box card = rdlg_box(bx, y, bw, card_h);
    rdlg_emit_card_bg(ui, elem, &card, clip);

    rdlg_emit_switch_row(ui, elem, bx, y, bw, 40.0f, "Generate semantic/audio-similarity features", NULL,
                         enabled, semantic != NULL, clip, DACT_SEMANTIC_ENABLE, 0);
    float cy = y + 40.0f;
    rdlg_emit_divider(ui, elem, bx, cy, bw, clip);

    if (wide) {
        gishur_box pin = rdlg_box(bx + 12.0f, cy + 9.0f, bw - 252.0f, 28.0f);
        gishur_box bset = rdlg_box(bx + bw - 234.0f, cy + 9.0f, 104.0f, 28.0f);
        gishur_box bchk = rdlg_box(bx + bw - 124.0f, cy + 9.0f, 112.0f, 28.0f);
        dlg_emit_input_field(ui, (*elem)++, &pin, 0, "Semantic provider executable path", clip);
        dlg_emit_btn(ui, (*elem)++, &bset, "Set provider", false, false, clip, DACT_SEMANTIC_PROVIDER, 0, 0, true);
        dlg_emit_btn(ui, (*elem)++, &bchk, "Check provider", false, false, clip, DACT_SEMANTIC_PROVIDER, 1, 0, true);
    } else {
        gishur_box pin = rdlg_box(bx + 12.0f, cy + 9.0f, bw - 140.0f, 28.0f);
        gishur_box bset = rdlg_box(bx + bw - 122.0f, cy + 9.0f, 110.0f, 28.0f);
        gishur_box bchk = rdlg_box(bx + 12.0f, cy + 43.0f, 126.0f, 26.0f);
        dlg_emit_input_field(ui, (*elem)++, &pin, 0, "Semantic provider executable path", clip);
        dlg_emit_btn(ui, (*elem)++, &bset, "Set provider", false, false, clip, DACT_SEMANTIC_PROVIDER, 0, 0, true);
        dlg_emit_btn(ui, (*elem)++, &bchk, "Check provider", false, false, clip, DACT_SEMANTIC_PROVIDER, 1, 0, true);
    }
    cy += prov_h;

    if (has_model) {
        rdlg_emit_divider(ui, elem, bx, cy, bw, clip);
        float my = cy + 6.0f;
        const double size_mb = mzt_json_num(mzt_json_get(model, "approximate_bytes"), 0.0) / 1000000.0;
        const double audio_mb = mzt_json_num(mzt_json_get(model, "audio_component_approximate_bytes"), 0.0) / 1000000.0;
        const bool running = mzt_json_bool(mzt_json_get(semantic, "model_running"), false) ||
            mzt_json_bool(mzt_json_get(provider, "model_running"), false);
        dlg_emit_kv_row(ui, (*elem)++, bx + 12.0f, my, bw - 24.0f, 102.0f,
                        "Model source", workflow_text(model, "source"), clip);
        my += 21.0f;
        dlg_emit_kv_row(ui, (*elem)++, bx + 12.0f, my, bw - 24.0f, 102.0f,
                        "License", workflow_text(model, "license"), clip);
        my += 21.0f;
        dlg_emit_kv_row(ui, (*elem)++, bx + 12.0f, my, bw - 24.0f, 102.0f,
                        "SHA-256", workflow_text(model, "sha256"), clip);
        my += 21.0f;
        dlg_emit_kv_row(ui, (*elem)++, bx + 12.0f, my, bw - 24.0f, 102.0f,
                        "Cache location", workflow_text(model, "cache_path"), clip);
        my += 24.0f;
        gishur_box bfull = rdlg_box(bx + 12.0f, my, 212.0f, 26.0f);
        dlg_emit_btn_ex(ui, (*elem)++, &bfull, mzt_arena_printf(ui, "Download model (%.0f MB)", size_mb),
                        true, false, !running && workflow_button_ready(ipc), clip, DACT_SEMANTIC_PROVIDER, 2, 0, true);
        if (audio_mb > 0.0) {
            gishur_box baud = rdlg_box(bx + 230.0f, my, 166.0f, 26.0f);
            dlg_emit_btn_ex(ui, (*elem)++, &baud, mzt_arena_printf(ui, "Audio only (%.0f MB)", audio_mb),
                            false, false, !running && workflow_button_ready(ipc),
                            clip, DACT_SEMANTIC_PROVIDER, 3, 0, true);
        }
    }
    y += card_h + 10.0f;

    if (notice[0] != '\0') {
        y = rdlg_emit_callout(ui, elem, bx, y, bw, notice, err[0] != '\0', false, clip);
    }
    return y;
}

static float rdlg_emit_audio_analysis(mzt_ui *ui, const mzt_ipc_state *ipc,
                                      float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_analysis_status *as = ipc != NULL ? &ipc->analysis_status : NULL;

    y = rdlg_emit_analysis_overview(ui, as, bx, y, bw, clip, elem);

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Run profile", "Applies to next run", false, clip);
    gishur_box pcard = rdlg_box(bx, y, bw, 46.0f);
    rdlg_emit_card_bg(ui, elem, &pcard, clip);
    float seg_w = bw >= 600.0f ? 264.0f : 228.0f;
    rdlg_emit_segmented_row(ui, elem, bx, y, bw, 46.0f, "Analysis power", "CPU budget while analyzing",
                            seg_w, 3, ANALYSIS_POWERS, d->analysis_power % 3, true,
                            clip, DACT_ANALYSIS_POWER, 0, false);
    y += 58.0f;

    return rdlg_emit_analysis_semantic(ui, ipc, bx, y, bw, clip, elem);
}

static void rdlg_emit_analysis_footer(mzt_ui *ui, const mzt_ipc_state *ipc,
                                      float lx, float *rx, float fy, float fh, uint32_t *elem) {
    if (ipc != NULL && ipc->analysis_status.running) {
        gishur_box bcan = rdlg_box(lx, fy, 118.0f, fh);
        dlg_emit_btn(ui, (*elem)++, &bcan, "Cancel Analysis", false, false, 0U, DACT_ANALYSIS_CANCEL, 0, 0, false);
    } else {
        gishur_box bgo = rdlg_box(lx, fy, 112.0f, fh);
        dlg_emit_btn(ui, (*elem)++, &bgo, "Start Analysis", true, false, 0U, DACT_ANALYSIS_START, 0, 0, false);
        gishur_box bfc = rdlg_box(lx + 118.0f, fy, 126.0f, fh);
        dlg_emit_btn(ui, (*elem)++, &bfc, "Force Re-analyze", false, false, 0U, DACT_ANALYSIS_FORCE, 0, 0, false);
    }
    gishur_box bcls = rdlg_box(*rx - 76.0f, fy, 76.0f, fh);
    dlg_emit_close_btn(ui, (*elem)++, &bcls, "Close");
    *rx -= 76.0f;
}

static float rdlg_emit_radio_profiles(mzt_ui *ui, const mzt_ipc_state *ipc,
                                      const mzt_json *profile_state, bool profile_ready,
                                      float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const bool active = ipc != NULL && ipc->radio_active;
    const char *cur_prof = (ipc != NULL && ipc->radio_cfg.active_profile[0])
        ? ipc->radio_cfg.active_profile : "Balanced";

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Profile & session",
                              active ? "Immediate · Radio active" : "Immediate", active, clip);
    gishur_box card = rdlg_box(bx, y, bw, 192.0f);
    rdlg_emit_card_bg(ui, elem, &card, clip);

    float ry = y;
    float ctrl_w = active ? 174.0f : 96.0f;
    float cmb_w = bw - 82.0f - ctrl_w - 24.0f;
    if (cmb_w > 220.0f) {
        cmb_w = 220.0f;
    }
    if (cmb_w < 120.0f) {
        cmb_w = 120.0f;
    }
    gishur_box plbl = rdlg_box(bx + 12.0f, ry + 8.0f, 54.0f, 28.0f);
    mzt_emit_text(ui, (*elem)++, &plbl, "Profile", STYLE_SMALL_MEDIUM, th->text_primary, false, false, clip);
    gishur_box pcmb = rdlg_box(bx + 70.0f, ry + 8.0f, cmb_w, 28.0f);
    dlg_emit_combo(ui, (*elem)++, &pcmb, DCOMBO_RADIO_PROFILE, cur_prof,
                   ipc != NULL && ipc->radio_cfg.profile_count > 0U, clip, DACT_RADIO_PROF_SEL, 0, true);
    if (active) {
        gishur_box brf = rdlg_box(bx + bw - 12.0f - 172.0f, ry + 8.0f, 76.0f, 28.0f);
        gishur_box bst = rdlg_box(bx + bw - 12.0f - 90.0f, ry + 8.0f, 90.0f, 28.0f);
        dlg_emit_btn(ui, (*elem)++, &brf, "Refresh", false, false, clip, DACT_RADIO_REFRESH, 0, 0, true);
        dlg_emit_btn(ui, (*elem)++, &bst, "Stop radio", false, false, clip, DACT_RADIO_STOP, 0, 0, true);
    } else {
        gishur_box bgo = rdlg_box(bx + bw - 12.0f - 96.0f, ry + 8.0f, 96.0f, 28.0f);
        dlg_emit_btn(ui, (*elem)++, &bgo, "Start radio", false, false, clip, DACT_RADIO_START, 0, 0, true);
    }
    ry += 44.0f;

    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    gishur_box name = rdlg_box(bx + 12.0f, ry + 9.0f, bw - 24.0f, 26.0f);
    dlg_emit_input_field(ui, (*elem)++, &name, 0, "Name for new, duplicate, or renamed profile", clip);
    static const char *const prof_acts[5] = {"Create", "Duplicate", "Rename", "Delete...", "Reset weights"};
    float act_w = (bw - 24.0f - 24.0f) / 5.0f;
    bool can_del = mzt_json_len(mzt_json_get(profile_state, "profiles")) > 1U;
    for (int i = 0; i < 5; ++i) {
        gishur_box btn = rdlg_box(bx + 12.0f + (act_w + 6.0f) * (float)i, ry + 41.0f, act_w, 26.0f);
        const char *lbl = (i == 3 && d->radio_delete_pending) ? "Confirm delete" : prof_acts[i];
        dlg_emit_btn_ex(ui, (*elem)++, &btn, lbl, false, i == 3 && d->radio_delete_pending,
                        profile_ready && (i != 3 || can_del), clip, DACT_RADIO_PROFILE_ACTION, i, 0, true);
    }
    ry += 74.0f;

    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    gishur_box path = rdlg_box(bx + 12.0f, ry + 9.0f, bw - 24.0f, 26.0f);
    dlg_emit_input_field(ui, (*elem)++, &path, 1, "Absolute path to a radio profile JSON file", clip);
    static const char *const file_lbls[4] = {"Browse import...", "Import", "Choose export...", "Export"};
    float fw = (bw - 24.0f - 18.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        gishur_box btn = rdlg_box(bx + 12.0f + (fw + 6.0f) * (float)i, ry + 41.0f, fw, 26.0f);
        int aid = (i % 2 == 0) ? DACT_PICK_PATH : DACT_RADIO_PROFILE_ACTION;
        int idx = (i % 2 == 0) ? 1 : (i == 1 ? 5 : 6);
        int aux = (i == 0) ? MZT_PICKER_RADIO_IMPORT : MZT_PICKER_RADIO_EXPORT;
        dlg_emit_btn_ex(ui, (*elem)++, &btn, file_lbls[i], false, false, profile_ready,
                        clip, aid, idx, aux, true);
    }
    return y + 204.0f;
}

static float rdlg_emit_radio_tuning(mzt_ui *ui, float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Session tuning",
                              d->radio_draft_dirty ? "Unsaved, click Apply" : "Saved on Apply",
                              d->radio_draft_dirty, clip);
    gishur_box c1 = rdlg_box(bx, y, bw, 224.0f);
    rdlg_emit_card_bg(ui, elem, &c1, clip);

    float ry = y;
    rdlg_emit_stepper_row(ui, elem, bx, ry, bw, 42.0f, "Exploration", "Balance familiar favorites and discovery",
                          mzt_arena_printf(ui, "%d%%", d->radio_exploration), 124.0f,
                          d->radio_exploration > 0, d->radio_exploration < 100,
                          clip, DACT_RADIO_EXPL_DEC, DACT_RADIO_EXPL_INC, 0);
    rdlg_emit_progress_bar(ui, elem, bx + 12.0f, ry + 42.0f, bw - 24.0f, 5.0f,
                           (float)d->radio_exploration / 100.0f, clip);
    ry += 56.0f;

    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_stepper_row(ui, elem, bx, ry, bw, 42.0f, "Batch size", "Tracks added per refill",
                          mzt_arena_printf(ui, "%d tracks", d->radio_batch_size), 124.0f,
                          d->radio_batch_size > 1, d->radio_batch_size < 200,
                          clip, DACT_RADIO_BATCH_DEC, DACT_RADIO_BATCH_INC, 0);
    ry += 42.0f;

    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_stepper_row(ui, elem, bx, ry, bw, 42.0f, "Refill threshold", "Remaining tracks before refill",
                          mzt_arena_printf(ui, "%d tracks", d->radio_refill_threshold), 124.0f,
                          d->radio_refill_threshold > 1, d->radio_refill_threshold < 100,
                          clip, DACT_RADIO_REFILL_DEC, DACT_RADIO_REFILL_INC, 0);
    ry += 42.0f;

    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    float cmb_w = 168.0f;
    rdlg_emit_row_labels(ui, elem, bx + 12.0f, ry, bw - cmb_w - 34.0f, 40.0f, "Anchor mode", NULL, true, clip);
    gishur_box acmb = rdlg_box(bx + bw - 12.0f - cmb_w, ry + 6.0f, cmb_w, 28.0f);
    dlg_emit_combo(ui, (*elem)++, &acmb, DCOMBO_RADIO_ANCHOR, ANCHOR_LABELS[d->radio_anchor_idx % 4],
                   true, clip, DACT_RADIO_ANCHOR_SEL, 0, true);
    ry += 40.0f;

    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_switch_row(ui, elem, bx, ry, bw, 44.0f, "Adventurous picks",
                         "Give deeper catalog cuts a chance.", d->radio_adventurous, true,
                         clip, DACT_RADIO_ADVENTUROUS, 0);
    y += 236.0f;

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Shuffle mix",
                              d->shuffle_draft_dirty ? "Unsaved, click Apply" : "Saved on Apply",
                              d->shuffle_draft_dirty, clip);
    gishur_box c2 = rdlg_box(bx, y, bw, 98.0f);
    rdlg_emit_card_bg(ui, elem, &c2, clip);
    (void)th;
    rdlg_emit_stepper_row(ui, elem, bx, y, bw, 36.0f, "Library shuffle", NULL,
                          mzt_arena_printf(ui, "%d%%", d->library_shuffle_percent), 124.0f,
                          d->library_shuffle_percent > 0, d->library_shuffle_percent < 100,
                          clip, DACT_LIBRARY_SHUFFLE_DEC, DACT_LIBRARY_SHUFFLE_INC, 0);
    rdlg_emit_progress_bar(ui, elem, bx + 12.0f, y + 36.0f, bw - 24.0f, 4.0f,
                           (float)d->library_shuffle_percent / 100.0f, clip);
    rdlg_emit_divider(ui, elem, bx, y + 49.0f, bw, clip);
    rdlg_emit_stepper_row(ui, elem, bx, y + 49.0f, bw, 36.0f, "Radio shuffle", NULL,
                          mzt_arena_printf(ui, "%d%%", d->radio_shuffle_percent), 124.0f,
                          d->radio_shuffle_percent > 0, d->radio_shuffle_percent < 100,
                          clip, DACT_RADIO_SHUFFLE_DEC, DACT_RADIO_SHUFFLE_INC, 0);
    rdlg_emit_progress_bar(ui, elem, bx + 12.0f, y + 85.0f, bw - 24.0f, 4.0f,
                           (float)d->radio_shuffle_percent / 100.0f, clip);
    return y + 110.0f;
}

static float rdlg_emit_radio_weights(mzt_ui *ui, const mzt_json *profile_state,
                                     const mzt_json *profile, bool profile_ready,
                                     float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_json *specs = mzt_json_get(profile_state, "weight_specs");
    const mzt_json *weights = mzt_json_get(profile, "weights");
    size_t count = mzt_json_len(specs);

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Track scoring weights",
                              "Immediate · click weight to type", false, clip);
    if (count == 0U) {
        gishur_box empty = rdlg_box(bx, y, bw, 38.0f);
        rdlg_emit_card_bg(ui, elem, &empty, clip);
        gishur_box eb = rdlg_box(bx + 12.0f, y, bw - 24.0f, 38.0f);
        mzt_emit_text(ui, (*elem)++, &eb, "Weights appear once the active profile loads.",
                      STYLE_SMALL, th->text_secondary, false, false, clip);
        return y + 50.0f;
    }

    bool expanded_valid = d->workflow_row >= 0 && (size_t)d->workflow_row < count;
    float card_h = (float)count * 38.0f + (expanded_valid ? 40.0f : 0.0f);
    gishur_box card = rdlg_box(bx, y, bw, card_h);
    rdlg_emit_card_bg(ui, elem, &card, clip);

    float ry = y;
    for (size_t i = 0U; i < count; ++i) {
        if (i > 0U) {
            rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
        }
        const mzt_json *spec = mzt_json_at(specs, i);
        const char *label = workflow_text(spec, "label");
        const double value = mzt_json_num(mzt_json_get(weights, workflow_text(spec, "key")), 0.0);
        const mzt_json *min_node = mzt_json_get(spec, "minimum");
        const mzt_json *max_node = mzt_json_get(spec, "maximum");
        bool dec_en = profile_ready && (min_node == NULL || value > mzt_json_num(min_node, value) + 1e-9);
        bool inc_en = profile_ready && (max_node == NULL || value < mzt_json_num(max_node, value) - 1e-9);
        bool sel = d->workflow_row == (int)i;

        gishur_box edit = rdlg_box(bx + 2.0f, ry + 1.0f, bw - 150.0f, 36.0f);
        bool row_hov = profile_ready && !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &edit);
        if (sel || row_hov) {
            mzt_emit_fill(ui, *elem, &edit, 5.0f, sel ? th->row_selected : th->row_hover, clip);
        }
        gishur_box wlbl = rdlg_box(bx + 12.0f, ry, bw - 166.0f, 38.0f);
        mzt_emit_text(ui, (*elem)++, &wlbl, mzt_arena_ellipsize(ui, label, wlbl.width, STYLE_SMALL_MEDIUM),
                      sel ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM,
                      profile_ready ? th->text_primary : th->text_muted, false, false, clip);
        (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_BTN, &edit, DACT_RADIO_WEIGHT_SELECT, (int)i, 0,
                                    label, sel, profile_ready);
        gishur_box stp = rdlg_box(bx + bw - 142.0f, ry + 5.0f, 130.0f, 28.0f);
        rdlg_emit_stepper(ui, elem, &stp, label, mzt_arena_printf(ui, "%.4g", value),
                          dec_en, inc_en, clip, DACT_RADIO_WEIGHT, DACT_RADIO_WEIGHT, (int)i);
        ry += 38.0f;
        if (sel) {
            gishur_box sub_bg = rdlg_box(bx + 1.0f, ry, bw - 2.0f, 40.0f);
            mzt_emit_fill(ui, (*elem)++, &sub_bg, 0.0f, th->row_alt, clip);
            gishur_box inb = rdlg_box(bx + 12.0f, ry + 6.0f, bw - 134.0f, 28.0f);
            gishur_box sav = rdlg_box(bx + bw - 116.0f, ry + 6.0f, 104.0f, 28.0f);
            dlg_emit_input_field(ui, (*elem)++, &inb, 2, "Scoring weight", clip);
            dlg_emit_btn_ex(ui, (*elem)++, &sav, "Set weight", true, false, profile_ready,
                            clip, DACT_RADIO_WEIGHT, (int)i, 0, true);
            ry += 40.0f;
        }
    }
    return y + card_h + 12.0f;
}

static float rdlg_emit_radio_decay(mzt_ui *ui, const mzt_json *profile, bool profile_ready,
                                   float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_json *decay = mzt_json_get(profile, "session_decay");
    const bool exponential = strcmp(workflow_text(decay, "curve"), "exponential") == 0;
    const int64_t start_after = mzt_json_i64(mzt_json_get(decay, "start_after"), 5);
    const double nov_floor = mzt_json_num(mzt_json_get(decay, "novelty_floor"), 0.1);
    const double rat_floor = mzt_json_num(mzt_json_get(decay, "rating_floor"), 0.2);
    static const char *const curves[2] = {"Linear", "Exponential"};

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Session decay", "Immediate", false, clip);
    gishur_box card = rdlg_box(bx, y, bw, 156.0f);
    rdlg_emit_card_bg(ui, elem, &card, clip);

    float ry = y;
    rdlg_emit_stepper_row(ui, elem, bx, ry, bw, 38.0f, "Start after track", NULL,
                          mzt_arena_printf(ui, "%" PRId64, start_after), 130.0f,
                          profile_ready && start_after > 1, profile_ready && start_after < 1000,
                          clip, DACT_RADIO_DECAY, DACT_RADIO_DECAY, 0);
    ry += 38.0f;
    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_segmented_row(ui, elem, bx, ry, bw, 42.0f, "Decay curve", NULL, 188.0f, 2, curves,
                            exponential ? 1 : 0, profile_ready, clip, DACT_RADIO_DECAY, 1, true);
    ry += 42.0f;
    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_stepper_row(ui, elem, bx, ry, bw, 38.0f, "Novelty floor", NULL,
                          mzt_arena_printf(ui, "%.2f", nov_floor), 130.0f,
                          profile_ready && nov_floor > 1e-6, profile_ready && nov_floor < 1.0 - 1e-6,
                          clip, DACT_RADIO_DECAY, DACT_RADIO_DECAY, 2);
    ry += 38.0f;
    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_stepper_row(ui, elem, bx, ry, bw, 38.0f, "Rating floor", NULL,
                          mzt_arena_printf(ui, "%.2f", rat_floor), 130.0f,
                          profile_ready && rat_floor > 1e-6, profile_ready && rat_floor < 1.0 - 1e-6,
                          clip, DACT_RADIO_DECAY, DACT_RADIO_DECAY, 3);
    return y + 168.0f;
}

static float rdlg_emit_radio_custom(mzt_ui *ui, const mzt_ipc_state *ipc,
                                    float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_json *profile_state = workflow_data(ipc, MZT_WORKFLOW_RADIO_PROFILE);
    const mzt_json *profile = current_radio_workflow_profile(profile_state);
    const bool profile_ready = profile != NULL && workflow_button_ready(ipc);

    if (d->notice[0] != '\0') {
        y = rdlg_emit_callout(ui, elem, bx, y, bw, d->notice, d->notice_is_error, false, clip);
    }
    y = rdlg_emit_radio_profiles(ui, ipc, profile_state, profile_ready, bx, y, bw, clip, elem);
    y = rdlg_emit_radio_tuning(ui, bx, y, bw, clip, elem);
    y = rdlg_emit_radio_weights(ui, profile_state, profile, profile_ready, bx, y, bw, clip, elem);
    return rdlg_emit_radio_decay(ui, profile, profile_ready, bx, y, bw, clip, elem);
}

static void rdlg_emit_radio_footer(mzt_ui *ui, const mzt_ipc_state *ipc,
                                   float lx, float *rx, float fy, float fh, uint32_t *elem) {
    gishur_box brst = rdlg_box(lx, fy, 118.0f, fh);
    gishur_box undo = rdlg_box(lx + 124.0f, fy, 56.0f, fh);
    gishur_box redo = rdlg_box(lx + 186.0f, fy, 56.0f, fh);
    dlg_emit_btn(ui, (*elem)++, &brst, "Reset to Default", false, false, 0U, DACT_RADIO_RESET, 0, 0, false);
    dlg_emit_btn_ex(ui, (*elem)++, &undo, "Undo", false, false, ipc != NULL && ipc->radio_can_undo,
                    0U, DACT_RADIO_UNDO, 0, 0, false);
    dlg_emit_btn_ex(ui, (*elem)++, &redo, "Redo", false, false, ipc != NULL && ipc->radio_can_redo,
                    0U, DACT_RADIO_REDO, 0, 0, false);

    gishur_box bap = rdlg_box(*rx - 76.0f, fy, 76.0f, fh);
    dlg_emit_btn(ui, (*elem)++, &bap, "Apply", true, false, 0U, DACT_RADIO_SAVE, 0, 0, false);
    *rx -= 84.0f;
    gishur_box bcls = rdlg_box(*rx - 76.0f, fy, 76.0f, fh);
    dlg_emit_close_btn(ui, (*elem)++, &bcls, "Close");
    *rx -= 76.0f;
}

static float rdlg_emit_ti_layout_card(mzt_ui *ui, float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    int align_idx = 0;
    for (int i = 0; i < 3; ++i) {
        if (strcasecmp(d->ti_align_draft, TI_ALIGN_KEYS[i]) == 0) {
            align_idx = i;
        }
    }
    static const char *const dist_labels[2] = {"Fixed", "Justify"};

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Layout & overflow", "Saved on OK", false, clip);
    gishur_box card = rdlg_box(bx, y, bw, 196.0f);
    rdlg_emit_card_bg(ui, elem, &card, clip);

    float ry = y;
    rdlg_emit_segmented_row(ui, elem, bx, ry, bw, 38.0f, "Horizontal alignment", NULL, 204.0f, 3,
                            TI_ALIGN_LABELS, align_idx, true, clip, DACT_TI_ALIGN, 0, false);
    ry += 38.0f;
    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_segmented_row(ui, elem, bx, ry, bw, 38.0f, "Long text overflow", NULL, 168.0f, 2,
                            TI_OVERFLOW_LABELS, d->ti_overflow_scroll_draft ? 1 : 0, true,
                            clip, DACT_TI_OVERFLOW_SEL, 0, false);
    ry += 38.0f;
    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_segmented_row(ui, elem, bx, ry, bw, 38.0f, "Line distribution", NULL, 168.0f, 2,
                            dist_labels, d->ti_line_justify ? 1 : 0, true,
                            clip, DACT_TI_LINE_MODE, 0, true);
    ry += 38.0f;
    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_segmented_row(ui, elem, bx, ry, bw, 44.0f, "Vertical alignment",
                            d->ti_line_justify ? "Available in Fixed mode" : NULL, 204.0f, 3,
                            TI_VERT_LABELS, d->ti_vert_idx % 3, !d->ti_line_justify,
                            clip, DACT_TI_VERT_SEL, 0, false);
    ry += 44.0f;
    rdlg_emit_divider(ui, elem, bx, ry, bw, clip);
    rdlg_emit_stepper_row(ui, elem, bx, ry, bw, 38.0f, "Line spacing", NULL,
                          mzt_arena_printf(ui, "%d px", d->ti_line_spacing_draft), 124.0f,
                          !d->ti_line_justify && d->ti_line_spacing_draft > 0,
                          !d->ti_line_justify && d->ti_line_spacing_draft < 12,
                          clip, DACT_TI_SPACING_DEC, DACT_TI_SPACING_INC, 0);
    return y + 208.0f;
}

static float rdlg_emit_ti_fields_card(mzt_ui *ui, float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    static const char *const field_labels[6] = {"Title", "Artist", "Album", "Year", "Format", "File"};
    if (d->ti_selected_field < 0 || d->ti_selected_field > 5) {
        d->ti_selected_field = 0;
    }

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Track fields", "Order, visibility, opacity, size", false, clip);
    float hdr_h = 24.0f;
    float row_h = 26.0f;
    float foot_h = 40.0f;
    float card_h = hdr_h + row_h * 6.0f + foot_h;
    gishur_box card = rdlg_box(bx, y, bw, card_h);
    rdlg_emit_card_bg(ui, elem, &card, clip);
    uint16_t tclip = mzt_push_clip_intersect(ui, &card, clip);

    float w_sh = 48.0f;
    float w_op = 88.0f;
    float w_sz = 76.0f;
    float w_fld = bw - w_sh - w_op - w_sz;
    mzt_emit_fill_xywh(ui, *elem, bx + 1.0f, y + 1.0f, bw - 2.0f, hdr_h - 1.0f, 0.0f, th->table_header_bg, tclip);
    mzt_emit_fill_xywh(ui, *elem, bx + 1.0f, y + hdr_h - 1.0f, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, tclip);
    gishur_box fh0 = rdlg_box(bx, y, w_sh, hdr_h);
    gishur_box fh1 = rdlg_box(bx + w_sh + 6.0f, y, w_fld - 12.0f, hdr_h);
    gishur_box fh2 = rdlg_box(bx + w_sh + w_fld, y, w_op, hdr_h);
    gishur_box fh3 = rdlg_box(bx + w_sh + w_fld + w_op, y, w_sz, hdr_h);
    mzt_emit_text(ui, *elem, &fh0, "Show", STYLE_CAPTION_BOLD, th->text_secondary, true, false, tclip);
    mzt_emit_text(ui, *elem, &fh1, "Field", STYLE_CAPTION_BOLD, th->text_secondary, false, false, tclip);
    mzt_emit_text(ui, *elem, &fh2, "Opacity", STYLE_CAPTION_BOLD, th->text_secondary, true, false, tclip);
    mzt_emit_text(ui, (*elem)++, &fh3, "Size", STYLE_CAPTION_BOLD, th->text_secondary, true, false, tclip);

    float ry = y + hdr_h;
    for (int pos = 0; pos < 6; ++pos) {
        int fid = d->ti_field_order_draft[pos];
        if (fid < 0 || fid > 5) {
            fid = pos;
        }
        bool vis = d->ti_field_visible_draft[fid];
        bool sel = d->ti_selected_field == pos;
        gishur_box rb = rdlg_box(bx + 1.0f, ry, bw - 2.0f, row_h);
        if (sel || pos % 2 == 1) {
            mzt_emit_fill(ui, *elem, &rb, 0.0f, sel ? th->row_selected : th->row_alt, tclip);
        }
        mzt_emit_fill_xywh(ui, *elem, bx + 1.0f, ry + row_h - 1.0f, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, tclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &rb, DACT_TI_FIELD_SELECT, pos, 0,
                                    field_labels[fid], sel, true);
        gishur_box cb = rdlg_box(bx + 15.0f, ry + 2.0f, 20.0f, 22.0f);
        mzt_emit_adwaita_checkbox_row(ui, *elem, &cb, "", vis, false, tclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &cb, DACT_TI_FIELD_TOGGLE, fid, 0,
                                    field_labels[fid], vis, true);
        gishur_box fl = rdlg_box(bx + w_sh + 6.0f, ry, w_fld - 12.0f, row_h);
        gishur_box ol = rdlg_box(bx + w_sh + w_fld + 6.0f, ry, w_op - 12.0f, row_h);
        gishur_box sl = rdlg_box(bx + w_sh + w_fld + w_op + 6.0f, ry, w_sz - 12.0f, row_h);
        uint32_t fg = vis ? th->text_primary : th->text_muted;
        uint32_t det = sel ? th->text_on_sel_secondary : th->text_secondary;
        mzt_emit_text(ui, *elem, &fl, field_labels[fid],
                      sel ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, fg, false, false, tclip);
        mzt_emit_text(ui, *elem, &ol, mzt_arena_printf(ui, "%d%%", d->ti_field_opacity[fid]),
                      STYLE_SMALL, det, true, false, tclip);
        mzt_emit_text(ui, (*elem)++, &sl, mzt_arena_printf(ui, "%+d", d->ti_field_size[fid]),
                      STYLE_SMALL, det, true, false, tclip);
        ry += row_h;
    }

    int sel_fid = d->ti_field_order_draft[d->ti_selected_field];
    if (sel_fid < 0 || sel_fid > 5) {
        sel_fid = d->ti_selected_field;
    }
    gishur_box foot = rdlg_box(bx + 1.0f, ry, bw - 2.0f, foot_h - 1.0f);
    mzt_emit_fill(ui, (*elem)++, &foot, 0.0f, th->table_header_bg, tclip);
    gishur_box b_fu = rdlg_box(bx + 10.0f, ry + 7.0f, 56.0f, 26.0f);
    gishur_box b_fd = rdlg_box(bx + 72.0f, ry + 7.0f, 62.0f, 26.0f);
    dlg_emit_btn_ex(ui, (*elem)++, &b_fu, "Up", false, false, d->ti_selected_field > 0,
                    tclip, DACT_TI_FIELD_UP, d->ti_selected_field, 0, true);
    dlg_emit_btn_ex(ui, (*elem)++, &b_fd, "Down", false, false, d->ti_selected_field < 5,
                    tclip, DACT_TI_FIELD_DOWN, d->ti_selected_field, 0, true);

    float sz_x = bx + bw - 10.0f - 96.0f;
    float lsz_x = sz_x - 36.0f;
    float op_x = lsz_x - 108.0f;
    float lop_x = op_x - 52.0f;
    gishur_box lop = rdlg_box(lop_x, ry + 7.0f, 48.0f, 26.0f);
    gishur_box sop = rdlg_box(op_x, ry + 7.0f, 96.0f, 26.0f);
    gishur_box lsz = rdlg_box(lsz_x, ry + 7.0f, 32.0f, 26.0f);
    gishur_box ssz = rdlg_box(sz_x, ry + 7.0f, 96.0f, 26.0f);
    mzt_emit_text(ui, (*elem)++, &lop, "Opacity", STYLE_CAPTION, th->text_secondary, false, true, tclip);
    rdlg_emit_stepper(ui, elem, &sop, "Field opacity", mzt_arena_printf(ui, "%d%%", d->ti_field_opacity[sel_fid]),
                      d->ti_field_opacity[sel_fid] > 10, d->ti_field_opacity[sel_fid] < 100,
                      tclip, DACT_TI_OPACITY_DEC, DACT_TI_OPACITY_INC, sel_fid);
    mzt_emit_text(ui, (*elem)++, &lsz, "Size", STYLE_CAPTION, th->text_secondary, false, true, tclip);
    rdlg_emit_stepper(ui, elem, &ssz, "Field size", mzt_arena_printf(ui, "%+d", d->ti_field_size[sel_fid]),
                      d->ti_field_size[sel_fid] > -4, d->ti_field_size[sel_fid] < 6,
                      tclip, DACT_TI_SIZE_DEC, DACT_TI_SIZE_INC, sel_fid);
    return y + card_h + 12.0f;
}

static const char *rdlg_ti_meta_preview(mzt_ui *ui, const mzt_dialog_state *d) {
    static const char *const samples[MZT_TI_META_COUNT] = {
        "FLAC", "5:37", "27.1 MB", "960 kbps", "44.1 kHz", "16 bit", "Stereo", "FLAC",
    };
    const char *sep = p6_text_input_text(&d->inputs[0]);
    if (sep[0] == '\0') {
        sep = " ";
    }
    char buf[192] = "";
    size_t used = 0U;
    int shown = 0;
    for (int pos = 0; pos < MZT_TI_META_COUNT && shown < 4; ++pos) {
        int mi = d->ti_meta_order[pos];
        if (mi < 0 || mi >= MZT_TI_META_COUNT || !d->ti_meta_visible[mi] || d->ti_meta_when[mi] == 2) {
            continue;
        }
        int n = snprintf(buf + used, sizeof(buf) - used, "%s%s", shown > 0 ? sep : "", samples[mi]);
        if (n < 0 || (size_t)n >= sizeof(buf) - used) {
            break;
        }
        used += (size_t)n;
        shown++;
    }
    if (shown == 0) {
        return "No metadata items shown";
    }
    return mzt_arena_printf(ui, "Preview: %s", buf);
}

static float rdlg_emit_ti_meta_card(mzt_ui *ui, float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    if (d->ti_selected_meta < 0 || d->ti_selected_meta >= MZT_TI_META_COUNT) {
        d->ti_selected_meta = 0;
    }

    y = rdlg_emit_section_bar(ui, elem, bx, y, bw, "Technical metadata", "Format line items & separator", false, clip);
    float hdr_h = 24.0f;
    float row_h = 28.0f;
    float foot_h = 82.0f;
    float card_h = hdr_h + row_h * (float)MZT_TI_META_COUNT + foot_h;
    gishur_box card = rdlg_box(bx, y, bw, card_h);
    rdlg_emit_card_bg(ui, elem, &card, clip);
    uint16_t tclip = mzt_push_clip_intersect(ui, &card, clip);

    float w_sh = 48.0f;
    float w_when = 160.0f;
    float w_meta = bw - w_sh - w_when;
    mzt_emit_fill_xywh(ui, *elem, bx + 1.0f, y + 1.0f, bw - 2.0f, hdr_h - 1.0f, 0.0f, th->table_header_bg, tclip);
    mzt_emit_fill_xywh(ui, *elem, bx + 1.0f, y + hdr_h - 1.0f, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, tclip);
    gishur_box mh0 = rdlg_box(bx, y, w_sh, hdr_h);
    gishur_box mh1 = rdlg_box(bx + w_sh + 6.0f, y, w_meta - 12.0f, hdr_h);
    gishur_box mh2 = rdlg_box(bx + w_sh + w_meta, y, w_when, hdr_h);
    mzt_emit_text(ui, *elem, &mh0, "Show", STYLE_CAPTION_BOLD, th->text_secondary, true, false, tclip);
    mzt_emit_text(ui, *elem, &mh1, "Metadata", STYLE_CAPTION_BOLD, th->text_secondary, false, false, tclip);
    mzt_emit_text(ui, (*elem)++, &mh2, "When", STYLE_CAPTION_BOLD, th->text_secondary, true, false, tclip);

    float ry = y + hdr_h;
    for (int pos = 0; pos < MZT_TI_META_COUNT; ++pos) {
        int mi = d->ti_meta_order[pos];
        if (mi < 0 || mi >= MZT_TI_META_COUNT) {
            mi = pos;
        }
        bool sel = d->ti_selected_meta == pos;
        gishur_box rb = rdlg_box(bx + 1.0f, ry, bw - 2.0f, row_h);
        if (sel || pos % 2 == 1) {
            mzt_emit_fill(ui, *elem, &rb, 0.0f, sel ? th->row_selected : th->row_alt, tclip);
        }
        mzt_emit_fill_xywh(ui, *elem, bx + 1.0f, ry + row_h - 1.0f, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, tclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &rb, DACT_TI_META_SELECT, pos, 0,
                                    TI_META_LABELS[mi], sel, true);
        gishur_box cb = rdlg_box(bx + 15.0f, ry + 3.0f, 20.0f, 22.0f);
        mzt_emit_adwaita_checkbox_row(ui, *elem, &cb, "", d->ti_meta_visible[mi], false, tclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &cb, DACT_TI_META_TOGGLE, mi, 0,
                                    TI_META_LABELS[mi], d->ti_meta_visible[mi], true);
        gishur_box ml = rdlg_box(bx + w_sh + 6.0f, ry, w_meta - 12.0f, row_h);
        mzt_emit_text(ui, *elem, &ml, TI_META_LABELS[mi], sel ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM,
                      d->ti_meta_visible[mi] ? th->text_primary : th->text_muted, false, false, tclip);
        gishur_box wc = rdlg_box(bx + w_sh + w_meta + 4.0f, ry + 3.0f, w_when - 12.0f, 22.0f);
        dlg_emit_combo(ui, (*elem)++, &wc, DCOMBO_TI_META_WHEN_BASE + mi,
                       TI_WHEN_LABELS[d->ti_meta_when[mi] % 3], d->ti_meta_visible[mi],
                       tclip, DACT_TI_META_WHEN_SEL, mi, true);
        ry += row_h;
    }

    gishur_box foot_top = rdlg_box(bx + 1.0f, ry, bw - 2.0f, 38.0f);
    mzt_emit_fill(ui, (*elem)++, &foot_top, 0.0f, th->table_header_bg, tclip);
    gishur_box bup = rdlg_box(bx + 10.0f, ry + 6.0f, 78.0f, 26.0f);
    gishur_box bdn = rdlg_box(bx + 94.0f, ry + 6.0f, 88.0f, 26.0f);
    dlg_emit_btn_ex(ui, (*elem)++, &bup, "Move up", false, false, d->ti_selected_meta > 0,
                    tclip, DACT_TI_META_MOVE, 0, -1, true);
    dlg_emit_btn_ex(ui, (*elem)++, &bdn, "Move down", false, false, d->ti_selected_meta + 1 < MZT_TI_META_COUNT,
                    tclip, DACT_TI_META_MOVE, 0, 1, true);
    gishur_box prev = rdlg_box(bx + 194.0f, ry + 6.0f, bw - 206.0f, 26.0f);
    mzt_emit_text(ui, (*elem)++, &prev,
                  mzt_arena_ellipsize(ui, rdlg_ti_meta_preview(ui, d), prev.width, STYLE_CAPTION),
                  STYLE_CAPTION, th->text_secondary, false, true, tclip);
    ry += 38.0f;

    rdlg_emit_divider(ui, elem, bx, ry, bw, tclip);
    gishur_box lsep = rdlg_box(bx + 12.0f, ry + 8.0f, 68.0f, 28.0f);
    gishur_box csep = rdlg_box(bx + 84.0f, ry + 8.0f, fmaxf(64.0f, fminf(180.0f, bw - 310.0f)), 28.0f);
    mzt_emit_text(ui, (*elem)++, &lsep, "Separator", STYLE_SMALL_MEDIUM, th->text_primary, false, false, tclip);
    dlg_emit_input_field(ui, (*elem)++, &csep, 0, "Enter separator", tclip);

    gishur_box sis = rdlg_box(bx + bw - 12.0f - 108.0f, ry + 8.0f, 108.0f, 28.0f);
    gishur_box lis = rdlg_box(sis.x - 90.0f, ry + 8.0f, 84.0f, 28.0f);
    mzt_emit_text(ui, (*elem)++, &lis, "Item spacing", STYLE_SMALL_MEDIUM, th->text_primary, false, true, tclip);
    rdlg_emit_stepper(ui, elem, &sis, "Item spacing", mzt_arena_printf(ui, "%d", d->ti_item_spacing),
                      d->ti_item_spacing > 0, d->ti_item_spacing < 12,
                      tclip, DACT_TI_ITEM_SP_DEC, DACT_TI_ITEM_SP_INC, 0);
    return y + card_h + 10.0f;
}

static float rdlg_emit_track_info(mzt_ui *ui, float bx, float y, float bw, uint16_t clip, uint32_t *elem) {
    const mzt_dialog_state *d = &ui->dlg;
    if (d->notice[0] != '\0') {
        y = rdlg_emit_callout(ui, elem, bx, y, bw, d->notice, d->notice_is_error, false, clip);
    }
    y = rdlg_emit_ti_layout_card(ui, bx, y, bw, clip, elem);
    y = rdlg_emit_ti_fields_card(ui, bx, y, bw, clip, elem);
    return rdlg_emit_ti_meta_card(ui, bx, y, bw, clip, elem);
}

static void rdlg_emit_ti_footer(mzt_ui *ui, float lx, float *rx, float fy, float fh, uint32_t *elem) {
    gishur_box brst = rdlg_box(lx, fy, 76.0f, fh);
    dlg_emit_btn(ui, (*elem)++, &brst, "Reset", false, false, 0U, DACT_TI_RESET, 0, 0, false);
    gishur_box bok = rdlg_box(*rx - 74.0f, fy, 74.0f, fh);
    dlg_emit_btn(ui, (*elem)++, &bok, "OK", true, false, 0U, DACT_TI_OK, 0, 0, false);
    *rx -= 82.0f;
    gishur_box bcan = rdlg_box(*rx - 76.0f, fy, 76.0f, fh);
    dlg_emit_close_btn(ui, (*elem)++, &bcan, "Cancel");
    *rx -= 76.0f;
}
