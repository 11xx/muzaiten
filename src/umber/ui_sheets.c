#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

void mzt_ui_build_sheet_overlay(mzt_ui *ui, float vw, float vh, umber_frame *out_frame) {
    const mzt_layout_config *cfg = &ui->layout;
    const mzt_theme *th = ui->theme;
    gishur_box b = {0};

    bool compact_h = (vh < 460.0f);
    bool is_settings = (ui->active_sheet == MZT_SHEET_SETTINGS);
    bool two_col = is_settings && !compact_h && vw >= 760.0f;
    float card_w = is_settings ? (two_col ? 740.0f : 520.0f) : 520.0f;
    if (card_w > vw - 32.0f) card_w = vw - 32.0f;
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
            .text_host = {.measure = mzt_gishur_umber_measure, .user_data = ui->measure_core},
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
        sr.padding = gishur_edges_xy(16.0f, compact_h ? 8.0f : 16.0f);
        gishur_node_idx n_sroot = mzt_push_node(ui->sheet_gctx, &sr);

        gishur_decl sc = gishur_decl_default(gishur_id_make(ID_SH_CARD), n_sroot);
        sc.axis = GISHUR_AXIS_VERTICAL;
        sc.cross_align = GISHUR_ALIGN_STRETCH;
        sc.width = gishur_size_fixed(card_w);
        sc.height = gishur_size_fit(0.0f, 0.0f);
        sc.padding = gishur_edges_xy(20.0f, compact_h ? 10.0f : 16.0f);
        sc.gap = compact_h ? 6.0f : 10.0f;
        gishur_node_idx n_sh_card = mzt_push_node(ui->sheet_gctx, &sc);

        /* Header */
        gishur_decl shdr = gishur_decl_default(gishur_id_make(ID_SH_HDR), n_sh_card);
        shdr.axis = GISHUR_AXIS_HORIZONTAL;
        shdr.cross_align = GISHUR_ALIGN_CENTER;
        shdr.width = gishur_size_grow(0.0f, 0.0f);
        shdr.height = gishur_size_fixed(26.0f);
        shdr.gap = 8.0f;
        gishur_node_idx n_shdr = mzt_push_node(ui->sheet_gctx, &shdr);

        const char *stitle = is_settings ? "Settings & Layout" : "Extensions & Protected Credentials";
        mzt_push_text_node(ui->sheet_gctx, ID_SH_TITLE, n_shdr, stitle, STYLE_HEADING,
                           gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(22.0f));
        gishur_decl sclose = gishur_decl_default(gishur_id_make(ID_SH_CLOSE), n_shdr);
        sclose.width = gishur_size_fixed(58.0f);
        sclose.height = gishur_size_fixed(24.0f);
        mzt_push_node(ui->sheet_gctx, &sclose);

        const char *ssub = is_settings
            ? "Audio playback controls, live runtime sync, theme, and declarative workspace layout"
            : "Protected API token entry with clipboard refusal and secure memory wipe";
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
                mzt_push_text_node(ui->sheet_gctx, ID_SH_SEC_AUDIO, n_left, "AUDIO & PLAYBACK", STYLE_CAPTION,
                                   gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));
            }

            /* Volume (%) numeric + slider */
            gishur_decl vg = gishur_decl_default(gishur_id_make(ID_SH_VOL_GRP), n_left);
            vg.axis = GISHUR_AXIS_VERTICAL;
            vg.cross_align = GISHUR_ALIGN_STRETCH;
            vg.width = gishur_size_grow(0.0f, 0.0f);
            vg.gap = 4.0f;
            gishur_node_idx n_vg = mzt_push_node(ui->sheet_gctx, &vg);

            mzt_push_text_node(ui->sheet_gctx, ID_SH_VOL_LBL, n_vg, "Volume (%) [0..100, step 5]",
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

            mzt_push_text_node(ui->sheet_gctx, ID_SH_SLICE_LBL, n_sg, "Queue Slice Size [20..500]",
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
                mzt_push_text_node(ui->sheet_gctx, ID_SH_SEC_LAYOUT, n_right, "THEME & LAYOUT CUSTOMIZATION",
                                   STYLE_CAPTION, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(15.0f));

                gishur_decl th_row = gishur_decl_default(gishur_id_make(ID_SH_THEME_ROW), n_right);
                th_row.axis = GISHUR_AXIS_HORIZONTAL;
                th_row.cross_align = GISHUR_ALIGN_STRETCH;
                th_row.width = gishur_size_grow(0.0f, 0.0f);
                th_row.height = gishur_size_fixed(26.0f);
                th_row.gap = 6.0f;
                gishur_node_idx n_th_row = mzt_push_node(ui->sheet_gctx, &th_row);
                gishur_decl tl = gishur_decl_default(gishur_id_make(ID_SH_THEME_LIGHT), n_th_row);
                tl.width = gishur_size_grow(0.0f, 0.0f);
                tl.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &tl);
                gishur_decl td = gishur_decl_default(gishur_id_make(ID_SH_THEME_DARK), n_th_row);
                td.width = gishur_size_grow(0.0f, 0.0f);
                td.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->sheet_gctx, &td);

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
            gishur_decl pwg = gishur_decl_default(gishur_id_make(ID_SH_PW_GRP), n_sh_card);
            pwg.axis = GISHUR_AXIS_VERTICAL;
            pwg.cross_align = GISHUR_ALIGN_STRETCH;
            pwg.width = gishur_size_grow(0.0f, 0.0f);
            pwg.gap = 6.0f;
            gishur_node_idx n_pwg = mzt_push_node(ui->sheet_gctx, &pwg);
            mzt_push_text_node(ui->sheet_gctx, ID_SH_PW_LBL, n_pwg, "Service API Token (ListenBrainz / Last.fm)",
                               STYLE_SMALL_BOLD, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(16.0f));
            gishur_decl pwf = gishur_decl_default(gishur_id_make(ID_SH_PW_FIELD), n_pwg);
            pwf.width = gishur_size_grow(0.0f, 0.0f);
            pwf.height = gishur_size_fixed(36.0f);
            mzt_push_node(ui->sheet_gctx, &pwf);

            gishur_decl rrow = gishur_decl_default(gishur_id_make(ID_SH_REVEAL_ROW), n_sh_card);
            rrow.axis = GISHUR_AXIS_HORIZONTAL;
            rrow.cross_align = GISHUR_ALIGN_CENTER;
            rrow.width = gishur_size_grow(0.0f, 0.0f);
            rrow.height = gishur_size_fixed(28.0f);
            rrow.gap = 12.0f;
            gishur_node_idx n_rrow = mzt_push_node(ui->sheet_gctx, &rrow);
            mzt_push_text_node(ui->sheet_gctx, ID_SH_REVEAL_LBL, n_rrow,
                               "Reveal Token (visual only, snapshots stay masked)", STYLE_SMALL_BOLD,
                               gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(16.0f));
            gishur_decl rsw = gishur_decl_default(gishur_id_make(ID_SH_REVEAL_SW), n_rrow);
            rsw.width = gishur_size_fixed(42.0f);
            rsw.height = gishur_size_fixed(22.0f);
            mzt_push_node(ui->sheet_gctx, &rsw);

            if (ui->auth_notice[0] != '\0') {
                gishur_decl nbox = gishur_decl_default(gishur_id_make(ID_SH_AUTH_NOTICE), n_sh_card);
                nbox.width = gishur_size_grow(0.0f, 0.0f);
                nbox.height = gishur_size_fixed(28.0f);
                mzt_push_node(ui->sheet_gctx, &nbox);
            }

            gishur_decl abtns = gishur_decl_default(gishur_id_make(ID_SH_AUTH_BTNS), n_sh_card);
            abtns.axis = GISHUR_AXIS_HORIZONTAL;
            abtns.cross_align = GISHUR_ALIGN_CENTER;
            abtns.width = gishur_size_grow(0.0f, 0.0f);
            abtns.height = gishur_size_fixed(32.0f);
            abtns.gap = 8.0f;
            gishur_node_idx n_abtns = mzt_push_node(ui->sheet_gctx, &abtns);

            gishur_decl asp = gishur_decl_default(gishur_id_make(ID_SH_AUTH_SPACER), n_abtns);
            asp.width = gishur_size_grow(0.0f, 0.0f);
            asp.height = gishur_size_fixed(1.0f);
            mzt_push_node(ui->sheet_gctx, &asp);

            gishur_decl bcancel = gishur_decl_default(gishur_id_make(ID_SH_BTN_CANCEL), n_abtns);
            bcancel.width = gishur_size_fixed(86.0f);
            bcancel.height = gishur_size_fixed(32.0f);
            mzt_push_node(ui->sheet_gctx, &bcancel);

            gishur_decl bsub = gishur_decl_default(gishur_id_make(ID_SH_BTN_SUBMIT), n_abtns);
            bsub.width = gishur_size_fixed(112.0f);
            bsub.height = gishur_size_fixed(32.0f);
            mzt_push_node(ui->sheet_gctx, &bsub);
        }

        mzt_push_text_node(ui->sheet_gctx, ID_SH_FOOTER, n_sh_card, NULL, STYLE_CAPTION,
                           gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(16.0f));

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
        mzt_emit_shadow(ui, ID_SH_CARD, &b, 8.0f, 18.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_SH_CARD, &b, 8.0f, th->is_dark ? th->chrome_elev : th->surface_mid, 0U);
        mzt_emit_border(ui, ID_SH_CARD, &b, 8.0f, 1.0f, th->btn_border, 0U);
    }

    if (mzt_find_box(&sgf, ID_SH_TITLE, &b)) {
        const char *stitle = is_settings ? "Settings & Layout" : "Extensions & Protected Credentials";
        mzt_emit_text(ui, ID_SH_TITLE, &b, stitle, STYLE_HEADING, th->text_primary, false, false, 0U);
    }
    if (mzt_find_box(&sgf, ID_SH_CLOSE, &b)) {
        mzt_emit_kv_button(ui, ID_SH_CLOSE, &b, "Close", false, false, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
    }
    if (mzt_find_box(&sgf, ID_SH_SUBTITLE, &b)) {
        const char *ssub = is_settings
            ? "Audio playback controls, live runtime sync, theme, and declarative workspace layout"
            : "Protected API token entry with clipboard refusal and secure memory wipe";
        mzt_emit_text(ui, ID_SH_SUBTITLE, &b, ssub, STYLE_CAPTION, th->text_secondary, false, false, 0U);
    }

    if (is_settings) {
        if (mzt_find_box(&sgf, ID_SH_SEC_AUDIO, &b)) {
            mzt_emit_text(ui, ID_SH_SEC_AUDIO, &b, "AUDIO & PLAYBACK", STYLE_CAPTION, th->text_secondary, false, false, 0U);
        }

        const struct {
            const p6_numeric *num;
            uint64_t lbl_id, dec_id, fld_id, inc_id, note_id;
            const char *lbl;
        } num_specs[2] = {
            {&ui->volume_numeric, ID_SH_VOL_LBL, ID_SH_VOL_DEC, ID_SH_VOL_FIELD, ID_SH_VOL_INC,
             ID_SH_VOL_NOTE, "Volume (%) [0..100, step 5]"},
            {&ui->slice_numeric, ID_SH_SLICE_LBL, ID_SH_SLICE_DEC, ID_SH_SLICE_FIELD, ID_SH_SLICE_INC,
             ID_SH_SLICE_NOTE, "Queue Slice Size [20..500]"},
        };
        for (int ni = 0; ni < 2; ++ni) {
            const p6_numeric *num = num_specs[ni].num;
            if (mzt_find_box(&sgf, num_specs[ni].lbl_id, &b)) {
                mzt_emit_text(ui, (uint32_t)num_specs[ni].lbl_id, &b, num_specs[ni].lbl,
                              STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
            }
            if (mzt_find_box(&sgf, num_specs[ni].dec_id, &b)) {
                mzt_emit_kv_button(ui, (uint32_t)num_specs[ni].dec_id, &b, "-", false, false,
                                   mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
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
                                   mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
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
                gishur_box cb = {b.x + b.width - 22.0f, b.y, 16.0f, b.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, (uint32_t)sel_specs[si].trig_id, &cb, sel->expanded ? "^" : "v",
                              STYLE_MONO_BOLD, act ? th->accent : th->text_secondary, true, false, 0U);
            }
        }

        if (two_col) {
            if (mzt_find_box(&sgf, ID_SH_COL_RIGHT, &b)) {
                mzt_emit_fill_xywh(ui, ID_SH_COL_RIGHT, b.x - 9.0f, b.y, 1.0f, b.height, 0.0f, th->hairline_dark, 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_SEC_LAYOUT, &b)) {
                mzt_emit_text(ui, ID_SH_SEC_LAYOUT, &b, "THEME & LAYOUT CUSTOMIZATION", STYLE_CAPTION, th->text_secondary, false, false, 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_THEME_LIGHT, &b)) {
                mzt_emit_kv_button(ui, ID_SH_THEME_LIGHT, &b, "Light (Qt Classic)", false,
                                   cfg->theme == MZT_THEME_LIGHT, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_THEME_DARK, &b)) {
                mzt_emit_kv_button(ui, ID_SH_THEME_DARK, &b, "Dark (Adwaita)", false,
                                   cfg->theme == MZT_THEME_DARK, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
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
                                       mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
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
                                                  mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
                }
            }

            if (mzt_find_box(&sgf, ID_SH_COL_ALBUM_BTN, &b)) {
                mzt_emit_kv_button(ui, ID_SH_COL_ALBUM_BTN, &b, cfg->col_album ? "Album Col: On" : "Album Col: Off",
                                   false, cfg->col_album, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_COL_RATING_BTN, &b)) {
                mzt_emit_kv_button(ui, ID_SH_COL_RATING_BTN, &b, cfg->col_rating ? "Rating Col: On" : "Rating Col: Off",
                                   false, cfg->col_rating, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_TAB_LEFT_BTN, &b)) {
                mzt_emit_kv_button(ui, ID_SH_TAB_LEFT_BTN, &b, "< Move Tab Left",
                                   false, false, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_TAB_RIGHT_BTN, &b)) {
                mzt_emit_kv_button(ui, ID_SH_TAB_RIGHT_BTN, &b, "Move Tab Right >",
                                   false, false, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_BTN_RESET_LAYOUT, &b)) {
                mzt_emit_kv_button(ui, ID_SH_BTN_RESET_LAYOUT, &b, "Reset Classic",
                                   false, false, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
            if (mzt_find_box(&sgf, ID_SH_BTN_SAVE_LAYOUT, &b)) {
                mzt_emit_kv_button(ui, ID_SH_BTN_SAVE_LAYOUT, &b, "Save Layout",
                                   true, false, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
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
        const p6_password_field *pw = &ui->auth_password;
        if (mzt_find_box(&sgf, ID_SH_PW_LBL, &b)) {
            mzt_emit_text(ui, ID_SH_PW_LBL, &b, "Service API Token (ListenBrainz / Last.fm)",
                          STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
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

            if (sel_end_bytes > sel_start_bytes && sel_end_bytes <= render_len && ui->measure_core != NULL) {
                umber_extent e0 = sel_start_bytes > 0U
                    ? umber_measure(ui->measure_core, render_dst, sel_start_bytes, pst.size, pst.weight, pst.family, 0.0f, NULL, 0U)
                    : (umber_extent){0};
                umber_extent e1 = umber_measure(ui->measure_core, render_dst, sel_end_bytes, pst.size, pst.weight, pst.family, 0.0f, NULL, 0U);
                mzt_emit_fill_xywh(ui, ID_SH_PW_FIELD, inner.x + e0.width, b.y + 7.0f,
                                   fmaxf(4.0f, e1.width - e0.width), b.height - 14.0f,
                                   3.0f, MZT_RGBA(53, 132, 228, 128), pw_clip);
            }

            if (render_len > 0U) {
                mzt_emit_text_raw(ui, ID_SH_PW_FIELD, &inner, render_dst, render_len, STYLE_BODY, th->text_primary, pw_clip);
            } else {
                mzt_emit_text(ui, ID_SH_PW_FIELD, &inner, "Paste or enter protected service API token...",
                              STYLE_SMALL, th->text_muted, false, false, pw_clip);
            }

            if (pw->focused && caret_bytes <= render_len) {
                float cx = 0.0f;
                if (caret_bytes > 0U && ui->measure_core != NULL) {
                    umber_extent ce = umber_measure(ui->measure_core, render_dst, caret_bytes, pst.size, pst.weight, pst.family, 0.0f, NULL, 0U);
                    cx = ce.width;
                }
                mzt_emit_fill_xywh(ui, ID_SH_PW_FIELD, inner.x + cx, b.y + 8.0f, 1.5f, b.height - 16.0f,
                                   0.75f, th->accent, pw_clip);
            }

            gishur_box badge = {b.x + b.width - 68.0f, b.y + 7.0f, 58.0f, 22.0f,
                                gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, ID_SH_PW_FIELD, &badge, 4.0f, pw->reveal ? th->err_bg : th->info_bg, 0U);
            mzt_emit_border(ui, ID_SH_PW_FIELD, &badge, 4.0f, 1.0f, pw->reveal ? th->err_red : th->accent, 0U);
            mzt_emit_text(ui, ID_SH_PW_FIELD, &badge, pw->reveal ? "REVEAL" : "HIDDEN", STYLE_CAPTION,
                          pw->reveal ? th->err_text : th->info_text, true, false, 0U);
        }

        if (mzt_find_box(&sgf, ID_SH_REVEAL_LBL, &b)) {
            mzt_emit_text(ui, ID_SH_REVEAL_LBL, &b, "Reveal Token (visual only, snapshots stay masked)",
                          STYLE_SMALL, th->text_primary, false, false, 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_REVEAL_SW, &b)) {
            mzt_emit_adwaita_switch(ui, ID_SH_REVEAL_SW, &b, ui->auth_reveal_toggle.checked, ui->auth_reveal_toggle.focused, 0U);
        }

        if (ui->auth_notice[0] != '\0' && mzt_find_box(&sgf, ID_SH_AUTH_NOTICE, &b)) {
            uint32_t bg = ui->auth_notice_is_error ? th->err_bg : th->ok_bg;
            uint32_t bd = ui->auth_notice_is_error ? th->err_red : th->ok_green;
            uint32_t fg = ui->auth_notice_is_error ? th->err_text : th->ok_text;
            mzt_emit_fill(ui, ID_SH_AUTH_NOTICE, &b, 4.0f, bg, 0U);
            mzt_emit_border(ui, ID_SH_AUTH_NOTICE, &b, 4.0f, 1.0f, bd, 0U);
            gishur_box nb = {b.x + 10.0f, b.y, b.width - 20.0f, b.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_SH_AUTH_NOTICE, &nb, ui->auth_notice, STYLE_CAPTION, fg, false, false, 0U);
        }

        if (mzt_find_box(&sgf, ID_SH_BTN_CANCEL, &b)) {
            mzt_emit_kv_button(ui, ID_SH_BTN_CANCEL, &b, "Cancel", false, false,
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_BTN_SUBMIT, &b)) {
            mzt_emit_kv_button(ui, ID_SH_BTN_SUBMIT, &b, "Save Token", true, false,
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_find_box(&sgf, ID_SH_FOOTER, &b)) {
            mzt_emit_text(ui, ID_SH_FOOTER, &b,
                          "Token buffer is scrubbed with p6_secure_zero on Save, Cancel, or Esc",
                          STYLE_CAPTION, th->text_muted, false, false, 0U);
        }
    }

    out_frame->count = ui->cmd_count;
    out_frame->clip_count = ui->clip_count;
}
