#include "ui_internal.h"
#include "ui_files.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t build_art_hash64(const char *s) {
    uint64_t h = UINT64_C(14695981039346656037);
    if (s == NULL) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p != 0U; ++p) {
        h ^= (uint64_t)(*p);
        h *= UINT64_C(1099511628211);
    }
    return h == 0ULL ? 1ULL : h;
}

static uint32_t art_sleeve_tint_color(int32_t rgb, const mzt_theme *th) {
    uint32_t r = (uint32_t)((rgb >> 16) & 0xFF);
    uint32_t g = (uint32_t)((rgb >> 8) & 0xFF);
    uint32_t b = (uint32_t)(rgb & 0xFF);
    uint32_t br, bg, bb, w;
    if (th != NULL && th->is_dark) {
        br = 28U; bg = 30U; bb = 34U; w = 28U;
    } else {
        br = 234U; bg = 237U; bb = 242U; w = 22U;
    }
    uint32_t sr = (r * w + br * (100U - w)) / 100U;
    uint32_t sg = (g * w + bg * (100U - w)) / 100U;
    uint32_t sb = (b * w + bb * (100U - w)) / 100U;
    return MZT_RGBA((uint8_t)sr, (uint8_t)sg, (uint8_t)sb, 255U);
}

static uint8_t art_arrival_alpha(mzt_ui *ui, const char *ident, bool is_real_cover) {
    if (ui == NULL || ui->system_reduced_motion || ui->icon_bank.sync_decode ||
        ident == NULL || ident[0] == '\0' || ui->frame_now_ms <= 0.0) {
        return 255U;
    }
    uint64_t h = build_art_hash64(ident);
    uint64_t fe = ui->icon_bank.frame_epoch;
    double now = ui->frame_now_ms;
    size_t mask = (size_t)MZT_ART_ARRIVAL_CAP - 1U;
    size_t base = (size_t)(h & (uint64_t)mask);
    mzt_art_arrival_entry *entry = NULL;
    mzt_art_arrival_entry *evict = &ui->art_arrivals[base];
    for (size_t p = 0U; p < 4U; ++p) {
        mzt_art_arrival_entry *cand = &ui->art_arrivals[(base + p) & mask];
        if (cand->key_hash == h) {
            entry = cand;
            break;
        }
        if (cand->key_hash == 0ULL || fe > cand->last_frame + 12ULL) {
            evict = cand;
        } else if (cand->last_frame < evict->last_frame) {
            evict = cand;
        }
    }
    if (entry == NULL || fe > entry->last_frame + 12ULL) {
        if (entry == NULL) entry = evict;
        *entry = (mzt_art_arrival_entry){
            .key_hash = h,
            .first_seen_ms = now,
            .arrived_ms = 0.0,
            .last_frame = fe,
            .was_cold = !is_real_cover,
        };
        return 255U;
    }
    entry->last_frame = fe;
    if (!is_real_cover) {
        entry->was_cold = true;
        return 255U;
    }
    if (entry->was_cold) {
        entry->was_cold = false;
        /* Warm hit (<= 150 ms of first becoming visible): instant swap, zero fade.
         * Cold arrival (> 150 ms): smooth 120 ms ease-out alpha fade-in. */
        entry->arrived_ms = ((now - entry->first_seen_ms) > 150.0) ? now : 0.0;
    }
    if (entry->arrived_ms > 0.0) {
        double dt = now - entry->arrived_ms;
        if (dt < 120.0) {
            double t = dt < 0.0 ? 0.0 : dt / 120.0;
            double ease = t * (2.0 - t);
            ui->art_fade_active = true;
            int a = (int)lround(ease * 255.0);
            if (a < 0) a = 0;
            if (a > 255) a = 255;
            return (uint8_t)a;
        }
        entry->arrived_ms = 0.0;
    }
    return 255U;
}

static void emit_cover_placeholder(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                   uint32_t fallback_slot, int32_t tint_rgb,
                                   float radius, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    if (tint_rgb >= 0) {
        uint32_t sleeve = art_sleeve_tint_color(tint_rgb, th);
        mzt_emit_fill(ui, elem, b, radius, sleeve, clip);
        uint8_t icon_alpha = (th != NULL && th->is_dark) ? 150U : 140U;
        mzt_emit_image_xywh(ui, elem, fallback_slot, b->x, b->y, b->width, b->height,
                            radius, MZT_RGBA(255, 255, 255, icon_alpha), clip);
    } else {
        mzt_emit_image_xywh(ui, elem, fallback_slot, b->x, b->y, b->width, b->height,
                            radius, MZT_RGBA(255, 255, 255, 255), clip);
    }
}

float mzt_skel_col_width(int abs_row, int col_kind, float col_w) {
    static const float title_w[8]  = {168.0f, 240.0f, 136.0f, 280.0f, 196.0f, 120.0f, 256.0f, 212.0f};
    static const float artist_w[8] = {112.0f,  84.0f, 140.0f,  96.0f, 150.0f,  70.0f, 124.0f, 102.0f};
    static const float album_w[8]  = {148.0f, 104.0f, 176.0f,  80.0f, 160.0f, 190.0f, 118.0f, 134.0f};
    unsigned idx = ((unsigned)abs_row) & 7U;
    float base = 0.0f;
    switch (col_kind) {
    case COL_KIND_TITLE:    base = title_w[idx];  break;
    case COL_KIND_ARTIST:   base = artist_w[idx]; break;
    case COL_KIND_ALBUM:    base = album_w[idx];  break;
    case COL_KIND_DURATION:
    case COL_KIND_YEAR:
    case COL_KIND_DATE:
    case COL_KIND_SIZE:
    case COL_KIND_LISTENED:
    case COL_KIND_SCROBBLED:
                            base = 28.0f; break;
    case COL_KIND_INDEX:    base = 14.0f; break;
    case COL_KIND_RATING:
    case COL_KIND_ART:
    default:                return 0.0f;
    }
    float limit = col_w - 16.0f;
    if (limit <= 0.0f) return 0.0f;
    return base < limit ? base : limit;
}

void mzt_emit_skel_bar(mzt_ui *ui, uint32_t elem, float x, float y, float w, float h,
                       float fade, uint16_t clip) {
    if (ui == NULL || ui->theme == NULL || w < 1.0f || h < 1.0f || fade <= 0.0f) return;
    double now_ms = ui->skel_now_ms > 0.0 ? ui->skel_now_ms : ui->frame_now_ms;
    ui->skel_drawn_this_frame = true;
    if (ui->skel_since_ms <= 0.0) ui->skel_since_ms = now_ms;
    double elapsed_ms = (now_ms > ui->skel_since_ms) ? (now_ms - ui->skel_since_ms) : 0.0;
    bool frozen = ui->system_reduced_motion || elapsed_ms >= 10000.0;
    uint8_t a = mzt_skel_bar_alpha(ui->theme->is_dark, frozen, elapsed_ms, x, y, fade);
    if (a == 0U) return;
    uint32_t col = ui->theme->is_dark ? MZT_RGBA(255, 255, 255, a) : MZT_RGBA(0, 0, 0, a);
    mzt_emit_fill_xywh(ui, elem, x, y, w, h, 2.0f, col, clip);
}

static void emit_skel_vinyl_slot(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                 float radius, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    uint32_t fallback = th->is_dark
        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK
        : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
    emit_cover_placeholder(ui, elem, b, fallback, -1, radius, clip);
}

void mzt_emit_skel_table_row_ex(mzt_ui *ui, uint32_t row_elem, const gishur_box *row_box,
                                const gishur_frame *gf, int abs_row, float fade,
                                bool show_index_num, uint16_t clip) {
    if (ui == NULL || row_box == NULL || gf == NULL) return;
    const mzt_theme *th = ui->theme;
    const mzt_layout_config *cfg = &ui->layout;
    uint32_t row_bg = ((abs_row & 1) != 0) ? th->row_alt : th->surface_content;
    if (row_bg != th->surface_content) {
        mzt_emit_fill(ui, row_elem, row_box, 0.0f, row_bg, clip);
    }
    for (int c = 0; c < ui->active_col_count; ++c) {
        gishur_box cb = {0};
        if (!mzt_find_box_ui(ui, gf, (uint64_t)row_elem + UINT64_C(1) + (uint64_t)c, &cb)) continue;
        uint32_t celem = row_elem + 1U + (uint32_t)c;
        int ck = ui->active_cols[c].col_kind;
        if (ck == COL_KIND_RATING) continue;
        if (ck == COL_KIND_INDEX && show_index_num) {
            const char *idx_s = mzt_arena_printf(ui, "%d", abs_row + 1);
            mzt_emit_text(ui, celem, &cb, idx_s, STYLE_MONO, th->text_muted,
                          false, ui->active_cols[c].right_align, clip);
            continue;
        }
        if (ck == COL_KIND_ART) {
            float s = fminf(cb.width, cb.height);
            if (s >= 8.0f) {
                gishur_box ab = {
                    floorf(cb.x + (cb.width - s) * 0.5f),
                    floorf(cb.y + (cb.height - s) * 0.5f),
                    s, s, gishur_attach_idx_invalid(), 0U
                };
                emit_skel_vinyl_slot(ui, celem, &ab, 2.0f, clip);
            }
            continue;
        }
        if (ck == COL_KIND_TITLE &&
            (ui->view == MZT_VIEW_LIBRARY || ui->view == MZT_VIEW_QUEUE || ui->view == MZT_VIEW_PLAYLISTS) &&
            (cfg->tracks_art_mode == MZT_ART_INLINE || cfg->tracks_art_mode == MZT_ART_BOTH)) {
            float thumb_sz = cb.height - 2.0f;
            if (thumb_sz < 14.0f) thumb_sz = 14.0f;
            if (thumb_sz > 42.0f) thumb_sz = 42.0f;
            gishur_box art_cell = {cb.x, floorf(cb.y + (cb.height - thumb_sz) * 0.5f),
                                   thumb_sz, thumb_sz, gishur_attach_idx_invalid(), 0U};
            emit_skel_vinyl_slot(ui, celem, &art_cell, 2.0f, clip);
            float pad = thumb_sz + 6.0f;
            float tw = cb.width > pad ? (cb.width - pad) : 0.0f;
            float bw = mzt_skel_col_width(abs_row, COL_KIND_TITLE, tw);
            mzt_emit_skel_bar(ui, celem, cb.x + pad, floorf(cb.y + (cb.height - 8.0f) * 0.5f),
                              bw, 8.0f, fade, clip);
            continue;
        }
        float bh = (ck == COL_KIND_TITLE) ? 8.0f : 6.0f;
        float bw = mzt_skel_col_width(abs_row, ck, cb.width);
        if (bw < 1.0f) continue;
        float bx = ui->active_cols[c].right_align ? (cb.x + cb.width - bw - 2.0f) : cb.x;
        if (bx < cb.x) bx = cb.x;
        mzt_emit_skel_bar(ui, celem, bx, floorf(cb.y + (cb.height - bh) * 0.5f), bw, bh, fade, clip);
    }
}

void mzt_emit_skel_table_row(mzt_ui *ui, uint32_t row_elem, const gishur_box *row_box,
                             const gishur_frame *gf, int abs_row, float fade, uint16_t clip) {
    mzt_emit_skel_table_row_ex(ui, row_elem, row_box, gf, abs_row, fade, false, clip);
}

void mzt_emit_skel_ext_table_row(mzt_ui *ui, uint32_t elem, float content_x, float ry,
                                 float content_w, float row_h, int abs_row,
                                 const mzt_col_table *tbl, const mzt_col_solved *solved,
                                 const float rel_xs[MZT_MAX_TABLE_COLS], float fade, uint16_t clip) {
    if (ui == NULL || tbl == NULL || solved == NULL) return;
    const mzt_theme *th = ui->theme;
    gishur_box rb = {content_x, ry, content_w, row_h, gishur_attach_idx_invalid(), 0U};
    uint32_t rbg = ((abs_row & 1) != 0) ? th->row_alt : th->surface_content;
    mzt_emit_fill(ui, elem, &rb, 0.0f, rbg, clip);

    for (int c = 0; c < solved->count; ++c) {
        const mzt_col_spec *cs = &tbl->cols[solved->col_indices[c]];
        gishur_box cb = {content_x + rel_xs[c], rb.y, solved->widths[c], rb.height,
                         gishur_attach_idx_invalid(), 0U};
        int ck = -1;
        bool right_align = false;
        float bh = 6.0f;
        switch (cs->kind) {
        case MZT_CK_TRACK:
            ck = COL_KIND_INDEX;
            right_align = true;
            break;
        case MZT_CK_COVER: {
            float tsz = fminf(fmaxf(row_h - 6.0f, 16.0f), fminf(cb.width - 4.0f, 36.0f));
            if (tsz >= 8.0f) {
                gishur_box thb = {floorf(cb.x + (cb.width - tsz) * 0.5f),
                                  floorf(cb.y + (cb.height - tsz) * 0.5f),
                                  tsz, tsz, gishur_attach_idx_invalid(), 0U};
                emit_skel_vinyl_slot(ui, elem, &thb, 2.0f, clip);
            }
            continue;
        }
        case MZT_CK_TITLE:
            ck = COL_KIND_TITLE;
            bh = 8.0f;
            break;
        case MZT_CK_ARTIST:
            ck = COL_KIND_ARTIST;
            break;
        case MZT_CK_ALBUM:
            ck = COL_KIND_ALBUM;
            break;
        case MZT_CK_DATE:
            ck = COL_KIND_DATE;
            break;
        case MZT_CK_DURATION:
            ck = COL_KIND_DURATION;
            right_align = true;
            break;
        case MZT_CK_RATING:
        default:
            continue;
        }
        float bw = mzt_skel_col_width(abs_row, ck, cb.width);
        if (bw < 1.0f) continue;
        float bx = right_align ? (cb.x + cb.width - bw - 2.0f) : cb.x;
        if (bx < cb.x) bx = cb.x;
        mzt_emit_skel_bar(ui, elem, bx, floorf(cb.y + (cb.height - bh) * 0.5f), bw, bh, fade, clip);
    }
}

void mzt_emit_skel_rs_queue_row_ex(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                   int abs_row, float fade, bool show_index_num, uint16_t clip) {
    if (ui == NULL || b == NULL) return;
    const mzt_theme *th = ui->theme;
    uint32_t rbg = ((abs_row & 1) != 0) ? th->row_alt : th->surface_content;
    if (rbg != th->surface_content) {
        mzt_emit_fill_xywh(ui, elem, b->x + 1.0f, b->y, b->width - 1.0f, b->height, 0.0f, rbg, clip);
    }
    /* Index slot */
    if (show_index_num) {
        gishur_box ib = {b->x + 4.0f, b->y, 24.0f, b->height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem, &ib, mzt_arena_printf(ui, "%d", abs_row + 1),
                      STYLE_MONO, th->text_muted, false, true, clip);
    } else {
        float iw = mzt_skel_col_width(abs_row, COL_KIND_INDEX, 24.0f);
        if (iw >= 1.0f) {
            float ix = b->x + 4.0f + 24.0f - iw - 2.0f;
            mzt_emit_skel_bar(ui, elem, ix, floorf(b->y + (b->height - 6.0f) * 0.5f), iw, 6.0f, fade, clip);
        }
    }
    /* Static vinyl sleeve artwork slot */
    float rs_th = b->height - 2.0f;
    if (rs_th > 28.0f) rs_th = 28.0f;
    if (rs_th < 14.0f) rs_th = 14.0f;
    gishur_box thb = {b->x + 34.0f, floorf(b->y + (b->height - rs_th) * 0.5f), rs_th, rs_th,
                      gishur_attach_idx_invalid(), 0U};
    emit_skel_vinyl_slot(ui, elem, &thb, 2.0f, clip);
    /* Title bar (rating slot stays empty) */
    float tx = b->x + 38.0f + rs_th;
    float tw = b->width - (86.0f + rs_th);
    float bw = mzt_skel_col_width(abs_row, COL_KIND_TITLE, tw);
    if (bw >= 1.0f) {
        mzt_emit_skel_bar(ui, elem, tx, floorf(b->y + (b->height - 8.0f) * 0.5f), bw, 8.0f, fade, clip);
    }
}

void mzt_emit_skel_rs_queue_row(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                int abs_row, float fade, uint16_t clip) {
    mzt_emit_skel_rs_queue_row_ex(ui, elem, b, abs_row, fade, false, clip);
}

void mzt_emit_skel_card(mzt_ui *ui, uint32_t elem, const gishur_box *card_box,
                        float cover_sz, int abs_idx, float fade, uint16_t clip) {
    if (ui == NULL || card_box == NULL) return;
    float pad = 6.0f;
    float cs = cover_sz > 0.0f ? cover_sz : fmaxf(48.0f, card_box->width - pad * 2.0f);
    gishur_box cov = {floorf(card_box->x + (card_box->width - cs) * 0.5f),
                      card_box->y + pad, cs, cs, gishur_attach_idx_invalid(), 0U};
    emit_skel_vinyl_slot(ui, elem, &cov, 4.0f, clip);
    float tx = cov.x;
    float tw = cov.width;
    float w1 = mzt_skel_col_width(abs_idx, COL_KIND_TITLE, tw);
    float w2 = mzt_skel_col_width(abs_idx, COL_KIND_ARTIST, tw);
    mzt_emit_skel_bar(ui, elem, tx, cov.y + cov.height + 8.0f, w1, 8.0f, fade, clip);
    mzt_emit_skel_bar(ui, elem, tx, cov.y + cov.height + 22.0f, w2, 6.0f, fade, clip);
}

void mzt_emit_skel_hero(mzt_ui *ui, uint32_t elem, const gishur_box *hero_box,
                        float art_sz, bool with_bio, float fade, uint16_t clip) {
    if (ui == NULL || hero_box == NULL) return;
    const mzt_theme *th = ui->theme;
    mzt_emit_fill(ui, elem, hero_box, 8.0f, th->is_dark ? th->row_alt : th->surface_content, clip);
    mzt_emit_border(ui, elem, hero_box, 8.0f, 1.0f, th->border_subtle, clip);
    float asz = art_sz > 0.0f ? art_sz : 104.0f;
    gishur_box artb = {hero_box->x + 10.0f, hero_box->y + 9.0f, asz, asz,
                       gishur_attach_idx_invalid(), 0U};
    emit_skel_vinyl_slot(ui, elem, &artb, 6.0f, clip);
    float tx = artb.x + artb.width + 16.0f;
    float tw = hero_box->width - (artb.width + 36.0f);
    if (tw <= 24.0f) return;
    mzt_emit_skel_bar(ui, elem, tx, hero_box->y + 18.0f, mzt_skel_col_width(0, COL_KIND_TITLE, tw), 8.0f, fade, clip);
    mzt_emit_skel_bar(ui, elem, tx, hero_box->y + 38.0f, mzt_skel_col_width(1, COL_KIND_ARTIST, tw), 6.0f, fade, clip);
    mzt_emit_skel_bar(ui, elem, tx, hero_box->y + 54.0f, mzt_skel_col_width(2, COL_KIND_ALBUM, tw), 6.0f, fade, clip);
    if (with_bio) {
        mzt_emit_skel_bar(ui, elem, tx, hero_box->y + 76.0f, fminf(tw - 16.0f, 260.0f), 6.0f, fade, clip);
        mzt_emit_skel_bar(ui, elem, tx, hero_box->y + 90.0f, fminf(tw - 16.0f, 190.0f), 6.0f, fade, clip);
    }
}

void mzt_emit_skel_sidebar_row(mzt_ui *ui, uint32_t elem, const gishur_box *row_box,
                               int abs_row, bool two_line, float fade, uint16_t clip) {
    if (ui == NULL || row_box == NULL) return;
    const mzt_theme *th = ui->theme;
    uint32_t rbg = ((abs_row & 1) != 0) ? th->row_alt : th->surface_content;
    if (rbg != th->surface_content) {
        mzt_emit_fill(ui, elem, row_box, 0.0f, rbg, clip);
    }
    float tx = row_box->x + 8.0f;
    float tw = row_box->width - 16.0f;
    if (tw <= 16.0f) return;
    if (two_line) {
        float y1 = floorf(row_box->y + row_box->height * 0.28f - 4.0f);
        float y2 = floorf(row_box->y + row_box->height * 0.72f - 3.0f);
        mzt_emit_skel_bar(ui, elem, tx, y1, mzt_skel_col_width(abs_row, COL_KIND_TITLE, tw), 8.0f, fade, clip);
        mzt_emit_skel_bar(ui, elem, tx, y2, mzt_skel_col_width(abs_row, COL_KIND_ARTIST, tw), 6.0f, fade, clip);
    } else {
        float y1 = floorf(row_box->y + (row_box->height - 8.0f) * 0.5f);
        mzt_emit_skel_bar(ui, elem, tx, y1, mzt_skel_col_width(abs_row, COL_KIND_ARTIST, tw), 8.0f, fade, clip);
    }
}

static bool build_extract_ext_id_from_uri(const char *uri, char *out, size_t out_cap) {
    if (out == NULL || out_cap == 0U) return false;
    out[0] = '\0';
    if (uri == NULL || strncmp(uri, "muzaiten-ext:", 13U) != 0) return false;
    const char *p = uri + 13U;
    while (*p == '/') p++;
    const char *end = p;
    while (*end != '\0' && *end != '/' && *end != '?' && *end != '#') end++;
    size_t len = (size_t)(end - p);
    if (len == 0U) return false;
    if (len >= out_cap) len = out_cap - 1U;
    memcpy(out, p, len);
    out[len] = '\0';
    return true;
}

/* Shortens a long text to 240 bytes without splitting a letter. */
static void copy_short_bio(char *dst, size_t cap, const char *bio) {
    if (strlen(bio) <= 240U) {
        cat_copy(dst, cap, bio);
        return;
    }
    size_t end = 237U;
    while (end > 0U && ((unsigned char)bio[end] & 0xC0U) == 0x80U) --end;
    snprintf(dst, cap, "%.*s...", (int)end, bio);
}

/* Helper: resolves album cover UMBER_IMAGE slot (runtime-resolved image, frame-0 cross-tier fallback,
 * content-addressed placeholder/1 ThumbHash preview, palette/1 tinted cold sleeve, or vinyl fallback)
 * and draws it with calm arrival transitions. Returns the rendered fallback kind. */
static mzt_art_fallback_kind emit_cover_art_live_ex(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                                    const gishur_box *b,
                                                    const char *audio_path, const char *art_key,
                                                    const char *explicit_png, const char *display_key,
                                                    bool is_critical,
                                                    float radius, bool selected_ring, uint16_t clip,
                                                    uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    const mzt_theme *th = ui->theme;
    const char *png = explicit_png;
    const bool live = ipc != NULL && ipc->conn == MZT_CONN_CONNECTED;
    const mzt_art_entry *ae = (live && art_key != NULL && art_key[0] != '\0')
        ? mzt_ipc_artwork_entry(ipc, art_key) : NULL;
    const mzt_art_entry *ph_entry = (ae != NULL && ae->placeholder_len > 0U) ? ae : NULL;
    int32_t tint_rgb = -1;
    if (ae != NULL) {
        tint_rgb = ae->palette_rgb >= 0 ? ae->palette_rgb : ae->avg_rgb;
    }
    if (!png && ae && *ae->path) png = ae->path;
    /* A pending digest alone cannot authorize borrowing resident pixels. */
    const char *content_id = (png && *png && ae && *ae->content_id) ? ae->content_id : NULL;
    uint32_t fallback = th->is_dark
        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK
        : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
    if (out_r != NULL) *out_r = 96U;
    if (out_g != NULL) *out_g = 124U;
    if (out_b != NULL) *out_b = 158U;
    float sx = (ui->scale_x > 0.0f) ? ui->scale_x : 1.0f;
    float sy = (ui->scale_y > 0.0f) ? ui->scale_y : 1.0f;
    int phys_px = (int)lroundf(fmaxf(b->width * sx, b->height * sy));
    const char *ident = (display_key != NULL && display_key[0] != '\0') ? display_key : art_key;
    uint32_t slot = fallback;
    if (live || (png != NULL && png[0] != '\0')) {
        slot = mzt_icon_bank_resolve_png_presented_ex(&ui->icon_bank, ui->renderer_mut, th,
                                                      png, ident, content_id, is_critical,
                                                      phys_px, out_r, out_g, out_b);
        if (slot == fallback && tint_rgb >= 0) {
            if (out_r != NULL) *out_r = (uint8_t)((tint_rgb >> 16) & 0xFF);
            if (out_g != NULL) *out_g = (uint8_t)((tint_rgb >> 8) & 0xFF);
            if (out_b != NULL) *out_b = (uint8_t)(tint_rgb & 0xFF);
        }
    }
    /* Sidecar filesystem probing runs only when disconnected/demo; connected sessions resolve via Runtime IPC. */
    if (slot == fallback && !live && audio_path != NULL && audio_path[0] != '\0') {
        slot = mzt_icon_bank_resolve_cover_sized(&ui->icon_bank, ui->renderer_mut, th,
                                                 audio_path, art_key, phys_px, out_r, out_g, out_b);
    }

    bool is_real = (slot != fallback);
    uint8_t alpha = art_arrival_alpha(ui, ident, is_real);
    uint32_t ph_slot = 0U;
    if ((!is_real || alpha < 255U) && ph_entry != NULL && ph_entry->placeholder_len > 0U) {
        ph_slot = mzt_icon_bank_resolve_placeholder(&ui->icon_bank, ui->renderer_mut,
                                                    ph_entry->placeholder_bytes,
                                                    (size_t)ph_entry->placeholder_len);
    }
    mzt_art_fallback_kind rendered_kind = MZT_FALLBACK_VINYL;
    if (!is_real) {
        if (ph_slot != 0U) {
            rendered_kind = MZT_FALLBACK_THUMBHASH;
            mzt_emit_image_xywh(ui, elem, ph_slot, b->x, b->y, b->width, b->height,
                                radius, MZT_RGBA(255, 255, 255, 255), clip);
        } else {
            rendered_kind = MZT_FALLBACK_VINYL;
            emit_cover_placeholder(ui, elem, b, fallback, tint_rgb, radius, clip);
        }
    } else if (alpha < 255U) {
        rendered_kind = MZT_FALLBACK_REAL;
        if (ph_slot != 0U) {
            mzt_emit_image_xywh(ui, elem, ph_slot, b->x, b->y, b->width, b->height,
                                radius, MZT_RGBA(255, 255, 255, 255), clip);
        } else {
            emit_cover_placeholder(ui, elem, b, fallback, tint_rgb, radius, clip);
        }
        mzt_emit_image_xywh(ui, elem, slot, b->x, b->y, b->width, b->height,
                            radius, MZT_RGBA(255, 255, 255, alpha), clip);
    } else {
        rendered_kind = MZT_FALLBACK_REAL;
        mzt_emit_image_xywh(ui, elem, slot, b->x, b->y, b->width, b->height,
                            radius, MZT_RGBA(255, 255, 255, 255), clip);
    }
    uint32_t bd = selected_ring ? th->accent
                : (th->is_dark ? MZT_RGBA(255, 255, 255, 24) : MZT_RGBA(0, 0, 0, 26));
    mzt_emit_border(ui, elem, b, radius, selected_ring ? 1.5f : 1.0f, bd, clip);
    return rendered_kind;
}

static mzt_art_fallback_kind emit_cover_art_live(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                                 const gishur_box *b,
                                                 const char *audio_path, const char *art_key,
                                                 const char *explicit_png, const char *display_key,
                                                 float radius, bool selected_ring, uint16_t clip,
                                                 uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    return emit_cover_art_live_ex(ui, ipc, elem, b, audio_path, art_key, explicit_png, display_key, false,
                                  radius, selected_ring, clip, out_r, out_g, out_b);
}

static void emit_cover_art(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                           const char *audio_path, const char *album_key,
                           float radius, bool selected_ring, uint16_t clip,
                           uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    emit_cover_art_live_ex(ui, NULL, elem, b, audio_path, album_key, NULL, NULL, false,
                           radius, selected_ring, clip, out_r, out_g, out_b);
}

static void emit_current_cover_art(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                   const gishur_box *box, const char *audio_path, const char *key, uint16_t clip) {
    char display_key[48];
    snprintf(display_key, sizeof(display_key), "\x1f" "current:%llu", (unsigned long long)ipc->current_artwork_generation);
    const char *art_key = ipc->conn == MZT_CONN_CONNECTED ? "__current__" : key;
    emit_cover_art_live_ex(ui, ipc, elem, box, audio_path, art_key, ipc->current_artwork_path,
                           display_key, true, 3.0f, false, clip, NULL, NULL, NULL);
}

static void emit_ext_cover_art(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem, const gishur_box *b,
                               int item_index, const mzt_ext_item *it, int size_px, bool is_detail,
                               float radius, uint16_t clip) {
    if (ipc != NULL && ipc->conn == MZT_CONN_CONNECTED && ipc->ext_active_id[0] != '\0' &&
        it != NULL && it->artwork_ref[0] != '\0') {
        int req_tier = mzt_artwork_canonical_tier(size_px > 0 ? size_px : 256, false);
        (void)mzt_ext_vis_art_push(ui, item_index, req_tier, is_detail);
        char key[384];
        mzt_ext_format_art_key(ipc, it, key);
        emit_cover_art_live_ex(ui, ipc, elem, b, "", key, NULL, NULL, false,
                               radius, false, clip, NULL, NULL, NULL);
        return;
    }
    emit_cover_art_live_ex(ui, ipc, elem, b, "", "", NULL, NULL, false,
                           radius, false, clip, NULL, NULL, NULL);
}

static void emit_circular_avatar(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                 const gishur_box *b, const char *ext_id, const char *conn_id,
                                 const char *av_ref, const char *av_sha,
                                 const char *label, const char *handle,
                                 bool active_ring, bool on_accent, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    float radius = fminf(b->width, b->height) * 0.5f;
    bool live = (ipc != NULL && ipc->conn == MZT_CONN_CONNECTED);
    uint32_t fallback = th->is_dark
        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK
        : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
    uint32_t slot = fallback;
    if (live && ext_id != NULL && ext_id[0] != '\0' && av_ref != NULL && av_ref[0] != '\0') {
        char art_key[384];
        mzt_ext_format_avatar_key(ext_id, conn_id, av_ref, av_sha, art_key);
        const mzt_art_entry *ae = art_key[0] != '\0' ? mzt_ipc_artwork_entry(ipc, art_key) : NULL;
        const char *png = (ae != NULL && ae->path[0] != '\0') ? ae->path : NULL;
        const char *cid = (png != NULL && ae->content_id[0] != '\0') ? ae->content_id : NULL;
        if (png != NULL) {
            float sx = (ui->scale_x > 0.0f) ? ui->scale_x : 1.0f;
            float sy = (ui->scale_y > 0.0f) ? ui->scale_y : 1.0f;
            int phys_px = (int)lroundf(fmaxf(b->width * sx, b->height * sy));
            slot = mzt_icon_bank_resolve_png_presented_ex(&ui->icon_bank, ui->renderer_mut, th,
                                                          png, art_key, cid, false,
                                                          phys_px, NULL, NULL, NULL);
        }
    }
    if (slot != fallback) {
        mzt_emit_image_xywh(ui, elem, slot, b->x, b->y, b->width, b->height,
                            radius, MZT_RGBA(255, 255, 255, 255), clip);
    } else {
        uint32_t bg = on_accent ? MZT_RGBA(255, 255, 255, 44)
                    : (active_ring
                       ? (th->is_dark ? MZT_RGBA(255, 255, 255, 36) : MZT_RGBA(0, 0, 0, 24))
                       : (th->is_dark ? MZT_RGBA(255, 255, 255, 24) : MZT_RGBA(0, 0, 0, 16)));
        mzt_emit_fill(ui, elem, b, radius, bg, clip);
        char init[4];
        mzt_account_initials(label, handle, init);
        uint32_t fg = on_accent ? th->text_on_accent : th->text_primary;
        if (init[0] != '\0') {
            int sty = (b->width >= 27.0f) ? STYLE_SMALL_BOLD : STYLE_CAPTION_BOLD;
            mzt_emit_text(ui, elem, b, init, sty, fg, true, false, clip);
        } else {
            float cx = floorf(b->x + b->width * 0.5f);
            float head_d = floorf(b->height * 0.28f);
            if (head_d < 6.0f) head_d = 6.0f;
            float sh_w = floorf(b->width * 0.50f);
            float sh_h = floorf(b->height * 0.24f);
            mzt_emit_fill_xywh(ui, elem, cx - head_d * 0.5f, floorf(b->y + b->height * 0.21f),
                               head_d, head_d, head_d * 0.5f, fg, clip);
            mzt_emit_fill_xywh(ui, elem, cx - sh_w * 0.5f, floorf(b->y + b->height * 0.55f),
                               sh_w, sh_h, sh_h * 0.5f, fg, clip);
        }
    }
    uint32_t bd = active_ring ? th->accent
                : (on_accent ? MZT_RGBA(255, 255, 255, 96) : th->btn_border);
    mzt_emit_border(ui, elem, b, radius, active_ring ? 1.5f : 1.0f, bd, clip);
}

static void emit_dots_icon(mzt_ui *ui, uint32_t elem, const gishur_box *b, uint32_t col, uint16_t clip) {
    float cx = floorf(b->x + b->width * 0.5f);
    float cy = floorf(b->y + b->height * 0.5f) - 1.5f;
    mzt_emit_fill_xywh(ui, elem, cx - 7.5f, cy, 3.0f, 3.0f, 1.5f, col, clip);
    mzt_emit_fill_xywh(ui, elem, cx - 1.5f, cy, 3.0f, 3.0f, 1.5f, col, clip);
    mzt_emit_fill_xywh(ui, elem, cx + 4.5f, cy, 3.0f, 3.0f, 1.5f, col, clip);
}

static const char *ext_kind_label_str(const char *kind) {
    if (kind == NULL || kind[0] == '\0') return "Item";
    if (strcasecmp(kind, "track") == 0) return "Track";
    if (strcasecmp(kind, "recording") == 0) return "Song";
    if (strcasecmp(kind, "release") == 0 || strcasecmp(kind, "album") == 0) return "Album";
    if (strcasecmp(kind, "release_group") == 0) return "Release";
    if (strcasecmp(kind, "artist") == 0) return "Artist";
    if (strcasecmp(kind, "playlist") == 0) return "Playlist";
    if (strcasecmp(kind, "work") == 0) return "Work";
    if (strcasecmp(kind, "genre") == 0) return "Genre";
    if (strcasecmp(kind, "link") == 0) return "Link";
    return kind;
}

static int ext_compare_items(const mzt_ext_item *items, size_t item_count, int idx_a, int idx_b,
                             int pos_a, int pos_b, int sort_col, bool desc) {
    if (idx_a < 0 || (size_t)idx_a >= item_count || idx_b < 0 || (size_t)idx_b >= item_count) {
        return idx_a - idx_b;
    }
    const mzt_ext_item *a = &items[idx_a];
    const mzt_ext_item *b = &items[idx_b];
    int cmp = 0;
    switch ((mzt_col_kind)sort_col) {
    case MZT_CK_TITLE:
        cmp = strcasecmp(a->title, b->title);
        break;
    case MZT_CK_ARTIST:
        cmp = strcasecmp(a->artist, b->artist);
        break;
    case MZT_CK_ALBUM:
        cmp = strcasecmp(a->album, b->album);
        break;
    case MZT_CK_DATE:
        cmp = strcasecmp(a->released, b->released);
        break;
    case MZT_CK_RATING:
        cmp = (a->rating < b->rating) ? -1 : ((a->rating > b->rating) ? 1 : 0);
        break;
    case MZT_CK_DURATION:
        cmp = (a->duration_sec < b->duration_sec) ? -1 : ((a->duration_sec > b->duration_sec) ? 1 : 0);
        break;
    case MZT_CK_TRACK:
    default: {
        int pa = a->track_number > 0 ? a->track_number : (pos_a + 1);
        int pb = b->track_number > 0 ? b->track_number : (pos_b + 1);
        cmp = (pa < pb) ? -1 : ((pa > pb) ? 1 : 0);
        break;
    }
    }
    if (cmp == 0) cmp = (pos_a < pos_b) ? -1 : ((pos_a > pos_b) ? 1 : 0);
    return desc ? -cmp : cmp;
}

static void ext_sort_row_indices(const mzt_ext_item *items, size_t item_count,
                                 const int *src_rows, int count, int sort_col, bool desc,
                                 int *out_rows, int *out_orig_pos) {
    for (int i = 0; i < count; ++i) {
        out_rows[i] = src_rows[i];
        out_orig_pos[i] = i;
    }
    if (count <= 1 || (sort_col == MZT_CK_TRACK && !desc)) return;
    int *tmp_r = (int *)malloc((size_t)count * sizeof(*tmp_r));
    int *tmp_p = (int *)malloc((size_t)count * sizeof(*tmp_p));
    if (tmp_r == NULL || tmp_p == NULL) {
        free(tmp_r);
        free(tmp_p);
        return;
    }
    for (int width = 1; width < count; width *= 2) {
        for (int i = 0; i < count; i += 2 * width) {
            int mid = i + width;
            int end = i + 2 * width;
            if (mid > count) mid = count;
            if (end > count) end = count;
            int l = i, r = mid, k = i;
            while (l < mid && r < end) {
                if (ext_compare_items(items, item_count, out_rows[l], out_rows[r],
                                      out_orig_pos[l], out_orig_pos[r], sort_col, desc) <= 0) {
                    tmp_r[k] = out_rows[l];
                    tmp_p[k] = out_orig_pos[l];
                    l++;
                } else {
                    tmp_r[k] = out_rows[r];
                    tmp_p[k] = out_orig_pos[r];
                    r++;
                }
                k++;
            }
            while (l < mid) { tmp_r[k] = out_rows[l]; tmp_p[k] = out_orig_pos[l]; l++; k++; }
            while (r < end) { tmp_r[k] = out_rows[r]; tmp_p[k] = out_orig_pos[r]; r++; k++; }
        }
        memcpy(out_rows, tmp_r, (size_t)count * sizeof(*out_rows));
        memcpy(out_orig_pos, tmp_p, (size_t)count * sizeof(*out_orig_pos));
    }
    free(tmp_r);
    free(tmp_p);
}

static bool ext_ensure_sorted_cache(mzt_ui *ui, const mzt_ipc_state *ipc) {
    if (ui == NULL || ipc == NULL) return false;
    if (ui->ext_sort_cache_valid &&
        ui->ext_sort_cache_content_id == ipc->ext_content_id &&
        ui->ext_sort_cache_items_rev == ipc->ext_items_rev &&
        ui->ext_sort_cache_item_count == ipc->ext_item_count &&
        ui->ext_sort_cache_section_count == ipc->ext_section_count &&
        ui->ext_sort_cache_col == ui->ext_sort_col &&
        ui->ext_sort_cache_desc == ui->ext_sort_desc) {
        return true;
    }
    ui->ext_sort_cache_valid = false;
    size_t sec_cnt = ipc->ext_section_count;
    if (sec_cnt > (size_t)INT_MAX) return false;
    if ((int)sec_cnt > ui->ext_sort_cache_sec_cap) {
        int ncap = ui->ext_sort_cache_sec_cap > 0 ? ui->ext_sort_cache_sec_cap : 16;
        while (ncap < (int)sec_cnt) {
            if (ncap > INT_MAX / 2) { ncap = (int)sec_cnt; break; }
            ncap *= 2;
        }
        int *noff = (int *)malloc((size_t)ncap * sizeof(*noff));
        int *ncnt = (int *)malloc((size_t)ncap * sizeof(*ncnt));
        if (noff == NULL || ncnt == NULL) {
            free(noff);
            free(ncnt);
            return false;
        }
        free(ui->ext_sort_cache_sec_off);
        free(ui->ext_sort_cache_sec_cnt);
        ui->ext_sort_cache_sec_off = noff;
        ui->ext_sort_cache_sec_cnt = ncnt;
        ui->ext_sort_cache_sec_cap = ncap;
    }
    size_t total = 0U;
    for (size_t si = 0U; si < sec_cnt; ++si) {
        int rc = ipc->ext_sections[si].row_count;
        if (rc > 0) {
            if (total > (size_t)INT_MAX - (size_t)rc) return false;
            total += (size_t)rc;
        }
    }
    if ((int)total > ui->ext_sort_cache_cap) {
        int ncap = ui->ext_sort_cache_cap > 0 ? ui->ext_sort_cache_cap : 256;
        while (ncap < (int)total) {
            if (ncap > INT_MAX / 2) { ncap = (int)total; break; }
            ncap *= 2;
        }
        int *nrows = (int *)malloc((size_t)ncap * sizeof(*nrows));
        int *npos = (int *)malloc((size_t)ncap * sizeof(*npos));
        if (nrows == NULL || npos == NULL) {
            free(nrows);
            free(npos);
            return false;
        }
        free(ui->ext_sort_cache_rows);
        free(ui->ext_sort_cache_pos);
        ui->ext_sort_cache_rows = nrows;
        ui->ext_sort_cache_pos = npos;
        ui->ext_sort_cache_cap = ncap;
    }
    int off = 0;
    for (size_t si = 0U; si < sec_cnt; ++si) {
        const mzt_ext_section *sec = &ipc->ext_sections[si];
        int rc = sec->row_count > 0 ? sec->row_count : 0;
        ui->ext_sort_cache_sec_off[si] = off;
        ui->ext_sort_cache_sec_cnt[si] = rc;
        if (rc > 0 && sec->row_indices != NULL) {
            ext_sort_row_indices(ipc->ext_items, ipc->ext_item_count,
                                 sec->row_indices, rc,
                                 ui->ext_sort_col, ui->ext_sort_desc,
                                 ui->ext_sort_cache_rows + off,
                                 ui->ext_sort_cache_pos + off);
        }
        off += rc;
    }
    ui->ext_sort_cache_content_id = ipc->ext_content_id;
    ui->ext_sort_cache_items_rev = ipc->ext_items_rev;
    ui->ext_sort_cache_item_count = ipc->ext_item_count;
    ui->ext_sort_cache_section_count = sec_cnt;
    ui->ext_sort_cache_col = ui->ext_sort_col;
    ui->ext_sort_cache_desc = ui->ext_sort_desc;
    ui->ext_sort_cache_valid = true;
    return true;
}

/* In a sorted list, new rows can land above the last visible occurrence.
 * Absolute row numbers stay stable even for repeated tracks. */
static void ext_anchor_append(mzt_ui *ui, const mzt_ipc_state *st) {
    if (!ui->ext_page_ticket || ui->ext_page_measured || st->ext_loading ||
        ui->ext_paging.content_id != st->ext_content_id || st->ext_item_count <= ui->ext_page_start_count ||
        (ui->ext_sort_col == MZT_CK_TRACK && !ui->ext_sort_desc)) return;
    double bottom = ui->ext_scroll_y + ui->ext_last_vp_h;
    int pos = ui->ext_vis_order_count - 1;
    while (pos >= 0 && ui->ext_vis_order_y[pos] >= bottom) --pos;
    if (pos < 0) return;
    int anchor = ui->ext_vis_order[pos];
    for (size_t si = 0; si < st->ext_section_count; ++si) {
        const mzt_ext_section *sec = &st->ext_sections[si];
        if (!sec->is_list) continue;
        int k = 0;
        while (k < sec->row_count && sec->row_indices[k] != anchor) ++k;
        if (k == sec->row_count) continue;
        for (int j = k + 1; j < sec->row_count; ++j) {
            int row = sec->row_indices[j];
            if ((size_t)row >= ui->ext_page_start_count &&
                ext_compare_items(st->ext_items, st->ext_item_count, row, anchor, j, k,
                                  ui->ext_sort_col, ui->ext_sort_desc) < 0)
                ui->ext_scroll_y += ui->ext_vis_order_h[pos];
        }
        return;
    }
}

static bool ext_item_is_currently_playing(const mzt_ipc_state *ipc, const mzt_ext_item *it) {
    if (ipc == NULL || it == NULL || ipc->current_path[0] == '\0' || ipc->ext_active_id[0] == '\0') {
        return false;
    }
    const char *dkey = it->delivering_key[0] != '\0' ? it->delivering_key : it->key;
    if (dkey[0] == '\0') return false;
    char uri[384];
    mzt_ext_format_media_uri(ipc->ext_active_id, dkey, uri, sizeof(uri));
    return uri[0] != '\0' && strcmp(ipc->current_path, uri) == 0;
}

static void ext_solve_track_columns(const mzt_ui *ui, const mzt_ipc_state *ipc, bool show_pos,
                                    bool show_album, float content_w,
                                    mzt_col_table *out_tbl, mzt_col_solved *out_solved,
                                    float out_xs[MZT_MAX_TABLE_COLS]) {
    *out_tbl = ui->layout.ext_track_cols;
    int pos_idx = mzt_col_table_find_kind(out_tbl, MZT_CK_TRACK);
    if (pos_idx >= 0 && !show_pos) out_tbl->cols[pos_idx].visible = false;
    int alb_idx = mzt_col_table_find_kind(out_tbl, MZT_CK_ALBUM);
    if (alb_idx >= 0 && !show_album) out_tbl->cols[alb_idx].visible = false;
    (void)ipc;
    mzt_columns_solve(out_tbl, MZT_ART_SEPARATE, content_w - 12.0f, 6.0f, out_solved);
    float cx = 6.0f;
    for (int c = 0; c < out_solved->count; ++c) {
        out_xs[c] = cx;
        cx += out_solved->widths[c] + 6.0f;
    }
}

static bool mzt_ext_hits_push_clipped(mzt_ui *ui, mzt_ext_hit_kind kind, const gishur_box *rect,
                                      const gishur_box *vp, int index, int aux);

static void emit_ext_track_table_header(mzt_ui *ui, const gishur_box *vp, float content_x, float cy,
                                        float content_w, int sec_idx,
                                        const mzt_col_table *tbl, const mzt_col_solved *solved,
                                        const float rel_xs[MZT_MAX_TABLE_COLS],
                                        bool mouse_in_vp, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    gishur_box mhb = {content_x, cy, content_w, 24.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_LIST_VIEWPORT, &mhb, 3.0f, th->table_header_bg, clip);
    mzt_emit_fill_xywh(ui, ID_LIST_VIEWPORT, mhb.x, mhb.y + mhb.height - 1.0f, mhb.width, 1.0f,
                       0.0f, th->hairline_dark, clip);
    (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_LIST_HDR, &mhb, vp, sec_idx, 0);

    mzt_ext_hdr_zone hz;
    memset(&hz, 0, sizeof(hz));
    hz.rect = mhb;
    hz.content_x = content_x;
    hz.solved = *solved;
    for (int c = 0; c < solved->count; ++c) {
        const mzt_col_spec *cs = &tbl->cols[solved->col_indices[c]];
        gishur_box cb = {content_x + rel_xs[c], mhb.y, solved->widths[c], mhb.height,
                         gishur_attach_idx_invalid(), 0U};
        hz.col_x[c] = cb.x;
        hz.col_w[c] = cb.width;
        bool dragging_col = ui->drag_col_reorder_is_ext && (ui->drag_col_reorder_vis == c && ui->drag_col_reorder_active);
        bool chov = (cs->kind != MZT_CK_COVER) && mouse_in_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
        if (dragging_col) {
            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 3.0f, th->tab_active_bg, clip);
            mzt_emit_border(ui, ID_LIST_VIEWPORT, &cb, 3.0f, 1.0f, th->accent, clip);
        } else if (chov) {
            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 3.0f, th->row_hover, clip);
        }
        bool is_sorted = (cs->kind != MZT_CK_COVER && ui->ext_sort_col == (int)cs->kind);
        uint32_t hdr_fg = (dragging_col || is_sorted) ? th->accent : th->text_secondary;
        uint32_t hdr_st = is_sorted ? STYLE_SMALL_BOLD : STYLE_CAPTION_BOLD;
        gishur_box tb = cb;
        if (is_sorted && tb.width > 20.0f) {
            if (cs->right_align) {
                tb.width -= 14.0f;
            }
        }
        mzt_emit_text(ui, ID_LIST_VIEWPORT, &tb, cs->label, hdr_st, hdr_fg,
                      cs->kind == MZT_CK_COVER, cs->right_align, clip);
        if (is_sorted && cb.width > 16.0f) {
            float lw = mzt_measure_text_w(ui, cs->label, hdr_st);
            float ix = cs->right_align
                ? (cb.x + cb.width - 11.0f)
                : fminf(cb.x + lw + 5.0f, cb.x + cb.width - 11.0f);
            mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT,
                                ui->ext_sort_desc ? MZT_IMG_CHEVRON_DOWN : MZT_IMG_CHEVRON_UP,
                                ix, floorf(cb.y + (cb.height - 10.0f) * 0.5f),
                                10.0f, 10.0f, 0.0f, hdr_fg, clip);
        }
        if (c + 1 < solved->count) {
            bool h_act = (ui->drag_col_is_ext && ui->drag_col_handle == c) ||
                         (mouse_in_vp && ui->hover_col_handle == c && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &mhb));
            mzt_emit_fill_xywh(ui, ID_LIST_VIEWPORT,
                               cb.x + cb.width + (h_act ? 2.0f : 3.0f), mhb.y + 3.0f,
                               h_act ? 2.0f : 1.0f, mhb.height - 6.0f, 0.0f,
                               h_act ? th->accent : th->hairline_dark, clip);
        }
        if (cs->kind != MZT_CK_COVER) {
            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_LIST_COL_HDR, &cb, vp, sec_idx, (int)cs->kind);
        }
    }
    if (vp != NULL && mhb.y + mhb.height > vp->y && mhb.y < vp->y + vp->height) {
        (void)mzt_ext_hdr_zones_push(ui, &hz);
    }
}

static bool emit_moving_label(mzt_ui *ui, mzt_label label, uint32_t elem, const gishur_box *box,
                              const char *text, uint32_t style, uint32_t color, uint16_t clip) {
    gishur_box copies[2];
    if (!mzt_marquee_layout(ui, label, box, text, style, &clip, copies)) return false;
    const char *copy = mzt_arena_printf(ui, "%s", text);
    for (int i = 0; i < 2; ++i)
        mzt_emit_text_raw(ui, elem, &copies[i], copy, (uint32_t)strlen(copy), style, color, clip);
    return true;
}

static void emit_label(mzt_ui *ui, mzt_label label, uint32_t elem, const gishur_box *box,
                       const char *text, uint32_t style, uint32_t color, bool center, bool right, uint16_t clip) {
    if (!emit_moving_label(ui, label, elem, box, text, style, color, clip))
        mzt_emit_text(ui, elem, box, text, style, color, center, right, clip);
}

static void emit_search_line(mzt_ui *ui, mzt_label label, uint32_t elem, const gishur_box *box,
                             const char *text, const char *query, const mzt_span *spans, int count,
                             uint32_t style, uint32_t color, uint16_t clip) {
    gishur_box copies[2] = {*box};
    int lines = mzt_marquee_layout(ui, label, box, text, style, &clip, copies) ? 2 : 1;
    for (int i = 0; i < lines; ++i) {
        if (count > 0)
            mzt_emit_span_highlighted_text(ui, elem, &copies[i], text, spans, count, style, STYLE_SMALL_BOLD,
                                           color, ui->theme->accent, clip);
        else
            mzt_emit_highlighted_text(ui, elem, &copies[i], text, query, style, STYLE_SMALL_BOLD,
                                      color, ui->theme->accent, clip);
    }
}

static mzt_label playback_label(const mzt_ipc_state *ipc, uint32_t field, bool automatic) {
    return (mzt_label){automatic ? ID_RS_INFO_PANE : ID_PB_TITLE_GRP, field,
        ipc->current_occurrence_id[0] ? ipc->current_occurrence_id : ipc->current_path,
        ipc->current_track_gen, .automatic = automatic};
}

static void emit_ext_card_caption(mzt_ui *ui, const gishur_box *card, const gishur_box *cover,
                                  int row, uint16_t clip, const mzt_ext_item *item,
                                  const char *title, const char *subtitle) {
    mzt_label label = {ID_EXT_CARD_0_BASE, 0, item ? item->key : title, item ? item->item_serial : 0,
                       .focused = mzt_ext_sel_focus(ui) == row, .target = card};
    gishur_box line = {card->x + 6, cover->y + cover->height + 5, card->width - 12, 16,
                       gishur_attach_idx_invalid(), 0U};
    emit_label(ui, label, ID_LIST_VIEWPORT, &line, title, STYLE_SMALL_BOLD, ui->theme->text_primary,
               false, false, clip);
    label.field = 1;
    line.y += 17;
    line.height = 14;
    emit_label(ui, label, ID_LIST_VIEWPORT, &line, subtitle, STYLE_CAPTION, ui->theme->text_muted,
               false, false, clip);
}

static void emit_ext_detail_labels(mzt_ui *ui, const mzt_ipc_state *ipc, float x, float y, float w,
                                   const char *meta, uint16_t clip, const gishur_box *clip_rect,
                                   bool allow_hover) {
    const mzt_theme *th = ui->theme;
    mzt_label label = {ID_EXT_TITLE, 0, ipc->ext_detail_root.key, .serial = ipc->ext_detail_serial};
    gishur_box line = {x, y + 8, w, 16, gishur_attach_idx_invalid(), 0U};
    emit_label(ui, label, ID_LIST_VIEWPORT, &line, meta, STYLE_CAPTION, th->text_muted, false, false, clip);
    label.field = 1;
    line.y = y + 25;
    line.height = 24;
    emit_label(ui, label, ID_LIST_VIEWPORT, &line, ipc->ext_detail_title[0] ? ipc->ext_detail_title : "Details",
               STYLE_HEADING, th->text_primary, false, false, clip);
    label.field = 2;
    line.y = y + 51;
    line.height = 18;

    const mzt_ext_item *root = ipc->ext_has_detail_root ? &ipc->ext_detail_root : NULL;
    if (root != NULL && root->credit_count > 0) {
        float cx = x;
        float max_x = x + w;
        mzt_text_style st = mzt_style_info_for(ui, STYLE_SMALL);
        float ul_y = floorf(line.y + (line.height + st.size) * 0.5f);
        if (ul_y > line.y + line.height - 1.0f) ul_y = line.y + line.height - 1.0f;
        bool wrote_any = false;
        for (int ci = 0; ci < root->credit_count && cx < max_x - 16.0f; ++ci) {
            const mzt_ext_credit *cr = &root->credits[ci];
            const char *cname = cr->name[0] != '\0' ? cr->name : cr->artist_key;
            if (cname[0] != '\0') {
                float cw = mzt_measure_text_w(ui, cname, STYLE_SMALL);
                float avail = max_x - cx;
                if (cw > avail) cw = avail;
                if (cw < 4.0f) break;
                gishur_box cb = {cx, line.y, cw, line.height, gishur_attach_idx_invalid(), 0U};
                bool clickable = cr->has_artist && cr->artist_key[0] != '\0';
                bool chov = clickable && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
                mzt_emit_text(ui, ID_LIST_VIEWPORT, &cb, cname, STYLE_SMALL,
                              chov ? th->accent : th->text_secondary, false, false, clip);
                if (clickable) {
                    if (chov) {
                        mzt_emit_fill_xywh(ui, ID_LIST_VIEWPORT, cb.x, ul_y, cb.width, 1.0f,
                                           0.0f, th->accent, clip);
                    }
                    if (mzt_hover_hit(ui, &cb, allow_hover)) {
                        ui->hover_text = mzt_arena_printf(ui, "Go to %s", cname);
                    }
                    (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_DETAIL_CREDIT, &cb, clip_rect, ci, 0);
                }
                cx += cw;
                wrote_any = true;
            }
            if (cr->join[0] != '\0' && cx < max_x - 6.0f) {
                float jw = mzt_measure_text_w(ui, cr->join, STYLE_SMALL);
                float avail = max_x - cx;
                if (jw > avail) jw = avail;
                if (jw >= 2.0f) {
                    gishur_box jb = {cx, line.y, jw, line.height, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_LIST_VIEWPORT, &jb, cr->join, STYLE_SMALL,
                                  th->text_secondary, false, false, clip);
                    cx += jw;
                }
            }
        }
        if (root->released[0] != '\0' && cx < max_x - 24.0f) {
            const char *rel_txt = wrote_any
                ? mzt_arena_printf(ui, ", %s", root->released)
                : root->released;
            gishur_box rb = {cx, line.y, max_x - cx, line.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_LIST_VIEWPORT, &rb, rel_txt, STYLE_SMALL, th->text_muted, false, false, clip);
        }
        return;
    }

    if (root != NULL && root->artist_key[0] != '\0') {
        const char *aname = root->artist_name[0] != '\0'
            ? root->artist_name : (root->artist[0] != '\0' ? root->artist : "Artist");
        float aw = mzt_measure_text_w(ui, aname, STYLE_SMALL);
        if (aw > w) aw = w;
        gishur_box ab = {x, line.y, aw, line.height, gishur_attach_idx_invalid(), 0U};
        bool ahov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ab);
        mzt_emit_text(ui, ID_LIST_VIEWPORT, &ab, aname, STYLE_SMALL,
                      ahov ? th->accent : th->text_secondary, false, false, clip);
        if (ahov) {
            mzt_text_style st = mzt_style_info_for(ui, STYLE_SMALL);
            float ul_y = floorf(ab.y + (ab.height + st.size) * 0.5f);
            if (ul_y > ab.y + ab.height - 1.0f) ul_y = ab.y + ab.height - 1.0f;
            mzt_emit_fill_xywh(ui, ID_LIST_VIEWPORT, ab.x, ul_y, ab.width, 1.0f, 0.0f, th->accent, clip);
        }
        if (mzt_hover_hit(ui, &ab, allow_hover)) {
            ui->hover_text = mzt_arena_printf(ui, "Go to %s", aname);
        }
        (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_DETAIL_CREDIT, &ab, clip_rect, -1, 0);
        if (root->released[0] != '\0' && x + aw < x + w - 24.0f) {
            const char *rel_txt = mzt_arena_printf(ui, ", %s", root->released);
            gishur_box rb = {x + aw, line.y, w - aw, line.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_LIST_VIEWPORT, &rb, rel_txt, STYLE_SMALL, th->text_muted, false, false, clip);
        }
        return;
    }

    emit_label(ui, label, ID_LIST_VIEWPORT, &line, ipc->ext_detail_subtitle, STYLE_SMALL,
               th->text_secondary, false, false, clip);
}

static const char *tooltip_append(mzt_ui *ui, const char *base, const char *line) {
    if (line == NULL || line[0] == '\0') return base;
    if (base == NULL || base[0] == '\0') return line;
    return mzt_arena_printf(ui, "%s\n%s", base, line);
}

static void hover_append_if_truncated(mzt_ui *ui, const gishur_box *cell, bool enabled,
                                      const char *text, uint32_t style_id) {
    if (ui == NULL || cell == NULL || text == NULL || text[0] == '\0' || cell->width <= 1.0f) return;
    if (mzt_measure_text_w(ui, text, style_id) <= cell->width + 0.5f) return;
    if (mzt_hover_hit(ui, cell, enabled)) {
        ui->hover_text = tooltip_append(ui, ui->hover_text, text);
    }
}

static void emit_playing_eq_glyph(mzt_ui *ui, uint32_t elem, const mzt_ipc_state *ipc,
                                  float x, float y, float sz, uint32_t col, uint16_t clip) {
    bool playing = (ipc != NULL && ipc->is_playing);
    bool animate = (playing && !ui->system_reduced_motion);
    float bar_w = 2.0f;
    float gap = (sz >= 11.5f) ? 2.0f : 1.5f;
    float total_w = 3.0f * bar_w + 2.0f * gap;
    float bx0 = x + (sz - total_w) * 0.5f;
    float bottom = y + sz;

    float hfrac[3];
    if (animate) {
        double t = (ui->frame_now_ms > 0.0 ? ui->frame_now_ms : mzt_now_ms()) * 0.001;
        static const double freq[3] = {4.2, 5.7, 3.3};
        static const double phase[3] = {0.0, 2.1, 4.3};
        for (int i = 0; i < 3; ++i) {
            double s = 0.5 + 0.5 * sin(t * freq[i] + phase[i]);
            hfrac[i] = (float)(0.25 + 0.70 * s);
        }
    } else if (playing) {
        hfrac[0] = 0.48f;
        hfrac[1] = 0.90f;
        hfrac[2] = 0.36f;
    } else {
        hfrac[0] = 0.32f;
        hfrac[1] = 0.46f;
        hfrac[2] = 0.32f;
    }
    for (int i = 0; i < 3; ++i) {
        float bh = fmaxf(bar_w, sz * hfrac[i]);
        mzt_emit_fill_xywh(ui, elem, bx0 + (float)i * (bar_w + gap), bottom - bh,
                           bar_w, bh, bar_w * 0.5f, col, clip);
    }
}

static void emit_ext_track_table_row(mzt_ui *ui, const mzt_ipc_state *ipc, const gishur_box *vp,
                                     float content_x, float ry, float content_w, float row_h,
                                     int sec_idx, int ridx, int display_pos, int visual_idx,
                                     const mzt_ext_item *it, bool is_detail,
                                     const mzt_col_table *tbl, const mzt_col_solved *solved,
                                     const float rel_xs[MZT_MAX_TABLE_COLS],
                                     bool mouse_in_vp, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    gishur_box rb = {content_x, ry, content_w, row_h, gishur_attach_idx_invalid(), 0U};
    bool sel = mzt_ext_sel_contains(ui, ridx);
    bool focused = (mzt_ext_sel_focus(ui) == ridx);
    bool hov = mouse_in_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
    bool saved = mzt_catalogue_saved_row(ipc, (size_t)ridx);
    bool playing = !saved && ext_item_is_currently_playing(ipc, it);
    bool unavailable = !saved && !it->playable;
    if (unavailable && mzt_hover_hit(ui, &rb, hov)) {
        ui->hover_text = "Track unavailable";
    }
    uint32_t rbg = sel ? th->row_selected
                 : (playing ? th->row_playing
                    : (hov ? th->row_hover : ((visual_idx % 2 == 1) ? th->row_alt : th->surface_content)));
    mzt_emit_fill(ui, ID_LIST_VIEWPORT, &rb, 0.0f, rbg, clip);
    if (focused && !sel) {
        mzt_emit_border(ui, ID_LIST_VIEWPORT, &rb, 2.0f, 1.0f, th->accent, clip);
    }

    (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_LIST_ROW, &rb, vp, ridx, sec_idx);

    uint32_t col_pri = sel ? th->text_primary : (playing ? th->row_playing_text : th->text_primary);
    uint32_t col_sec = mzt_row_detail(th, sel, playing, th->text_secondary);
    uint32_t col_mut = mzt_row_detail(th, sel, playing, th->text_muted);

    for (int c = 0; c < solved->count; ++c) {
        const mzt_col_spec *cs = &tbl->cols[solved->col_indices[c]];
        gishur_box cb = {content_x + rel_xs[c], rb.y, solved->widths[c], rb.height,
                         gishur_attach_idx_invalid(), 0U};
        mzt_label label = {ID_EXT_MIX_ROW_BASE, (uint32_t)cs->kind, it->key, it->item_serial, .focused = focused};
        switch (cs->kind) {
        case MZT_CK_TRACK:
            if (playing) {
                float isz = 12.0f;
                emit_playing_eq_glyph(ui, ID_LIST_VIEWPORT, ipc,
                                      cb.x + cb.width - isz - 2.0f,
                                      floorf(cb.y + (cb.height - isz) * 0.5f),
                                      isz, th->ok_green, clip);
            } else {
                int num = it->track_number > 0 ? it->track_number : display_pos;
                mzt_emit_text(ui, ID_LIST_VIEWPORT, &cb, mzt_arena_printf(ui, "%d", num),
                              STYLE_MONO, col_mut, false, true, clip);
            }
            break;
        case MZT_CK_COVER: {
            float tsz = fminf(fmaxf(row_h - 6.0f, 16.0f), fminf(cb.width - 4.0f, 36.0f));
            gishur_box thb = {floorf(cb.x + (cb.width - tsz) * 0.5f),
                              floorf(cb.y + (cb.height - tsz) * 0.5f),
                              tsz, tsz, gishur_attach_idx_invalid(), 0U};
            float esx = (ui->scale_x > 0.0f) ? ui->scale_x : 1.0f;
            float esy = (ui->scale_y > 0.0f) ? ui->scale_y : 1.0f;
            int row_phys = (int)ceilf(fmaxf(thb.width * esx, thb.height * esy));
            int row_req = mzt_artwork_canonical_tier(row_phys, false);
            emit_ext_cover_art(ui, ipc, ID_LIST_VIEWPORT, &thb, ridx, it, row_req, is_detail, 2.0f, clip);
            break;
        }
        case MZT_CK_TITLE: {
            if (saved) {
                float width = mzt_measure_text_w(ui, "Saved", STYLE_CAPTION_BOLD) + 8.0f;
                mzt_emit_text(ui, ID_LIST_VIEWPORT, &cb, "Saved", STYLE_CAPTION_BOLD, col_sec, false, false, clip);
                cb.x += width;
                cb.width = fmaxf(0, cb.width - width);
            }
            uint32_t tst = playing ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM;
            hover_append_if_truncated(ui, &cb, hov, it->title, tst);
            emit_label(ui, label, ID_LIST_VIEWPORT, &cb, it->title, tst,
                       col_pri, false, false, clip);
            break;
        }
        case MZT_CK_ARTIST:
            hover_append_if_truncated(ui, &cb, hov, it->artist, STYLE_SMALL);
            emit_label(ui, label, ID_LIST_VIEWPORT, &cb, it->artist, STYLE_SMALL,
                          col_sec, false, false, clip);
            break;
        case MZT_CK_ALBUM:
            hover_append_if_truncated(ui, &cb, hov, it->album, STYLE_SMALL);
            emit_label(ui, label, ID_LIST_VIEWPORT, &cb, it->album, STYLE_SMALL,
                          col_sec, false, false, clip);
            break;
        case MZT_CK_DATE:
            emit_label(ui, label, ID_LIST_VIEWPORT, &cb, it->released, STYLE_CAPTION,
                          col_mut, false, false, clip);
            break;
        case MZT_CK_RATING: {
            int rval = it->rating >= 0 ? it->rating : 0;
            bool rhov = !saved && mouse_in_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
            if (rhov) {
                float relx = ui->mouse_x - (cb.x + 4.0f);
                int hstep = (int)floorf(relx / 5.5f + 0.5f);
                if (hstep < 0) hstep = 0;
                if (hstep > 10) hstep = 10;
                rval = hstep * 10;
            }
            mzt_emit_stars_row(ui, ID_LIST_VIEWPORT, cb.x + 4.0f, cb.y + cb.height * 0.5f,
                               rval, 11.0f, 10.5f, sel, rhov || rval > 0, clip);
            if (!saved) (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_LIST_RATING, &cb, vp, ridx, sec_idx);
            break;
        }
        case MZT_CK_DURATION: {
            char ds[32] = "";
            if (it->duration_sec > 0.01) mzt_format_duration(it->duration_sec, ds);
            emit_label(ui, label, ID_LIST_VIEWPORT, &cb, ds, STYLE_MONO, col_sec, false, true, clip);
            break;
        }
        default:
            break;
        }
    }
}

/* Helper: two-line centered text wrapping for AlbumGrid cards. */
static void emit_aligned_two_line(mzt_ui *ui, const mzt_label *label, uint32_t elem, float x, float y, float w,
                                  const char *text, uint32_t style_id, uint32_t col,
                                  bool center_x, bool right_x, uint16_t clip) {
    if (text == NULL || text[0] == '\0' || w <= 8.0f) return;
    size_t len = strlen(text);
    size_t l1_len = len;
    size_t l2_off = len;
    gishur_box l1 = {x, y, w, 14.0f, gishur_attach_idx_invalid(), 0U};
    bool wrapped = mzt_wrap_two_lines(ui, text, len, w, style_id, &l1_len, &l2_off);
    if (label && (!wrapped || mzt_measure_text_w(ui, text + l2_off, style_id) > w) &&
        emit_moving_label(ui, *label, elem, &l1, text, style_id, col, clip)) return;
    if (!wrapped) {
        mzt_emit_text(ui, elem, &l1, text, style_id, col, center_x, right_x, clip);
        return;
    }
    const char *s1 = mzt_arena_printf(ui, "%.*s", (int)l1_len, text);
    const char *s2 = text + l2_off;
    mzt_emit_text(ui, elem, &l1, s1, style_id, col, center_x, right_x, clip);
    gishur_box l2 = {x, y + 14.0f, w, 14.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &l2, s2, style_id, col, center_x, right_x, clip);
}

bool mzt_hover_hit(mzt_ui *ui, const gishur_box *box, bool enabled) {
    if (ui->hover_deadline_ms == 0.0 || !enabled ||
        !mzt_point_in_box(ui->mouse_x, ui->mouse_y, box)) return false;
    ui->hover_target = true;
    return ui->hover_due;
}

static void emit_hover_tooltip(mzt_ui *ui, float vw, float vh) {
    ui->hover_visible = false;
    if (!ui->hover_target) {
        ui->hover_deadline_ms = 0.0;
        return;
    }
    const char *text = ui->hover_text;
    if (text == NULL || text[0] == '\0') {
        if (ui->hover_due) ui->hover_deadline_ms = 0.0;
        return;
    }

    enum { MAX_TOOLTIP_LINES = 32 };
    const char *lines[MAX_TOOLTIP_LINES];
    size_t count = 0U;
    float w = 0.0f;
    const float max_w = fminf(460.0f, vw - 28.0f);
    const float line_h = fmaxf(17.0f, mzt_style_info_for(ui, STYLE_SMALL).size + 4.0f);
    size_t max_lines = (size_t)fminf((float)MAX_TOOLTIP_LINES, floorf((vh - 18.0f) / line_h));
    while (*text != '\0' && count < max_lines) {
        const char *end = strchr(text, '\n');
        size_t len = end != NULL ? (size_t)(end - text) : strlen(text);
        size_t first = len, next = len;
        if (count + 1U < max_lines) {
            (void)mzt_wrap_two_lines(ui, text, len, max_w, STYLE_SMALL, &first, &next);
        }
        if (first != 0U) {
            const char *line = mzt_arena_printf(ui, "%.*s", (int)first, text);
            lines[count++] = line;
            w = fmaxf(w, fminf(max_w, mzt_measure_text_w(ui, line, STYLE_SMALL)));
        }
        text = next < len ? text + next : end != NULL ? end + 1 : text + len;
    }
    if (count == 0U) return;
    w += 16.0f;
    float h = 10.0f + (float)count * line_h;
    float x = fmaxf(2.0f, fminf(ui->mouse_x + 12.0f, vw - w - 2.0f));
    float y = ui->mouse_y + 18.0f;
    if (y + h > vh - 2.0f) y = ui->mouse_y - h - 10.0f;
    y = fmaxf(2.0f, fminf(y, vh - h - 2.0f));
    gishur_box box = {x, y, w, h, gishur_attach_idx_invalid(), 0U};
    const mzt_theme *th = ui->theme;
    mzt_emit_fill(ui, ID_S3D_TOOLTIP, &box, 5.0f, th->surface_content, 0U);
    mzt_emit_border(ui, ID_S3D_TOOLTIP, &box, 5.0f, 1.0f, th->btn_border, 0U);
    for (size_t i = 0U; i < count; ++i) {
        gishur_box line = {x + 8.0f, y + 5.0f + (float)i * line_h, w - 16.0f, line_h,
                           gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_S3D_TOOLTIP, &line, lines[i], STYLE_SMALL, th->text_primary, false, false, 0U);
    }
    ui->hover_box = box;
    ui->hover_visible = true;
}

static const char *track_stall(const mzt_ipc_state *ipc, const mzt_track *track) {
    return track != NULL && ipc->stalled_occurrence_id[0] != '\0' &&
        strcmp(track->occurrence_id, ipc->stalled_occurrence_id) == 0 ? ipc->stall_message : "";
}

static const mzt_radio_reason *track_radio_reason(const mzt_ipc_state *ipc, const mzt_track *track) {
    const mzt_radio_reason *by_path = NULL;
    for (size_t i = 0U; i < ipc->radio_reason_count; ++i) {
        const mzt_radio_reason *reason = &ipc->radio_reasons[i];
        if (reason->occurrence_id[0] != '\0' && strcmp(reason->occurrence_id, track->occurrence_id) == 0) {
            return reason;
        }
        if (track->path[0] != '\0' && strcmp(reason->path, track->path) == 0) by_path = reason;
    }
    return by_path;
}

static const char *hover_rating(mzt_ui *ui, int rating) {
    return rating >= 0 && rating <= 100 ? mzt_arena_printf(ui, "Rating %d/100", rating) : "Unrated";
}

static const char *hover_track(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_track *track,
                               const mzt_playlist_track *playlist, int priority) {
    const char *tooltip = NULL;
    if (playlist != NULL) {
        const char *match = playlist->status;
        if (match[0] != '\0' && strcasecmp(match, "matched") != 0) {
            tooltip = tooltip_append(ui, tooltip, mzt_arena_printf(ui, "Match: %s", match));
        }
        if (playlist->route_kind[0] != '\0') {
            tooltip = tooltip_append(ui, tooltip,
                playlist->route_message[0] ? playlist->route_message : "Playback route unavailable");
        }
    }
    if (track == NULL) return tooltip;
    if (priority > 0) {
        tooltip = tooltip_append(ui, tooltip, mzt_arena_printf(ui, "Play Next #%d", priority));
    }
    const char *stall = track_stall(ipc, track);
    if (stall[0] != '\0') {
        tooltip = tooltip_append(ui, tooltip, mzt_arena_printf(ui, "Playback stalled: %s", stall));
    }
    if (track->missing) {
        tooltip = tooltip_append(ui, tooltip, "File unavailable");
    }
    if (track->route_issue_kind[0] != '\0') {
        tooltip = tooltip_append(ui, tooltip,
            track->route_issue_message[0] ? track->route_issue_message : "Playback route unavailable");
    }
    if (track->is_radio_pick) {
        const mzt_radio_reason *reason = track_radio_reason(ipc, track);
        if (reason != NULL) {
            /* The runtime's sentence already opens with "Radio pick". */
            tooltip = tooltip_append(ui, tooltip, reason->sentence[0] != '\0' ? reason->sentence : "Radio pick");
            if (reason->breakdown[0] != '\0') tooltip = tooltip_append(ui, tooltip, reason->breakdown);
        } else {
            tooltip = tooltip_append(ui, tooltip, "Radio pick");
        }
    }
    return tooltip;
}

static int queue_priority(const mzt_ipc_state *ipc, const mzt_track *track, bool live) {
    if (track == NULL) return 0;
    if (live && ipc->play_next_boundary_known) {
        return track->index > ipc->current_index && track->index < ipc->play_next_insert_index
            ? track->index - ipc->current_index : 0;
    }
    return track->play_next_ordinal;
}

static bool emit_queue_number_indicator(mzt_ui *ui, uint32_t id, const gishur_box *box,
                                        const mzt_track *track, int priority, uint16_t clip) {
    if (track == NULL) return false;
    const mzt_theme *th = ui->theme;
    if (track->missing) {
        mzt_emit_image_xywh(ui, id, MZT_IMG_CLOSE_X, box->x + box->width - 12.0f,
                            box->y + (box->height - 10.0f) * 0.5f, 10.0f, 10.0f, 0.0f, th->err_text, clip);
        return true;
    }
    if (priority <= 0 || ui->hide_queue_play_next_badge) return false;
    float x = box->x + box->width - 24.0f;
    mzt_emit_image_xywh(ui, id, MZT_IMG_TRI_RIGHT, x, box->y + (box->height - 8.0f) * 0.5f,
                        8.0f, 8.0f, 0.0f, th->accent, clip);
    gishur_box num = {x + 8.0f, box->y, 16.0f, box->height, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, id, &num, mzt_arena_printf(ui, "%d", priority),
                  STYLE_CAPTION_BOLD, th->accent, true, false, clip);
    return true;
}

static void emit_queue_title(mzt_ui *ui, mzt_label label, uint32_t id, gishur_box box, const mzt_track *track,
                             int priority, const char *title, uint32_t style, uint32_t fg,
                             bool allow_hover, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    if (track != NULL) {
        if (track->is_radio_pick && box.width > 20.0f) {
            mzt_emit_image_xywh(ui, id, MZT_IMG_RADIO, box.x, box.y + (box.height - 12.0f) * 0.5f,
                                12.0f, 12.0f, 0.0f, th->text_muted, clip);
            box.x += 16.0f;
            box.width -= 16.0f;
        }
        if (priority > 0 && box.width > 32.0f &&
            (ui->show_queue_play_next_title || (track->missing && !ui->hide_queue_play_next_badge))) {
            gishur_box ordinal = {box.x + box.width - 24.0f, box.y, 24.0f, box.height,
                                  gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, id, &ordinal, mzt_arena_printf(ui, "▸%d", priority),
                          STYLE_CAPTION_BOLD, th->accent, false, true, clip);
            box.width -= 28.0f;
        }
    }
    hover_append_if_truncated(ui, &box, allow_hover, title, style);
    emit_label(ui, label, id, &box, title, style, fg, false, false, clip);
}

static const char *queue_indicator_title(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_track *track,
                                         const char *title) {
    if (track == NULL) return title;
    if (track->route_issue_kind[0] != '\0') title = mzt_arena_printf(ui, "⊘ %s", title);
    const char *stall = track_stall(ipc, track);
    return stall[0] ? mzt_arena_printf(ui, "%s (%s)", title, stall) : title;
}

int mzt_stop_after_seconds(const mzt_ipc_state *ipc, double now_ms) {
    if (!ipc->stop_after_active || ipc->stop_after_deadline_ms <= 0.0) return 0;
    return (int)fmin(86400.0, fmax(0.0, ceil((ipc->stop_after_deadline_ms - now_ms) / 1000.0)));
}

int mzt_dsd_seconds(const mzt_ipc_state *ipc, double now_ms) {
    if (ipc->conn != MZT_CONN_CONNECTED || ipc->dsd_prompt_id == 0ULL) return 0;
    return (int)fmin(3600.0, fmax(0.0, ceil(((double)ipc->dsd_deadline_ms - now_ms) / 1000.0)));
}

static void push_status_strip(mzt_ui *ui, gishur_node_idx parent, uint32_t id) {
    gishur_decl strip = gishur_decl_default(gishur_id_make(id), parent);
    strip.width = gishur_size_grow(0.0f, 0.0f);
    strip.height = gishur_size_fixed(30.0f);
    mzt_push_node(ui->gctx, &strip);
}

static gishur_box status_action(const gishur_box *strip, float right, float width) {
    return (gishur_box){strip->x + strip->width - right - width, strip->y + 3.0f, width, 24.0f,
                        gishur_attach_idx_invalid(), 0U};
}

static void emit_status_strip(mzt_ui *ui, uint32_t id, const gishur_box *strip,
                              const char *message, float buttons_width, uint32_t color) {
    mzt_emit_fill(ui, id, strip, 0.0f, ui->theme->status_bg, 0U);
    mzt_emit_image_xywh(ui, id, MZT_IMG_ALERT, strip->x + 10.0f, strip->y + 8.0f,
                        14.0f, 14.0f, 0.0f, color, 0U);
    gishur_box label = {strip->x + 32.0f, strip->y, strip->width - buttons_width - 40.0f, strip->height,
                        gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, id, &label, message, STYLE_SMALL, ui->theme->text_primary, false, false, 0U);
}

static const char *catalogue_state_label(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_ext_info *ext) {
    if (ipc->ext_presentation_fallback) return "Showing standard details";
    if (ext == NULL) return NULL;
    for (size_t i = 0U; i < ext->readiness_count; ++i) {
        const mzt_ext_readiness *row = &ext->readiness[i];
        if (row->reason[0] && strcmp(row->state, "ready") != 0 &&
            (row->connection[0] == '\0' || strcmp(row->connection, ipc->ext_connection_id) == 0)) {
            return mzt_arena_printf(ui, "%s: %s", row->capability, row->reason);
        }
    }
    if (ext->report_warnings > 0) return mzt_arena_printf(ui, "%lld undelivered report%s",
        (long long)ext->report_warnings, ext->report_warnings == 1 ? "" : "s");
    return NULL;
}

static const char *catalogue_state_tooltip(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_ext_info *ext,
                                          const char *label) {
    if (ext == NULL) return label;
    const char *detail = label;
    if (ext->report_warnings > 0 && ext->oldest_unacked_ms > 0) {
        int64_t age = (int64_t)time(NULL) - ext->oldest_unacked_ms / INT64_C(1000);
        detail = mzt_arena_printf(ui, "%s\n%d undelivered reports · oldest %lldm", detail, ext->outbox_backlog,
                                   (long long)(age > 0 ? age / 60 : 0));
    }
    for (int i = 0; i < ext->connection_count; ++i) {
        const mzt_ext_conn *account = &ext->connections[i];
        if (strcmp(account->connection, ipc->ext_connection_id) != 0) continue;
        detail = mzt_arena_printf(ui, "%s\n%s: %s active · %s pending · %s unknown", detail,
            account->account_label[0] ? account->account_label : "Current account",
            account->work_active < 0 ? "?" : mzt_arena_printf(ui, "%d", account->work_active),
            account->work_pending < 0 ? "?" : mzt_arena_printf(ui, "%d", account->work_pending),
            account->work_unknown < 0 ? "?" : mzt_arena_printf(ui, "%d", account->work_unknown));
        break;
    }
    return detail;
}

static uint32_t read_failure_mask(const mzt_ui *ui, const mzt_ipc_state *ipc) {
    uint32_t scopes = 0U;
    #define READ_SCOPE_BIT(scope) (UINT32_C(1) << (unsigned)(scope))
    switch (ui->view) {
    case MZT_VIEW_LIBRARY:
        scopes = READ_SCOPE_BIT(MZT_READ_SCOPE_ARTISTS) | READ_SCOPE_BIT(MZT_READ_SCOPE_ALBUMS) |
                 READ_SCOPE_BIT(MZT_READ_SCOPE_TRACKS);
        break;
    case MZT_VIEW_SEARCH: scopes = READ_SCOPE_BIT(MZT_READ_SCOPE_SEARCH); break;
    case MZT_VIEW_FILES: scopes = READ_SCOPE_BIT(MZT_READ_SCOPE_FILES) | READ_SCOPE_BIT(MZT_READ_SCOPE_FILES_ROOTS); break;
    case MZT_VIEW_PLAYLISTS:
        scopes = READ_SCOPE_BIT(MZT_READ_SCOPE_PLAYLISTS);
        if (!ui->selected_is_snapshot) scopes |= READ_SCOPE_BIT(MZT_READ_SCOPE_PLAYLIST_TRACKS);
        break;
    case MZT_VIEW_HISTORY:
        scopes = ui->history_subtab == 0 ? READ_SCOPE_BIT(MZT_READ_SCOPE_HISTORY) | READ_SCOPE_BIT(MZT_READ_SCOPE_HISTORY_STATS)
                                        : READ_SCOPE_BIT(MZT_READ_SCOPE_SCROBBLERS);
        break;
    default: break;
    }
    uint32_t visible = 0U;
    for (unsigned i = 1U; i < MZT_READ_SCOPE_COUNT; ++i) {
        uint64_t request = ipc->read_failures[i].failed_request;
        if ((scopes & READ_SCOPE_BIT(i)) != 0U && request != 0ULL && request != ui->read_dismissed[i]) {
            visible |= READ_SCOPE_BIT(i);
        }
    }
    return visible;
}

static void emit_read_failure_banner(mzt_ui *ui, const mzt_read_failure *failure,
                                     unsigned scope, const gishur_box *box, bool allow_hover) {
    static const char *const labels[MZT_READ_SCOPE_COUNT] = {
        [MZT_READ_SCOPE_ARTISTS] = "artists", [MZT_READ_SCOPE_ALBUMS] = "albums",
        [MZT_READ_SCOPE_TRACKS] = "library tracks", [MZT_READ_SCOPE_SEARCH] = "search results",
        [MZT_READ_SCOPE_FILES_ROOTS] = "file roots", [MZT_READ_SCOPE_FILES] = "files",
        [MZT_READ_SCOPE_PLAYLISTS] = "playlists", [MZT_READ_SCOPE_PLAYLIST_TRACKS] = "playlist tracks",
        [MZT_READ_SCOPE_HISTORY] = "history", [MZT_READ_SCOPE_HISTORY_STATS] = "history statistics",
        [MZT_READ_SCOPE_SCROBBLERS] = "scrobblers",
    };
    uint32_t id = ID_S3D_READ_BASE + scope;
    const char *label = mzt_arena_printf(ui, failure->has_data ? "Could not refresh %s: %s" : "Could not load %s: %s",
                                         labels[scope], failure->message);
    emit_status_strip(ui, id, box, label, 108.0f, ui->theme->status_warn);
    if (mzt_hover_hit(ui, box, allow_hover)) ui->hover_text = label;
    gishur_box retry = status_action(box, 38.0f, 66.0f);
    gishur_box dismiss = status_action(box, 8.0f, 24.0f);
    ui->read_retry_boxes[scope] = retry;
    ui->read_dismiss_boxes[scope] = dismiss;
    mzt_emit_kv_button(ui, id, &retry, "Retry", false, false,
                       allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &retry), 0U);
    mzt_emit_kv_button(ui, id, &dismiss, "", false, false,
                       allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &dismiss), 0U);
    mzt_emit_image_xywh(ui, id, MZT_IMG_CLOSE_X, dismiss.x + 7.0f, dismiss.y + 7.0f,
                        10.0f, 10.0f, 0.0f, ui->theme->text_secondary, 0U);
}

static void emit_floating_corner_btn(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                     uint32_t icon_slot, bool open, bool filter_active,
                                     bool allow_hover, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, b);
    uint32_t bg = open ? th->tab_active_bg
                : (hov ? th->btn_hover
                       : (th->is_dark ? MZT_RGBA(42, 42, 42, 212) : MZT_RGBA(246, 246, 248, 218)));
    uint32_t bdr = (open || filter_active) ? th->accent : (hov ? th->btn_border : th->hairline_dark);
    if (hov || open) {
        mzt_emit_shadow(ui, elem, b, 6.0f, 8.0f, 2.0f, th->shadow_soft, clip);
    }
    mzt_emit_fill(ui, elem, b, 6.0f, bg, clip);
    mzt_emit_border(ui, elem, b, 6.0f, 1.0f, bdr, clip);
    mzt_emit_image_xywh(ui, elem, icon_slot,
                        floorf(b->x + (b->width - 13.0f) * 0.5f),
                        floorf(b->y + (b->height - 13.0f) * 0.5f),
                        13.0f, 13.0f, 0.0f,
                        (open || filter_active) ? th->accent : th->text_secondary, clip);
    if (filter_active) {
        mzt_emit_fill_xywh(ui, elem, b->x + b->width - 6.0f, b->y + 2.0f,
                           4.0f, 4.0f, 2.0f, th->accent, clip);
    }
}

static void emit_panel_search_bar(mzt_ui *ui, const gishur_box *bar, const mzt_ipc_state *ipc) {
    if (ui == NULL || bar == NULL || !ui->psb_open) return;
    const mzt_theme *th = ui->theme;
    mzt_psb_recompute_matches(ui, ipc);
    ui->last_psb_bar_box = *bar;
    mzt_emit_fill(ui, ID_PANEL_SEARCH_BAR, bar, 0.0f, th->window_base, 0U);
    mzt_emit_fill_xywh(ui, ID_PANEL_SEARCH_BAR, bar->x, bar->y, bar->width, 1.0f, 0.0f, th->hairline_dark, 0U);

    const char *lbl = "Search:";
    switch (ui->psb_target) {
    case MZT_PSB_LIB_ARTISTS: lbl = "Search Artists:"; break;
    case MZT_PSB_LIB_ALBUMS:  lbl = "Search Albums:"; break;
    case MZT_PSB_LIB_TRACKS:  lbl = "Search Tracks:"; break;
    case MZT_PSB_LIB_QUEUE:
    case MZT_PSB_QUEUE:       lbl = "Search Queue:"; break;
    case MZT_PSB_PLAYLISTS:   lbl = "Search Playlists:"; break;
    case MZT_PSB_FILES:       lbl = "Search Files:"; break;
    default: break;
    }

    float lw = mzt_measure_text_w(ui, lbl, STYLE_CAPTION) + 8.0f;
    if (lw > bar->width * 0.35f) lw = 54.0f;
    gishur_box lb = {bar->x + 6.0f, bar->y + 1.0f, lw, bar->height - 2.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_PANEL_SEARCH_BAR, &lb, lbl, STYLE_CAPTION, th->text_secondary, false, false, 0U);

    const char *q = p6_text_input_text(&ui->psb_input);
    const char *mode_s = ui->psb_fuzzy ? "fuzzy" : "exact";
    const char *stat = NULL;
    if (q[0] == '\0') {
        stat = mzt_arena_printf(ui, "%d rows, %s", ui->psb_total_rows, mode_s);
    } else if (ui->psb_match_count == 0) {
        stat = mzt_arena_printf(ui, "No matches, %s", mode_s);
    } else {
        stat = mzt_arena_printf(ui, "%d/%d, %s", ui->psb_match_cursor + 1, ui->psb_match_count, mode_s);
    }
    float stat_w = mzt_measure_text_w(ui, stat, STYLE_CAPTION) + 10.0f;
    float right_ctrl_w = 22.0f + 22.0f + 22.0f + 12.0f;
    float avail_inp = bar->width - lw - stat_w - right_ctrl_w - 18.0f;
    if (avail_inp < 60.0f) {
        stat_w = 0.0f;
        avail_inp = bar->width - lw - right_ctrl_w - 14.0f;
    }
    if (avail_inp < 40.0f) avail_inp = 40.0f;

    gishur_box inp = {lb.x + lb.width + 4.0f, bar->y + 3.0f, avail_inp, bar->height - 6.0f,
                      gishur_attach_idx_invalid(), 0U};
    mzt_emit_text_input(ui, ID_PANEL_SEARCH_BOX, &inp, &ui->psb_input, "Type to search (Ctrl+F fuzzy)...",
                        STYLE_SMALL, 6.0f, 6.0f, 4.0f, 0U, &ui->last_psb_text_box);

    float rx = inp.x + inp.width + 6.0f;
    if (stat_w > 1.0f) {
        gishur_box sb = {rx, bar->y + 1.0f, stat_w, bar->height - 2.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_PANEL_SEARCH_BAR, &sb, stat, STYLE_CAPTION,
                      (q[0] != '\0' && ui->psb_match_count == 0) ? th->err_red : th->text_muted,
                      false, true, 0U);
        rx += stat_w + 4.0f;
    }

    gishur_box bp = {bar->x + bar->width - 72.0f, bar->y + 3.0f, 20.0f, bar->height - 6.0f,
                     gishur_attach_idx_invalid(), 0U};
    gishur_box bn = {bar->x + bar->width - 50.0f, bar->y + 3.0f, 20.0f, bar->height - 6.0f,
                     gishur_attach_idx_invalid(), 0U};
    gishur_box bc = {bar->x + bar->width - 26.0f, bar->y + 3.0f, 20.0f, bar->height - 6.0f,
                     gishur_attach_idx_invalid(), 0U};
    ui->last_psb_prev_box = bp;
    ui->last_psb_next_box = bn;
    ui->last_psb_close_box = bc;
    const bool hover = !mzt_has_any_overlay(ui);
    const bool has_matches = ui->psb_match_count > 0;
    bool phov = has_matches && hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bp);
    bool nhov = has_matches && hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bn);
    mzt_emit_kv_button_ex(ui, ID_PANEL_SEARCH_PREV, &bp, "", false, false, has_matches, phov, 0U);
    mzt_emit_image_xywh(ui, ID_PANEL_SEARCH_PREV, MZT_IMG_CHEVRON_LEFT,
                        floorf(bp.x + (bp.width - 11.0f) * 0.5f), floorf(bp.y + (bp.height - 11.0f) * 0.5f),
                        11.0f, 11.0f, 0.0f, has_matches ? th->text_primary : th->text_muted, 0U);
    mzt_emit_kv_button_ex(ui, ID_PANEL_SEARCH_NEXT, &bn, "", false, false, has_matches, nhov, 0U);
    mzt_emit_image_xywh(ui, ID_PANEL_SEARCH_NEXT, MZT_IMG_CHEVRON_RIGHT,
                        floorf(bn.x + (bn.width - 11.0f) * 0.5f), floorf(bn.y + (bn.height - 11.0f) * 0.5f),
                        11.0f, 11.0f, 0.0f, has_matches ? th->text_primary : th->text_muted, 0U);
    bool chov = hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bc);
    if (chov) mzt_emit_fill(ui, ID_PANEL_SEARCH_CLOSE, &bc, 4.0f, th->btn_hover, 0U);
    mzt_emit_image_xywh(ui, ID_PANEL_SEARCH_CLOSE, MZT_IMG_CLOSE_X,
                        floorf(bc.x + (bc.width - 11.0f) * 0.5f), floorf(bc.y + (bc.height - 11.0f) * 0.5f),
                        11.0f, 11.0f, 0.0f, th->text_secondary, 0U);
}

static gishur_box hist_box(float x, float y, float w, float h) {
    return (gishur_box){x, y, w, h, gishur_attach_idx_invalid(), 0U};
}

static bool hist_push_clipped_hit(mzt_ui *ui, mzt_hist_hit_kind kind, const gishur_box *rect,
                                  const gishur_box *vp, int index, int aux) {
    float x0 = fmaxf(rect->x, vp->x);
    float y0 = fmaxf(rect->y, vp->y);
    float x1 = fminf(rect->x + rect->width, vp->x + vp->width);
    float y1 = fminf(rect->y + rect->height, vp->y + vp->height);
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }
    gishur_box clipped = hist_box(x0, y0, x1 - x0, y1 - y0);
    return mzt_hist_hits_push(ui, kind, &clipped, index, aux);
}

static const char *scrobbler_display_name(const mzt_scrobbler_dest *sd) {
    if (strcmp(sd->id, "listenbrainz") == 0) {
        return "ListenBrainz";
    }
    if (strcmp(sd->id, "lastfm") == 0) {
        return "Last.fm";
    }
    return sd->name[0] != '\0' ? sd->name : sd->id;
}

static float emit_history_subtabs(mzt_ui *ui, float px, float py, float pw, float pad_x,
                                  int subtab, bool is_modal, bool allow_hover, uint16_t outer_clip) {
    const mzt_theme *th = ui->theme;
    const float bar_h = 36.0f;
    gishur_box tabbar = hist_box(px, py, pw, bar_h);
    mzt_emit_fill(ui, ID_HIST_SUBTABS, &tabbar, 0.0f, th->window_base, outer_clip);
    mzt_emit_fill_xywh(ui, ID_HIST_SUBTABS, px, py + bar_h - 1.0f, pw, 1.0f, 0.0f, th->hairline_dark, outer_clip);

    float log_w = fmaxf(124.0f, mzt_measure_text_w(ui, "Listening history", STYLE_SMALL_BOLD) + 16.0f);
    float scr_w = fmaxf(84.0f, mzt_measure_text_w(ui, "Scrobblers", STYLE_SMALL_BOLD) + 16.0f);
    float gap = pw < 480.0f ? 8.0f : 14.0f;
    gishur_box tlog = hist_box(px + pad_x - 6.0f, py, log_w, bar_h);
    gishur_box tscr = hist_box(tlog.x + tlog.width + gap, py, scr_w, bar_h);
    mzt_hist_hits_push(ui, MZT_HHIT_TAB_LOG, &tlog, 0, 0);
    mzt_hist_hits_push(ui, MZT_HHIT_TAB_SCROB, &tscr, 1, 0);

    bool act0 = (subtab == 0);
    bool act1 = (subtab == 1);
    bool hov0 = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &tlog);
    bool hov1 = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &tscr);
    uint32_t col0 = act0 ? th->text_primary : (hov0 ? th->accent : th->text_secondary);
    uint32_t col1 = act1 ? th->text_primary : (hov1 ? th->accent : th->text_secondary);
    mzt_emit_text(ui, ID_HIST_TAB_LOG, &tlog, "Listening history",
                  act0 ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, col0, true, false, outer_clip);
    if (act0) {
        mzt_emit_fill_xywh(ui, ID_HIST_TAB_LOG, tlog.x + 6.0f, tlog.y + bar_h - 2.0f,
                           tlog.width - 12.0f, 2.0f, 0.0f, th->accent, outer_clip);
    }
    mzt_emit_text(ui, ID_HIST_TAB_SCROB, &tscr, "Scrobblers",
                  act1 ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, col1, true, false, outer_clip);
    if (act1) {
        mzt_emit_fill_xywh(ui, ID_HIST_TAB_SCROB, tscr.x + 6.0f, tscr.y + bar_h - 2.0f,
                           tscr.width - 12.0f, 2.0f, 0.0f, th->accent, outer_clip);
    }

    if (is_modal) {
        gishur_box cbtn = hist_box(px + pw - pad_x - 24.0f, py + 6.0f, 24.0f, 24.0f);
        ui->popup_modal_close_rect = (mzt_popup_rect){cbtn.x, cbtn.y, cbtn.width, cbtn.height, true};
        bool chov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn);
        mzt_emit_fill(ui, ID_HIST_SUBTABS, &cbtn, 12.0f, chov ? th->btn_hover : th->btn_normal, outer_clip);
        mzt_emit_image_xywh(ui, ID_HIST_SUBTABS, MZT_IMG_CLOSE_X,
                            cbtn.x + 6.0f, cbtn.y + 6.0f, 12.0f, 12.0f, 0.0f,
                            chov ? th->text_primary : th->text_secondary, outer_clip);
    }
    return bar_h;
}

static float history_log_footer_height(mzt_ui *ui, float pw, float pad_x, bool *out_two_row) {
    float left_w = mzt_measure_text_w(ui, "Scrobble selected", STYLE_SMALL) + 20.0f + 8.0f +
                   mzt_measure_text_w(ui, "Forget track's listening behavior...", STYLE_SMALL) + 20.0f;
    float right_w = mzt_measure_text_w(ui, "Retry pending", STYLE_SMALL) + 20.0f + 8.0f +
                    mzt_measure_text_w(ui, "Clear backlog", STYLE_SMALL) + 20.0f + 8.0f +
                    mzt_measure_text_w(ui, "Refresh", STYLE_SMALL) + 20.0f;
    bool two_row = (left_w + right_w + pad_x * 2.0f + 12.0f > pw);
    if (out_two_row != NULL) {
        *out_two_row = two_row;
    }
    return two_row ? 72.0f : 42.0f;
}

static void emit_history_log_footer(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_history_pane *pane,
                                    float px, float content_bottom, float pw, float footer_h, float pad_x,
                                    bool two_row, bool live_history, bool scrobblers_ready,
                                    bool allow_hover, uint16_t outer_clip) {
    const mzt_theme *th = ui->theme;
    gishur_box ftr = hist_box(px, content_bottom, pw, footer_h);
    mzt_emit_fill(ui, ID_HIST_FOOTER, &ftr, 0.0f, th->window_base, outer_clip);
    mzt_emit_fill_xywh(ui, ID_HIST_FOOTER, px, content_bottom, pw, 1.0f, 0.0f, th->hairline_dark, outer_clip);

    const char *forget_lbl = (two_row && pw < 460.0f) ? "Forget..." : "Forget track's listening behavior...";
    const struct {
        const char *lbl;
        mzt_hist_hit_kind kind;
        bool primary;
    } hbtns[5] = {
        {"Scrobble selected", MZT_HHIT_BTN_SCROBBLE_SEL, true},
        {forget_lbl, MZT_HHIT_BTN_FORGET, false},
        {"Retry pending", MZT_HHIT_BTN_RETRY, false},
        {"Clear backlog", MZT_HHIT_BTN_CLEAR_BACKLOG, false},
        {"Refresh", MZT_HHIT_BTN_REFRESH, false},
    };
    size_t sel_n = 0U;
    const size_t *indices = ush_selection_indices(pane->selection, &sel_n);
    bool has_sel = sel_n > 0U;
    bool can_scrobble = has_sel && (ipc == NULL || !ipc->backlog_pending);
    if (live_history && can_scrobble) {
        for (size_t si = 0U; si < sel_n; ++si) {
            if (indices[si] >= ipc->history_count || !ipc->history_rows[indices[si]].locally_recorded) {
                can_scrobble = false;
                break;
            }
        }
    }
    bool any_pending = false;
    if (ipc != NULL) {
        for (size_t di = 0U; di < ipc->scrobbler_count; ++di) {
            if (ipc->scrobblers[di].pending > 0 || ipc->scrobblers[di].queued_count > 0) {
                any_pending = true;
                break;
            }
        }
    }

    float row1_y = content_bottom + 8.0f;
    float row2_y = two_row ? (content_bottom + 39.0f) : row1_y;
    float lx = px + pad_x;
    for (int bi = 0; bi < 2; ++bi) {
        float bw = mzt_measure_text_w(ui, hbtns[bi].lbl, STYLE_SMALL) + 20.0f;
        float max_w = fmaxf(64.0f, px + pw - pad_x - lx);
        if (two_row && bw > max_w) {
            bw = max_w;
        }
        gishur_box bb = hist_box(lx, row1_y, bw, 26.0f);
        bool enabled = (hbtns[bi].kind == MZT_HHIT_BTN_SCROBBLE_SEL) ? can_scrobble : has_sel;
        if (mzt_hist_hits_push(ui, hbtns[bi].kind, &bb, bi, 0) && !enabled) {
            ui->hist_hits[ui->hist_hit_count - 1].kind = MZT_HHIT_NONE;
        }
        bool hov = enabled && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bb);
        mzt_emit_kv_button_ex(ui, (uint32_t)(ID_HIST_BTN_BASE + bi), &bb, hbtns[bi].lbl,
                              hbtns[bi].primary, false, enabled, hov, outer_clip);
        lx += bw + 8.0f;
    }

    float rx = px + pw - pad_x;
    for (int bi = 4; bi >= 2; --bi) {
        float bw = mzt_measure_text_w(ui, hbtns[bi].lbl, STYLE_SMALL) + 20.0f;
        rx -= bw;
        gishur_box bb = hist_box(rx, row2_y, bw, 26.0f);
        bool enabled = hbtns[bi].kind == MZT_HHIT_BTN_REFRESH ||
            (scrobblers_ready && ipc != NULL && ipc->scrobbler_count > 0U && any_pending &&
             !ipc->backlog_pending && !ipc->scrobbler_removal_pending);
        if (mzt_hist_hits_push(ui, hbtns[bi].kind, &bb, bi, 0) && !enabled) {
            ui->hist_hits[ui->hist_hit_count - 1].kind = MZT_HHIT_NONE;
        }
        bool hov = enabled && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bb);
        mzt_emit_kv_button_ex(ui, (uint32_t)(ID_HIST_BTN_BASE + bi), &bb, hbtns[bi].lbl,
                              false, false, enabled, hov, outer_clip);
        rx -= 8.0f;
    }
}

static void emit_scrobbler_logo(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                const mzt_scrobbler_dest *sd, bool is_builtin, uint16_t clip) {
    bool is_lb = strcmp(sd->id, "listenbrainz") == 0 || (is_builtin && strcmp(sd->kind, "listenbrainz") == 0);
    bool is_lfm = strcmp(sd->id, "lastfm") == 0 || (is_builtin && strcmp(sd->kind, "lastfm") == 0);
    uint32_t bg = is_lb ? MZT_RGBA(56, 53, 84, 255)
                        : (is_lfm ? MZT_RGBA(204, 48, 63, 255) : MZT_RGBA(36, 101, 101, 255));
    uint32_t fg = is_lb ? MZT_RGBA(255, 180, 72, 255) : MZT_RGBA(255, 255, 255, 255);
    uint32_t img = is_lb ? MZT_IMG_WAVE : (is_lfm ? MZT_IMG_RADIO : MZT_IMG_SERVER);
    mzt_emit_fill(ui, elem, b, 8.0f, bg, clip);
    float isz = floorf(b->width * 0.56f);
    float ioff = floorf((b->width - isz) * 0.5f);
    mzt_emit_image_xywh(ui, elem, img, b->x + ioff, b->y + ioff, isz, isz, 0.0f, fg, clip);
}

static void emit_scrobbler_inline_field(mzt_ui *ui, mzt_history_pane *pane, const gishur_box *vp,
                                        const gishur_box *box, uint32_t elem, mzt_hist_hit_kind kind,
                                        int row, bool editable, bool editing, const char *text,
                                        const char *placeholder, uint32_t display_style,
                                        uint32_t edit_style, uint32_t normal_col,
                                        bool allow_hover, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    if (editable) {
        (void)hist_push_clipped_hit(ui, kind, box, vp, row, 0);
    }
    if (editing) {
        mzt_emit_text_input(ui, elem, box, &pane->inline_input, placeholder,
                            edit_style, 6.0f, 6.0f, 5.0f, clip, &pane->inline_box);
        return;
    }

    bool hov = editable && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp) &&
               mzt_point_in_box(ui->mouse_x, ui->mouse_y, box);
    if (hov) {
        mzt_emit_fill(ui, elem, box, 5.0f, th->row_hover, clip);
    }
    const char *shown = text[0] != '\0' ? text : (editable ? placeholder : "");
    uint32_t fg = hov ? th->accent : (text[0] != '\0' ? normal_col : th->text_muted);
    if (!editable) {
        gishur_box tb = hist_box(box->x + 4.0f, box->y, fmaxf(8.0f, box->width - 8.0f), box->height);
        mzt_emit_text(ui, elem, &tb, shown, display_style, fg, false, false, clip);
        return;
    }
    float icon_sz = (display_style == STYLE_CAPTION) ? 10.0f : 11.0f;
    float pad_l = 4.0f;
    float reserve = icon_sz + 8.0f;
    float max_tw = fmaxf(8.0f, box->width - pad_l - reserve);
    float tw = mzt_measure_text_w(ui, shown, display_style);
    float used_tw = fminf(tw, max_tw);
    gishur_box tb = hist_box(box->x + pad_l, box->y, max_tw, box->height);
    mzt_emit_text(ui, elem, &tb, shown, display_style, fg, false, false, clip);
    float ix = box->x + pad_l + used_tw + 5.0f;
    float iy = floorf(box->y + (box->height - icon_sz) * 0.5f);
    mzt_emit_image_xywh(ui, elem, MZT_IMG_PENCIL, ix, iy, icon_sz, icon_sz, 0.0f,
                        hov ? th->accent : th->text_muted, clip);
}

static void emit_scrobbler_status(mzt_ui *ui, const mzt_scrobbler_dest *sd, const gishur_box *vp,
                                  const gishur_box *box, uint32_t elem, int row, bool demo,
                                  bool stacked, bool allow_hover, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    int s_queued = sd->queued_count > 0 ? sd->queued_count : sd->pending;
    bool has_err = (sd->last_error[0] != '\0');
    const char *s_stat = has_err ? sd->last_error
        : (sd->status_text[0] != '\0' ? sd->status_text
           : (!sd->enabled ? "Disabled"
              : (sd->authenticated
                 ? (sd->username[0] ? mzt_arena_printf(ui, "Authenticated as %s", sd->username) : "Authenticated")
                 : "Not authenticated")));
    const uint32_t dot_col = strcmp(sd->health, "bad") == 0 ? th->err_red
        : strcmp(sd->health, "good") == 0 ? th->ok_green
        : strcmp(sd->health, "busy") == 0 ? th->accent
        : strcmp(sd->health, "unanswered") == 0 ? th->status_warn
        : (demo && sd->enabled && sd->authenticated && !ui->scrobbler_offline_mode ? th->ok_green : th->text_muted);
    const char *q_txt = mzt_arena_printf(ui, "%d queued", s_queued);
    uint32_t q_col = s_queued > 0 ? th->status_warn : th->text_muted;

    if (stacked) {
        float dot_y = floorf(box->y + (box->height - 7.0f) * 0.5f);
        mzt_emit_fill_xywh(ui, elem + 5U, box->x + 1.0f, dot_y, 7.0f, 7.0f, 3.5f, dot_col, clip);
        if (sd->can_adopt || sd->can_resume) {
            gishur_box act = hist_box(box->x + 12.0f, box->y + 1.0f, fmaxf(40.0f, box->width - 12.0f), 26.0f);
            (void)hist_push_clipped_hit(ui, MZT_HHIT_SCROB_CREDENTIAL_ACTION, &act, vp, row, sd->can_adopt ? 1 : 0);
            bool ahov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp) &&
                        mzt_point_in_box(ui->mouse_x, ui->mouse_y, &act);
            mzt_emit_kv_button(ui, elem + 5U, &act,
                               sd->can_adopt ? "Move to private storage" : "Resume scrobbling",
                               false, false, ahov, clip);
            return;
        }
        float qw = mzt_measure_text_w(ui, q_txt, STYLE_CAPTION) + 6.0f;
        float stat_w = box->width - 12.0f - qw - 6.0f;
        if (stat_w < 36.0f) {
            stat_w = fmaxf(24.0f, box->width - 12.0f);
            qw = 0.0f;
        }
        gishur_box stb = hist_box(box->x + 12.0f, box->y, stat_w, box->height);
        mzt_emit_text(ui, elem + 5U, &stb, s_stat, STYLE_SMALL,
                      has_err ? th->err_red : (sd->enabled ? th->text_primary : th->text_muted),
                      false, false, clip);
        if (qw > 0.0f) {
            gishur_box qb = hist_box(stb.x + stb.width + 6.0f, box->y, qw, box->height);
            mzt_emit_text(ui, elem + 6U, &qb, q_txt, STYLE_CAPTION, q_col, false, false, clip);
        }
        return;
    }

    const float status_h = 25.0f, gap = 2.0f, count_h = 18.0f;
    float top_y = box->y + floorf((box->height - status_h - gap - count_h) * 0.5f);
    gishur_box stb = hist_box(box->x + 14.0f, top_y, box->width - 14.0f, status_h);
    mzt_emit_fill_xywh(ui, elem + 5U, box->x + 2.0f, top_y + (status_h - 7.0f) * 0.5f,
                       7.0f, 7.0f, 3.5f, dot_col, clip);
    if (sd->can_adopt || sd->can_resume) {
        (void)hist_push_clipped_hit(ui, MZT_HHIT_SCROB_CREDENTIAL_ACTION, &stb, vp, row, sd->can_adopt ? 1 : 0);
        bool ahov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp) &&
                    mzt_point_in_box(ui->mouse_x, ui->mouse_y, &stb);
        mzt_emit_kv_button(ui, elem + 5U, &stb,
                           sd->can_adopt ? "Move to private storage" : "Resume scrobbling",
                           false, false, ahov, clip);
    } else {
        mzt_emit_text(ui, elem + 5U, &stb, s_stat, STYLE_SMALL_MEDIUM,
                      has_err ? th->err_red : (sd->enabled ? th->text_primary : th->text_muted),
                      false, false, clip);
    }
    gishur_box qb = hist_box(stb.x, top_y + status_h + gap, stb.width, count_h);
    mzt_emit_text(ui, elem + 6U, &qb, q_txt, STYLE_CAPTION, q_col, false, false, clip);
}

static void emit_scrobbler_tools(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_scrobbler_dest *sd,
                                 const gishur_box *vp, float right_x, float top_y, uint32_t elem,
                                 int row, bool is_builtin, bool compact_key,
                                 bool allow_hover, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    const float btn_h = 28.0f;
    const float del_w = compact_key ? 26.0f : 28.0f;
    const float tst_w = compact_key ? 48.0f : 52.0f;
    const float creds_w = compact_key ? 28.0f : 112.0f;
    const float gap = compact_key ? 4.0f : 6.0f;

    gishur_box db_btn = hist_box(right_x - del_w, top_y, del_w, btn_h);
    if (!is_builtin) {
        bool removable = mzt_scrobbler_removable(ipc, sd);
        if (removable) {
            (void)hist_push_clipped_hit(ui, MZT_HHIT_SCROB_REMOVE, &db_btn, vp, row, 0);
        }
        bool dhov = removable && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp) &&
                    mzt_point_in_box(ui->mouse_x, ui->mouse_y, &db_btn);
        if (dhov) {
            mzt_emit_fill(ui, elem + 8U, &db_btn, 6.0f, th->err_bg, clip);
        }
        mzt_emit_image_xywh(ui, elem + 8U, MZT_IMG_TRASH,
                            db_btn.x + floorf((del_w - 15.0f) * 0.5f), db_btn.y + 6.5f,
                            15.0f, 15.0f, 0.0f,
                            dhov ? th->err_red : (removable ? th->text_secondary : th->hairline_dark), clip);
    }

    gishur_box tb_btn = hist_box(db_btn.x - gap - tst_w, top_y, tst_w, btn_h);
    (void)hist_push_clipped_hit(ui, MZT_HHIT_SCROB_TEST, &tb_btn, vp, row, 0);
    bool thov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp) &&
                mzt_point_in_box(ui->mouse_x, ui->mouse_y, &tb_btn);
    mzt_emit_kv_button(ui, elem + 7U, &tb_btn, "Test", false, false, thov, clip);

    gishur_box cb = hist_box(tb_btn.x - gap - creds_w, top_y, creds_w, btn_h);
    (void)hist_push_clipped_hit(ui, MZT_HHIT_SCROB_CREDS, &cb, vp, row, 0);
    bool chov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp) &&
                mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
    mzt_emit_fill(ui, elem + 4U, &cb, 6.0f, chov ? th->btn_hover : th->btn_normal, clip);
    mzt_emit_border(ui, elem + 4U, &cb, 6.0f, 1.0f, th->btn_border, clip);
    if (compact_key) {
        mzt_emit_image_xywh(ui, elem + 4U, MZT_IMG_KEY,
                            cb.x + floorf((creds_w - 15.0f) * 0.5f), cb.y + 6.5f,
                            15.0f, 15.0f, 0.0f, chov ? th->accent : th->text_primary, clip);
        if (ui->hover_deadline_ms > 0.0 &&
            mzt_hover_hit(ui, &cb, allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp))) {
            ui->hover_text = mzt_arena_printf(ui, "Credentials for %s", scrobbler_display_name(sd));
        }
    } else {
        mzt_emit_image_xywh(ui, elem + 4U, MZT_IMG_KEY, cb.x + 8.0f, cb.y + 7.5f,
                            13.0f, 13.0f, 0.0f, chov ? th->accent : th->text_secondary, clip);
        gishur_box clb = hist_box(cb.x + 25.0f, cb.y, cb.width - 30.0f, cb.height);
        mzt_emit_text(ui, elem + 4U, &clb, "Credentials...", STYLE_SMALL_MEDIUM,
                      th->text_primary, false, false, clip);
    }
}

/* Marks a plain http address and returns the width left for the address itself. */
static float emit_scrobbler_unencrypted(mzt_ui *ui, const mzt_scrobbler_dest *sd, const char *address,
                                        const gishur_box *box, uint32_t elem, bool editing, uint16_t clip) {
    if (!sd->unencrypted || editing) return box->width;
    static const char label[] = "Not encrypted";
    const float w = mzt_measure_text_w(ui, label, STYLE_CAPTION) + 2.0f;
    const float field = mzt_measure_text_w(ui, address, STYLE_CAPTION) + 28.0f; /* with its padding and pencil */
    const float left = fmaxf(24.0f, fminf(field, box->width - w - 6.0f));
    gishur_box mark = hist_box(box->x + left + 6.0f, box->y, w, box->height);
    mzt_emit_text(ui, elem, &mark, label, STYLE_CAPTION, ui->theme->status_warn, false, false, clip);
    return left;
}

static void emit_scrobbler_row(mzt_ui *ui, const mzt_ipc_state *ipc, mzt_history_pane *pane,
                               const gishur_box *vp, const gishur_box *rb, int row,
                               bool demo, bool stacked, bool compact_key,
                               bool allow_hover, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    const mzt_scrobbler_dest *sd = &ipc->scrobblers[row];
    const bool is_builtin = mzt_scrobbler_is_builtin(sd);
    const bool editable = mzt_scrobbler_inline_editable(sd);
    const char *s_name = scrobbler_display_name(sd);
    const char *s_url = sd->endpoint[0] != '\0' ? sd->endpoint : sd->api_root;
    const uint32_t elem = (uint32_t)(ID_SCROB_ROW_BASE + row * 10);

    if (ui->hover_deadline_ms > 0.0 &&
        mzt_hover_hit(ui, rb, allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp))) {
        ui->hover_text = mzt_arena_printf(ui, "%s\n%s%s%s%s\n%d pending · %d sent",
            s_name,
            sd->unencrypted ? "Address not encrypted\n" : "",
            sd->status_text[0] ? sd->status_text : (sd->enabled ? "Enabled" : "Disabled"),
            sd->last_error[0] ? "\n" : "", sd->last_error, sd->pending, sd->sent);
    }

    bool ed_name = editable && pane->inline_row == row && pane->inline_field == 0;
    bool ed_url = editable && pane->inline_row == row && pane->inline_field == 1;

    if (stacked) {
        gishur_box logo = hist_box(rb->x + 10.0f, rb->y + 12.0f, 28.0f, 28.0f);
        emit_scrobbler_logo(ui, elem + 9U, &logo, sd, is_builtin, clip);

        gishur_box sw = hist_box(rb->x + rb->width - 46.0f, rb->y + 16.0f, 36.0f, 20.0f);
        (void)hist_push_clipped_hit(ui, MZT_HHIT_SCROB_TOGGLE, &sw, vp, row, 0);
        mzt_emit_adwaita_switch(ui, elem + 1U, &sw, sd->enabled, false, clip);

        float id_x = logo.x + logo.width + 8.0f;
        float id_w = fmaxf(60.0f, sw.x - id_x - 8.0f);
        if (is_builtin) {
            gishur_box nb = hist_box(id_x + 2.0f, rb->y + 14.0f, fmaxf(8.0f, id_w - 4.0f), 24.0f);
            mzt_emit_text(ui, elem + 2U, &nb, s_name, STYLE_SMALL_BOLD, th->text_primary, false, false, clip);
        } else {
            gishur_box nb = hist_box(id_x, rb->y + 6.0f, id_w, 22.0f);
            gishur_box ub = hist_box(id_x, rb->y + 29.0f, id_w, 20.0f);
            ub.width = emit_scrobbler_unencrypted(ui, sd, s_url, &ub, elem + 3U, ed_url, clip);
            emit_scrobbler_inline_field(ui, pane, vp, &nb, elem + 2U, MZT_HHIT_SCROB_NAME, row,
                                        editable, ed_name, s_name, "Server name",
                                        STYLE_SMALL_BOLD, STYLE_SMALL_BOLD, th->text_primary, allow_hover, clip);
            emit_scrobbler_inline_field(ui, pane, vp, &ub, elem + 3U, MZT_HHIT_SCROB_URL, row,
                                        editable, ed_url, s_url, "Add server URL",
                                        STYLE_CAPTION, STYLE_SMALL, th->text_secondary, allow_hover, clip);
        }

        float tools_w = 28.0f + 4.0f + 48.0f + 4.0f + 26.0f;
        gishur_box stat = hist_box(rb->x + 10.0f, rb->y + 56.0f, fmaxf(64.0f, rb->width - 20.0f - tools_w - 8.0f), 28.0f);
        emit_scrobbler_status(ui, sd, vp, &stat, elem, row, demo, true, allow_hover, clip);
        emit_scrobbler_tools(ui, ipc, sd, vp, rb->x + rb->width - 10.0f, rb->y + 56.0f,
                             elem, row, is_builtin, true, allow_hover, clip);
        return;
    }

    float pad_x = compact_key ? 10.0f : 12.0f;
    float gap = compact_key ? 8.0f : 10.0f;
    float logo_sz = compact_key ? 28.0f : 32.0f;
    float tools_w = compact_key ? (28.0f + 4.0f + 48.0f + 4.0f + 26.0f)
                                : (112.0f + 6.0f + 52.0f + 6.0f + 28.0f);

    float cur_x = rb->x + pad_x;
    gishur_box sw = hist_box(cur_x, rb->y + floorf((rb->height - 20.0f) * 0.5f), 36.0f, 20.0f);
    (void)hist_push_clipped_hit(ui, MZT_HHIT_SCROB_TOGGLE, &sw, vp, row, 0);
    mzt_emit_adwaita_switch(ui, elem + 1U, &sw, sd->enabled, false, clip);
    cur_x += 36.0f + gap;

    gishur_box logo = hist_box(cur_x, rb->y + floorf((rb->height - logo_sz) * 0.5f), logo_sz, logo_sz);
    emit_scrobbler_logo(ui, elem + 9U, &logo, sd, is_builtin, clip);
    cur_x += logo_sz + gap + 2.0f;

    float tools_left = rb->x + rb->width - pad_x - tools_w;
    float flex_w = fmaxf(120.0f, tools_left - cur_x - gap);
    float col_gap = compact_key ? 8.0f : 12.0f;
    float status_min = compact_key ? 154.0f : 184.0f;
    float status_max = compact_key ? 204.0f : 248.0f;
    float status_w = fminf(status_max, fmaxf(status_min, (flex_w - col_gap) * 0.44f));
    status_w = fminf(status_w, fmaxf(60.0f, flex_w - col_gap - 80.0f));
    float id_w = fmaxf(80.0f, flex_w - col_gap - status_w);

    if (is_builtin) {
        gishur_box nb = hist_box(cur_x + 4.0f, rb->y + floorf((rb->height - 24.0f) * 0.5f),
                                 fmaxf(8.0f, id_w - 8.0f), 24.0f);
        mzt_emit_text(ui, elem + 2U, &nb, s_name, STYLE_SMALL_BOLD, th->text_primary, false, false, clip);
    } else {
        gishur_box nb = hist_box(cur_x, rb->y + 7.0f, id_w, 23.0f);
        gishur_box ub = hist_box(cur_x, rb->y + 32.0f, id_w, 21.0f);
        ub.width = emit_scrobbler_unencrypted(ui, sd, s_url, &ub, elem + 3U, ed_url, clip);
        emit_scrobbler_inline_field(ui, pane, vp, &nb, elem + 2U, MZT_HHIT_SCROB_NAME, row,
                                    editable, ed_name, s_name, "Server name",
                                    STYLE_SMALL_BOLD, STYLE_SMALL_BOLD, th->text_primary, allow_hover, clip);
        emit_scrobbler_inline_field(ui, pane, vp, &ub, elem + 3U, MZT_HHIT_SCROB_URL, row,
                                    editable, ed_url, s_url, "Add server URL",
                                    STYLE_CAPTION, STYLE_SMALL, th->text_secondary, allow_hover, clip);
    }

    gishur_box stat = hist_box(cur_x + id_w + col_gap, rb->y, status_w, rb->height);
    emit_scrobbler_status(ui, sd, vp, &stat, elem, row, demo, false, allow_hover, clip);
    emit_scrobbler_tools(ui, ipc, sd, vp, rb->x + rb->width - pad_x,
                         rb->y + floorf((rb->height - 28.0f) * 0.5f),
                         elem, row, is_builtin, compact_key, allow_hover, clip);
}

static void emit_overlay_scrollbar(mzt_ui *ui, mzt_overlay_scrollbar *sb,
                                   const gishur_box *vp, double scroll_y,
                                   double max_scroll, double page_h, uint32_t elem_id);

typedef struct scrob_strip_metrics {
    const char *msg_txt;
    bool is_err;
    int disp_pct;
    int disp_secs;
    float lbl_w;
    float pct_w;
    float pct_unit_w;
    float or_w;
    float secs_w;
    float secs_unit_w;
    float thresh_w;
    float height;
    bool thresh_on_row2;
    bool msg_on_row1;
    bool msg_on_row3;
} scrob_strip_metrics;

static void compute_scrob_strip_metrics(mzt_ui *ui, const mzt_history_pane *pane,
                                        const mzt_ipc_state *ipc, const char *bf_svc_lbl,
                                        float pw, scrob_strip_metrics *out) {
    *out = (scrob_strip_metrics){0};
    bool bf_run = (ipc != NULL && ipc->scrobbler_backfill.running);
    const char *msg_txt = "";
    bool is_err = false;
    if (ipc != NULL && ipc->scrobbler_removal_pending) {
        msg_txt = "Removing scrobbler...";
    } else if (ipc != NULL && ipc->scrobbler_toggles_pending) {
        msg_txt = "Waiting for scrobbler settings...";
    } else if (bf_run && ipc != NULL) {
        msg_txt = ipc->scrobbler_backfill.message[0]
            ? ipc->scrobbler_backfill.message
            : mzt_arena_printf(ui, "Backfilling %s (%d / %d)",
                               ipc->scrobbler_backfill.service[0] ? ipc->scrobbler_backfill.service : bf_svc_lbl,
                               ipc->scrobbler_backfill.imported, ipc->scrobbler_backfill.total);
    } else if (ipc != NULL && ipc->scrobbler_notice[0] != '\0') {
        msg_txt = ipc->scrobbler_notice;
        is_err = ipc->scrobbler_notice_is_error;
    }

    int disp_pct = (pane->thresh_drag_active && pane->thresh_drag_field == MZT_THRESH_PERCENT)
        ? pane->thresh_drag_preview : mzt_scrob_threshold_percent(ipc);
    int disp_secs = (pane->thresh_drag_active && pane->thresh_drag_field == MZT_THRESH_SECONDS)
        ? pane->thresh_drag_preview : mzt_scrob_threshold_seconds(ipc);

    float lbl_w = ceilf(mzt_measure_text_w(ui, "Threshold", STYLE_CAPTION));
    float pct_unit_w = ceilf(mzt_measure_text_w(ui, "%", STYLE_CAPTION));
    float pct_num_w = ceilf(mzt_measure_text_w(ui, "100", STYLE_CAPTION)) + 14.0f;
    float pct_w = pct_num_w + pct_unit_w + 4.0f;
    float or_w = ceilf(mzt_measure_text_w(ui, "or", STYLE_CAPTION));
    float secs_unit_w = ceilf(mzt_measure_text_w(ui, " s", STYLE_CAPTION));
    float secs_num_w = ceilf(mzt_measure_text_w(ui, "3600", STYLE_CAPTION)) + 14.0f;
    float secs_w = secs_num_w + secs_unit_w + 4.0f;
    float thresh_w = lbl_w + 6.0f + pct_w + 6.0f + or_w + 6.0f + secs_w;

    bool has_msg = msg_txt[0] != '\0';
    float row1_avail = pw - 400.0f;
    bool thresh_on_row2 = has_msg || row1_avail < thresh_w;
    bool msg_on_row1 = has_msg && row1_avail >= 120.0f;
    float row2_rem = pw - 20.0f - thresh_w - 12.0f;
    bool msg_on_row3 = has_msg && !msg_on_row1 && row2_rem < 90.0f;

    *out = (scrob_strip_metrics){
        .msg_txt = msg_txt,
        .is_err = is_err,
        .disp_pct = disp_pct,
        .disp_secs = disp_secs,
        .lbl_w = lbl_w,
        .pct_w = pct_w,
        .pct_unit_w = pct_unit_w,
        .or_w = or_w,
        .secs_w = secs_w,
        .secs_unit_w = secs_unit_w,
        .thresh_w = thresh_w,
        .height = msg_on_row3 ? 88.0f : (thresh_on_row2 ? 64.0f : 36.0f),
        .thresh_on_row2 = thresh_on_row2,
        .msg_on_row1 = msg_on_row1,
        .msg_on_row3 = msg_on_row3,
    };
}

static void emit_scrob_thresh_control(mzt_ui *ui, mzt_history_pane *pane,
                                      const gishur_box *ctrl_b, mzt_scrob_thresh_field field,
                                      uint32_t elem, int value, int pct_val, int secs_val,
                                      float unit_w, bool editable, bool allow_hover,
                                      uint16_t clip) {
    const mzt_theme *th = ui->theme;
    const bool is_pct = (field == MZT_THRESH_PERCENT);
    const mzt_hist_hit_kind hit_kind = is_pct ? MZT_HHIT_SCROB_THRESH_PCT : MZT_HHIT_SCROB_THRESH_SECS;
    if (is_pct) {
        pane->thresh_pct_box = *ctrl_b;
    } else {
        pane->thresh_secs_box = *ctrl_b;
    }
    if (mzt_hist_hits_push(ui, hit_kind, ctrl_b, 0, 0) && !editable) {
        ui->hist_hits[ui->hist_hit_count - 1].kind = MZT_HHIT_NONE;
    }

    if (ui->hover_deadline_ms > 0.0 && mzt_hover_hit(ui, ctrl_b, allow_hover)) {
        ui->hover_text = mzt_arena_printf(
            ui,
            is_pct
                ? "Scrobble after %d%% of track duration or %d s, whichever comes first "
                  "(unknown duration uses %d s). Click to type, drag horizontally, or scroll."
                : "Scrobble after %d%% of track duration or %d s, whichever comes first "
                  "(unknown duration uses %d s). Click to type, scroll, or drag horizontally.",
            pct_val, secs_val, secs_val);
    }

    bool editing = (pane->thresh_field == field && pane->thresh_input.focused);
    bool dragging = (pane->thresh_drag_active && pane->thresh_drag_field == field);
    if (editing) {
        pane->thresh_box = *ctrl_b;
        float edit_w = ctrl_b->width - unit_w - 2.0f;
        if (edit_w < 18.0f) {
            edit_w = 18.0f;
        }
        gishur_box edit_b = {ctrl_b->x, ctrl_b->y + 1.0f, edit_w, ctrl_b->height - 2.0f,
                             gishur_attach_idx_invalid(), 0U};
        mzt_emit_text_input(ui, elem, &edit_b, &pane->thresh_input, "",
                            STYLE_CAPTION, 5.0f, 4.0f, 3.0f, clip, &pane->thresh_input_box);
        gishur_box unit_b = {edit_b.x + edit_b.width + 2.0f, ctrl_b->y, unit_w, ctrl_b->height,
                             gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem, &unit_b, is_pct ? "%" : " s", STYLE_CAPTION,
                      th->text_secondary, false, false, clip);
        return;
    }

    const char *label = is_pct ? mzt_arena_printf(ui, "%d%%", value)
                               : mzt_arena_printf(ui, "%d s", value);
    bool hov = editable && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, ctrl_b);
    if (dragging) {
        mzt_emit_fill(ui, elem, ctrl_b, 4.0f, th->tab_active_bg, clip);
        mzt_emit_border(ui, elem, ctrl_b, 4.0f, 1.5f, th->accent, clip);
    } else if (hov) {
        mzt_emit_fill(ui, elem, ctrl_b, 4.0f, th->btn_hover, clip);
        mzt_emit_border(ui, elem, ctrl_b, 4.0f, 1.0f, th->accent, clip);
    } else {
        mzt_emit_fill_xywh(ui, elem, ctrl_b->x + 3.0f, ctrl_b->y + ctrl_b->height - 2.0f,
                           ctrl_b->width - 6.0f, 1.0f, 0.0f,
                           editable ? th->btn_border : th->hairline_dark, clip);
    }
    mzt_emit_text(ui, elem, ctrl_b, label, dragging ? STYLE_CAPTION_BOLD : STYLE_CAPTION,
                  editable ? th->text_primary : th->text_muted, true, false, clip);
}

static void emit_scrob_backfill_and_threshold(mzt_ui *ui, mzt_history_pane *pane,
                                              const mzt_ipc_state *ipc, const scrob_strip_metrics *m,
                                              const char *bf_svc_lbl, bool scrobblers_ready,
                                              bool allow_hover, float px, float pw,
                                              float list_bottom, float content_bottom,
                                              uint16_t outer_clip) {
    const mzt_theme *th = ui->theme;
    float strip_h = content_bottom - list_bottom;
    if (strip_h < 0.0f) {
        strip_h = 0.0f;
    }
    gishur_box bfb = {px, list_bottom, pw, strip_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_SCROB_BACKFILL_BAR, &bfb, 0.0f, th->window_base, outer_clip);
    mzt_emit_fill_xywh(ui, ID_SCROB_BACKFILL_BAR, px, list_bottom, pw, 1.0f, 0.0f, th->hairline_dark, outer_clip);

    bool bf_run = (ipc != NULL && ipc->scrobbler_backfill.running);
    bool bf_resume = (ui->scrobbler_backfill_svc_idx == 0 && ipc != NULL && ipc->scrobbler_backfill.can_resume_lb);
    bool bf_can_start = !bf_run && scrobblers_ready && ipc != NULL && ipc->scrobbler_count > 0U;
    bool bf_can_cancel = bf_run;
    bool bf_can_reset = bf_can_start;
    float bx = px + 10.0f;
    float row1_y = list_bottom + 6.0f;
    gishur_box b_svc = {bx, row1_y, 106.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
    mzt_hist_hits_push(ui, MZT_HHIT_BF_SVC, &b_svc, 0, 0);
    mzt_emit_kv_button(ui, ID_SCROB_BF_SVC, &b_svc, bf_svc_lbl, false, false,
                       allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b_svc), outer_clip);
    bx += 114.0f;
    gishur_box b_go = {bx, row1_y, 114.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
    if (bf_can_start) {
        mzt_hist_hits_push(ui, MZT_HHIT_BF_START, &b_go, 0, 0);
    }
    mzt_emit_kv_button_ex(ui, ID_SCROB_BF_START, &b_go,
                          bf_run ? "Running..." : (bf_resume ? "Resume Backfill" : "Start Backfill"),
                          !bf_run, bf_run, bf_can_start,
                          bf_can_start && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b_go), outer_clip);
    bx += 122.0f;
    gishur_box b_can = {bx, row1_y, 64.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
    if (bf_can_cancel) {
        mzt_hist_hits_push(ui, MZT_HHIT_BF_CANCEL, &b_can, 0, 0);
    }
    mzt_emit_kv_button_ex(ui, ID_SCROB_BF_CANCEL, &b_can, "Cancel", false, bf_run, bf_can_cancel,
                          bf_can_cancel && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b_can),
                          outer_clip);
    bx += 72.0f;
    gishur_box b_rst = {bx, row1_y, 60.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
    if (bf_can_reset) {
        mzt_hist_hits_push(ui, MZT_HHIT_BF_RESET, &b_rst, 0, 0);
    }
    mzt_emit_kv_button_ex(ui, ID_SCROB_BF_RESET, &b_rst, "Reset", false, false, bf_can_reset,
                          bf_can_reset && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b_rst),
                          outer_clip);

    pane->thresh_editable = scrobblers_ready && ipc && !ipc->scrobble_threshold_unsupported;
    float tx = m->thresh_on_row2 ? (px + 10.0f) : (px + pw - 10.0f - m->thresh_w);
    float ty = m->thresh_on_row2 ? (list_bottom + 34.0f) : row1_y;
    gishur_box lbl_b = {tx, ty, m->lbl_w, 24.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_SCROB_THRESH_LBL, &lbl_b, "Threshold", STYLE_CAPTION,
                  th->text_secondary, false, false, outer_clip);
    tx += m->lbl_w + 6.0f;

    gishur_box pct_b = {tx, ty, m->pct_w, 24.0f, gishur_attach_idx_invalid(), 0U};
    emit_scrob_thresh_control(ui, pane, &pct_b, MZT_THRESH_PERCENT, ID_SCROB_THRESH_PCT,
                              m->disp_pct, m->disp_pct, m->disp_secs, m->pct_unit_w,
                              pane->thresh_editable, allow_hover, outer_clip);
    tx += m->pct_w + 6.0f;

    gishur_box or_b = {tx, ty, m->or_w, 24.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_SCROB_THRESH_OR, &or_b, "or", STYLE_CAPTION,
                  th->text_secondary, false, false, outer_clip);
    tx += m->or_w + 6.0f;

    gishur_box secs_b = {tx, ty, m->secs_w, 24.0f, gishur_attach_idx_invalid(), 0U};
    emit_scrob_thresh_control(ui, pane, &secs_b, MZT_THRESH_SECONDS, ID_SCROB_THRESH_SECS,
                              m->disp_secs, m->disp_pct, m->disp_secs, m->secs_unit_w,
                              pane->thresh_editable, allow_hover, outer_clip);
    tx += m->secs_w;

    if (m->msg_txt[0] != '\0') {
        gishur_box b_msg = {0};
        if (m->msg_on_row1) {
            b_msg = (gishur_box){px + 390.0f, row1_y, pw - 400.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        } else if (!m->msg_on_row3) {
            float msg_x = tx + 12.0f;
            float msg_w = (px + pw - 10.0f) - msg_x;
            if (msg_w < 0.0f) {
                msg_w = 0.0f;
            }
            b_msg = (gishur_box){msg_x, ty, msg_w, 24.0f, gishur_attach_idx_invalid(), 0U};
        } else {
            b_msg = (gishur_box){px + 10.0f, list_bottom + 60.0f, pw - 20.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        }
        if (b_msg.width > 1.0f) {
            mzt_emit_text(ui, ID_SCROB_BF_MSG, &b_msg, m->msg_txt, STYLE_CAPTION,
                          m->is_err ? th->err_red : th->text_secondary, false, false, outer_clip);
        }
    }
}

void mzt_ui_emit_history_panel(mzt_ui *ui, const mzt_ipc_state *ipc, const gishur_box *panel_box,
                               bool is_modal, uint16_t outer_clip) {
    if (ui == NULL || panel_box == NULL) return;
    const mzt_theme *th = ui->theme;
    const bool live_v2 = (ipc != NULL && ipc->conn == MZT_CONN_CONNECTED && ipc->protocol_version >= 2);
    const bool live_history = live_v2 && ipc->history_loaded;
    const bool demo = ipc != NULL && ipc->conn == MZT_CONN_DEMO;
    const bool unavailable = ipc == NULL || ipc->conn == MZT_CONN_ERROR || ipc->conn == MZT_CONN_DISCONNECTED ||
        (ipc->hello_done && !live_v2 && !demo);
    const bool history_error = live_v2 && (ipc->history_read == MZT_READ_ERROR ||
        ipc->history_stats_read == MZT_READ_ERROR || ipc->scrobblers_read == MZT_READ_ERROR);
    const bool scrobblers_ready = demo || (live_v2 && ipc->scrobblers_read == MZT_READ_READY);
    const bool show_scrobblers = demo || (live_v2 && ipc->scrobblers_loaded);
    mzt_history_pane *pane = is_modal ? &ui->history_modal : &ui->history_view;
    int subtab = is_modal ? ui->history_modal_subtab : ui->history_subtab;
    bool obscured = !is_modal && mzt_has_any_overlay(ui);
    mzt_history_scroll *scroll = &pane->tabs[subtab];
    /* A retained page can stay visible during refresh, but its row positions cannot target the replacement. */
    pane->drawn_query_serial = live_history && ipc->history_read == MZT_READ_READY ? ipc->history_query_serial : 0;
    pane->drawn_scrobblers_revision = scrobblers_ready ? ipc->scrobblers_revision : 0;
    if (live_history) mzt_history_apply_pending_selection(pane, ipc);
    if (pane->inline_row >= 0 && !(live_v2 && ipc->scrobblers_read == MZT_READ_LOADING)) {
        (void)mzt_ui_sync_scrob_inline(ui, pane, ipc);
    }
    if ((pane->thresh_field != MZT_THRESH_NONE || pane->thresh_drag_armed) &&
        !(live_v2 && ipc->scrobblers_read == MZT_READ_LOADING)) {
        (void)mzt_ui_sync_scrob_threshold(ui, pane, ipc);
    }
    const bool allow_hover = is_modal ? (!ui->hist_dest_popover_open && ui->dlg.active == MZT_DLG_NONE)
                                      : !mzt_has_any_overlay(ui);
    mzt_hist_hits_clear(ui);

    float px = panel_box->x;
    float py = panel_box->y;
    float pw = panel_box->width;
    float ph = panel_box->height;
    float pad_x = pw < 560.0f ? 10.0f : 16.0f;
    float y = py + emit_history_subtabs(ui, px, py, pw, pad_x, subtab, is_modal, allow_hover, outer_clip);

    bool log_two_row = false;
    float footer_h = (subtab == 0) ? history_log_footer_height(ui, pw, pad_x, &log_two_row) : 40.0f;
    float content_bottom = py + ph - footer_h;
    if (content_bottom < y + 40.0f) content_bottom = y + 40.0f;

    if (subtab == 0) {
        pane->thresh_pct_box = (gishur_box){0};
        pane->thresh_secs_box = (gishur_box){0};
        pane->thresh_editable = false;
        /* Toolbar (38 px): multi-select Destination selector + summary */
        gishur_box tb = hist_box(px, y, pw, 38.0f);
        mzt_emit_fill(ui, ID_VIEW_TOOLBAR, &tb, 0.0f, th->window_base, outer_clip);
        mzt_emit_fill_xywh(ui, ID_VIEW_TOOLBAR, px, y + 37.0f, pw, 1.0f, 0.0f, th->hairline_dark, outer_clip);

        const char *dest_lbl = "All destinations";
        int total_dests = show_scrobblers ? (int)ipc->scrobbler_count : 0;
        if (pane->destination_count > 0) {
            if (pane->destination_count == 1) {
                const char *sel_id = pane->destinations[0];
                dest_lbl = sel_id;
                if (ipc != NULL) {
                    for (size_t di = 0U; di < ipc->scrobbler_count; ++di) {
                        if (strcmp(ipc->scrobblers[di].id, sel_id) == 0 && ipc->scrobblers[di].name[0]) {
                            dest_lbl = ipc->scrobblers[di].name;
                            break;
                        }
                    }
                }
            } else {
                dest_lbl = mzt_arena_printf(ui, "%d of %d destinations",
                                            pane->destination_count,
                                            total_dests > 0 ? total_dests : pane->destination_count);
            }
        }
        float dest_w = fminf(184.0f, fmaxf(124.0f, pw * 0.42f));
        gishur_box db = hist_box(px + pad_x, y + 6.0f, dest_w, 26.0f);
        mzt_hist_hits_push(ui, MZT_HHIT_DEST_BTN, &db, 0, 0);
        bool dhov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &db);
        mzt_emit_fill(ui, ID_HIST_DEST_BTN, &db, 6.0f,
                      ui->hist_dest_popover_open ? th->tab_active_bg : (dhov ? th->btn_hover : th->input_bg), outer_clip);
        mzt_emit_border(ui, ID_HIST_DEST_BTN, &db, 6.0f, 1.0f,
                        ui->hist_dest_popover_open ? th->accent : th->btn_border, outer_clip);
        gishur_box dlt = hist_box(db.x + 10.0f, db.y, db.width - 26.0f, db.height);
        mzt_emit_text(ui, ID_HIST_DEST_BTN, &dlt, dest_lbl, STYLE_SMALL_MEDIUM, th->text_primary, false, false, outer_clip);
        mzt_emit_image_xywh(ui, ID_HIST_DEST_BTN,
                            ui->hist_dest_popover_open ? MZT_IMG_CHEVRON_UP : MZT_IMG_CHEVRON_DOWN,
                            db.x + db.width - 16.0f, db.y + 7.5f, 11.0f, 11.0f, 0.0f, th->text_secondary, outer_clip);

        int total_rows = live_history ? (int)ipc->history_count : (demo ? ui->catalog.track_count : 0);
        const char *hsum = unavailable ? "Listening history unavailable." : "Connecting to listening history...";
        if (history_error) {
            hsum = "Could not load listening history or scrobbler status. Use Refresh to retry.";
        } else if (live_history) {
            hsum = mzt_arena_printf(ui, "%d total listens · %d shown", ipc->history_total_listens, total_rows);
            if (ipc->history_read == MZT_READ_LOADING) hsum = "Loading more listens...";
        } else if (live_v2) {
            hsum = "Loading listening history...";
        } else if (demo) {
            hsum = mzt_arena_printf(ui, "%d demo plays · %s", total_rows, dest_lbl);
        }
        float sum_x = db.x + db.width + 12.0f;
        gishur_box sb = hist_box(sum_x, y + 7.0f, fmaxf(40.0f, px + pw - pad_x - sum_x), 24.0f);
        bool result = ipc && ipc->backlog_notice_until_ms > mzt_now_ms() &&
                      (!history_error || ipc->backlog_notice_is_error);
        if (ipc && ipc->backlog_pending) hsum = "Waiting for backlog confirmation...";
        else if (result) hsum = ipc->backlog_notice;
        mzt_emit_text(ui, ID_TOOLBAR_SUMMARY, &sb, hsum, STYLE_SMALL,
                      result && ipc->backlog_notice_is_error ? th->err_red : th->text_secondary, false, false, outer_clip);
        y += 38.0f;

        /* Table Header (24 px, resizable/reorderable via ui->layout.history_cols) */
        gishur_box thb = hist_box(px, y, pw, 24.0f);
        if (!is_modal) ui->last_hist_hdr_box = thb;
        mzt_emit_fill(ui, ID_TABLE_HEADER, &thb, 0.0f, th->table_header_bg, outer_clip);
        mzt_emit_fill_xywh(ui, ID_TABLE_HEADER, thb.x, thb.y + thb.height - 1.0f, thb.width, 1.0f,
                           0.0f, th->hairline_dark, outer_clip);

        mzt_col_table *htbl = mzt_ui_col_table_for_view(ui, MZT_VIEW_HISTORY);
        mzt_col_solved hsolved = {0};
        float havail = pw - pad_x * 2.0f;
        if (havail < 220.0f) havail = 220.0f;
        mzt_columns_solve(htbl, MZT_ART_SEPARATE, havail, 6.0f, &hsolved);
        if (!is_modal) {
            ui->last_solved_cols = hsolved;
            ui->active_col_count = hsolved.count;
        }
        float cx[MZT_MAX_TABLE_COLS] = {0};
        float cw[MZT_MAX_TABLE_COLS] = {0};
        float hcur_x = px + pad_x;
        for (int c = 0; c < hsolved.count; ++c) {
            const mzt_col_spec *cs = &htbl->cols[hsolved.col_indices[c]];
            cx[c] = hcur_x;
            cw[c] = hsolved.widths[c];
            if (!is_modal && c < MAX_ACTIVE_COLS) {
                ui->last_col_x[c] = cx[c];
                ui->last_col_w[c] = cw[c];
            }
            gishur_box cb = hist_box(cx[c], y, cw[c], 24.0f);
            bool dragging_col = !is_modal && !ui->drag_col_reorder_is_ext &&
                                (ui->drag_col_reorder_vis == c && ui->drag_col_reorder_active);
            if (dragging_col) {
                mzt_emit_fill(ui, ID_TABLE_HEADER, &cb, 3.0f, th->tab_active_bg, outer_clip);
                mzt_emit_border(ui, ID_TABLE_HEADER, &cb, 3.0f, 1.0f, th->accent, outer_clip);
            }
            mzt_emit_text(ui, ID_TABLE_HEADER, &cb, cs->label, STYLE_CAPTION_BOLD,
                          dragging_col ? th->accent : th->text_secondary, false, cs->right_align, outer_clip);
            if (c + 1 < hsolved.count) {
                bool h_act = !is_modal && !ui->drag_col_is_ext &&
                             (ui->drag_col_handle == c || (allow_hover && ui->hover_col_handle == c));
                mzt_emit_fill_xywh(ui, ID_TABLE_HEADER, cx[c] + cw[c] + (h_act ? 2.0f : 3.0f),
                                   y + 4.0f, h_act ? 2.0f : 1.0f, 16.0f, 0.0f,
                                   h_act ? th->accent : th->hairline_dark, outer_clip);
            }
            hcur_x += cw[c] + 6.0f;
        }
        y += 24.0f;

        /* Virtualized rows viewport (strictly below thb.y + thb.height) */
        gishur_box vp = hist_box(px, y, pw, content_bottom - y);
        if (vp.y < thb.y + thb.height) {
            float d = (thb.y + thb.height) - vp.y;
            vp.y += d;
            vp.height = vp.height > d ? (vp.height - d) : 0.0f;
        }
        if (vp.height < 0.0f) vp.height = 0.0f;
        scroll->viewport = vp;
        mzt_emit_fill(ui, ID_LIST_VIEWPORT, &vp, 0.0f, th->surface_content, outer_clip);
        uint16_t rclip = mzt_push_clip(ui, &vp);

        int rh = ui->layout.history_row_height >= 18 ? ui->layout.history_row_height : 20;
        scroll->max = fmax(0.0, (double)total_rows * (double)rh - (double)vp.height);
        double shown_y = fmin(fmax(scroll->y, 0.0), scroll->max);
        bool restoring = !is_modal && ui->history_scroll_restore;
        if (restoring && (demo || (ipc != NULL && ipc->history_read == MZT_READ_READY &&
                         (!ipc->history_has_more || scroll->y <= scroll->max)))) {
            restoring = false;
            ui->history_scroll_restore = false;
        }
        if (!obscured && !restoring) scroll->y = shown_y;
        int first = (int)floor(shown_y / (double)rh);
        float ry = vp.y - (float)(shown_y - (double)first * (double)rh);

        if (total_rows == 0 && live_history) {
            const char *empty = (pane->destination_count > 0)
                ? "No listens match the selected destinations."
                : "No listening history recorded yet.";
            mzt_emit_text(ui, ID_LIST_VIEWPORT, &vp, empty, STYLE_BODY, th->text_muted, true, false, rclip);
        } else if (total_rows == 0 && !is_modal && live_v2 && !live_history && !history_error &&
                   (ipc->history_read == MZT_READ_LOADING || ipc->history_read == MZT_READ_IDLE)) {
            uint64_t hkey = UINT64_C(0x48000001) ^ ipc->connection_generation ^ (uint64_t)ipc->history_query_serial;
            float lfade = mzt_skel_local_fade(ui, hkey);
            if (lfade > 0.0f) {
                ui->history_loading_skel = true;
                ui->history_skel_box = vp;
                int nskel = (int)ceilf(vp.height / (float)rh);
                if (nskel < 1) nskel = 1;
                if (nskel > 50) nskel = 50;
                for (int k = 0; k < nskel; ++k) {
                    float sry = vp.y + (float)k * (float)rh;
                    if (sry > vp.y + vp.height + 2.0f) break;
                    gishur_box srb = hist_box(vp.x, sry, vp.width, (float)rh);
                    uint32_t sbg = ((k & 1) != 0) ? th->row_alt : th->surface_content;
                    if (sbg != th->surface_content) {
                        mzt_emit_fill(ui, ID_LIST_VIEWPORT, &srb, 0.0f, sbg, rclip);
                    }
                    for (int c = 0; c < hsolved.count; ++c) {
                        const mzt_col_spec *cs = &htbl->cols[hsolved.col_indices[c]];
                        int ck = COL_KIND_TITLE;
                        float bh = 6.0f;
                        switch (cs->kind) {
                        case MZT_CK_LISTENED:  ck = COL_KIND_LISTENED; break;
                        case MZT_CK_TITLE:     ck = COL_KIND_TITLE; bh = 8.0f; break;
                        case MZT_CK_ARTIST:    ck = COL_KIND_ARTIST; break;
                        case MZT_CK_ALBUM:     ck = COL_KIND_ALBUM; break;
                        case MZT_CK_DURATION:  ck = COL_KIND_DURATION; break;
                        case MZT_CK_SCROBBLED: ck = COL_KIND_SCROBBLED; break;
                        default: break;
                        }
                        float bw = mzt_skel_col_width(k, ck, cw[c]);
                        if (bw < 1.0f) continue;
                        float bx = cs->right_align ? (cx[c] + cw[c] - bw - 2.0f) : cx[c];
                        if (bx < cx[c]) bx = cx[c];
                        mzt_emit_skel_bar(ui, ID_LIST_VIEWPORT, bx,
                                          floorf(sry + ((float)rh - bh) * 0.5f),
                                          bw, bh, lfade, rclip);
                    }
                }
            }
        }
        for (int i = first; i < total_rows && ry < vp.y + vp.height; ++i) {
            gishur_box rb = hist_box(vp.x, ry, vp.width, (float)rh);
            {
                gishur_box hit = rb;
                hit.y = fmaxf(rb.y, vp.y);
                hit.height = fminf(rb.y + rb.height, vp.y + vp.height) - hit.y;
                if (mzt_hist_hits_push(ui, MZT_HHIT_ROW, &hit, i, 0) && !live_history)
                    ui->hist_hits[ui->hist_hit_count - 1].kind = MZT_HHIT_NONE;
            }
            bool is_sel = live_history && ush_selection_contains(pane->selection, (size_t)i);
            bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &vp) &&
                       mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
            uint32_t bg = is_sel ? th->row_selected
                        : (hov ? th->row_hover : ((i % 2 == 1) ? th->row_alt : th->surface_content));
            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &rb, 0.0f, bg, rclip);

            const char *t_time = "";
            const char *t_title = "";
            const char *t_artist = "";
            const char *t_album = "";
            double t_dur = 0.0;
            const char *t_stat = "";
            uint32_t stat_col = th->text_muted;
            if (live_history && i < (int)ipc->history_count) {
                const mzt_history_row *hr = &ipc->history_rows[i];
                if (hr->time_known && hr->listened_at_secs > 0) {
                    time_t ts = (time_t)hr->listened_at_secs;
                    struct tm tmv;
                    char tbuf[32] = "";
                    if (localtime_r(&ts, &tmv) != NULL) strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M", &tmv);
                    t_time = mzt_arena_printf(ui, "%s", tbuf);
                } else {
                    t_time = "Unknown";
                }
                t_title = hr->track.title;
                t_artist = hr->track.artist;
                t_album = hr->track.album;
                t_dur = hr->track.duration_sec;
                t_stat = hr->locally_recorded ? hr->dest_summary : "Imported";
                stat_col = hr->any_sent ? th->ok_green
                    : (hr->locally_recorded && strstr(t_stat, "Pending") != NULL ? th->status_warn : th->text_muted);
            } else if (i < ui->catalog.track_count) {
                const mzt_cat_track *ct = &ui->catalog.tracks[i];
                t_time = mzt_arena_printf(ui, "2026-12-08 16:%02d", 54 - (i * 3) % 50);
                t_title = ct->title;
                t_artist = ct->artist;
                t_album = ct->album;
                t_dur = ct->duration_sec;
                bool sent = (i % 5 != 3);
                t_stat = sent ? "Scrobbled" : "Pending";
                stat_col = sent ? th->ok_green : th->status_warn;
            }
            char ds[32] = "";
            if (t_dur > 0.01) mzt_format_duration(t_dur, ds);
            uint32_t fg_p = th->text_primary;
            uint32_t fg_s = is_sel ? th->text_on_sel_secondary : th->text_secondary;
            size_t focus;
            const mzt_history_row *listen = live_history && (size_t)i < ipc->history_count ? &ipc->history_rows[i] : NULL;
            mzt_label label = {
                .surface = ID_HIST_DEST_BTN,
                .occurrence = listen ? (listen->listen_id[0] ? listen->listen_id : listen->track.path) : t_time,
                .serial = listen ? (uint64_t)listen->id : 0,
                .focused = listen && ush_selection_focus(pane->selection, &focus) && focus == (size_t)i
            };
            for (int c = 0; c < hsolved.count; ++c) {
                const mzt_col_spec *cs = &htbl->cols[hsolved.col_indices[c]];
                label.field = (uint32_t)cs->kind;
                gishur_box cell = hist_box(cx[c], ry, cw[c], (float)rh);
                const char *txt = "";
                uint32_t st_id = STYLE_SMALL;
                uint32_t col = fg_s;
                switch (cs->kind) {
                case MZT_CK_LISTENED:  txt = t_time;   st_id = STYLE_MONO;    col = fg_s; break;
                case MZT_CK_TITLE:     txt = t_title;  st_id = STYLE_SMALL;   col = fg_p; break;
                case MZT_CK_ARTIST:    txt = t_artist; st_id = STYLE_SMALL;   col = fg_s; break;
                case MZT_CK_ALBUM:     txt = t_album;  st_id = STYLE_SMALL;   col = fg_s; break;
                case MZT_CK_DURATION:  txt = ds;       st_id = STYLE_MONO;    col = fg_s; break;
                case MZT_CK_SCROBBLED: txt = t_stat;   st_id = STYLE_CAPTION; col = stat_col; break;
                default: break;
                }
                emit_label(ui, label, ID_LIST_VIEWPORT, &cell, txt, st_id, col, false, cs->right_align, rclip);
            }
            ry += (float)rh;
        }
        mzt_emit_overlay_scrollbar_ex(ui, &scroll->sb, &vp, shown_y, scroll->max,
                                     (double)vp.height, ID_SCROLLBAR_THUMB, outer_clip, allow_hover);

        emit_history_log_footer(ui, ipc, pane, px, content_bottom, pw, footer_h, pad_x,
                                log_two_row, live_history, scrobblers_ready, allow_hover, outer_clip);
    } else {
        /* Custom destinations expose independent name and URL targets. */
        const float hdr_h = 36.0f;
        gishur_box hdr = hist_box(px, y, pw, hdr_h);
        mzt_emit_fill(ui, ID_VIEW_TOOLBAR, &hdr, 0.0f, th->popup_bg, outer_clip);
        gishur_box htitle = hist_box(px + pad_x, y + 8.0f, fmaxf(80.0f, pw * 0.45f), 22.0f);
        mzt_emit_text(ui, ID_VIEW_TOOLBAR, &htitle, "Destinations", STYLE_SMALL_BOLD,
                      th->text_primary, false, false, outer_clip);

        float add_w = mzt_measure_text_w(ui, "Add server...", STYLE_SMALL_SEMIBOLD) + 28.0f;
        gishur_box b_add = hist_box(px + pw - pad_x - add_w, y + 6.0f, add_w, 24.0f);
        mzt_hist_hits_push(ui, MZT_HHIT_SCROB_ADD, &b_add, 0, 0);
        bool add_hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b_add);
        if (add_hov) {
            mzt_emit_fill(ui, ID_HIST_BTN_BASE + 0U, &b_add, 6.0f, th->tab_active_bg, outer_clip);
        }
        mzt_emit_image_xywh(ui, ID_HIST_BTN_BASE + 0U, MZT_IMG_PLUS,
                            b_add.x + 6.0f, b_add.y + 6.0f, 12.0f, 12.0f, 0.0f, th->accent, outer_clip);
        gishur_box add_lbl = hist_box(b_add.x + 21.0f, b_add.y, b_add.width - 25.0f, b_add.height);
        mzt_emit_text(ui, ID_HIST_BTN_BASE + 0U, &add_lbl, "Add server...", STYLE_SMALL_SEMIBOLD,
                      th->accent, false, false, outer_clip);
        y += hdr_h;

        const char *bf_svc_lbl = (ui->scrobbler_backfill_svc_idx == 1) ? "Last.fm" : "ListenBrainz";
        scrob_strip_metrics strip = {0};
        compute_scrob_strip_metrics(ui, pane, ipc, bf_svc_lbl, pw, &strip);
        float bf_h = strip.height;
        float list_bottom = content_bottom - bf_h;
        if (list_bottom < y + 40.0f) list_bottom = y + 40.0f;

        gishur_box vp = hist_box(px, y, pw, list_bottom - y);
        scroll->viewport = vp;
        mzt_emit_fill(ui, ID_LIST_VIEWPORT, &vp, 0.0f, th->popup_bg, outer_clip);
        uint16_t rclip = mzt_push_clip(ui, &vp);

        pane->inline_box = (gishur_box){0};
        int scrob_n = show_scrobblers ? (int)ipc->scrobbler_count : 0;
        if (scrob_n == 0) {
            bool failed = live_v2 && ipc->scrobblers_read == MZT_READ_ERROR;
            const char *message = scrobblers_ready ? "No scrobblers configured. Click Add server... to add one."
                : (failed || unavailable) ? "Could not load scrobblers." : "Loading scrobblers...";
            mzt_emit_text(ui, ID_LIST_VIEWPORT, &vp, message, STYLE_BODY, th->text_muted, true, false, rclip);
            if (failed) {
                gishur_box retry = hist_box(vp.x + (vp.width - 80.0f) * 0.5f, vp.y + vp.height * 0.5f + 18.0f,
                                            80.0f, 26.0f);
                mzt_hist_hits_push(ui, MZT_HHIT_BTN_REFRESH, &retry, 0, 0);
                mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &retry, "Retry", false, false,
                                   allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &retry), rclip);
            }
        }

        const bool stacked = (pw < 560.0f);
        const bool compact_key = (pw < 760.0f);
        const float row_pitch = stacked ? 92.0f : 62.0f;
        const float card_top_pad = 4.0f;
        const float card_bot_pad = 12.0f;
        scroll->max = fmax(0.0, (double)scrob_n * (double)row_pitch + (double)(card_top_pad + card_bot_pad) - (double)vp.height);
        double shown_y = fmin(fmax(scroll->y, 0.0), scroll->max);
        if (show_scrobblers) scroll->y = shown_y;
        float card_y = vp.y + card_top_pad - (float)shown_y;
        float card_w = fmaxf(120.0f, vp.width - pad_x * 2.0f);
        if (scrob_n > 0) {
            gishur_box card = hist_box(vp.x + pad_x, card_y, card_w, (float)scrob_n * row_pitch);
            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &card, 9.0f, th->surface_content, rclip);
            mzt_emit_border(ui, ID_LIST_VIEWPORT, &card, 9.0f, 1.0f, th->border_subtle, rclip);
        }
        float ry = card_y;
        for (int r = 0; r < scrob_n; ++r) {
            gishur_box rb = hist_box(vp.x + pad_x, ry, card_w, row_pitch);
            if (rb.y + rb.height >= vp.y && rb.y <= vp.y + vp.height) {
                if (r > 0) {
                    mzt_emit_fill_xywh(ui, ID_LIST_VIEWPORT, rb.x + 1.0f, rb.y, rb.width - 2.0f, 1.0f,
                                       0.0f, th->border_subtle, rclip);
                }
                emit_scrobbler_row(ui, ipc, pane, &vp, &rb, r, demo, stacked, compact_key, allow_hover, rclip);
            }
            ry += row_pitch;
        }

        mzt_emit_overlay_scrollbar_ex(ui, &scroll->sb, &vp, shown_y, scroll->max,
                                     (double)vp.height, ID_SCROLLBAR_THUMB, outer_clip, allow_hover);

        emit_scrob_backfill_and_threshold(ui, pane, ipc, &strip, bf_svc_lbl, scrobblers_ready,
                                          allow_hover, px, pw, list_bottom, content_bottom, outer_clip);

        /* Scrobblers Footer (40 px): Offline mode | Last.fm API settings... */
        gishur_box ftr = hist_box(px, content_bottom, pw, footer_h);
        mzt_emit_fill(ui, ID_HIST_FOOTER, &ftr, 0.0f, th->window_base, outer_clip);
        mzt_emit_fill_xywh(ui, ID_HIST_FOOTER, px, content_bottom, pw, 1.0f, 0.0f, th->hairline_dark, outer_clip);

        float lfm_w = mzt_measure_text_w(ui, "Last.fm API settings...", STYLE_SMALL_MEDIUM) + 20.0f;
        gishur_box b_lfm = hist_box(px + pw - pad_x - lfm_w, content_bottom + 7.0f, lfm_w, 26.0f);
        mzt_hist_hits_push(ui, MZT_HHIT_SCROB_LASTFM_API, &b_lfm, 2, 0);
        mzt_emit_kv_button(ui, ID_HIST_BTN_BASE + 2U, &b_lfm, "Last.fm API settings...", false, false,
                           allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b_lfm), outer_clip);

        const char *full_off = "Offline mode (buffer listens locally)";
        const char *short_off = "Offline mode";
        float max_off_w = fmaxf(72.0f, b_lfm.x - (px + pad_x) - 12.0f);
        float full_off_w = 44.0f + mzt_measure_text_w(ui, full_off, STYLE_SMALL) + 4.0f;
        const char *off_lbl = (full_off_w <= max_off_w) ? full_off : short_off;
        float off_w = fminf(max_off_w, 44.0f + mzt_measure_text_w(ui, off_lbl, STYLE_SMALL) + 4.0f);
        gishur_box b_off = hist_box(px + pad_x, content_bottom + 8.0f, off_w, 24.0f);
        mzt_hist_hits_push(ui, MZT_HHIT_SCROB_OFFLINE, &b_off, 1, 0);
        gishur_box osw = hist_box(b_off.x, b_off.y + 2.0f, 36.0f, 20.0f);
        mzt_emit_adwaita_switch(ui, ID_HIST_BTN_BASE + 1U, &osw, ui->scrobbler_offline_mode, false, outer_clip);
        gishur_box olb = hist_box(b_off.x + 44.0f, b_off.y, fmaxf(20.0f, b_off.width - 44.0f), b_off.height);
        mzt_emit_text(ui, ID_HIST_BTN_BASE + 1U, &olb, off_lbl,
                      STYLE_SMALL, th->text_primary, false, false, outer_clip);
    }
}

static bool player_bar_shows_mini_art(const mzt_ui *ui) {
    /* Mirrors real Qt Muzaiten: HIDDEN on LibraryPanels & LibraryMusicExplorer when right sidebar art is shown;
     * VISIBLE on Queue, Playlists, Search, Files, History, Extensions. */
    if (ui->view == MZT_VIEW_LIBRARY && mzt_right_sidebar_active(&ui->layout, ui->view) &&
        ui->layout.show_right_album_art) {
        return false;
    }
    return true;
}

mzt_art_fallback_kind emit_cover_art_fit(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                         const gishur_box *cell, mzt_art_fit fit,
                                         const char *audio_path, const char *art_key,
                                         float radius, uint16_t parent_clip) {
    if (cell == NULL || cell->width < 4.0f || cell->height < 4.0f) return MZT_FALLBACK_NONE;
    float cw = cell->width;
    float ch = cell->height;
    float side = cw < ch ? cw : ch;
    gishur_box dst = *cell;
    uint16_t use_clip = parent_clip;

    switch (fit) {
    case MZT_ART_FIT: {
        float s = side - 2.0f;
        if (s < 12.0f) s = side;
        dst.x = floorf(cell->x + (cw - s) * 0.5f);
        dst.y = floorf(cell->y + (ch - s) * 0.5f);
        dst.width = s;
        dst.height = s;
        break;
    }
    case MZT_ART_FILL_CELL: {
        float s = cw > ch ? cw : ch;
        dst.x = floorf(cell->x + (cw - s) * 0.5f);
        dst.y = floorf(cell->y + (ch - s) * 0.5f);
        dst.width = s;
        dst.height = s;
        use_clip = mzt_push_clip_intersect(ui, cell, parent_clip);
        break;
    }
    case MZT_ART_FILL_WIDTH: {
        float s = cw;
        dst.x = cell->x;
        dst.y = floorf(cell->y + (ch - s) * 0.5f);
        dst.width = s;
        dst.height = s;
        use_clip = mzt_push_clip_intersect(ui, cell, parent_clip);
        break;
    }
    case MZT_ART_FILL_HEIGHT: {
        float s = ch;
        dst.x = floorf(cell->x + (cw - s) * 0.5f);
        dst.y = cell->y;
        dst.width = s;
        dst.height = s;
        use_clip = mzt_push_clip_intersect(ui, cell, parent_clip);
        break;
    }
    default:
        break;
    }
    return emit_cover_art_live(ui, ipc, elem, &dst, audio_path, art_key, NULL, NULL,
                               radius, false, use_clip, NULL, NULL, NULL);
}

void mzt_emit_overlay_scrollbar_ex(mzt_ui *ui, mzt_overlay_scrollbar *sb,
                                   const gishur_box *vp, double scroll_y,
                                   double max_scroll, double page_h,
                                   uint32_t elem_id, uint16_t clip_idx, bool allow_hover) {
    if (ui == NULL || sb == NULL || vp == NULL) return;
    mzt_sb_rect vr = {vp->x, vp->y, vp->width, vp->height};
    sb->last_vp = vr;
    sb->last_max_scroll = max_scroll > 0.0 ? max_scroll : 0.0;
    sb->last_page_h = page_h > 0.0 ? page_h : (double)vp->height;
    if (sb->last_max_scroll <= 0.5) {
        sb->hovered = false;
        return;
    }
    if (allow_hover && !sb->dragging) {
        sb->hovered = mzt_overlay_sb_in_ghost_zone(vr, sb->last_max_scroll, ui->mouse_x, ui->mouse_y);
    } else if (!sb->dragging) {
        sb->hovered = false;
    }
    bool expanded = sb->hovered || sb->dragging;
    mzt_sb_rect hr = {0};
    if (!mzt_overlay_sb_handle_rect(vr, scroll_y, sb->last_max_scroll, sb->last_page_h, &hr)) {
        return;
    }
    float tw = expanded ? hr.w : MZT_OVERLAY_SB_IDLE_W;
    float tx = expanded ? hr.x : (vr.x + vr.w - tw - 2.0f);
    const mzt_theme *thp = ui->theme;
    uint32_t col = sb->dragging ? thp->accent
                 : (sb->hovered ? thp->scroll_hover
                    : (thp->is_dark ? MZT_RGBA(255, 255, 255, 58) : MZT_RGBA(0, 0, 0, 52)));
    float rad = expanded ? MZT_OVERLAY_SB_HANDLE_RAD : 1.0f;
    mzt_emit_fill_xywh(ui, elem_id, tx, hr.y, tw, hr.h, rad, col, clip_idx);
}

void mzt_emit_overlay_scrollbar_h_ex(mzt_ui *ui, mzt_overlay_scrollbar *sb,
                                     const gishur_box *vp, double scroll_x,
                                     double max_scroll, double page_w,
                                     uint32_t elem_id, uint16_t clip_idx, bool allow_hover) {
    if (ui == NULL || sb == NULL || vp == NULL) return;
    mzt_sb_rect vr = {vp->x, vp->y, vp->width, vp->height};
    sb->last_vp = vr;
    sb->last_max_scroll = max_scroll > 0.0 ? max_scroll : 0.0;
    sb->last_page_h = page_w > 0.0 ? page_w : (double)vp->width;
    if (sb->last_max_scroll <= 0.5) {
        sb->hovered = false;
        return;
    }
    if (allow_hover && !sb->dragging) {
        sb->hovered = mzt_overlay_sb_h_in_ghost_zone(vr, sb->last_max_scroll, ui->mouse_x, ui->mouse_y);
    } else if (!sb->dragging) {
        sb->hovered = false;
    }
    bool expanded = sb->hovered || sb->dragging;
    mzt_sb_rect hr = {0};
    if (!mzt_overlay_sb_h_handle_rect(vr, scroll_x, sb->last_max_scroll, sb->last_page_h, &hr)) {
        return;
    }
    float th_h = expanded ? hr.h : MZT_OVERLAY_SB_IDLE_W;
    float ty = expanded ? hr.y : (vr.y + vr.h - th_h - 2.0f);
    const mzt_theme *thp = ui->theme;
    uint32_t col = sb->dragging ? thp->accent
                 : (sb->hovered ? thp->scroll_hover
                    : (thp->is_dark ? MZT_RGBA(255, 255, 255, 58) : MZT_RGBA(0, 0, 0, 52)));
    float rad = expanded ? MZT_OVERLAY_SB_HANDLE_RAD : 1.0f;
    mzt_emit_fill_xywh(ui, elem_id, hr.x, ty, hr.w, th_h, rad, col, clip_idx);
}

static void emit_overlay_scrollbar(mzt_ui *ui, mzt_overlay_scrollbar *sb,
                                   const gishur_box *vp, double scroll_y,
                                   double max_scroll, double page_h, uint32_t elem_id) {
    mzt_emit_overlay_scrollbar_ex(ui, sb, vp, scroll_y, max_scroll, page_h,
                                  elem_id, 0U, !mzt_has_any_overlay(ui));
}

static void record_and_emit_splitters(mzt_ui *ui, const gishur_frame *gf) {
    for (int i = 0; i < MZT_SPLIT_COUNT; ++i) {
        ui->split_rects[i].visible = false;
    }
    const mzt_layout_config *cfg = &ui->layout;
    const mzt_theme *th = ui->theme;
    gishur_box b = {0}, b2 = {0};

    if (ui->view == MZT_VIEW_LIBRARY && cfg->show_artist_sidebar &&
        mzt_find_box_ui(ui, gf, ID_ARTIST_SIDEBAR, &b)) {
        ui->split_rects[MZT_SPLIT_LIB_LEFT] = (mzt_popup_rect){
            b.x + b.width - 3.0f, b.y, 6.0f, b.height, true
        };
    }
    if (mzt_right_sidebar_active(cfg, ui->view) &&
        mzt_find_box_ui(ui, gf, ID_RIGHT_SIDEBAR, &b)) {
        ui->split_rects[MZT_SPLIT_LIB_RIGHT] = (mzt_popup_rect){
            b.x - 3.0f, b.y, 6.0f, b.height, true
        };
        if (cfg->show_right_queue && mzt_find_box_ui(ui, gf, ID_RS_QUEUE_PANE, &b) &&
            (cfg->show_right_track_info || cfg->show_right_album_art)) {
            ui->split_rects[MZT_SPLIT_RS_Q_INFO] = (mzt_popup_rect){
                b.x, b.y + b.height - 3.0f, b.width, 6.0f, true
            };
        }
        if (cfg->show_right_track_info && cfg->show_right_album_art &&
            mzt_find_box_ui(ui, gf, ID_RS_INFO_PANE, &b)) {
            ui->split_rects[MZT_SPLIT_RS_INFO_ART] = (mzt_popup_rect){
                b.x, b.y + b.height - 3.0f, b.width, 6.0f, true
            };
        }
    }
    if (ui->view == MZT_VIEW_LIBRARY && !ui->library_music_explorer && cfg->show_album_grid &&
        mzt_find_box_ui(ui, gf, ID_ALBUM_PANE, &b) && mzt_find_box_ui(ui, gf, ID_TABLE_PANE, &b2)) {
        ui->split_rects[MZT_SPLIT_CENTER_V] = (mzt_popup_rect){
            b.x, b.y + b.height - 3.0f, b.width, 6.0f, true
        };
    }
    if (ui->view == MZT_VIEW_PLAYLISTS && mzt_find_box_ui(ui, gf, ID_SEC_SIDEBAR, &b)) {
        ui->split_rects[MZT_SPLIT_PLAYLISTS_H] = (mzt_popup_rect){
            b.x + b.width - 3.0f, b.y, 6.0f, b.height, true
        };
    }

    bool allow_split_hov = !mzt_has_any_overlay(ui);
    for (int i = 1; i < MZT_SPLIT_COUNT; ++i) {
        if (!ui->split_rects[i].visible) continue;
        bool is_drag = ((int)ui->drag_splitter == i);
        bool is_hov = allow_split_hov && ((int)ui->hover_splitter == i);
        if (!is_drag && !is_hov) continue;
        const mzt_popup_rect *sr = &ui->split_rects[i];
        uint32_t col = is_drag ? th->accent
                               : MZT_RGBA((uint8_t)((th->accent >> 24) & 0xFFU),
                                          (uint8_t)((th->accent >> 16) & 0xFFU),
                                          (uint8_t)((th->accent >> 8) & 0xFFU),
                                          145U);
        bool horiz_bar = (i == MZT_SPLIT_CENTER_V || i == MZT_SPLIT_RS_Q_INFO || i == MZT_SPLIT_RS_INFO_ART);
        if (horiz_bar) {
            mzt_emit_fill_xywh(ui, ID_BODY, sr->x, sr->y + 2.0f, sr->w, 2.0f, 0.0f, col, 0U);
        } else {
            mzt_emit_fill_xywh(ui, ID_BODY, sr->x + 2.0f, sr->y, 2.0f, sr->h, 0.0f, col, 0U);
        }
    }
}

/* Width of the player bar's time labels. It changes only when the number of
 * digits does, so the seek bar stays put while a song plays. */
static float time_label_w(mzt_ui *ui, const mzt_ipc_state *ipc) {
    const double longest = fmax(ipc->duration_sec, mzt_ipc_interpolated_elapsed_sec(ipc, mzt_now_ms()));
    if (longest < 3599.5) return 36.0f;
    char text[32];
    mzt_format_duration(longest, text);
    for (char *c = text; *c != '\0'; ++c) {
        if (*c != ':') *c = '0';
    }
    return fmaxf(36.0f, ceilf(mzt_measure_text_w(ui, text, STYLE_CAPTION)) + 2.0f);
}

static void push_player_bar_nodes(mzt_ui *ui, const mzt_ipc_state *ipc, gishur_node_idx n_root) {
    float pb_h = mzt_ui_player_height(ui);
    float cov_sz = (ui->layout.player_cover_size >= 32.0f && ui->layout.player_cover_size <= 80.0f
                    ? ui->layout.player_cover_size : 50.0f);
    if (cov_sz > pb_h - 6.0f) cov_sz = pb_h - 6.0f;
    gishur_decl pb = gishur_decl_default(gishur_id_make(ID_PLAYER_BAR), n_root);
    pb.axis = GISHUR_AXIS_HORIZONTAL;
    pb.cross_align = GISHUR_ALIGN_CENTER;
    pb.width = gishur_size_grow(0.0f, 0.0f);
    pb.height = gishur_size_fixed(pb_h);
    pb.padding = gishur_edges_make(8.0f, 10.0f, 3.0f, 3.0f);
    pb.gap = 10.0f;
    gishur_node_idx n_pb = mzt_push_node(ui->gctx, &pb);

    if (player_bar_shows_mini_art(ui)) {
        gishur_decl ma = gishur_decl_default(gishur_id_make(ID_PB_MINI_ART), n_pb);
        ma.width = gishur_size_fixed(cov_sz);
        ma.height = gishur_size_fixed(cov_sz);
        mzt_push_node(ui->gctx, &ma);
    }

    /* Left transport cluster: 34x34 flat hover buttons */
    gishur_decl tr = gishur_decl_default(gishur_id_make(ID_PB_TRANSPORT), n_pb);
    tr.axis = GISHUR_AXIS_HORIZONTAL;
    tr.cross_align = GISHUR_ALIGN_CENTER;
    tr.width = gishur_size_fit(0.0f, 0.0f);
    tr.height = gishur_size_fixed(34.0f);
    tr.gap = 2.0f;
    gishur_node_idx n_tr = mzt_push_node(ui->gctx, &tr);

    uint64_t tbtns[3] = {ID_BTN_PREV, ID_BTN_PLAY, ID_BTN_NEXT};
    for (int i = 0; i < 3; ++i) {
        gishur_decl btn = gishur_decl_default(gishur_id_make(tbtns[i]), n_tr);
        btn.width = gishur_size_fixed(34.0f);
        btn.height = gishur_size_fixed(34.0f);
        mzt_push_node(ui->gctx, &btn);
    }

    /* Center stretch column (margins 16,0,16,0, gap 4 px) */
    gishur_decl ctr = gishur_decl_default(gishur_id_make(ID_PB_CENTER), n_pb);
    ctr.axis = GISHUR_AXIS_VERTICAL;
    ctr.cross_align = GISHUR_ALIGN_STRETCH;
    ctr.width = gishur_size_grow(220.0f, 0.0f);
    ctr.height = gishur_size_fixed(52.0f);
    ctr.padding = gishur_edges_xy(12.0f, 0.0f);
    ctr.gap = 4.0f;
    gishur_node_idx n_ctr = mzt_push_node(ui->gctx, &ctr);

    gishur_decl mr = gishur_decl_default(gishur_id_make(ID_PB_META_ROW), n_ctr);
    mr.axis = GISHUR_AXIS_HORIZONTAL;
    mr.cross_align = GISHUR_ALIGN_CENTER;
    mr.width = gishur_size_grow(0.0f, 0.0f);
    mr.height = gishur_size_fixed(30.0f);
    mr.gap = 10.0f;
    gishur_node_idx n_mr = mzt_push_node(ui->gctx, &mr);

    gishur_decl tgrp = gishur_decl_default(gishur_id_make(ID_PB_TITLE_GRP), n_mr);
    tgrp.axis = GISHUR_AXIS_VERTICAL;
    tgrp.cross_align = GISHUR_ALIGN_STRETCH;
    tgrp.width = gishur_size_grow(100.0f, 0.0f);
    tgrp.height = gishur_size_fixed(30.0f);
    mzt_push_node(ui->gctx, &tgrp);

    /* 100x22 interactive 10-zone half-star RatingStrip */
    gishur_decl rst = gishur_decl_default(gishur_id_make(ID_PB_RATING_STRIP), n_mr);
    rst.width = gishur_size_fixed(100.0f);
    rst.height = gishur_size_fixed(22.0f);
    mzt_push_node(ui->gctx, &rst);

    /* Personal provider controls (Heart / Dislike): hidden unless a personal provider is active. */
    if (mzt_ui_is_personal_provider_active(ipc)) {
        gishur_decl fav = gishur_decl_default(gishur_id_make(ID_PB_FAV_BTN), n_mr);
        fav.width = gishur_size_fixed(46.0f);
        fav.height = gishur_size_fixed(24.0f);
        mzt_push_node(ui->gctx, &fav);

        if (ui->track_preference < 0) {
            gishur_decl dis = gishur_decl_default(gishur_id_make(ID_PB_DISLIKE_BTN), n_mr);
            dis.width = gishur_size_fixed(24.0f);
            dis.height = gishur_size_fixed(24.0f);
            mzt_push_node(ui->gctx, &dis);
        }
    }

    gishur_decl tl = gishur_decl_default(gishur_id_make(ID_PB_TIMELINE_ROW), n_ctr);
    tl.axis = GISHUR_AXIS_HORIZONTAL;
    tl.cross_align = GISHUR_ALIGN_CENTER;
    tl.width = gishur_size_grow(0.0f, 0.0f);
    tl.height = gishur_size_fixed(16.0f);
    tl.gap = 8.0f;
    gishur_node_idx n_tl = mzt_push_node(ui->gctx, &tl);

    gishur_decl tel = gishur_decl_default(gishur_id_make(ID_TIME_ELAPSED), n_tl);
    tel.width = gishur_size_fixed(time_label_w(ui, ipc));
    tel.height = gishur_size_fixed(15.0f);
    mzt_push_node(ui->gctx, &tel);

    gishur_decl sk = gishur_decl_default(gishur_id_make(ID_SEEK_TRACK), n_tl);
    sk.width = gishur_size_grow(80.0f, 0.0f);
    sk.height = gishur_size_fixed(16.0f);
    mzt_push_node(ui->gctx, &sk);

    gishur_decl ttot = gishur_decl_default(gishur_id_make(ID_TIME_TOTAL), n_tl);
    ttot.width = gishur_size_fixed(time_label_w(ui, ipc));
    ttot.height = gishur_size_fixed(15.0f);
    mzt_push_node(ui->gctx, &ttot);

    /* Right controls: Volume, Repeat, Shuffle (34x34 each) + conditional Radio active badge */
    gishur_decl rt = gishur_decl_default(gishur_id_make(ID_PB_RIGHT), n_pb);
    rt.axis = GISHUR_AXIS_HORIZONTAL;
    rt.cross_align = GISHUR_ALIGN_CENTER;
    rt.width = gishur_size_fit(0.0f, 0.0f);
    rt.height = gishur_size_fixed(34.0f);
    rt.gap = 2.0f;
    gishur_node_idx n_rt = mzt_push_node(ui->gctx, &rt);

    if (ipc != NULL && ipc->stop_after_active) {
        gishur_decl sa = gishur_decl_default(gishur_id_make(ID_PB_STOP_AFTER), n_rt);
        sa.width = gishur_size_fixed(108.0f);
        sa.height = gishur_size_fixed(24.0f);
        mzt_push_node(ui->gctx, &sa);
    }

    if (mzt_ui_shows_player_volume(ipc)) {
        gishur_decl vi = gishur_decl_default(gishur_id_make(ID_BTN_VOL_ICON), n_rt);
        vi.width = gishur_size_fixed(34.0f);
        vi.height = gishur_size_fixed(34.0f);
        mzt_push_node(ui->gctx, &vi);
    }

    gishur_decl rep = gishur_decl_default(gishur_id_make(ID_BTN_REPEAT), n_rt);
    rep.width = gishur_size_fixed(34.0f);
    rep.height = gishur_size_fixed(34.0f);
    mzt_push_node(ui->gctx, &rep);

    gishur_decl shf = gishur_decl_default(gishur_id_make(ID_BTN_SHUFFLE), n_rt);
    shf.width = gishur_size_fixed(34.0f);
    shf.height = gishur_size_fixed(34.0f);
    mzt_push_node(ui->gctx, &shf);

    if (ui->shuffle_select.selected_index == 3U || (ipc != NULL && ipc->radio_active)) {
        gishur_decl rad = gishur_decl_default(gishur_id_make(ID_BTN_RADIO_IND), n_rt);
        rad.width = gishur_size_fixed(34.0f);
        rad.height = gishur_size_fixed(34.0f);
        mzt_push_node(ui->gctx, &rad);
    }

    if (ui->autoplay_enabled) {
        gishur_decl ap = gishur_decl_default(gishur_id_make(ID_BTN_AUTOPLAY), n_rt);
        ap.width = gishur_size_fixed(34.0f);
        ap.height = gishur_size_fixed(34.0f);
        mzt_push_node(ui->gctx, &ap);
    }
}

static void emit_player_bar_commands(mzt_ui *ui, const gishur_frame *gf,
                                     const mzt_ipc_state *ipc, const mzt_cat_track *active_tr) {
    const mzt_theme *th = ui->theme;
    gishur_box b = {0};

    if (mzt_find_box_ui(ui, gf, ID_PLAYER_BAR, &b)) {
        mzt_emit_fill(ui, ID_PLAYER_BAR, &b, 0.0f, th->window_base, 0U);
        if (ui->layout.player_bar_bottom) {
            mzt_emit_fill_xywh(ui, ID_PLAYER_BAR, b.x, b.y, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
        } else {
            mzt_emit_fill_xywh(ui, ID_PLAYER_BAR, b.x, b.y + b.height - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
        }
    }

    const char *np_title = (ipc->current_title[0] != '\0')
        ? ipc->current_title
        : (active_tr != NULL ? active_tr->title : "No track playing");
    const char *np_artist = (ipc->current_artist[0] != '\0')
        ? ipc->current_artist
        : (active_tr != NULL ? active_tr->artist : "");
    const char *np_album = (ipc->current_album[0] != '\0')
        ? ipc->current_album
        : (active_tr != NULL ? active_tr->album : "");
    const char *np_date = (ipc->current_date[0] != '\0')
        ? ipc->current_date
        : ((active_tr != NULL && active_tr->release_date[0] != '\0')
            ? active_tr->release_date
            : (active_tr != NULL ? active_tr->year : ""));
    const char *np_path = (ipc->current_path[0] != '\0')
        ? ipc->current_path
        : (active_tr != NULL ? active_tr->path : "");

    if (mzt_find_box_ui(ui, gf, ID_PB_MINI_ART, &b)) {
        emit_current_cover_art(ui, ipc, ID_PB_MINI_ART, &b, np_path,
                               ipc->current_artwork_key[0] ? ipc->current_artwork_key : np_album, 0U);
    }

    bool is_playing = ipc->is_playing;
    bool allow_hover = !mzt_has_any_overlay(ui);
    bool has_track = mzt_ipc_has_active_track(ipc);
    bool has_transport = has_track || ipc->queue_total > 0;

    if (mzt_find_box_ui(ui, gf, ID_BTN_PREV, &b)) {
        bool hov = has_transport && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (hov) mzt_emit_fill(ui, ID_BTN_PREV, &b, 5.0f, th->btn_hover, 0U);
        mzt_emit_image_xywh(ui, ID_BTN_PREV, MZT_IMG_PREV, b.x + 7.0f, b.y + 7.0f, 20.0f, 20.0f,
                            0.0f, has_transport ? th->text_primary : th->text_muted, 0U);
    }
    if (mzt_find_box_ui(ui, gf, ID_BTN_PLAY, &b)) {
        bool hov = has_transport && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (hov) mzt_emit_fill(ui, ID_BTN_PLAY, &b, 5.0f, th->btn_hover, 0U);
        mzt_emit_image_xywh(ui, ID_BTN_PLAY, is_playing ? MZT_IMG_PAUSE : MZT_IMG_PLAY,
                            b.x + 7.0f, b.y + 7.0f, 20.0f, 20.0f, 0.0f,
                            has_transport ? th->text_primary : th->text_muted, 0U);
    }
    if (mzt_find_box_ui(ui, gf, ID_BTN_NEXT, &b)) {
        bool hov = has_transport && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (hov) mzt_emit_fill(ui, ID_BTN_NEXT, &b, 5.0f, th->btn_hover, 0U);
        mzt_emit_image_xywh(ui, ID_BTN_NEXT, MZT_IMG_NEXT, b.x + 7.0f, b.y + 7.0f, 20.0f, 20.0f,
                            0.0f, has_transport ? th->text_primary : th->text_muted, 0U);
    }

    if (mzt_find_box_ui(ui, gf, ID_PB_TITLE_GRP, &b)) {
        uint16_t tclip = mzt_push_clip(ui, &b);
        gishur_box l1 = {b.x, b.y, b.width, 16.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box l2 = {b.x, b.y + 15.0f, b.width, 15.0f, gishur_attach_idx_invalid(), 0U};
        if (mzt_hover_hit(ui, &l1, allow_hover)) ui->hover_text = np_title;
        emit_label(ui, playback_label(ipc, ID_PB_TITLE, false), ID_PB_TITLE, &l1, np_title,
                   STYLE_BODY_BOLD, th->text_primary, false, false, tclip);
        if (np_artist[0] != '\0' || np_album[0] != '\0') {
            const char *sub = mzt_arena_printf(ui, "%s%s%s", np_artist,
                                               (np_artist[0] != '\0' && np_album[0] != '\0') ? " - " : "", np_album);
            if (np_date[0] != '\0') sub = mzt_arena_printf(ui, "%s (%s)", sub, np_date);
            if (mzt_hover_hit(ui, &l2, allow_hover)) ui->hover_text = sub;
            emit_label(ui, playback_label(ipc, ID_PB_SUBTITLE, false), ID_PB_SUBTITLE, &l2, sub,
                       STYLE_SMALL, th->text_secondary, false, false, tclip);
        }
    }

    int cur_rating = (ipc->conn == MZT_CONN_CONNECTED)
        ? (ipc->current_rating >= 0 ? ipc->current_rating : 0)
        : (active_tr != NULL ? active_tr->rating : 90);
    if (ipc->conn == MZT_CONN_CONNECTED) {
        if (strcasecmp(ipc->current_preference, "like") == 0) ui->track_preference = 1;
        else if (strcasecmp(ipc->current_preference, "dislike") == 0) ui->track_preference = -1;
        else ui->track_preference = 0;
    }
    if (mzt_find_box_ui(ui, gf, ID_PB_RATING_STRIP, &b)) {
        int disp_rating = has_track ? cur_rating : 0;
        if (has_track && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b)) {
            float rel = ui->mouse_x - (b.x + 5.0f);
            int half_idx = (int)floorf(rel / 9.0f);
            if (half_idx >= 0 && half_idx < 10) {
                disp_rating = (half_idx + 1) * 10;
            }
        }
        mzt_emit_stars_row(ui, ID_PB_RATING_STRIP, b.x + 5.0f, b.y + b.height * 0.5f,
                           disp_rating, 18.0f, 16.0f, false, true, 0U);
    }

    if (mzt_find_box_ui(ui, gf, ID_PB_FAV_BTN, &b)) {
        bool hov = has_track && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (has_track && (ui->heart_menu_open || hov)) {
            mzt_emit_fill(ui, ID_PB_FAV_BTN, &b, 4.0f,
                          ui->heart_menu_open ? th->tab_active_bg : th->btn_hover, 0U);
            mzt_emit_border(ui, ID_PB_FAV_BTN, &b, 4.0f, 1.0f,
                            ui->heart_menu_open ? th->accent : th->border_subtle, 0U);
            mzt_emit_fill_xywh(ui, ID_PB_FAV_BTN, b.x + 28.0f, b.y + 3.0f, 1.0f, b.height - 6.0f,
                               0.0f, th->hairline_dark, 0U);
        }
        bool liked = has_track && (ui->track_preference > 0);
        mzt_emit_image_xywh(ui, ID_PB_FAV_BTN, liked ? MZT_IMG_HEART_FILLED : MZT_IMG_HEART_OUTLINE,
                            b.x + 5.0f, b.y + 3.0f, 18.0f, 18.0f, 0.0f,
                            !has_track ? th->text_muted : (liked ? th->accent : th->text_secondary), 0U);
        mzt_emit_image_xywh(ui, ID_PB_FAV_BTN, MZT_IMG_CHEVRON_DOWN,
                            b.x + 31.0f, b.y + 6.0f, 12.0f, 12.0f, 0.0f,
                            has_track ? th->text_secondary : th->text_muted, 0U);
    }

    if (has_track && ui->track_preference < 0 && mzt_find_box_ui(ui, gf, ID_PB_DISLIKE_BTN, &b)) {
        bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (hov) mzt_emit_fill(ui, ID_PB_DISLIKE_BTN, &b, 4.0f, th->btn_hover, 0U);
        mzt_emit_image_xywh(ui, ID_PB_DISLIKE_BTN, MZT_IMG_DISLIKE,
                            b.x + 3.0f, b.y + 3.0f, 18.0f, 18.0f, 0.0f, th->err_red, 0U);
    }

    double dur = (ipc->duration_sec > 0.01) ? ipc->duration_sec
               : (active_tr != NULL && active_tr->duration_sec > 0.01 ? active_tr->duration_sec : 0.0);
    double el = mzt_ipc_interpolated_elapsed_sec(ipc, mzt_now_ms());
    if (ui->seek_dragging) {
        double r = ui->seek_drag_ratio;
        if (r < 0.0) r = 0.0;
        if (r > 1.0) r = 1.0;
        el = r * dur;
    }
    if (el < 0.0) el = 0.0;
    if (dur > 0.01 && el > dur) el = dur;
    const bool no_song = np_path[0] == '\0';
    if (no_song) el = dur = 0.0;
    float frac = dur > 0.01 ? (float)(el / dur) : 0.0f;

    char s_el[32], s_tot[32];
    mzt_format_duration(el, s_el);
    mzt_format_duration(dur, s_tot);
    if (mzt_find_box_ui(ui, gf, ID_TIME_ELAPSED, &b)) {
        mzt_emit_text(ui, ID_TIME_ELAPSED, &b, s_el, STYLE_CAPTION, th->text_secondary, false, false, 0U);
    }
    if (mzt_find_box_ui(ui, gf, ID_TIME_TOTAL, &b)) {
        if (dur > 0.01 || no_song)
            mzt_emit_text(ui, ID_TIME_TOTAL, &b, s_tot, STYLE_CAPTION, th->text_secondary, false, true, 0U);
    }
    ui->has_last_seek_box = false;
    ui->seek_hover_active = false;
    if (mzt_find_box_ui(ui, gf, ID_SEEK_TRACK, &b)) {
        ui->last_seek_box = b;
        ui->has_last_seek_box = true;
        float ry = floorf(b.y + (b.height - 4.0f) * 0.5f);
        mzt_emit_fill_xywh(ui, ID_SEEK_TRACK, b.x, ry, b.width, 4.0f, 2.0f, th->slider_trough, 0U);
        mzt_emit_border_xywh(ui, ID_SEEK_TRACK, b.x, ry, b.width, 4.0f, 2.0f, 0.75f, th->slider_trough_rim, 0U);
        if (has_track && frac > 0.001f) {
            mzt_emit_fill_xywh(ui, ID_SEEK_TRACK, b.x, ry, b.width * frac, 4.0f, 2.0f, th->seek_fill, 0U);
        }
        float ksz = (has_track && ui->seek_dragging) ? 16.0f : 14.0f;
        float kfrac = has_track ? frac : 0.0f;
        float kx = b.x + b.width * kfrac - ksz * 0.5f;
        if (kx < b.x) kx = b.x;
        if (kx > b.x + b.width - ksz) kx = b.x + b.width - ksz;
        float ky = floorf(b.y + (b.height - ksz) * 0.5f);
        mzt_emit_fill_xywh(ui, ID_SEEK_TRACK, kx, ky, ksz, ksz, ksz * 0.5f,
                           has_track ? th->slider_knob : th->surface_mid, 0U);
        mzt_emit_border_xywh(ui, ID_SEEK_TRACK, kx, ky, ksz, ksz, ksz * 0.5f, 1.0f,
                             has_track ? (ui->seek_dragging ? th->accent : th->slider_knob_border) : th->border_subtle, 0U);
        if (has_track && dur > 0.01 && b.width > 4.0f &&
            (ui->seek_dragging || (allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b)))) {
            double hr = ui->seek_dragging ? ui->seek_drag_ratio : (double)((ui->mouse_x - b.x) / b.width);
            if (hr < 0.0) hr = 0.0;
            if (hr > 1.0) hr = 1.0;
            ui->seek_hover_active = true;
            ui->seek_hover_ratio = hr;
            ui->seek_hover_x = b.x + b.width * (float)hr;
        }
    }

    double vol_pct = (ipc->conn == MZT_CONN_CONNECTED || ipc->conn == MZT_CONN_DEMO)
        ? ipc->volume_percent
        : ui->volume_numeric.value;
    uint32_t vol_slot = MZT_IMG_VOL_HIGH;
    if (vol_pct <= 0.5) vol_slot = MZT_IMG_VOL_MUTE;
    else if (vol_pct < 34.0) vol_slot = MZT_IMG_VOL_LOW;
    else if (vol_pct < 68.0) vol_slot = MZT_IMG_VOL_MED;

    ui->last_pb_stop_after_box = (gishur_box){0};
    if (ipc->stop_after_active && mzt_find_box_ui(ui, gf, ID_PB_STOP_AFTER, &b)) {
        ui->last_pb_stop_after_box = b;
        bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        mzt_emit_fill(ui, ID_PB_STOP_AFTER, &b, 12.0f,
                      hov ? th->accent : th->tab_active_bg, 0U);
        mzt_emit_border(ui, ID_PB_STOP_AFTER, &b, 12.0f, 1.0f, th->accent, 0U);
        const char *sa_lbl = "Stop after song";
        if (ipc->stop_after_deadline_ms > 0.0 || strcmp(ipc->stop_after_kind, "minutes") == 0) {
            const int seconds = mzt_stop_after_seconds(ipc, mzt_now_ms());
            sa_lbl = seconds >= 3600
                ? mzt_arena_printf(ui, "Stop in %d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60)
                : mzt_arena_printf(ui, "Stop in %d:%02d", seconds / 60, seconds % 60);
        } else if (ipc->stop_after_remaining_tracks > 1) {
            sa_lbl = mzt_arena_printf(ui, "Stop in %d songs", ipc->stop_after_remaining_tracks);
        }
        if (mzt_hover_hit(ui, &b, allow_hover)) {
            ui->hover_text = mzt_arena_printf(ui, "%s\nClick to cancel.", sa_lbl);
        }
        mzt_emit_text(ui, ID_PB_STOP_AFTER, &b, sa_lbl, STYLE_CAPTION,
                      hov ? th->text_on_accent : th->accent, true, false, 0U);
    }

    if (!mzt_ui_shows_player_volume(ipc)) {
        ui->volume_popover_open = false;
        if (ui->player_focus == ID_BTN_VOL_ICON) ui->player_focus = 0ULL;
    } else if (mzt_find_box_ui(ui, gf, ID_BTN_VOL_ICON, &b)) {
        bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (ui->volume_popover_open || hov) {
            mzt_emit_fill(ui, ID_BTN_VOL_ICON, &b, 5.0f,
                          ui->volume_popover_open ? th->tab_active_bg : th->btn_hover, 0U);
        }
        mzt_emit_image_xywh(ui, ID_BTN_VOL_ICON, vol_slot, b.x + 7.0f, b.y + 7.0f, 20.0f, 20.0f,
                            0.0f, (vol_pct <= 0.5) ? th->text_muted : th->text_primary, 0U);
    }

    bool rep_on = (ui->repeat_select.selected_index != 0U);
    bool rep_one = (ui->repeat_select.selected_index == 2U);
    uint32_t shuf_idx = ui->shuffle_select.selected_index;
    bool shuf_on = (shuf_idx != 0U);

    if (mzt_find_box_ui(ui, gf, ID_BTN_REPEAT, &b)) {
        bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (hov) mzt_emit_fill(ui, ID_BTN_REPEAT, &b, 5.0f, th->btn_hover, 0U);
        mzt_emit_image_xywh(ui, ID_BTN_REPEAT, rep_one ? MZT_IMG_REPEAT_ONE : MZT_IMG_REPEAT,
                            b.x + 7.0f, b.y + 7.0f, 20.0f, 20.0f, 0.0f,
                            rep_on ? th->accent : th->text_primary, 0U);
    }
    if (mzt_find_box_ui(ui, gf, ID_BTN_SHUFFLE, &b)) {
        bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (hov) mzt_emit_fill(ui, ID_BTN_SHUFFLE, &b, 5.0f, th->btn_hover, 0U);
        uint32_t sh_slot = (shuf_idx == 2U) ? MZT_IMG_SHUFFLE_LIB
                         : ((shuf_idx == 3U) ? MZT_IMG_SHUFFLE_RADIO : MZT_IMG_SHUFFLE);
        mzt_emit_image_xywh(ui, ID_BTN_SHUFFLE, sh_slot, b.x + 7.0f, b.y + 7.0f, 20.0f, 20.0f,
                            0.0f, shuf_on ? th->accent : th->text_primary, 0U);
    }
    if ((shuf_idx == 3U || ipc->radio_active) && mzt_find_box_ui(ui, gf, ID_BTN_RADIO_IND, &b)) {
        if (mzt_hover_hit(ui, &b, allow_hover)) {
            ui->hover_text = ipc->radio_active ? "Radio is adding picks. Open Radio controls."
                                              : "Radio shuffle is selected. Open Radio controls.";
        }
        bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (hov) mzt_emit_fill(ui, ID_BTN_RADIO_IND, &b, 5.0f, th->btn_hover, 0U);
        mzt_emit_image_xywh(ui, ID_BTN_RADIO_IND, MZT_IMG_RADIO, b.x + 7.0f, b.y + 7.0f, 20.0f, 20.0f,
                            0.0f, th->accent, 0U);
    }
    if (ui->autoplay_enabled && mzt_find_box_ui(ui, gf, ID_BTN_AUTOPLAY, &b)) {
        if (mzt_hover_hit(ui, &b, allow_hover)) {
            if (ipc->queue_autoplay_reason[0] != '\0') {
                snprintf(ui->autoplay_hover_buf, sizeof(ui->autoplay_hover_buf),
                         "Autoplay skipped: %s. Right-click to choose source.", ipc->queue_autoplay_reason);
                ui->hover_text = ui->autoplay_hover_buf;
            } else if (ipc->queue_autoplay_source[0] != '\0') {
                snprintf(ui->autoplay_hover_buf, sizeof(ui->autoplay_hover_buf),
                         "Autoplay is on (%s). Click to turn off, right-click for source.", ipc->queue_autoplay_source);
                ui->hover_text = ui->autoplay_hover_buf;
            } else {
                ui->hover_text = "Autoplay is on. Click to turn it off, right-click for source.";
            }
        }
        bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        if (hov) mzt_emit_fill(ui, ID_BTN_AUTOPLAY, &b, 5.0f, th->btn_hover, 0U);
        mzt_emit_image_xywh(ui, ID_BTN_AUTOPLAY, MZT_IMG_AUTOPLAY, b.x + 7.0f, b.y + 7.0f, 20.0f, 20.0f,
                            0.0f, th->accent, 0U);
    }
}

/* ==================== Static Reference Data for Playlists / Extensions / Scrobblers ==================== */

typedef struct mzt_playlist_def {
    const char *name;
    const char *iso_date; /* NULL if none */
    int count;
    bool autosaved;
} mzt_playlist_def;

static const mzt_playlist_def DEMO_PLAYLISTS[9] = {
    {"Late Night Jazz",     "2026-11-29T22:28:26", 16, false},
    {"Top Rated Classics",  NULL,                   9, false},
    {"Modal & Cool",        NULL,                   7, false},
    {"Vinyl Reference",     "2026-10-14T18:12:04", 11, false},
    {"Session Favorites",   NULL,                   8, false},
    {"saved queue 1",       "2026-12-08T16:01:33", 16, true},
    {"saved queue 2",       "2026-12-08T14:58:40", 14, true},
    {"saved queue 3",       "2026-12-07T16:17:09", 10, true},
    {"saved queue 4",       "2026-12-06T23:54:51", 12, true},
};

const char *mzt_demo_playlist_name(int index) {
    if (index < 0 || index >= 9) return "";
    return DEMO_PLAYLISTS[index].name;
}

int mzt_demo_playlist_count(int index) {
    if (index < 0 || index >= 9) return 0;
    return DEMO_PLAYLISTS[index].count;
}

static const struct {
    const char *title;
    const char *sub;
} EXT_CAROUSEL_LISTEN[6] = {
    {"Kind of Blue",        "Miles Davis"},
    {"Late Night Session",  "Playlist"},
    {"Giant Steps",         "John Coltrane"},
    {"Time Out",            "Dave Brubeck Quartet"},
    {"Maiden Voyage",       "Herbie Hancock"},
    {"Waltz for Debby",     "Bill Evans Trio"},
};

static const struct {
    const char *title;
    const char *sub;
} EXT_CAROUSEL_RECAPS[5] = {
    {"2026 Recap",            "Playlist"},
    {"Autumn Highlights '26", "Playlist"},
    {"Summer Recap '26",      "Playlist"},
    {"2025 Year in Jazz",     "Playlist"},
    {"2024 Replay",           "Playlist"},
};

const char *mzt_demo_extension_title(const mzt_ui *ui, int index) {
    if (index >= 0 && index < 6) return EXT_CAROUSEL_LISTEN[index].title;
    if (index >= 100 && index < 106 && index - 100 < ui->catalog.track_count)
        return ui->catalog.tracks[index - 100].title;
    if (index >= 200 && index < 205) return EXT_CAROUSEL_RECAPS[index - 200].title;
    return "";
}

/* ==================== Floating Popovers & Interactive Menus ==================== */

bool mzt_menu_entry_checked(const mzt_ui *ui, mzt_menu_action action_id) {
    switch (action_id) {
    case MZT_ACT_LIB_GUESSED_META:
        return ui->menu_show_guessed_meta;
    case MZT_ACT_VIEW_TAB_BAR:
        return ui->layout.show_nav_bar;
    case MZT_ACT_VIEW_TRACK_INFO:
        return ui->layout.show_right_track_info;
    case MZT_ACT_VIEW_ART_SEPARATE:
        return ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH;
    case MZT_ACT_VIEW_UNSUPPORTED_FILES:
        return ui->files_show_unsupported;
    case MZT_ACT_VIEW_ART_INLINE:
        return ui->layout.tracks_art_mode == MZT_ART_INLINE || ui->layout.tracks_art_mode == MZT_ART_BOTH;
    case MZT_ACT_PB_AUTOPLAY:
        return ui->autoplay_enabled;
    case MZT_ACT_RADIO_ADVENTUROUS:
        return ui->menu_adventurous;
    case MZT_ACT_HIST_OFFLINE:
        return ui->scrobbler_offline_mode;
    case MZT_ACT_SET_THEME:
        return mzt_ui_effective_is_dark(ui);
    case MZT_ACT_SET_THEME_SYSTEM:
        return ui->layout.theme == MZT_THEME_SYSTEM;
    case MZT_ACT_SET_THEME_LIGHT:
        return ui->layout.theme == MZT_THEME_LIGHT;
    case MZT_ACT_SET_THEME_DARK:
        return ui->layout.theme == MZT_THEME_DARK;
    case MZT_ACT_SET_COMPACT_MENU:
        return ui->menu_compact_menu;
    default:
        return false;
    }
}

static float popup_scroll_offset(mzt_ui *ui, mzt_popup_scroll_id id, float content_h, float viewport_h) {
    mzt_popup_scroll *scroll = &ui->popup_scroll[id];
    double max = fmax(0.0, (double)content_h - (double)viewport_h);
    if (max != scroll->max) mzt_smooth_cancel(&scroll->smooth);
    scroll->max = max;
    if (id == MZT_POPUP_SCROLL_COMPACT_MENU && ui->compact_picker_hover >= 0 && ui->menu_cursor.owner) {
        scroll->y = mzt_menu_reveal(scroll->y, 24.0 * ui->compact_picker_hover, 24.0, viewport_h);
    } else if ((id == MZT_POPUP_SCROLL_MENU && ui->menu_cursor.owner == MZT_OVERLAY_MENU) ||
               (id == MZT_POPUP_SCROLL_EXTENSIONS && ui->menu_cursor.owner == MZT_OVERLAY_EXTENSIONS) ||
               (id == MZT_POPUP_SCROLL_EXT_DEST && ui->menu_cursor.owner == MZT_OVERLAY_EXT_DEST)) {
        scroll->y = mzt_menu_reveal(scroll->y, ui->menu_cursor.top, id == MZT_POPUP_SCROLL_MENU ? 24.0 : 26.0,
                                    viewport_h);
    }
    scroll->y = fmin(scroll->y, max);
    return (float)scroll->y;
}

static uint16_t modal_list_clip(mzt_ui *ui, const gishur_box *card, float header_h,
                                int count, float *row_y) {
    mzt_popup_scroll *scroll = &ui->popup_scroll[MZT_POPUP_SCROLL_MODAL_LIST];
    if (scroll->owner != (int)ui->active_modal) {
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_MODAL_LIST);
        scroll->owner = (int)ui->active_modal;
    }
    gishur_box vp = {card->x + 16.0f, card->y + header_h, card->width - 32.0f,
                     fmaxf(1.0f, card->height - header_h - 48.0f), gishur_attach_idx_invalid(), 0U};
    ui->popup_modal_scroll_rect = (mzt_popup_rect){vp.x, vp.y, vp.width, vp.height, true};
    *row_y = vp.y - popup_scroll_offset(ui, MZT_POPUP_SCROLL_MODAL_LIST, (float)count * 34.0f, vp.height);
    return mzt_push_clip(ui, &vp);
}

static void emit_classic_text_prompt(mzt_ui *ui, const mzt_theme *th, float vw, float vh) {
    const bool dark = th->is_dark;
    const uint32_t sheet_bg = dark ? MZT_RGBA(34, 34, 34, 255) : MZT_RGBA(249, 248, 247, 255);
    const uint32_t chrome_bg = dark ? MZT_RGBA(40, 40, 40, 255) : MZT_RGBA(246, 245, 244, 255);
    const uint32_t ink = dark ? MZT_RGBA(246, 245, 244, 255) : MZT_RGBA(36, 36, 36, 255);
    const uint32_t sec_ink = dark ? MZT_RGBA(191, 193, 197, 255) : MZT_RGBA(98, 100, 107, 255);
    const uint32_t line = dark ? MZT_RGBA(81, 81, 81, 255) : MZT_RGBA(222, 222, 220, 255);
    const uint32_t sheet_bd = dark ? MZT_RGBA(255, 255, 255, 28) : MZT_RGBA(34, 31, 35, 36);
    const uint32_t sh_amb = dark ? MZT_RGBA(0, 0, 0, 140) : MZT_RGBA(17, 21, 28, 66);
    const uint32_t sh_con = dark ? MZT_RGBA(0, 0, 0, 76) : MZT_RGBA(23, 32, 50, 34);
    const uint32_t btn_bg = dark ? MZT_RGBA(69, 69, 69, 255) : MZT_RGBA(238, 237, 235, 255);
    const uint32_t btn_hov = dark ? MZT_RGBA(80, 80, 80, 255) : MZT_RGBA(230, 229, 227, 255);
    const uint32_t blue = dark ? MZT_RGBA(121, 175, 246, 255) : MZT_RGBA(53, 132, 228, 255);
    const uint32_t focus_ring = dark ? MZT_RGBA(121, 175, 246, 76) : MZT_RGBA(218, 229, 242, 210);
    const uint32_t pri_bg = MZT_RGBA(32, 109, 203, 255);
    const uint32_t pri_hov = dark ? MZT_RGBA(44, 125, 224, 255) : MZT_RGBA(21, 93, 181, 255);
    const float card_r = 12.0f;
    const float ftr_h = 44.0f;

    float mw = 420.0f;
    if (mw > vw - 32.0f) {
        mw = vw > 32.0f ? (vw - 32.0f) : vw;
    }
    if (mw < 240.0f) {
        mw = vw > 240.0f ? 240.0f : vw;
    }
    float mh = 176.0f;
    if (mh > vh - 32.0f) {
        mh = vh > 32.0f ? (vh - 32.0f) : vh;
    }
    if (mh < 156.0f) {
        mh = vh > 156.0f ? 156.0f : vh;
    }
    float mx = floorf((vw - mw) * 0.5f);
    float my = floorf((vh - mh) * 0.5f);
    if (mx < 0.0f) {
        mx = 0.0f;
    }
    if (my < 0.0f) {
        my = 0.0f;
    }
    gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
    ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

    mzt_emit_shadow(ui, ID_ROOT, &mb, card_r, 28.0f, 10.0f, sh_amb, 0U);
    mzt_emit_shadow(ui, ID_ROOT, &mb, card_r, 8.0f, 2.0f, sh_con, 0U);
    mzt_emit_fill(ui, ID_ROOT, &mb, card_r, sheet_bg, 0U);

    const float pad_x = 16.0f;
    const float inner_w = mw > pad_x * 2.0f ? (mw - pad_x * 2.0f) : mw;
    const char *title = ui->prompt_title[0] != '\0' ? ui->prompt_title : "Enter Name";
    gishur_box hdr = {mx + pad_x, my + 8.0f, inner_w, 26.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_ROOT, &hdr, mzt_arena_ellipsize(ui, title, inner_w, STYLE_HEADING),
                  STYLE_HEADING, ink, false, false, 0U);

    const char *label = ui->prompt_label[0] != '\0' ? ui->prompt_label : "Name:";
    gishur_box lbl = {mx + pad_x, my + 44.0f, inner_w, 18.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_ROOT, &lbl, mzt_arena_ellipsize(ui, label, inner_w, STYLE_SMALL),
                  STYLE_SMALL, sec_ink, false, false, 0U);

    gishur_box inp = {mx + pad_x, my + 68.0f, inner_w, 32.0f, gishur_attach_idx_invalid(), 0U};
    ui->popup_prompt_input_rect = (mzt_popup_rect){inp.x, inp.y, inp.width, inp.height, true};
    if (ui->modal_text_input.focused) {
        gishur_box halo = {inp.x - 2.0f, inp.y - 2.0f, inp.width + 4.0f, inp.height + 4.0f,
                           gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, ID_ROOT, &halo, 8.5f, focus_ring, 0U);
    }
    mzt_emit_text_input(ui, ID_ROOT, &inp, &ui->modal_text_input,
                        ui->prompt_placeholder[0] != '\0' ? ui->prompt_placeholder : "Enter name...",
                        STYLE_SMALL, 9.0f, 9.0f, 6.5f, 0U, &ui->last_prompt_text_box);
    mzt_emit_border(ui, ID_ROOT, &inp, 6.5f, ui->modal_text_input.focused ? 1.5f : 1.0f,
                    ui->modal_text_input.focused ? blue : line, 0U);

    gishur_box ftr = {mx, my + mh - ftr_h, mw, ftr_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_ROOT, &ftr, card_r, chrome_bg, 0U);
    mzt_emit_fill_xywh(ui, ID_ROOT, ftr.x, ftr.y, ftr.width, card_r, 0.0f, chrome_bg, 0U);
    mzt_emit_fill_xywh(ui, ID_ROOT, ftr.x + 1.0f, ftr.y, ftr.width - 2.0f, 1.0f, 0.0f, line, 0U);
    mzt_emit_border(ui, ID_ROOT, &mb, card_r, 1.0f, sheet_bd, 0U);

    const char *ok_lbl = ui->prompt_ok_label[0] != '\0' ? ui->prompt_ok_label : "OK";
    float ok_w = ceilf(mzt_measure_text_w(ui, ok_lbl, STYLE_SMALL_SEMIBOLD) + 28.0f);
    if (ok_w < 84.0f) {
        ok_w = 84.0f;
    }
    float cn_w = 76.0f;
    const float gap = 8.0f;
    if (ok_w + cn_w + gap > inner_w && inner_w > 96.0f) {
        const float scale = (inner_w - gap) / (ok_w + cn_w);
        ok_w = floorf(ok_w * scale);
        cn_w = floorf(cn_w * scale);
    }
    const float fy = ftr.y + 8.0f;
    gishur_box okb = {mx + mw - 14.0f - ok_w, fy, ok_w, 28.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box cnb = {okb.x - gap - cn_w, fy, cn_w, 28.0f, gishur_attach_idx_invalid(), 0U};
    ui->popup_prompt_ok_rect = (mzt_popup_rect){okb.x, okb.y, okb.width, okb.height, true};
    ui->popup_prompt_cancel_rect = (mzt_popup_rect){cnb.x, cnb.y, cnb.width, cnb.height, true};
    ui->popup_modal_close_rect = ui->popup_prompt_cancel_rect;

    const bool cn_hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cnb);
    const bool ok_hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &okb);
    mzt_emit_fill(ui, ID_ROOT, &cnb, 7.0f, cn_hov ? btn_hov : btn_bg, 0U);
    mzt_emit_text(ui, ID_ROOT, &cnb, "Cancel", STYLE_SMALL_MEDIUM, ink, true, false, 0U);
    mzt_emit_fill(ui, ID_ROOT, &okb, 7.0f, ok_hov ? pri_hov : pri_bg, 0U);
    mzt_emit_text(ui, ID_ROOT, &okb, mzt_arena_ellipsize(ui, ok_lbl, okb.width - 10.0f, STYLE_SMALL_SEMIBOLD),
                  STYLE_SMALL_SEMIBOLD, MZT_RGBA(255, 255, 255, 255), true, false, 0U);
}

typedef struct add_pl_target_info {
    bool present;
    char title[192];
    char subtitle[256];
    char duration[24];
    char art_path[512];
    char art_key[96];
    char art_png[PATH_MAX];
} add_pl_target_info;

static void format_pl_duration(double sec, char *out, size_t cap) {
    if (out == NULL || cap == 0U) {
        return;
    }
    out[0] = '\0';
    if (sec <= 0.5) {
        return;
    }
    int total = (int)llround(sec);
    int hours = total / 3600;
    int mins = (total % 3600) / 60;
    int secs = total % 60;
    if (hours > 0) {
        snprintf(out, cap, "%d:%02d:%02d", hours, mins, secs);
    } else {
        snprintf(out, cap, "%d:%02d", mins, secs);
    }
}

static void format_artist_album(const char *artist, const char *album, char *out, size_t cap) {
    bool has_a = artist != NULL && artist[0] != '\0';
    bool has_b = album != NULL && album[0] != '\0';
    if (has_a && has_b) {
        snprintf(out, cap, "%s \xC2\xB7 %s", artist, album);
    } else if (has_a) {
        cat_copy(out, cap, artist);
    } else if (has_b) {
        cat_copy(out, cap, album);
    } else {
        out[0] = '\0';
    }
}

static bool lookup_track_target(const mzt_ui *ui, const mzt_ipc_state *ipc, const char *path,
                                add_pl_target_info *out) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }
    if (ipc != NULL && ipc->current_path[0] != '\0' && strcmp(ipc->current_path, path) == 0) {
        cat_copy(out->title, sizeof(out->title), ipc->current_title);
        format_artist_album(ipc->current_artist, ipc->current_album, out->subtitle, sizeof(out->subtitle));
        format_pl_duration(ipc->duration_sec, out->duration, sizeof(out->duration));
        cat_copy(out->art_path, sizeof(out->art_path), path);
        cat_copy(out->art_key, sizeof(out->art_key), ipc->current_artwork_key);
        cat_copy(out->art_png, sizeof(out->art_png), ipc->current_artwork_path);
        return out->title[0] != '\0';
    }
    if (ipc != NULL) {
        for (size_t i = 0U; i < ipc->queue_count; ++i) {
            const mzt_track *t = &ipc->queue_items[i];
            if (strcmp(t->path, path) == 0) {
                cat_copy(out->title, sizeof(out->title), t->title);
                format_artist_album(t->artist, t->album, out->subtitle, sizeof(out->subtitle));
                format_pl_duration(t->duration_sec, out->duration, sizeof(out->duration));
                cat_copy(out->art_path, sizeof(out->art_path), t->path);
                cat_copy(out->art_key, sizeof(out->art_key), t->artwork_key);
                return out->title[0] != '\0';
            }
        }
        for (size_t i = 0U; i < ipc->playlist_track_count; ++i) {
            const mzt_track *t = &ipc->playlist_tracks[i].track;
            if (strcmp(t->path, path) == 0) {
                cat_copy(out->title, sizeof(out->title), t->title);
                format_artist_album(t->artist, t->album, out->subtitle, sizeof(out->subtitle));
                format_pl_duration(t->duration_sec, out->duration, sizeof(out->duration));
                cat_copy(out->art_path, sizeof(out->art_path), t->path);
                cat_copy(out->art_key, sizeof(out->art_key), t->artwork_key);
                return out->title[0] != '\0';
            }
        }
        for (size_t i = 0U; i < ipc->search_count; ++i) {
            const mzt_track *t = &ipc->search_items[i];
            if (strcmp(t->path, path) == 0) {
                cat_copy(out->title, sizeof(out->title), t->title);
                format_artist_album(t->artist, t->album, out->subtitle, sizeof(out->subtitle));
                format_pl_duration(t->duration_sec, out->duration, sizeof(out->duration));
                cat_copy(out->art_path, sizeof(out->art_path), t->path);
                cat_copy(out->art_key, sizeof(out->art_key), t->artwork_key);
                return out->title[0] != '\0';
            }
        }
    }
    for (int i = 0; i < ui->catalog.track_count; ++i) {
        const mzt_cat_track *t = &ui->catalog.tracks[i];
        if (strcmp(t->path, path) == 0) {
            cat_copy(out->title, sizeof(out->title), t->title);
            format_artist_album(t->artist, t->album, out->subtitle, sizeof(out->subtitle));
            format_pl_duration(t->duration_sec, out->duration, sizeof(out->duration));
            cat_copy(out->art_path, sizeof(out->art_path), t->path);
            cat_copy(out->art_key, sizeof(out->art_key), t->artwork_key);
            return out->title[0] != '\0';
        }
    }
    return false;
}

static void resolve_add_pl_target(const mzt_ui *ui, const mzt_ipc_state *ipc, add_pl_target_info *out) {
    *out = (add_pl_target_info){0};
    if (ui == NULL) {
        return;
    }
    if (ui->album_add.count > 0U && ui->album_add.albums != NULL) {
        out->present = true;
        const mzt_cat_album *first = NULL;
        for (int i = 0; i < ui->catalog.album_count; ++i) {
            const mzt_cat_album *a = &ui->catalog.albums[i];
            const char *art = a->empty_album_artist ? "" : a->artist;
            if (strcmp(a->selection_key, ui->album_add.albums[0].key) == 0 &&
                strcmp(art, ui->album_add.albums[0].artist) == 0) {
                first = a;
                break;
            }
        }
        const char *name = (first != NULL && first->album[0] != '\0') ? first->album : ui->album_add.albums[0].key;
        if (first != NULL) {
            cat_copy(out->art_path, sizeof(out->art_path), first->sample_path);
            cat_copy(out->art_key, sizeof(out->art_key), first->artwork_token);
        }
        if (ui->album_add.count == 1U) {
            cat_copy(out->title, sizeof(out->title), name);
            if (first != NULL && first->track_count > 0 && ui->album_add.albums[0].artist[0] != '\0') {
                snprintf(out->subtitle, sizeof(out->subtitle), "%s \xC2\xB7 %d %s",
                         ui->album_add.albums[0].artist, first->track_count,
                         first->track_count == 1 ? "song" : "songs");
            } else if (ui->album_add.albums[0].artist[0] != '\0') {
                cat_copy(out->subtitle, sizeof(out->subtitle), ui->album_add.albums[0].artist);
            } else if (first != NULL && first->track_count > 0) {
                snprintf(out->subtitle, sizeof(out->subtitle), "%d %s",
                         first->track_count, first->track_count == 1 ? "song" : "songs");
            }
        } else {
            snprintf(out->title, sizeof(out->title), "%zu albums selected", ui->album_add.count);
            snprintf(out->subtitle, sizeof(out->subtitle), "%s, +%zu more",
                     name[0] != '\0' ? name : "Selected album", ui->album_add.count - 1U);
        }
        return;
    }

    const char *p0 = (ui->modal_add_pl_path_count > 0 && ui->modal_add_pl_paths != NULL)
        ? ui->modal_add_pl_paths[0] : ui->modal_add_pl_path;
    if (p0 == NULL || p0[0] == '\0') {
        return;
    }
    out->present = true;
    bool found = lookup_track_target(ui, ipc, p0, out);
    if (!found && ui->modal_add_pl_item_count > 0 && ui->modal_add_pl_items != NULL) {
        const mzt_playlist_add_item *it0 = &ui->modal_add_pl_items[0];
        if (it0->title[0] != '\0') {
            cat_copy(out->title, sizeof(out->title), it0->title);
            format_artist_album(it0->artist, it0->album, out->subtitle, sizeof(out->subtitle));
            format_pl_duration(it0->duration_sec, out->duration, sizeof(out->duration));
            cat_copy(out->art_path, sizeof(out->art_path), it0->path);
            found = true;
        }
    }
    if (!found) {
        const char *slash = strrchr(p0, '/');
        const char *base = (slash != NULL && slash[1] != '\0') ? slash + 1 : p0;
        cat_copy(out->title, sizeof(out->title),
                 ui->modal_add_pl_title[0] != '\0' ? ui->modal_add_pl_title : base);
        cat_copy(out->art_path, sizeof(out->art_path), p0);
    }
    if (ui->modal_add_pl_path_count > 1) {
        char first_title[192];
        cat_copy(first_title, sizeof(first_title), out->title);
        snprintf(out->title, sizeof(out->title), "%d songs selected", ui->modal_add_pl_path_count);
        snprintf(out->subtitle, sizeof(out->subtitle), "%s and %d more",
                 first_title[0] != '\0' ? first_title : "Selected song",
                 ui->modal_add_pl_path_count - 1);
        out->duration[0] = '\0';
    }
}

static void emit_modal_close_x(mzt_ui *ui, const gishur_box *btn, mzt_popup_rect *out_rect) {
    const mzt_theme *th = ui->theme;
    bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, btn);
    if (out_rect != NULL) {
        *out_rect = (mzt_popup_rect){btn->x, btn->y, btn->width, btn->height, true};
    }
    float radius = btn->height * 0.5f;
    mzt_emit_fill(ui, ID_ROOT, btn, radius, hov ? th->btn_hover : th->btn_normal, 0U);
    float icon_sz = 11.0f;
    mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_CLOSE_X,
                        btn->x + floorf((btn->width - icon_sz) * 0.5f),
                        btn->y + floorf((btn->height - icon_sz) * 0.5f),
                        icon_sz, icon_sz, 0.0f, th->text_secondary, 0U);
}

static void emit_add_pl_songbar(mzt_ui *ui, const mzt_ipc_state *ipc, const gishur_box *bar,
                                const add_pl_target_info *info) {
    const mzt_theme *th = ui->theme;
    gishur_box cover = {bar->x, bar->y, 44.0f, 44.0f, gishur_attach_idx_invalid(), 0U};
    (void)emit_cover_art_live_ex(ui, ipc, ID_ROOT, &cover,
                                 info->art_path[0] != '\0' ? info->art_path : NULL,
                                 info->art_key[0] != '\0' ? info->art_key : NULL,
                                 info->art_png[0] != '\0' ? info->art_png : NULL,
                                 info->art_key[0] != '\0' ? info->art_key : info->art_path,
                                 true, 5.0f, false, 0U, NULL, NULL, NULL);
    float dur_w = info->duration[0] != '\0' ? 48.0f : 0.0f;
    float tx = cover.x + cover.width + 12.0f;
    float tw = fmaxf(40.0f, bar->width - (cover.width + 12.0f) - dur_w);
    bool has_sub = info->subtitle[0] != '\0';
    gishur_box tbox = {tx, has_sub ? (bar->y + 4.0f) : (bar->y + 12.0f), tw, 20.0f,
                       gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_ROOT, &tbox, mzt_arena_ellipsize(ui, info->title, tw, STYLE_BODY_BOLD),
                  STYLE_BODY_BOLD, th->text_primary, false, false, 0U);
    if (has_sub) {
        gishur_box sbox = {tx, bar->y + 24.0f, tw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &sbox, mzt_arena_ellipsize(ui, info->subtitle, tw, STYLE_SMALL),
                      STYLE_SMALL, th->text_secondary, false, false, 0U);
    }
    if (dur_w > 0.0f) {
        gishur_box dbox = {bar->x + bar->width - dur_w, bar->y + 12.0f, dur_w, 20.0f,
                           gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &dbox, info->duration, STYLE_SMALL, th->text_secondary, false, true, 0U);
    }
}

static void emit_add_pl_badge(mzt_ui *ui, const gishur_box *tile, const char *name, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    static const uint32_t LIGHT_BG[4] = {
        MZT_RGBA(224, 236, 250, 255),
        MZT_RGBA(225, 242, 236, 255),
        MZT_RGBA(250, 236, 224, 255),
        MZT_RGBA(238, 230, 248, 255),
    };
    static const uint32_t LIGHT_FG[4] = {
        MZT_RGBA(32, 96, 178, 255),
        MZT_RGBA(26, 114, 86, 255),
        MZT_RGBA(168, 92, 24, 255),
        MZT_RGBA(112, 68, 164, 255),
    };
    static const uint32_t DARK_BG[4] = {
        MZT_RGBA(38, 56, 80, 255),
        MZT_RGBA(34, 62, 54, 255),
        MZT_RGBA(68, 52, 36, 255),
        MZT_RGBA(56, 44, 74, 255),
    };
    static const uint32_t DARK_FG[4] = {
        MZT_RGBA(150, 198, 252, 255),
        MZT_RGBA(136, 218, 186, 255),
        MZT_RGBA(244, 186, 126, 255),
        MZT_RGBA(198, 168, 244, 255),
    };
    uint32_t hash = 2166136261U;
    if (name != NULL) {
        for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; ++p) {
            hash = (hash ^ (uint32_t)*p) * 16777619U;
        }
    }
    uint32_t idx = hash & 3U;
    uint32_t bg = th->is_dark ? DARK_BG[idx] : LIGHT_BG[idx];
    uint32_t fg = th->is_dark ? DARK_FG[idx] : LIGHT_FG[idx];
    mzt_emit_fill(ui, ID_ROOT, tile, 5.0f, bg, clip);
    mzt_emit_border(ui, ID_ROOT, tile, 5.0f, 1.0f,
                    th->is_dark ? MZT_RGBA(255, 255, 255, 18) : MZT_RGBA(0, 0, 0, 18), clip);
    float isz = 16.0f;
    mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_NAV_PLAYLISTS,
                        tile->x + floorf((tile->width - isz) * 0.5f),
                        tile->y + floorf((tile->height - isz) * 0.5f),
                        isz, isz, 0.0f, fg, clip);
}

static void emit_add_pl_accent_link(mzt_ui *ui, const gishur_box *btn, const char *label,
                                    bool with_back_chevron) {
    const mzt_theme *th = ui->theme;
    bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, btn);
    uint32_t ink = th->is_dark ? MZT_RGBA(158, 201, 255, 255) : MZT_RGBA(23, 92, 177, 255);
    uint32_t hov_bg = th->is_dark ? MZT_RGBA(41, 62, 85, 255) : MZT_RGBA(234, 242, 252, 255);
    if (hov) {
        mzt_emit_fill(ui, ID_ROOT, btn, 7.0f, hov_bg, 0U);
    }
    float tx = btn->x + 8.0f;
    if (with_back_chevron) {
        mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_CHEVRON_LEFT,
                            btn->x + 6.0f, btn->y + floorf((btn->height - 12.0f) * 0.5f),
                            12.0f, 12.0f, 0.0f, ink, 0U);
        tx = btn->x + 21.0f;
    }
    gishur_box tb = {tx, btn->y, fmaxf(12.0f, btn->x + btn->width - tx - 6.0f), btn->height,
                     gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_ROOT, &tb, label, STYLE_SMALL_BOLD, ink, false, false, 0U);
}

static void emit_add_pl_rows(mzt_ui *ui, const mzt_ipc_state *ipc, const gishur_box *list_b,
                             bool use_ipc_pl, int total, int vis_count, int sel_idx,
                             double max_sc, uint16_t lclip) {
    const mzt_theme *th = ui->theme;
    float row_pitch = (float)MZT_ADD_PL_ROW_PITCH;
    if (vis_count == 0) {
        const char *empty_msg = (ui->album_add.count > 0U && !use_ipc_pl)
            ? "Loading playlists..."
            : (total > 0 ? "No playlist found. Create one below." : "No playlists yet. Create one below.");
        mzt_emit_text(ui, ID_ROOT, list_b, empty_msg, STYLE_SMALL, th->text_secondary, true, false, lclip);
        return;
    }
    uint32_t pick_bg = th->is_dark ? MZT_RGBA(41, 62, 85, 255) : MZT_RGBA(234, 242, 252, 255);
    int first = (int)floor(ui->add_pl_scroll_y / (double)row_pitch);
    if (first < 0) {
        first = 0;
    }
    float sb_res = max_sc > 0.5 ? 10.0f : 0.0f;
    for (int vi = first; vi < vis_count; ++vi) {
        float ry = list_b->y + (float)((double)vi * (double)row_pitch - ui->add_pl_scroll_y);
        if (ry >= list_b->y + list_b->height) {
            break;
        }
        int idx = mzt_add_pl_visible_at(ui, ipc, vi);
        if (idx < 0) {
            continue;
        }
        const char *pname = mzt_add_pl_item_name(ipc, use_ipc_pl, idx);
        if (pname == NULL || pname[0] == '\0') {
            pname = "Untitled playlist";
        }
        int cnt = mzt_add_pl_item_track_count(ipc, use_ipc_pl, idx);
        bool selected = (idx == sel_idx);
        gishur_box rb = {list_b->x, ry, list_b->width - sb_res, row_pitch, gishur_attach_idx_invalid(), 0U};
        bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, list_b) &&
                   mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
        if (selected) {
            mzt_emit_fill(ui, ID_ROOT, &rb, 0.0f, pick_bg, lclip);
        } else if (hov) {
            mzt_emit_fill(ui, ID_ROOT, &rb, 0.0f, th->row_hover, lclip);
        }
        if (vi > 0) {
            mzt_emit_fill_xywh(ui, ID_ROOT, list_b->x, ry, list_b->width, 1.0f, 0.0f,
                               th->hairline_dark, lclip);
        }
        gishur_box badge = {rb.x + 10.0f, ry + floorf((row_pitch - 32.0f) * 0.5f), 32.0f, 32.0f,
                            gishur_attach_idx_invalid(), 0U};
        emit_add_pl_badge(ui, &badge, pname, lclip);

        float right_x = rb.x + rb.width - 12.0f;
        gishur_box tick = {right_x - 16.0f, ry + floorf((row_pitch - 16.0f) * 0.5f), 16.0f, 16.0f,
                           gishur_attach_idx_invalid(), 0U};
        if (selected) {
            mzt_emit_fill(ui, ID_ROOT, &tick, 8.0f, th->accent, lclip);
            mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_CHECK, tick.x + 3.0f, tick.y + 3.0f,
                                10.0f, 10.0f, 0.0f, th->text_on_accent, lclip);
        } else {
            mzt_emit_border(ui, ID_ROOT, &tick, 8.0f, 1.0f, th->btn_border, lclip);
        }

        float count_w = 66.0f;
        gishur_box cb = {tick.x - 10.0f - count_w, ry, count_w, row_pitch, gishur_attach_idx_invalid(), 0U};
        const char *cnt_s = mzt_arena_printf(ui, "%d %s", cnt, cnt == 1 ? "song" : "songs");
        mzt_emit_text(ui, ID_ROOT, &cb, cnt_s, STYLE_CAPTION,
                      selected ? th->text_on_sel_secondary : th->text_secondary, false, true, lclip);

        float name_x = badge.x + badge.width + 10.0f;
        float name_w = fmaxf(40.0f, cb.x - 8.0f - name_x);
        uint32_t style = selected ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM;
        char obs_origin[128] = "";
        bool is_obs = use_ipc_pl && mzt_add_pl_is_observed(ui, ipc, idx, NULL, obs_origin, sizeof(obs_origin));
        bool dup = mzt_add_pl_has_duplicate_name(ipc, use_ipc_pl, idx);
        if (is_obs) {
            gishur_box nb = {name_x, ry + 6.0f, name_w, 18.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box sb = {name_x, ry + 24.0f, name_w, 16.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ROOT, &nb, mzt_arena_ellipsize(ui, pname, name_w, style),
                          style, th->text_primary, false, false, lclip);
            const char *origin = obs_origin[0] != '\0' ? obs_origin : "Saved playlist (draft)";
            mzt_emit_text(ui, ID_ROOT, &sb, mzt_arena_ellipsize(ui, origin, name_w, STYLE_CAPTION),
                          STYLE_CAPTION, selected ? th->text_on_sel_secondary : th->text_secondary, false, false, lclip);
        } else if (dup && use_ipc_pl && ipc != NULL && (size_t)idx < ipc->playlist_count) {
            gishur_box nb = {name_x, ry + 6.0f, name_w, 18.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box sb = {name_x, ry + 24.0f, name_w, 16.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ROOT, &nb, mzt_arena_ellipsize(ui, pname, name_w, style),
                          style, th->text_primary, false, false, lclip);
            const char *origin = ipc->playlists[idx].is_core ? "Synced playlist" : "Local playlist";
            mzt_emit_text(ui, ID_ROOT, &sb, origin, STYLE_CAPTION,
                          selected ? th->text_on_sel_secondary : th->text_secondary, false, false, lclip);
        } else {
            gishur_box nb = {name_x, ry, name_w, row_pitch, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ROOT, &nb, mzt_arena_ellipsize(ui, pname, name_w, style),
                          style, th->text_primary, false, false, lclip);
        }
    }
    mzt_emit_overlay_scrollbar_ex(ui, &ui->add_pl_sb, list_b, ui->add_pl_scroll_y,
                                  max_sc, (double)list_b->height, ID_ROOT, lclip, true);
}

static void emit_add_pl_modal(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh) {
    const mzt_theme *th = ui->theme;
    bool use_ipc_pl = mzt_add_pl_use_live(ui, ipc);
    if (ui->album_add.count > 0U && use_ipc_pl && !ui->album_add.list_revision) {
        ui->album_add.list_revision = ipc->playlist_list_revision;
    }
    int total = mzt_add_pl_total_count(ui, ipc, &use_ipc_pl);
    int vis_count = mzt_add_pl_visible_count(ui, ipc, NULL);
    int sel_idx = mzt_add_pl_resolve_selected(ui, ipc);
    add_pl_target_info target = {0};
    resolve_add_pl_target(ui, ipc, &target);

    float row_pitch = (float)MZT_ADD_PL_ROW_PITCH;
    float songbar_h = target.present ? 56.0f : 4.0f;
    float fixed_h = 50.0f + songbar_h + 44.0f + 16.0f + 54.0f;
    float want_list_h = vis_count == 0 ? 104.0f : fminf(230.0f, fmaxf(184.0f, (float)vis_count * row_pitch));
    float mw = fminf(435.0f, fmaxf(320.0f, vw - 36.0f));
    float mh = fminf(fixed_h + want_list_h, fmaxf(240.0f, vh - 40.0f));
    float list_h = fmaxf(60.0f, mh - fixed_h);
    float mx = floorf((vw - mw) * 0.5f);
    float my = floorf((vh - mh) * 0.5f);
    gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
    ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

    mzt_emit_shadow(ui, ID_ROOT, &mb, 12.0f, 22.0f, 6.0f, th->shadow_soft, 0U);
    mzt_emit_fill(ui, ID_ROOT, &mb, 12.0f, th->popup_bg, 0U);

    const char *hdr_txt = ui->album_add.count > 0U
        ? mzt_arena_printf(ui, "Add %zu album%s to playlist",
                           ui->album_add.count, ui->album_add.count == 1U ? "" : "s")
        : (ui->modal_add_pl_path_count > 1)
        ? mzt_arena_printf(ui, "Add %d songs to playlist", ui->modal_add_pl_path_count)
        : "Add to playlist";
    gishur_box hdr = {mx + 20.0f, my + 14.0f, mw - 64.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_ROOT, &hdr, hdr_txt, STYLE_TITLE, th->text_primary, false, false, 0U);

    gishur_box close_x = {mx + mw - 41.0f, my + 13.0f, 25.0f, 25.0f, gishur_attach_idx_invalid(), 0U};
    emit_modal_close_x(ui, &close_x, &ui->popup_add_pl_close_x_rect);

    float y = my + 50.0f;
    if (target.present) {
        gishur_box sbar = {mx + 20.0f, y, mw - 40.0f, 44.0f, gishur_attach_idx_invalid(), 0U};
        emit_add_pl_songbar(ui, ipc, &sbar, &target);
        y += 56.0f;
    } else {
        y += 4.0f;
    }

    bool has_query = ui->add_pl_search_input.len > 0U;
    gishur_box search_b = {mx + 20.0f, y, mw - 40.0f, 33.0f, gishur_attach_idx_invalid(), 0U};
    ui->popup_add_pl_search_rect = (mzt_popup_rect){search_b.x, search_b.y, search_b.width, search_b.height, true};
    mzt_emit_text_input(ui, ID_ROOT, &search_b, &ui->add_pl_search_input, "Find a playlist",
                        STYLE_SMALL, 28.0f, has_query ? 26.0f : 10.0f, 7.0f, 0U,
                        &ui->last_add_pl_search_text_box);
    mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_NAV_SEARCH, search_b.x + 9.0f,
                        search_b.y + 9.0f, 14.0f, 14.0f, 0.0f, th->text_secondary, 0U);
    if (has_query) {
        gishur_box clr = {search_b.x + search_b.width - 24.0f, search_b.y + 6.0f, 20.0f, 21.0f,
                          gishur_attach_idx_invalid(), 0U};
        ui->popup_add_pl_search_clear_rect = (mzt_popup_rect){clr.x, clr.y, clr.width, clr.height, true};
        if (mzt_point_in_box(ui->mouse_x, ui->mouse_y, &clr)) {
            mzt_emit_fill(ui, ID_ROOT, &clr, 10.0f, th->row_hover, 0U);
        }
        mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_CLEAR_X, clr.x + 4.5f, clr.y + 5.0f,
                            11.0f, 11.0f, 0.0f, th->text_secondary, 0U);
    }
    y += 44.0f;

    gishur_box list_b = {mx + 20.0f, y, mw - 40.0f, list_h, gishur_attach_idx_invalid(), 0U};
    ui->popup_add_pl_list_rect = (mzt_popup_rect){list_b.x, list_b.y, list_b.width, list_b.height, true};
    mzt_emit_fill(ui, ID_ROOT, &list_b, 9.0f, th->surface_content, 0U);

    double max_sc = fmax(0.0, (double)vis_count * (double)row_pitch - (double)list_h);
    ui->add_pl_max_scroll = max_sc;
    if (ui->add_pl_scroll_y < 0.0) {
        ui->add_pl_scroll_y = 0.0;
    }
    if (ui->add_pl_scroll_y > max_sc) {
        ui->add_pl_scroll_y = max_sc;
    }

    uint16_t lclip = mzt_push_clip(ui, &list_b);
    emit_add_pl_rows(ui, ipc, &list_b, use_ipc_pl, total, vis_count, sel_idx, max_sc, lclip);
    mzt_emit_border(ui, ID_ROOT, &list_b, 9.0f, 1.0f, th->border_subtle, 0U);

    float fy = my + mh - 54.0f;
    gishur_box ftr = {mx + 1.0f, fy, mw - 2.0f, 53.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_ROOT, &ftr, 11.0f, th->window_base, 0U);
    mzt_emit_fill_xywh(ui, ID_ROOT, mx + 1.0f, fy, mw - 2.0f, 12.0f, 0.0f, th->window_base, 0U);
    mzt_emit_fill_xywh(ui, ID_ROOT, mx, fy, mw, 1.0f, 0.0f, th->hairline_dark, 0U);

    float by = fy + 11.0f;
    if (mzt_add_pl_can_create_new(ui, ipc)) {
        gishur_box newb = {mx + 14.0f, by, 116.0f, 32.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_add_pl_new_rect = (mzt_popup_rect){newb.x, newb.y, newb.width, newb.height, true};
        emit_add_pl_accent_link(ui, &newb, "+ New playlist", false);
    }

    bool can_add = sel_idx >= 0 && (ui->album_add.count == 0U || use_ipc_pl);
    gishur_box addb = {mx + mw - 20.0f - 86.0f, by, 86.0f, 32.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box canb = {addb.x - 10.0f - 76.0f, by, 76.0f, 32.0f, gishur_attach_idx_invalid(), 0U};
    ui->popup_add_pl_confirm_rect = (mzt_popup_rect){addb.x, addb.y, addb.width, addb.height, true};
    ui->popup_modal_close_rect = (mzt_popup_rect){canb.x, canb.y, canb.width, canb.height, true};
    mzt_emit_kv_button(ui, ID_ROOT, &canb, "Cancel", false, false,
                       mzt_point_in_box(ui->mouse_x, ui->mouse_y, &canb), 0U);
    mzt_emit_kv_button_ex(ui, ID_ROOT, &addb, "Add", true, false, can_add,
                          can_add && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &addb), 0U);
    mzt_emit_border(ui, ID_ROOT, &mb, 12.0f, 1.0f, th->border_subtle, 0U);
}

static void emit_playlist_prompt_modal(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh) {
    const mzt_theme *th = ui->theme;
    bool is_create_add = ui->prompt_action == MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS;
    add_pl_target_info target = {0};
    if (is_create_add) {
        resolve_add_pl_target(ui, ipc, &target);
    }
    bool dup_warn = mzt_prompt_matches_existing_playlist(ui, ipc);
    const char *hint = NULL;
    if (dup_warn) {
        hint = "Another playlist already uses this name.";
    } else if (is_create_add && target.present) {
        if (ui->album_add.count > 0U) {
            hint = mzt_arena_printf(ui, "%zu album%s will be added to this playlist.",
                                    ui->album_add.count, ui->album_add.count == 1U ? "" : "s");
        } else if (ui->modal_add_pl_path_count > 1) {
            hint = mzt_arena_printf(ui, "%d songs will be added to this playlist.",
                                    ui->modal_add_pl_path_count);
        } else {
            hint = mzt_arena_printf(ui, "\"%s\" will be the first song.", target.title);
        }
    } else if (ui->prompt_action == MZT_PROMPT_SAVE_QUEUE_AS) {
        hint = "Saves the current queue order as a reusable snapshot.";
    } else if (ui->prompt_action == MZT_PROMPT_FORK_QUEUE) {
        hint = "Creates a new playlist from the current queue.";
    }

    float mw = fminf(435.0f, fmaxf(320.0f, vw - 32.0f));
    float songbar_h = (is_create_add && target.present) ? 58.0f : 4.0f;
    float hint_h = hint != NULL ? 22.0f : 6.0f;
    float mh = 50.0f + songbar_h + 22.0f + 36.0f + hint_h + 16.0f + 54.0f;
    if (mh > vh - 36.0f) {
        mh = fmaxf(196.0f, vh - 36.0f);
    }
    float mx = floorf((vw - mw) * 0.5f);
    float my = floorf((vh - mh) * 0.5f);
    gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
    ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

    mzt_emit_shadow(ui, ID_ROOT, &mb, 12.0f, 22.0f, 6.0f, th->shadow_soft, 0U);
    mzt_emit_fill(ui, ID_ROOT, &mb, 12.0f, th->popup_bg, 0U);

    gishur_box hdr = {mx + 20.0f, my + 14.0f, mw - 64.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_ROOT, &hdr,
                  ui->prompt_title[0] != '\0' ? ui->prompt_title : "Playlist name",
                  STYLE_TITLE, th->text_primary, false, false, 0U);

    gishur_box close_x = {mx + mw - 41.0f, my + 13.0f, 25.0f, 25.0f, gishur_attach_idx_invalid(), 0U};
    emit_modal_close_x(ui, &close_x, &ui->popup_prompt_close_x_rect);

    float y = my + 50.0f;
    if (is_create_add && target.present) {
        gishur_box sbar = {mx + 20.0f, y, mw - 40.0f, 44.0f, gishur_attach_idx_invalid(), 0U};
        emit_add_pl_songbar(ui, ipc, &sbar, &target);
        y += 58.0f;
    } else {
        y += 4.0f;
    }

    gishur_box lbl = {mx + 20.0f, y, mw - 40.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_ROOT, &lbl,
                  ui->prompt_label[0] != '\0' ? ui->prompt_label : "Playlist name",
                  STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
    y += 22.0f;

    gishur_box inp = {mx + 20.0f, y, mw - 40.0f, 34.0f, gishur_attach_idx_invalid(), 0U};
    ui->popup_prompt_input_rect = (mzt_popup_rect){inp.x, inp.y, inp.width, inp.height, true};
    mzt_emit_text_input(ui, ID_ROOT, &inp, &ui->modal_text_input,
                        ui->prompt_placeholder[0] != '\0' ? ui->prompt_placeholder : "Playlist name",
                        STYLE_SMALL, 30.0f, 10.0f, 7.0f, 0U, &ui->last_prompt_text_box);
    mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_NAV_PLAYLISTS, inp.x + 9.0f, inp.y + 10.0f,
                        14.0f, 14.0f, 0.0f, th->text_secondary, 0U);
    y += 40.0f;

    if (hint != NULL) {
        gishur_box hb = {mx + 20.0f, y, mw - 40.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &hb, mzt_arena_ellipsize(ui, hint, hb.width, STYLE_CAPTION),
                      STYLE_CAPTION, dup_warn ? th->status_warn : th->text_secondary, false, false, 0U);
    }

    float fy = my + mh - 54.0f;
    gishur_box ftr = {mx + 1.0f, fy, mw - 2.0f, 53.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_ROOT, &ftr, 11.0f, th->window_base, 0U);
    mzt_emit_fill_xywh(ui, ID_ROOT, mx + 1.0f, fy, mw - 2.0f, 12.0f, 0.0f, th->window_base, 0U);
    mzt_emit_fill_xywh(ui, ID_ROOT, mx, fy, mw, 1.0f, 0.0f, th->hairline_dark, 0U);

    float by = fy + 11.0f;
    if (is_create_add) {
        gishur_box back = {mx + 14.0f, by, 134.0f, 32.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_prompt_back_rect = (mzt_popup_rect){back.x, back.y, back.width, back.height, true};
        emit_add_pl_accent_link(ui, &back, "Existing playlists", true);
    }

    const char *ok_lbl = ui->prompt_ok_label[0] != '\0' ? ui->prompt_ok_label : "OK";
    float ok_w = fmaxf(86.0f, mzt_measure_text_w(ui, ok_lbl, STYLE_SMALL_BOLD) + 28.0f);
    bool ok_enabled = mzt_prompt_has_trimmed_text(ui);
    gishur_box okb = {mx + mw - 20.0f - ok_w, by, ok_w, 32.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box cnb = {okb.x - 10.0f - 76.0f, by, 76.0f, 32.0f, gishur_attach_idx_invalid(), 0U};
    ui->popup_prompt_ok_rect = (mzt_popup_rect){okb.x, okb.y, okb.width, okb.height, true};
    ui->popup_prompt_cancel_rect = (mzt_popup_rect){cnb.x, cnb.y, cnb.width, cnb.height, true};
    ui->popup_modal_close_rect = ui->popup_prompt_cancel_rect;
    mzt_emit_kv_button(ui, ID_ROOT, &cnb, "Cancel", false, false,
                       mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cnb), 0U);
    mzt_emit_kv_button_ex(ui, ID_ROOT, &okb, ok_lbl, true, false, ok_enabled,
                          ok_enabled && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &okb), 0U);
    mzt_emit_border(ui, ID_ROOT, &mb, 12.0f, 1.0f, th->border_subtle, 0U);
}

static void emit_tray_prompt(mzt_ui *ui, float vw, float vh) {
    const mzt_theme *th = ui->theme;
    float width = fminf(472, vw - 24);
    float x = floorf((vw - width) / 2);
    float y = floorf((vh - 184) / 2);
    gishur_box card = {.x = x, .y = y, .width = width, .height = 184};
    ui->tray_card = (mzt_popup_rect){x, y, width, card.height, true};
    mzt_emit_fill_xywh(ui, ID_ROOT, 0, 0, vw, vh, 0, MZT_RGBA(0, 0, 0, 72), 0U);
    mzt_emit_shadow(ui, ID_ROOT, &card, 12, 20, 6, th->shadow_soft, 0U);
    mzt_emit_fill(ui, ID_ROOT, &card, 12, th->popup_bg, 0U);
    mzt_emit_border(ui, ID_ROOT, &card, 12, 1, th->border_subtle, 0U);
    gishur_box line = {.x = x + 20, .y = y + 18, .width = width - 40, .height = 24};
    mzt_emit_text(ui, ID_ROOT, &line, "Muzaiten keeps playing in the tray", STYLE_TITLE, th->text_primary, false, false, 0U);
    line.y += 36;
    mzt_emit_text(ui, ID_ROOT, &line, "Click the tray icon or launch Muzaiten again to return.",
                  STYLE_BODY, th->text_primary, false, false, 0U);
    line.y += 26;
    mzt_emit_text(ui, ID_ROOT, &line, "To stop playback, use Help > Quit or Quit in the tray menu.",
                  STYLE_BODY, th->text_primary, false, false, 0U);
    gishur_box hide = {.x = x + width - 108, .y = y + 134, .width = 88, .height = 32};
    gishur_box quit = hide;
    quit.x -= 96;
    ui->tray_hide = (mzt_popup_rect){hide.x, hide.y, hide.width, hide.height, true};
    ui->tray_quit = (mzt_popup_rect){quit.x, quit.y, quit.width, quit.height, true};
    mzt_emit_kv_button(ui, ID_ROOT, &quit, "Quit", ui->tray_quit_selected, false,
                       mzt_point_in_box(ui->mouse_x, ui->mouse_y, &quit), 0U);
    mzt_emit_kv_button(ui, ID_ROOT, &hide, "Hide", !ui->tray_quit_selected, false,
                       mzt_point_in_box(ui->mouse_x, ui->mouse_y, &hide), 0U);
}

static void emit_active_modal(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh) {
    ui->popup_modal_rect.visible = false;
    ui->popup_modal_scroll_rect.visible = false;
    ui->popup_modal_close_rect.visible = false;
    ui->popup_add_pl_list_rect.visible = false;
    ui->popup_add_pl_new_rect.visible = false;
    ui->popup_add_pl_search_rect.visible = false;
    ui->popup_add_pl_search_clear_rect.visible = false;
    ui->popup_add_pl_confirm_rect.visible = false;
    ui->popup_add_pl_close_x_rect.visible = false;
    ui->popup_diff_list_rect.visible = false;
    ui->popup_diff_btn_update_rect.visible = false;
    ui->popup_diff_btn_reset_rect.visible = false;
    ui->popup_diff_fork_rect.visible = false;
    ui->popup_diff_remote_rect.visible = false;
    ui->popup_prompt_input_rect.visible = false;
    ui->popup_prompt_ok_rect.visible = false;
    ui->popup_prompt_cancel_rect.visible = false;
    ui->popup_prompt_back_rect.visible = false;
    ui->popup_prompt_close_x_rect.visible = false;
    if (ui->active_modal == MZT_MODAL_NONE && !ui->diff_modal_open) return;
    mzt_modal_kind mk = (ui->active_modal != MZT_MODAL_NONE) ? ui->active_modal : MZT_MODAL_QUEUE_DIFF;

    const mzt_theme *th = ui->theme;
    gishur_box scrim = {0.0f, 0.0f, vw, vh, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_ROOT, &scrim, 0.0f, MZT_RGBA(0, 0, 0, 72), 0U);

    if (ui->active_modal == MZT_MODAL_CUSTOMIZE_TABS) {
        float mw = 390.0f, mh = fminf(340.0f, vh - 40.0f);
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

        mzt_emit_shadow(ui, ID_NAV_BAR, &mb, 8.0f, 20.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_NAV_BAR, &mb, 8.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_NAV_BAR, &mb, 8.0f, 1.0f, th->border_subtle, 0U);

        gishur_box hdr = {mx + 18.0f, my + 14.0f, mw - 36.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_NAV_BAR, &hdr, "Customize navigation tabs", STYLE_TITLE, th->text_primary, false, false, 0U);

        float ry;
        uint16_t lclip = modal_list_clip(ui, &mb, 48.0f, MZT_NAV_TAB_COUNT, &ry);
        for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
            mzt_view tv = ui->layout.tab_order[i];
            if ((int)tv < 0 || (int)tv >= MZT_NAV_TAB_COUNT) continue;
            gishur_box row = {mx + 16.0f, ry, mw - 32.0f, 32.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, ID_NAV_BAR, &row, 4.0f, (i % 2 == 1) ? th->row_alt : th->surface_content, lclip);
            gishur_box chk = {row.x + 8.0f, row.y + 4.0f, 200.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_adwaita_checkbox_row(ui, ID_NAV_BAR, &chk, mzt_view_label(tv),
                                          ui->layout.tab_visible[(int)tv],
                                          mzt_point_in_box(ui->mouse_x, ui->mouse_y, &chk), lclip);
            gishur_box upb = {row.x + row.width - 72.0f, row.y + 4.0f, 32.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box dnb = {row.x + row.width - 36.0f, row.y + 4.0f, 32.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_kv_button(ui, ID_NAV_BAR, &upb, "Up", false, false,
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &upb), lclip);
            mzt_emit_kv_button(ui, ID_NAV_BAR, &dnb, "Dn", false, false,
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &dnb), lclip);
            ry += 34.0f;
        }

        gishur_box cbtn = {mx + mw - 86.0f, my + mh - 40.0f, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_close_rect = (mzt_popup_rect){cbtn.x, cbtn.y, cbtn.width, cbtn.height, true};
        mzt_emit_kv_button(ui, ID_NAV_BAR, &cbtn, "Close", true, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn), 0U);
    } else if (ui->active_modal == MZT_MODAL_SKIN_PICKER) {
        char (*skins)[64] = ui->visible_skins;
        size_t sn = mzt_ui_list_skins(ui, skins, 32U);
        ui->visible_skin_count = (int)sn;
        int rows_vis = (int)(sn < 10U ? sn : 10U);
        if (rows_vis < 1) rows_vis = 1;
        float mw = 360.0f;
        float mh = 128.0f + (float)rows_vis * 34.0f;
        if (mh > vh - 40.0f) mh = vh - 40.0f;
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

        mzt_emit_shadow(ui, ID_MENU_STRIP, &mb, 8.0f, 20.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_MENU_STRIP, &mb, 8.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_MENU_STRIP, &mb, 8.0f, 1.0f, th->border_subtle, 0U);

        gishur_box hdr = {mx + 18.0f, my + 14.0f, mw - 36.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_MENU_STRIP, &hdr, "Select Skin", STYLE_TITLE, th->text_primary, false, false, 0U);
        gishur_box sub = {mx + 18.0f, my + 36.0f, mw - 36.0f, 16.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_MENU_STRIP, &sub, "Skins load from <config>/skins/*.skin (colors, type, radii, motion)",
                      STYLE_CAPTION, th->text_secondary, false, false, 0U);

        const char *active_sk = ui->layout.skin_name[0] ? ui->layout.skin_name : "classic";
        float ry;
        uint16_t lclip = modal_list_clip(ui, &mb, 60.0f, (int)sn, &ry);
        for (int i = 0; i < (int)sn; ++i) {
            bool sel = (strcasecmp(active_sk, skins[i]) == 0);
            gishur_box row = {mx + 16.0f, ry, mw - 32.0f, 30.0f, gishur_attach_idx_invalid(), 0U};
            bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &row);
            mzt_emit_fill(ui, ID_MENU_STRIP, &row, 5.0f,
                          sel ? th->row_selected : (hov ? th->row_hover : th->surface_content), lclip);
            if (sel) mzt_emit_border(ui, ID_MENU_STRIP, &row, 5.0f, 1.0f, th->accent, lclip);
            const char *disp = (strcasecmp(skins[i], "classic") == 0) ? "Classic (built-in)" : skins[i];
            gishur_box lb = {row.x + 12.0f, row.y, row.width - 24.0f, row.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_MENU_STRIP, &lb, disp, sel ? STYLE_SMALL_BOLD : STYLE_SMALL,
                          th->text_primary, false, false, lclip);
            ry += 34.0f;
        }

        gishur_box cbtn = {mx + mw - 86.0f, my + mh - 40.0f, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_close_rect = (mzt_popup_rect){cbtn.x, cbtn.y, cbtn.width, cbtn.height, true};
        mzt_emit_kv_button(ui, ID_MENU_STRIP, &cbtn, "Close", true, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn), 0U);
    } else if (ui->active_modal == MZT_MODAL_EXT_CUSTOMIZE_TABS) {
        const mzt_ext_info *aext = mzt_pick_browsable_ext(ipc);
        static const struct { const char *id; const char *lbl; } demo_dests[7] = {
            {"home", "Home"}, {"mixes", "Mixes & Radio"}, {"explore", "Explore"},
            {"library", "Library"}, {"playlists", "Playlists"},
            {"liked", "Liked Songs"}, {"history", "History"},
        };
        const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : "demo";
        int ord[64];
        int n = mzt_ext_build_ordered_dests(ui, aext, ord, 64, true);
        int rows_vis = n < 10 ? n : 10;
        float mw = 400.0f;
        float mh = 112.0f + (float)(rows_vis > 0 ? rows_vis : 1) * 34.0f;
        if (mh > vh - 40.0f) mh = vh - 40.0f;
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

        mzt_emit_shadow(ui, ID_EXT_SUBHDR, &mb, 8.0f, 20.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_EXT_SUBHDR, &mb, 8.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_EXT_SUBHDR, &mb, 8.0f, 1.0f, th->border_subtle, 0U);

        gishur_box hdr = {mx + 18.0f, my + 14.0f, mw - 36.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_EXT_SUBHDR, &hdr, "Customize extension tabs", STYLE_TITLE,
                      th->text_primary, false, false, 0U);

        float ry;
        uint16_t lclip = modal_list_clip(ui, &mb, 48.0f, n, &ry);
        for (int i = 0; i < n; ++i) {
            int di = ord[i];
            const char *did = (aext != NULL && aext->destination_count > 0 && di < aext->destination_count)
                ? aext->destinations[di].id : demo_dests[di % 7].id;
            const char *dlbl = (aext != NULL && aext->destination_count > 0 && di < aext->destination_count)
                ? aext->destinations[di].label : demo_dests[di % 7].lbl;
            bool vis = !mzt_ext_dest_is_hidden(ui, eid, did);
            gishur_box row = {mx + 16.0f, ry, mw - 32.0f, 32.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, ID_EXT_SUBHDR, &row, 4.0f, (i % 2 == 1) ? th->row_alt : th->surface_content, lclip);
            gishur_box chk = {row.x + 8.0f, row.y + 4.0f, 220.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_adwaita_checkbox_row(ui, ID_EXT_SUBHDR, &chk, dlbl, vis,
                                          mzt_point_in_box(ui->mouse_x, ui->mouse_y, &chk), lclip);
            gishur_box upb = {row.x + row.width - 72.0f, row.y + 4.0f, 32.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box dnb = {row.x + row.width - 36.0f, row.y + 4.0f, 32.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_kv_button(ui, ID_EXT_SUBHDR, &upb, "Up", false, false,
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &upb), lclip);
            mzt_emit_kv_button(ui, ID_EXT_SUBHDR, &dnb, "Dn", false, false,
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &dnb), lclip);
            ry += 34.0f;
        }

        gishur_box rbtn = {mx + 16.0f, my + mh - 40.0f, 92.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_kv_button(ui, ID_EXT_SUBHDR, &rbtn, "Reset", false, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rbtn), 0U);
        gishur_box cbtn = {mx + mw - 86.0f, my + mh - 40.0f, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_close_rect = (mzt_popup_rect){cbtn.x, cbtn.y, cbtn.width, cbtn.height, true};
        mzt_emit_kv_button(ui, ID_EXT_SUBHDR, &cbtn, "Close", true, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn), 0U);
    } else if (ui->active_modal == MZT_MODAL_EXT_CUSTOMIZE_SHELVES) {
        const mzt_ext_info *aext = mzt_pick_browsable_ext(ipc);
        const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : "demo";
        const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest : "home";
        int n = ui->ext_disc_shelf_count;
        int rows_vis = n < 10 ? n : 10;
        float mw = 390.0f;
        float mh = 112.0f + (float)(rows_vis > 0 ? rows_vis : 1) * 34.0f;
        if (mh > vh - 40.0f) mh = vh - 40.0f;
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

        mzt_emit_shadow(ui, ID_EXT_SUBHDR, &mb, 8.0f, 20.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_EXT_SUBHDR, &mb, 8.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_EXT_SUBHDR, &mb, 8.0f, 1.0f, th->border_subtle, 0U);

        gishur_box hdr = {mx + 18.0f, my + 14.0f, mw - 36.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_EXT_SUBHDR, &hdr, "Customize page shelves", STYLE_TITLE,
                      th->text_primary, false, false, 0U);

        float ry;
        uint16_t lclip = modal_list_clip(ui, &mb, 48.0f, n, &ry);
        if (rows_vis == 0) {
            gishur_box eb = {mx + 18.0f, ry, mw - 36.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_EXT_SUBHDR, &eb, "No shelves discovered on this page.",
                          STYLE_SMALL, th->text_muted, false, false, lclip);
        }
        for (int i = 0; i < n; ++i) {
            bool vis = !mzt_ext_shelf_is_hidden(ui, eid, dst, ui->ext_disc_shelves[i].key);
            gishur_box row = {mx + 16.0f, ry, mw - 32.0f, 32.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, ID_EXT_SUBHDR, &row, 4.0f, (i % 2 == 1) ? th->row_alt : th->surface_content, lclip);
            gishur_box chk = {row.x + 8.0f, row.y + 4.0f, row.width - 16.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_adwaita_checkbox_row(ui, ID_EXT_SUBHDR, &chk, ui->ext_disc_shelves[i].title, vis,
                                          mzt_point_in_box(ui->mouse_x, ui->mouse_y, &chk), lclip);
            ry += 34.0f;
        }

        gishur_box sbtn = {mx + 16.0f, my + mh - 40.0f, 92.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_kv_button(ui, ID_EXT_SUBHDR, &sbtn, "Show all", false, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &sbtn), 0U);
        gishur_box cbtn = {mx + mw - 86.0f, my + mh - 40.0f, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_close_rect = (mzt_popup_rect){cbtn.x, cbtn.y, cbtn.width, cbtn.height, true};
        mzt_emit_kv_button(ui, ID_EXT_SUBHDR, &cbtn, "Close", true, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn), 0U);
    } else if (ui->active_modal == MZT_MODAL_ART_RES) {
        float mw = 390.0f, mh = 188.0f;
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

        mzt_emit_shadow(ui, ID_ROOT, &mb, 8.0f, 20.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_ROOT, &mb, 8.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_ROOT, &mb, 8.0f, 1.0f, th->border_subtle, 0U);

        gishur_box hdr = {mx + 18.0f, my + 14.0f, mw - 36.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &hdr, "Album art resolution", STYLE_TITLE, th->text_primary, false, false, 0U);

        gishur_box cur = {mx + 18.0f, my + 48.0f, mw - 36.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &cur,
                      mzt_arena_printf(ui, "Target decode size: %d px (range 128 to 4096, step 64)",
                                       ui->layout.album_art_resolution),
                      STYLE_BODY, th->text_secondary, false, false, 0U);

        gishur_box dec = {mx + 18.0f, my + 84.0f, 54.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box inc = {mx + 78.0f, my + 84.0f, 54.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_kv_button(ui, ID_ROOT, &dec, "-64", false, false, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &dec), 0U);
        mzt_emit_kv_button(ui, ID_ROOT, &inc, "+64", false, false, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &inc), 0U);

        static const int presets[4] = {256, 512, 1024, 2048};
        for (int i = 0; i < 4; ++i) {
            gishur_box pb = {mx + 146.0f + (float)i * 58.0f, my + 84.0f, 52.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_kv_button(ui, ID_ROOT, &pb, mzt_arena_printf(ui, "%d", presets[i]),
                               ui->layout.album_art_resolution == presets[i], false,
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &pb), 0U);
        }

        gishur_box cbtn = {mx + mw - 86.0f, my + mh - 40.0f, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_close_rect = (mzt_popup_rect){cbtn.x, cbtn.y, cbtn.width, cbtn.height, true};
        mzt_emit_kv_button(ui, ID_ROOT, &cbtn, "Close", true, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn), 0U);
    } else if (ui->active_modal == MZT_MODAL_ABOUT) {
        float mw = 430.0f, mh = 220.0f;
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

        mzt_emit_shadow(ui, ID_ROOT, &mb, 8.0f, 20.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_ROOT, &mb, 8.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_ROOT, &mb, 8.0f, 1.0f, th->border_subtle, 0U);

        gishur_box hdr = {mx + 18.0f, my + 16.0f, mw - 36.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &hdr, "About muzaiten (Umber client)", STYLE_TITLE, th->text_primary, false, false, 0U);

        const char *lines[4] = {
            "Pure C11 Umber + Gishur desktop client for muzaiten-runtime IPC v2.",
            "Layouts: 2-space declarative .layout DSL   |   Skins: Mahaf-style .skin",
            "Config files stay clean on disk; live drags persist under XDG_STATE_HOME.",
            "See Settings > Keybindings... for shortcuts in each view.",
        };
        for (int i = 0; i < 4; ++i) {
            gishur_box lb = {mx + 18.0f, my + 50.0f + (float)i * 26.0f, mw - 36.0f, 20.0f,
                             gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ROOT, &lb, lines[i], STYLE_SMALL,
                          i == 0 ? th->text_primary : th->text_secondary, false, false, 0U);
        }

        gishur_box cbtn = {mx + mw - 86.0f, my + mh - 40.0f, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_close_rect = (mzt_popup_rect){cbtn.x, cbtn.y, cbtn.width, cbtn.height, true};
        mzt_emit_kv_button(ui, ID_ROOT, &cbtn, "Close", true, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn), 0U);
    } else if (mk == MZT_MODAL_ADD_TO_PLAYLIST) {
        emit_add_pl_modal(ui, ipc, vw, vh);
    } else if (mk == MZT_MODAL_QUEUE_DIFF) {
        float mw = 640.0f;
        if (mw > vw - 36.0f) mw = vw - 36.0f;
        float mh = 420.0f;
        if (mh > vh - 40.0f) mh = vh - 40.0f;
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

        mzt_emit_shadow(ui, ID_ROOT, &mb, 8.0f, 20.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_ROOT, &mb, 8.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_ROOT, &mb, 8.0f, 1.0f, th->border_subtle, 0U);

        const char *pl_nm = (ipc != NULL && ipc->diff_playlist_name[0] != '\0')
            ? ipc->diff_playlist_name
            : ((ipc != NULL && ipc->queue_source_name[0] != '\0') ? ipc->queue_source_name : "Linked Playlist");
        gishur_box hdr = {mx + 18.0f, my + 14.0f, mw - 36.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &hdr, mzt_arena_printf(ui, "Review Queue Diff: %s", pl_nm),
                      STYLE_TITLE, th->text_primary, false, false, 0U);

        const char *sum_txt = (ipc != NULL && ipc->diff_loading) ? "Computing queue diff..."
                            : ((ipc != NULL && ipc->diff_summary[0] != '\0') ? ipc->diff_summary
                               : "No changes detected");
        gishur_box sumb = {mx + 18.0f, my + 40.0f, mw - 36.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &sumb, sum_txt, STYLE_SMALL, th->text_secondary, false, false, 0U);

        gishur_box include = {mx + 18.0f, my + 62.0f, 224.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_diff_include_rect = (mzt_popup_rect){include.x, include.y, include.width, include.height, true};
        mzt_emit_adwaita_checkbox_row(ui, ID_ROOT, &include, "Include temporary detours", ui->diff_include_ephemeral,
                                      mzt_point_in_box(ui->mouse_x, ui->mouse_y, &include), 0U);
        if (ipc != NULL && !ipc->diff_loading && ipc->diff_can_push_remote) {
            gishur_box push = {mx + mw - 160.0f, my + 60.0f, 142.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            ui->popup_diff_remote_rect = (mzt_popup_rect){push.x, push.y, push.width, push.height, true};
            mzt_emit_kv_button(ui, ID_ROOT, &push, "Review upstream...", false, false,
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &push), 0U);
        }
        const bool can_fork = ipc != NULL && !ipc->diff_loading && ipc->diff_token[0] != '\0';
        const bool fork_inline = mw >= 630.0f; /* four buttons side by side */
        float list_h = mh - 148.0f - (can_fork && !fork_inline ? 34.0f : 0.0f);
        if (list_h < 80.0f) list_h = 80.0f;
        gishur_box list_b = {mx + 16.0f, my + 92.0f, mw - 32.0f, list_h, gishur_attach_idx_invalid(), 0U};
        ui->popup_diff_list_rect = (mzt_popup_rect){list_b.x, list_b.y, list_b.width, list_b.height, true};
        mzt_emit_fill(ui, ID_ROOT, &list_b, 4.0f, th->surface_content, 0U);
        mzt_emit_border(ui, ID_ROOT, &list_b, 4.0f, 1.0f, th->hairline_dark, 0U);

        uint16_t dclip = mzt_push_clip(ui, &list_b);
        size_t en_cnt = (ipc != NULL) ? ipc->diff_entry_count : 0U;
        float row_h_d = 26.0f;
        double max_sc = (double)en_cnt * (double)row_h_d - (double)list_h;
        if (max_sc < 0.0) max_sc = 0.0;
        ui->diff_modal_max_scroll = max_sc;
        if (ui->diff_modal_scroll_y < 0.0) ui->diff_modal_scroll_y = 0.0;
        if (ui->diff_modal_scroll_y > max_sc) ui->diff_modal_scroll_y = max_sc;

        if (ipc != NULL && ipc->diff_loading) {
            mzt_emit_text(ui, ID_ROOT, &list_b, "Loading differences...", STYLE_BODY, th->text_muted, true, false, dclip);
        } else if (en_cnt == 0U) {
            mzt_emit_text(ui, ID_ROOT, &list_b, "Queue matches linked playlist.", STYLE_BODY, th->text_muted, true, false, dclip);
        } else {
            size_t first = (size_t)floor(ui->diff_modal_scroll_y / (double)row_h_d);
            float sb_res = (max_sc > 0.5) ? 10.0f : 0.0f;
            for (size_t i = first; i < en_cnt; ++i) {
                float ry = list_b.y + (float)((double)i * (double)row_h_d - ui->diff_modal_scroll_y);
                if (ry >= list_b.y + list_b.height) break;
                const mzt_diff_entry *de = &ipc->diff_entries[i];
                gishur_box rb = {list_b.x + 2.0f, ry + 1.0f, list_b.width - 4.0f - sb_res, row_h_d - 2.0f,
                                 gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, ID_ROOT, &rb, 3.0f, (i % 2U == 1U) ? th->row_alt : th->surface_content, dclip);
                if (de->selectable) {
                    gishur_box check = {rb.x + 6.0f, rb.y, 22.0f, rb.height, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_adwaita_checkbox_row(ui, ID_ROOT, &check, "", de->selected,
                                                  mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb), dclip);
                }
                const char *sym = "~";
                uint32_t scol = th->accent;
                if (strcmp(de->kind, "added") == 0) { sym = "+"; scol = th->ok_green; }
                else if (strcmp(de->kind, "removed") == 0) { sym = "-"; scol = th->err_red; }
                gishur_box sb_tag = {rb.x + 28.0f, rb.y, 18.0f, rb.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_ROOT, &sb_tag, sym, STYLE_MONO_BOLD, scol, true, false, dclip);
                const char *line = (de->artist[0] != '\0')
                    ? mzt_arena_printf(ui, "%s - %s", de->artist, de->title)
                    : de->title;
                gishur_box tb = {rb.x + 50.0f, rb.y, rb.width - 118.0f, rb.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_ROOT, &tb, line, STYLE_SMALL, th->text_primary, false, false, dclip);
                const char *pos_s = "";
                if (de->old_index >= 0 && de->new_index >= 0) {
                    pos_s = mzt_arena_printf(ui, "#%d -> #%d", de->old_index + 1, de->new_index + 1);
                } else if (de->new_index >= 0) {
                    pos_s = mzt_arena_printf(ui, "+#%d", de->new_index + 1);
                } else if (de->old_index >= 0) {
                    pos_s = mzt_arena_printf(ui, "-#%d", de->old_index + 1);
                }
                gishur_box pb = {rb.x + rb.width - 66.0f, rb.y, 60.0f, rb.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_ROOT, &pb, pos_s, STYLE_CAPTION, th->text_muted, false, true, dclip);
            }
            mzt_emit_overlay_scrollbar_ex(ui, &ui->diff_modal_sb, &list_b, ui->diff_modal_scroll_y,
                                          max_sc, (double)list_h, ID_ROOT, dclip, true);
        }

        float by_btn = my + mh - 42.0f;
        const bool selected = ipc != NULL && ipc->diff_selected_count > 0U;
        const bool diff_actionable = ipc != NULL && !ipc->diff_loading && en_cnt > 0U;
        /* A review with a token lists what can be applied. Songs that stay are listed too. */
        bool can_update = diff_actionable && ipc->diff_token[0] == '\0';
        for (size_t i = 0U; diff_actionable && !can_update && i < en_cnt; ++i)
            can_update = ipc->diff_entries[i].selectable;
        gishur_box ubtn = {mx + 16.0f, by_btn, 182.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_diff_btn_update_rect = (mzt_popup_rect){ubtn.x, ubtn.y, ubtn.width, ubtn.height, can_update};
        mzt_emit_kv_button_ex(ui, ID_ROOT, &ubtn, selected ? "Apply selected changes" : "Update Playlist from Queue",
                              true, false, can_update,
                              can_update && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ubtn), 0U);

        gishur_box rbtn = {mx + 206.0f, by_btn, 166.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_diff_btn_reset_rect = (mzt_popup_rect){rbtn.x, rbtn.y, rbtn.width, rbtn.height, diff_actionable};
        mzt_emit_kv_button_ex(ui, ID_ROOT, &rbtn, selected ? "Revert selected changes" : "Reset Queue to Playlist",
                              false, false, diff_actionable,
                              diff_actionable && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rbtn), 0U);

        if (can_fork) {
            gishur_box fork = {mx + (fork_inline ? 380.0f : 16.0f), by_btn - (fork_inline ? 0.0f : 34.0f),
                               156.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            ui->popup_diff_fork_rect = (mzt_popup_rect){fork.x, fork.y, fork.width, fork.height, true};
            mzt_emit_kv_button(ui, ID_ROOT, &fork, "Fork as New Playlist...", false, false,
                               mzt_point_in_box(ui->mouse_x, ui->mouse_y, &fork), 0U);
        }

        gishur_box cbtn = {mx + mw - 86.0f, by_btn, 70.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_close_rect = (mzt_popup_rect){cbtn.x, cbtn.y, cbtn.width, cbtn.height, true};
        mzt_emit_kv_button(ui, ID_ROOT, &cbtn, "Close", false, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn), 0U);
    } else if (mk == MZT_MODAL_HISTORY_STATS) {
        float mw = 440.0f, mh = 220.0f;
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};

        mzt_emit_shadow(ui, ID_ROOT, &mb, 8.0f, 20.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_ROOT, &mb, 8.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_ROOT, &mb, 8.0f, 1.0f, th->border_subtle, 0U);

        gishur_box hdr = {mx + 18.0f, my + 16.0f, mw - 36.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &hdr, "Listening History Stats", STYLE_TITLE, th->text_primary, false, false, 0U);

        const char *st_line = (ipc != NULL && ipc->history_stats_summary[0] != '\0')
            ? ipc->history_stats_summary
            : mzt_arena_printf(ui, "%d listens loaded in current view",
                               ipc != NULL && ipc->history_loaded ? ipc->history_total_listens : ui->catalog.track_count);
        gishur_box l0 = {mx + 18.0f, my + 50.0f, mw - 36.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &l0, st_line, STYLE_BODY, th->text_primary, false, false, 0U);

        if (ipc != NULL && ipc->scrobbler_count > 0U) {
            float sy = my + 82.0f;
            for (size_t i = 0U; i < ipc->scrobbler_count && sy + 20.0f < my + mh - 48.0f; ++i) {
                const mzt_scrobbler_dest *sd = &ipc->scrobblers[i];
                gishur_box slb = {mx + 18.0f, sy, mw - 36.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_ROOT, &slb,
                              mzt_arena_printf(ui, "%s: %d sent, %d pending (%s)",
                                               sd->name, sd->sent, sd->pending, sd->enabled ? "enabled" : "disabled"),
                              STYLE_SMALL, th->text_secondary, false, false, 0U);
                sy += 22.0f;
            }
        }

        gishur_box cbtn = {mx + mw - 86.0f, my + mh - 40.0f, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_close_rect = (mzt_popup_rect){cbtn.x, cbtn.y, cbtn.width, cbtn.height, true};
        mzt_emit_kv_button(ui, ID_ROOT, &cbtn, "Close", true, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn), 0U);
    } else if (mk == MZT_MODAL_TEXT_PROMPT && mzt_prompt_is_playlist_action(ui->prompt_action)) {
        emit_playlist_prompt_modal(ui, ipc, vw, vh);
    } else if (mk == MZT_MODAL_TEXT_PROMPT) {
        emit_classic_text_prompt(ui, th, vw, vh);
    } else if (mk == MZT_MODAL_SCROBBLING) {
        float mw = 880.0f;
        float mh = 560.0f;
        if (mw > vw - 48.0f) mw = vw - 48.0f;
        if (mh > vh - 48.0f) mh = vh - 48.0f;
        if (mw < 420.0f) mw = vw > 420.0f ? 420.0f : vw;
        if (mh < 300.0f) mh = vh > 300.0f ? 300.0f : vh;
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        if (mzt_settings_hosted(ui)) {
            gishur_box panel = mzt_settings_frame(ui, vw, vh);
            mx = panel.x;
            my = panel.y;
            mw = panel.width;
            mh = panel.height;
        }
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};
        mzt_emit_shadow(ui, ID_ROOT, &mb, 8.0f, 22.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_ROOT, &mb, 8.0f, th->surface_content, 0U);
        mzt_emit_border(ui, ID_ROOT, &mb, 8.0f, 1.0f, th->border_subtle, 0U);
        uint16_t mclip = mzt_push_clip(ui, &mb);
        mzt_ui_emit_history_panel(ui, ipc, &mb, true, mclip);
    } else if (mk == MZT_MODAL_CONFIRM_FORGET) {
        float mw = 500.0f;
        if (mw > vw - 32.0f) mw = vw - 32.0f;
        float mh = 192.0f;
        float mx = floorf((vw - mw) * 0.5f);
        float my = floorf((vh - mh) * 0.5f);
        gishur_box mb = {mx, my, mw, mh, gishur_attach_idx_invalid(), 0U};
        ui->popup_modal_rect = (mzt_popup_rect){mx, my, mw, mh, true};
        mzt_emit_shadow(ui, ID_ROOT, &mb, 8.0f, 20.0f, 6.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_ROOT, &mb, 8.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_ROOT, &mb, 8.0f, 1.0f, th->border_subtle, 0U);

        gishur_box hdr = {mx + 18.0f, my + 16.0f, mw - 36.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &hdr, "Forget Listening Behavior", STYLE_TITLE, th->text_primary, false, false, 0U);
        gishur_box body = {mx + 18.0f, my + 48.0f, mw - 36.0f, 48.0f, gishur_attach_idx_invalid(), 0U};
        const char *msg = mzt_arena_printf(ui, "Forget play/skip behavior for \"%s\" by %s? History logs remain intact.",
                                           ui->forget_target_title[0] ? ui->forget_target_title : "selected track",
                                           ui->forget_target_artist[0] ? ui->forget_target_artist : "unknown artist");
        emit_aligned_two_line(ui, NULL, ID_ROOT, body.x, body.y, body.width, msg, STYLE_SMALL, th->text_secondary, false, false, 0U);

        gishur_box imported = {mx + 18.0f, my + 103.0f, mw - 36.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        ui->forget_imported_rect = (mzt_popup_rect){imported.x, imported.y, imported.width, imported.height, true};
        mzt_emit_adwaita_checkbox_row(ui, ID_ROOT, &imported, "Also remove imported listens matched to this song",
                                      ui->forget_include_imported, mzt_point_in_box(ui->mouse_x, ui->mouse_y, &imported), 0U);

        gishur_box okb = {mx + mw - 102.0f, my + mh - 42.0f, 84.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box cnb = {okb.x - 84.0f, my + mh - 42.0f, 76.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        ui->popup_confirm_ok_rect = (mzt_popup_rect){okb.x, okb.y, okb.width, okb.height, true};
        ui->popup_confirm_cancel_rect = (mzt_popup_rect){cnb.x, cnb.y, cnb.width, cnb.height, true};
        ui->popup_modal_close_rect = ui->popup_confirm_cancel_rect;
        mzt_emit_kv_button(ui, ID_ROOT, &cnb, "Cancel", false, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cnb), 0U);
        mzt_emit_kv_button(ui, ID_ROOT, &okb, "Forget", true, false,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &okb), 0U);
    }
}

static void emit_context_menu(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh) {
    const char *hints[MZT_CTX_MAX_ITEMS] = {0};
    ui->ctx_menu.rect.visible = false;
    for (int s = 0; s < MZT_CTX_MAX_SUBMENUS; ++s) {
        ui->ctx_menu.submenus[s].rect.visible = false;
    }
    if (!ui->ctx_menu.open || ui->ctx_menu.count <= 0) return;

    const mzt_theme *th = ui->theme;
    const bool is_hub = ui->ctx_menu.is_ext_hub;
    const float card_r = is_hub ? 10.0f : 6.0f;
    const float pad_v = is_hub ? 8.0f : 4.0f;
    const float pad_x = is_hub ? 6.0f : 4.0f;
    const float row_r = is_hub ? 6.0f : 4.0f;
    float max_w = is_hub ? 264.0f : 210.0f;
    float total_h = pad_v * 2.0f + (is_hub && ui->ctx_menu.has_hub_account_card ? 65.0f : 0.0f);
    float selected_y = 0.0f;
    float selected_h = is_hub ? 34.0f : 24.0f;
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        const mzt_ctx_item *it = &ui->ctx_menu.items[i];
        float ih = mzt_ctx_menu_item_height(&ui->ctx_menu, it);
        if (ui->ctx_menu.hover_idx == i) {
            selected_y = total_h - pad_v;
            selected_h = ih;
        }
        if (it->is_sep) {
            total_h += ih;
        } else if (it->is_header) {
            float lw = mzt_measure_text_w(ui, it->label, STYLE_CAPTION_BOLD) + 28.0f;
            if (lw > max_w) max_w = lw;
            total_h += ih;
        } else {
            float lw = mzt_measure_text_w(ui, it->label, is_hub ? STYLE_SMALL : STYLE_SMALL_MEDIUM);
            hints[i] = (it->has_submenu || is_hub) ? NULL : mzt_context_key_hint(ui, ipc, it);
            float sw = it->has_submenu ? 28.0f
                : (hints[i] ? (mzt_measure_text_w(ui, hints[i], STYLE_CAPTION) + 22.0f) : 14.0f);
            float left_pad = is_hub ? 20.0f : 32.0f;
            float need = left_pad + lw + sw + 16.0f;
            if (need > max_w) max_w = need;
            total_h += ih;
        }
    }
    if (is_hub && max_w > 320.0f) max_w = 320.0f;
    float content_h = total_h;
    if (max_w > vw - 16.0f) max_w = vw - 16.0f;
    float px = ui->ctx_menu.align_right ? (ui->ctx_menu.anchor_x - max_w) : ui->ctx_menu.anchor_x;
    float py = ui->ctx_menu.anchor_y;
    if (!ui->ctx_menu.align_right && px + max_w > vw - 6.0f) px = ui->ctx_menu.anchor_x - max_w;
    if (px < 6.0f) px = 6.0f;
    if (px + max_w > vw - 6.0f) px = vw - max_w - 6.0f;
    if (py + total_h > vh - 6.0f) py = ui->ctx_menu.anchor_y - total_h;
    if (py < 6.0f) py = 6.0f;
    if (py + total_h > vh - 6.0f) py = vh - total_h - 6.0f;

    total_h = fminf(total_h, fmaxf(1.0f, vh - 12.0f));
    py = fmaxf(6.0f, fminf(py, vh - 6.0f - total_h));
    if (ui->open_menu_idx >= 0 && ui->popup_menu_rect.visible) {
        const mzt_popup_rect *parent = &ui->popup_menu_rect;
        float y = parent->y + (float)(ui->menu_cursor.top - ui->popup_scroll[MZT_POPUP_SCROLL_MENU].y);
        ush_rect anchor = {parent->x, y, parent->w, 24.0f}, placed;
        ush_rect viewport = {4.0f, 4.0f, vw - 8.0f, vh - 8.0f};
        if (ush_overlay_place(anchor, (ush_overlay_size){max_w, total_h}, viewport,
                              USH_OVERLAY_RIGHT, true, &placed, NULL, NULL) == USH_OK) {
            /* Keep a legible popup even when the child must overlap the parent. */
            px = fmaxf(4.0f, fminf(placed.x, vw - max_w - 4.0f));
            py = placed.y;
        }
    }
    gishur_box pb = {px, py, max_w, total_h, gishur_attach_idx_invalid(), 0U};
    ui->ctx_menu.rect = (mzt_popup_rect){px, py, max_w, total_h, true};

    mzt_emit_shadow(ui, ID_ROOT, &pb, card_r, is_hub ? 20.0f : 16.0f, is_hub ? 5.0f : 4.0f, th->shadow_soft, 0U);
    mzt_emit_fill(ui, ID_ROOT, &pb, card_r, th->popup_bg, 0U);
    mzt_emit_border(ui, ID_ROOT, &pb, card_r, 1.0f, th->border_subtle, 0U);
    uint16_t pclip = mzt_push_clip(ui, &pb);
    if (ui->context_keyboard && !ui->ctx_menu.focus_in_submenu && ui->ctx_menu.hover_idx >= 0) {
        mzt_popup_scroll *scroll = &ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT];
        scroll->y = mzt_menu_reveal(scroll->y, selected_y, (double)selected_h, total_h);
    }
    float content_y = py - popup_scroll_offset(ui, MZT_POPUP_SCROLL_CONTEXT, content_h, total_h);

    mzt_ctx_submenu *active_sub = mzt_ctx_active_submenu(ui, NULL);
    bool child_active = active_sub != NULL && (ui->ctx_menu.focus_in_submenu || active_sub->hover_idx >= 0);
    float open_sub_row_y = py + pad_v;

    float cy = content_y + pad_v;
    if (is_hub && ui->ctx_menu.has_hub_account_card) {
        gishur_box avb = {px + 14.0f, floorf(cy + (56.0f - 36.0f) * 0.5f),
                          36.0f, 36.0f, gishur_attach_idx_invalid(), 0U};
        emit_circular_avatar(ui, ipc, ID_EXT_ACCT_BTN, &avb,
                             ui->ctx_menu.hub_ext_id, ui->ctx_menu.hub_conn_id,
                             ui->ctx_menu.hub_avatar_ref, ui->ctx_menu.hub_avatar_sha,
                             ui->ctx_menu.hub_acct_label, ui->ctx_menu.hub_acct_handle,
                             false, false, pclip);
        const char *hdr_lbl = ui->ctx_menu.hub_acct_label[0] ? ui->ctx_menu.hub_acct_label
            : (ui->ctx_menu.hub_acct_handle[0] ? ui->ctx_menu.hub_acct_handle : "Account");
        bool has_hdl = ui->ctx_menu.hub_acct_handle[0] != '\0' &&
                       strcmp(ui->ctx_menu.hub_acct_handle, hdr_lbl) != 0;
        float tx = px + 60.0f;
        float tw = fmaxf(24.0f, max_w - 72.0f);
        if (has_hdl) {
            gishur_box lb1 = {tx, cy + 10.0f, tw, 18.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box lb2 = {tx, cy + 29.0f, tw, 16.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ROOT, &lb1, hdr_lbl, STYLE_BODY_BOLD, th->text_primary, false, false, pclip);
            mzt_emit_text(ui, ID_ROOT, &lb2, ui->ctx_menu.hub_acct_handle, STYLE_CAPTION, th->text_muted,
                          false, false, pclip);
        } else {
            gishur_box lb = {tx, cy, tw, 56.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ROOT, &lb, hdr_lbl, STYLE_BODY_BOLD, th->text_primary, false, false, pclip);
        }
        cy += 56.0f;
        mzt_emit_fill_xywh(ui, ID_ROOT, px + 10.0f, cy + 4.0f, max_w - 20.0f, 1.0f, 0.0f, th->hairline_dark, pclip);
        cy += 9.0f;
    }

    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        const mzt_ctx_item *it = &ui->ctx_menu.items[i];
        float ih = mzt_ctx_menu_item_height(&ui->ctx_menu, it);
        if (it->is_sep) {
            float sx_in = is_hub ? 10.0f : 6.0f;
            mzt_emit_fill_xywh(ui, ID_ROOT, px + sx_in, cy + 4.0f, max_w - sx_in * 2.0f, 1.0f,
                               0.0f, th->hairline_dark, pclip);
            cy += ih;
            continue;
        }
        if (it->is_header) {
            gishur_box hb = {px + 12.0f, cy, max_w - 24.0f, ih, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ROOT, &hb, it->label, STYLE_CAPTION_BOLD, th->text_muted, false, false, pclip);
            cy += ih;
            continue;
        }
        if (i == ui->ctx_menu.open_submenu_parent) {
            open_sub_row_y = cy;
        }
        gishur_box ib = {px + pad_x, cy, max_w - pad_x * 2.0f, ih, gishur_attach_idx_invalid(), 0U};
        bool is_open_parent = it->has_submenu && (ui->ctx_menu.open_submenu_parent == i);
        bool hov = !it->disabled && (ui->ctx_menu.hover_idx == i) && !(is_open_parent && child_active);
        if (hov) {
            mzt_emit_fill(ui, ID_ROOT, &ib, row_r, is_hub ? th->btn_hover : th->accent, pclip);
        } else if (is_open_parent && !it->disabled) {
            mzt_emit_fill(ui, ID_ROOT, &ib, row_r, is_hub ? th->btn_hover : th->row_selected, pclip);
        }
        uint32_t fg = it->disabled ? th->text_muted
            : ((hov && !is_hub) ? th->text_on_accent : th->text_primary);
        uint32_t fg_hint = (hov && !is_hub) ? MZT_RGBA(255, 255, 255, 200) : th->text_muted;

        if (!is_hub && it->is_check) {
            float csz = 13.0f;
            float cx = ib.x + 6.0f;
            float cby = floorf(ib.y + (ib.height - csz) * 0.5f);
            mzt_emit_fill_xywh(ui, ID_ROOT, cx, cby, csz, csz, 3.0f,
                               it->checked ? (hov ? th->text_on_accent : th->accent) : th->input_bg, pclip);
            mzt_emit_border_xywh(ui, ID_ROOT, cx, cby, csz, csz, 3.0f, 1.0f,
                                 it->checked ? (hov ? th->text_on_accent : th->accent) : th->btn_border, pclip);
            if (it->checked) {
                mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_CHECK, cx + 1.0f, cby + 1.0f,
                                    11.0f, 11.0f, 0.0f, hov ? th->accent : th->text_on_accent, pclip);
            }
        }

        float text_left = is_hub ? 12.0f : 26.0f;
        float right_reserve = it->has_submenu ? 26.0f
            : (hints[i] ? mzt_measure_text_w(ui, hints[i], STYLE_CAPTION) + 16.0f : 10.0f);
        gishur_box lb = {ib.x + text_left, ib.y, ib.width - text_left - right_reserve, ib.height,
                         gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ROOT, &lb, it->label, is_hub ? STYLE_SMALL : STYLE_SMALL_MEDIUM, fg, false, false, pclip);
        if (it->has_submenu) {
            mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_CHEVRON_RIGHT,
                                ib.x + ib.width - 18.0f, floorf(ib.y + (ib.height - 12.0f) * 0.5f),
                                12.0f, 12.0f, 0.0f, fg_hint, pclip);
        } else if (hints[i]) {
            gishur_box sb = {ib.x + ib.width - right_reserve, ib.y, right_reserve - 6.0f, ib.height,
                             gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ROOT, &sb, hints[i], STYLE_CAPTION, fg_hint, false, true, pclip);
        }
        cy += ih;
    }

    /* Cascading child submenu */
    if (active_sub != NULL && active_sub->count > 0) {
        const bool is_acct_sub = active_sub->is_account_picker;
        const float sub_r = is_acct_sub ? 10.0f : 6.0f;
        const float sub_pad_v = mzt_ctx_sub_top_offset(active_sub);
        const float sub_pad_x = is_acct_sub ? 6.0f : 4.0f;
        const float sub_row_r = is_acct_sub ? 6.0f : 4.0f;
        const char *sub_hints[MZT_CTX_SUB_MAX_ITEMS] = {0};
        float sub_w = is_acct_sub ? 264.0f : 168.0f;
        float sub_h = sub_pad_v * 2.0f;
        float sub_sel_y = 0.0f;
        float sub_sel_h = is_acct_sub ? 38.0f : 24.0f;
        for (int i = 0; i < active_sub->count; ++i) {
            const mzt_ctx_item *sit = &active_sub->items[i];
            float sih = mzt_ctx_sub_item_height(active_sub, sit);
            if (active_sub->hover_idx == i) {
                sub_sel_y = sub_h - sub_pad_v;
                sub_sel_h = sih;
            }
            if (sit->is_sep) {
                sub_h += sih;
            } else if (sit->is_header) {
                float lw = mzt_measure_text_w(ui, sit->label, STYLE_CAPTION_BOLD) + 28.0f;
                if (lw > sub_w) sub_w = lw;
                sub_h += sih;
            } else {
                if (!is_acct_sub) {
                    float lw = mzt_measure_text_w(ui, sit->label, STYLE_SMALL_MEDIUM);
                    sub_hints[i] = sit->shortcut[0] ? sit->shortcut : mzt_context_key_hint(ui, ipc, sit);
                    float sw = sub_hints[i] ? (mzt_measure_text_w(ui, sub_hints[i], STYLE_CAPTION) + 22.0f) : 14.0f;
                    float need = 32.0f + lw + sw + 14.0f;
                    if (need > sub_w) sub_w = need;
                }
                sub_h += sih;
            }
        }
        float sub_content_h = sub_h;
        if (sub_w > vw - 16.0f) sub_w = vw - 16.0f;
        float sx = px + max_w - 2.0f;
        bool flipped_left = false;
        if (sx + sub_w > vw - 6.0f) {
            float left_x = px - sub_w + 2.0f;
            if (left_x >= 6.0f || px > vw - (px + max_w)) {
                sx = left_x;
                flipped_left = true;
            }
        }
        if (sx < 6.0f) sx = 6.0f;
        if (sx + sub_w > vw - 6.0f) sx = fmaxf(6.0f, vw - sub_w - 6.0f);

        sub_h = fminf(sub_h, fmaxf(1.0f, vh - 12.0f));
        float sy = open_sub_row_y - sub_pad_v;
        if (sy + sub_h > vh - 6.0f) sy = vh - sub_h - 6.0f;
        if (sy < 6.0f) sy = 6.0f;

        active_sub->flipped_left = flipped_left;
        active_sub->rect = (mzt_popup_rect){sx, sy, sub_w, sub_h, true};
        gishur_box sb_box = {sx, sy, sub_w, sub_h, gishur_attach_idx_invalid(), 0U};

        mzt_emit_shadow(ui, ID_ROOT, &sb_box, sub_r, is_acct_sub ? 20.0f : 16.0f, is_acct_sub ? 5.0f : 4.0f,
                        th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_ROOT, &sb_box, sub_r, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_ROOT, &sb_box, sub_r, 1.0f, th->border_subtle, 0U);
        uint16_t sclip = mzt_push_clip(ui, &sb_box);
        if (ui->context_keyboard && ui->ctx_menu.focus_in_submenu && active_sub->hover_idx >= 0) {
            mzt_popup_scroll *sscroll = &ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT_SUB];
            sscroll->y = mzt_menu_reveal(sscroll->y, sub_sel_y, (double)sub_sel_h, sub_h);
        }
        float sub_content_y = sy - popup_scroll_offset(ui, MZT_POPUP_SCROLL_CONTEXT_SUB, sub_content_h, sub_h);
        float scy = sub_content_y + sub_pad_v;
        for (int i = 0; i < active_sub->count; ++i) {
            const mzt_ctx_item *sit = &active_sub->items[i];
            float sih = mzt_ctx_sub_item_height(active_sub, sit);
            if (sit->is_sep) {
                float sx_in = is_acct_sub ? 10.0f : 6.0f;
                mzt_emit_fill_xywh(ui, ID_ROOT, sx + sx_in, scy + 4.0f, sub_w - sx_in * 2.0f, 1.0f,
                                   0.0f, th->hairline_dark, sclip);
                scy += sih;
                continue;
            }
            if (sit->is_header) {
                gishur_box hb = {sx + 12.0f, scy, sub_w - 24.0f, sih, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_ROOT, &hb, sit->label, STYLE_CAPTION_BOLD, th->text_muted, false, false, sclip);
                scy += sih;
                continue;
            }
            gishur_box ib = {sx + sub_pad_x, scy, sub_w - sub_pad_x * 2.0f, sih, gishur_attach_idx_invalid(), 0U};
            bool shov = !sit->disabled && (active_sub->hover_idx == i);
            if (is_acct_sub && sit->is_account_row) {
                const mzt_ext_account *acc = NULL;
                if (ipc != NULL && ipc->ext_accounts != NULL) {
                    if (sit->arg_int >= 0 && (size_t)sit->arg_int < ipc->ext_account_count &&
                        (sit->arg_str[0] == '\0' ||
                         strcmp(ipc->ext_accounts[sit->arg_int].id, sit->arg_str) == 0)) {
                        acc = &ipc->ext_accounts[sit->arg_int];
                    } else if (sit->arg_str[0] != '\0') {
                        for (size_t ai = 0U; ai < ipc->ext_account_count; ++ai) {
                            if (strcmp(ipc->ext_accounts[ai].id, sit->arg_str) == 0) {
                                acc = &ipc->ext_accounts[ai];
                                break;
                            }
                        }
                    }
                }
                bool is_active = acc != NULL ? acc->active : sit->checked;
                if (shov) mzt_emit_fill(ui, ID_ROOT, &ib, sub_row_r, th->btn_hover, sclip);
                else if (is_active) mzt_emit_fill(ui, ID_ROOT, &ib, sub_row_r, th->btn_normal, sclip);

                const char *av_ref = acc != NULL ? acc->avatar_ref
                    : (is_active ? ui->ctx_menu.hub_avatar_ref : "");
                const char *av_sha = acc != NULL ? acc->avatar_sha256
                    : (is_active ? ui->ctx_menu.hub_avatar_sha : "");
                const char *albl = (acc != NULL && acc->label[0] != '\0') ? acc->label
                    : ((acc != NULL && acc->handle[0] != '\0') ? acc->handle : sit->label);
                const char *ahdl = (acc != NULL && acc->handle[0] != '\0') ? acc->handle
                    : (is_active ? ui->ctx_menu.hub_acct_handle : "");
                gishur_box avb = {ib.x + 8.0f, floorf(ib.y + (ib.height - 24.0f) * 0.5f),
                                  24.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                emit_circular_avatar(ui, ipc, ID_EXT_ACCT_BTN, &avb,
                                     ui->ctx_menu.hub_ext_id, ui->ctx_menu.hub_conn_id,
                                     av_ref, av_sha, albl, ahdl, is_active, false, sclip);
                bool has_sub = (ahdl[0] != '\0' && strcmp(ahdl, albl) != 0);
                float text_x = ib.x + 40.0f;
                float text_w = fmaxf(20.0f, ib.width - 40.0f - (is_active ? 26.0f : 10.0f));
                if (has_sub) {
                    gishur_box lb1 = {text_x, ib.y + 4.0f, text_w, 16.0f, gishur_attach_idx_invalid(), 0U};
                    gishur_box lb2 = {text_x, ib.y + 19.0f, text_w, 14.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_ROOT, &lb1, albl, is_active ? STYLE_SMALL_BOLD : STYLE_SMALL,
                                  sit->disabled ? th->text_muted : th->text_primary, false, false, sclip);
                    mzt_emit_text(ui, ID_ROOT, &lb2, ahdl, STYLE_CAPTION, th->text_muted, false, false, sclip);
                } else {
                    gishur_box lb = {text_x, ib.y, text_w, ib.height, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_ROOT, &lb, albl, is_active ? STYLE_SMALL_BOLD : STYLE_SMALL,
                                  sit->disabled ? th->text_muted : th->text_primary, false, false, sclip);
                }
                if (is_active) {
                    mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_CHECK,
                                        ib.x + ib.width - 20.0f, floorf(ib.y + (ib.height - 12.0f) * 0.5f),
                                        12.0f, 12.0f, 0.0f, th->accent, sclip);
                }
                scy += sih;
                continue;
            }
            if (shov) {
                mzt_emit_fill(ui, ID_ROOT, &ib, sub_row_r, is_acct_sub ? th->btn_hover : th->accent, sclip);
            }
            uint32_t fg = sit->disabled ? th->text_muted
                : ((shov && !is_acct_sub) ? th->text_on_accent : th->text_primary);
            uint32_t fg_hint = (shov && !is_acct_sub) ? MZT_RGBA(255, 255, 255, 200) : th->text_muted;
            if (!is_acct_sub && sit->is_check) {
                float csz = 13.0f;
                float cx = ib.x + 6.0f;
                float cby = floorf(ib.y + (ib.height - csz) * 0.5f);
                mzt_emit_fill_xywh(ui, ID_ROOT, cx, cby, csz, csz, 3.0f,
                                   sit->checked ? (shov ? th->text_on_accent : th->accent) : th->input_bg, sclip);
                mzt_emit_border_xywh(ui, ID_ROOT, cx, cby, csz, csz, 3.0f, 1.0f,
                                     sit->checked ? (shov ? th->text_on_accent : th->accent) : th->btn_border, sclip);
                if (sit->checked) {
                    mzt_emit_image_xywh(ui, ID_ROOT, MZT_IMG_CHECK, cx + 1.0f, cby + 1.0f,
                                        11.0f, 11.0f, 0.0f, shov ? th->accent : th->text_on_accent, sclip);
                }
            }
            float sub_left = is_acct_sub ? 12.0f : 26.0f;
            float right_reserve = sub_hints[i] ? mzt_measure_text_w(ui, sub_hints[i], STYLE_CAPTION) + 16.0f : 10.0f;
            gishur_box lb = {ib.x + sub_left, ib.y, ib.width - sub_left - right_reserve, ib.height,
                             gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ROOT, &lb, sit->label, is_acct_sub ? STYLE_SMALL : STYLE_SMALL_MEDIUM,
                          fg, false, false, sclip);
            if (sub_hints[i]) {
                gishur_box shb = {ib.x + ib.width - right_reserve, ib.y, right_reserve - 6.0f, ib.height,
                                  gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_ROOT, &shb, sub_hints[i], STYLE_CAPTION, fg_hint, false, true, sclip);
            }
            scy += sih;
        }
    }
}

static void emit_status_notice_toast(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh) {
    if (ui == NULL) return;
    ui->popup_toast_rect.visible = false;
    const char *message = ui->drop.collecting
        ? (ui->drop_refusal ? ui->drop_refusal : "Drop one playlist or portable file here.")
        : ui->status_notice;
    const bool link = !message[0] && ui->link_notice != NULL;
    if (link) message = ui->link_notice;
    if (!message[0]) return;
    const mzt_theme *th = ui->theme;
    bool is_err = !ui->drop.collecting && !link && ui->status_notice_is_error;
    bool is_warn = link || (ui->drop.collecting ? ui->drop_refusal != NULL : !is_err && ui->status_notice_is_warning);
    uint32_t text_style = is_err ? STYLE_SMALL_BOLD : STYLE_SMALL;
    float dot_pad = (is_err || is_warn) ? 18.0f : 0.0f;
    float tw = mzt_measure_text_w(ui, message, text_style) + 28.0f + dot_pad;
    if (tw < 140.0f) tw = 140.0f;
    if (tw > vw - 28.0f) tw = vw - 28.0f;
    float th_h = 30.0f;
    float bx = 14.0f;
    float footer_clearance = 0.0f;
    if (ui->view == MZT_VIEW_HISTORY) {
        footer_clearance = (ui->history_subtab == 1) ? 86.0f : 44.0f;
    } else if (ui->view == MZT_VIEW_QUEUE && ui->last_queue_load_more_box.height > 0.0f) {
        footer_clearance = 44.0f;
    }
    float bottom_pad = (mzt_ipc_has_active_job(ipc) ? 34.0f : 14.0f) + footer_clearance;
    float by = vh - th_h - bottom_pad;
    gishur_box nb = {bx, by, tw, th_h, gishur_attach_idx_invalid(), 0U};
    ui->popup_toast_rect = (mzt_popup_rect){bx, by, tw, th_h, true};
    uint32_t bg_col = is_err ? th->err_bg : th->popup_bg;
    uint32_t border_col = is_err ? th->err_red : (is_warn ? th->status_warn : th->accent);
    uint32_t fg_col = is_err ? th->err_text : th->text_primary;
    float bw = (is_err || is_warn) ? 1.5f : 1.0f;
    mzt_emit_shadow(ui, ID_TOAST_BUBBLE, &nb, 7.0f, 12.0f, 3.0f, th->shadow_soft, 0U);
    mzt_emit_fill(ui, ID_TOAST_BUBBLE, &nb, 7.0f, bg_col, 0U);
    mzt_emit_border(ui, ID_TOAST_BUBBLE, &nb, 7.0f, bw, border_col, 0U);
    if (is_err || is_warn) {
        float dot_sz = 8.0f;
        float dot_y = by + floorf((th_h - dot_sz) * 0.5f);
        mzt_emit_fill_xywh(ui, ID_TOAST_BUBBLE, bx + 11.0f, dot_y, dot_sz, dot_sz, 4.0f, border_col, 0U);
        gishur_box tb = {bx + 26.0f, by, tw - 36.0f, th_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_TOAST_BUBBLE, &tb, message, text_style, fg_col, false, false, 0U);
    } else {
        mzt_emit_text(ui, ID_TOAST_BUBBLE, &nb, message, text_style, fg_col, true, false, 0U);
    }
}

static void emit_seek_preview_pill(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_cat_track *active_tr,
                                   float vw) {
    if (ui == NULL || !ui->seek_hover_active || !ui->has_last_seek_box) return;
    double dur = (ipc != NULL && ipc->duration_sec > 0.01) ? ipc->duration_sec
               : (active_tr != NULL && active_tr->duration_sec > 0.01 ? active_tr->duration_sec : 0.0);
    if (dur <= 0.01) return;
    const mzt_theme *th = ui->theme;
    char tstr[32];
    mzt_format_duration(ui->seek_hover_ratio * dur, tstr);
    float pw = mzt_measure_text_w(ui, tstr, STYLE_MONO_BOLD) + 16.0f;
    if (pw < 48.0f) pw = 48.0f;
    float ph = 20.0f;
    float px = floorf(ui->seek_hover_x - pw * 0.5f);
    if (px < 6.0f) px = 6.0f;
    if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
    float py = ui->last_seek_box.y - ph - 4.0f;
    if (py < 4.0f) py = ui->last_seek_box.y + ui->last_seek_box.height + 4.0f;
    gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
    mzt_emit_shadow(ui, ID_SEEK_PREVIEW_PILL, &pb, 4.0f, 8.0f, 2.0f, th->shadow_soft, 0U);
    mzt_emit_fill(ui, ID_SEEK_PREVIEW_PILL, &pb, 4.0f, th->popup_bg, 0U);
    mzt_emit_border(ui, ID_SEEK_PREVIEW_PILL, &pb, 4.0f, 1.0f, th->accent, 0U);
    mzt_emit_text(ui, ID_SEEK_PREVIEW_PILL, &pb, tstr, STYLE_MONO_BOLD, th->text_primary, true, false, 0U);
}

static void emit_floating_popovers(mzt_ui *ui, const gishur_frame *gf,
                                   const mzt_ipc_state *ipc, const mzt_cat_track *active_tr,
                                   float vw, float vh) {
    const mzt_theme *th = ui->theme;
    gishur_box anchor = {0};

    ui->popup_menu_rect.visible = false;
    ui->popup_compact_picker_rect.visible = false;
    ui->popup_ext_rect.visible = false;
    ui->popup_ext_acct_rect.visible = false;
    ui->popup_ext_dest_overflow_rect.visible = false;
    ui->popup_vol_rect.visible = false;
    ui->popup_vol_slider_rect.visible = false;
    ui->popup_heart_rect.visible = false;
    ui->popup_group_by_rect.visible = false;
    ui->popup_album_sort_rect.visible = false;
    ui->popup_files_root_rect.visible = false;

    /* Seek bar hover/drag timestamp preview pill (rendered above PlayerBar chrome) */
    emit_seek_preview_pill(ui, ipc, active_tr, vw);

    /* 0. Compact Top Menu Picker (lists all 10 top-level menus cleanly) */
    bool compact_picker_drawn = false;
    float cpx = 0.0f, cpy = 0.0f, cpw = 156.0f;
    if (ui->compact_menu_open) {
        if (!mzt_find_box_ui(ui, gf, ID_MENU_ITEM_BASE, &anchor)) anchor = (gishur_box){0};
        float cph = 8.0f + 10.0f * 24.0f;
        float content_h = cph;
        cph = fminf(cph, fmaxf(1.0f, vh - 12.0f));
        cpx = anchor.x;
        cpy = anchor.y + anchor.height + 1.0f;
        if (cpx + cpw > vw - 6.0f) cpx = vw - cpw - 6.0f;
        if (cpx < 4.0f) cpx = 4.0f;
        if (cpy + cph > vh - 6.0f) cpy = vh - cph - 6.0f;

        gishur_box cpb = {cpx, cpy, cpw, cph, gishur_attach_idx_invalid(), 0U};
        ui->popup_compact_picker_rect = (mzt_popup_rect){cpx, cpy, cpw, cph, true};
        compact_picker_drawn = true;

        mzt_emit_shadow(ui, ID_MENU_STRIP, &cpb, 6.0f, 14.0f, 3.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_MENU_STRIP, &cpb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_MENU_STRIP, &cpb, 6.0f, 1.0f, th->border_subtle, 0U);

        uint16_t pclip = mzt_push_clip(ui, &cpb);
        float offset = popup_scroll_offset(ui, MZT_POPUP_SCROLL_COMPACT_MENU, content_h, cph);
        for (int i = 0; i < 10; ++i) {
            gishur_box ib = {cpx + 4.0f, cpy + 4.0f + (float)i * 24.0f - offset, cpw - 8.0f, 24.0f,
                             gishur_attach_idx_invalid(), 0U};
            bool hov = ui->open_menu_idx == i || (ui->menu_cursor.owner
                ? ui->compact_picker_hover == i : mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib));
            if (hov) {
                mzt_emit_fill(ui, ID_MENU_STRIP, &ib, 4.0f, th->accent, pclip);
            }
            uint32_t fg = hov ? th->text_on_accent : th->text_primary;
            uint32_t fg_hint = hov ? MZT_RGBA(255, 255, 255, 210) : th->text_muted;
            gishur_box lb = {ib.x + 12.0f, ib.y, ib.width - 28.0f, ib.height,
                             gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_MENU_STRIP, &lb, MZT_MENU_ITEMS[i], STYLE_SMALL_MEDIUM, fg, false, false, pclip);
            mzt_emit_image_xywh(ui, ID_MENU_STRIP, MZT_IMG_CHEVRON_RIGHT,
                                ib.x + ib.width - 16.0f, ib.y + 6.0f, 12.0f, 12.0f,
                                0.0f, fg_hint, pclip);
        }
    }

    /* 1. Top Menu Bar Dropdown Popup */
    if (ui->open_menu_idx >= 0 && ui->open_menu_idx < 10 &&
        (compact_picker_drawn ||
         mzt_find_box_ui(ui, gf, (uint64_t)(ID_MENU_ITEM_BASE + ui->open_menu_idx), &anchor) ||
         (ui->menu_compact_menu && mzt_find_box_ui(ui, gf, ID_MENU_ITEM_BASE, &anchor)))) {
        const mzt_menu_def *md = mzt_visible_menu_def(ui->open_menu_idx, ipc);
        if (ui->open_menu_idx == 7) mzt_build_top_extension_items(ui, ipc);
        size_t dynamic_count = ui->open_menu_idx == 7 ? ui->top_extension_count : 0U;
        if (md != NULL && md->count > 0) {
            float max_w = 210.0f;
            float total_h = 8.0f;
            for (int i = 0; i < md->count; ++i) {
                if (md->entries[i].is_sep) {
                    total_h += 9.0f;
                } else {
                    float lw = mzt_measure_text_w(ui, md->entries[i].label, STYLE_SMALL_MEDIUM);
                    const char *hint = mzt_menu_key_hint(ui, ipc, &md->entries[i]);
                    float sw = hint != NULL
                        ? fmaxf(78.0f, mzt_measure_text_w(ui, hint, STYLE_CAPTION) + 20.0f)
                        : (md->entries[i].has_submenu ? 24.0f : 12.0f);
                    float need = 34.0f + lw + sw + 14.0f;
                    if (need > max_w) max_w = need;
                    total_h += 24.0f;
                }
            }
            for (size_t i = 0; i < dynamic_count; ++i) {
                float need = 60.0f + mzt_measure_text_w(ui, ui->top_extension_items[i].label, STYLE_SMALL_MEDIUM);
                max_w = fmaxf(max_w, need);
                total_h += 24.0f;
            }
            max_w = fminf(max_w, vw - 8.0f);
            mzt_popup_scroll *scroll = &ui->popup_scroll[MZT_POPUP_SCROLL_MENU];
            if (scroll->owner != ui->open_menu_idx) {
                mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_MENU);
                scroll->owner = ui->open_menu_idx;
            }
            float content_h = total_h;
            float px = compact_picker_drawn ? (cpx + cpw + 2.0f) : anchor.x;
            float py = compact_picker_drawn ? (cpy + (float)ui->open_menu_idx * 24.0f - (float)ui->popup_scroll[MZT_POPUP_SCROLL_COMPACT_MENU].y) : (anchor.y + anchor.height + 1.0f);
            if (px + max_w > vw - 6.0f) px = vw - max_w - 6.0f;
            if (px < 4.0f) px = 4.0f;
            if (py + total_h > vh - 6.0f) py = vh - total_h - 6.0f;
            if (py < 4.0f) py = 4.0f;

            total_h = fminf(total_h, fmaxf(1.0f, vh - 8.0f));
            py = fmaxf(4.0f, fminf(py, vh - 4.0f - total_h));
            gishur_box pb = {px, py, max_w, total_h, gishur_attach_idx_invalid(), 0U};
            ui->popup_menu_rect = (mzt_popup_rect){px, py, max_w, total_h, true};

            mzt_emit_shadow(ui, ID_MENU_STRIP, &pb, 6.0f, 14.0f, 3.0f, th->shadow_soft, 0U);
            mzt_emit_fill(ui, ID_MENU_STRIP, &pb, 6.0f, th->popup_bg, 0U);
            mzt_emit_border(ui, ID_MENU_STRIP, &pb, 6.0f, 1.0f, th->border_subtle, 0U);
            uint16_t pclip = mzt_push_clip(ui, &pb);
            float content_y = py - popup_scroll_offset(ui, MZT_POPUP_SCROLL_MENU, content_h, total_h);

            float cy = content_y + 4.0f;
            for (size_t i = 0; i < (size_t)md->count + dynamic_count; ++i) {
                mzt_menu_entry dynamic = {0};
                if (i >= (size_t)md->count) dynamic.label = ui->top_extension_items[i - (size_t)md->count].label;
                const mzt_menu_entry *e = i < (size_t)md->count ? &md->entries[i] : &dynamic;
                if (e->is_sep) {
                    mzt_emit_fill_xywh(ui, ID_MENU_STRIP, px + 6.0f, cy + 4.0f, max_w - 12.0f, 1.0f,
                                       0.0f, th->hairline_dark, pclip);
                    cy += 9.0f;
                    continue;
                }
                gishur_box ib = {px + 4.0f, cy, max_w - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                bool enabled = (i >= (size_t)md->count) || mzt_menu_action_enabled(ui, ipc, e->action_id);
                bool hov = enabled && (ui->menu_cursor.owner == MZT_OVERLAY_MENU
                    ? ui->menu_cursor.row == (int)i : mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib));
                if (hov) {
                    mzt_emit_fill(ui, ID_MENU_STRIP, &ib, 4.0f, th->accent, pclip);
                }
                uint32_t fg = !enabled ? th->text_muted : (hov ? th->text_on_accent : th->text_primary);
                uint32_t fg_hint = (!enabled || !hov) ? th->text_muted : MZT_RGBA(255, 255, 255, 200);

                if (e->is_check) {
                    bool chk = mzt_menu_entry_checked(ui, e->action_id);
                    float csz = 13.0f;
                    float cx = ib.x + 6.0f;
                    float cby = floorf(ib.y + (ib.height - csz) * 0.5f);
                    uint32_t cfill = chk ? (!enabled ? th->text_muted : (hov ? th->text_on_accent : th->accent)) : th->input_bg;
                    uint32_t cbd = chk ? (!enabled ? th->text_muted : (hov ? th->text_on_accent : th->accent)) : th->btn_border;
                    mzt_emit_fill_xywh(ui, ID_MENU_STRIP, cx, cby, csz, csz, 3.0f, cfill, pclip);
                    mzt_emit_border_xywh(ui, ID_MENU_STRIP, cx, cby, csz, csz, 3.0f, 1.0f, cbd, pclip);
                    if (chk) {
                        mzt_emit_image_xywh(ui, ID_MENU_STRIP, MZT_IMG_CHECK, cx + 1.0f, cby + 1.0f,
                                            11.0f, 11.0f, 0.0f, hov ? th->accent : th->text_on_accent, pclip);
                    }
                }

                const char *hint = mzt_menu_key_hint(ui, ipc, e);
                float right_reserve = hint ? mzt_measure_text_w(ui, hint, STYLE_CAPTION) + 16.0f :
                                      (e->has_submenu ? 22.0f : 8.0f);
                gishur_box lb = {ib.x + 26.0f, ib.y, ib.width - 26.0f - right_reserve, ib.height,
                                 gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_MENU_STRIP, &lb,
                              mzt_arena_ellipsize(ui, e->label, lb.width, STYLE_SMALL_MEDIUM), STYLE_SMALL_MEDIUM, fg, false, false, pclip);

                if (hint != NULL) {
                    gishur_box sb = {ib.x + ib.width - right_reserve, ib.y, right_reserve - 6.0f, ib.height,
                                     gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_MENU_STRIP, &sb, hint, STYLE_CAPTION, fg_hint, false, true, pclip);
                } else if (e->has_submenu) {
                    mzt_emit_image_xywh(ui, ID_MENU_STRIP, MZT_IMG_CHEVRON_RIGHT,
                                        ib.x + ib.width - 16.0f, ib.y + 6.0f, 12.0f, 12.0f,
                                        0.0f, fg_hint, pclip);
                }
                cy += 24.0f;
            }
        }
    }

    /* 2. NavigationBar Extension Dropdown (dynamic: lists ALL browsable extensions & ALL advertised destinations) */
    if (ui->ext_dropdown_open &&
        mzt_find_box_ui(ui, gf, (uint64_t)(ID_NAV_TAB_BASE + MZT_VIEW_EXTENSIONS), &anchor)) {
        mzt_ext_drop_clear(ui);
        bool have_live_exts = (ipc != NULL && (ipc->extensions_loaded || ipc->extension_count > 0U));
        if (have_live_exts) {
            int browsable_n = 0;
            for (size_t ei = 0U; ei < ipc->extension_count; ++ei) {
                if (mzt_ext_can_browse(&ipc->extensions[ei])) browsable_n++;
            }
            for (size_t ei = 0U; ei < ipc->extension_count; ++ei) {
                const mzt_ext_info *ext = &ipc->extensions[ei];
                if (!mzt_ext_can_browse(ext)) continue;
                if (browsable_n > 1) {
                    mzt_ext_drop_item hdr;
                    memset(&hdr, 0, sizeof(hdr));
                    cat_copy(hdr.extension_id, sizeof(hdr.extension_id), ext->id);
                    snprintf(hdr.label, sizeof(hdr.label), "Resume %.96s", ext->name[0] ? ext->name : ext->id);
                    (void)mzt_ext_drop_push(ui, &hdr);
                }
                if (ext->destination_count > 0) {
                    for (int di = 0; di < ext->destination_count; ++di) {
                        mzt_ext_drop_item it;
                        memset(&it, 0, sizeof(it));
                        cat_copy(it.extension_id, sizeof(it.extension_id), ext->id);
                        cat_copy(it.destination_id, sizeof(it.destination_id), ext->destinations[di].id);
                        cat_copy(it.label, sizeof(it.label),
                                 ext->destinations[di].label[0] ? ext->destinations[di].label : ext->destinations[di].id);
                        (void)mzt_ext_drop_push(ui, &it);
                    }
                } else {
                    mzt_ext_drop_item it;
                    memset(&it, 0, sizeof(it));
                    cat_copy(it.extension_id, sizeof(it.extension_id), ext->id);
                    cat_copy(it.destination_id, sizeof(it.destination_id), "home");
                    cat_copy(it.label, sizeof(it.label), "Home");
                    (void)mzt_ext_drop_push(ui, &it);
                }
            }
            if (ui->ext_drop_count > 0) {
                mzt_ext_drop_item sep;
                memset(&sep, 0, sizeof(sep));
                sep.is_sep = true;
                (void)mzt_ext_drop_push(ui, &sep);
            }
            mzt_ext_drop_item mg;
            memset(&mg, 0, sizeof(mg));
            mg.is_manage = true;
            cat_copy(mg.label, sizeof(mg.label), "Manage extensions...");
            (void)mzt_ext_drop_push(ui, &mg);
        } else {
            static const struct { const char *id; const char *lbl; } demo_dests[7] = {
                {"home", "Home"}, {"mixes", "Mixes & Radio"}, {"explore", "Explore"},
                {"library", "Library"}, {"playlists", "Playlists"},
                {"liked", "Liked Songs"}, {"history", "History"},
            };
            for (int i = 0; i < 7; ++i) {
                mzt_ext_drop_item it;
                memset(&it, 0, sizeof(it));
                cat_copy(it.destination_id, sizeof(it.destination_id), demo_dests[i].id);
                cat_copy(it.label, sizeof(it.label), demo_dests[i].lbl);
                (void)mzt_ext_drop_push(ui, &it);
            }
            mzt_ext_drop_item sep;
            memset(&sep, 0, sizeof(sep));
            sep.is_sep = true;
            (void)mzt_ext_drop_push(ui, &sep);
            mzt_ext_drop_item mg;
            memset(&mg, 0, sizeof(mg));
            mg.is_manage = true;
            cat_copy(mg.label, sizeof(mg.label), "Manage extensions...");
            (void)mzt_ext_drop_push(ui, &mg);
        }

        float pw = 196.0f;
        float ph = 8.0f;
        for (int i = 0; i < ui->ext_drop_count; ++i) {
            if (ui->ext_drop_items[i].is_sep) ph += 9.0f;
            else if (ui->ext_drop_items[i].is_header) ph += 20.0f;
            else {
                float tw = mzt_measure_text_w(ui, ui->ext_drop_items[i].label, STYLE_SMALL) + 32.0f;
                if (tw > pw) pw = tw;
                ph += 26.0f;
            }
        }
        if (pw > 300.0f) pw = 300.0f;
        float max_ph = vh - (anchor.y + anchor.height + 12.0f);
        if (max_ph < 120.0f) max_ph = 120.0f;
        float content_h = ph;
        if (ph > max_ph) ph = max_ph;
        float px = anchor.x;
        float py = anchor.y + anchor.height + 2.0f;
        if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
        if (px < 4.0f) px = 4.0f;
        ph = fminf(ph, fmaxf(1.0f, vh - 12.0f));
        py = fmaxf(6.0f, fminf(py, vh - 6.0f - ph));
        gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
        ui->popup_ext_rect = (mzt_popup_rect){px, py, pw, ph, true};

        mzt_emit_shadow(ui, ID_NAV_BAR, &pb, 6.0f, 14.0f, 3.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_NAV_BAR, &pb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_NAV_BAR, &pb, 6.0f, 1.0f, th->border_subtle, 0U);
        float content_y = py - popup_scroll_offset(ui, MZT_POPUP_SCROLL_EXTENSIONS, content_h, ph);

        uint16_t dclip = mzt_push_clip(ui, &pb);
        float cy = content_y + 4.0f;
        for (int i = 0; i < ui->ext_drop_count; ++i) {
            const mzt_ext_drop_item *di = &ui->ext_drop_items[i];
            float row_h = di->is_sep ? 9.0f : (di->is_header ? 20.0f : 26.0f);
            if (cy >= py + ph) break;
            if (cy + row_h <= py) {
                cy += row_h;
                continue;
            }
            if (di->is_sep) {
                mzt_emit_fill_xywh(ui, ID_NAV_BAR, px + 6.0f, cy + 4.0f, pw - 12.0f, 1.0f,
                                   0.0f, th->hairline_dark, dclip);
                cy += 9.0f;
                continue;
            }
            if (di->is_header) {
                gishur_box hb = {px + 10.0f, cy, pw - 20.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_NAV_BAR, &hb, di->label, STYLE_CAPTION, th->text_muted, false, false, dclip);
                cy += 20.0f;
                continue;
            }
            gishur_box ib = {px + 4.0f, cy, pw - 8.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            bool hov = ui->menu_cursor.owner == MZT_OVERLAY_EXTENSIONS
                ? ui->menu_cursor.row == i : mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib);
            if (hov) mzt_emit_fill(ui, ID_NAV_BAR, &ib, 4.0f, th->accent, dclip);
            gishur_box lb = {ib.x + 12.0f, ib.y, ib.width - 20.0f, ib.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_NAV_BAR, &lb, di->label, STYLE_SMALL,
                          hov ? th->text_on_accent : th->text_primary, false, false, dclip);
            cy += 26.0f;
        }
    }

    /* 2b. Extensions Account Picker Popover (anchored below ID_EXT_ACCT_BTN) */
    if (ui->ext_acct_popover_open && !mzt_find_box_ui(ui, gf, ID_EXT_ACCT_BTN, &anchor)) {
        ui->ext_acct_popover_open = false;
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_ACCOUNT);
    } else if (ui->ext_acct_popover_open) {
        const mzt_ext_info *aext = mzt_pick_browsable_ext(ipc);
        char pop_conn[96] = "";
        bool has_sign_out = false;
        if (ipc != NULL && ipc->conn == MZT_CONN_CONNECTED && aext != NULL) {
            (void)mzt_ext_active_account_info(ipc, aext, pop_conn, sizeof(pop_conn), NULL,
                                              NULL, 0U, NULL, 0U, NULL, 0U, NULL, 0U);
            for (int ci = 0; ci < aext->connection_count; ++ci) {
                if (aext->connections[ci].connected && !aext->connections[ci].retired) {
                    has_sign_out = true;
                    break;
                }
            }
        }
        bool accts_match = (ipc != NULL && (ipc->ext_accounts_ext_id[0] == '\0' || aext == NULL ||
                                            strcmp(ipc->ext_accounts_ext_id, aext->id) == 0));
        size_t acnt = (ipc != NULL && accts_match) ? ipc->ext_account_count : 0U;
        float pw = 256.0f;
        float row_h = 38.0f;
        float footer_h = has_sign_out ? 56.0f : 28.0f;
        float ph = 8.0f + (float)(acnt > 0U ? acnt : 1U) * row_h + 9.0f + footer_h;
        float max_ph = vh - (anchor.y + anchor.height + 16.0f);
        if (max_ph < 120.0f) max_ph = 120.0f;
        float content_h = ph;
        if (ph > max_ph) ph = max_ph;
        float px = anchor.x + anchor.width - pw;
        if (px < 6.0f) px = 6.0f;
        if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
        float py = anchor.y + anchor.height + 4.0f;
        ph = fminf(ph, fmaxf(1.0f, vh - 12.0f));
        py = fmaxf(6.0f, fminf(py, vh - 6.0f - ph));
        gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
        ui->popup_ext_acct_rect = (mzt_popup_rect){px, py, pw, ph, true};

        mzt_emit_shadow(ui, ID_EXT_ACCT_BTN, &pb, 6.0f, 14.0f, 3.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_EXT_ACCT_BTN, &pb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_EXT_ACCT_BTN, &pb, 6.0f, 1.0f, th->border_subtle, 0U);
        float content_y = py - popup_scroll_offset(ui, MZT_POPUP_SCROLL_EXT_ACCOUNT, content_h, ph);

        uint16_t aclip = mzt_push_clip(ui, &pb);
        float cy = content_y + 4.0f;
        if (acnt == 0U) {
            gishur_box eb = {px + 12.0f, cy, pw - 24.0f, row_h, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_EXT_ACCT_BTN, &eb, "No signed-in accounts", STYLE_SMALL, th->text_muted,
                          false, false, aclip);
            cy += row_h;
        } else {
            const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : ipc->ext_active_id;
            for (size_t ai = 0U; ai < acnt; ++ai) {
                if (cy + row_h <= py || cy >= py + ph) {
                    cy += row_h;
                    continue;
                }
                const mzt_ext_account *acc = &ipc->ext_accounts[ai];
                gishur_box ib = {px + 4.0f, cy, pw - 8.0f, row_h, gishur_attach_idx_invalid(), 0U};
                bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib);
                if (hov) mzt_emit_fill(ui, ID_EXT_ACCT_BTN, &ib, 4.0f, th->accent, aclip);
                else if (acc->active) mzt_emit_fill(ui, ID_EXT_ACCT_BTN, &ib, 4.0f, th->btn_normal, aclip);

                gishur_box avb = {ib.x + 8.0f, floorf(ib.y + (ib.height - 24.0f) * 0.5f),
                                  24.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                emit_circular_avatar(ui, ipc, ID_EXT_ACCT_BTN, &avb, eid, pop_conn,
                                     acc->avatar_ref, acc->avatar_sha256,
                                     acc->label, acc->handle, acc->active && !hov, hov, aclip);

                const char *albl = acc->label[0] ? acc->label : (acc->handle[0] ? acc->handle : acc->id);
                bool has_sub = (acc->handle[0] != '\0' && strcmp(acc->handle, albl) != 0);
                float text_x = ib.x + 40.0f;
                float text_w = ib.width - 40.0f - (acc->active ? 24.0f : 10.0f);
                if (text_w < 20.0f) text_w = 20.0f;
                if (has_sub) {
                    gishur_box lb1 = {text_x, ib.y + 4.0f, text_w, 16.0f, gishur_attach_idx_invalid(), 0U};
                    gishur_box lb2 = {text_x, ib.y + 19.0f, text_w, 14.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_EXT_ACCT_BTN, &lb1, albl, acc->active ? STYLE_SMALL_BOLD : STYLE_SMALL,
                                  hov ? th->text_on_accent : th->text_primary, false, false, aclip);
                    mzt_emit_text(ui, ID_EXT_ACCT_BTN, &lb2, acc->handle, STYLE_CAPTION,
                                  hov ? th->text_on_accent : th->text_muted, false, false, aclip);
                } else {
                    gishur_box lb = {text_x, ib.y, text_w, ib.height, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_EXT_ACCT_BTN, &lb, albl, acc->active ? STYLE_SMALL_BOLD : STYLE_SMALL,
                                  hov ? th->text_on_accent : th->text_primary, false, false, aclip);
                }
                if (acc->active) {
                    mzt_emit_image_xywh(ui, ID_EXT_ACCT_BTN, MZT_IMG_CHECK,
                                        ib.x + ib.width - 20.0f, floorf(ib.y + (ib.height - 12.0f) * 0.5f),
                                        12.0f, 12.0f, 0.0f, hov ? th->text_on_accent : th->accent, aclip);
                }
                cy += row_h;
            }
        }
        mzt_emit_fill_xywh(ui, ID_EXT_ACCT_BTN, px + 6.0f, cy + 4.0f, pw - 12.0f, 1.0f,
                           0.0f, th->hairline_dark, aclip);
        cy += 9.0f;
        gishur_box mb = {px + 4.0f, cy, pw - 8.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        bool mhov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &mb);
        if (mhov) mzt_emit_fill(ui, ID_EXT_ACCT_BTN, &mb, 4.0f, th->accent, aclip);
        gishur_box mlb = {mb.x + 12.0f, mb.y, mb.width - 20.0f, mb.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_EXT_ACCT_BTN, &mlb, "Manage accounts", STYLE_SMALL,
                      mhov ? th->text_on_accent : th->text_primary, false, false, aclip);
        cy += 28.0f;
        if (has_sign_out) {
            gishur_box sb = {px + 4.0f, cy, pw - 8.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            bool shov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &sb);
            if (shov) mzt_emit_fill(ui, ID_EXT_ACCT_BTN, &sb, 4.0f, th->accent, aclip);
            gishur_box slb = {sb.x + 12.0f, sb.y, sb.width - 20.0f, sb.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_EXT_ACCT_BTN, &slb, "Sign out", STYLE_SMALL,
                          shov ? th->text_on_accent : th->text_primary, false, false, aclip);
        }
    }

    /* 2c. Extensions Destination Strip Overflow Popover */
    if (ui->ext_dest_overflow_open) {
        bool has_anchor = (ui->ext_dest_overflow_btn_box.width > 0.0f &&
                           (anchor = ui->ext_dest_overflow_btn_box, true)) ||
                          mzt_find_box_ui(ui, gf, ID_EXT_DEST_BAR, &anchor);
        int rem = ui->ext_dest_overflow_count;
        if (rem <= 0 || !has_anchor) {
            ui->ext_dest_overflow_open = false;
            mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_DEST);
        } else {
            const mzt_ext_info *aext = mzt_pick_browsable_ext(ipc);
            static const struct { const char *id; const char *lbl; } demo_dests[7] = {
                {"home", "Home"}, {"mixes", "Mixes & Radio"}, {"explore", "Explore"},
                {"library", "Library"}, {"playlists", "Playlists"},
                {"liked", "Liked Songs"}, {"history", "History"},
            };
            float pw = 184.0f;
            float ph = 8.0f + (float)rem * 26.0f;
            float max_ph = vh - (anchor.y + anchor.height + 16.0f);
            if (max_ph < 80.0f) max_ph = 80.0f;
            float content_h = ph;
            if (ph > max_ph) ph = max_ph;
            float px = anchor.x + anchor.width - pw;
            if (px < 6.0f) px = 6.0f;
            if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
            float py = anchor.y + anchor.height + 4.0f;
            ph = fminf(ph, fmaxf(1.0f, vh - 12.0f));
            py = fmaxf(6.0f, fminf(py, vh - 6.0f - ph));
            gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
            ui->popup_ext_dest_overflow_rect = (mzt_popup_rect){px, py, pw, ph, true};

            mzt_emit_shadow(ui, ID_EXT_DEST_BAR, &pb, 6.0f, 14.0f, 3.0f, th->shadow_soft, 0U);
            mzt_emit_fill(ui, ID_EXT_DEST_BAR, &pb, 6.0f, th->popup_bg, 0U);
            mzt_emit_border(ui, ID_EXT_DEST_BAR, &pb, 6.0f, 1.0f, th->border_subtle, 0U);
            float content_y = py - popup_scroll_offset(ui, MZT_POPUP_SCROLL_EXT_DEST, content_h, ph);
            uint16_t oclip = mzt_push_clip(ui, &pb);
            float cy = content_y + 4.0f;
            for (int oi = 0; oi < rem; ++oi) {
                int di = ui->ext_dest_overflow_ids[oi];
                bool use_live_d = (aext != NULL && aext->destination_count > 0 && di >= 0 && di < aext->destination_count);
                const char *dlbl = use_live_d ? aext->destinations[di].label : demo_dests[di % 7].lbl;
                const char *did = use_live_d ? aext->destinations[di].id : demo_dests[di % 7].id;
                gishur_box ib = {px + 4.0f, cy, pw - 8.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                bool act = (ui->ext_active_dest[0] != '\0')
                    ? (strcasecmp(ui->ext_active_dest, did) == 0)
                    : (ui->ext_subtab == di);
                bool hov = ui->menu_cursor.owner == MZT_OVERLAY_EXT_DEST
                    ? ui->menu_cursor.row == oi : mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib);
                if (hov) mzt_emit_fill(ui, ID_EXT_DEST_BAR, &ib, 4.0f, th->accent, oclip);
                else if (act) mzt_emit_fill(ui, ID_EXT_DEST_BAR, &ib, 4.0f, th->tab_active_bg, oclip);
                gishur_box lb = {ib.x + 12.0f, ib.y, ib.width - 20.0f, ib.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_EXT_DEST_BAR, &lb, dlbl,
                              act ? STYLE_SMALL_BOLD : STYLE_SMALL,
                              hov ? th->text_on_accent : (act ? th->tab_active_text : th->text_primary),
                              false, false, oclip);
                cy += 26.0f;
            }
        }
    }

    /* 3. PlayerBar Volume Vertical Slider Popover (36x120, matching 09-playerbar-volume.png!) */
    if (ui->volume_popover_open && mzt_ui_shows_player_volume(ipc) &&
        mzt_find_box_ui(ui, gf, ID_BTN_VOL_ICON, &anchor)) {
        float pw = 36.0f, ph = 120.0f;
        float px = floorf(anchor.x + (anchor.width - pw) * 0.5f);
        float py = anchor.y + anchor.height + 2.0f;
        if (py + ph > vh - 6.0f) py = anchor.y - ph - 4.0f;
        gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
        ui->popup_vol_rect = (mzt_popup_rect){px, py, pw, ph, true};
        ui->popup_vol_slider_rect = (mzt_popup_rect){px + 8.0f, py + 12.0f, pw - 16.0f, ph - 24.0f, true};

        mzt_emit_shadow(ui, ID_BTN_VOL_ICON, &pb, 6.0f, 14.0f, 3.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_BTN_VOL_ICON, &pb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_BTN_VOL_ICON, &pb, 6.0f, 1.0f, th->border_subtle, 0U);

        double vol_pct = (ipc->conn == MZT_CONN_CONNECTED || ipc->conn == MZT_CONN_DEMO)
            ? ipc->volume_percent : ui->volume_numeric.value;
        float frac = (float)(vol_pct / 100.0);
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;

        float tx = floorf(px + (pw - 4.0f) * 0.5f);
        float ty0 = py + 14.0f;
        float th_len = ph - 28.0f;
        mzt_emit_fill_xywh(ui, ID_BTN_VOL_ICON, tx, ty0, 4.0f, th_len, 2.0f, th->slider_trough, 0U);
        float fill_h = th_len * frac;
        if (fill_h > 0.5f) {
            mzt_emit_fill_xywh(ui, ID_BTN_VOL_ICON, tx, ty0 + th_len - fill_h, 4.0f, fill_h,
                               2.0f, th->seek_fill, 0U);
        }
        float ksz = 14.0f;
        float kx = floorf(px + (pw - ksz) * 0.5f);
        float ky = ty0 + th_len - fill_h - ksz * 0.5f;
        mzt_emit_fill_xywh(ui, ID_BTN_VOL_ICON, kx, ky, ksz, ksz, ksz * 0.5f, th->slider_knob, 0U);
        mzt_emit_border_xywh(ui, ID_BTN_VOL_ICON, kx, ky, ksz, ksz, ksz * 0.5f, 1.0f, th->slider_knob_border, 0U);
    }

    /* 4. PlayerBar [Heart | v] Preference Menu Popup */
    if (ui->heart_menu_open && mzt_find_box_ui(ui, gf, ID_PB_FAV_BTN, &anchor)) {
        static const char *const pref_items[3] = {"Like", "Dislike", "Clear preference"};
        float pw = 146.0f, ph = 8.0f + 3.0f * 26.0f;
        float px = anchor.x;
        float py = anchor.y + anchor.height + 2.0f;
        if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
        if (py + ph > vh - 6.0f) py = fmaxf(4.0f, anchor.y - ph - 2.0f);
        gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
        ui->popup_heart_rect = (mzt_popup_rect){px, py, pw, ph, true};

        mzt_emit_shadow(ui, ID_PB_FAV_BTN, &pb, 6.0f, 14.0f, 3.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_PB_FAV_BTN, &pb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_PB_FAV_BTN, &pb, 6.0f, 1.0f, th->border_subtle, 0U);

        for (int i = 0; i < 3; ++i) {
            gishur_box ib = {px + 4.0f, py + 4.0f + (float)i * 26.0f, pw - 8.0f, 26.0f,
                             gishur_attach_idx_invalid(), 0U};
            bool hov = ui->menu_cursor.owner == MZT_OVERLAY_HEART
                ? ui->menu_cursor.row == i : mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib);
            if (hov) mzt_emit_fill(ui, ID_PB_FAV_BTN, &ib, 4.0f, th->accent, 0U);
            gishur_box lb = {ib.x + 12.0f, ib.y, ib.width - 20.0f, ib.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_PB_FAV_BTN, &lb, pref_items[i], STYLE_SMALL,
                          hov ? th->text_on_accent : th->text_primary, false, false, 0U);
        }
    }

    /* 5b. Library Artists Floating Corner Popover (8 grouping modes + counts + Filter shortcut) */
    ui->popup_group_by_rect.visible = false;
    if (ui->group_by_dropdown_open && ui->last_as_corner_box.width > 1.0f) {
        anchor = ui->last_as_corner_box;
        static const char *const gkeys[8] = {
            "album_artist", "track_artist", "genre", "label", "year", "directory", "rating", "unrated"
        };
        float pw = 204.0f;
        float ph = 8.0f + 20.0f + 8.0f * 24.0f + 9.0f + 24.0f + 24.0f;
        float content_h = ph;
        float px = anchor.x + anchor.width - pw;
        if (px < 6.0f) px = anchor.x;
        if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
        float py = anchor.y + anchor.height + 4.0f;
        if (py + ph > vh - 6.0f) py = anchor.y - ph - 4.0f;
        ph = fminf(ph, fmaxf(1.0f, vh - 12.0f));
        py = fmaxf(6.0f, fminf(py, vh - 6.0f - ph));
        gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
        ui->popup_group_by_rect = (mzt_popup_rect){px, py, pw, ph, true};
        mzt_emit_shadow(ui, ID_AS_CORNER_BTN, &pb, 6.0f, 16.0f, 4.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_AS_CORNER_BTN, &pb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_AS_CORNER_BTN, &pb, 6.0f, 1.0f, th->border_subtle, 0U);
        uint16_t pclip = mzt_push_clip(ui, &pb);
        float content_y = py - popup_scroll_offset(ui, MZT_POPUP_SCROLL_GROUP_BY, content_h, ph);

        float cy = content_y + 4.0f;
        gishur_box hdb = {px + 10.0f, cy, pw - 20.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_AS_CORNER_BTN, &hdb, "Group by", STYLE_CAPTION, th->text_muted, false, false, pclip);
        cy += 20.0f;

        const char *cur_gm = ui->layout.artists_group_by[0] ? ui->layout.artists_group_by : "album_artist";
        for (int i = 0; i < 8; ++i) {
            gishur_box ib = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib);
            bool act = (strcmp(cur_gm, gkeys[i]) == 0) ||
                       (i == 0 && strcmp(cur_gm, "album_artist_combined") == 0) ||
                       (i == 1 && strcmp(cur_gm, "artist") == 0);
            if (hov) mzt_emit_fill(ui, ID_AS_CORNER_BTN, &ib, 4.0f, th->accent, pclip);
            if (act) {
                mzt_emit_image_xywh(ui, ID_AS_CORNER_BTN, MZT_IMG_CHECK, ib.x + 6.0f, ib.y + 6.0f,
                                    12.0f, 12.0f, 0.0f, hov ? th->text_on_accent : th->accent, pclip);
            }
            gishur_box lb = {ib.x + 24.0f, ib.y, ib.width - 28.0f, ib.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_AS_CORNER_BTN, &lb, mzt_group_mode_label(gkeys[i]),
                          act ? STYLE_SMALL_BOLD : STYLE_SMALL,
                          hov ? th->text_on_accent : th->text_primary, false, false, pclip);
            cy += 24.0f;
        }
        mzt_emit_fill_xywh(ui, ID_AS_CORNER_BTN, px + 8.0f, cy + 4.0f, pw - 16.0f, 1.0f, 0.0f, th->hairline_dark, pclip);
        cy += 9.0f;

        /* Row 8: Show album count */
        gishur_box cb = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        bool chov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
        if (chov) mzt_emit_fill(ui, ID_AS_CORNER_BTN, &cb, 4.0f, th->accent, pclip);
        if (ui->layout.artists_show_counts) {
            mzt_emit_image_xywh(ui, ID_AS_CORNER_BTN, MZT_IMG_CHECK, cb.x + 6.0f, cb.y + 6.0f,
                                12.0f, 12.0f, 0.0f, chov ? th->text_on_accent : th->accent, pclip);
        }
        gishur_box clb = {cb.x + 24.0f, cb.y, cb.width - 28.0f, cb.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_AS_CORNER_BTN, &clb, "Show counts", STYLE_SMALL,
                      chov ? th->text_on_accent : th->text_primary, false, false, pclip);
        cy += 24.0f;

        /* Row 9: Filter Artists (/) */
        gishur_box fb = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        bool fhov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &fb);
        if (fhov) mzt_emit_fill(ui, ID_AS_CORNER_BTN, &fb, 4.0f, th->accent, pclip);
        gishur_box flb = {fb.x + 10.0f, fb.y, fb.width - 40.0f, fb.height, gishur_attach_idx_invalid(), 0U};
        gishur_box fsc = {fb.x + fb.width - 30.0f, fb.y, 22.0f, fb.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_AS_CORNER_BTN, &flb, "Filter Artists...", STYLE_SMALL,
                      fhov ? th->text_on_accent : th->text_primary, false, false, pclip);
        mzt_emit_text(ui, ID_AS_CORNER_BTN, &fsc, "/", STYLE_MONO,
                      fhov ? th->text_on_accent : th->text_muted, false, true, pclip);
    }

    /* 5c. Library Albums Floating Corner Popover (Sort by 6 modes, Asc/Desc, Reverse groups, Alignment, Filter) */
    ui->popup_album_sort_rect.visible = false;
    if (ui->album_sort_dropdown_open && ui->last_album_corner_box.width > 1.0f) {
        anchor = ui->last_album_corner_box;
        static const char *const skeys[6] = {"artist", "year", "title", "added", "rating", "plays"};
        float pw = 210.0f;
        float ph = 8.0f + 20.0f + 6.0f * 24.0f + 9.0f + 2.0f * 24.0f + 9.0f + 20.0f + 24.0f + 9.0f + 24.0f;
        float content_h = ph;
        float px = anchor.x + anchor.width - pw;
        if (px < 6.0f) px = anchor.x;
        if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
        float py = anchor.y + anchor.height + 4.0f;
        if (py + ph > vh - 6.0f) py = anchor.y - ph - 4.0f;
        ph = fminf(ph, fmaxf(1.0f, vh - 12.0f));
        py = fmaxf(6.0f, fminf(py, vh - 6.0f - ph));
        gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
        ui->popup_album_sort_rect = (mzt_popup_rect){px, py, pw, ph, true};
        mzt_emit_shadow(ui, ID_ALBUM_CORNER_BTN, &pb, 6.0f, 16.0f, 4.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_ALBUM_CORNER_BTN, &pb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_ALBUM_CORNER_BTN, &pb, 6.0f, 1.0f, th->border_subtle, 0U);
        uint16_t pclip = mzt_push_clip(ui, &pb);
        float content_y = py - popup_scroll_offset(ui, MZT_POPUP_SCROLL_ALBUM_SORT, content_h, ph);

        float cy = content_y + 4.0f;
        gishur_box hdb = {px + 10.0f, cy, pw - 20.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ALBUM_CORNER_BTN, &hdb, "Sort by", STYLE_CAPTION, th->text_muted, false, false, pclip);
        cy += 20.0f;

        const char *cur_as = ui->layout.albums_sort[0] ? ui->layout.albums_sort : "year";
        for (int i = 0; i < 6; ++i) {
            gishur_box ib = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib);
            bool act = (strcmp(cur_as, skeys[i]) == 0) ||
                       (strcmp(skeys[i], "added") == 0 && strcmp(cur_as, "recent") == 0) ||
                       (strcmp(skeys[i], "plays") == 0 && (strcmp(cur_as, "track_count") == 0 || strcmp(cur_as, "tracks") == 0));
            if (hov) mzt_emit_fill(ui, ID_ALBUM_CORNER_BTN, &ib, 4.0f, th->accent, pclip);
            if (act) {
                mzt_emit_image_xywh(ui, ID_ALBUM_CORNER_BTN, MZT_IMG_CHECK, ib.x + 6.0f, ib.y + 6.0f,
                                    12.0f, 12.0f, 0.0f, hov ? th->text_on_accent : th->accent, pclip);
            }
            gishur_box lb = {ib.x + 24.0f, ib.y, ib.width - 28.0f, ib.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_ALBUM_CORNER_BTN, &lb, mzt_album_sort_label(skeys[i]),
                          act ? STYLE_SMALL_BOLD : STYLE_SMALL,
                          hov ? th->text_on_accent : th->text_primary, false, false, pclip);
            cy += 24.0f;
        }
        mzt_emit_fill_xywh(ui, ID_ALBUM_CORNER_BTN, px + 8.0f, cy + 4.0f, pw - 16.0f, 1.0f, 0.0f, th->hairline_dark, pclip);
        cy += 9.0f;

        /* Descending checkbox */
        gishur_box db = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        bool dhov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &db);
        if (dhov) mzt_emit_fill(ui, ID_ALBUM_CORNER_BTN, &db, 4.0f, th->accent, pclip);
        if (ui->layout.albums_sort_desc) {
            mzt_emit_image_xywh(ui, ID_ALBUM_CORNER_BTN, MZT_IMG_CHECK, db.x + 6.0f, db.y + 6.0f,
                                12.0f, 12.0f, 0.0f, dhov ? th->text_on_accent : th->accent, pclip);
        }
        gishur_box dlb = {db.x + 24.0f, db.y, db.width - 28.0f, db.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ALBUM_CORNER_BTN, &dlb, "Descending", STYLE_SMALL,
                      dhov ? th->text_on_accent : th->text_primary, false, false, pclip);
        cy += 24.0f;

        /* Reverse groups too checkbox (enabled when Descending) */
        gishur_box rb = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        bool rev_en = ui->layout.albums_sort_desc;
        bool rhov = rev_en && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
        if (rhov) mzt_emit_fill(ui, ID_ALBUM_CORNER_BTN, &rb, 4.0f, th->accent, pclip);
        if (ui->layout.albums_reverse_groups) {
            mzt_emit_image_xywh(ui, ID_ALBUM_CORNER_BTN, MZT_IMG_CHECK, rb.x + 6.0f, rb.y + 6.0f,
                                12.0f, 12.0f, 0.0f, rhov ? th->text_on_accent : (rev_en ? th->accent : th->text_muted), pclip);
        }
        gishur_box rlb = {rb.x + 24.0f, rb.y, rb.width - 28.0f, rb.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ALBUM_CORNER_BTN, &rlb, "Reverse groups too", STYLE_SMALL,
                      rhov ? th->text_on_accent : (rev_en ? th->text_primary : th->text_muted), false, false, pclip);
        cy += 24.0f;

        mzt_emit_fill_xywh(ui, ID_ALBUM_CORNER_BTN, px + 8.0f, cy + 4.0f, pw - 16.0f, 1.0f, 0.0f, th->hairline_dark, pclip);
        cy += 9.0f;

        /* Text alignment: Left | Center */
        gishur_box ah = {px + 10.0f, cy, pw - 20.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ALBUM_CORNER_BTN, &ah, "Text alignment", STYLE_CAPTION, th->text_muted, false, false, pclip);
        cy += 20.0f;
        bool is_left = (strcasecmp(ui->layout.albums_text_align, "left") == 0);
        gishur_box al_l = {px + 8.0f, cy + 1.0f, (pw - 22.0f) * 0.5f, 22.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box al_c = {al_l.x + al_l.width + 6.0f, cy + 1.0f, (pw - 22.0f) * 0.5f, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_kv_button(ui, ID_ALBUM_CORNER_BTN, &al_l, "Left", is_left, is_left,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &al_l), pclip);
        mzt_emit_kv_button(ui, ID_ALBUM_CORNER_BTN, &al_c, "Center", !is_left, !is_left,
                           mzt_point_in_box(ui->mouse_x, ui->mouse_y, &al_c), pclip);
        cy += 24.0f;

        mzt_emit_fill_xywh(ui, ID_ALBUM_CORNER_BTN, px + 8.0f, cy + 4.0f, pw - 16.0f, 1.0f, 0.0f, th->hairline_dark, pclip);
        cy += 9.0f;

        gishur_box fb = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        bool fhov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &fb);
        if (fhov) mzt_emit_fill(ui, ID_ALBUM_CORNER_BTN, &fb, 4.0f, th->accent, pclip);
        gishur_box flb = {fb.x + 10.0f, fb.y, fb.width - 40.0f, fb.height, gishur_attach_idx_invalid(), 0U};
        gishur_box fsc = {fb.x + fb.width - 30.0f, fb.y, 22.0f, fb.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_ALBUM_CORNER_BTN, &flb, "Filter Albums...", STYLE_SMALL,
                      fhov ? th->text_on_accent : th->text_primary, false, false, pclip);
        mzt_emit_text(ui, ID_ALBUM_CORNER_BTN, &fsc, "/", STYLE_MONO,
                      fhov ? th->text_on_accent : th->text_muted, false, true, pclip);
    }

    /* 5c2. Library Tracks Floating Corner Popover (Column visibility, responsive priority & Filter shortcut) */
    ui->popup_track_cols_rect.visible = false;
    if (ui->track_cols_popover_open && ui->last_track_corner_box.width > 1.0f) {
        anchor = ui->last_track_corner_box;
        int ccnt = ui->layout.track_cols.count;
        float pw = 224.0f;
        float ph = 8.0f + 20.0f + (float)ccnt * 24.0f + 9.0f + 24.0f + 24.0f;
        float content_h = ph;
        float px = anchor.x + anchor.width - pw;
        if (px < 6.0f) px = 6.0f;
        if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
        float py = anchor.y + anchor.height + 4.0f;
        if (py + ph > vh - 6.0f) py = anchor.y - ph - 4.0f;
        if (py < 6.0f) py = 6.0f;
        ph = fminf(ph, fmaxf(1.0f, vh - 12.0f));
        py = fmaxf(6.0f, fminf(py, vh - 6.0f - ph));
        gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
        ui->popup_track_cols_rect = (mzt_popup_rect){px, py, pw, ph, true};
        mzt_emit_shadow(ui, ID_TRACK_CORNER_BTN, &pb, 6.0f, 16.0f, 4.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_TRACK_CORNER_BTN, &pb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_TRACK_CORNER_BTN, &pb, 6.0f, 1.0f, th->border_subtle, 0U);
        uint16_t pclip = mzt_push_clip(ui, &pb);
        float content_y = py - popup_scroll_offset(ui, MZT_POPUP_SCROLL_TRACK_COLUMNS, content_h, ph);

        float cy = content_y + 4.0f;
        gishur_box hdb = {px + 10.0f, cy, pw - 20.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_TRACK_CORNER_BTN, &hdb, "Columns & Priority", STYLE_CAPTION, th->text_muted, false, false, pclip);
        cy += 20.0f;

        for (int i = 0; i < ccnt; ++i) {
            const mzt_col_spec *cs = &ui->layout.track_cols.cols[i];
            gishur_box ib = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib);
            if (hov) mzt_emit_fill(ui, ID_TRACK_CORNER_BTN, &ib, 4.0f, th->accent, pclip);
            if (cs->visible) {
                mzt_emit_image_xywh(ui, ID_TRACK_CORNER_BTN, MZT_IMG_CHECK, ib.x + 6.0f, ib.y + 6.0f,
                                    12.0f, 12.0f, 0.0f, hov ? th->text_on_accent : th->accent, pclip);
            }
            gishur_box lb = {ib.x + 24.0f, ib.y, ib.width - 84.0f, ib.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_TRACK_CORNER_BTN, &lb, cs->label[0] ? cs->label : cs->key, STYLE_SMALL,
                          hov ? th->text_on_accent : th->text_primary, false, false, pclip);
            const char *plbl = (cs->priority == MZT_COL_KEEP) ? "Keep"
                             : (cs->priority == MZT_COL_NORMAL ? "Normal" : "Early");
            gishur_box plb = {ib.x + ib.width - 54.0f, ib.y, 48.0f, ib.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_TRACK_CORNER_BTN, &plb, plbl, STYLE_CAPTION,
                          hov ? th->text_on_accent : th->text_muted, false, true, pclip);
            cy += 24.0f;
        }
        mzt_emit_fill_xywh(ui, ID_TRACK_CORNER_BTN, px + 8.0f, cy + 4.0f, pw - 16.0f, 1.0f, 0.0f, th->hairline_dark, pclip);
        cy += 9.0f;

        gishur_box ob = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        bool ohov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ob);
        if (ohov) mzt_emit_fill(ui, ID_TRACK_CORNER_BTN, &ob, 4.0f, th->accent, pclip);
        gishur_box olb = {ob.x + 10.0f, ob.y, ob.width - 16.0f, ob.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_TRACK_CORNER_BTN, &olb, "Responsive options...", STYLE_SMALL,
                      ohov ? th->text_on_accent : th->text_primary, false, false, pclip);
        cy += 24.0f;

        gishur_box fb = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        bool fhov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &fb);
        if (fhov) mzt_emit_fill(ui, ID_TRACK_CORNER_BTN, &fb, 4.0f, th->accent, pclip);
        gishur_box flb = {fb.x + 10.0f, fb.y, fb.width - 40.0f, fb.height, gishur_attach_idx_invalid(), 0U};
        gishur_box fsc = {fb.x + fb.width - 30.0f, fb.y, 22.0f, fb.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_TRACK_CORNER_BTN, &flb, "Filter Tracks...", STYLE_SMALL,
                      fhov ? th->text_on_accent : th->text_primary, false, false, pclip);
        mzt_emit_text(ui, ID_TRACK_CORNER_BTN, &fsc, "/", STYLE_MONO,
                      fhov ? th->text_on_accent : th->text_muted, false, true, pclip);
    }

    /* 5d. Files Root Selector uncapped dropdown */
    if (ui->files_root_dropdown_open && ui->view == MZT_VIEW_FILES &&
        mzt_find_box_ui(ui, gf, ID_FILES_BODY, &anchor)) {
        size_t rc = (ipc != NULL) ? ipc->files_root_count : 0U;
        bool has_home = (ipc != NULL && ipc->files_home_dir[0] != '\0');
        int total_r = (int)rc + (has_home ? 1 : 0);
        if (total_r == 0 && ipc && ipc->conn == MZT_CONN_DEMO) total_r = 2;
        int vis_r = total_r < 10 ? total_r : 10;
        float row_h_r = 24.0f;
        float pw = 290.0f, ph = 8.0f + (float)vis_r * row_h_r;
        ph = fminf(ph, vh - 12.0f);
        float px = anchor.x + 8.0f;
        float py = anchor.y + 2.0f;
        if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
        py = fmaxf(6.0f, fminf(py, vh - 6.0f - ph));
        gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
        ui->popup_files_root_rect = (mzt_popup_rect){px, py, pw, ph, true};
        mzt_emit_shadow(ui, ID_FILES_ROOT_BTN, &pb, 6.0f, 14.0f, 3.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_FILES_ROOT_BTN, &pb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_FILES_ROOT_BTN, &pb, 6.0f, 1.0f, th->border_subtle, 0U);

        double max_sc = (double)total_r * (double)row_h_r - (double)(ph - 8.0f);
        if (max_sc < 0.0) max_sc = 0.0;
        ui->files_root_max_scroll = max_sc;
        if (ui->menu_cursor.owner == MZT_OVERLAY_FILES_ROOT)
            ui->files_root_scroll_y = mzt_menu_reveal(ui->files_root_scroll_y, ui->menu_cursor.top, row_h_r, ph);
        if (ui->files_root_scroll_y < 0.0) ui->files_root_scroll_y = 0.0;
        if (ui->files_root_scroll_y > max_sc) ui->files_root_scroll_y = max_sc;

        gishur_box rvp = {px + 4.0f, py + 4.0f, pw - 8.0f, ph - 8.0f, gishur_attach_idx_invalid(), 0U};
        uint16_t rclip = mzt_push_clip(ui, &rvp);
        int first = (int)floor(ui->files_root_scroll_y / (double)row_h_r);
        for (int i = first; i < total_r; ++i) {
            float ry = rvp.y + (float)((double)i * (double)row_h_r - ui->files_root_scroll_y);
            if (ry >= rvp.y + rvp.height) break;
            const char *rpath = NULL;
            if (ipc != NULL && (rc > 0U || has_home)) {
                rpath = ((size_t)i < rc) ? ipc->files_roots[i] : ipc->files_home_dir;
            } else {
                rpath = (i == 0) ? "Library/music" : "/music";
            }
            gishur_box ib = {rvp.x, ry, rvp.width, row_h_r, gishur_attach_idx_invalid(), 0U};
            bool hov = ui->menu_cursor.owner == MZT_OVERLAY_FILES_ROOT
                ? ui->menu_cursor.row == i
                : mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rvp) && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib);
            bool act = (rpath != NULL && strcmp(ui->files_current_path, rpath) == 0);
            if (hov) mzt_emit_fill(ui, ID_FILES_ROOT_BTN, &ib, 4.0f, th->accent, rclip);
            gishur_box lb = {ib.x + 8.0f, ib.y, ib.width - 16.0f, ib.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_FILES_ROOT_BTN, &lb, rpath != NULL ? rpath : "",
                          act ? STYLE_SMALL_BOLD : STYLE_SMALL,
                          hov ? th->text_on_accent : th->text_primary, false, false, rclip);
        }
    }

    /* 6. Local Modals (Customize Tabs, Album Art Resolution, About, Add to Playlist, Queue Diff, History/Scrobblers Modal) */
    emit_active_modal(ui, ipc, vw, vh);

    /* 6b. Multi-select Listening History Destination popover (drawn over both History view and Scrobbling modal) */
    if (ui->hist_dest_popover_open) {
        int dcnt = (ipc != NULL) ? (int)ipc->scrobbler_count : 0;
        float pw = 216.0f;
        float ph = 8.0f + 24.0f + 9.0f + (float)(dcnt > 0 ? dcnt : 1) * 24.0f;
        float content_h = ph;
        float px = ui->popup_hist_dest_rect.x;
        float py = ui->popup_hist_dest_rect.y;
        if (px + pw > vw - 6.0f) px = vw - pw - 6.0f;
        if (py + ph > vh - 6.0f) py = vh - ph - 6.0f;
        if (px < 6.0f) px = 6.0f;
        if (py < 6.0f) py = 6.0f;
        ph = fminf(ph, fmaxf(1.0f, vh - 12.0f));
        py = fmaxf(6.0f, fminf(py, vh - 6.0f - ph));
        gishur_box pb = {px, py, pw, ph, gishur_attach_idx_invalid(), 0U};
        ui->popup_hist_dest_rect = (mzt_popup_rect){px, py, pw, ph, true};
        mzt_emit_shadow(ui, ID_HIST_DEST_BTN, &pb, 6.0f, 16.0f, 4.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_HIST_DEST_BTN, &pb, 6.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_HIST_DEST_BTN, &pb, 6.0f, 1.0f, th->border_subtle, 0U);
        uint16_t pclip = mzt_push_clip(ui, &pb);
        float content_y = py - popup_scroll_offset(ui, MZT_POPUP_SCROLL_HISTORY_DEST, content_h, ph);

        float cy = content_y + 4.0f;
        gishur_box ab = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        bool ahov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ab);
        if (ahov) mzt_emit_fill(ui, ID_HIST_DEST_BTN, &ab, 4.0f, th->accent, pclip);
        const mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
        if (pane == NULL || pane->destination_count == 0) {
            mzt_emit_image_xywh(ui, ID_HIST_DEST_BTN, MZT_IMG_CHECK, ab.x + 6.0f, ab.y + 6.0f,
                                12.0f, 12.0f, 0.0f, ahov ? th->text_on_accent : th->accent, pclip);
        }
        gishur_box alb = {ab.x + 24.0f, ab.y, ab.width - 28.0f, ab.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_HIST_DEST_BTN, &alb, "Show all destinations", STYLE_SMALL_BOLD,
                      ahov ? th->text_on_accent : th->text_primary, false, false, pclip);
        cy += 24.0f;
        mzt_emit_fill_xywh(ui, ID_HIST_DEST_BTN, px + 8.0f, cy + 4.0f, pw - 16.0f, 1.0f, 0.0f, th->hairline_dark, pclip);
        cy += 9.0f;

        for (int i = 0; i < dcnt; ++i) {
            const mzt_scrobbler_dest *sd = &ipc->scrobblers[i];
            gishur_box ib = {px + 4.0f, cy, pw - 8.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ib);
            bool chk = mzt_hist_dest_is_selected(ui, sd->id);
            if (hov) mzt_emit_fill(ui, ID_HIST_DEST_BTN, &ib, 4.0f, th->accent, pclip);
            if (chk) {
                mzt_emit_image_xywh(ui, ID_HIST_DEST_BTN, MZT_IMG_CHECK, ib.x + 6.0f, ib.y + 6.0f,
                                    12.0f, 12.0f, 0.0f, hov ? th->text_on_accent : th->accent, pclip);
            }
            gishur_box lb = {ib.x + 24.0f, ib.y, ib.width - 28.0f, ib.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_HIST_DEST_BTN, &lb, sd->name[0] ? sd->name : sd->id, STYLE_SMALL,
                          hov ? th->text_on_accent : th->text_primary, false, false, pclip);
            cy += 24.0f;
        }
        if (dcnt == 0) {
            gishur_box nb = {px + 10.0f, cy, pw - 20.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_HIST_DEST_BTN, &nb, "No scrobblers configured", STYLE_CAPTION, th->text_muted, false, false, pclip);
        }
    } else {
        ui->popup_hist_dest_rect.visible = false;
    }

    /* 7. Anchored Right-Click Context Menu */
    mzt_ctx_sync_track_flags(ui, ipc);
    emit_context_menu(ui, ipc, vw, vh);
    if (!ui->drop.collecting && !ui->drop_notice) emit_status_notice_toast(ui, ipc, vw, vh);
}

static const char *build_effective_group_mode(const mzt_ui *ui) {
    if (ui != NULL && ui->layout.artists_group_by[0] != '\0') {
        return ui->layout.artists_group_by;
    }
    switch (ui != NULL ? ui->sidebar_tab : MZT_SIDEBAR_ARTISTS) {
    case MZT_SIDEBAR_GENRES: return "genre";
    case MZT_SIDEBAR_YEARS:  return "year";
    default:                 return "album_artist";
    }
}

static bool push_pl_sb_entry(mzt_ui *ui, mzt_pl_sb_kind kind, int index, int64_t id, int count,
                             const char *label, const char *subtitle, const char *key) {
    if (!mzt_ui_ensure_pl_sb_entries(ui, ui->pl_sb_count + 1)) return false;
    mzt_pl_sb_entry *e = &ui->pl_sb_entries[ui->pl_sb_count++];
    /* A list refresh or fold must never transfer a selection to a different identity. */
    if (e->selected &&
        (e->kind != kind || e->playlist_id != id || strcmp(e->key, key) != 0)) {
        mzt_pl_sb_sel_clear(ui);
        ui->pl_sb_sel_anchor = -1;
    }
    e->playlist_id = id;
    e->kind = kind;
    e->index = index;
    e->count = count;
    cat_copy(e->label, sizeof(e->label), label != NULL ? label : "");
    cat_copy(e->subtitle, sizeof(e->subtitle), subtitle != NULL ? subtitle : "");
    cat_copy(e->key, sizeof(e->key), key != NULL ? key : "");
    return true;
}

static void playlist_date(char *out, size_t cap, const char *pattern, int64_t timestamp) {
    out[0] = '\0';
    if (timestamp <= 0) return;
    time_t ts = (time_t)(timestamp > 100000000000LL ? timestamp / 1000LL : timestamp);
    struct tm calendar;
    if (localtime_r(&ts, &calendar) && !strftime(out, cap, pattern, &calendar)) out[0] = '\0';
}

#include "ui_observed_build.inc"

static float build_playlists_sidebar_entries(mzt_ui *ui, const mzt_ipc_state *ipc,
                                             bool use_ipc_lists, float sb_h, float row_pitch) {
    ui->pl_sb_count = 0;
    int user_cnt = 0;
    const mzt_playlist_subtitle mode = ui->layout.playlist_subtitle;
    char pattern[MZT_PL_PATTERN_CAP];
    if (!mzt_playlist_date_pattern(ui->layout.playlist_date_format, pattern))
        strcpy(pattern, "%Y-%m-%d %H:%M");
    char sub[sizeof(ui->pl_sb_entries->subtitle)];

    if (use_ipc_lists) {
        for (size_t i = 0U; i < ipc->playlist_count; ++i) {
            const mzt_playlist_info *pl = &ipc->playlists[i];
            sub[0] = '\0';
            if (mode == MZT_PL_CLASSIC) {
                char date[sizeof(sub) - 32U];
                playlist_date(date, sizeof(date), pattern, pl->updated_at);
                snprintf(sub, sizeof(sub), "%d tracks%s%s", pl->track_count, date[0] ? " · " : "", date);
            } else if (mode == MZT_PL_COMMENT) {
                SDL_utf8strlcpy(sub, mzt_comment_str(pl->comment), sizeof(sub));
                for (char *p = sub; *p; ++p) if ((unsigned char)*p < ' ') *p = ' ';
            } else if (mode == MZT_PL_MODIFIED || mode == MZT_PL_CREATED) {
                playlist_date(sub, sizeof(sub), pattern, mode == MZT_PL_MODIFIED ? pl->updated_at : pl->created_at);
            }
            if (!push_pl_sb_entry(ui, MZT_PL_SB_PLAYLIST, (int)i, pl->id, pl->track_count,
                                  pl->name, sub, pl->core_id)) {
                break;
            }
            user_cnt++;
        }
    } else {
        for (int i = 0; i < 5; ++i) {
            const mzt_playlist_def *pl = &DEMO_PLAYLISTS[i];
            sub[0] = '\0';
            if (mode == MZT_PL_CLASSIC) {
                snprintf(sub, sizeof(sub), "%d tracks%s%.10s", pl->count, pl->iso_date ? " · " : "",
                         pl->iso_date ? pl->iso_date : "");
            } else if (mode == MZT_PL_MODIFIED && pl->iso_date) {
                struct tm calendar = {.tm_isdst = -1};
                if (strptime(pl->iso_date, "%Y-%m-%dT%H:%M:%S", &calendar))
                    playlist_date(sub, sizeof(sub), pattern, (int64_t)mktime(&calendar));
            }
            if (!push_pl_sb_entry(ui, MZT_PL_SB_PLAYLIST, i, 0, DEMO_PLAYLISTS[i].count,
                                  DEMO_PLAYLISTS[i].name, sub, "")) {
                break;
            }
            user_cnt++;
        }
    }

    if (use_ipc_lists) {
        /* Hold observed playlists until local playlists settle so they never jump down on arrival. */
        if (ipc->playlists_loaded || ipc->read_failures[MZT_READ_SCOPE_PLAYLISTS].failed_request != 0ULL) {
            observed_sidebar(ui, ipc);
            user_cnt = ui->pl_sb_count;
        } else {
            user_cnt = 8;
        }
    }
    static const char *const group_titles[3] = {"Saved queues", "Auto-saved", "Radio sessions"};
    int group_cnt[3] = {0, 0, 0};
    if (use_ipc_lists) {
        for (size_t s = 0U; s < ipc->snapshot_count; ++s) {
            int g = mzt_snapshot_group_index(ipc->snapshots[s].kind);
            if (g >= 0 && g < 3) group_cnt[g]++;
        }
    } else {
        /* Demo snapshots across all 3 drawer groups */
        group_cnt[0] = 2;
        group_cnt[1] = 2;
        group_cnt[2] = 1;
    }

    int drawer_rows = 0;
    for (int g = 0; g < 3; ++g) {
        if (group_cnt[g] > 0) {
            drawer_rows++;
            if (ui->saved_queue_group_open[g]) drawer_rows += group_cnt[g];
        }
    }

    float spacer_h = 0.0f;
    bool holding_loading_sb = use_ipc_lists && !ipc->playlists_loaded &&
        ipc->read_failures[MZT_READ_SCOPE_PLAYLISTS].failed_request == 0ULL;
    if (drawer_rows > 0) {
        float natural_h = (float)(user_cnt + drawer_rows) * row_pitch;
        if (natural_h < sb_h - 4.0f) {
            spacer_h = sb_h - natural_h;
        }
        if (holding_loading_sb) {
            /* Reserve the actual vertical band occupied by the 8 loading skeleton rows
             * so early queue snapshots never overlap the loading skeletons. */
            spacer_h += (float)user_cnt * row_pitch;
        }
        if (spacer_h > 0.0f) {
            (void)push_pl_sb_entry(ui, MZT_PL_SB_SPACER, 0, 0, (int)spacer_h, "", "", "");
        }
    }

    if (use_ipc_lists) {
        for (int g = 0; g < 3; ++g) {
            if (group_cnt[g] <= 0) continue;
            (void)push_pl_sb_entry(ui, MZT_PL_SB_GROUP_HDR, g, 0, group_cnt[g], group_titles[g], "", "");
            if (!ui->saved_queue_group_open[g]) continue;
            for (size_t s = 0U; s < ipc->snapshot_count; ++s) {
                if (mzt_snapshot_group_index(ipc->snapshots[s].kind) != g) continue;
                sub[0] = '\0';
                if (mode == MZT_PL_CLASSIC)
                    snprintf(sub, sizeof(sub), "%d tracks · %s", ipc->snapshots[s].track_count, ipc->snapshots[s].kind);
                else if (mode == MZT_PL_MODIFIED || mode == MZT_PL_CREATED)
                    playlist_date(sub, sizeof(sub), pattern, ipc->snapshots[s].saved_at);
                (void)push_pl_sb_entry(ui, MZT_PL_SB_SNAPSHOT, (int)s, 0, ipc->snapshots[s].track_count,
                                       ipc->snapshots[s].name, sub, ipc->snapshots[s].key);
            }
        }
    } else {
        static const struct {
            int group;
            const char *name;
            const char *kind;
            const char *key;
            int tracks;
        } demo_snaps[5] = {
            {0, "Evening Session", "saved", "demo-snap-saved-1", 16},
            {0, "Reference Vinyl Queue", "saved", "demo-snap-saved-2", 12},
            {1, "Auto-saved (prev)", "backlog", "demo-snap-auto-1", 14},
            {1, "Auto-saved (regular)", "regular", "demo-snap-auto-2", 10},
            {2, "Miles Davis Radio", "radio", "demo-snap-radio-1", 20},
        };
        for (int g = 0; g < 3; ++g) {
            if (group_cnt[g] <= 0) continue;
            (void)push_pl_sb_entry(ui, MZT_PL_SB_GROUP_HDR, g, 0, group_cnt[g], group_titles[g], "", "");
            if (!ui->saved_queue_group_open[g]) continue;
            for (int s = 0; s < 5; ++s) {
                if (demo_snaps[s].group != g) continue;
                sub[0] = '\0';
                if (mode == MZT_PL_CLASSIC)
                    snprintf(sub, sizeof(sub), "%d tracks · %s", demo_snaps[s].tracks, demo_snaps[s].kind);
                (void)push_pl_sb_entry(ui, MZT_PL_SB_SNAPSHOT, s, 0, demo_snaps[s].tracks,
                                       demo_snaps[s].name, sub, demo_snaps[s].key);
            }
        }
    }

    for (int i = 0; i < ui->pl_sb_sel_count; ++i) {
        if (ui->pl_sb_sel_rows[i] >= ui->pl_sb_count) {
            mzt_pl_sb_sel_clear(ui);
            ui->pl_sb_sel_anchor = -1;
            break;
        }
    }
    int focus = -1;
    for (int i = 0; i < ui->pl_sb_count; ++i) {
        const mzt_pl_sb_entry *entry = &ui->pl_sb_entries[i];
        if (ui->observed.id[0]) {
            if (entry->kind != MZT_PL_SB_OBSERVED || strcmp(entry->key, ui->observed.id)) continue;
            focus = i;
            break;
        }
        if (!mzt_pl_sb_selectable(entry) || (entry->kind == MZT_PL_SB_SNAPSHOT) != ui->selected_is_snapshot)
            continue;
        const char *key = ui->selected_is_snapshot ? ui->selected_snapshot_key : ui->selected_playlist_core_id;
        if (key[0] ? strcmp(key, entry->key) == 0 :
            ui->selected_playlist_id ? ui->selected_playlist_id == entry->playlist_id :
            ui->selected_playlist == entry->index) {
            focus = i;
            break;
        }
    }
    if (ui->pl_sb_focus_row != focus) {
        ui->pl_sb_focus_row = ui->pl_sb_sel_anchor = focus;
        if (focus >= 0 && ui->pl_sb_sel_count == 0) mzt_pl_sb_sel_click(ui, focus, false, false);
    }
    if (!ui->observed.id[0] && focus >= 0 && use_ipc_lists && !ui->playlist_restore_pending) {
        const mzt_pl_sb_entry *entry = &ui->pl_sb_entries[focus];
        if (ui->selected_playlist != entry->index ||
            (!ui->selected_is_snapshot && !ui->selected_playlist_core_id[0] && !ui->selected_playlist_id))
            mzt_ui_select_playlist(ui, ipc, entry->index, ui->selected_is_snapshot ? entry->key : NULL);
    }
    return spacer_h;
}

static gishur_attach_idx mzt_attach_scroll_y(gishur_ctx *ctx, float frac_y) {
    if (ctx == NULL || !isfinite(frac_y) || frac_y < 0.0f) frac_y = 0.0f;
    gishur_attach att;
    memset(&att, 0, sizeof(att));
    att.kind = GISHUR_ATTACH_CLIP_SCROLL;
    att.flags = GISHUR_SCROLL_CLIP_Y;
    att.topology = gishur_topology_empty();
    att.data.scroll.scroll_x = 0.0f;
    att.data.scroll.scroll_y = frac_y;
    gishur_attach_idx idx = gishur_attach_idx_invalid();
    if (gishur_attach_push(ctx, &att, &idx) != GISHUR_OK) {
        return gishur_attach_idx_invalid();
    }
    return idx;
}

static bool mzt_ext_hits_push_clipped(mzt_ui *ui, mzt_ext_hit_kind kind, const gishur_box *rect,
                                      const gishur_box *vp, int index, int aux) {
    if (ui == NULL || rect == NULL || vp == NULL) return false;
    float x0 = rect->x > vp->x ? rect->x : vp->x;
    float y0 = rect->y > vp->y ? rect->y : vp->y;
    float x1 = (rect->x + rect->width) < (vp->x + vp->width) ? (rect->x + rect->width) : (vp->x + vp->width);
    float y1 = (rect->y + rect->height) < (vp->y + vp->height) ? (rect->y + rect->height) : (vp->y + vp->height);
    if (x1 <= x0 + 0.5f || y1 <= y0 + 0.5f) return false;
    gishur_box clipped = {x0, y0, x1 - x0, y1 - y0, gishur_attach_idx_invalid(), 0U};
    return mzt_ext_hits_push(ui, kind, &clipped, index, aux);
}

static void mzt_sort_list_cmds_by_layer(mzt_ui *ui, uint32_t start) {
    if (ui == NULL || ui->cmd_count <= start + 1U) return;
    uint32_t n = ui->cmd_count - start;
    if (n > 2048U) return;
    umber_command tmp[2048];
    uint32_t counts[4] = {0U, 0U, 0U, 0U};
    umber_command *base = ui->cmds + start;
    for (uint32_t i = 0U; i < n; ++i) {
        uint16_t k = base[i].kind;
        uint32_t b = (k == UMBER_FILL) ? 0U
                   : ((k == UMBER_IMAGE) ? 1U
                      : ((k == UMBER_BORDER) ? 2U : 3U));
        counts[b]++;
    }
    uint32_t off[4];
    off[0] = 0U;
    off[1] = counts[0];
    off[2] = off[1] + counts[1];
    off[3] = off[2] + counts[2];
    for (uint32_t i = 0U; i < n; ++i) {
        uint16_t k = base[i].kind;
        uint32_t b = (k == UMBER_FILL) ? 0U
                   : ((k == UMBER_IMAGE) ? 1U
                      : ((k == UMBER_BORDER) ? 2U : 3U));
        tmp[off[b]++] = base[i];
    }
    memcpy(base, tmp, (size_t)n * sizeof(*base));
}

/* ==================== Main Frame Builder ==================== */

void mzt_ui_set_scale(mzt_ui *ui, float scale_x, float scale_y) {
    if (ui == NULL) return;
    ui->scale_x = (isfinite(scale_x) && scale_x > 0.0f) ? scale_x : 1.0f;
    ui->scale_y = (isfinite(scale_y) && scale_y > 0.0f) ? scale_y : 1.0f;
}

static bool service_track(const mzt_ipc_state *ipc) {
    return ipc->current_ext_id[0] || strncmp(ipc->current_path, "muzaiten-ext:", 13) == 0;
}

static void track_info_lines(mzt_ui *ui, const mzt_ipc_state *ipc, const char *info_lines[6]) {
    const mzt_layout_config *cfg = &ui->layout;
    /* Format configured metadata separator with item spacing */
    char sep_str[160];
    const int spacing = cfg->ti_item_spacing < 0 ? 0 : cfg->ti_item_spacing > 12 ? 12 : cfg->ti_item_spacing;
    const char *separator = cfg->ti_separator;
    if (strcmp(separator, " · ") == 0) separator = "·";
    else if (strcmp(separator, " | ") == 0) separator = "|";
    else if (strcmp(separator, " - ") == 0) separator = "-";
    snprintf(sep_str, sizeof(sep_str), "%*s%s%*s", spacing, "", separator, separator[0] ? spacing : 0, "");

    char meta_fmt_tok[96] = "";
    char meta_dur_tok[32] = "";
    char meta_sz_tok[32] = "";
    char meta_br_tok[32] = "";
    char meta_sr_tok[32] = "", meta_bd_tok[32] = "", meta_ch_tok[32] = "", meta_codec_tok[32] = "";

    if (!mzt_ipc_has_active_track(ipc)) {
        info_lines[0] = "No track playing";
        return;
    }
    const mzt_track_details *td = ipc->active_details.loaded ? &ipc->active_details : NULL;
    {
        const mzt_track *track = td != NULL ? &td->track : NULL;
        mzt_active_track_labels labels = mzt_get_active_track_labels(ipc);
        const char *filename = service_track(ipc) ? NULL : strrchr(ipc->current_path, '/');
        info_lines[0] = labels.title[0] ? labels.title : filename ? filename + 1 : "";
        info_lines[1] = labels.artist;
        info_lines[2] = labels.album;
        info_lines[3] = ipc->current_date[0] ? ipc->current_date : (track != NULL ? track->date : "");
        if (service_track(ipc)) {
            const char *source = td ? td->source_attribution : "";
            while (isspace((unsigned char)*source)) ++source;
            size_t n = strlen(source);
            while (n && isspace((unsigned char)source[n - 1])) --n;
            info_lines[5] = n ? mzt_arena_printf(ui, "%.*s", (int)n, source) : "Extension stream";
        } else {
            info_lines[5] = ipc->current_path;
        }
        double li_dur = ipc->duration_sec > 0.01 ? ipc->duration_sec
            : (track != NULL ? track->duration_sec : 0.0);
        const char *li_codec = ipc->current_codec[0] ? ipc->current_codec
            : (track != NULL ? track->codec : "");
        int li_sr = ipc->current_sample_rate_hz > 0 ? ipc->current_sample_rate_hz
            : (track != NULL ? track->sample_rate_hz : 0);
        int li_bd = ipc->current_bit_depth > 0 ? ipc->current_bit_depth
            : (track != NULL ? track->bit_depth : 0);
        int li_br = ipc->current_bitrate_kbps > 0 ? ipc->current_bitrate_kbps
            : (track != NULL ? track->bitrate_kbps : 0);
        const int li_ch = ipc->current_channels > 0 ? ipc->current_channels : td != NULL ? td->channels : 0;
        if (li_sr > 0) {
            if (li_sr % 1000 == 0) snprintf(meta_sr_tok, sizeof(meta_sr_tok), "%d kHz", li_sr / 1000);
            else snprintf(meta_sr_tok, sizeof(meta_sr_tok), "%.1f kHz", (double)li_sr / 1000.0);
        }
        if (li_bd > 0) snprintf(meta_bd_tok, sizeof(meta_bd_tok), "%d-bit", li_bd);
        if (li_ch > 0) snprintf(meta_ch_tok, sizeof(meta_ch_tok), "%d ch", li_ch);
        for (size_t i = 0; i < sizeof(meta_codec_tok) - 1U && li_codec[i]; ++i) {
            const unsigned char ch = (unsigned char)li_codec[i];
            meta_codec_tok[i] = (char)(ch >= 'a' && ch <= 'z' ? ch - 'a' + 'A' : ch);
        }
        int64_t li_sz = td != NULL ? td->file_size : 0;

        if (li_dur > 0.01) mzt_format_duration(li_dur, meta_dur_tok);
        if (li_sz > 0) mzt_format_bytes((uint64_t)li_sz, meta_sz_tok);
        if (li_br > 0) snprintf(meta_br_tok, sizeof(meta_br_tok), "%d kbps", li_br);
        size_t fpos = 0U;
        if (li_codec[0] != '\0') {
            int w = snprintf(meta_fmt_tok + fpos, sizeof(meta_fmt_tok) - fpos, "%s", li_codec);
            if (w > 0) fpos += (size_t)w;
        }
        if (li_sr > 0 && fpos + 16U < sizeof(meta_fmt_tok)) {
            int w = snprintf(meta_fmt_tok + fpos, sizeof(meta_fmt_tok) - fpos, "%s%.1f kHz",
                             fpos > 0U ? " " : "", (double)li_sr / 1000.0);
            if (w > 0) fpos += (size_t)w;
        }
        if (li_bd > 0 && fpos + 12U < sizeof(meta_fmt_tok)) {
            int w = snprintf(meta_fmt_tok + fpos, sizeof(meta_fmt_tok) - fpos, "%s%d-bit",
                             fpos > 0U ? " " : "", li_bd);
            if (w > 0) fpos += (size_t)w;
        }
    }

    {
        const char *toks[MZT_TI_META_COUNT] = {meta_fmt_tok, meta_dur_tok, meta_sz_tok, meta_br_tok,
            meta_sr_tok, meta_bd_tok, meta_ch_tok, meta_codec_tok};
        char tech_buf[1536] = "";
        size_t tpos = 0U;
        for (int pos = 0; pos < MZT_TI_META_COUNT; ++pos) {
            const int mi = cfg->ti_meta_order[pos];
            if (mi < 0 || mi >= MZT_TI_META_COUNT) continue;
            if (!cfg->ti_meta_visible[mi]) continue;
            if (cfg->ti_meta_when[mi] == 2) continue;
            const char *val = toks[mi];
            if (!val[0]) continue;
            int w = snprintf(tech_buf + tpos, sizeof(tech_buf) - tpos, "%s%s",
                             tpos > 0U ? sep_str : "", val);
            if (w > 0 && tpos + (size_t)w < sizeof(tech_buf)) tpos += (size_t)w;
        }
        info_lines[4] = tech_buf[0] ? mzt_arena_printf(ui, "%s", tech_buf) : "";
    }
    for (int i = 0; i < 6; ++i) {
        if (!info_lines[i][strspn(info_lines[i], " \t\r\n")]) info_lines[i] = "";
    }
}

static const char *compact_path(mzt_ui *ui, const char *path, uint32_t style, float width) {
    const char *file = strrchr(path, '/');
    if (!file || !file[1] || !ui->measure_core) return path;
    const char *first = strchr(path + 1, '/');
    if (first && first < file) {
        const char *shorter = mzt_arena_printf(ui, "%.*s/…%s", (int)(first - path), path, file);
        if (mzt_measure_text_w(ui, shorter, style) <= width) return shorter;
    }
    const mzt_text_style font = mzt_style_info_for(ui, style);
    char tail[sizeof(((mzt_ipc_state *)0)->current_path) + 4];
    if (umber_ellipsize(ui->measure_core, path, (uint32_t)strlen(path), ush_snap_font_px(font.size, ui->scale_y),
                        font.weight, font.family, width * ui->scale_x, UMBER_ELLIPSIZE_START,
                        tail, sizeof(tail), NULL)) return mzt_arena_printf(ui, "%s", tail);
    return file + 1;
}

static uint32_t mzt_color_scale_alpha(uint32_t col, float scale) {
    uint32_t a = (col >> 24) & 0xFFU;
    uint32_t na = (uint32_t)lroundf((float)a * fmaxf(0.0f, fminf(1.0f, scale)));
    return (col & 0x00FFFFFFU) | (na << 24);
}

/* Understated non-playable inline section separator row for track tables.
 * Draws a subtle hairline divider plus muted text; when both left and right
 * labels are present, the middle dot (" · ") renders in a separate draw call
 * at ~0.42x of the label alpha so it sits visibly softer than the words. */
static void emit_table_section_separator_ex(mzt_ui *ui, uint32_t elem, const gishur_box *row_box,
                                            const char *left_label, const char *right_label,
                                            const char *suffix_label, float pad_x, uint16_t clip) {
    if (ui == NULL || row_box == NULL || left_label == NULL || left_label[0] == '\0') return;
    const mzt_theme *th = ui->theme;
    if (row_box->width > pad_x * 2.0f) {
        mzt_emit_fill_xywh(ui, elem, row_box->x + pad_x, row_box->y,
                           row_box->width - pad_x * 2.0f, 1.0f, 0.0f, th->border_subtle, clip);
    }
    uint32_t style = STYLE_SMALL;
    uint32_t label_col = th->text_muted;
    uint32_t dot_col = mzt_color_scale_alpha(label_col, 0.42f);
    float x = row_box->x + pad_x;
    float max_x = row_box->x + row_box->width - pad_x;
    if (max_x <= x + 4.0f) return;
    float ty = row_box->y + 1.0f;
    float th_h = fmaxf(1.0f, row_box->height - 1.0f);

    float lw = mzt_measure_text_w(ui, left_label, style);
    float left_box_w = fminf(ceilf(lw) + 2.0f, max_x - x);
    gishur_box lb = {x, ty, left_box_w, th_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &lb, left_label, style, label_col, false, false, clip);
    x += lw;

    if (right_label != NULL && right_label[0] != '\0' && x + 6.0f < max_x) {
        static const char *const DOT = " \xC2\xB7 "; /* functional separator token */
        float dw = mzt_measure_text_w(ui, DOT, style);
        if (x + dw + 8.0f < max_x) {
            gishur_box db = {x, ty, ceilf(dw) + 2.0f, th_h, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &db, DOT, style, dot_col, false, false, clip);
            x += dw;
            float rw = mzt_measure_text_w(ui, right_label, style);
            float right_box_w = fminf(ceilf(rw) + 2.0f, max_x - x);
            gishur_box rb = {x, ty, right_box_w, th_h, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &rb, right_label, style, label_col, false, false, clip);
            x += rw;
        }
    }

    if (suffix_label != NULL && suffix_label[0] != '\0' && x + 20.0f < max_x) {
        x += 16.0f;
        gishur_box sb = {x, ty, max_x - x, th_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem, &sb, suffix_label, style, label_col, false, false, clip);
    }
}

static void emit_table_section_separator(mzt_ui *ui, uint32_t elem, const gishur_box *row_box,
                                         const char *left_label, const char *right_label,
                                         float pad_x, uint16_t clip) {
    emit_table_section_separator_ex(ui, elem, row_box, left_label, right_label, NULL, pad_x, clip);
}

static void emit_queue_radio_failed_divider(mzt_ui *ui, uint32_t elem, const gishur_box *row_box,
                                            const gishur_box *vp, float pad_x,
                                            bool allow_hover, bool sidebar, int64_t request_id,
                                            uint16_t clip) {
    if (ui == NULL || row_box == NULL) return;
    const mzt_theme *th = ui->theme;
    if (row_box->width > pad_x * 2.0f) {
        mzt_emit_fill_xywh(ui, elem, row_box->x + pad_x, row_box->y,
                           row_box->width - pad_x * 2.0f, 1.0f, 0.0f, th->border_subtle, clip);
    }
    float x = row_box->x + pad_x;
    float max_x = row_box->x + row_box->width - pad_x;
    if (max_x <= x + 4.0f) return;
    float ty = row_box->y + 1.0f;
    float th_h = fmaxf(1.0f, row_box->height - 1.0f);

    const char *msg = "Could not load radio";
    const char *btn_lbl = "Retry";
    float bw = ceilf(mzt_measure_text_w(ui, btn_lbl, STYLE_SMALL_BOLD)) + 16.0f;
    if (bw < 46.0f) bw = 46.0f;
    float mw = ceilf(mzt_measure_text_w(ui, msg, STYLE_SMALL)) + 2.0f;
    float gap = 10.0f;
    float max_mw = max_x - x - bw - gap;
    if (max_mw < 20.0f) max_mw = fmaxf(0.0f, max_x - x);
    if (mw > max_mw) mw = max_mw;
    gishur_box mb = {x, ty, mw, th_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &mb, msg, STYLE_SMALL, th->text_muted, false, false, clip);

    float bx = x + mw + gap;
    if (bx + bw <= max_x + 2.0f) {
        float bh = fmaxf(16.0f, fminf(20.0f, th_h - 1.0f));
        float by = floorf(ty + (th_h - bh) * 0.5f);
        gishur_box rb = {bx, by, bw, bh, gishur_attach_idx_invalid(), 0U};
        gishur_box hit = rb;
        if (vp != NULL) {
            hit.x = fmaxf(rb.x, vp->x);
            hit.y = fmaxf(rb.y, vp->y);
            hit.width = fminf(rb.x + rb.width, vp->x + vp->width) - hit.x;
            hit.height = fminf(rb.y + rb.height, vp->y + vp->height) - hit.y;
        }
        bool hov = allow_hover && hit.width > 0.0f && hit.height > 0.0f &&
                   mzt_point_in_box(ui->mouse_x, ui->mouse_y, &hit);
        mzt_emit_kv_button(ui, elem, &rb, btn_lbl, false, false, hov, clip);
        if (hit.width > 0.0f && hit.height > 0.0f) {
            if (sidebar) {
                ui->last_rs_radio_retry_box = hit;
                ui->last_rs_radio_retry_req_id = request_id;
            } else {
                ui->last_queue_radio_retry_box = hit;
                ui->last_queue_radio_retry_req_id = request_id;
            }
        }
    }
}

static void emit_table_section_separator_text(mzt_ui *ui, uint32_t elem, const gishur_box *row_box,
                                              const char *text, float pad_x, uint16_t clip) {
    if (text == NULL || text[0] == '\0') return;
    static const char *const DOT = " \xC2\xB7 "; /* " · " */
    const char *mid = strstr(text, DOT);
    if (mid != NULL && mid > text && mid[strlen(DOT)] != '\0') {
        size_t llen = (size_t)(mid - text);
        char left[96];
        if (llen >= sizeof(left)) llen = sizeof(left) - 1U;
        memcpy(left, text, llen);
        left[llen] = '\0';
        emit_table_section_separator(ui, elem, row_box, left, mid + strlen(DOT), pad_x, clip);
    } else {
        emit_table_section_separator(ui, elem, row_box, text, NULL, pad_x, clip);
    }
}

static int ext_section_header_count(const mzt_ipc_state *ipc, const mzt_ext_section *sec, int sort_col) {
    if (ipc == NULL || sec == NULL || sort_col >= 0 || sec->row_count <= 0) return 0;
    int count = 0;
    const char *prev = "";
    for (int m = 0; m < sec->row_count; ++m) {
        int ridx = sec->row_indices[m];
        if (ridx < 0 || (size_t)ridx >= ipc->ext_item_count) continue;
        const char *hdr = ipc->ext_items[ridx].section_header;
        if (hdr[0] != '\0' && strcmp(hdr, prev) != 0) {
            count++;
            prev = hdr;
        } else if (hdr[0] == '\0') {
            prev = "";
        }
    }
    return count;
}

static void declare_queue_more(mzt_ui *ui, const mzt_ipc_state *st, gishur_node_idx list, bool sidebar, float max_w) {
    mzt_queue_footer_mode mode = mzt_queue_footer_mode_for(ui, st);
    gishur_decl footer = gishur_decl_default(gishur_id_make(sidebar ? ID_RS_QUEUE_FOOTER : ID_QUEUE_FOOTER), list);
    footer.axis = GISHUR_AXIS_HORIZONTAL;
    footer.main_align = footer.cross_align = GISHUR_ALIGN_CENTER;
    footer.width = gishur_size_grow(0.0f, 0.0f);
    footer.height = gishur_size_fixed(QUEUE_FOOTER_H);
    if (mode == MZT_QUEUE_FOOTER_REASON) {
        footer.gap = 8.0f;
        gishur_node_idx parent = mzt_push_node(ui->gctx, &footer);
        const char *act_lbl = mzt_queue_autoplay_is_pinned(st) ? "Use Automatic" : "Autoplay source...";
        float bw = ceilf(mzt_measure_text_w(ui, act_lbl, STYLE_SMALL_BOLD)) + 20.0f;
        if (bw < 96.0f) bw = 96.0f;
        if (max_w > 32.0f && bw > max_w - 16.0f) bw = floorf(max_w - 16.0f);
        float avail_reason = max_w - bw - 28.0f;
        if (avail_reason >= 64.0f && st != NULL && st->queue_autoplay_reason[0] != '\0') {
            float rw = ceilf(mzt_measure_text_w(ui, st->queue_autoplay_reason, STYLE_SMALL)) + 4.0f;
            if (rw > avail_reason) rw = floorf(avail_reason);
            gishur_decl reason = gishur_decl_default(
                gishur_id_make(sidebar ? ID_RS_QUEUE_AUTOPLAY_REASON : ID_QUEUE_AUTOPLAY_REASON), parent);
            reason.width = gishur_size_fixed(rw);
            reason.height = gishur_size_fixed(20.0f);
            mzt_push_node(ui->gctx, &reason);
        }
        gishur_decl action = gishur_decl_default(
            gishur_id_make(sidebar ? ID_RS_QUEUE_AUTOPLAY_ACTION : ID_QUEUE_AUTOPLAY_ACTION), parent);
        action.width = gishur_size_fixed(bw);
        action.height = gishur_size_fixed(24.0f);
        mzt_push_node(ui->gctx, &action);
        return;
    }
    if (mode == MZT_QUEUE_FOOTER_FINITE_RETRY) {
        footer.gap = 8.0f;
        gishur_node_idx parent = mzt_push_node(ui->gctx, &footer);
        const char *msg = "Could not load more tracks.";
        const char *btn_lbl = "Retry";
        float bw = ceilf(mzt_measure_text_w(ui, btn_lbl, STYLE_SMALL_BOLD)) + 24.0f;
        if (bw < 64.0f) bw = 64.0f;
        if (max_w > 32.0f && bw > max_w - 16.0f) bw = floorf(max_w - 16.0f);
        float avail_msg = max_w - bw - 28.0f;
        if (avail_msg >= 64.0f) {
            float mw = ceilf(mzt_measure_text_w(ui, msg, STYLE_SMALL)) + 4.0f;
            if (mw > avail_msg) mw = floorf(avail_msg);
            gishur_decl msg_decl = gishur_decl_default(
                gishur_id_make(sidebar ? ID_RS_QUEUE_AUTOPLAY_REASON : ID_QUEUE_AUTOPLAY_REASON), parent);
            msg_decl.width = gishur_size_fixed(mw);
            msg_decl.height = gishur_size_fixed(20.0f);
            mzt_push_node(ui->gctx, &msg_decl);
        }
        gishur_decl button = gishur_decl_default(gishur_id_make(sidebar ? ID_RS_QUEUE_LOAD_MORE : ID_BTN_LOAD_MORE), parent);
        button.width = gishur_size_fixed(bw);
        button.height = gishur_size_fixed(24.0f);
        mzt_push_node(ui->gctx, &button);
        return;
    }
    gishur_node_idx parent = mzt_push_node(ui->gctx, &footer);
    gishur_decl button = gishur_decl_default(gishur_id_make(sidebar ? ID_RS_QUEUE_LOAD_MORE : ID_BTN_LOAD_MORE), parent);
    char lbl_buf[128];
    const char *lbl = mzt_queue_more_label_buf(ui, st, lbl_buf, sizeof(lbl_buf));
    float bw = ceilf(mzt_measure_text_w(ui, lbl, STYLE_SMALL_BOLD)) + 28.0f;
    float max_bw = (st != NULL && st->queue_autoplay_label[0] != '\0') ? 280.0f : 240.0f;
    if (bw < 176.0f) bw = 176.0f;
    if (bw > max_bw) bw = max_bw;
    if (max_w > 32.0f && bw > max_w - 16.0f) bw = floorf(max_w - 16.0f);
    button.width = gishur_size_fixed(bw);
    button.height = gishur_size_fixed(24.0f);
    mzt_push_node(ui->gctx, &button);
}

/* False when the kept layout cuts a text of the footer that has room to be wider. */
static bool queue_more_fits(mzt_ui *ui, const mzt_ipc_state *st, bool sidebar) {
    const mzt_queue_footer_mode mode = mzt_queue_footer_mode_for(ui, st);
    const gishur_frame *gf = &ui->last_gframe;
    gishur_box footer, button, reason = {0};
    if (mode == MZT_QUEUE_FOOTER_NONE || mode == MZT_QUEUE_FOOTER_FINITE_RETRY || !ui->has_gframe ||
        !mzt_find_box(gf, sidebar ? ID_RS_QUEUE_FOOTER : ID_QUEUE_FOOTER, &footer)) return true;
    if (mode == MZT_QUEUE_FOOTER_REASON) {
        if (!mzt_find_box(gf, sidebar ? ID_RS_QUEUE_AUTOPLAY_ACTION : ID_QUEUE_AUTOPLAY_ACTION, &button) ||
            !mzt_find_box(gf, sidebar ? ID_RS_QUEUE_AUTOPLAY_REASON : ID_QUEUE_AUTOPLAY_REASON, &reason)) return true;
        /* A capped row keeps 20 pixels free. */
        return footer.width - button.width - reason.width < 40.0f ||
               (reason.width >= mzt_measure_text_w(ui, st->queue_autoplay_reason, STYLE_SMALL) &&
                button.width >= mzt_measure_text_w(ui, mzt_queue_autoplay_is_pinned(st) ? "Use Automatic"
                                                                                       : "Autoplay source...",
                                                   STYLE_SMALL_BOLD));
    }
    if (!mzt_find_box(gf, sidebar ? ID_RS_QUEUE_LOAD_MORE : ID_BTN_LOAD_MORE, &button)) return true;
    char text[128];
    const char *label = mzt_queue_more_label_buf(ui, st, text, sizeof(text));
    const float widest = st->queue_autoplay_label[0] != '\0' ? 280.0f : 240.0f;
    return footer.width - button.width < 40.0f || button.width >= widest ||
           button.width >= mzt_measure_text_w(ui, label, STYLE_SMALL_BOLD);
}

static void emit_queue_more(mzt_ui *ui, const mzt_ipc_state *st, const gishur_frame *gf,
                            const gishur_box *vp, uint16_t clip, bool sidebar, bool hover) {
    mzt_queue_footer_mode mode = mzt_queue_footer_mode_for(ui, st);
    if (mode == MZT_QUEUE_FOOTER_NONE) return;
    if (mode == MZT_QUEUE_FOOTER_REASON) {
        uint32_t rid = sidebar ? ID_RS_QUEUE_AUTOPLAY_REASON : ID_QUEUE_AUTOPLAY_REASON;
        uint32_t aid = sidebar ? ID_RS_QUEUE_AUTOPLAY_ACTION : ID_QUEUE_AUTOPLAY_ACTION;
        gishur_box rb;
        if (mzt_find_box_ui(ui, gf, rid, &rb)) {
            gishur_box rhit = {.x = fmaxf(rb.x, vp->x), .y = fmaxf(rb.y, vp->y)};
            rhit.width = fminf(rb.x + rb.width, vp->x + vp->width) - rhit.x;
            rhit.height = fminf(rb.y + rb.height, vp->y + vp->height) - rhit.y;
            if (rhit.width > 0.0f && rhit.height > 0.0f) {
                if (sidebar) ui->last_rs_autoplay_reason_box = rhit;
                else ui->last_queue_autoplay_reason_box = rhit;
                mzt_emit_text(ui, rid, &rb, st->queue_autoplay_reason, STYLE_SMALL,
                              ui->theme->text_muted, false, false, clip);
            }
        }
        gishur_box ab;
        if (mzt_find_box_ui(ui, gf, aid, &ab)) {
            gishur_box ahit = {.x = fmaxf(ab.x, vp->x), .y = fmaxf(ab.y, vp->y)};
            ahit.width = fminf(ab.x + ab.width, vp->x + vp->width) - ahit.x;
            ahit.height = fminf(ab.y + ab.height, vp->y + vp->height) - ahit.y;
            if (ahit.width > 0.0f && ahit.height > 0.0f) {
                if (sidebar) ui->last_rs_autoplay_action_box = ahit;
                else ui->last_queue_autoplay_action_box = ahit;
                const char *act_lbl = mzt_queue_autoplay_is_pinned(st) ? "Use Automatic" : "Autoplay source...";
                mzt_emit_kv_button(ui, aid, &ab, act_lbl, false, false,
                                   hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ahit), clip);
            }
        }
        return;
    }
    if (mode == MZT_QUEUE_FOOTER_FINITE_RETRY) {
        uint32_t rid = sidebar ? ID_RS_QUEUE_AUTOPLAY_REASON : ID_QUEUE_AUTOPLAY_REASON;
        gishur_box rb;
        if (mzt_find_box_ui(ui, gf, rid, &rb)) {
            gishur_box rhit = {.x = fmaxf(rb.x, vp->x), .y = fmaxf(rb.y, vp->y)};
            rhit.width = fminf(rb.x + rb.width, vp->x + vp->width) - rhit.x;
            rhit.height = fminf(rb.y + rb.height, vp->y + vp->height) - rhit.y;
            if (rhit.width > 0.0f && rhit.height > 0.0f) {
                mzt_emit_text(ui, rid, &rb, "Could not load more tracks.", STYLE_SMALL,
                              ui->theme->text_muted, false, false, clip);
            }
        }
    }
    uint32_t id = sidebar ? ID_RS_QUEUE_LOAD_MORE : ID_BTN_LOAD_MORE;
    gishur_box b;
    if (!mzt_find_box_ui(ui, gf, id, &b)) return;
    gishur_box hit = {.x = fmaxf(b.x, vp->x), .y = fmaxf(b.y, vp->y)};
    hit.width = fminf(b.x + b.width, vp->x + vp->width) - hit.x;
    hit.height = fminf(b.y + b.height, vp->y + vp->height) - hit.y;
    if (hit.width <= 0.0f || hit.height <= 0.0f) return;
    if (sidebar) ui->last_rs_load_more_box = hit;
    else ui->last_queue_load_more_box = hit;
    ui->queue_button_revision = st->queue_revision;
    ui->queue_button_connection = st->connection_generation;
    ui->queue_button_incarnation = st->incarnation;
    char lbl_buf[128];
    const char *lbl = mzt_queue_more_label_buf(ui, st, lbl_buf, sizeof(lbl_buf));
    bool busy = mzt_queue_busy(st);
    bool btn_hov = hover && !busy && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &hit);
    const mzt_theme *th = ui->theme;
    if (mode == MZT_QUEUE_FOOTER_FINITE_RETRY) {
        mzt_emit_kv_button(ui, id, &b, lbl, false, false, btn_hov, clip);
        return;
    }
    if (btn_hov) {
        mzt_emit_fill(ui, id, &b, 6.0f, th->btn_hover, clip);
    }
    uint32_t fg = busy ? th->text_secondary : th->text_primary;
    mzt_emit_text(ui, id, &b, lbl, STYLE_SMALL_MEDIUM, fg, true, false, clip);
}

static void mzt_union_clipped_box(gishur_box *accum, const gishur_box *b, const gishur_box *clip) {
    if (accum == NULL || b == NULL || clip == NULL) return;
    float x0 = fmaxf(b->x, clip->x);
    float y0 = fmaxf(b->y, clip->y);
    float x1 = fminf(b->x + b->width, clip->x + clip->width);
    float y1 = fminf(b->y + b->height, clip->y + clip->height);
    if (x1 <= x0 || y1 <= y0) return;
    if (accum->width <= 0.0f || accum->height <= 0.0f) {
        *accum = (gishur_box){x0, y0, x1 - x0, y1 - y0, gishur_attach_idx_invalid(), 0U};
    } else {
        float ax0 = fminf(accum->x, x0);
        float ay0 = fminf(accum->y, y0);
        float ax1 = fmaxf(accum->x + accum->width, x1);
        float ay1 = fmaxf(accum->y + accum->height, y1);
        accum->x = ax0;
        accum->y = ay0;
        accum->width = ax1 - ax0;
        accum->height = ay1 - ay0;
    }
}

static void emit_ext_inline_tail_action(mzt_ui *ui, float content_x, float y, float content_w,
                                        const gishur_box *hit_clip, const char *msg,
                                        const char *btn_lbl, bool mouse_in_vp, bool interactive,
                                        uint16_t clip) {
    const mzt_theme *th = ui->theme;
    float bw = ceilf(mzt_measure_text_w(ui, btn_lbl, STYLE_SMALL_BOLD)) + 24.0f;
    if (bw < 84.0f) bw = 84.0f;
    if (msg == NULL || msg[0] == '\0') {
        if (bw < 132.0f) bw = 132.0f;
        if (bw > content_w - 16.0f) bw = fmaxf(48.0f, content_w - 16.0f);
        float bx = floorf(content_x + (content_w - bw) * 0.5f);
        gishur_box lmb = {bx, y + 4.0f, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        bool hov = mouse_in_vp && interactive && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &lmb);
        mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &lmb, btn_lbl, false, false, hov, clip);
        if (interactive) {
            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_PAGE_LOAD_MORE, &lmb, hit_clip, 0, 0);
        }
        return;
    }
    float gap = 10.0f;
    float mw = ceilf(mzt_measure_text_w(ui, msg, STYLE_SMALL)) + 4.0f;
    float max_mw = content_w - bw - gap - 16.0f;
    if (max_mw < 40.0f) max_mw = fmaxf(0.0f, content_w - bw - gap);
    if (mw > max_mw) mw = max_mw;
    float total_w = mw + gap + bw;
    float sx = floorf(content_x + fmaxf(0.0f, (content_w - total_w) * 0.5f));
    gishur_box tb = {sx, y + 4.0f, mw, 28.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_LIST_VIEWPORT, &tb, msg, STYLE_SMALL, th->text_muted, false, false, clip);
    gishur_box lmb = {sx + mw + gap, y + 4.0f, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
    bool hov = mouse_in_vp && interactive && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &lmb);
    mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &lmb, btn_lbl, false, false, hov, clip);
    if (interactive) {
        (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_PAGE_LOAD_MORE, &lmb, hit_clip, 0, 0);
    }
}

/* The Files rows are the loaded listing reduced by the filter. Reducing the
 * entries themselves keeps every row index valid for drawing, selection and
 * playback. A changed filter drops the listing so it is copied whole again. */
static void files_filter_prepare(mzt_ui *ui) {
    if (strcmp(ui->files_filter_applied, ui->files_x.filter) == 0) return;
    mzt_files_preserve_selection(ui);
    cat_copy(ui->files_filter_applied, sizeof(ui->files_filter_applied), ui->files_x.filter);
    ui->files_rendered_revision = 0U;
    ui->files_loaded_dir[0] = '\0';
}

static void files_filter_apply(mzt_ui *ui) {
    const char *filter = ui->files_x.filter;
    if (filter[0] == '\0') return;
    int first = 0;
    while (first < ui->files_entry_count && SDL_strcasestr(ui->files_entries[first].name, filter) != NULL) ++first;
    if (first == ui->files_entry_count) return;
    mzt_files_preserve_selection(ui);
    int kept = first;
    for (int i = first + 1; i < ui->files_entry_count; ++i) {
        if (SDL_strcasestr(ui->files_entries[i].name, filter) != NULL) ui->files_entries[kept++] = ui->files_entries[i];
    }
    ui->files_entry_count = kept;
    if (!mzt_has_any_overlay(ui)) mzt_files_restore_selection(ui);
}

/* Widths of the optional panes beside the Files content. */
static void files_pane_widths(int layout, float body_w, float *side, float *preview) {
    *side = 0.0f;
    *preview = 0.0f;
    if (layout == MZT_FILES_LAYOUT_COLUMNS) return;
    if (body_w >= 640.0f) *side = layout == MZT_FILES_LAYOUT_COVERS ? 228.0f : 196.0f;
    if (layout == MZT_FILES_LAYOUT_PLACES && body_w >= 900.0f) *preview = 248.0f;
}

bool mzt_ui_build_frame(mzt_ui *ui, int width, int height,
                        const mzt_ipc_state *ipc,
                        const mzt_renderer *renderer,
                        umber_frame *out_frame) {
    return mzt_ui_build_frame_viewport(ui, (float)width, (float)height, ipc, renderer, out_frame);
}

bool mzt_ui_build_frame_viewport(mzt_ui *ui, float width, float height,
                                 const mzt_ipc_state *ipc,
                                 const mzt_renderer *renderer,
                                 umber_frame *out_frame) {
    if (ui == NULL || ipc == NULL || out_frame == NULL) return false;
    mzt_queue_frame_sync(ui, ipc);
    mzt_queue_detect_separator(ui, ipc);
    if (!mzt_has_any_overlay(ui)) mzt_rs_queue_sync(ui, ipc);
    if (renderer != NULL) {
        ush_geometry_snapshot snap = mzt_renderer_geometry(renderer);
        float ts = (isfinite(snap.text_scale) && snap.text_scale > 0.0f) ? snap.text_scale : 1.0f;
        mzt_ui_set_scale(ui, ts, ts);
    }
    float vw = (isfinite(width) && width > 320.0f) ? width : 320.0f;
    float vh = (isfinite(height) && height > 240.0f) ? height : 240.0f;

    mzt_playlist_sync_marks(ui, ipc);
    ui->playlist_frame_serial = ipc->playlist_tracks_serial;
    if (ui->last_vw != vw || ui->last_vh != vh) mzt_queue_page_passive(ui);
    ui->last_vw = vw;
    ui->last_vh = vh;
    ui->marquees.now_ns = mzt_visible_ns(ui);
    ui->marquees.seen = 0;
    ui->marquees.deadline_ns = 0;
    ui->marquees.frame = false;
    ui->cmd_count = 0U;
    ui->clip_count = 0U;
    ui->text_used = 0U;
    ui->hover_text = NULL;
    ui->hover_target = false;
    ui->hover_album_play_idx = -1;
    ui->frame_now_ms = mzt_now_ms();
    ui->skel_now_ms = ui->skel_test_now_ms > 0.0 ? ui->skel_test_now_ms : ui->frame_now_ms;
    ui->skel_drawn_this_frame = false;
    ui->list_local_loading_skel = false;
    ui->pl_sb_loading_skel = false;
    ui->pl_sb_skel_box = (gishur_box){0};
    ui->history_loading_skel = false;
    ui->history_skel_box = (gishur_box){0};
    ui->pl_switch_holding = false;
    ui->skel_deadline_ns = 0ULL;
    for (int swi = 0; swi < 4; ++swi) ui->skel_local_waits[swi].seen = false;
    ui->ext_skel_tail_box = (gishur_box){0};
    ui->art_fade_active = false;
    ui->hover_due = ui->hover_deadline_ms > 0.0 && ui->frame_now_ms >= ui->hover_deadline_ms;
    ui->vis_row_count = 0;
    ui->vis_facet_count = 0;
    ui->vis_album_count = 0;
    ui->vis_rs_row_count = 0;
    ui->rs_queue_vp = (gishur_box){0};
    ui->vis_pl_sb_count = 0;
    ui->vis_drawer_row_count = 0;
    ui->ext_search_pill_box = (gishur_box){0};
    ui->ext_search_clear_box = (gishur_box){0};
    mzt_ui_post_draw_scrub(ui);
    {
        mzt_overlay_scrollbar *all_sbs[11] = {
            &ui->list_sb, &ui->facet_sb, &ui->album_sb, &ui->rs_queue_sb, &ui->pl_sb_sb,
            &ui->ext_sb, &ui->add_pl_sb, &ui->diff_modal_sb, &ui->ext_mgr_list_sb, &ui->ext_mgr_detail_sb,
            &ui->ext_mgr_prefs_sb
        };
        for (int sbi = 0; sbi < 11; ++sbi) {
            if (!all_sbs[sbi]->dragging) {
                all_sbs[sbi]->last_vp = (mzt_sb_rect){0};
                all_sbs[sbi]->last_max_scroll = 0.0;
                all_sbs[sbi]->hovered = false;
            }
        }
        for (int ci = 0; ci < ui->ext_sec_scroll_cap; ++ci) {
            if (!ui->ext_sec_scroll[ci].sb.dragging) {
                ui->ext_sec_scroll[ci].sb.last_vp = (mzt_sb_rect){0};
                ui->ext_sec_scroll[ci].sb.last_max_scroll = 0.0;
                ui->ext_sec_scroll[ci].sb.hovered = false;
            }
        }
    }
    mzt_refresh_active_theme(ui);
    mzt_icon_bank_begin_frame(&ui->icon_bank);

    if (ui->renderer_mut != NULL) {
        umber *mc = mzt_renderer_measure_core(ui->renderer_mut);
        if (mc != NULL) ui->measure_core = mc;
        mzt_icon_bank_sync(&ui->icon_bank, ui->renderer_mut, ui->theme);
    }

    const mzt_theme *th = ui->theme;
    const mzt_layout_config *cfg = &ui->layout;

    const char *info_lines[6] = {"", "", "", "", "", ""};
    mzt_sync_ipc_to_settings(ui, ipc);
    const bool live_v2_pre = (ipc->conn == MZT_CONN_CONNECTED && ipc->protocol_version >= 2);
    const char *cur_gmode = build_effective_group_mode(ui);
    const char *art_flt = p6_text_input_text(&ui->filter_artists_input);
    const char *alb_flt = p6_text_input_text(&ui->filter_albums_input);
    const char *trk_flt = p6_text_input_text(&ui->filter_tracks_input);
    const char *search_q = p6_text_input_text(&ui->search_input);

    bool cat_hit = ui->cat_cache_valid &&
                   ipc == ui->cat_cache_ipc &&
                   ipc->conn == ui->cat_cache_conn &&
                   ipc->state_version != 0ULL &&
                   ipc->state_version == ui->cat_cache_state_ver &&
                   ui->catalog.rating_version == ui->cat_cache_rating_ver &&
                   ipc->lib_artist_count == ui->cat_cache_artists &&
                   ipc->lib_album_count == ui->cat_cache_albums &&
                   ipc->lib_track_count == ui->cat_cache_tracks &&
                   ipc->queue_count == ui->cat_cache_queue &&
                   ui->sidebar_tab == ui->cat_cache_tab &&
                   strcmp(cur_gmode, ui->cat_cache_group_mode) == 0 &&
                   strcmp(cfg->albums_sort, ui->cat_cache_albums_sort) == 0 &&
                   cfg->albums_sort_desc == ui->cat_cache_albums_sort_desc &&
                   cfg->albums_reverse_groups == ui->cat_cache_albums_rev_groups &&
                   ui->track_sort_col == ui->cat_cache_track_sort_col &&
                   ui->track_sort_desc == ui->cat_cache_track_sort_desc &&
                   strcmp(art_flt, mzt_str_or_empty(ui->cat_cache_artist_filter)) == 0 &&
                   strcmp(alb_flt, mzt_str_or_empty(ui->cat_cache_album_filter)) == 0 &&
                   strcmp(trk_flt, mzt_str_or_empty(ui->cat_cache_track_filter)) == 0 &&
                   strcmp(ui->selected_facet, ui->cat_cache_facet) == 0 &&
                   strcmp(ui->selected_album, ui->cat_cache_album) == 0 &&
                   strcmp(ui->selected_album_key, ui->cat_cache_album_key) == 0;
    if (!cat_hit) {
        cat_rebuild_ex(&ui->catalog, ipc, cur_gmode, ui->selected_facet, ui->selected_album,
                       art_flt, alb_flt, trk_flt);
        if (!live_v2_pre) {
            cat_sort_albums_ex(&ui->catalog, cfg->albums_sort, cfg->albums_sort_desc, cfg->albums_reverse_groups);
            if (ui->track_sort_col >= 0) {
                cat_sort_filtered_tracks(&ui->catalog, ui->track_sort_col, ui->track_sort_desc);
            }
        }
        ui->catalog_build_gen++;
        ui->cat_cache_ipc = ipc;
        ui->cat_cache_conn = ipc->conn;
        ui->cat_cache_state_ver = ipc->state_version;
        ui->cat_cache_rating_ver = ui->catalog.rating_version;
        ui->cat_cache_artists = ipc->lib_artist_count;
        ui->cat_cache_albums = ipc->lib_album_count;
        ui->cat_cache_tracks = ipc->lib_track_count;
        ui->cat_cache_queue = ipc->queue_count;
        ui->cat_cache_tab = ui->sidebar_tab;
        cat_copy(ui->cat_cache_group_mode, sizeof(ui->cat_cache_group_mode), cur_gmode);
        cat_copy(ui->cat_cache_albums_sort, sizeof(ui->cat_cache_albums_sort), cfg->albums_sort);
        ui->cat_cache_albums_sort_desc = cfg->albums_sort_desc;
        ui->cat_cache_albums_rev_groups = cfg->albums_reverse_groups;
        ui->cat_cache_track_sort_col = ui->track_sort_col;
        ui->cat_cache_track_sort_desc = ui->track_sort_desc;
        (void)mzt_str_assign(&ui->cat_cache_artist_filter, art_flt);
        (void)mzt_str_assign(&ui->cat_cache_album_filter, alb_flt);
        (void)mzt_str_assign(&ui->cat_cache_track_filter, trk_flt);
        cat_copy(ui->cat_cache_facet, sizeof(ui->cat_cache_facet), ui->selected_facet);
        cat_copy(ui->cat_cache_album, sizeof(ui->cat_cache_album), ui->selected_album);
        cat_copy(ui->cat_cache_album_key, sizeof(ui->cat_cache_album_key), ui->selected_album_key);
        ui->cat_cache_valid = (ipc->state_version != 0ULL);
    }
    if (ui->view == MZT_VIEW_FILES) {
        mzt_files_state_load(ui);
        files_filter_prepare(ui);
        mzt_refresh_files_entries_live(ui, ipc);
        files_filter_apply(ui);
    }
    ui->queue_linked = ipc->queue_is_playlist_sourced;
    ui->queue_synced_banner = ipc->queue_observed_id[0] || (ui->queue_linked &&
        (ipc->queue_live_mirror || ipc->diff_added_count > 0 || ipc->diff_removed_count > 0 ||
         ipc->diff_moved_count > 0 || ipc->diff_ephemeral_count > 0));
    if (ipc->conn == MZT_CONN_CONNECTED) {
        ui->scrobbler_offline_mode = ipc->scrobblers_offline;
        ui->queue_live_mirror = ipc->queue_live_mirror;
        if (ipc->queue_autoplay_known) ui->autoplay_enabled = ipc->queue_autoplay;
    }
    if (ipc->scrobblers_loaded) {
        ui->scrobbler_offline_mode = ipc->scrobblers_offline;
    }

    const bool live_v2 = (ipc->conn == MZT_CONN_CONNECTED && ipc->protocol_version >= 2);
    const bool live_playlists = live_v2;
    const bool saved_view = ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0];
    const mzt_json *saved_record = saved_view ? mzt_observed_record(ui, ipc) : NULL;
    const mzt_json *saved_items = mzt_json_get(saved_record, "items");
    const bool use_ipc_playlists = live_v2 || ipc->playlists_loaded || ipc->playlist_count > 0U ||
                                   ipc->snapshots_loaded || ipc->snapshot_count > 0U;
    const bool live_history = live_v2 && (ipc->history_loaded || ipc->scrobblers_loaded);
    const bool live_ext = (live_v2 && ipc->extensions_loaded) ||
                          ipc->extensions_loaded || ipc->extension_count > 0U ||
                          ipc->ext_route_open || ipc->ext_cached || ipc->ext_active_id[0] != '\0';

    mzt_build_active_columns(ui);
    const mzt_cat_track *active_tr = mzt_resolve_active_track_cached(ui, ipc);

    mzt_shell_metrics sm = {0};
    mzt_presolve_shell_metrics(ui, ipc, vw, vh, &sm);
    const bool files_canvas = ui->view == MZT_VIEW_FILES && cfg->files_layout != MZT_FILES_LAYOUT_PLACES;
    float files_side_w = 0.0f, files_preview_w = 0.0f;
    if (ui->view == MZT_VIEW_FILES) {
        files_pane_widths(cfg->files_layout, sm.table_w, &files_side_w, &files_preview_w);
        sm.table_w -= files_side_w + files_preview_w;
    }
    ui->last_list_viewport_h = sm.table_h;
    ui->last_table_w = sm.table_w;

    float col_w[MAX_ACTIVE_COLS] = {36.0f, 160.0f, 220.0f, 160.0f, 62.0f, 46.0f, 42.0f, 104.0f};
    mzt_solve_table_columns(ui, sm.table_w, col_w);

    /* Diagnostics table columns */
    gishur_track_spec d_tracks[6] = {
        {.kind = GISHUR_TRACK_GROW, .min_size = 110.0f, .weight = 2.0f, .flags = GISHUR_TRACK_VISIBLE},
        {.kind = GISHUR_TRACK_GROW, .min_size = 100.0f, .weight = 1.6f, .flags = GISHUR_TRACK_VISIBLE},
        {.kind = GISHUR_TRACK_FIXED, .preferred_size = 80.0f, .flags = GISHUR_TRACK_VISIBLE},
        {.kind = GISHUR_TRACK_FIXED, .preferred_size = 64.0f, .flags = GISHUR_TRACK_VISIBLE},
        {.kind = GISHUR_TRACK_FIXED, .preferred_size = 80.0f, .flags = GISHUR_TRACK_VISIBLE},
        {.kind = GISHUR_TRACK_FIXED, .preferred_size = 104.0f, .flags = GISHUR_TRACK_VISIBLE},
    };
    float d_col_w[6] = {160.0f, 140.0f, 80.0f, 64.0f, 80.0f, 104.0f};
    float d_avail = sm.table_w - 16.0f;
    if (d_avail < 300.0f) d_avail = 300.0f;
    (void)gishur_tracks_solve_weighted(d_tracks, 6U, d_avail, 8.0f, d_col_w);

    uint64_t total_items = 0ULL;
    uint64_t queue_track_total = 0ULL;
    uint64_t queue_real_vis_total = 0ULL;
    double radio_start_since = 0.0;
    const mzt_queue_radio_start *eff_rs = mzt_ui_effective_radio_start(ui, ipc, &radio_start_since);
    bool radio_pending = eff_rs != NULL && strcmp(eff_rs->state, "pending") == 0;
    bool radio_failed = eff_rs != NULL && strcmp(eff_rs->state, "failed") == 0;
    int queue_sep = mzt_queue_sep_row(ui, ipc);
    int queue_tail_skels = mzt_queue_tail_skel_count(ui, ipc);
    double *scroll_ref = &ui->library_scroll_y;
    int filtered_count = 0;

    bool pl_table_loading = false;
    bool pl_table_load_failed = false;
    bool pl_table_hold_prev = false;
    bool pl_table_show_skels = false;
    float pl_table_skel_fade = 0.0f;
    double pl_override_scroll_y = 0.0;
    bool pl_use_override_scroll = false;

    if (ui->view == MZT_VIEW_LIBRARY) {
        total_items = (uint64_t)ui->catalog.filtered_count;
        scroll_ref = &ui->library_scroll_y;
    } else if (ui->view == MZT_VIEW_QUEUE) {
        if (ipc->conn == MZT_CONN_CONNECTED) {
            queue_track_total = ipc->queue_total > 0 ? (uint64_t)ipc->queue_total : UINT64_C(0);
        } else {
            queue_track_total = (uint64_t)ui->catalog.track_count;
        }
        int q_rh = mzt_ui_current_row_height(ui);
        if (q_rh < 16) q_rh = 16;
        if (radio_pending && queue_sep > 0) {
            queue_real_vis_total = (uint64_t)queue_sep + UINT64_C(1);
            int vp_rows = (int)ceilf(sm.table_h / (float)q_rh);
            int pend_skels = vp_rows - (queue_sep + 1);
            if (pend_skels < 1) pend_skels = 1;
            if (pend_skels > 50) pend_skels = 50;
            total_items = queue_real_vis_total + (uint64_t)pend_skels;
        } else {
            queue_real_vis_total = queue_track_total +
                ((queue_sep > 0 && (uint64_t)queue_sep <= queue_track_total) ? UINT64_C(1) : UINT64_C(0));
            total_items = queue_real_vis_total + (uint64_t)queue_tail_skels;
        }
        scroll_ref = &ui->queue_scroll_y;
    } else if (ui->view == MZT_VIEW_SEARCH) {
        if (live_v2) {
            total_items = (uint64_t)ipc->search_hit_count;
        } else if (ipc->conn == MZT_CONN_CONNECTED && ipc->search_count > 0U) {
            total_items = (uint64_t)ipc->search_count;
        } else {
            if (ui->tmp_flt_cache_valid &&
                ui->tmp_flt_cache_view == MZT_VIEW_SEARCH &&
                ui->tmp_flt_cache_cat_gen == ui->catalog_build_gen &&
                strcmp(search_q, mzt_str_or_empty(ui->tmp_flt_cache_query)) == 0) {
                filtered_count = ui->tmp_flt_cache_count;
            } else {
                for (int i = 0; i < ui->catalog.track_count; ++i) {
                    const mzt_cat_track *tr = &ui->catalog.tracks[i];
                    if (str_contains_ci(tr->title, search_q) ||
                        str_contains_ci(tr->artist, search_q) ||
                        str_contains_ci(tr->album, search_q) ||
                        str_contains_ci(tr->path, search_q)) {
                        if (!mzt_ui_ensure_tmp_filtered(ui, filtered_count + 1)) break;
                        ui->tmp_filtered_indices[filtered_count++] = i;
                    }
                }
                ui->tmp_flt_cache_valid = true;
                ui->tmp_flt_cache_view = MZT_VIEW_SEARCH;
                ui->tmp_flt_cache_cat_gen = ui->catalog_build_gen;
                ui->tmp_flt_cache_count = filtered_count;
                (void)mzt_str_assign(&ui->tmp_flt_cache_query, search_q);
            }
            total_items = (uint64_t)filtered_count;
        }
        scroll_ref = &ui->search_scroll_y;
    } else if (ui->view == MZT_VIEW_PLAYLISTS) {
        if (saved_view) {
            total_items = mzt_json_len(saved_items);
            observed_summary(ui, ipc, saved_record);
        } else if (live_playlists) {
            if (ui->selected_is_snapshot) {
                total_items = mzt_playlist_rows_current(ui, ipc) ? (uint64_t)ipc->snapshot_track_count : 0ULL;
            } else if (mzt_playlist_rows_current(ui, ipc)) {
                if (ui->pl_reset_scroll_on_load) {
                    ui->library_scroll_y = 0.0;
                    mzt_smooth_cancel(&ui->list_smooth);
                    ui->pl_reset_scroll_on_load = false;
                    ui->pl_switch_since_ms = 0.0;
                }
                total_items = (uint64_t)ipc->playlist_track_count;
            } else if (ipc->read_failures[MZT_READ_SCOPE_PLAYLIST_TRACKS].failed_request != 0ULL ||
                       ipc->read_failures[MZT_READ_SCOPE_PLAYLISTS].failed_request != 0ULL) {
                pl_table_load_failed = true;
                total_items = 0ULL;
            } else if (!ipc->playlists_loaded ||
                       (ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < ipc->playlist_count)) {
                pl_table_loading = true;
                uint64_t pl_wait_key = UINT64_C(0x504C0001) ^ ipc->connection_generation;
                if (ipc->playlists_loaded && ui->selected_playlist >= 0 &&
                    (size_t)ui->selected_playlist < ipc->playlist_count) {
                    const mzt_playlist_info *pl = &ipc->playlists[ui->selected_playlist];
                    pl_wait_key ^= (uint64_t)pl->id * UINT64_C(0x9E3779B97F4A7C15);
                    for (const unsigned char *p = (const unsigned char *)pl->core_id; *p != '\0'; ++p) {
                        pl_wait_key = (pl_wait_key ^ (uint64_t)*p) * UINT64_C(1099511628211);
                    }
                }
                pl_table_skel_fade = mzt_skel_local_fade(ui, pl_wait_key);
                if (pl_table_skel_fade <= 0.0f) {
                    if (ipc->playlist_track_count > 0U &&
                        (ipc->loaded_playlist_id > 0 || ipc->loaded_playlist_core_id[0] != '\0')) {
                        pl_table_hold_prev = true;
                        ui->pl_switch_holding = true;
                        total_items = (uint64_t)ipc->playlist_track_count;
                        pl_override_scroll_y = ui->pl_hold_scroll_y;
                        pl_use_override_scroll = true;
                    } else {
                        total_items = 0ULL;
                    }
                } else {
                    pl_table_show_skels = true;
                    int rh_est = mzt_ui_current_row_height(ui);
                    if (rh_est < 16) rh_est = 16;
                    int vp_rows = (int)ceilf(sm.table_h / (float)rh_est);
                    if (vp_rows < 1) vp_rows = 1;
                    int skel_cnt = vp_rows;
                    if (ipc->playlists_loaded && ui->selected_playlist >= 0 &&
                        (size_t)ui->selected_playlist < ipc->playlist_count &&
                        ipc->playlists[ui->selected_playlist].track_count > 0) {
                        skel_cnt = ipc->playlists[ui->selected_playlist].track_count;
                    }
                    total_items = (uint64_t)skel_cnt;
                    pl_override_scroll_y = 0.0;
                    pl_use_override_scroll = true;
                }
            } else {
                total_items = 0ULL;
            }
        } else {
            if (ui->tmp_flt_cache_valid &&
                ui->tmp_flt_cache_view == MZT_VIEW_PLAYLISTS &&
                ui->tmp_flt_cache_cat_gen == ui->catalog_build_gen &&
                ui->tmp_flt_cache_is_snap == ui->selected_is_snapshot &&
                ui->tmp_flt_cache_playlist == ui->selected_playlist) {
                filtered_count = ui->tmp_flt_cache_count;
            } else {
                for (int i = 0; i < ui->catalog.track_count; ++i) {
                    bool match = true;
                    if (ui->selected_is_snapshot) match = (i < 12);
                    else if (ui->selected_playlist == 1) match = (ui->catalog.tracks[i].rating >= 90);
                    else if (ui->selected_playlist == 2) match = (strcmp(ui->catalog.tracks[i].genre, "Modal Jazz") == 0 ||
                                                                  strcmp(ui->catalog.tracks[i].genre, "Cool Jazz") == 0);
                    else if (ui->selected_playlist == 3) match = (i % 2 == 0);
                    if (match) {
                        if (!mzt_ui_ensure_tmp_filtered(ui, filtered_count + 1)) break;
                        ui->tmp_filtered_indices[filtered_count++] = i;
                    }
                }
                ui->tmp_flt_cache_valid = true;
                ui->tmp_flt_cache_view = MZT_VIEW_PLAYLISTS;
                ui->tmp_flt_cache_cat_gen = ui->catalog_build_gen;
                ui->tmp_flt_cache_count = filtered_count;
                ui->tmp_flt_cache_is_snap = ui->selected_is_snapshot;
                ui->tmp_flt_cache_playlist = ui->selected_playlist;
            }
            total_items = (uint64_t)filtered_count;
        }
        scroll_ref = &ui->library_scroll_y;
    } else if (ui->view == MZT_VIEW_FILES) {
        total_items = (uint64_t)ui->files_entry_count;
        scroll_ref = &ui->files_scroll_y;
    } else if (ui->view == MZT_VIEW_HISTORY) {
        scroll_ref = &ui->history_view.tabs[ui->history_subtab].y;
    }

    int row_h = (ui->view == MZT_VIEW_SEARCH) ? mzt_ui_current_search_card_height(ui) : mzt_ui_current_row_height(ui);
    if (row_h < 16) row_h = 16;
    if (ui->view == MZT_VIEW_FILES && !files_canvas && !ui->files_restore_pending && ui->files_x.reveal_focus) {
        ui->files_x.reveal_focus = false;
        if (ui->focused_row >= 0) {
            double top = (double)ui->focused_row * row_h;
            *scroll_ref = fmin(top, fmax(*scroll_ref, top + row_h - sm.table_h));
        }
    }
    double *active_scroll_ref = pl_use_override_scroll ? &pl_override_scroll_y : scroll_ref;
    gishur_sliver_spec sl_spec = {
        .total_items = total_items,
        .item_extent = (double)row_h,
        .viewport_origin = *active_scroll_ref,
        .viewport_extent = sm.table_h,
        .overscan = 0U,
    };
    gishur_sliver_window sl_win = {0};
    bool queue_more = ui->view == MZT_VIEW_QUEUE && mzt_queue_footer_visible(ui, ipc);
    double list_max_sc = 0.0;
    double list_real_max_sc = 0.0;
    if (ui->view == MZT_VIEW_QUEUE) {
        double tail_peek = queue_more ? (double)QUEUE_FOOTER_H
            : ((!radio_pending && queue_tail_skels > 0) ? fmin((double)queue_tail_skels * (double)row_h, (double)QUEUE_FOOTER_H) : 0.0);
        list_real_max_sc = (double)queue_real_vis_total * (double)row_h + tail_peek - (double)sm.table_h;
        if (list_real_max_sc < 0.0) list_real_max_sc = 0.0;
        if (radio_pending && queue_sep > 0) {
            list_max_sc = list_real_max_sc;
        } else {
            list_max_sc = (double)total_items * (double)row_h + (queue_more ? QUEUE_FOOTER_H : 0.0) - (double)sm.table_h;
            if (list_max_sc < 0.0) list_max_sc = 0.0;
        }
    } else {
        list_max_sc = (double)total_items * (double)row_h - (double)sm.table_h;
        if (list_max_sc < 0.0) list_max_sc = 0.0;
        list_real_max_sc = list_max_sc;
    }
    ui->last_list_max_scroll = list_max_sc;
    ui->last_list_real_max_scroll = list_real_max_sc;
    bool waiting_live = ipc->conn != MZT_CONN_DEMO;
    bool list_ready = true;
    switch (ui->view) {
    case MZT_VIEW_LIBRARY: list_ready = !waiting_live || ipc->lib_tracks_loaded || total_items > 0U; break;
    case MZT_VIEW_QUEUE: list_ready = !waiting_live || ipc->initial_queue_done; break;
    case MZT_VIEW_SEARCH:
        list_ready = !waiting_live || (!ipc->search_pending &&
            (search_q[0] == '\0' || strcmp(search_q, ipc->search_query) == 0) &&
            (!ipc->search_has_more || *scroll_ref <= list_max_sc));
        break;
    case MZT_VIEW_PLAYLISTS:
        list_ready = !pl_use_override_scroll && !pl_table_loading &&
            (saved_view || !waiting_live || (ui->selected_is_snapshot ? ipc->snapshot_tracks_loaded :
            (ipc->playlists_loaded && (ui->selected_playlist < 0 || total_items > 0U))));
        break;
    case MZT_VIEW_FILES: list_ready = !ui->files_restore_pending && (!waiting_live || !live_v2 || ipc->files_loaded); break;
    default: break;
    }
    /* Show the loaded edge so normal paging can reach a saved position.
     * Only commit the clamp when the target is reachable or the list ends. */
    double loaded_scroll = *active_scroll_ref;
    if (ui->view == MZT_VIEW_LIBRARY && list_ready && ui->library_scroll_restore) {
        ui->library_scroll_restore = live_v2 && total_items > 0 && *active_scroll_ref > list_max_sc &&
            (int)ipc->lib_track_count < ipc->lib_track_total && !ipc->read_failures[MZT_READ_SCOPE_TRACKS].failed_request;
        if (ui->library_scroll_restore) active_scroll_ref = &loaded_scroll;
    }
    if (ui->view != MZT_VIEW_HISTORY && ui->view != MZT_VIEW_EXTENSIONS && list_ready && !mzt_has_any_overlay(ui)) {
        if (total_items > 0ULL) {
            (void)gishur_sliver_compute_window(&sl_spec, &sl_win);
            *active_scroll_ref = (ui->view == MZT_VIEW_QUEUE) ? fmin(fmax(0.0, *active_scroll_ref), list_max_sc) : sl_win.clamped_origin;
        } else {
            *active_scroll_ref = 0.0;
            ui->last_list_max_scroll = 0.0;
            ui->last_list_real_max_scroll = 0.0;
        }
    }
    ui->last_table_total_rows = (ui->view == MZT_VIEW_QUEUE) ? (int)queue_track_total
                              : (pl_table_show_skels ? 0 : (int)total_items);
    int list_first_row = (total_items > 0ULL && row_h > 0) ? (int)floor(*active_scroll_ref / (double)row_h) : 0;
    if (list_first_row < 0) list_first_row = 0;
    if (total_items > 0ULL && (uint64_t)list_first_row >= total_items) list_first_row = (int)(total_items - 1ULL);
    float list_frac_y = (total_items > 0ULL) ? (float)(*active_scroll_ref - (double)list_first_row * (double)row_h) : 0.0f;
    if (list_frac_y < 0.0f) list_frac_y = 0.0f;
    if (list_frac_y >= (float)row_h) list_frac_y = 0.0f;
    sl_win.first_item = (uint64_t)list_first_row;
    uint64_t rem_items = (total_items > sl_win.first_item) ? (total_items - sl_win.first_item) : 0ULL;
    uint32_t max_fit_rows = (uint32_t)ceilf((sm.table_h + list_frac_y) / (float)row_h) + 1U;
    if (max_fit_rows < 1U) max_fit_rows = 1U;
    if (max_fit_rows > 4096U) max_fit_rows = 4096U;
    uint32_t vis_count = (rem_items < (uint64_t)max_fit_rows) ? (uint32_t)rem_items : max_fit_rows;
    if (files_canvas) vis_count = 0U;

    /* Album Grid geometry driven by Ctrl+Scroll albums_art_size (96..260, default 176):
     * cell_w = clamp(art + 28, 160, 320), cell_h = clamp(art + 116, 240, 400). */
    float art_cfg = (float)(cfg->albums_art_size >= 96 && cfg->albums_art_size <= 260 ? cfg->albums_art_size : 176);
    float tile_w = art_cfg + 28.0f;
    if (tile_w < 160.0f) tile_w = 160.0f;
    if (tile_w > 320.0f) tile_w = 320.0f;
    if (tile_w > sm.album_w - 24.0f && sm.album_w > 120.0f) tile_w = floorf(sm.album_w - 24.0f);
    float meta_h = 66.0f; /* 2-line title + YYYY-MM-DD + 5-star row */
    float tile_h = art_cfg + 116.0f;
    if (tile_h < 240.0f) tile_h = 240.0f;
    if (tile_h > 400.0f) tile_h = 400.0f;
    float cover_sz = tile_w - 16.0f;
    if (cover_sz > art_cfg) cover_sz = art_cfg;
    if (cover_sz > tile_h - meta_h - 10.0f) cover_sz = tile_h - meta_h - 10.0f;
    float avail_grid_h = sm.album_h - 18.0f;
    if (avail_grid_h > 110.0f && tile_h > avail_grid_h) {
        tile_h = floorf(avail_grid_h);
        float fit_sz = fmaxf(64.0f, tile_h - meta_h - 8.0f);
        if (fit_sz < cover_sz) {
            cover_sz = fit_sz;
            if (cover_sz + 16.0f < tile_w) tile_w = floorf(cover_sz + 16.0f);
        }
    }
    int album_cols = (int)floorf((sm.album_w - 20.0f + 10.0f) / (tile_w + 10.0f));
    if (album_cols < 1) album_cols = 1;
    if (album_cols > 16) album_cols = 16;

    /* Check if LibraryMusicExplorer has an expanded album & gather ALL its tracks uncapped */
    int expanded_album_idx = -1;
    int drawer_track_count = 0;
    if (ui->view == MZT_VIEW_LIBRARY && ui->library_music_explorer &&
        (ui->explorer_expanded_album_key[0] != '\0' || ui->explorer_expanded_album[0] != '\0')) {
        for (int a = 0; a < ui->catalog.album_count; ++a) {
            bool match = (ui->explorer_expanded_album_key[0] != '\0' && ui->catalog.albums[a].selection_key[0] != '\0')
                ? (strcmp(ui->catalog.albums[a].selection_key, ui->explorer_expanded_album_key) == 0)
                : (strcmp(ui->catalog.albums[a].album, ui->explorer_expanded_album) == 0);
            if (match) {
                expanded_album_idx = a;
                break;
            }
        }
        if (expanded_album_idx >= 0) {
            const mzt_cat_album *exp_alb = &ui->catalog.albums[expanded_album_idx];
            const char *exp_alb_title = exp_alb->album;
            const char *exp_alb_artist = exp_alb->artist;
            for (int i = 0; i < ui->catalog.track_count; ++i) {
                const mzt_cat_track *tr = &ui->catalog.tracks[i];
                if (strcmp(tr->album, exp_alb_title) != 0) continue;
                if (exp_alb_artist[0] != '\0') {
                    const char *tr_artist = tr->album_artist[0] != '\0' ? tr->album_artist : tr->artist;
                    if (strcmp(tr_artist, exp_alb_artist) != 0) continue;
                }
                if (!mzt_ui_ensure_tmp_drawer(ui, drawer_track_count + 1)) break;
                ui->tmp_drawer_indices[drawer_track_count++] = i;
            }
        }
    }
    float drawer_row_h = (float)(cfg->tracks_row_height >= 18 ? cfg->tracks_row_height : 20);
    float drawer_h = (expanded_album_idx >= 0 && drawer_track_count > 0)
        ? (12.0f + 22.0f + (float)drawer_track_count * drawer_row_h + 10.0f)
        : 0.0f;
    if (avail_grid_h < tile_h) avail_grid_h = tile_h;

    int album_total_rows = (ui->catalog.album_count + album_cols - 1) / album_cols;
    double album_row_pitch = (double)tile_h + 8.0;
    /* Row r starts at r * pitch whether a drawer is open or not. The step that
     * scrolls the expanded row away also scrolls its whole drawer away, so a
     * drawer of any height can be read to its end. */
    int drawer_row = drawer_h > 0.0f ? expanded_album_idx / album_cols : -1;
    double drawer_row_top = (double)drawer_row * album_row_pitch;
    double drawer_row_span = album_row_pitch + (double)drawer_h + 8.0;
    double album_max_sc = (double)album_total_rows * album_row_pitch - (double)avail_grid_h;
    if (drawer_row >= 0 && album_max_sc < drawer_row_top + album_row_pitch) {
        album_max_sc += (double)drawer_h + 8.0;
        if (album_max_sc > drawer_row_top) {
            album_max_sc = drawer_row_top + (album_max_sc - drawer_row_top) * album_row_pitch / drawer_row_span;
        }
    }
    if (album_max_sc < 0.0) album_max_sc = 0.0;
    ui->last_album_max_scroll = album_max_sc;
    double album_y = ui->album_scroll_y;
    if (!mzt_has_any_overlay(ui) && ui->view == MZT_VIEW_LIBRARY && (!waiting_live || ipc->lib_albums_loaded)) {
        ui->album_scroll_restore = ui->album_scroll_restore && live_v2 && album_total_rows > 0 &&
            album_y > album_max_sc && (int)ipc->lib_album_count < ipc->lib_album_total &&
            !ipc->read_failures[MZT_READ_SCOPE_ALBUMS].failed_request;
        album_y = fmin(fmax(0.0, album_y), album_max_sc);
        if (!ui->album_scroll_restore) ui->album_scroll_y = album_y;
    }
    int album_first_row = album_row_pitch > 1.0 ? (int)floor(album_y / album_row_pitch) : 0;
    if (album_first_row < 0) album_first_row = 0;
    if (album_first_row > album_total_rows - 1) album_first_row = album_total_rows > 0 ? album_total_rows - 1 : 0;
    float album_frac_y = (album_total_rows > 0 && album_row_pitch > 1.0)
        ? (float)(album_y - (double)album_first_row * album_row_pitch) : 0.0f;
    if (album_frac_y < 0.0f) album_frac_y = 0.0f;
    if (album_frac_y >= (float)album_row_pitch) album_frac_y = 0.0f;
    int album_rows_max = (int)ceilf((avail_grid_h + album_frac_y + 8.0f) / (tile_h + 8.0f)) + 1;
    if (album_first_row == drawer_row) album_frac_y *= (float)(drawer_row_span / album_row_pitch);
    if (album_rows_max < 1) album_rows_max = 1;
    if (album_rows_max > 80) album_rows_max = 80; /* ID_ALBUM_ROW_BASE..ID_EXPLORER_DRAWER-1 */
    int album_start_idx = album_first_row * album_cols;

    int album_vis_limit = album_cols * album_rows_max;
    if (album_vis_limit > 2000) album_vis_limit = 2000; /* ID_ALBUM_TILE_BASE span */
    int album_rem = ui->catalog.album_count - album_start_idx;
    if (album_rem < 0) album_rem = 0;
    int album_vis_count = album_rem < album_vis_limit ? album_rem : album_vis_limit;
    int expanded_row = (expanded_album_idx >= album_start_idx && expanded_album_idx < album_start_idx + album_vis_count)
        ? ((expanded_album_idx - album_start_idx) / album_cols) : -1;

    int facet_row_h = cfg->artists_row_height >= 18 ? cfg->artists_row_height : 18;
    double facet_max_sc = (double)ui->catalog.facet_count * (double)facet_row_h - (double)sm.artist_list_h;
    if (facet_max_sc < 0.0) facet_max_sc = 0.0;
    ui->last_facet_max_scroll = facet_max_sc;
    if (!mzt_has_any_overlay(ui) && ui->view == MZT_VIEW_LIBRARY && (!waiting_live || ipc->lib_artists_loaded)) {
        ui->facet_scroll_y = fmin(fmax(0.0, ui->facet_scroll_y), facet_max_sc);
    }
    int facet_first = (int)floor(ui->facet_scroll_y / (double)facet_row_h);
    if (facet_first < 0) facet_first = 0;
    if (facet_first >= ui->catalog.facet_count) facet_first = 0;
    float facet_frac_y = (ui->catalog.facet_count > 0)
        ? (float)(ui->facet_scroll_y - (double)facet_first * (double)facet_row_h) : 0.0f;
    if (facet_frac_y < 0.0f) facet_frac_y = 0.0f;
    if (facet_frac_y >= (float)facet_row_h) facet_frac_y = 0.0f;
    int facet_cap = (int)ceilf((sm.artist_list_h + facet_frac_y) / (float)facet_row_h) + 1;
    if (facet_cap < 1) facet_cap = 1;
    if (facet_cap > 2000) facet_cap = 2000; /* ID_AS_ROW_BASE span */
    int facet_vis = ui->catalog.facet_count - facet_first;
    if (facet_vis > facet_cap) facet_vis = facet_cap;

    int rs_q_row_h = mzt_rs_queue_row_height(ui);
    bool rs_owned = mzt_queue_slice_owned(ipc);
    bool rs_current = mzt_queue_slice_current(ipc);
    int rs_q_total = rs_owned ? ui->rs_queue_total : 0;
    int rs_q_sep = (queue_sep > 0 && (queue_sep < rs_q_total || (eff_rs != NULL && queue_sep <= rs_q_total))) ? queue_sep : -1;
    int rs_q_real_vis_total = 0;
    int rs_q_vis_total = 0;
    bool rs_more = rs_q_total > 0 && mzt_queue_footer_visible(ui, ipc);
    double rs_q_real_max_sc = 0.0;
    double rs_q_max_sc = 0.0;
    if (radio_pending && rs_q_sep > 0) {
        rs_q_real_vis_total = rs_q_sep + 1;
        int rs_vp_rows = (int)ceilf(sm.rs_queue_h / (float)rs_q_row_h);
        int rs_pend_skels = rs_vp_rows - rs_q_real_vis_total;
        if (rs_pend_skels < 1) rs_pend_skels = 1;
        if (rs_pend_skels > 50) rs_pend_skels = 50;
        rs_q_vis_total = rs_q_real_vis_total + rs_pend_skels;
        rs_q_real_max_sc = (double)rs_q_real_vis_total * (double)rs_q_row_h - (double)sm.rs_queue_h;
        if (rs_q_real_max_sc < 0.0) rs_q_real_max_sc = 0.0;
        rs_q_max_sc = rs_q_real_max_sc;
    } else {
        rs_q_real_vis_total = rs_q_total + (rs_q_sep > 0 ? 1 : 0);
        rs_q_vis_total = rs_q_real_vis_total + queue_tail_skels;
        double rs_tail_peek = rs_more ? (double)QUEUE_FOOTER_H
            : (queue_tail_skels > 0 ? fmin((double)queue_tail_skels * (double)rs_q_row_h, (double)QUEUE_FOOTER_H) : 0.0);
        rs_q_real_max_sc = (double)rs_q_real_vis_total * (double)rs_q_row_h + rs_tail_peek - (double)sm.rs_queue_h;
        if (rs_q_real_max_sc < 0.0) rs_q_real_max_sc = 0.0;
        rs_q_max_sc = (double)rs_q_vis_total * (double)rs_q_row_h + (rs_more ? QUEUE_FOOTER_H : 0.0) - (double)sm.rs_queue_h;
        if (rs_q_max_sc < 0.0) rs_q_max_sc = 0.0;
    }
    ui->last_rs_queue_max_scroll = rs_q_max_sc;
    ui->last_rs_queue_real_max_scroll = rs_q_real_max_sc;
    if (!mzt_has_any_overlay(ui) && (!waiting_live || ipc->initial_queue_done || rs_q_total > 0)) {
        ui->rs_queue_scroll_y = fmin(fmax(0.0, ui->rs_queue_scroll_y), rs_q_max_sc);
    }
    int rs_q_first = (int)floor(ui->rs_queue_scroll_y / (double)rs_q_row_h);
    if (rs_q_first < 0) rs_q_first = 0;
    if (rs_q_first >= rs_q_vis_total) rs_q_first = rs_more ? rs_q_vis_total : 0;
    float rs_q_frac_y = (rs_q_vis_total > 0)
        ? (float)(ui->rs_queue_scroll_y - (double)rs_q_first * (double)rs_q_row_h) : 0.0f;
    if (rs_q_frac_y < 0.0f) rs_q_frac_y = 0.0f;
    if (rs_q_frac_y >= (float)(rs_q_first == rs_q_vis_total ? QUEUE_FOOTER_H : rs_q_row_h)) rs_q_frac_y = 0.0f;
    int rs_q_cap = (int)ceilf((sm.rs_queue_h + rs_q_frac_y) / (float)rs_q_row_h) + 1;
    if (rs_q_cap < 1) rs_q_cap = 1;
    if (rs_q_cap > 2000) rs_q_cap = 2000; /* ID_RS_QUEUE_ROW_BASE span */
    int rs_q_vis = rs_q_vis_total - rs_q_first;
    if (rs_q_vis > rs_q_cap) rs_q_vis = rs_q_cap;

    /* ==================== Full gishur Declaration Pass ==================== */
    bool show_status_bar = mzt_ipc_has_active_job(ipc);
    bool runtime_available = ipc->conn == MZT_CONN_CONNECTED || ipc->conn == MZT_CONN_DEMO;
    bool output_warning = runtime_available && ipc->output_warning[0] != '\0';
    bool stalled = runtime_available && ipc->stalled_occurrence_id[0] != '\0' && ipc->stall_message[0] != '\0';
    int dsd_seconds = mzt_dsd_seconds(ipc, ipc->dsd_prompt_id != 0ULL ? mzt_now_ms() : 0.0);
    uint32_t failed_reads = read_failure_mask(ui, ipc);
    const mzt_ext_info *catalogue_ext = NULL;
    const char *catalogue_notice = NULL;
    if (ui->view == MZT_VIEW_EXTENSIONS && ipc->ext_route_open) {
        for (size_t i = 0U; i < ipc->extension_count; ++i) {
            if (strcmp(ipc->extensions[i].id, ipc->ext_active_id) == 0) {
                catalogue_ext = &ipc->extensions[i];
                break;
            }
        }
        const char *raw_notice = catalogue_state_label(ui, ipc, catalogue_ext);
        if (raw_notice == NULL) {
            ui->catalogue_notice_since_ms = 0.0;
            ui->catalogue_notice_pending = false;
            ui->catalogue_notice_ext_id[0] = '\0';
        } else if (ipc->ext_presentation_fallback) {
            ui->catalogue_notice_since_ms = 0.0;
            ui->catalogue_notice_pending = false;
            catalogue_notice = raw_notice;
        } else {
            if (ui->catalogue_notice_since_ms <= 0.0 ||
                strcmp(ui->catalogue_notice_ext_id, ipc->ext_active_id) != 0) {
                ui->catalogue_notice_since_ms = ui->frame_now_ms;
                cat_copy(ui->catalogue_notice_ext_id, sizeof(ui->catalogue_notice_ext_id), ipc->ext_active_id);
            }
            if ((ui->frame_now_ms - ui->catalogue_notice_since_ms) >= 2000.0) {
                ui->catalogue_notice_pending = false;
                catalogue_notice = raw_notice;
            } else {
                ui->catalogue_notice_pending = true;
            }
        }
    } else {
        ui->catalogue_notice_since_ms = 0.0;
        ui->catalogue_notice_pending = false;
        ui->catalogue_notice_ext_id[0] = '\0';
    }
    float strips_h = (output_warning ? 30.0f : 0.0f) + (stalled ? 30.0f : 0.0f) +
                     (dsd_seconds > 0 ? 30.0f : 0.0f) + (catalogue_notice ? 30.0f : 0.0f);
    for (unsigned i = 1U; failed_reads != 0U && i < MZT_READ_SCOPE_COUNT; ++i) {
        if ((failed_reads & READ_SCOPE_BIT(i)) != 0U) strips_h += 30.0f;
    }
    float body_h = vh
                 - (cfg->show_menu_bar ? mzt_ui_menu_height(ui) : 0.0f)
                 - mzt_ui_player_height(ui)
                 - (cfg->show_nav_bar ? mzt_ui_nav_height(ui) : 0.0f)
                 - (show_status_bar ? 24.0f : 0.0f) - strips_h;
    if (body_h < 120.0f) body_h = 120.0f;

    const mzt_ext_info *active_ext = live_ext ? mzt_pick_browsable_ext(ipc) : NULL;
    const char *active_ext_name_cur = (active_ext != NULL && active_ext->name[0] != '\0')
        ? active_ext->name : "Extensions";
    char nav_attn_lbl_cur[160] = "";
    if (cfg->show_nav_bar) {
        (void)mzt_find_attention_extension(ipc, nav_attn_lbl_cur, sizeof(nav_attn_lbl_cur));
    }

    bool can_scroll_reposition = (ui->view == MZT_VIEW_LIBRARY ||
                                  ui->view == MZT_VIEW_QUEUE ||
                                  ui->view == MZT_VIEW_SEARCH);
    uint32_t gsc_flags = 0U;
    if (ui->menu_compact_menu) gsc_flags |= (1U << 0);
    if (show_status_bar) gsc_flags |= (1U << 1);
    if (ui->psb_open) gsc_flags |= (1U << 2);
    if (ui->library_music_explorer) gsc_flags |= (1U << 3);
    if (ui->queue_synced_banner) gsc_flags |= (1U << 4);
    bool queue_footer = queue_more && rem_items == vis_count;
    bool rs_footer = rs_more && rs_q_first + rs_q_vis == rs_q_vis_total;
    uint8_t queue_footer_state = (uint8_t)(((unsigned)mzt_queue_footer_mode_for(ui, ipc) << 1) |
                                           (mzt_queue_busy(ipc) ? 1U : 0U));
    if (queue_footer) gsc_flags |= (1U << 5);
    if (ipc->radio_tuner_active && !ipc->radio_tuner_dismissed) gsc_flags |= (1U << 6);
    if (search_q[0] != '\0') gsc_flags |= (1U << 7);
    if (player_bar_shows_mini_art(ui)) gsc_flags |= (1U << 8);
    if (mzt_ui_is_personal_provider_active(ipc)) gsc_flags |= (1U << 9);
    if (ui->track_preference < 0) gsc_flags |= (1U << 10);
    if (ipc->stop_after_active) gsc_flags |= (1U << 11);
    if (ui->shuffle_select.selected_index == 3U || ipc->radio_active) gsc_flags |= (1U << 12);
    if (ui->autoplay_enabled) gsc_flags |= (1U << 13);
    if (output_warning) gsc_flags |= (1U << 14);
    if (stalled) gsc_flags |= (1U << 15);
    if (dsd_seconds > 0) gsc_flags |= (1U << 16);
    gsc_flags |= failed_reads << 16U;
    if (mzt_ui_shows_player_volume(ipc)) gsc_flags |= (UINT32_C(1) << 30U);
    if (catalogue_notice) gsc_flags |= (UINT32_C(1) << 31U);

    float cur_menu_h = mzt_ui_menu_height(ui);
    float cur_nav_h = mzt_ui_nav_height(ui);
    float cur_pb_h = mzt_ui_player_height(ui);
    float cur_small_px = mzt_style_info_for(ui, STYLE_SMALL).size;
    float cur_small_bold_px = mzt_style_info_for(ui, STYLE_SMALL_BOLD).size;

    unsigned info_mask = 0;
    if (mzt_right_sidebar_active(cfg, ui->view) && cfg->show_right_track_info) {
        track_info_lines(ui, ipc, info_lines);
        for (int i = 0; i < 6; ++i)
            if (cfg->ti_field_visible[i] && info_lines[i][0]) info_mask |= 1U << i;
    }

    /* The kept layout must have room for the current times. */
    gishur_box times = {0};
    const bool times_fit = !ui->has_gframe || !mzt_find_box(&ui->last_gframe, ID_TIME_TOTAL, &times) ||
                           fabsf(times.width - time_label_w(ui, ipc)) < 1.5f;

    const mzt_gishur_scroll_cache *gsc = &ui->gishur_scroll_cache;
    bool gishur_scroll_hit = can_scroll_reposition && times_fit &&
                             ui->has_gframe &&
                             gsc->valid &&
                             gsc->skin_rev == ui->skin_rev &&
                             gsc->small_px == cur_small_px &&
                             gsc->small_bold_px == cur_small_bold_px &&
                             gsc->vw == vw &&
                             gsc->vh == vh &&
                             gsc->scale_x == ui->scale_x &&
                             gsc->scale_y == ui->scale_y &&
                             gsc->menu_h == cur_menu_h &&
                             gsc->nav_h == cur_nav_h &&
                             gsc->pb_h == cur_pb_h &&
                             gsc->view == ui->view &&
                             gsc->flags == gsc_flags &&
                             gsc->observed_queue == (ipc->queue_observed_id[0] != 0) &&
                             gsc->info_mask == info_mask &&
                             gsc->psb_target == (int)ui->psb_target &&
                             gsc->active_col_count == ui->active_col_count &&
                             memcmp(gsc->col_w, col_w, (size_t)ui->active_col_count * sizeof(float)) == 0 &&
                             gsc->row_h == row_h &&
                             gsc->vis_count == vis_count &&
                             gsc->facet_vis == facet_vis &&
                             gsc->facet_row_h == facet_row_h &&
                             gsc->album_vis_count == album_vis_count &&
                             gsc->album_cols == album_cols &&
                             gsc->album_rows_max == album_rows_max &&
                             gsc->tile_w == tile_w &&
                             gsc->tile_h == tile_h &&
                             gsc->expanded_row == expanded_row &&
                             gsc->drawer_track_count == drawer_track_count &&
                             gsc->drawer_h == drawer_h &&
                             gsc->rs_q_vis == rs_q_vis &&
                             gsc->rs_footer == rs_footer &&
                             gsc->queue_footer_state == queue_footer_state &&
                             gsc->rs_q_row_h == rs_q_row_h &&
                             strcmp(gsc->active_ext_name, active_ext_name_cur) == 0 &&
                             strcmp(gsc->attn_lbl, nav_attn_lbl_cur) == 0 &&
                             memcmp(&gsc->layout, cfg, sizeof(*cfg)) == 0;
    if (gishur_scroll_hit && ((queue_footer && !queue_more_fits(ui, ipc, false)) ||
                              (rs_footer && !queue_more_fits(ui, ipc, true)))) gishur_scroll_hit = false;

    gishur_frame gf = {0};
    bool did_fast_reposition = false;
    if (gishur_scroll_hit) {
        gishur_scroll_update sup[4];
        uint32_t sup_n = 0U;
        if (ui->view == MZT_VIEW_LIBRARY && cfg->show_artist_sidebar) {
            sup[sup_n++] = (gishur_scroll_update){.id = gishur_id_make(ID_AS_VIEWPORT), .offset_x = 0.0f, .offset_y = facet_frac_y};
        }
        if (ui->view == MZT_VIEW_LIBRARY && (cfg->show_album_grid || ui->library_music_explorer)) {
            sup[sup_n++] = (gishur_scroll_update){.id = gishur_id_make(ID_ALBUM_GRID), .offset_x = 0.0f, .offset_y = album_frac_y};
        }
        if (ui->view != MZT_VIEW_LIBRARY || (!ui->library_music_explorer && cfg->show_tracks_pane)) {
            sup[sup_n++] = (gishur_scroll_update){.id = gishur_id_make(ID_LIST_VIEWPORT), .offset_x = 0.0f, .offset_y = list_frac_y};
        }
        if (mzt_right_sidebar_active(cfg, ui->view) && cfg->show_right_queue) {
            sup[sup_n++] = (gishur_scroll_update){.id = gishur_id_make(ID_RS_QUEUE_LIST), .offset_x = 0.0f, .offset_y = rs_q_frac_y};
        }
        if (gishur_reposition_scrolls(ui->gctx, sup, sup_n, &gf) == GISHUR_OK &&
            gf.node_count == gsc->node_count) {
            if (ui->view == MZT_VIEW_LIBRARY && cfg->show_artist_sidebar &&
                facet_vis > 0 && mzt_ui_ensure_vis_facets(ui, facet_vis)) {
                for (int i = 0; i < facet_vis; ++i) {
                    ui->vis_facet_indices[ui->vis_facet_count++] = facet_first + i;
                }
            }
            if (ui->view == MZT_VIEW_LIBRARY && (cfg->show_album_grid || ui->library_music_explorer) &&
                album_vis_count > 0 && mzt_ui_ensure_vis_albums(ui, album_vis_count)) {
                for (int i = 0; i < album_vis_count; ++i) {
                    ui->vis_album_indices[ui->vis_album_count++] = album_start_idx + i;
                }
            }
            ui->last_gframe = gf;
            ui->has_gframe = true;
            if (ui->box_lut_valid) {
                ui->box_lut_boxes = gf.boxes;
                ui->box_lut_seq = gf.sequence;
            } else {
                mzt_box_lut_rebuild(ui, &gf);
            }
            did_fast_reposition = true;
        }
    }

    if (!did_fast_reposition) {
    ui->env_rev++;
    gishur_solve_config gcfg = {
        .viewport_width = vw,
        .viewport_height = vh,
        .env_rev = gishur_rev_make(ui->env_rev),
        .mode_flags = GISHUR_MODE_CORE | GISHUR_MODE_TRACKS | GISHUR_MODE_SLIVER,
        .text_host = {.measure = mzt_gishur_umber_measure, .user_data = ui},
    };
    if (gishur_frame_begin(ui->gctx, &gcfg) != GISHUR_OK) return false;

    gishur_decl root = gishur_decl_default(gishur_id_make(ID_ROOT), gishur_node_idx_invalid());
    root.axis = GISHUR_AXIS_VERTICAL;
    root.cross_align = GISHUR_ALIGN_STRETCH;
    root.width = gishur_size_fixed(vw);
    root.height = gishur_size_fixed(vh);
    gishur_node_idx n_root = mzt_push_node(ui->gctx, &root);

    /* 1. Top Menu Bar (skin menu_height, default 22 px, exact 10 menus or compact hamburger mode) */
    if (cfg->show_menu_bar) {
        float menu_h = mzt_ui_menu_height(ui);
        gishur_decl ms = gishur_decl_default(gishur_id_make(ID_MENU_STRIP), n_root);
        ms.axis = GISHUR_AXIS_HORIZONTAL;
        ms.cross_align = GISHUR_ALIGN_CENTER;
        ms.width = gishur_size_grow(0.0f, 0.0f);
        ms.height = gishur_size_fixed(menu_h);
        ms.padding = gishur_edges_xy(4.0f, 0.0f);
        ms.gap = 0.0f;
        gishur_node_idx n_ms = mzt_push_node(ui->gctx, &ms);

        if (ui->menu_compact_menu) {
            gishur_decl mi = gishur_decl_default(gishur_id_make(ID_MENU_ITEM_BASE), n_ms);
            mi.width = gishur_size_fixed(64.0f);
            mi.height = gishur_size_fixed(menu_h);
            mzt_push_node(ui->gctx, &mi);
        } else {
            for (int i = 0; i < 10; ++i) {
                float mw = mzt_measure_text_w(ui, MZT_MENU_ITEMS[i], STYLE_SMALL_MEDIUM) + 18.0f;
                gishur_decl mi = gishur_decl_default(gishur_id_make((uint64_t)(ID_MENU_ITEM_BASE + i)), n_ms);
                mi.width = gishur_size_fixed(mw);
                mi.height = gishur_size_fixed(menu_h);
                mzt_push_node(ui->gctx, &mi);
            }
        }
    }

    /* 2. Top PlayerBar */
    if (!cfg->player_bar_bottom) {
        push_player_bar_nodes(ui, ipc, n_root);
    }

    /* 3. NavigationBar (skin nav_height, default 34 px, 30 px tab pills, 16 px divider before Extensions v) */
    if (cfg->show_nav_bar) {
        float nav_h = mzt_ui_nav_height(ui);
        gishur_decl nb = gishur_decl_default(gishur_id_make(ID_NAV_BAR), n_root);
        nb.axis = GISHUR_AXIS_HORIZONTAL;
        nb.cross_align = GISHUR_ALIGN_CENTER;
        nb.width = gishur_size_grow(0.0f, 0.0f);
        nb.height = gishur_size_fixed(nav_h);
        nb.padding = gishur_edges_xy(10.0f, 2.0f);
        nb.gap = 2.0f;
        gishur_node_idx n_nb = mzt_push_node(ui->gctx, &nb);

        for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
            mzt_view tv = cfg->tab_order[i];
            if ((int)tv < 0 || (int)tv >= MZT_NAV_TAB_COUNT || !cfg->tab_visible[(int)tv]) continue;
            if (tv == MZT_VIEW_EXTENSIONS) {
                gishur_decl dv = gishur_decl_default(gishur_id_make(ID_NAV_EXT_DIV), n_nb);
                dv.width = gishur_size_fixed(13.0f);
                dv.height = gishur_size_fixed(16.0f);
                mzt_push_node(ui->gctx, &dv);
            }
            const char *lbl = (tv == MZT_VIEW_EXTENSIONS)
                ? ((active_ext != NULL && active_ext->name[0] != '\0') ? active_ext->name : "Extensions")
                : mzt_view_label(tv);
            float extra = (tv == MZT_VIEW_EXTENSIONS) ? 52.0f : 36.0f;
            float tw = mzt_measure_text_w(ui, lbl, STYLE_SMALL_BOLD) + extra;
            gishur_decl tb = gishur_decl_default(gishur_id_make((uint64_t)(ID_NAV_TAB_BASE + (int)tv)), n_nb);
            tb.width = gishur_size_fixed(tw);
            tb.height = gishur_size_fixed(30.0f);
            mzt_push_node(ui->gctx, &tb);
        }

        gishur_decl nsp = gishur_decl_default(gishur_id_make(ID_NAV_SPACER), n_nb);
        nsp.width = gishur_size_grow(0.0f, 0.0f);
        nsp.height = gishur_size_fixed(1.0f);
        mzt_push_node(ui->gctx, &nsp);

        char attn_lbl[160] = "";
        const mzt_ext_info *attn_ext = mzt_find_attention_extension(ipc, attn_lbl, sizeof(attn_lbl));
        if (attn_ext != NULL && attn_lbl[0] != '\0') {
            float aw = mzt_measure_text_w(ui, attn_lbl, STYLE_CAPTION) + 32.0f;
            if (aw > 260.0f) aw = 260.0f;
            gishur_decl ab = gishur_decl_default(gishur_id_make(ID_NAV_EXT_ATTENTION), n_nb);
            ab.width = gishur_size_fixed(aw);
            ab.height = gishur_size_fixed(24.0f);
            mzt_push_node(ui->gctx, &ab);
        }
    }

    if (dsd_seconds > 0) push_status_strip(ui, n_root, ID_S3D_DSD);
    if (output_warning) push_status_strip(ui, n_root, ID_S3D_OUTPUT);
    if (stalled) push_status_strip(ui, n_root, ID_S3D_STALL);
    if (catalogue_notice) push_status_strip(ui, n_root, ID_S3D_CATALOGUE);
    for (unsigned i = 1U; failed_reads != 0U && i < MZT_READ_SCOPE_COUNT; ++i) {
        if ((failed_reads & READ_SCOPE_BIT(i)) != 0U) push_status_strip(ui, n_root, ID_S3D_READ_BASE + i);
    }

    /* 4. Main Workspace Body */
    gishur_decl body = gishur_decl_default(gishur_id_make(ID_BODY), n_root);
    body.axis = GISHUR_AXIS_HORIZONTAL;
    body.cross_align = GISHUR_ALIGN_STRETCH;
    body.width = gishur_size_grow(0.0f, 0.0f);
    body.height = gishur_size_grow(0.0f, 0.0f);
    body.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
    gishur_node_idx n_body = mzt_push_node(ui->gctx, &body);

    /* 4a. Left Sidebar: ArtistSidebar (Library) OR Playlists Sidebar */
    if (ui->view == MZT_VIEW_LIBRARY && cfg->show_artist_sidebar) {
        gishur_decl as = gishur_decl_default(gishur_id_make(ID_ARTIST_SIDEBAR), n_body);
        as.axis = GISHUR_AXIS_VERTICAL;
        as.cross_align = GISHUR_ALIGN_STRETCH;
        as.width = gishur_size_fixed(cfg->artist_sidebar_width);
        as.height = gishur_size_grow(0.0f, 0.0f);
        as.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        gishur_node_idx n_as = mzt_push_node(ui->gctx, &as);

        gishur_decl asv = gishur_decl_default(gishur_id_make(ID_AS_VIEWPORT), n_as);
        asv.axis = GISHUR_AXIS_VERTICAL;
        asv.cross_align = GISHUR_ALIGN_STRETCH;
        asv.width = gishur_size_grow(0.0f, 0.0f);
        asv.height = gishur_size_grow(0.0f, 0.0f);
        asv.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        asv.attach = mzt_attach_scroll_y(ui->gctx, facet_frac_y);
        gishur_node_idx n_asv = mzt_push_node(ui->gctx, &asv);

        if (facet_vis > 0 && mzt_ui_ensure_vis_facets(ui, facet_vis)) {
            for (int i = 0; i < facet_vis; ++i) {
                ui->vis_facet_indices[ui->vis_facet_count++] = facet_first + i;
                gishur_decl fr = gishur_decl_default(gishur_id_make((uint64_t)(ID_AS_ROW_BASE + i)), n_asv);
                fr.width = gishur_size_grow(0.0f, 0.0f);
                fr.height = gishur_size_fixed((float)facet_row_h);
                mzt_push_node(ui->gctx, &fr);
            }
        }
        if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_ARTISTS) {
            gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_as);
            psb.width = gishur_size_grow(0.0f, 0.0f);
            psb.height = gishur_size_fixed(28.0f);
            mzt_push_node(ui->gctx, &psb);
        }
    } else if (ui->view == MZT_VIEW_PLAYLISTS) {
        float pl_w = (float)(cfg->playlists_split_sizes[0] >= 180 ? cfg->playlists_split_sizes[0] : 269);
        if (pl_w > vw - 360.0f) pl_w = vw - 360.0f;
        if (pl_w < 180.0f) pl_w = 180.0f;
        float pl_row_h = (float)(cfg->playlists_list_row_height >= 24 ? cfg->playlists_list_row_height : 32);
        float spacer_h = build_playlists_sidebar_entries(ui, ipc, use_ipc_playlists, body_h, pl_row_h);

        /* Compute total sidebar content height and clamp scroll cleanly */
        double total_sb_h = 0.0;
        for (int i = 0; i < ui->pl_sb_count; ++i) {
            total_sb_h += (ui->pl_sb_entries[i].kind == MZT_PL_SB_SPACER)
                ? (double)spacer_h : (double)pl_row_h;
        }
        double sb_max_sc = total_sb_h - (double)body_h;
        if (sb_max_sc < 0.0) sb_max_sc = 0.0;
        ui->last_playlist_sidebar_max_scroll = sb_max_sc;
        if (ui->playlist_sidebar_scroll_y < 0.0) ui->playlist_sidebar_scroll_y = 0.0;
        if (ui->playlist_sidebar_scroll_y > sb_max_sc && (!waiting_live ||
            (ipc->playlists_loaded && ipc->snapshots_loaded))) ui->playlist_sidebar_scroll_y = sb_max_sc;

        gishur_decl ss = gishur_decl_default(gishur_id_make(ID_SEC_SIDEBAR), n_body);
        ss.axis = GISHUR_AXIS_VERTICAL;
        ss.cross_align = GISHUR_ALIGN_STRETCH;
        ss.width = gishur_size_fixed(pl_w);
        ss.height = gishur_size_grow(0.0f, 0.0f);
        ss.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        gishur_node_idx n_ss = mzt_push_node(ui->gctx, &ss);

        double pl_first_y = 0.0;
        int pl_first_idx = 0;
        while (pl_first_idx < ui->pl_sb_count) {
            double eh = (ui->pl_sb_entries[pl_first_idx].kind == MZT_PL_SB_SPACER)
                ? (double)spacer_h : (double)pl_row_h;
            if (pl_first_y + eh > ui->playlist_sidebar_scroll_y) break;
            pl_first_y += eh;
            pl_first_idx++;
        }
        float pl_sb_frac_y = (pl_first_idx < ui->pl_sb_count)
            ? (float)(ui->playlist_sidebar_scroll_y - pl_first_y) : 0.0f;
        if (pl_sb_frac_y < 0.0f) pl_sb_frac_y = 0.0f;

        gishur_decl pvp = gishur_decl_default(gishur_id_make(ID_PL_SB_VIEWPORT), n_ss);
        pvp.axis = GISHUR_AXIS_VERTICAL;
        pvp.cross_align = GISHUR_ALIGN_STRETCH;
        pvp.width = gishur_size_grow(0.0f, 0.0f);
        pvp.height = gishur_size_grow(0.0f, 0.0f);
        pvp.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        pvp.attach = mzt_attach_scroll_y(ui->gctx, pl_sb_frac_y);
        gishur_node_idx n_pvp = mzt_push_node(ui->gctx, &pvp);

        double cur_y = pl_first_y;
        int slot = 0;
        for (int i = pl_first_idx; i < ui->pl_sb_count && slot < 2000; ++i) {
            double eh = (ui->pl_sb_entries[i].kind == MZT_PL_SB_SPACER)
                ? (double)spacer_h : (double)pl_row_h;
            if (cur_y >= ui->playlist_sidebar_scroll_y + (double)body_h + (double)pl_row_h) {
                break;
            }
            if (!mzt_ui_ensure_vis_pl_sb(ui, ui->vis_pl_sb_count + 1)) break;
            ui->vis_pl_sb_indices[ui->vis_pl_sb_count++] = i;
            gishur_decl it = gishur_decl_default(gishur_id_make((uint64_t)(ID_PL_SB_ROW_BASE + slot)), n_pvp);
            it.width = gishur_size_grow(0.0f, 0.0f);
            it.height = gishur_size_fixed((float)eh);
            mzt_push_node(ui->gctx, &it);
            slot++;
            cur_y += eh;
        }
    }

    /* 4b. Center Pane */
    gishur_decl cp = gishur_decl_default(gishur_id_make(ID_CENTER_PANE), n_body);
    cp.axis = GISHUR_AXIS_VERTICAL;
    cp.cross_align = GISHUR_ALIGN_STRETCH;
    cp.width = gishur_size_grow(200.0f, 0.0f);
    cp.height = gishur_size_grow(0.0f, 0.0f);
    cp.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
    gishur_node_idx n_cp = mzt_push_node(ui->gctx, &cp);

    /* Branch center pane by active view */
    if (ui->view == MZT_VIEW_LIBRARY) {
        float h_alb = 0.0f;
        float h_trk = body_h;
        bool show_tracks = !ui->library_music_explorer && cfg->show_tracks_pane;
        if (show_tracks && cfg->show_album_grid) {
            mzt_compute_center_split_heights(cfg, body_h, &h_alb, &h_trk);
        }
        if (cfg->show_album_grid || ui->library_music_explorer) {
            gishur_decl ap = gishur_decl_default(gishur_id_make(ID_ALBUM_PANE), n_cp);
            ap.axis = GISHUR_AXIS_VERTICAL;
            ap.cross_align = GISHUR_ALIGN_STRETCH;
            ap.width = gishur_size_grow(0.0f, 0.0f);
            ap.height = (ui->library_music_explorer || !show_tracks)
                ? gishur_size_grow(120.0f, 0.0f) : gishur_size_fixed(h_alb);
            ap.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            gishur_node_idx n_ap = mzt_push_node(ui->gctx, &ap);

            gishur_decl ag = gishur_decl_default(gishur_id_make(ID_ALBUM_GRID), n_ap);
            ag.axis = GISHUR_AXIS_VERTICAL;
            ag.cross_align = GISHUR_ALIGN_STRETCH;
            ag.width = gishur_size_grow(0.0f, 0.0f);
            ag.height = gishur_size_grow(0.0f, 0.0f);
            ag.padding = gishur_edges_xy(10.0f, 8.0f);
            ag.gap = 8.0f;
            ag.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            ag.attach = mzt_attach_scroll_y(ui->gctx, album_frac_y);
            gishur_node_idx n_ag = mzt_push_node(ui->gctx, &ag);

            int placed = 0;
            int r_idx = 0;
            while (placed < album_vis_count && r_idx < album_rows_max) {
                gishur_decl ar = gishur_decl_default(gishur_id_make((uint64_t)(ID_ALBUM_ROW_BASE + r_idx)), n_ag);
                ar.axis = GISHUR_AXIS_HORIZONTAL;
                ar.cross_align = GISHUR_ALIGN_START;
                ar.width = gishur_size_grow(0.0f, 0.0f);
                ar.height = gishur_size_fixed(tile_h);
                ar.gap = 10.0f;
                gishur_node_idx n_ar = mzt_push_node(ui->gctx, &ar);
                for (int c = 0; c < album_cols && placed < album_vis_count; ++c) {
                    if (!mzt_ui_ensure_vis_albums(ui, ui->vis_album_count + 1)) break;
                    ui->vis_album_indices[ui->vis_album_count++] = album_start_idx + placed;
                    gishur_decl tile = gishur_decl_default(
                        gishur_id_make((uint64_t)(ID_ALBUM_TILE_BASE + placed)), n_ar);
                    tile.width = gishur_size_fixed(tile_w);
                    tile.height = gishur_size_fixed(tile_h);
                    mzt_push_node(ui->gctx, &tile);
                    placed++;
                }

                /* LibraryMusicExplorer uncapped inline tracklist drawer directly below the clicked album's row */
                if (ui->library_music_explorer && r_idx == expanded_row && drawer_track_count > 0) {
                    gishur_decl drw = gishur_decl_default(gishur_id_make(ID_EXPLORER_DRAWER), n_ag);
                    drw.axis = GISHUR_AXIS_VERTICAL;
                    drw.cross_align = GISHUR_ALIGN_STRETCH;
                    drw.width = gishur_size_grow(0.0f, 0.0f);
                    drw.height = gishur_size_fixed(drawer_h);
                    drw.padding = gishur_edges_make(8.0f, 8.0f, 12.0f, 6.0f);
                    gishur_node_idx n_drw = mzt_push_node(ui->gctx, &drw);

                    gishur_decl dh = gishur_decl_default(gishur_id_make(ID_EXPLORER_HDR), n_drw);
                    dh.width = gishur_size_grow(0.0f, 0.0f);
                    dh.height = gishur_size_fixed(22.0f);
                    mzt_push_node(ui->gctx, &dh);
                }
                r_idx++;
            }
            if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_ALBUMS) {
                gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_ap);
                psb.width = gishur_size_grow(0.0f, 0.0f);
                psb.height = gishur_size_fixed(28.0f);
                mzt_push_node(ui->gctx, &psb);
            }
        }

        if (show_tracks) {
            gishur_decl tp = gishur_decl_default(gishur_id_make(ID_TABLE_PANE), n_cp);
            tp.axis = GISHUR_AXIS_VERTICAL;
            tp.cross_align = GISHUR_ALIGN_STRETCH;
            tp.width = gishur_size_grow(0.0f, 0.0f);
            tp.height = cfg->show_album_grid ? gishur_size_fixed(h_trk) : gishur_size_grow(0.0f, 0.0f);
            tp.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            gishur_node_idx n_tp = mzt_push_node(ui->gctx, &tp);

            gishur_decl thd = gishur_decl_default(gishur_id_make(ID_TABLE_HEADER), n_tp);
            thd.axis = GISHUR_AXIS_HORIZONTAL;
            thd.cross_align = GISHUR_ALIGN_CENTER;
            thd.width = gishur_size_grow(0.0f, 0.0f);
            thd.height = gishur_size_fixed(22.0f);
            thd.padding = gishur_edges_xy(8.0f, 0.0f);
            thd.gap = 6.0f;
            gishur_node_idx n_th = mzt_push_node(ui->gctx, &thd);
            for (int c = 0; c < ui->active_col_count; ++c) {
                gishur_decl ch = gishur_decl_default(gishur_id_make((uint64_t)(ID_TH_BASE + c)), n_th);
                ch.width = gishur_size_fixed(col_w[c]);
                ch.height = gishur_size_fixed(18.0f);
                mzt_push_node(ui->gctx, &ch);
            }

            gishur_decl la = gishur_decl_default(gishur_id_make(ID_LIST_ROW_AREA), n_tp);
            la.axis = GISHUR_AXIS_HORIZONTAL;
            la.cross_align = GISHUR_ALIGN_STRETCH;
            la.width = gishur_size_grow(0.0f, 0.0f);
            la.height = gishur_size_grow(0.0f, 0.0f);
            la.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            gishur_node_idx n_la = mzt_push_node(ui->gctx, &la);

            gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_la);
            lvp.axis = GISHUR_AXIS_VERTICAL;
            lvp.cross_align = GISHUR_ALIGN_STRETCH;
            lvp.width = gishur_size_grow(0.0f, 0.0f);
            lvp.height = gishur_size_grow(0.0f, 0.0f);
            lvp.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            lvp.attach = mzt_attach_scroll_y(ui->gctx, list_frac_y);
            gishur_node_idx n_lvp = mzt_push_node(ui->gctx, &lvp);

            float cell_h = (float)row_h - 2.0f;
            if (cell_h < 16.0f) cell_h = 16.0f;
            for (uint32_t slot = 0U; slot < vis_count; ++slot) {
                uint64_t rid = (uint64_t)ID_ROW_BASE + (uint64_t)slot * 16ULL;
                gishur_decl rw = gishur_decl_default(gishur_id_make(rid), n_lvp);
                rw.axis = GISHUR_AXIS_HORIZONTAL;
                rw.cross_align = GISHUR_ALIGN_CENTER;
                rw.width = gishur_size_grow(0.0f, 0.0f);
                rw.height = gishur_size_fixed((float)row_h);
                rw.padding = gishur_edges_xy(8.0f, 0.0f);
                rw.gap = 6.0f;
                gishur_node_idx n_rw = mzt_push_node(ui->gctx, &rw);
                for (int c = 0; c < ui->active_col_count; ++c) {
                    gishur_decl cell = gishur_decl_default(gishur_id_make(rid + UINT64_C(1) + (uint64_t)c), n_rw);
                    cell.width = gishur_size_fixed(col_w[c]);
                    cell.height = gishur_size_fixed(cell_h);
                    mzt_push_node(ui->gctx, &cell);
                }
            }
            if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_TRACKS) {
                gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_tp);
                psb.width = gishur_size_grow(0.0f, 0.0f);
                psb.height = gishur_size_fixed(28.0f);
                mzt_push_node(ui->gctx, &psb);
            }
        }
    } else if (ui->view == MZT_VIEW_SEARCH) {
        /* Top full-width search bar + right status indicator (Ctrl+F fuzzy, hidden-matches count) */
        gishur_decl tb = gishur_decl_default(gishur_id_make(ID_VIEW_TOOLBAR), n_cp);
        tb.axis = GISHUR_AXIS_HORIZONTAL;
        tb.cross_align = GISHUR_ALIGN_CENTER;
        tb.width = gishur_size_grow(0.0f, 0.0f);
        tb.height = gishur_size_fixed(40.0f);
        tb.padding = gishur_edges_xy(8.0f, 6.0f);
        tb.gap = 8.0f;
        gishur_node_idx n_tb = mzt_push_node(ui->gctx, &tb);

        gishur_decl sb = gishur_decl_default(gishur_id_make(ID_SEARCH_BOX), n_tb);
        sb.axis = GISHUR_AXIS_HORIZONTAL;
        sb.cross_align = GISHUR_ALIGN_CENTER;
        sb.width = gishur_size_grow(200.0f, 0.0f);
        sb.height = gishur_size_fixed(28.0f);
        sb.padding = gishur_edges_make(8.0f, 6.0f, 0.0f, 0.0f);
        gishur_node_idx n_sb = mzt_push_node(ui->gctx, &sb);
        if (search_q[0] != '\0') {
            gishur_decl sp = gishur_decl_default(gishur_id_make(ID_NAV_SPACER + 50U), n_sb);
            sp.width = gishur_size_grow(0.0f, 0.0f);
            sp.height = gishur_size_fixed(1.0f);
            mzt_push_node(ui->gctx, &sp);
            gishur_decl sc = gishur_decl_default(gishur_id_make(ID_SEARCH_CLEAR), n_sb);
            sc.width = gishur_size_fixed(20.0f);
            sc.height = gishur_size_fixed(20.0f);
            mzt_push_node(ui->gctx, &sc);
        }

        gishur_decl sum = gishur_decl_default(gishur_id_make(ID_TOOLBAR_SUMMARY), n_tb);
        sum.width = gishur_size_fixed(280.0f);
        sum.height = gishur_size_fixed(20.0f);
        mzt_push_node(ui->gctx, &sum);

        gishur_decl la = gishur_decl_default(gishur_id_make(ID_LIST_ROW_AREA), n_cp);
        la.axis = GISHUR_AXIS_HORIZONTAL;
        la.cross_align = GISHUR_ALIGN_STRETCH;
        la.width = gishur_size_grow(0.0f, 0.0f);
        la.height = gishur_size_grow(0.0f, 0.0f);
        la.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        gishur_node_idx n_la = mzt_push_node(ui->gctx, &la);

        gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_la);
        lvp.axis = GISHUR_AXIS_VERTICAL;
        lvp.cross_align = GISHUR_ALIGN_STRETCH;
        lvp.width = gishur_size_grow(0.0f, 0.0f);
        lvp.height = gishur_size_grow(0.0f, 0.0f);
        lvp.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        lvp.attach = mzt_attach_scroll_y(ui->gctx, list_frac_y);
        gishur_node_idx n_lvp = mzt_push_node(ui->gctx, &lvp);

        for (uint32_t slot = 0U; slot < vis_count; ++slot) {
            uint64_t rid = (uint64_t)ID_ROW_BASE + (uint64_t)slot * 16ULL;
            gishur_decl rw = gishur_decl_default(gishur_id_make(rid), n_lvp);
            rw.width = gishur_size_grow(0.0f, 0.0f);
            rw.height = gishur_size_fixed((float)row_h);
            mzt_push_node(ui->gctx, &rw);
        }
    } else if (ui->view == MZT_VIEW_HISTORY) {
        /* Rendered via shared mzt_ui_emit_history_panel() directly into ID_CENTER_PANE */
        gishur_decl hv = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_cp);
        hv.width = gishur_size_grow(0.0f, 0.0f);
        hv.height = gishur_size_grow(0.0f, 0.0f);
        mzt_push_node(ui->gctx, &hv);
    } else if (ui->view == MZT_VIEW_EXTENSIONS) {
        /* Unified 1-row Extensions Hub Header:
         * [Back][Fwd] [Breadcrumbs/Status/Search title] [Centered destination tabs + overflow] [Search pill] [Account] [Overflow] */
        gishur_decl sh = gishur_decl_default(gishur_id_make(ID_EXT_SUBHDR), n_cp);
        sh.axis = GISHUR_AXIS_HORIZONTAL;
        sh.cross_align = GISHUR_ALIGN_CENTER;
        sh.width = gishur_size_grow(0.0f, 0.0f);
        sh.height = gishur_size_fixed(40.0f);
        sh.padding = gishur_edges_xy(10.0f, 6.0f);
        sh.gap = 6.0f;
        gishur_node_idx n_sh = mzt_push_node(ui->gctx, &sh);

        gishur_decl bk = gishur_decl_default(gishur_id_make(ID_EXT_BACK), n_sh);
        bk.width = gishur_size_fixed(26.0f); bk.height = gishur_size_fixed(26.0f);
        mzt_push_node(ui->gctx, &bk);
        gishur_decl fw = gishur_decl_default(gishur_id_make(ID_EXT_FORWARD), n_sh);
        fw.width = gishur_size_fixed(26.0f); fw.height = gishur_size_fixed(26.0f);
        mzt_push_node(ui->gctx, &fw);

        bool in_crumbs = (ui->ext_nav_count > 0 || (live_ext && ipc->ext_in_detail));
        char hdr_progress[96];
        const char *hdr_refresh = live_ext ? mzt_ext_refresh_label(ipc, hdr_progress, sizeof(hdr_progress)) : NULL;
        const char *hdr_search_q = (live_ext && ipc->ext_search_active_query[0] != '\0')
            ? ipc->ext_search_active_query : "";
        bool show_title = (hdr_refresh != NULL) || in_crumbs || (hdr_search_q[0] != '\0');
        if (show_title) {
            float title_w = 240.0f;
            if (hdr_refresh != NULL) {
                title_w = mzt_measure_text_w(ui, hdr_refresh, STYLE_SMALL_BOLD) +
                          (ipc->ext_detail_load_failed && !ipc->ext_loading ? 88.0f : 16.0f);
                if (title_w < 110.0f) title_w = 110.0f;
                if (title_w > 240.0f) title_w = 240.0f;
            } else if (!in_crumbs) {
                const char *stitle = mzt_arena_printf(ui, "Search: %s", hdr_search_q);
                title_w = mzt_measure_text_w(ui, stitle, STYLE_SMALL_BOLD) + 12.0f;
                if (title_w < 80.0f) title_w = 80.0f;
                if (title_w > 220.0f) title_w = 220.0f;
            }
            gishur_decl et = gishur_decl_default(gishur_id_make(ID_EXT_TITLE), n_sh);
            et.width = gishur_size_fixed(title_w); et.height = gishur_size_fixed(26.0f);
            et.flags |= GISHUR_DECL_CLIP;
            mzt_push_node(ui->gctx, &et);
        }

        gishur_decl dbar = gishur_decl_default(gishur_id_make(ID_EXT_DEST_BAR), n_sh);
        dbar.width = gishur_size_grow(60.0f, 0.0f);
        dbar.height = gishur_size_fixed(26.0f);
        dbar.flags |= GISHUR_DECL_CLIP;
        mzt_push_node(ui->gctx, &dbar);

        const char *ext_q_cur = p6_text_input_text(&ui->ext_search_input);
        bool ext_search_want = ui->ext_search_open || ui->ext_search_input.focused || ext_q_cur[0] != '\0';
        mzt_ext_search_sync_target(ui, ext_search_want, ui->frame_now_ms);
        gishur_decl esb = gishur_decl_default(gishur_id_make(ID_EXT_SEARCH_BOX), n_sh);
        esb.width = gishur_size_fixed(28.0f); esb.height = gishur_size_fixed(26.0f);
        mzt_push_node(ui->gctx, &esb);

        const mzt_ext_info *hdr_ext = mzt_pick_browsable_ext(ipc);
        mzt_ext_acct_btn_mode acct_mode = mzt_ext_acct_button_mode(ui, ipc, hdr_ext);
        if (acct_mode == MZT_EXT_ACCT_BTN_AVATAR) {
            gishur_decl eac = gishur_decl_default(gishur_id_make(ID_EXT_ACCT_BTN), n_sh);
            eac.width = gishur_size_fixed(28.0f); eac.height = gishur_size_fixed(28.0f);
            mzt_push_node(ui->gctx, &eac);
        } else {
            if (acct_mode == MZT_EXT_ACCT_BTN_SIGN_IN) {
                gishur_decl eac = gishur_decl_default(gishur_id_make(ID_EXT_ACCT_BTN), n_sh);
                eac.width = gishur_size_fixed(78.0f); eac.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->gctx, &eac);
            }
            gishur_decl emore = gishur_decl_default(gishur_id_make(ID_EXT_MORE_BTN), n_sh);
            emore.width = gishur_size_fixed(30.0f); emore.height = gishur_size_fixed(26.0f);
            mzt_push_node(ui->gctx, &emore);
        }

        /* Vertically scrollable uncapped catalogue body */
        gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_cp);
        lvp.axis = GISHUR_AXIS_VERTICAL;
        lvp.cross_align = GISHUR_ALIGN_CENTER;
        lvp.main_align = GISHUR_ALIGN_CENTER;
        lvp.width = gishur_size_grow(0.0f, 0.0f);
        lvp.height = gishur_size_grow(0.0f, 0.0f);
        lvp.padding = gishur_edges_xy(14.0f, 6.0f);
        lvp.gap = 8.0f;
        lvp.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        gishur_node_idx n_lvp = mzt_push_node(ui->gctx, &lvp);

        if (live_ext && !ipc->ext_route_open && ipc->ext_error[0] != '\0') {
            gishur_decl rbtn = gishur_decl_default(gishur_id_make(ID_EXT_RETRY_BTN), n_lvp);
            rbtn.width = gishur_size_fixed(96.0f);
            rbtn.height = gishur_size_fixed(28.0f);
            mzt_push_node(ui->gctx, &rbtn);
        }
    } else if (ui->view == MZT_VIEW_DIAGNOSTICS) {
        gishur_decl tb = gishur_decl_default(gishur_id_make(ID_VIEW_TOOLBAR), n_cp);
        tb.axis = GISHUR_AXIS_HORIZONTAL;
        tb.cross_align = GISHUR_ALIGN_CENTER;
        tb.width = gishur_size_grow(0.0f, 0.0f);
        tb.height = gishur_size_fixed(34.0f);
        tb.padding = gishur_edges_xy(10.0f, 4.0f);
        tb.gap = 8.0f;
        gishur_node_idx n_tb = mzt_push_node(ui->gctx, &tb);

        gishur_decl sum = gishur_decl_default(gishur_id_make(ID_TOOLBAR_SUMMARY), n_tb);
        sum.width = gishur_size_grow(100.0f, 0.0f); sum.height = gishur_size_fixed(20.0f);
        mzt_push_node(ui->gctx, &sum);

        gishur_decl ba = gishur_decl_default(gishur_id_make(ID_BTN_ACTION_AUX), n_tb);
        ba.width = gishur_size_fixed(84.0f); ba.height = gishur_size_fixed(24.0f);
        mzt_push_node(ui->gctx, &ba);

        gishur_decl dc = gishur_decl_default(gishur_id_make(ID_DIAG_CARDS), n_cp);
        dc.axis = GISHUR_AXIS_HORIZONTAL;
        dc.cross_align = GISHUR_ALIGN_STRETCH;
        dc.width = gishur_size_grow(0.0f, 0.0f);
        dc.height = gishur_size_fixed(88.0f);
        dc.padding = gishur_edges_make(10.0f, 10.0f, 10.0f, 8.0f);
        dc.gap = 10.0f;
        gishur_node_idx n_dc = mzt_push_node(ui->gctx, &dc);

        for (int i = 0; i < 4; ++i) {
            gishur_decl card = gishur_decl_default(gishur_id_make((uint64_t)(ID_DIAG_CARD_0 + i)), n_dc);
            card.axis = GISHUR_AXIS_VERTICAL;
            card.cross_align = GISHUR_ALIGN_STRETCH;
            card.width = gishur_size_grow(100.0f, 0.0f);
            card.height = gishur_size_grow(0.0f, 0.0f);
            card.padding = gishur_edges_xy(10.0f, 8.0f);
            card.gap = 3.0f;
            gishur_node_idx n_card = mzt_push_node(ui->gctx, &card);
            uint64_t cb = (uint64_t)ID_DIAG_CARD_CHILD_BASE + (uint64_t)i * UINT64_C(3);
            mzt_push_text_node(ui->gctx, cb + 0ULL, n_card, NULL, STYLE_CAPTION, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(14.0f));
            mzt_push_text_node(ui->gctx, cb + 1ULL, n_card, NULL, STYLE_METRIC_VAL, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(24.0f));
            mzt_push_text_node(ui->gctx, cb + 2ULL, n_card, NULL, STYLE_CAPTION, gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(14.0f));
        }

        gishur_decl rt = gishur_decl_default(gishur_id_make(ID_DIAG_RUNTIME), n_cp);
        rt.axis = GISHUR_AXIS_VERTICAL;
        rt.cross_align = GISHUR_ALIGN_STRETCH;
        rt.width = gishur_size_grow(0.0f, 0.0f);
        rt.height = gishur_size_fixed(92.0f);
        rt.padding = gishur_edges_xy(12.0f, 8.0f);
        rt.gap = 4.0f;
        gishur_node_idx n_rt = mzt_push_node(ui->gctx, &rt);
        for (int i = 0; i < 4; ++i) {
            mzt_push_text_node(ui->gctx, (uint64_t)(ID_DIAG_RT_LINE0 + i), n_rt, NULL, STYLE_MONO,
                               gishur_size_grow(0.0f, 0.0f), gishur_size_fixed(16.0f));
        }

        gishur_decl thd = gishur_decl_default(gishur_id_make(ID_TABLE_HEADER), n_cp);
        thd.axis = GISHUR_AXIS_HORIZONTAL;
        thd.cross_align = GISHUR_ALIGN_CENTER;
        thd.width = gishur_size_grow(0.0f, 0.0f);
        thd.height = gishur_size_fixed(22.0f);
        thd.padding = gishur_edges_xy(8.0f, 0.0f);
        thd.gap = 8.0f;
        gishur_node_idx n_th = mzt_push_node(ui->gctx, &thd);
        for (int c = 0; c < 6; ++c) {
            gishur_decl ch = gishur_decl_default(gishur_id_make((uint64_t)(ID_TH_BASE + c)), n_th);
            ch.width = gishur_size_fixed(d_col_w[c]);
            ch.height = gishur_size_fixed(18.0f);
            mzt_push_node(ui->gctx, &ch);
        }

        gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_cp);
        lvp.axis = GISHUR_AXIS_VERTICAL;
        lvp.cross_align = GISHUR_ALIGN_STRETCH;
        lvp.width = gishur_size_grow(0.0f, 0.0f);
        lvp.height = gishur_size_grow(0.0f, 0.0f);
        lvp.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        gishur_node_idx n_lvp = mzt_push_node(ui->gctx, &lvp);

        size_t dc_cnt = ipc->diag_client_count;
        if (dc_cnt > 1000U) dc_cnt = 1000U;
        for (size_t i = 0U; i < dc_cnt; ++i) {
            uint64_t rid = (uint64_t)ID_ROW_BASE + (uint64_t)i * 16ULL;
            gishur_decl rw = gishur_decl_default(gishur_id_make(rid), n_lvp);
            rw.axis = GISHUR_AXIS_HORIZONTAL;
            rw.cross_align = GISHUR_ALIGN_CENTER;
            rw.width = gishur_size_grow(0.0f, 0.0f);
            rw.height = gishur_size_fixed((float)TABLE_ROW_H);
            rw.padding = gishur_edges_xy(8.0f, 0.0f);
            rw.gap = 8.0f;
            gishur_node_idx n_rw = mzt_push_node(ui->gctx, &rw);
            for (int c = 0; c < 6; ++c) {
                gishur_decl cell = gishur_decl_default(gishur_id_make(rid + UINT64_C(1) + (uint64_t)c), n_rw);
                cell.width = gishur_size_fixed(d_col_w[c]);
                cell.height = gishur_size_fixed(18.0f);
                mzt_push_node(ui->gctx, &cell);
            }
        }
    } else {
        /* Queue, Playlists, Files standard full-width table views */
        if (saved_view) observed_toolbar(ui, ipc, n_cp);
        bool pl_remote_tb = (ui->view == MZT_VIEW_PLAYLISTS && !saved_view &&
                             mzt_has_writable_playlist_extension(ipc));
        bool show_tb = (ui->view == MZT_VIEW_FILES) ||
                       (ui->view == MZT_VIEW_QUEUE && ui->queue_synced_banner) ||
                       pl_remote_tb;
        if (show_tb) {
            gishur_decl tb = gishur_decl_default(gishur_id_make(ID_VIEW_TOOLBAR), n_cp);
            tb.axis = GISHUR_AXIS_HORIZONTAL;
            tb.cross_align = GISHUR_ALIGN_CENTER;
            tb.width = gishur_size_grow(0.0f, 0.0f);
            tb.height = gishur_size_fixed(34.0f);
            tb.padding = gishur_edges_xy(8.0f, 4.0f);
            tb.gap = 8.0f;
            gishur_node_idx n_tb = mzt_push_node(ui->gctx, &tb);

            if (pl_remote_tb) {
                gishur_decl sum = gishur_decl_default(gishur_id_make(ID_TOOLBAR_SUMMARY), n_tb);
                sum.width = gishur_size_grow(100.0f, 0.0f); sum.height = gishur_size_fixed(22.0f);
                mzt_push_node(ui->gctx, &sum);

                if (!ui->selected_is_snapshot && ui->selected_playlist >= 0 &&
                    (size_t)ui->selected_playlist < ipc->playlist_count) {
                    gishur_decl rev = gishur_decl_default(gishur_id_make(ID_PL_REMOTE_REVIEW), n_tb);
                    rev.width = gishur_size_fixed(mzt_measure_text_w(ui, "Review upstream...", STYLE_SMALL_BOLD) + 24.0f);
                    rev.height = gishur_size_fixed(24.0f);
                    mzt_push_node(ui->gctx, &rev);
                }

                gishur_decl cr = gishur_decl_default(gishur_id_make(ID_PL_REMOTE_CREATE), n_tb);
                cr.width = gishur_size_fixed(mzt_measure_text_w(ui, "New service playlist...", STYLE_SMALL_BOLD) + 24.0f);
                cr.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->gctx, &cr);
            } else if (ui->view == MZT_VIEW_QUEUE) {
                gishur_decl sum = gishur_decl_default(gishur_id_make(ID_TOOLBAR_SUMMARY), n_tb);
                sum.width = gishur_size_grow(100.0f, 0.0f); sum.height = gishur_size_fixed(22.0f);
                mzt_push_node(ui->gctx, &sum);

                gishur_decl df = gishur_decl_default(gishur_id_make(ID_BTN_QUEUE_DIFF), n_tb);
                df.width = gishur_size_fixed(94.0f); df.height = gishur_size_fixed(24.0f);
                mzt_push_node(ui->gctx, &df);

                if (!ipc->queue_observed_id[0]) {
                    gishur_decl lm = gishur_decl_default(gishur_id_make(ID_CHK_LIVE_MIRROR), n_tb);
                    lm.width = gishur_size_fixed(92.0f); lm.height = gishur_size_fixed(22.0f);
                    mzt_push_node(ui->gctx, &lm);
                }
            }
        }
        if (ui->view == MZT_VIEW_QUEUE && ipc->radio_tuner_active && !ipc->radio_tuner_dismissed) {
            gishur_decl rt = gishur_decl_default(gishur_id_make(ID_QUEUE_RADIO_TUNER), n_cp);
            rt.width = gishur_size_grow(0.0f, 0.0f);
            rt.height = gishur_size_fixed(32.0f);
            mzt_push_node(ui->gctx, &rt);
        }

        gishur_node_idx n_table = n_cp;
        gishur_node_idx n_files = n_cp;
        if (ui->view == MZT_VIEW_FILES) {
            gishur_decl fb = gishur_decl_default(gishur_id_make(ID_FILES_BODY), n_cp);
            fb.axis = GISHUR_AXIS_HORIZONTAL;
            fb.cross_align = GISHUR_ALIGN_STRETCH;
            fb.width = gishur_size_grow(0.0f, 0.0f);
            fb.height = gishur_size_grow(0.0f, 0.0f);
            fb.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            n_files = mzt_push_node(ui->gctx, &fb);
            if (files_side_w > 0.0f) {
                gishur_decl fs = gishur_decl_default(gishur_id_make(ID_FILES_SIDE), n_files);
                fs.width = gishur_size_fixed(files_side_w);
                fs.height = gishur_size_grow(0.0f, 0.0f);
                mzt_push_node(ui->gctx, &fs);
            }
            gishur_decl ft = gishur_decl_default(gishur_id_make(files_canvas ? ID_FILES_CANVAS : ID_FILES_TABLE), n_files);
            ft.axis = GISHUR_AXIS_VERTICAL;
            ft.cross_align = GISHUR_ALIGN_STRETCH;
            ft.width = gishur_size_grow(0.0f, 0.0f);
            ft.height = gishur_size_grow(0.0f, 0.0f);
            ft.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            n_table = mzt_push_node(ui->gctx, &ft);
        }

        if (!files_canvas) {
        if (mzt_files_has_note(ui)) {
            gishur_decl fn = gishur_decl_default(gishur_id_make(ID_FILES_NOTE), n_table);
            fn.width = gishur_size_grow(0.0f, 0.0f);
            fn.height = gishur_size_fixed((float)MZT_FILES_NOTE_H);
            mzt_push_node(ui->gctx, &fn);
        }
        gishur_decl thd = gishur_decl_default(gishur_id_make(ID_TABLE_HEADER), n_table);
        thd.axis = GISHUR_AXIS_HORIZONTAL;
        thd.cross_align = GISHUR_ALIGN_CENTER;
        thd.width = gishur_size_grow(0.0f, 0.0f);
        thd.height = gishur_size_fixed(22.0f);
        thd.padding = gishur_edges_xy(8.0f, 0.0f);
        thd.gap = 6.0f;
        gishur_node_idx n_th = mzt_push_node(ui->gctx, &thd);
        for (int c = 0; c < ui->active_col_count; ++c) {
            gishur_decl ch = gishur_decl_default(gishur_id_make((uint64_t)(ID_TH_BASE + c)), n_th);
            ch.width = gishur_size_fixed(col_w[c]);
            ch.height = gishur_size_fixed(18.0f);
            mzt_push_node(ui->gctx, &ch);
        }

        gishur_decl la = gishur_decl_default(gishur_id_make(ID_LIST_ROW_AREA), n_table);
        la.axis = GISHUR_AXIS_HORIZONTAL;
        la.cross_align = GISHUR_ALIGN_STRETCH;
        la.width = gishur_size_grow(0.0f, 0.0f);
        la.height = gishur_size_grow(0.0f, 0.0f);
        la.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        gishur_node_idx n_la = mzt_push_node(ui->gctx, &la);

        gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_la);
        lvp.axis = GISHUR_AXIS_VERTICAL;
        lvp.cross_align = GISHUR_ALIGN_STRETCH;
        lvp.width = gishur_size_grow(0.0f, 0.0f);
        lvp.height = gishur_size_grow(0.0f, 0.0f);
        lvp.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        lvp.attach = mzt_attach_scroll_y(ui->gctx, list_frac_y);
        gishur_node_idx n_lvp = mzt_push_node(ui->gctx, &lvp);

        float t_cell_h = (float)row_h - 2.0f;
        if (t_cell_h < 16.0f) t_cell_h = 16.0f;
        for (uint32_t slot = 0U; slot < vis_count; ++slot) {
            uint64_t rid = (uint64_t)ID_ROW_BASE + (uint64_t)slot * 16ULL;
            gishur_decl rw = gishur_decl_default(gishur_id_make(rid), n_lvp);
            rw.axis = GISHUR_AXIS_HORIZONTAL;
            rw.cross_align = GISHUR_ALIGN_CENTER;
            rw.width = gishur_size_grow(0.0f, 0.0f);
            rw.height = gishur_size_fixed((float)row_h);
            rw.padding = gishur_edges_xy(8.0f, 0.0f);
            rw.gap = 6.0f;
            gishur_node_idx n_rw = mzt_push_node(ui->gctx, &rw);
            for (int c = 0; c < ui->active_col_count; ++c) {
                gishur_decl cell = gishur_decl_default(gishur_id_make(rid + UINT64_C(1) + (uint64_t)c), n_rw);
                cell.width = gishur_size_fixed(col_w[c]);
                cell.height = gishur_size_fixed(t_cell_h);
                mzt_push_node(ui->gctx, &cell);
            }
        }

        if (queue_footer) declare_queue_more(ui, ipc, n_lvp, false, sm.table_w);
        }
        if (files_preview_w > 0.0f) {
            gishur_decl pv = gishur_decl_default(gishur_id_make(ID_FILES_PREVIEW), n_files);
            pv.width = gishur_size_fixed(files_preview_w);
            pv.height = gishur_size_grow(0.0f, 0.0f);
            mzt_push_node(ui->gctx, &pv);
        }
        if (ui->psb_open &&
            ((ui->view == MZT_VIEW_QUEUE && ui->psb_target == MZT_PSB_QUEUE) ||
             (ui->view == MZT_VIEW_PLAYLISTS && ui->psb_target == MZT_PSB_PLAYLISTS) ||
             (ui->view == MZT_VIEW_FILES && ui->psb_target == MZT_PSB_FILES))) {
            gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_cp);
            psb.width = gishur_size_grow(0.0f, 0.0f);
            psb.height = gishur_size_fixed(28.0f);
            mzt_push_node(ui->gctx, &psb);
        }

        if (ui->view == MZT_VIEW_FILES && ui->kb.explorer_show_hints) {
            gishur_decl fh = gishur_decl_default(gishur_id_make(ID_FILES_HINT_BAR), n_cp);
            fh.width = gishur_size_grow(0.0f, 0.0f);
            fh.height = gishur_size_fixed(24.0f);
            mzt_push_node(ui->gctx, &fh);
        }

    }

    /* 4c. RightSidebar (Compact Queue / 6-line TrackInfoPanel / Full-width Square Art) */
    if (mzt_right_sidebar_active(cfg, ui->view)) {
        gishur_decl rs = gishur_decl_default(gishur_id_make(ID_RIGHT_SIDEBAR), n_body);
        rs.axis = GISHUR_AXIS_VERTICAL;
        rs.cross_align = GISHUR_ALIGN_STRETCH;
        rs.width = gishur_size_fixed(cfg->right_sidebar_width);
        rs.height = gishur_size_grow(0.0f, 0.0f);
        rs.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
        gishur_node_idx n_rs = mzt_push_node(ui->gctx, &rs);

        float rh[3] = {0.0f, 0.0f, 0.0f};
        mzt_compute_right_split_heights(cfg, body_h, rh);

        if (cfg->show_right_queue) {
            gishur_decl rq = gishur_decl_default(gishur_id_make(ID_RS_QUEUE_PANE), n_rs);
            rq.axis = GISHUR_AXIS_VERTICAL;
            rq.cross_align = GISHUR_ALIGN_STRETCH;
            rq.width = gishur_size_grow(0.0f, 0.0f);
            rq.height = gishur_size_fixed(rh[0]);
            rq.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            gishur_node_idx n_rq = mzt_push_node(ui->gctx, &rq);

            gishur_decl rqh = gishur_decl_default(gishur_id_make(ID_RS_QUEUE_HDR), n_rq);
            rqh.width = gishur_size_grow(0.0f, 0.0f);
            rqh.height = gishur_size_fixed(22.0f);
            mzt_push_node(ui->gctx, &rqh);

            gishur_decl rql = gishur_decl_default(gishur_id_make(ID_RS_QUEUE_LIST), n_rq);
            rql.axis = GISHUR_AXIS_VERTICAL;
            rql.cross_align = GISHUR_ALIGN_STRETCH;
            rql.width = gishur_size_grow(0.0f, 0.0f);
            rql.height = gishur_size_grow(0.0f, 0.0f);
            rql.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            rql.attach = mzt_attach_scroll_y(ui->gctx, rs_q_frac_y);
            gishur_node_idx n_rql = mzt_push_node(ui->gctx, &rql);

            for (int i = 0; i < rs_q_vis; ++i) {
                gishur_decl rr = gishur_decl_default(gishur_id_make((uint64_t)(ID_RS_QUEUE_ROW_BASE + i)), n_rql);
                rr.width = gishur_size_grow(0.0f, 0.0f);
                rr.height = gishur_size_fixed((float)rs_q_row_h);
                mzt_push_node(ui->gctx, &rr);
            }

            if (rs_footer) declare_queue_more(ui, ipc, n_rql, true, cfg->right_sidebar_width);

            if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_QUEUE) {
                gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_rq);
                psb.width = gishur_size_grow(0.0f, 0.0f);
                psb.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->gctx, &psb);
            }
        }

        if (cfg->show_right_track_info) {
            gishur_decl ri = gishur_decl_default(gishur_id_make(ID_RS_INFO_PANE), n_rs);
            ri.axis = GISHUR_AXIS_VERTICAL;
            ri.main_align = (strcasecmp(cfg->ti_vert_align, "center") == 0) ? GISHUR_ALIGN_CENTER
                          : ((strcasecmp(cfg->ti_vert_align, "bottom") == 0) ? GISHUR_ALIGN_END : GISHUR_ALIGN_START);
            ri.cross_align = GISHUR_ALIGN_STRETCH;
            ri.width = gishur_size_grow(0.0f, 0.0f);
            ri.height = gishur_size_fixed(rh[1]);
            ri.padding = gishur_edges_xy(8.0f, 6.0f);
            int lsp = cfg->ti_line_spacing;
            if (lsp < 0) lsp = 0;
            if (lsp > 12) lsp = 12;
            ri.gap = (float)lsp;
            if (cfg->ti_line_justify) {
                float rows_height = 0.0f;
                int visible = 0;
                for (int i = 0; i < 6; ++i) {
                    if (!(info_mask & (1U << i))) continue;
                    const float nominal = (i == 0 ? 17.0f : 14.0f) + (float)cfg->ti_field_size[i] * 1.5f;
                    rows_height += fmaxf(12.0f, fminf(nominal, 28.0f));
                    ++visible;
                }
                ri.main_align = GISHUR_ALIGN_START;
                ri.gap = visible > 1 ? fmaxf(0.0f, (rh[1] - 12.0f - rows_height) / (float)(visible - 1)) : 0.0f;
            }
            ri.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            gishur_node_idx n_ri = mzt_push_node(ui->gctx, &ri);

            for (int pos = 0; pos < 6; ++pos) {
                int fid = cfg->ti_field_order[pos];
                if (fid < 0 || fid > 5) fid = pos;
                if (!(info_mask & (1U << fid))) continue;
                int fsz = cfg->ti_field_size[fid];
                float ti_row_h = (fid == 0 ? 17.0f : 14.0f) + (float)fsz * 1.5f;
                if (ti_row_h < 12.0f) ti_row_h = 12.0f;
                if (ti_row_h > 28.0f) ti_row_h = 28.0f;
                gishur_decl ir = gishur_decl_default(gishur_id_make((uint64_t)(ID_RS_INFO_ROW_BASE + fid)), n_ri);
                ir.width = gishur_size_grow(0.0f, 0.0f);
                ir.height = gishur_size_fixed(ti_row_h);
                mzt_push_node(ui->gctx, &ir);
            }
        }

        if (cfg->show_right_album_art) {
            gishur_decl ra = gishur_decl_default(gishur_id_make(ID_RS_ART_PANE), n_rs);
            ra.axis = GISHUR_AXIS_VERTICAL;
            ra.main_align = GISHUR_ALIGN_CENTER;
            ra.cross_align = GISHUR_ALIGN_CENTER;
            ra.width = gishur_size_grow(0.0f, 0.0f);
            ra.height = gishur_size_fixed(rh[2]);
            ra.padding = gishur_edges_all(8.0f);
            ra.flags |= GISHUR_DECL_CLIP | GISHUR_DECL_MIN_ZERO_Y;
            gishur_node_idx n_ra = mzt_push_node(ui->gctx, &ra);

            gishur_decl rab = gishur_decl_default(gishur_id_make(ID_RS_ART_BOX), n_ra);
            rab.width = gishur_size_grow(80.0f, 0.0f);
            rab.height = gishur_size_grow(80.0f, 0.0f);
            mzt_push_node(ui->gctx, &rab);
        }
    }

    if (cfg->player_bar_bottom) {
        push_player_bar_nodes(ui, ipc, n_root);
    }

    if (show_status_bar) {
        gishur_decl sb = gishur_decl_default(gishur_id_make(ID_STATUS_BAR), n_root);
        sb.axis = GISHUR_AXIS_HORIZONTAL;
        sb.cross_align = GISHUR_ALIGN_CENTER;
        sb.width = gishur_size_grow(0.0f, 0.0f);
        sb.height = gishur_size_fixed(24.0f);
        sb.padding = gishur_edges_xy(10.0f, 0.0f);
        sb.gap = 10.0f;
        gishur_node_idx n_sb = mzt_push_node(ui->gctx, &sb);

        gishur_decl sl = gishur_decl_default(gishur_id_make(ID_STATUS_LEFT), n_sb);
        sl.width = gishur_size_grow(180.0f, 0.0f); sl.height = gishur_size_fixed(18.0f);
        mzt_push_node(ui->gctx, &sl);

        gishur_decl sbk = gishur_decl_default(gishur_id_make(ID_STATUS_BACKEND), n_sb);
        sbk.width = gishur_size_fixed(160.0f); sbk.height = gishur_size_fixed(18.0f);
        mzt_push_node(ui->gctx, &sbk);
    }

    if (gishur_frame_commit(ui->gctx, &gf) != GISHUR_OK) {
        gishur_frame_abort(ui->gctx);
        return false;
    }
    ui->last_gframe = gf;
    ui->has_gframe = true;
    mzt_box_lut_rebuild(ui, &gf);
    if (can_scroll_reposition) {
        mzt_gishur_scroll_cache *sc = &ui->gishur_scroll_cache;
        sc->valid = true;
        sc->skin_rev = ui->skin_rev;
        sc->small_px = cur_small_px;
        sc->small_bold_px = cur_small_bold_px;
        sc->vw = vw;
        sc->vh = vh;
        sc->scale_x = ui->scale_x;
        sc->scale_y = ui->scale_y;
        sc->menu_h = cur_menu_h;
        sc->nav_h = cur_nav_h;
        sc->pb_h = cur_pb_h;
        sc->view = ui->view;
        sc->flags = gsc_flags;
        sc->observed_queue = ipc->queue_observed_id[0] != 0;
        sc->info_mask = info_mask;
        sc->psb_target = (int)ui->psb_target;
        sc->active_col_count = ui->active_col_count;
        memcpy(sc->col_w, col_w, (size_t)ui->active_col_count * sizeof(float));
        sc->row_h = row_h;
        sc->vis_count = vis_count;
        sc->facet_vis = facet_vis;
        sc->facet_row_h = facet_row_h;
        sc->album_vis_count = album_vis_count;
        sc->album_cols = album_cols;
        sc->album_rows_max = album_rows_max;
        sc->tile_w = tile_w;
        sc->tile_h = tile_h;
        sc->expanded_row = expanded_row;
        sc->drawer_track_count = drawer_track_count;
        sc->drawer_h = drawer_h;
        sc->rs_q_vis = rs_q_vis;
        sc->rs_footer = rs_footer;
        sc->queue_footer_state = queue_footer_state;
        sc->rs_q_row_h = rs_q_row_h;
        sc->node_count = gf.node_count;
        cat_copy(sc->active_ext_name, sizeof(sc->active_ext_name), active_ext_name_cur);
        cat_copy(sc->attn_lbl, sizeof(sc->attn_lbl), nav_attn_lbl_cur);
        sc->layout = *cfg;
    } else {
        ui->gishur_scroll_cache.valid = false;
    }
    } /* end if (!did_fast_reposition) */

    /* ==================== Umber Command Emission Pass ==================== */
    gishur_box b = {0};
    bool no_sheet = (ui->active_sheet == MZT_SHEET_NONE);
    bool allow_hover = !mzt_has_any_overlay(ui);

    if (mzt_find_box_ui(ui, &gf, ID_ROOT, &b)) {
        mzt_emit_fill(ui, ID_ROOT, &b, 0.0f, th->window_base, 0U);
    }

    /* 1. Top Menu Strip */
    if (cfg->show_menu_bar && mzt_find_box_ui(ui, &gf, ID_MENU_STRIP, &b)) {
        mzt_emit_fill(ui, ID_MENU_STRIP, &b, 0.0f, th->chrome_elev, 0U);
        if (ui->menu_compact_menu) {
            if (mzt_find_box_ui(ui, &gf, ID_MENU_ITEM_BASE, &b)) {
                bool is_open = ui->compact_menu_open || ui->open_menu_idx >= 0;
                bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
                if (is_open) mzt_emit_fill(ui, ID_MENU_ITEM_BASE, &b, 3.0f, th->accent, 0U);
                else if (hov) mzt_emit_fill(ui, ID_MENU_ITEM_BASE, &b, 3.0f, th->btn_hover, 0U);
                mzt_emit_text(ui, ID_MENU_ITEM_BASE, &b, "Menu", STYLE_SMALL_BOLD,
                              is_open ? th->text_on_accent : th->text_primary, true, false, 0U);
            }
        } else {
            for (int i = 0; i < 10; ++i) {
                if (!mzt_find_box_ui(ui, &gf, (uint64_t)(ID_MENU_ITEM_BASE + i), &b)) continue;
                bool is_open = (ui->open_menu_idx == i);
                bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
                if (is_open) {
                    mzt_emit_fill(ui, (uint32_t)(ID_MENU_ITEM_BASE + i), &b, 3.0f, th->accent, 0U);
                } else if (hov) {
                    mzt_emit_fill(ui, (uint32_t)(ID_MENU_ITEM_BASE + i), &b, 3.0f, th->btn_hover, 0U);
                }
                mzt_emit_text(ui, (uint32_t)(ID_MENU_ITEM_BASE + i), &b, MZT_MENU_ITEMS[i],
                              is_open ? STYLE_SMALL_SEMIBOLD : STYLE_SMALL_MEDIUM,
                              is_open ? th->text_on_accent : th->text_primary, true, false, 0U);
            }
        }
    }

    /* 2. PlayerBar */
    emit_player_bar_commands(ui, &gf, ipc, active_tr);
    if (ui->player_focus && !mzt_has_any_overlay(ui)) {
        gishur_box control;
        if (mzt_ui_has_focused_text_input(ui) || !mzt_player_control_box(ui, ipc, ui->player_focus, &control))
            ui->player_focus = 0;
        else
            mzt_emit_border(ui, (uint32_t)ui->player_focus, &control, 4.0f, 2.0f, ui->theme->accent, 0U);
    }

    /* 3. NavigationBar */
    if (cfg->show_nav_bar && mzt_find_box_ui(ui, &gf, ID_NAV_BAR, &b)) {
        mzt_emit_fill(ui, ID_NAV_BAR, &b, 0.0f, th->chrome_elev, 0U);
        mzt_emit_fill_xywh(ui, ID_NAV_BAR, b.x, b.y + b.height - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);

        if (mzt_find_box_ui(ui, &gf, ID_NAV_EXT_DIV, &b)) {
            mzt_emit_fill_xywh(ui, ID_NAV_EXT_DIV, floorf(b.x + b.width * 0.5f), b.y,
                               1.0f, b.height, 0.0f, th->hairline_dark, 0U);
        }

        uint32_t inactive_icon_col = th->is_dark
            ? MZT_RGBA(235, 235, 235, 184) : MZT_RGBA(36, 36, 36, 184);

        for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
            mzt_view tv = cfg->tab_order[i];
            if ((int)tv < 0 || (int)tv >= MZT_NAV_TAB_COUNT || !cfg->tab_visible[(int)tv]) continue;
            uint64_t tid = (uint64_t)(ID_NAV_TAB_BASE + (int)tv);
            if (!mzt_find_box_ui(ui, &gf, tid, &b)) continue;
            bool active = (ui->view == tv);
            bool dragging_this = (ui->drag_tab_active && ui->drag_tab_view == (int)tv);
            bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
            if (active || dragging_this) {
                mzt_emit_fill(ui, (uint32_t)tid, &b, 5.0f, th->tab_active_bg, 0U);
            } else if (hov) {
                mzt_emit_fill(ui, (uint32_t)tid, &b, 5.0f, th->btn_hover, 0U);
            }
            if (dragging_this) {
                mzt_emit_border(ui, (uint32_t)tid, &b, 5.0f, 1.5f, th->accent, 0U);
            }
            uint32_t fg = active ? th->tab_active_text : th->text_primary;
            uint32_t ic = active ? th->accent : inactive_icon_col;
            mzt_emit_image_xywh(ui, (uint32_t)tid, mzt_icon_slot_for_nav(tv),
                                b.x + 10.0f, floorf(b.y + (b.height - 14.0f) * 0.5f),
                                14.0f, 14.0f, 0.0f, ic, 0U);
            const char *lbl = (tv == MZT_VIEW_EXTENSIONS)
                ? ((active_ext != NULL && active_ext->name[0] != '\0') ? active_ext->name : "Extensions")
                : mzt_view_label(tv);
            float right_pad = (tv == MZT_VIEW_EXTENSIONS) ? 48.0f : 30.0f;
            gishur_box lbl_b = {b.x + 28.0f, b.y, b.width - right_pad, b.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, (uint32_t)tid, &lbl_b, lbl,
                          active ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, fg, false, false, 0U);
            if (tv == MZT_VIEW_EXTENSIONS) {
                if (active || hov || ui->ext_dropdown_open) {
                    mzt_emit_fill_xywh(ui, (uint32_t)tid, b.x + b.width - 20.0f, b.y + 5.0f,
                                       1.0f, b.height - 10.0f, 0.0f, th->hairline_dark, 0U);
                }
                mzt_emit_image_xywh(ui, (uint32_t)tid, MZT_IMG_CHEVRON_DOWN,
                                    b.x + b.width - 15.0f, floorf(b.y + (b.height - 11.0f) * 0.5f),
                                    11.0f, 11.0f, 0.0f, th->text_secondary, 0U);
            }
        }
        ui->last_nav_ext_attn_box = (gishur_box){0};
        ui->nav_ext_attn_id[0] = '\0';
        char attn_lbl[160] = "";
        const mzt_ext_info *attn_ext = mzt_find_attention_extension(ipc, attn_lbl, sizeof(attn_lbl));
        if (attn_ext != NULL && attn_lbl[0] != '\0' &&
            mzt_find_box_ui(ui, &gf, ID_NAV_EXT_ATTENTION, &b)) {
            ui->last_nav_ext_attn_box = b;
            cat_copy(ui->nav_ext_attn_id, sizeof(ui->nav_ext_attn_id), attn_ext->id);
            bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
            mzt_emit_fill(ui, ID_NAV_EXT_ATTENTION, &b, 12.0f,
                          hov ? th->accent : th->tab_active_bg, 0U);
            mzt_emit_border(ui, ID_NAV_EXT_ATTENTION, &b, 12.0f, 1.0f, th->accent, 0U);
            mzt_emit_image_xywh(ui, ID_NAV_EXT_ATTENTION, MZT_IMG_ALERT,
                                b.x + 8.0f, floorf(b.y + (b.height - 13.0f) * 0.5f),
                                13.0f, 13.0f, 0.0f, hov ? th->text_on_accent : th->accent, 0U);
            gishur_box alb = {b.x + 25.0f, b.y, b.width - 31.0f, b.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_NAV_EXT_ATTENTION, &alb, attn_lbl, STYLE_CAPTION,
                          hov ? th->text_on_accent : th->accent, false, false, 0U);
        }
    }

    /* Reset frame-local floating corner & pane boxes */
    ui->last_as_pane_box = (gishur_box){0};
    ui->last_album_pane_box = (gishur_box){0};
    ui->last_track_pane_box = (gishur_box){0};
    ui->last_as_corner_box = (gishur_box){0};
    ui->last_album_corner_box = (gishur_box){0};
    ui->last_track_corner_box = (gishur_box){0};
    ui->last_tuner_bar_box = (gishur_box){0};
    ui->last_queue_load_more_box = (gishur_box){0};
    ui->last_queue_autoplay_reason_box = (gishur_box){0};
    ui->last_queue_autoplay_action_box = (gishur_box){0};
    ui->last_queue_radio_retry_box = (gishur_box){0};
    ui->last_queue_radio_retry_req_id = 0;
    ui->last_tuner_close_box = (gishur_box){0};
    ui->tuner_chip_box_count = 0;
    ui->last_rs_load_more_box = (gishur_box){0};
    ui->last_rs_autoplay_reason_box = (gishur_box){0};
    ui->last_rs_autoplay_action_box = (gishur_box){0};
    ui->last_rs_radio_retry_box = (gishur_box){0};
    ui->last_rs_radio_retry_req_id = 0;
    ui->last_files_hint_close_box = (gishur_box){0};
    mzt_files_hits_reset(ui);
    mzt_ipc *files_ipc = ui->view == MZT_VIEW_FILES ? ui->files_ipc : NULL;
    if (files_ipc != NULL && mzt_ipc_get_state(files_ipc) != ipc) files_ipc = NULL;
    ui->rs_info_hover_field = -1;
    memset(ui->rs_info_link_valid, 0, sizeof(ui->rs_info_link_valid));
    memset(ui->rs_info_link_boxes, 0, sizeof(ui->rs_info_link_boxes));
    ui->rs_info_track_gen = ipc->current_track_gen;
    ui->rs_info_navigation = (mzt_track_navigation){0};

    /* 4a. Left Sidebar: ArtistSidebar (Library) OR Playlists Sidebar */
    if (ui->view == MZT_VIEW_LIBRARY && cfg->show_artist_sidebar && mzt_find_box_ui(ui, &gf, ID_ARTIST_SIDEBAR, &b)) {
        ui->last_as_pane_box = b;
        mzt_emit_fill(ui, ID_ARTIST_SIDEBAR, &b, 0.0f, th->surface_content, 0U);
        mzt_emit_fill_xywh(ui, ID_ARTIST_SIDEBAR, b.x + b.width - 1.0f, b.y, 1.0f, b.height, 0.0f, th->hairline_dark, 0U);

        uint16_t as_clip = 0U;
        gishur_box as_vp = {0};
        bool has_as_vp = mzt_find_box_ui(ui, &gf, ID_AS_VIEWPORT, &as_vp);
        if (has_as_vp) as_clip = mzt_push_clip(ui, &as_vp);
        bool mouse_in_as = allow_hover && has_as_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &as_vp);
        uint32_t as_cmd_start = ui->cmd_count;
        for (int i = 0; i < ui->vis_facet_count; ++i) {
            int fidx = ui->vis_facet_indices[i];
            const mzt_cat_facet *fc = &ui->catalog.facets[fidx];
            uint64_t fid = (uint64_t)(ID_AS_ROW_BASE + i);
            if (!mzt_find_box_ui(ui, &gf, fid, &b)) continue;
            if (has_as_vp && (b.y >= as_vp.y + as_vp.height - 0.5f || b.y + b.height <= as_vp.y + 0.5f)) continue;

            bool is_sel = (ui->selected_facet[0] != '\0' && strcmp(ui->selected_facet, fc->label) == 0);
            bool hov = mouse_in_as && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
            uint32_t bg = is_sel ? th->accent
                        : (hov ? th->row_hover : ((fidx % 2 == 1) ? th->row_alt : th->surface_content));
            mzt_emit_fill(ui, (uint32_t)fid, &b, 0.0f, bg, as_clip);

            float right_res = 10.0f;
            if (cfg->artists_show_counts) {
                const char *cnt = mzt_arena_printf(ui, "%d", fc->count);
                float cnt_w = fmaxf(24.0f, ceilf(mzt_measure_text_w(ui, cnt, STYLE_CAPTION)) + 1.0f);
                gishur_box cb = {b.x + b.width - 6.0f - cnt_w, b.y, cnt_w, b.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, (uint32_t)fid, &cb, cnt, STYLE_CAPTION,
                              is_sel ? th->text_on_accent : th->text_muted, false, true, as_clip);
                right_res = 14.0f + cnt_w;
            }

            gishur_box nb = {b.x + 6.0f, b.y, b.width - right_res, b.height, gishur_attach_idx_invalid(), 0U};
            mzt_label label = {ID_AS_LIST_AREA, 0, fc->selection_key,
                               .focused = is_sel && ui->lib_focus_panel == MZT_LP_ARTISTS};
            emit_label(ui, label, (uint32_t)fid, &nb, fc->label, is_sel ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM,
                          is_sel ? th->text_on_accent : th->text_primary, false, false, as_clip);
        }
        mzt_sort_list_cmds_by_layer(ui, as_cmd_start);
        if (has_as_vp) {
            emit_overlay_scrollbar(ui, &ui->facet_sb, &as_vp, ui->facet_scroll_y,
                                   ui->last_facet_max_scroll, (double)as_vp.height, ID_AS_SCROLLBAR);
            gishur_box cbtn = {
                ui->last_as_pane_box.x + ui->last_as_pane_box.width - 31.0f,
                ui->last_as_pane_box.y + 6.0f,
                24.0f, 24.0f, gishur_attach_idx_invalid(), 0U
            };
            ui->last_as_corner_box = cbtn;
            emit_floating_corner_btn(ui, ID_AS_CORNER_BTN, &cbtn, MZT_IMG_FILTER,
                                     ui->group_by_dropdown_open, art_flt[0] != '\0', allow_hover, as_clip);
        }
        if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_ARTISTS &&
            mzt_find_box_ui(ui, &gf, ID_PANEL_SEARCH_BAR, &b)) {
            emit_panel_search_bar(ui, &b, ipc);
        }
    } else if (ui->view == MZT_VIEW_PLAYLISTS && mzt_find_box_ui(ui, &gf, ID_SEC_SIDEBAR, &b)) {
        mzt_emit_fill(ui, ID_SEC_SIDEBAR, &b, 0.0f, th->surface_content, 0U);
        mzt_emit_fill_xywh(ui, ID_SEC_SIDEBAR, b.x + b.width - 1.0f, b.y, 1.0f, b.height, 0.0f, th->hairline_dark, 0U);

        uint16_t pl_clip = 0U;
        gishur_box pl_vp = {0};
        bool has_pl_vp = mzt_find_box_ui(ui, &gf, ID_PL_SB_VIEWPORT, &pl_vp);
        if (has_pl_vp) {
            gishur_box cb_vp = {pl_vp.x, pl_vp.y, pl_vp.width - 1.0f, pl_vp.height, gishur_attach_idx_invalid(), 0U};
            pl_clip = mzt_push_clip(ui, &cb_vp);
        }

        bool mouse_in_pl = allow_hover && has_pl_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &pl_vp);

        if (use_ipc_playlists && !ipc->playlists_loaded &&
            ipc->read_failures[MZT_READ_SCOPE_PLAYLISTS].failed_request == 0ULL && has_pl_vp) {
            float sbfade = mzt_skel_local_fade(ui, UINT64_C(0x50534201) ^ ipc->connection_generation);
            if (sbfade > 0.0f) {
                float pl_row_h = (float)(cfg->playlists_list_row_height >= 24 ? cfg->playlists_list_row_height : 32);
                bool two_line = (ui->layout.playlist_subtitle != MZT_PL_NONE);
                ui->pl_sb_loading_skel = true;
                for (int k = 0; k < 8; ++k) {
                    float ry = pl_vp.y + (float)k * pl_row_h - (float)ui->playlist_sidebar_scroll_y;
                    if (ry + pl_row_h <= pl_vp.y + 0.5f) continue;
                    if (ry >= pl_vp.y + pl_vp.height - 0.5f) break;
                    gishur_box rb = {pl_vp.x, ry, pl_vp.width - 1.0f, pl_row_h, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_skel_sidebar_row(ui, ID_PL_SB_VIEWPORT, &rb, k, two_line, sbfade, pl_clip);
                    mzt_union_clipped_box(&ui->pl_sb_skel_box, &rb, &pl_vp);
                }
            }
        }

        for (int slot = 0; slot < ui->vis_pl_sb_count; ++slot) {
            int eidx = ui->vis_pl_sb_indices[slot];
            if (eidx < 0 || eidx >= ui->pl_sb_count) continue;
            const mzt_pl_sb_entry *ent = &ui->pl_sb_entries[eidx];
            uint64_t nid = (uint64_t)(ID_PL_SB_ROW_BASE + slot);
            if (!mzt_find_box_ui(ui, &gf, nid, &b)) continue;
            if (ent->kind == MZT_PL_SB_SPACER) continue;
            if (has_pl_vp && (b.y >= pl_vp.y + pl_vp.height - 0.5f || b.y + b.height <= pl_vp.y + 0.5f)) continue;

            if (ent->kind == MZT_PL_SB_GROUP_HDR || ent->kind == MZT_PL_SB_PROVIDER) {
                bool open = ent->kind == MZT_PL_SB_PROVIDER ? !ui->observed.groups[ent->index].folded :
                    (ent->index >= 0 && ent->index < 3 && ui->saved_queue_group_open[ent->index]);
                bool hov = mouse_in_pl && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
                mzt_emit_fill_xywh(ui, (uint32_t)nid, b.x, b.y, b.width - 1.0f, b.height, 0.0f,
                                   hov ? th->btn_hover : th->window_base, pl_clip);
                mzt_emit_fill_xywh(ui, (uint32_t)nid, b.x, b.y, b.width - 1.0f, 1.0f, 0.0f, th->hairline_dark, pl_clip);
                mzt_emit_image_xywh(ui, (uint32_t)nid,
                                    open ? MZT_IMG_TRI_DOWN : MZT_IMG_TRI_RIGHT,
                                    b.x + 8.0f, floorf(b.y + (b.height - 10.0f) * 0.5f),
                                    10.0f, 10.0f, 0.0f, th->text_muted, pl_clip);
                gishur_box ahb = {b.x + 22.0f, b.y, b.width - 30.0f, b.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, (uint32_t)nid, &ahb,
                              mzt_arena_printf(ui, "%s (%d)", ent->label, ent->count),
                              STYLE_CAPTION_BOLD, th->text_secondary, false, false, pl_clip);
                continue;
            }

            bool is_snap = ent->kind == MZT_PL_SB_SNAPSHOT || ent->kind == MZT_PL_SB_OBSERVED;
            bool sel = ent->kind == MZT_PL_SB_OBSERVED ? !strcmp(ui->observed.id, ent->key) :
                mzt_pl_sb_sel_contains(ui, eidx);
            bool hov = mouse_in_pl && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
            uint32_t rbg = sel ? th->accent
                         : (hov ? th->row_hover : ((eidx % 2 == 1) ? th->row_alt : th->surface_content));
            if (rbg != th->surface_content) {
                mzt_emit_fill_xywh(ui, (uint32_t)nid, b.x, b.y, b.width - 1.0f, b.height, 0.0f, rbg, pl_clip);
            }

            if (!ui->playlist_items_focused && ui->pl_sb_focus_row == eidx)
                mzt_emit_fill_xywh(ui, (uint32_t)nid, b.x, b.y, 3.0f, b.height, 0.0f,
                                   sel ? th->text_on_accent : th->accent, pl_clip);
            float indent = is_snap ? 16.0f : 8.0f;
            const char *cstr = mzt_arena_printf(ui, "%d", ent->count);
            gishur_box cb = {b.x + b.width - 42.0f, b.y, 34.0f, b.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, (uint32_t)nid, &cb, cstr, STYLE_CAPTION,
                          sel ? th->text_on_accent : th->text_muted, false, true, pl_clip);

            gishur_box l1 = {b.x + indent, b.y + 2.0f, b.width - indent - 48.0f, 15.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box l2 = {b.x + indent, b.y + 17.0f, b.width - indent - 48.0f, 13.0f, gishur_attach_idx_invalid(), 0U};
            mzt_label label = {
                .surface = ID_PL_SB_VIEWPORT, .occurrence = ent->key[0] ? ent->key : ent->label,
                .serial = !is_snap && ent->index >= 0 && (size_t)ent->index < ipc->playlist_count
                    ? (uint64_t)ipc->playlists[ent->index].id : 0,
                .focused = !ui->playlist_items_focused && ui->pl_sb_focus_row == eidx
            };
            if (!ent->subtitle[0]) l1.y = b.y + floorf((b.height - l1.height) * 0.5f);
            emit_label(ui, label, (uint32_t)nid, &l1, ent->label,
                          sel ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, sel ? th->text_on_accent : th->text_primary,
                          false, false, pl_clip);
            if (ent->subtitle[0] != '\0') {
                label.field = 1;
                emit_label(ui, label, (uint32_t)nid, &l2, ent->subtitle, STYLE_CAPTION,
                              sel ? MZT_RGBA(255, 255, 255, 210) : th->text_muted, false, false, pl_clip);
            }
        }
        if (has_pl_vp) {
            emit_overlay_scrollbar(ui, &ui->pl_sb_sb, &pl_vp, ui->playlist_sidebar_scroll_y,
                                   ui->last_playlist_sidebar_max_scroll, (double)pl_vp.height, ID_PL_SB_SCROLLBAR);
        }
    }

    /* 4b. Center Pane: Library AlbumGrid (+ LibraryMusicExplorer Uncapped Inline Drawer) */
    if (ui->view == MZT_VIEW_LIBRARY && (cfg->show_album_grid || ui->library_music_explorer) &&
        mzt_find_box_ui(ui, &gf, ID_ALBUM_PANE, &b)) {
        ui->last_album_pane_box = b;
        mzt_emit_fill(ui, ID_ALBUM_PANE, &b, 0.0f, th->surface_content, 0U);
        if (!ui->library_music_explorer) {
            mzt_emit_fill_xywh(ui, ID_ALBUM_PANE, b.x, b.y + b.height - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
        }

        uint16_t aclip = 0U;
        gishur_box alb_vp = {0};
        bool has_alb_vp = mzt_find_box_ui(ui, &gf, ID_ALBUM_GRID, &alb_vp);
        if (has_alb_vp) aclip = mzt_push_clip(ui, &alb_vp);
        if (ui->vis_album_count == 0 && has_alb_vp) {
            const char *amsg = "No albums in this view.";
            if (ui->link_notice != NULL) {
                amsg = "Not connected to the player.";
            } else if (live_v2) {
                if (ipc->last_error[0] != '\0') amsg = ipc->last_error;
                else if (!ipc->lib_albums_loaded || ipc->lib_albums_loading) amsg = "Loading library...";
            }
            mzt_emit_text(ui, ID_ALBUM_GRID, &alb_vp, amsg, STYLE_BODY, th->text_muted, true, false, aclip);
        }

        uint8_t drawer_r = 96U, drawer_g = 124U, drawer_b = 158U;
        gishur_box exp_tile_box = {0};
        bool mouse_in_alb = allow_hover && has_alb_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &alb_vp);
        bool alb_align_left = (strcasecmp(cfg->albums_text_align, "left") == 0);
        bool alb_align_right = (strcasecmp(cfg->albums_text_align, "right") == 0);
        bool alb_align_center = !alb_align_left && !alb_align_right;

        for (int i = 0; i < ui->vis_album_count; ++i) {
            int aidx = ui->vis_album_indices[i];
            const mzt_cat_album *al = &ui->catalog.albums[aidx];
            uint64_t tid = (uint64_t)(ID_ALBUM_TILE_BASE + i);
            if (!mzt_find_box_ui(ui, &gf, tid, &b)) continue;
            if (has_alb_vp && (b.y >= alb_vp.y + alb_vp.height - 0.5f || b.y + b.height <= alb_vp.y + 0.5f)) continue;
            const char *al_key = al->selection_key[0] ? al->selection_key : al->album;
            bool alb_match = false;
            if (ui->selected_album_key[0] != '\0' && al->selection_key[0] != '\0') {
                alb_match = (strcmp(ui->selected_album_key, al->selection_key) == 0);
            } else if (ui->selected_album[0] != '\0') {
                alb_match = (strcmp(ui->selected_album, al->album) == 0);
            }
            bool is_marked = mzt_album_is_marked(ui, al);
            bool has_alb_sel = (ui->selected_album_key[0] != '\0' || ui->selected_album[0] != '\0' || ui->album_marked_count > 0);
            bool is_sel = ui->library_music_explorer
                ? (aidx == expanded_album_idx)
                : (alb_match || is_marked || (!has_alb_sel && aidx == 0));
            bool hov = mouse_in_alb && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
            if (mzt_hover_hit(ui, &b, mouse_in_alb)) {
                ui->hover_text = mzt_arena_printf(ui, "%d track%s\n%s", al->track_count,
                    al->track_count == 1 ? "" : "s", hover_rating(ui, al->avg_rating));
            }
            float card_r = mzt_ui_card_radius(ui);
            if (is_sel) {
                mzt_emit_fill(ui, (uint32_t)tid, &b, card_r, th->album_card_selected, aclip);
                if (is_marked) {
                    mzt_emit_border(ui, (uint32_t)tid, &b, card_r, 1.5f, th->accent, aclip);
                }
            } else if (hov) {
                mzt_emit_fill(ui, (uint32_t)tid, &b, card_r, th->row_hover, aclip);
            }

            uint8_t ar = 96U, ag = 124U, ab = 158U;
            gishur_box cov = {b.x + 8.0f, b.y + 6.0f, cover_sz, cover_sz, gishur_attach_idx_invalid(), 0U};
            char al_art_key[384];
            mzt_format_album_art_key(al, al_art_key);
            emit_cover_art_live(ui, ipc, (uint32_t)tid, &cov, al->sample_path, al_art_key,
                                NULL, NULL, 2.0f, false, aclip, &ar, &ag, &ab);
            if (aidx == expanded_album_idx) {
                drawer_r = ar; drawer_g = ag; drawer_b = ab;
                exp_tile_box = b;
            }

            if (al->has_duplicate_title && al->edition_badge[0] != '\0') {
                gishur_box bdg = {cov.x + cov.width - 54.0f, cov.y + 5.0f, 49.0f, 15.0f,
                                  gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, (uint32_t)tid, &bdg, 3.0f, MZT_RGBA(24, 24, 28, 178), aclip);
                mzt_emit_text(ui, (uint32_t)tid, &bdg, al->edition_badge, STYLE_CAPTION,
                              MZT_RGBA(255, 255, 255, 240), true, false, aclip);
            }
            if (hov) {
                gishur_box pbtn = {cov.x + cov.width - 48.0f, cov.y + cov.height - 48.0f,
                                   44.0f, 44.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_image_xywh(ui, (uint32_t)tid, MZT_IMG_PLAY_OVERLAY,
                                    pbtn.x, pbtn.y, pbtn.width, pbtn.height,
                                    0.0f, MZT_RGBA(255, 255, 255, 255), aclip);
                ui->hover_album_play_idx = aidx;
                ui->hover_album_play_box = pbtn;
            }

            mzt_label caption = {ID_ALBUM_GRID, 0, al_key,
                .focused = alb_match && ui->lib_focus_panel == MZT_LP_ALBUMS, .target = &b};
            emit_aligned_two_line(ui, &caption, (uint32_t)tid, b.x + 6.0f, cov.y + cov.height + 4.0f,
                                  b.width - 12.0f, al->album, STYLE_SMALL, th->text_primary,
                                  alb_align_center, alb_align_right, aclip);

            gishur_box dtb = {b.x + 6.0f, cov.y + cov.height + 36.0f, b.width - 12.0f, 12.0f,
                              gishur_attach_idx_invalid(), 0U};
            caption.field = 1;
            emit_label(ui, caption, (uint32_t)tid, &dtb, al->release_date[0] ? al->release_date : al->year,
                          STYLE_CAPTION, th->text_muted, alb_align_center, alb_align_right, aclip);

            float star_y = cov.y + cov.height + 55.0f;
            float star_x0 = alb_align_left ? (b.x + 6.0f)
                          : (alb_align_right ? (b.x + b.width - 86.0f)
                                             : floorf(b.x + (b.width - 80.0f) * 0.5f));
            mzt_emit_stars_row(ui, (uint32_t)tid, star_x0, star_y,
                               al->avg_rating, 16.0f, 15.0f, false, true, aclip);
        }

        /* LibraryMusicExplorer uncapped inline tracklist drawer using responsive active_cols + viewport culling */
        if (ui->library_music_explorer && expanded_album_idx >= 0 && drawer_track_count > 0 &&
            mzt_find_box_ui(ui, &gf, ID_EXPLORER_DRAWER, &b)) {
            gishur_box panel = {b.x, b.y + 8.0f, b.width, b.height - 8.0f, gishur_attach_idx_invalid(), 0U};
            uint32_t d_fill = th->is_dark
                ? MZT_RGBA(drawer_r, drawer_g, drawer_b, 23)
                : MZT_RGBA(drawer_r, drawer_g, drawer_b, 14);
            uint32_t d_bdr = th->is_dark
                ? MZT_RGBA(drawer_r, drawer_g, drawer_b, 42)
                : MZT_RGBA(drawer_r, drawer_g, drawer_b, 28);
            mzt_emit_fill(ui, ID_EXPLORER_DRAWER, &panel, 7.0f, th->window_base, aclip);
            mzt_emit_fill(ui, ID_EXPLORER_DRAWER, &panel, 7.0f, d_fill, aclip);
            mzt_emit_border(ui, ID_EXPLORER_DRAWER, &panel, 7.0f, 1.0f, th->border_subtle, aclip);
            mzt_emit_border(ui, ID_EXPLORER_DRAWER, &panel, 7.0f, 1.0f, d_bdr, aclip);

            float ptr_cx = (exp_tile_box.width > 1.0f)
                ? (exp_tile_box.x + exp_tile_box.width * 0.5f)
                : (panel.x + 80.0f);
            mzt_emit_image_xywh(ui, ID_EXPLORER_DRAWER, MZT_IMG_POINTER_UP,
                                ptr_cx - 12.0f, panel.y - 10.0f, 24.0f, 12.0f, 0.0f, th->window_base, aclip);
            mzt_emit_image_xywh(ui, ID_EXPLORER_DRAWER, MZT_IMG_POINTER_UP,
                                ptr_cx - 12.0f, panel.y - 10.0f, 24.0f, 12.0f, 0.0f, d_fill, aclip);

            gishur_box hb = {0};
            if (mzt_find_box_ui(ui, &gf, ID_EXPLORER_HDR, &hb)) {
                mzt_emit_fill(ui, ID_EXPLORER_HDR, &hb, 3.0f, th->table_header_bg, aclip);
                float dcw[MAX_ACTIVE_COLS];
                mzt_solve_table_columns(ui, hb.width, dcw);
                float dx = hb.x + 8.0f;
                for (int c = 0; c < ui->active_col_count; ++c) {
                    gishur_box cb = {dx, hb.y, dcw[c], hb.height, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_EXPLORER_HDR, &cb, ui->active_cols[c].label, STYLE_CAPTION_BOLD,
                                  th->text_secondary, ui->active_cols[c].col_kind == COL_KIND_ART,
                                  ui->active_cols[c].right_align, aclip);
                    if (c + 1 < ui->active_col_count) {
                        mzt_emit_fill_xywh(ui, ID_EXPLORER_HDR, dx + dcw[c] + 2.0f, hb.y + 3.0f,
                                           1.0f, hb.height - 6.0f, 0.0f, th->hairline_dark, aclip);
                    }
                    dx += dcw[c] + 6.0f;
                }

                float ry = hb.y + hb.height + 2.0f;
                for (int dt = 0; dt < drawer_track_count; ++dt) {
                    gishur_box rb = {hb.x, ry, hb.width, drawer_row_h, gishur_attach_idx_invalid(), 0U};
                    ry += drawer_row_h;
                    if (has_alb_vp && (rb.y >= alb_vp.y + alb_vp.height || rb.y + rb.height <= alb_vp.y)) {
                        continue;
                    }
                    int tidx = ui->tmp_drawer_indices[dt];
                    const mzt_cat_track *tr = &ui->catalog.tracks[tidx];
                    uint32_t drid = ID_EXPLORER_DRAWER;
                    mzt_visible_row_meta *drawer_rm = NULL;
                    if (mzt_ui_ensure_vis_drawer_rows(ui, ui->vis_drawer_row_count + 1)) {
                        drid = ID_EXPLORER_ROW_BASE + (uint32_t)ui->vis_drawer_row_count;
                        drawer_rm = &ui->vis_drawer_rows[ui->vis_drawer_row_count++];
                        memset(drawer_rm, 0, sizeof(*drawer_rm));
                        float top = has_alb_vp ? fmaxf(rb.y, alb_vp.y) : rb.y;
                        float bottom = has_alb_vp ? fminf(rb.y + rb.height, alb_vp.y + alb_vp.height) : rb.y + rb.height;
                        drawer_rm->hit_rect = (gishur_rect){rb.x, top, rb.width, bottom - top};
                        drawer_rm->global_index = tr->queue_index;
                        drawer_rm->catalog_index = tidx;
                        drawer_rm->is_dir = false;
                        cat_copy(drawer_rm->occurrence_id, sizeof(drawer_rm->occurrence_id), tr->occurrence_id);
                        cat_copy(drawer_rm->title, sizeof(drawer_rm->title), tr->title);
                        cat_copy(drawer_rm->path, sizeof(drawer_rm->path), tr->path);
                        cat_copy(drawer_rm->parent_dir, sizeof(drawer_rm->parent_dir), tr->parent_dir);
                        cat_copy(drawer_rm->ext_id, sizeof(drawer_rm->ext_id), tr->ext_id);
                        if (drawer_rm->ext_id[0] == '\0' && strncmp(tr->path, "muzaiten-ext:", 13U) == 0) {
                            (void)build_extract_ext_id_from_uri(tr->path, drawer_rm->ext_id, sizeof(drawer_rm->ext_id));
                        }
                        cat_copy(drawer_rm->ext_connection_id, sizeof(drawer_rm->ext_connection_id), tr->ext_connection_id);
                        cat_copy(drawer_rm->ext_artwork_ref, sizeof(drawer_rm->ext_artwork_ref), tr->ext_artwork_ref);
                        cat_copy(drawer_rm->ext_artwork_sha256, sizeof(drawer_rm->ext_artwork_sha256), tr->ext_artwork_sha256);
                        cat_copy(drawer_rm->recording_id, sizeof(drawer_rm->recording_id), tr->recording_id);
                        cat_copy(drawer_rm->release_id, sizeof(drawer_rm->release_id), tr->release_id);
                        cat_copy(drawer_rm->listing_id, sizeof(drawer_rm->listing_id), tr->listing_id);
                    }
                    bool is_cur = mzt_ipc_has_active_track(ipc) &&
                        (tr->path[0] != '\0' && ipc->current_path[0] != '\0'
                         ? strcmp(tr->path, ipc->current_path) == 0 &&
                           strcmp(tr->ext_connection_id, ipc->current_ext_connection_id) == 0
                         : tr->occurrence_id[0] != '\0' &&
                           strcmp(tr->occurrence_id, ipc->current_occurrence_id) == 0);
                    bool hov = mouse_in_alb && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
                    uint32_t rbg = is_cur ? th->row_playing
                                 : (hov ? th->row_hover : ((dt % 2 == 1) ? th->row_alt : th->surface_content));
                    mzt_emit_fill(ui, drid, &rb, 0.0f, rbg, aclip);

                    float cx = rb.x + 8.0f;
                    char ds[32];
                    mzt_format_duration(tr->duration_sec, ds);
                    char dr_artk[384];
                    mzt_format_track_art_key(tr->artwork_key, tr->ext_id, tr->ext_connection_id, tr->ext_artwork_ref,
                                             tr->ext_artwork_sha256, tr->path, tr->listing_id,
                                             tr->recording_id, tr->release_id, dr_artk);
                    if (drawer_rm) cat_copy(drawer_rm->artwork_key, sizeof(drawer_rm->artwork_key), dr_artk);
                    for (int c = 0; c < ui->active_col_count; ++c) {
                        int ck = ui->active_cols[c].col_kind;
                        gishur_box cb = {cx, rb.y, dcw[c], rb.height, gishur_attach_idx_invalid(), 0U};
                        if (ck == COL_KIND_ART) {
                            if (drawer_rm != NULL) drawer_rm->renders_artwork = true;
                            gishur_box thb = {cx + 4.0f, floorf(rb.y + (rb.height - 16.0f) * 0.5f),
                                              16.0f, 16.0f, gishur_attach_idx_invalid(), 0U};
                            mzt_art_fallback_kind fk = emit_cover_art_live(ui, ipc, drid, &thb, tr->path,
                                                dr_artk, NULL, NULL,
                                                2.0f, false, aclip, NULL, NULL, NULL);
                            if (drawer_rm != NULL) drawer_rm->fallback_kind = (uint8_t)fk;
                        } else if (ck == COL_KIND_RATING) {
                            if (mzt_hover_hit(ui, &cb, hov)) ui->hover_text = hover_rating(ui, tr->rating);
                            mzt_emit_stars_row(ui, drid, cx + 4.0f, rb.y + rb.height * 0.5f,
                                               tr->rating, 18.0f, 16.0f, false, true, aclip);
                        } else {
                            const char *txt = "";
                            uint32_t st_id = STYLE_SMALL;
                            uint32_t col = th->text_secondary;
                            if (ck == COL_KIND_INDEX) {
                                if (is_cur) {
                                    float isz = 11.0f;
                                    emit_playing_eq_glyph(ui, drid, ipc,
                                                          cb.x + cb.width - isz - 2.0f,
                                                          floorf(cb.y + (cb.height - isz) * 0.5f),
                                                          isz, th->ok_green, aclip);
                                    cx += dcw[c] + 6.0f;
                                    continue;
                                }
                                txt = mzt_arena_printf(ui, "%d", tr->track_number); st_id = STYLE_MONO; col = th->text_muted;
                            }
                            else if (ck == COL_KIND_TITLE) { txt = tr->title; st_id = is_cur ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM; col = is_cur ? th->row_playing_text : th->text_primary; }
                            else if (ck == COL_KIND_ALBUM) { txt = tr->album; }
                            else if (ck == COL_KIND_ARTIST) { txt = tr->artist; }
                            else if (ck == COL_KIND_DURATION) { txt = ds; st_id = STYLE_MONO; }
                            else if (ck == COL_KIND_YEAR) { txt = tr->year; st_id = STYLE_MONO; col = th->text_muted; }
                            else if (ck == COL_KIND_DATE) { txt = tr->release_date; st_id = STYLE_MONO; col = th->text_muted; }
                            if (ck == COL_KIND_TITLE || ck == COL_KIND_ALBUM || ck == COL_KIND_ARTIST) {
                                hover_append_if_truncated(ui, &cb, hov, txt, st_id);
                            }
                            mzt_label label = {ID_EXPLORER_HDR, (uint32_t)ck, tr->path, .focused = false};
                            emit_label(ui, label, drid, &cb, txt, st_id, col, false, ui->active_cols[c].right_align, aclip);
                        }
                        cx += dcw[c] + 6.0f;
                    }
                }
            }
        }
        if (has_alb_vp) {
            emit_overlay_scrollbar(ui, &ui->album_sb, &alb_vp, album_y,
                                   ui->last_album_max_scroll, (double)alb_vp.height, ID_ALBUM_GRID);
            gishur_box cbtn = {
                ui->last_album_pane_box.x + ui->last_album_pane_box.width - 31.0f,
                ui->last_album_pane_box.y + 6.0f,
                24.0f, 24.0f, gishur_attach_idx_invalid(), 0U
            };
            ui->last_album_corner_box = cbtn;
            emit_floating_corner_btn(ui, ID_ALBUM_CORNER_BTN, &cbtn, MZT_IMG_SORT,
                                     ui->album_sort_dropdown_open, alb_flt[0] != '\0', allow_hover, aclip);
        }
        if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_ALBUMS &&
            mzt_find_box_ui(ui, &gf, ID_PANEL_SEARCH_BAR, &b)) {
            emit_panel_search_bar(ui, &b, ipc);
        }
    }

    /* 4b. Center Pane: Search 4-line Match Cards (04-search-results.png) */
    if (ui->view == MZT_VIEW_SEARCH) {
        if (mzt_find_box_ui(ui, &gf, ID_VIEW_TOOLBAR, &b)) {
            mzt_emit_fill(ui, ID_VIEW_TOOLBAR, &b, 0.0f, th->window_base, 0U);
            mzt_emit_fill_xywh(ui, ID_VIEW_TOOLBAR, b.x, b.y + b.height - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
        }
        if (mzt_find_box_ui(ui, &gf, ID_SEARCH_BOX, &b)) {
            const char *ph = "Search library...  (artist:, album:, title:, ext:, khz:, kbps:, rating:, ...)";
            mzt_emit_text_input(ui, ID_SEARCH_BOX, &b, &ui->search_input, ph,
                                STYLE_SMALL, 8.0f, search_q[0] != '\0' ? 28.0f : 8.0f, 5.0f, 0U,
                                &ui->last_search_text_box);
            if (search_q[0] != '\0' && mzt_find_box_ui(ui, &gf, ID_SEARCH_CLEAR, &b)) {
                mzt_emit_image_xywh(ui, ID_SEARCH_CLEAR, MZT_IMG_CLEAR_X, b.x + 2.0f, b.y + 2.0f,
                                    16.0f, 16.0f, 0.0f, th->text_secondary, 0U);
            }
        }
        if (mzt_find_box_ui(ui, &gf, ID_TOOLBAR_SUMMARY, &b)) {
            const char *mode_s = ui->live_search_fuzzy ? "fuzzy" : "exact";
            const char *hid_s = (ipc->search_hidden_count > 0)
                ? mzt_arena_printf(ui, " · %d hidden by exclusions", ipc->search_hidden_count) : "";
            const char *tel = NULL;
            if (live_v2) {
                double ms = (double)(ipc->search_total_us > 0 ? ipc->search_total_us : ipc->search_match_us) / 1000.0;
                const char *index_state = ipc->search_index_state[0] ? ipc->search_index_state : "checking";
                if (ipc->search_pending) {
                    tel = mzt_arena_printf(ui, "Searching... · Index %s", index_state);
                } else if (search_q[0] == '\0') {
                    tel = mzt_arena_printf(ui, "Index %s · %d tracks · %s", index_state, ipc->search_indexed_tracks, mode_s);
                } else {
                    tel = mzt_arena_printf(ui, "%d match%s%s · Index %s · %.1f ms · %s",
                                           ipc->search_total_matches,
                                           ipc->search_total_matches == 1 ? "" : "es", hid_s, index_state, ms, mode_s);
                }
            } else {
                tel = mzt_arena_printf(ui, "%llu / %d · %s%s",
                                       (unsigned long long)total_items, ui->catalog.track_count,
                                       mode_s, hid_s);
            }
            bool index_error = ipc->search_index_error[0] != '\0' && strcmp(ipc->search_index_state, "error") == 0;
            if (index_error) {
                tel = mzt_arena_printf(ui, "Index error: %s%s", ipc->search_index_error, hid_s);
            }
            if (mzt_hover_hit(ui, &b, allow_hover)) ui->hover_text = tel;
            mzt_emit_text(ui, ID_TOOLBAR_SUMMARY, &b, tel, STYLE_SMALL,
                          index_error ? th->err_text : th->text_secondary, false, true, 0U);
        }

        uint16_t list_clip = 0U;
        gishur_box search_vp = {0};
        bool has_search_vp = false;
        if (mzt_find_box_ui(ui, &gf, ID_LIST_ROW_AREA, &b)) {
            mzt_emit_fill(ui, ID_LIST_ROW_AREA, &b, 0.0f, th->surface_content, 0U);
        }
        if (mzt_find_box_ui(ui, &gf, ID_LIST_VIEWPORT, &search_vp)) {
            list_clip = mzt_push_clip(ui, &search_vp);
            has_search_vp = true;
        }
        bool mouse_in_search_vp = allow_hover && has_search_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &search_vp);
        for (uint32_t slot = 0U; slot < vis_count; ++slot) {
            uint64_t gidx = sl_win.first_item + (uint64_t)slot;
            uint64_t rid = (uint64_t)ID_ROW_BASE + (uint64_t)slot * 16ULL;
            if (!mzt_find_box_ui(ui, &gf, rid, &b)) continue;

            const mzt_cat_track *ctr = NULL;
            const mzt_track *live_tr = NULL;
            const mzt_search_hit *live_hit = NULL;
            if (live_v2 && gidx < ipc->search_hit_count) {
                live_hit = &ipc->search_hits[gidx];
                live_tr = &live_hit->track;
            } else if (ipc->conn == MZT_CONN_CONNECTED && ipc->search_count > 0U && gidx < ipc->search_count) {
                live_tr = &ipc->search_items[gidx];
            } else if (gidx < (uint64_t)filtered_count) {
                ctr = &ui->catalog.tracks[ui->tmp_filtered_indices[gidx]];
            }
            const char *t_title = live_tr != NULL ? live_tr->title : (ctr != NULL ? ctr->title : "");
            const char *t_artist = live_tr != NULL ? live_tr->artist : (ctr != NULL ? ctr->artist : "");
            const char *t_album = live_tr != NULL ? live_tr->album : (ctr != NULL ? ctr->album : "");
            const char *t_date = (live_tr != NULL && live_tr->date[0] != '\0') ? live_tr->date
                               : (ctr != NULL ? ctr->release_date : "");
            const char *t_path = live_tr != NULL ? live_tr->path : (ctr != NULL ? ctr->path : "");
            const char *t_pdir = live_tr != NULL ? live_tr->parent_dir : (ctr != NULL ? ctr->parent_dir : "");
            const char *t_eid = live_tr != NULL ? live_tr->ext_id : (ctr != NULL ? ctr->ext_id : "");
            const char *t_ecid = live_tr != NULL ? live_tr->ext_connection_id : (ctr != NULL ? ctr->ext_connection_id : "");
            const char *t_eref = live_tr != NULL ? live_tr->ext_artwork_ref : (ctr != NULL ? ctr->ext_artwork_ref : "");
            const char *t_esha = live_tr != NULL ? live_tr->ext_artwork_sha256 : (ctr != NULL ? ctr->ext_artwork_sha256 : "");
            const char *t_rec = live_tr != NULL ? live_tr->recording_id : (ctr != NULL ? ctr->recording_id : "");
            const char *t_rel = live_tr != NULL ? live_tr->release_id : (ctr != NULL ? ctr->release_id : "");
            const char *t_lid = live_tr != NULL ? live_tr->listing_id : (ctr ? ctr->listing_id : "");
            const char *t_raw_ak = live_tr != NULL ? live_tr->artwork_key : (ctr != NULL ? ctr->artwork_key : "");
            char live_fmt[64] = "", live_codec[64] = "";
            if (live_tr != NULL) cat_format_live_audio(live_tr, live_fmt, live_codec);
            const char *t_codec = (live_tr != NULL && live_codec[0] != '\0') ? live_codec
                                : (ctr != NULL ? ctr->codec_summary : "Audio");
            double t_dur = live_tr != NULL ? live_tr->duration_sec : (ctr != NULL ? ctr->duration_sec : 0.0);
            const char *t_occ = live_tr != NULL ? live_tr->occurrence_id : (ctr != NULL ? ctr->occurrence_id : "");

            char artk[384];
            mzt_format_track_art_key(t_raw_ak, t_eid, t_ecid, t_eref, t_esha, t_path,
                                     t_lid, t_rec, t_rel, artk);

            mzt_visible_row_meta *search_rm = NULL;
            if (mzt_ui_ensure_vis_rows(ui, ui->vis_row_count + 1)) {
                search_rm = &ui->vis_rows[ui->vis_row_count++];
                memset(search_rm, 0, sizeof(*search_rm));
                search_rm->global_index = (int)gidx;
                search_rm->catalog_index = ctr != NULL ? ui->tmp_filtered_indices[gidx] : -1;
                search_rm->renders_artwork = true;
                cat_copy(search_rm->occurrence_id, sizeof(search_rm->occurrence_id), t_occ);
                cat_copy(search_rm->title, sizeof(search_rm->title), t_title);
                cat_copy(search_rm->path, sizeof(search_rm->path), t_path);
                cat_copy(search_rm->parent_dir, sizeof(search_rm->parent_dir), t_pdir);
                cat_copy(search_rm->ext_id, sizeof(search_rm->ext_id), t_eid);
                if (search_rm->ext_id[0] == '\0' && strncmp(t_path, "muzaiten-ext:", 13U) == 0) {
                    (void)build_extract_ext_id_from_uri(t_path, search_rm->ext_id, sizeof(search_rm->ext_id));
                }
                cat_copy(search_rm->ext_connection_id, sizeof(search_rm->ext_connection_id), t_ecid);
                cat_copy(search_rm->ext_artwork_ref, sizeof(search_rm->ext_artwork_ref), t_eref);
                cat_copy(search_rm->ext_artwork_sha256, sizeof(search_rm->ext_artwork_sha256), t_esha);
                cat_copy(search_rm->recording_id, sizeof(search_rm->recording_id), t_rec);
                cat_copy(search_rm->release_id, sizeof(search_rm->release_id), t_rel);
                cat_copy(search_rm->listing_id, sizeof(search_rm->listing_id), t_lid);
                cat_copy(search_rm->artwork_key, sizeof(search_rm->artwork_key), artk);
            }

            if (has_search_vp && (b.y >= search_vp.y + search_vp.height - 0.5f || b.y + b.height <= search_vp.y + 0.5f)) {
                continue;
            }
            /* Without a selection the first result is the one Enter queues. */
            bool is_sel = mzt_sel_contains(ui, (int)gidx) ||
                          (gidx == 0U && ui->selected_row < 0 && ui->selected_row_count == 0);
            bool hov = mouse_in_search_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
            const char *search_tip = hover_track(ui, ipc, live_tr, NULL, 0);
            if (search_tip != NULL && mzt_hover_hit(ui, &b, mouse_in_search_vp)) {
                ui->hover_text = search_tip;
            }
            uint32_t bg = is_sel ? th->row_selected
                        : (hov ? th->row_hover : ((gidx % 2ULL == 1ULL) ? th->row_alt : th->surface_content));
            mzt_emit_fill(ui, (uint32_t)rid, &b, 0.0f, bg, list_clip);
            mzt_emit_fill_xywh(ui, (uint32_t)rid, b.x, b.y + b.height - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, list_clip);

            float art_s = floorf(fminf(64.0f, fmaxf(48.0f, b.height - 14.0f)));
            gishur_box art_b = {
                b.x + 8.0f,
                b.y + floorf((b.height - 1.0f - art_s) * 0.5f),
                art_s,
                art_s,
                gishur_attach_idx_invalid(),
                0U
            };
            mzt_art_fallback_kind sfk = emit_cover_art_live(ui, ipc, (uint32_t)rid + 1U, &art_b, t_path, artk,
                                NULL, NULL, 3.0f, false, list_clip, NULL, NULL, NULL);
            if (search_rm != NULL) search_rm->fallback_kind = (uint8_t)sfk;

            uint32_t c_pri = th->text_primary;
            uint32_t c_sec = is_sel ? th->text_on_sel_secondary : th->text_secondary;
            uint32_t c_mut = is_sel ? th->text_on_sel_secondary : th->text_muted;
            uint32_t c_ico = is_sel ? th->text_on_sel_secondary : th->text_secondary;

            float line_h = 16.0f;
            float y0 = b.y + floorf((b.height - line_h * 4.0f) * 0.5f);
            if (y0 < b.y + 2.0f) y0 = b.y + 2.0f;
            float icon_x = art_b.x + art_b.width + 10.0f;
            float text_x = icon_x + 22.0f;
            float tech_x = b.x + b.width - 210.0f;
            float title_w = fmaxf(0.0f, tech_x - 6.0f - text_x);
            float body_w = fmaxf(0.0f, (b.x + b.width - 14.0f) - text_x);
            static const uint32_t line_icons[4] = {
                MZT_IMG_MUSIC_NOTE, MZT_IMG_PERSON, MZT_IMG_DISC, MZT_IMG_FOLDER_OUTLINE
            };
            for (int ln = 0; ln < 4; ++ln) {
                mzt_emit_image_xywh(ui, (uint32_t)rid, line_icons[ln],
                                    icon_x, y0 + (float)ln * line_h + 1.0f,
                                    14.0f, 14.0f, 0.0f, c_ico, list_clip);
            }

            char dur_s[32];
            mzt_format_duration(t_dur, dur_s);
            const char *tech = mzt_arena_printf(ui, "%s   %s", t_codec, dur_s);
            gishur_box tech_b = {tech_x, y0, 200.0f, line_h, gishur_attach_idx_invalid(), 0U};
            mzt_label label = {ID_SEARCH_BOX, 4, t_occ[0] ? t_occ : t_path, .focused = ui->focused_row == (int)gidx};
            emit_label(ui, label, (uint32_t)rid, &tech_b, tech, STYLE_CAPTION, c_mut, false, true, list_clip);

            gishur_box l0 = {text_x, y0, title_w, line_h, gishur_attach_idx_invalid(), 0U};
            hover_append_if_truncated(ui, &l0, hov, t_title, STYLE_SMALL);
            label.field = 0;
            emit_search_line(ui, label, (uint32_t)rid, &l0, t_title, search_q,
                             live_hit ? live_hit->title_spans : NULL, live_hit ? live_hit->title_span_count : 0,
                             STYLE_SMALL, c_pri, list_clip);

            gishur_box l1 = {text_x, y0 + line_h, body_w, line_h, gishur_attach_idx_invalid(), 0U};
            hover_append_if_truncated(ui, &l1, hov, t_artist, STYLE_SMALL);
            label.field = 1;
            emit_search_line(ui, label, (uint32_t)rid, &l1, t_artist, search_q,
                             live_hit ? live_hit->artist_spans : NULL, live_hit ? live_hit->artist_span_count : 0,
                             STYLE_SMALL, c_sec, list_clip);

            const char *alb_line = t_date[0] != '\0' ? mzt_arena_printf(ui, "%s  (%s)", t_album, t_date) : t_album;
            gishur_box l2 = {text_x, y0 + line_h * 2.0f, body_w, line_h, gishur_attach_idx_invalid(), 0U};
            hover_append_if_truncated(ui, &l2, hov, alb_line, STYLE_SMALL);
            label.field = 2;
            emit_search_line(ui, label, (uint32_t)rid, &l2, alb_line, search_q,
                             live_hit ? live_hit->album_spans : NULL, live_hit ? live_hit->album_span_count : 0,
                             STYLE_SMALL, c_sec, list_clip);

            gishur_box l3 = {text_x, y0 + line_h * 3.0f, body_w, line_h, gishur_attach_idx_invalid(), 0U};
            label.field = 3;
            emit_search_line(ui, label, (uint32_t)rid, &l3, t_path, search_q,
                             live_hit ? live_hit->path_spans : NULL, live_hit ? live_hit->path_span_count : 0,
                             STYLE_CAPTION, c_mut, list_clip);
        }
        if (has_search_vp) {
            emit_overlay_scrollbar(ui, &ui->list_sb, &search_vp, *scroll_ref,
                                   ui->last_list_max_scroll, (double)search_vp.height, ID_SCROLLBAR_THUMB);
        }
    } else if (ui->view == MZT_VIEW_HISTORY) {
        if (mzt_find_box_ui(ui, &gf, ID_CENTER_PANE, &b)) {
            uint16_t hclip = mzt_push_clip(ui, &b);
            mzt_ui_emit_history_panel(ui, ipc, &b, false, hclip);
        }
    } else if (ui->view == MZT_VIEW_EXTENSIONS) {
        if (live_ext) ext_anchor_append(ui, ipc);
        ui->ext_cache_repaint = false;
        mzt_ext_hits_clear(ui);
        mzt_ext_carousels_clear(ui);
        mzt_ext_hdr_zones_clear(ui);
        mzt_ext_vis_art_clear(ui);
        mzt_ext_vis_order_clear(ui);
        mzt_ext_disc_shelves_clear(ui);
        const char *ext_q = p6_text_input_text(&ui->ext_search_input);
        const char *ext_name = (active_ext != NULL && active_ext->name[0] != '\0')
            ? active_ext->name
            : "Extensions";
        const char *ext_id_key = (active_ext != NULL && active_ext->id[0] != '\0') ? active_ext->id : "demo";
        const char *cur_dest_key = ui->ext_active_dest[0] != '\0'
            ? ui->ext_active_dest : (live_ext && ipc->ext_destination[0] != '\0' ? ipc->ext_destination : "home");

        static const struct { const char *id; const char *lbl; } demo_dests[7] = {
            {"home", "Home"}, {"mixes", "Mixes & Radio"}, {"explore", "Explore"},
            {"library", "Library"}, {"playlists", "Playlists"},
            {"liked", "Liked Songs"}, {"history", "History"},
        };

        /* Unified 1-Row Hub Header Bar */
        gishur_box subhdr_box = {0};
        bool has_subhdr = mzt_find_box_ui(ui, &gf, ID_EXT_SUBHDR, &subhdr_box);
        if (has_subhdr) {
            mzt_emit_fill(ui, ID_EXT_SUBHDR, &subhdr_box, 0.0f, th->window_base, 0U);
            mzt_emit_fill_xywh(ui, ID_EXT_SUBHDR, subhdr_box.x, subhdr_box.y + subhdr_box.height - 1.0f,
                               subhdr_box.width, 1.0f, 0.0f, th->hairline_dark, 0U);
        }
        const mzt_ext_history *history = ui->ext_history;
        const bool can_back = history != NULL && history->cursor > 0U;
        const bool can_forward = history != NULL && history->cursor + 1U < history->count;
        const uint32_t disabled_icon_col = (th->text_muted & 0x00FFFFFFU) | (0x78U << 24);
        if (mzt_find_box_ui(ui, &gf, ID_EXT_BACK, &b)) {
            if (can_back && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b)) {
                mzt_emit_fill(ui, ID_EXT_BACK, &b, 5.0f, th->btn_hover, 0U);
            }
            mzt_emit_image_xywh(ui, ID_EXT_BACK, MZT_IMG_CHEVRON_LEFT,
                                floorf(b.x + (b.width - 12.0f) * 0.5f),
                                floorf(b.y + (b.height - 12.0f) * 0.5f),
                                12.0f, 12.0f, 0.0f,
                                can_back ? th->text_primary : disabled_icon_col, 0U);
            if (mzt_hover_hit(ui, &b, allow_hover)) ui->hover_text = "Back";
        }
        if (mzt_find_box_ui(ui, &gf, ID_EXT_FORWARD, &b)) {
            if (can_forward && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b)) {
                mzt_emit_fill(ui, ID_EXT_FORWARD, &b, 5.0f, th->btn_hover, 0U);
            }
            mzt_emit_image_xywh(ui, ID_EXT_FORWARD, MZT_IMG_CHEVRON_RIGHT,
                                floorf(b.x + (b.width - 12.0f) * 0.5f),
                                floorf(b.y + (b.height - 12.0f) * 0.5f),
                                12.0f, 12.0f, 0.0f,
                                can_forward ? th->text_primary : disabled_icon_col, 0U);
            if (mzt_hover_hit(ui, &b, allow_hover)) ui->hover_text = "Forward";
        }
        if (mzt_find_box_ui(ui, &gf, ID_EXT_TITLE, &b)) {
            uint16_t tclip = mzt_push_clip(ui, &b);
            char progress[96];
            const char *label = live_ext ? mzt_ext_refresh_label(ipc, progress, sizeof(progress)) : NULL;
            if (label) {
                gishur_box note = b;
                if ((ipc->ext_route_open || ipc->ext_error[0] != '\0') &&
                    ipc->ext_detail_load_failed && !ipc->ext_loading && b.width >= 48.0f) {
                    gishur_box retry = b;
                    retry.width = fminf(b.width, 76.0f);
                    retry.x += b.width - retry.width;
                    note.width = fmaxf(0.0f, b.width - retry.width - 4.0f);
                    bool hover = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &retry);
                    mzt_emit_kv_button(ui, ID_EXT_TITLE, &retry, mzt_ext_page_label(ipc, NULL), true, false, hover, tclip);
                    (void)mzt_ext_hits_push(ui, MZT_EXT_HIT_PAGE_LOAD_MORE, &retry, 0, 0);
                }
                if (note.width > 0.0f)
                    mzt_emit_text(ui, ID_EXT_TITLE, &note, label, STYLE_SMALL_BOLD, th->text_muted, false, false, tclip);
            } else if (ui->ext_nav_count > 0 || (live_ext && ipc->ext_in_detail)) {
                float cx = b.x;
                float max_x = b.x + b.width;
                const float chev_sz = 10.0f;
                const float home_sz = 12.0f;
                const float chev_y = floorf(b.y + (b.height - chev_sz) * 0.5f);
                const float home_y = floorf(b.y + (b.height - home_sz) * 0.5f);
                const float seg_pad_x = 5.0f;
                const char *root_lbl = ext_name;
                if (active_ext != NULL && ui->ext_subtab >= 0 && ui->ext_subtab < active_ext->destination_count) {
                    root_lbl = active_ext->destinations[ui->ext_subtab].label;
                } else if (!live_ext && ui->ext_subtab >= 0 && ui->ext_subtab < 7) {
                    root_lbl = demo_dests[ui->ext_subtab].lbl;
                }
                bool is_home_root = (strcasecmp(root_lbl, "home") == 0);
                float icon_lead = is_home_root ? (home_sz + 4.0f) : 0.0f;
                float rw = mzt_measure_text_w(ui, root_lbl, STYLE_SMALL) + icon_lead + seg_pad_x * 2.0f;
                if (rw > 110.0f) rw = 110.0f;
                if (rw > max_x - cx) rw = max_x - cx;
                gishur_box rb = {cx, b.y, rw, b.height, gishur_attach_idx_invalid(), 0U};
                bool rhov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
                uint32_t root_col = rhov ? th->text_primary : th->text_muted;
                if (rhov) mzt_emit_fill(ui, ID_EXT_BREADCRUMBS, &rb, 4.0f, th->btn_hover, tclip);
                float rx = rb.x + seg_pad_x;
                if (is_home_root && rb.width >= home_sz + seg_pad_x * 2.0f) {
                    mzt_emit_image_xywh(ui, ID_EXT_BREADCRUMBS, MZT_IMG_HOME,
                                        rx, home_y, home_sz, home_sz, 0.0f, root_col, tclip);
                    rx += home_sz + 4.0f;
                }
                float rtw = fmaxf(0.0f, rb.x + rb.width - seg_pad_x - rx);
                if (rtw > 1.0f) {
                    gishur_box rtb = {rx, b.y, rtw, b.height, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_EXT_BREADCRUMBS, &rtb, root_lbl, STYLE_SMALL,
                                  root_col, false, false, tclip);
                }
                (void)mzt_ext_hits_push(ui, MZT_EXT_HIT_BREADCRUMB, &rb, -1, 0);
                cx += rw + 2.0f;

                /* Deduplicate consecutive identical crumbs so Home > mus.7 never doubles. */
                int crumbs = ui->ext_nav_count;
                const char *prev_crumb = root_lbl;
                for (int ci = 0; ci < crumbs && cx < max_x - 20.0f; ++ci) {
                    const char *clbl = ui->ext_nav_stack[ci].title[0] != '\0'
                        ? ui->ext_nav_stack[ci].title : "Details";
                    if (ci > 0 && strcmp(ui->ext_nav_stack[ci].key, ui->ext_nav_stack[ci - 1].key) == 0 &&
                        strcmp(clbl, prev_crumb) == 0) {
                        continue;
                    }
                    prev_crumb = clbl;
                    mzt_emit_image_xywh(ui, ID_EXT_BREADCRUMBS, MZT_IMG_CHEVRON_RIGHT,
                                        cx + 2.0f, chev_y, chev_sz, chev_sz, 0.0f, th->text_muted, tclip);
                    cx += chev_sz + 4.0f;
                    bool is_last = (ci + 1 == crumbs);
                    uint32_t cstyle = is_last ? STYLE_SMALL_BOLD : STYLE_SMALL;
                    float cw = mzt_measure_text_w(ui, clbl, cstyle) + seg_pad_x * 2.0f;
                    if (cw > max_x - cx) cw = max_x - cx;
                    if (cw < 20.0f) break;
                    gishur_box cb = {cx, b.y, cw, b.height, gishur_attach_idx_invalid(), 0U};
                    bool chov = !is_last && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
                    if (chov) mzt_emit_fill(ui, ID_EXT_BREADCRUMBS, &cb, 4.0f, th->btn_hover, tclip);
                    gishur_box ctb = {cb.x + seg_pad_x, b.y, fmaxf(0.0f, cb.width - seg_pad_x * 2.0f), b.height,
                                      gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_EXT_BREADCRUMBS, &ctb, clbl, cstyle,
                                  is_last ? th->text_primary : (chov ? th->text_primary : th->text_muted),
                                  false, false, tclip);
                    if (!is_last) {
                        (void)mzt_ext_hits_push(ui, MZT_EXT_HIT_BREADCRUMB, &cb, ci, 0);
                    }
                    cx += cw + 2.0f;
                }
                if (crumbs == 0 && live_ext && ipc->ext_in_detail && cx < max_x - 20.0f) {
                    const char *dlbl = ipc->ext_detail_title[0] ? ipc->ext_detail_title : "Details";
                    mzt_emit_image_xywh(ui, ID_EXT_BREADCRUMBS, MZT_IMG_CHEVRON_RIGHT,
                                        cx + 2.0f, chev_y, chev_sz, chev_sz, 0.0f, th->text_muted, tclip);
                    cx += chev_sz + 4.0f;
                    gishur_box ctb = {cx + seg_pad_x, b.y, fmaxf(0.0f, max_x - cx - seg_pad_x), b.height,
                                      gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_EXT_BREADCRUMBS, &ctb, dlbl,
                                  STYLE_SMALL_BOLD, th->text_primary, false, false, tclip);
                }
            } else if (live_ext && ipc->ext_search_active_query[0] != '\0') {
                const char *stitle = mzt_arena_printf(ui, "Search: %s", ipc->ext_search_active_query);
                mzt_emit_text(ui, ID_EXT_TITLE, &b, stitle, STYLE_SMALL_BOLD, th->text_primary, false, false, tclip);
            }
        }
        /* Compute floating leftward search pill bounds up front so tab hover stays clean underneath. */
        gishur_box search_slot = {0};
        bool has_search_slot = mzt_find_box_ui(ui, &gf, ID_EXT_SEARCH_BOX, &search_slot);
        bool search_collapsed_rest = (ui->ext_search_anim_t < 0.08f && !ui->ext_search_open &&
                                      !ui->ext_search_input.focused && ext_q[0] == '\0');
        gishur_box search_pill = search_slot;
        if (has_search_slot) {
            if (!search_collapsed_rest) {
                float right_edge = search_slot.x + search_slot.width;
                float pill_w = mzt_ext_search_pill_width(ui);
                float min_x = has_subhdr ? (subhdr_box.x + 8.0f) : 8.0f;
                gishur_box nav_b = {0};
                if (mzt_find_box_ui(ui, &gf, ID_EXT_FORWARD, &nav_b)) {
                    min_x = fmaxf(min_x, nav_b.x + nav_b.width + 6.0f);
                } else if (mzt_find_box_ui(ui, &gf, ID_EXT_BACK, &nav_b)) {
                    min_x = fmaxf(min_x, nav_b.x + nav_b.width + 6.0f);
                }
                float pill_x = right_edge - pill_w;
                if (pill_x < min_x) {
                    pill_x = min_x;
                    pill_w = fmaxf(28.0f, right_edge - pill_x);
                }
                search_pill = (gishur_box){pill_x, search_slot.y, pill_w, search_slot.height,
                                           gishur_attach_idx_invalid(), 0U};
            }
            ui->ext_search_pill_box = search_pill;
        }
        bool mouse_over_search_pill = has_search_slot && !search_collapsed_rest &&
                                      allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &search_pill);

        /* Destination tabs centered across the full subheader bar width, clamping cleanly when narrow */
        ui->ext_dest_overflow_btn_box = (gishur_box){0};
        if (mzt_find_box_ui(ui, &gf, ID_EXT_DEST_BAR, &b)) {
            uint16_t dclip = mzt_push_clip(ui, &b);
            bool use_live_dests = (live_ext && active_ext != NULL && active_ext->destination_count > 0);
            int ord_dests[64];
            float pill_ws[64];
            int vis_dest_n = mzt_ext_build_ordered_dests(ui, use_live_dests ? active_ext : NULL, ord_dests, 64, false);
            float avail_w = fmaxf(0.0f, b.width - 4.0f);
            float more_reserve = 34.0f;
            int fit_count = 0;
            float strip_w = 0.0f;
            ui->ext_dest_overflow_count = 0;
            ui->ext_dest_overflow_first = -1;

            for (int oi = 0; oi < vis_dest_n; ++oi) {
                int di = ord_dests[oi];
                const char *dlbl = use_live_dests ? active_ext->destinations[di].label : demo_dests[di % 7].lbl;
                float pw = mzt_measure_text_w(ui, dlbl, STYLE_SMALL_BOLD) + 16.0f;
                if (pw < 44.0f) pw = 44.0f;
                if (pw > 150.0f) pw = 150.0f;
                pill_ws[oi] = pw;
                bool has_more_after = (oi + 1 < vis_dest_n);
                float next_w = strip_w + (fit_count > 0 ? 3.0f : 0.0f) + pw;
                float lim = has_more_after ? (avail_w - more_reserve) : avail_w;
                if (next_w > lim && oi > 0) {
                    ui->ext_dest_overflow_first = di;
                    for (int k = oi; k < vis_dest_n && ui->ext_dest_overflow_count < 64; ++k) {
                        ui->ext_dest_overflow_ids[ui->ext_dest_overflow_count++] = ord_dests[k];
                    }
                    break;
                }
                strip_w = next_w;
                fit_count++;
            }
            if (ui->ext_dest_overflow_count > 0) {
                strip_w += (fit_count > 0 ? 5.0f : 0.0f) + 28.0f;
            }
            float left_bound = b.x + 2.0f;
            float right_lim = b.x + b.width - 2.0f;
            float bar_cx = has_subhdr ? (subhdr_box.x + subhdr_box.width * 0.5f) : (b.x + b.width * 0.5f);
            float dx = floorf(bar_cx - strip_w * 0.5f);
            float max_start = right_lim - strip_w;
            if (dx > max_start) dx = max_start;
            if (dx < left_bound) dx = left_bound;

            for (int oi = 0; oi < fit_count; ++oi) {
                int di = ord_dests[oi];
                const char *dlbl = use_live_dests ? active_ext->destinations[di].label : demo_dests[di % 7].lbl;
                const char *did = use_live_dests ? active_ext->destinations[di].id : demo_dests[di % 7].id;
                float pw = pill_ws[oi];
                gishur_box pb = {dx, b.y + 1.0f, pw, 24.0f, gishur_attach_idx_invalid(), 0U};
                bool act = !(live_ext && ipc->ext_in_detail) && ui->ext_nav_count == 0 &&
                           ((ui->ext_active_dest[0] != '\0')
                               ? (strcasecmp(ui->ext_active_dest, did) == 0)
                               : (ui->ext_subtab == di));
                bool hov = allow_hover && !mouse_over_search_pill && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &pb);
                if (act) mzt_emit_fill(ui, ID_EXT_DEST_BAR, &pb, 5.0f, th->tab_active_bg, dclip);
                else if (hov) mzt_emit_fill(ui, ID_EXT_DEST_BAR, &pb, 5.0f, th->btn_hover, dclip);
                mzt_emit_text(ui, ID_EXT_DEST_BAR, &pb, dlbl, act ? STYLE_SMALL_BOLD : STYLE_SMALL,
                              act ? th->tab_active_text : th->text_primary, true, false, dclip);
                (void)mzt_ext_hits_push(ui, MZT_EXT_HIT_DEST_PILL, &pb, di, 0);
                dx += pw + 3.0f;
            }
            if (ui->ext_dest_overflow_count > 0) {
                gishur_box mb = {dx + 2.0f, b.y + 1.0f, 28.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                if (mb.x + mb.width > right_lim) mb.x = right_lim - mb.width;
                ui->ext_dest_overflow_btn_box = mb;
                bool hov = allow_hover && !mouse_over_search_pill && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &mb);
                mzt_emit_fill(ui, ID_EXT_DEST_BAR, &mb, 4.0f,
                              ui->ext_dest_overflow_open ? th->btn_pressed : (hov ? th->btn_hover : th->btn_normal), dclip);
                mzt_emit_border(ui, ID_EXT_DEST_BAR, &mb, 4.0f, 1.0f, th->btn_border, dclip);
                mzt_emit_image_xywh(ui, ID_EXT_DEST_BAR, MZT_IMG_CHEVRON_DOWN,
                                    mb.x + 9.0f, mb.y + 7.0f, 10.0f, 10.0f, 0.0f, th->text_primary, dclip);
                (void)mzt_ext_hits_push(ui, MZT_EXT_HIT_DEST_OVERFLOW, &mb, ui->ext_dest_overflow_first, 0);
            }
        }
        if (has_search_slot) {
            float st = ui->ext_search_anim_t;
            if (search_collapsed_rest) {
                ui->last_ext_search_text_box = (gishur_box){0};
                ui->ext_search_clear_box = (gishur_box){0};
                bool shov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &search_slot);
                if (shov) {
                    mzt_emit_fill(ui, ID_EXT_SEARCH_BOX, &search_slot, 13.0f, th->btn_hover, 0U);
                    mzt_emit_border(ui, ID_EXT_SEARCH_BOX, &search_slot, 13.0f, 1.0f, th->btn_border, 0U);
                }
                mzt_emit_image_xywh(ui, ID_EXT_SEARCH_BOX, MZT_IMG_NAV_SEARCH,
                                    floorf(search_slot.x + (search_slot.width - 13.0f) * 0.5f),
                                    floorf(search_slot.y + (search_slot.height - 13.0f) * 0.5f),
                                    13.0f, 13.0f, 0.0f,
                                    shov ? th->text_primary : th->text_secondary, 0U);
                if (mzt_hover_hit(ui, &search_slot, allow_hover)) ui->hover_text = "Search catalogue (Ctrl+F)";
            } else {
                bool show_clr = (ext_q[0] != '\0' && st > 0.35f && search_pill.width >= 60.0f);
                const char *ph = (st > 0.45f) ? "Search catalogue..." : "";
                if (search_pill.width > 34.0f) {
                    mzt_emit_shadow(ui, ID_EXT_SEARCH_BOX, &search_pill, 13.0f, 10.0f, 2.0f, th->shadow_soft, 0U);
                }
                mzt_emit_text_input(ui, ID_EXT_SEARCH_BOX, &search_pill, &ui->ext_search_input, ph,
                                    STYLE_SMALL, 26.0f, show_clr ? 24.0f : 10.0f, 13.0f, 0U,
                                    &ui->last_ext_search_text_box);
                mzt_emit_image_xywh(ui, ID_EXT_SEARCH_BOX, MZT_IMG_NAV_SEARCH,
                                    search_pill.x + 8.0f, floorf(search_pill.y + (search_pill.height - 13.0f) * 0.5f),
                                    13.0f, 13.0f, 0.0f,
                                    ui->ext_search_input.focused ? th->accent : th->text_muted, 0U);
                if (show_clr) {
                    gishur_box cb = {search_pill.x + search_pill.width - 22.0f,
                                     floorf(search_pill.y + (search_pill.height - 18.0f) * 0.5f),
                                     18.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
                    ui->ext_search_clear_box = cb;
                    mzt_emit_image_xywh(ui, ID_EXT_SEARCH_CLEAR, MZT_IMG_CLEAR_X, cb.x + 1.0f, cb.y + 1.0f,
                                        16.0f, 16.0f, 0.0f, th->text_secondary, 0U);
                    if (mzt_hover_hit(ui, &cb, allow_hover)) ui->hover_text = "Clear search";
                } else {
                    ui->ext_search_clear_box = (gishur_box){0};
                }
            }
        }
        if (mzt_find_box_ui(ui, &gf, ID_EXT_ACCT_BTN, &b)) {
            bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
            mzt_ext_acct_btn_mode acct_mode = mzt_ext_acct_button_mode(ui, ipc, active_ext);
            if (acct_mode == MZT_EXT_ACCT_BTN_SIGN_IN) {
                mzt_emit_fill(ui, ID_EXT_ACCT_BTN, &b, 13.0f,
                              hov ? th->btn_hover : th->btn_normal, 0U);
                mzt_emit_border(ui, ID_EXT_ACCT_BTN, &b, 13.0f, 1.0f, th->accent, 0U);
                mzt_emit_text(ui, ID_EXT_ACCT_BTN, &b, "Sign in...", STYLE_SMALL_BOLD,
                              th->accent, true, false, 0U);
                if (mzt_hover_hit(ui, &b, allow_hover)) {
                    ui->hover_text = (active_ext != NULL && active_ext->name[0] != '\0')
                        ? mzt_arena_printf(ui, "Sign in to %s", active_ext->name)
                        : "Sign in";
                }
            } else if (acct_mode == MZT_EXT_ACCT_BTN_AVATAR) {
                char conn_id[96] = "", acct_lbl[128] = "", acct_hdl[128] = "";
                char av_ref[256] = "", av_sha[96] = "";
                (void)mzt_ext_active_account_info(ipc, active_ext,
                                                  conn_id, sizeof(conn_id), NULL,
                                                  acct_lbl, sizeof(acct_lbl),
                                                  acct_hdl, sizeof(acct_hdl),
                                                  av_ref, sizeof(av_ref),
                                                  av_sha, sizeof(av_sha));
                const char *eid = (active_ext != NULL && active_ext->id[0] != '\0')
                    ? active_ext->id : (ipc != NULL ? ipc->ext_active_id : "");
                bool hub_open = ui->ext_acct_popover_open || (ui->ctx_menu.open && ui->ctx_menu.is_ext_hub);
                emit_circular_avatar(ui, ipc, ID_EXT_ACCT_BTN, &b, eid, conn_id,
                                     av_ref, av_sha, acct_lbl, acct_hdl,
                                     hov || hub_open, false, 0U);
                if (mzt_hover_hit(ui, &b, allow_hover)) {
                    const char *tip_lbl = acct_lbl[0] ? acct_lbl : acct_hdl;
                    ui->hover_text = tip_lbl[0]
                        ? mzt_arena_printf(ui, "Account: %s", tip_lbl)
                        : "Account";
                }
            }
        }
        if (mzt_find_box_ui(ui, &gf, ID_EXT_MORE_BTN, &b)) {
            bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
            mzt_emit_fill(ui, ID_EXT_MORE_BTN, &b, 5.0f, hov ? th->btn_hover : th->btn_normal, 0U);
            mzt_emit_border(ui, ID_EXT_MORE_BTN, &b, 5.0f, 1.0f, th->btn_border, 0U);
            emit_dots_icon(ui, ID_EXT_MORE_BTN, &b, th->text_primary, 0U);
        }

        /* Body: Vertically Scrollable Uncapped Catalogue Canvas */
        gishur_box vp = {0};
        if (mzt_find_box_ui(ui, &gf, ID_LIST_VIEWPORT, &vp)) {
            if (live_ext) mzt_ext_page_layout(ui, ipc, &vp);
            ui->ext_last_vp_h = vp.height;
            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &vp, 0.0f, th->window_base, 0U);
            uint16_t eclip = mzt_push_clip(ui, &vp);
            bool mouse_in_ext_vp = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &vp);

            float ext_cov = (float)(cfg->ext_grid_cover >= 72 && cfg->ext_grid_cover <= 240 ? cfg->ext_grid_cover : 152);
            float card_w = ext_cov + 12.0f;
            float card_h = ext_cov + 46.0f;
            float ext_row_h = (float)(cfg->ext_list_row_height >= 18 && cfg->ext_list_row_height <= 64 ? cfg->ext_list_row_height : 34);
            float pad_x = 14.0f;
            float content_x = vp.x + pad_x;
            float content_w = vp.width - pad_x * 2.0f - 8.0f;
            if (content_w < 160.0f) content_w = 160.0f;
            float card_gap = 12.0f;
            int grid_cols = (int)floorf((content_w + card_gap) / (card_w + card_gap));
            if (grid_cols < 1) grid_cols = 1;
            bool can_play_coll = live_ext ? mzt_ext_has_catalogue_action(active_ext, "play-collection") : true;

            if (live_ext) mzt_ext_sync_selection(ui, ipc);
            bool ext_ui_loading = live_ext && ipc->ext_loading && !ipc->ext_quiet_refresh && !ipc->ext_saved_tail;
            if (ui->ext_scroll_restore && (!waiting_live || ipc->ext_cached ||
                (ipc->ext_route_open && !ext_ui_loading && (ipc->ext_item_count > 0U || ipc->ext_in_detail || ipc->ext_has_more)))) {
                ui->ext_scroll_restore = false;
            }
            bool loading_visit = (live_ext && ui->ext_visit_restoring && ext_ui_loading &&
                                  (!ipc->ext_cached || ui->ext_visit_pending)) || ui->ext_scroll_restore;
            bool has_ext_content = live_ext && (ipc->ext_item_count > 0U || ipc->ext_in_detail ||
                                                ipc->ext_has_detail_root || ipc->ext_has_more);
            if (loading_visit ||
                (live_ext && ((!ipc->ext_route_open && !ipc->ext_cached &&
                               (ipc->ext_error[0] != '\0' || !has_ext_content)) ||
                              !has_ext_content))) {
                ui->last_ext_max_scroll = 0.0;
                ui->last_ext_real_max_scroll = 0.0;
                if (!loading_visit && !mzt_has_any_overlay(ui)) ui->ext_scroll_y = 0.0;
                ui->ext_last_hero_full_h = 0.0f;
                if (!ipc->ext_route_open && ipc->ext_error[0] != '\0') {
                    gishur_box msgb = {vp.x + 20.0f, vp.y + vp.height * 0.5f - 42.0f, vp.width - 40.0f, 24.0f,
                                       gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_LIST_VIEWPORT, &msgb, ipc->ext_error, STYLE_BODY, th->err_text, true, false, eclip);
                    if (mzt_find_box_ui(ui, &gf, ID_EXT_RETRY_BTN, &b)) {
                        mzt_emit_kv_button(ui, ID_EXT_RETRY_BTN, &b, "Retry", true, false,
                                           allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), eclip);
                    }
                } else if (ipc->ext_route_open &&
                           (loading_visit || (ipc->ext_loading && !ipc->ext_quiet_refresh && !ipc->ext_saved_tail))) {
                    /* Known network wait: draw frame-0 skeletons without touching ext_scroll_y. */
                    const mzt_ext_nav_entry *cur_v = (ui->ext_history != NULL && ui->ext_history->count > 0U &&
                                                      ui->ext_history->cursor < ui->ext_history->count)
                        ? &ui->ext_history->visits[ui->ext_history->cursor].entry : NULL;
                    bool loading_detail = (cur_v != NULL && cur_v->is_detail) || ipc->ext_in_detail;
                    bool loading_search = !loading_detail &&
                        ((cur_v != NULL && cur_v->is_search) || ipc->ext_search_active_query[0] != '\0');
                    if (loading_detail) {
                        gishur_box hb = {content_x, vp.y + 6.0f, content_w, 128.0f, gishur_attach_idx_invalid(), 0U};
                        const char *known_title = (cur_v != NULL && cur_v->title[0] != '\0')
                            ? cur_v->title : ipc->ext_detail_title;
                        const char *known_artist = (cur_v != NULL && cur_v->artist[0] != '\0')
                            ? cur_v->artist : (ipc->ext_has_detail_root ? ipc->ext_detail_root.artist : "");
                        bool has_known_art = (cur_v != NULL && (cur_v->artwork_ref[0] != '\0' ||
                                                                cur_v->artwork_sha256[0] != '\0' ||
                                                                cur_v->artwork_key[0] != '\0'));
                        if (known_title[0] != '\0' || known_artist[0] != '\0' || has_known_art) {
                            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &hb, 8.0f,
                                          th->is_dark ? th->row_alt : th->surface_content, eclip);
                            mzt_emit_border(ui, ID_LIST_VIEWPORT, &hb, 8.0f, 1.0f, th->border_subtle, eclip);
                            float art_s = 104.0f;
                            gishur_box artb = {hb.x + 10.0f, hb.y + 9.0f, art_s, art_s,
                                               gishur_attach_idx_invalid(), 0U};
                            if (has_known_art) {
                                mzt_ext_item preview_item;
                                memset(&preview_item, 0, sizeof(preview_item));
                                cat_copy(preview_item.service, sizeof(preview_item.service), cur_v->service);
                                cat_copy(preview_item.item_type, sizeof(preview_item.item_type), cur_v->item_type);
                                cat_copy(preview_item.key, sizeof(preview_item.key), cur_v->key);
                                cat_copy(preview_item.kind, sizeof(preview_item.kind), cur_v->kind);
                                cat_copy(preview_item.title, sizeof(preview_item.title), known_title);
                                cat_copy(preview_item.artist, sizeof(preview_item.artist), known_artist);
                                cat_copy(preview_item.artwork_ref, sizeof(preview_item.artwork_ref), cur_v->artwork_ref);
                                cat_copy(preview_item.artwork_sha256, sizeof(preview_item.artwork_sha256), cur_v->artwork_sha256);
                                cat_copy(preview_item.artwork_handle, sizeof(preview_item.artwork_handle), cur_v->artwork_handle);
                                cat_copy(preview_item.recording_id, sizeof(preview_item.recording_id), cur_v->recording_id);
                                cat_copy(preview_item.release_id, sizeof(preview_item.release_id), cur_v->release_id);
                                emit_ext_cover_art(ui, ipc, ID_LIST_VIEWPORT, &artb, -1,
                                                   &preview_item, 512, true, 6.0f, eclip);
                            } else {
                                emit_skel_vinyl_slot(ui, ID_LIST_VIEWPORT, &artb, 6.0f, eclip);
                            }
                            float tx = artb.x + artb.width + 16.0f;
                            float tw = hb.width - (artb.width + 36.0f);
                            if (tw > 24.0f) {
                                /* Unknown metadata line -> skeleton */
                                mzt_emit_skel_bar(ui, ID_LIST_VIEWPORT, tx, hb.y + 12.0f,
                                                  mzt_skel_col_width(0, COL_KIND_ALBUM, tw), 6.0f, 1.0f, eclip);
                                /* Known title or skeleton */
                                if (known_title[0] != '\0') {
                                    gishur_box tb = {tx, hb.y + 25.0f, tw, 24.0f, gishur_attach_idx_invalid(), 0U};
                                    mzt_emit_text(ui, ID_LIST_VIEWPORT, &tb, known_title,
                                                  STYLE_HEADING, th->text_primary, false, false, eclip);
                                } else {
                                    mzt_emit_skel_bar(ui, ID_LIST_VIEWPORT, tx, hb.y + 32.0f,
                                                      mzt_skel_col_width(0, COL_KIND_TITLE, tw), 8.0f, 1.0f, eclip);
                                }
                                /* Known artist or skeleton */
                                if (known_artist[0] != '\0') {
                                    gishur_box ab = {tx, hb.y + 51.0f, tw, 18.0f, gishur_attach_idx_invalid(), 0U};
                                    mzt_emit_text(ui, ID_LIST_VIEWPORT, &ab, known_artist,
                                                  STYLE_SMALL, th->text_secondary, false, false, eclip);
                                } else {
                                    mzt_emit_skel_bar(ui, ID_LIST_VIEWPORT, tx, hb.y + 56.0f,
                                                      mzt_skel_col_width(1, COL_KIND_ARTIST, tw), 6.0f, 1.0f, eclip);
                                }
                                /* Unknown bio lines -> skeleton; action buttons omitted until valid data arrives */
                                mzt_emit_skel_bar(ui, ID_LIST_VIEWPORT, tx, hb.y + 78.0f,
                                                  fminf(tw - 16.0f, 260.0f), 6.0f, 1.0f, eclip);
                                mzt_emit_skel_bar(ui, ID_LIST_VIEWPORT, tx, hb.y + 92.0f,
                                                  fminf(tw - 16.0f, 190.0f), 6.0f, 1.0f, eclip);
                            }
                        } else {
                            mzt_emit_skel_hero(ui, ID_LIST_VIEWPORT, &hb, 104.0f, true, 1.0f, eclip);
                        }
                        mzt_col_table ctbl;
                        mzt_col_solved csolved;
                        float rel_xs[MZT_MAX_TABLE_COLS];
                        ext_solve_track_columns(ui, ipc, true, true, content_w, &ctbl, &csolved, rel_xs);
                        float rows_y0 = hb.y + hb.height + 12.0f;
                        int nskel = (int)ceilf(fmaxf(0.0f, (vp.y + vp.height) - rows_y0) / ext_row_h);
                        if (nskel < 1) nskel = 1;
                        if (nskel > 50) nskel = 50;
                        for (int k = 0; k < nskel; ++k) {
                            float ry = rows_y0 + (float)k * ext_row_h;
                            if (ry > vp.y + vp.height + 2.0f) break;
                            mzt_emit_skel_ext_table_row(ui, ID_LIST_VIEWPORT, content_x, ry, content_w, ext_row_h,
                                                        k, &ctbl, &csolved, rel_xs, 1.0f, eclip);
                            gishur_box sb = {content_x, ry, content_w, ext_row_h, gishur_attach_idx_invalid(), 0U};
                            mzt_union_clipped_box(&ui->ext_skel_tail_box, &sb, &vp);
                        }
                    } else if (loading_search) {
                        mzt_col_table ctbl;
                        mzt_col_solved csolved;
                        float rel_xs[MZT_MAX_TABLE_COLS];
                        ext_solve_track_columns(ui, ipc, true, true, content_w, &ctbl, &csolved, rel_xs);
                        int nskel = (int)ceilf(fmaxf(0.0f, vp.height - 16.0f) / ext_row_h);
                        if (nskel < 1) nskel = 1;
                        if (nskel > 50) nskel = 50;
                        for (int k = 0; k < nskel; ++k) {
                            float ry = vp.y + 8.0f + (float)k * ext_row_h;
                            if (ry > vp.y + vp.height + 2.0f) break;
                            mzt_emit_skel_ext_table_row(ui, ID_LIST_VIEWPORT, content_x, ry, content_w, ext_row_h,
                                                        k, &ctbl, &csolved, rel_xs, 1.0f, eclip);
                            gishur_box sb = {content_x, ry, content_w, ext_row_h, gishur_attach_idx_invalid(), 0U};
                            mzt_union_clipped_box(&ui->ext_skel_tail_box, &sb, &vp);
                        }
                    } else {
                        /* Uncached Extension Browse: 3 skeleton shelves with 140 px headings + real card sizing. */
                        float sy = vp.y + 10.0f;
                        for (int sh = 0; sh < 3; ++sh) {
                            if (sy >= vp.y + vp.height) break;
                            float hw = fminf(140.0f, content_w);
                            mzt_emit_skel_bar(ui, ID_LIST_VIEWPORT, content_x, sy + 9.0f, hw, 10.0f, 1.0f, eclip);
                            float cy = sy + 30.0f;
                            for (int ci = 0; ci < grid_cols; ++ci) {
                                float cx = content_x + (float)ci * (card_w + card_gap);
                                if (cx >= content_x + content_w) break;
                                gishur_box cb = {cx, cy, card_w, card_h, gishur_attach_idx_invalid(), 0U};
                                mzt_emit_skel_card(ui, ID_LIST_VIEWPORT, &cb, ext_cov, sh * 8 + ci, 1.0f, eclip);
                                mzt_union_clipped_box(&ui->ext_skel_tail_box, &cb, &vp);
                            }
                            sy += 30.0f + card_h + 22.0f;
                        }
                    }
                } else {
                    const char *emsg = NULL;
                    if (!ipc->ext_route_open && active_ext != NULL) {
                        emsg = mzt_arena_printf(ui, "Starting %s...", ext_name);
                    } else if (ipc->ext_route_open && ipc->ext_item_count == 0U) {
                        emsg = "No items returned for this view.";
                    } else if (ipc->extension_count == 0U) {
                        emsg = "No catalogue extensions configured in this profile.";
                    } else {
                        emsg = "No enabled catalogue extension available. Open Manage extensions... to enable one.";
                    }
                    mzt_emit_text(ui, ID_LIST_VIEWPORT, &vp, emsg, STYLE_BODY, th->text_muted, true, false, eclip);
                }
            } else if (live_ext) {
                bool is_browse_page = !ipc->ext_in_detail && ipc->ext_search_active_query[0] == '\0';
                /* Discover shelves and count visible sections */
                int visible_sec_count = 0;
                for (size_t si = 0U; si < ipc->ext_section_count; ++si) {
                    const mzt_ext_section *sec = &ipc->ext_sections[si];
                    if (sec->row_count <= 0) continue;
                    char skey[128];
                    mzt_ext_normalize_shelf_key(sec->title, (int)si, skey, sizeof(skey));
                    if (is_browse_page) {
                        (void)mzt_ext_disc_shelves_push(ui, skey, sec->title[0] ? sec->title : skey);
                    }
                    if (!is_browse_page || !mzt_ext_shelf_is_hidden(ui, ext_id_key, cur_dest_key, skey)) {
                        visible_sec_count++;
                    }
                }

                bool has_hero = ipc->ext_in_detail;
                bool has_bio = has_hero && ipc->ext_detail_bio[0] != '\0';
                float hero_full_h = has_hero ? (has_bio ? 168.0f : 128.0f) : 0.0f;
                bool collapsible_detail = has_hero && !ipc->ext_detail_has_shelves &&
                                          ipc->ext_section_count == 1U &&
                                          ipc->ext_sections[0].is_list &&
                                          ipc->ext_sections[0].row_count > 0;
                ui->ext_last_hero_full_h = collapsible_detail ? hero_full_h : 0.0f;

                /* Collect header-level actions */
                int hero_act_indices[32];
                int hero_act_count = 0;
                for (size_t ai = 0U; ai < ipc->ext_action_count && hero_act_count < 32; ++ai) {
                    if (ipc->ext_actions[ai].section_index < 0) {
                        hero_act_indices[hero_act_count++] = (int)ai;
                    }
                }

                bool has_playable_detail_tracks = false;
                if (has_hero) {
                    for (size_t i = 0U; i < ipc->ext_item_count; ++i) {
                        if (ipc->ext_items[i].playable && !mzt_catalogue_saved_row(ipc, i)) {
                            has_playable_detail_tracks = true;
                            break;
                        }
                    }
                }

                if (is_browse_page && ipc->ext_section_count > 0U && visible_sec_count == 0) {
                    ui->last_ext_max_scroll = 0.0;
                    ui->last_ext_real_max_scroll = 0.0;
                    ui->ext_scroll_y = 0.0;
                    gishur_box emsgb = {content_x, vp.y + vp.height * 0.5f - 36.0f, content_w, 24.0f,
                                        gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_LIST_VIEWPORT, &emsgb, "All shelves on this page are hidden.",
                                  STYLE_BODY_BOLD, th->text_primary, true, false, eclip);
                    gishur_box rbtn = {floorf(vp.x + (vp.width - 190.0f) * 0.5f), vp.y + vp.height * 0.5f,
                                       190.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
                    bool rhov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rbtn);
                    mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &rbtn, "Customize page shelves...",
                                       true, false, rhov, eclip);
                    (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_EMPTY_RESTORE_SHELVES, &rbtn, &vp, 0, 0);
                } else if (collapsible_detail) {
                    /* Collapsible Detail Hero + Sticky 8-Column CatalogueTrackTable + Unified Inline Tail */
                    const mzt_ext_section *sec = &ipc->ext_sections[0];
                    bool finite_detail = mzt_ext_is_finite_detail(ipc);
                    bool tail_allowed = !ipc->ext_cached && !ipc->ext_quiet_refresh && !ipc->ext_saved_tail;
                    bool tail_expired = tail_allowed && ipc->ext_cursor_expired;
                    bool tail_failed = tail_allowed && !tail_expired && ipc->ext_detail_load_failed && !ext_ui_loading;
                    bool tail_skel = tail_allowed && !tail_expired && !tail_failed &&
                                     (ext_ui_loading || (finite_detail && ipc->ext_has_more));
                    bool tail_manual = tail_allowed && !tail_expired && !tail_failed && !tail_skel &&
                                       ipc->ext_has_more;
                    int tail_skel_count = 0;
                    if (tail_skel) {
                        int page = 50;
                        int rem = (ipc->ext_total_count > (int)ipc->ext_item_count)
                            ? (ipc->ext_total_count - (int)ipc->ext_item_count) : page;
                        tail_skel_count = rem < 1 ? 1 : (rem > page ? page : rem);
                    }
                    float tail_btn_h = (tail_expired || tail_failed || tail_manual) ? 36.0f : 0.0f;
                    float tail_skel_h = (float)tail_skel_count * ext_row_h;
                    float table_hdr_h = 24.0f;
                    int hdr_sep_count = ext_section_header_count(ipc, sec, ui->ext_sort_col);
                    float rows_total_h = (float)(sec->row_count + hdr_sep_count) * ext_row_h + 8.0f;
                    double real_scroll_content = (double)(hero_full_h + 8.0f + table_hdr_h + rows_total_h + tail_btn_h);
                    double total_scroll_content = real_scroll_content + (double)tail_skel_h;
                    double real_max_sc = real_scroll_content - (double)vp.height;
                    if (real_max_sc < 0.0) real_max_sc = 0.0;
                    double max_sc = total_scroll_content - (double)vp.height;
                    if (max_sc < 0.0) max_sc = 0.0;
                    ui->last_ext_real_max_scroll = real_max_sc;
                    ui->last_ext_max_scroll = max_sc;
                    if (ui->ext_scroll_y < 0.0) ui->ext_scroll_y = 0.0;
                    if (ui->ext_scroll_y > max_sc) ui->ext_scroll_y = max_sc;

                    float hero_off = fminf((float)ui->ext_scroll_y, hero_full_h);
                    float vis_hero_h = fmaxf(0.0f, hero_full_h - hero_off);
                    float top_y = vp.y + 6.0f;

                    /* Clipped collapsing hero */
                    if (vis_hero_h > 1.0f) {
                        gishur_box hclip_box = {content_x, top_y, content_w, vis_hero_h, gishur_attach_idx_invalid(), 0U};
                        uint16_t hclip = mzt_push_clip(ui, &hclip_box);
                        float hy = top_y - hero_off;
                        gishur_box hb = {content_x, hy, content_w, hero_full_h - 6.0f, gishur_attach_idx_invalid(), 0U};
                        mzt_emit_fill(ui, ID_LIST_VIEWPORT, &hb, 8.0f,
                                      th->is_dark ? th->row_alt : th->surface_content, hclip);
                        mzt_emit_border(ui, ID_LIST_VIEWPORT, &hb, 8.0f, 1.0f, th->border_subtle, hclip);

                        float art_s = 104.0f;
                        gishur_box artb = {hb.x + 10.0f, hb.y + 9.0f, art_s, art_s, gishur_attach_idx_invalid(), 0U};
                        emit_ext_cover_art(ui, ipc, ID_LIST_VIEWPORT, &artb, -1,
                                           ipc->ext_has_detail_root ? &ipc->ext_detail_root : NULL,
                                           512, true, 6.0f, hclip);

                        float tx = artb.x + artb.width + 16.0f;
                        float tw = hb.width - (artb.width + 36.0f);
                        const char *kind_s = ipc->ext_has_detail_root
                            ? ext_kind_label_str(ipc->ext_detail_root.kind) : "Collection";
                        const char *cnt_s = (ipc->ext_total_count > 0)
                            ? mzt_arena_printf(ui, "%d %s", ipc->ext_total_count, ipc->ext_total_count == 1 ? "track" : "tracks")
                            : (ipc->ext_has_more
                                ? mzt_arena_printf(ui, "%zu+ tracks", ipc->ext_item_count)
                                : mzt_arena_printf(ui, "%zu %s", ipc->ext_item_count, ipc->ext_item_count == 1U ? "track" : "tracks"));
                        const char *meta_line = ipc->ext_detail_header_sub[0] != '\0'
                            ? mzt_arena_printf(ui, "%s · %s · %s", kind_s, ipc->ext_detail_header_sub, cnt_s)
                            : mzt_arena_printf(ui, "%s · %s", kind_s, cnt_s);
                        emit_ext_detail_labels(ui, ipc, tx, hb.y, tw, meta_line, hclip, &hclip_box, mouse_in_ext_vp);
                        if (has_bio) {
                            char short_bio[248];
                            copy_short_bio(short_bio, sizeof(short_bio), ipc->ext_detail_bio);
                            gishur_box biob = {tx, hb.y + 72.0f, tw, 36.0f, gishur_attach_idx_invalid(), 0U};
                            mzt_emit_text(ui, ID_LIST_VIEWPORT, &biob, short_bio, STYLE_CAPTION,
                                          th->text_muted, false, false, hclip);
                        }

                        /* Qt-HEAD Detail Hero Actions: ONE primary button + ONE overflow (...) button */
                        float ax = tx;
                        float ay = has_bio ? (hb.y + 114.0f) : (hb.y + 78.0f);
                        bool has_primary = false;
                        if (hero_act_count > 0) {
                            const mzt_ext_comp_action *first_act = &ipc->ext_actions[hero_act_indices[0]];
                            const char *plbl = first_act->label[0] ? first_act->label : "Play now";
                            float aw = mzt_measure_text_w(ui, plbl, STYLE_SMALL_BOLD) + 26.0f;
                            if (aw < 82.0f) aw = 82.0f;
                            gishur_box ab = {ax, ay, aw, 28.0f, gishur_attach_idx_invalid(), 0U};
                            bool ahov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ab);
                            mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &ab, plbl, true, false, ahov, hclip);
                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_COMP_ACTION, &ab, &hclip_box, hero_act_indices[0], 0);
                            ax += aw + 8.0f;
                            has_primary = true;
                        } else if (ipc->ext_has_detail_root &&
                                   (ipc->ext_detail_root.playable ||
                                    (mzt_ext_item_is_playable_collection(&ipc->ext_detail_root) &&
                                     (has_playable_detail_tracks || can_play_coll)))) {
                            float aw = mzt_measure_text_w(ui, "Play now", STYLE_SMALL_BOLD) + 26.0f;
                            gishur_box ab = {ax, ay, aw, 28.0f, gishur_attach_idx_invalid(), 0U};
                            bool ahov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ab);
                            mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &ab, "Play now", true, false, ahov, hclip);
                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_COMP_ACTION, &ab, &hclip_box, -2, 0);
                            ax += aw + 8.0f;
                            has_primary = true;
                        }
                        (void)has_primary;
                        gishur_box ovb = {ax, ay, 34.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
                        bool ovhov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ovb);
                        mzt_emit_fill(ui, ID_LIST_VIEWPORT, &ovb, 5.0f, ovhov ? th->btn_hover : th->btn_normal, hclip);
                        mzt_emit_border(ui, ID_LIST_VIEWPORT, &ovb, 5.0f, 1.0f, th->btn_border, hclip);
                        emit_dots_icon(ui, ID_LIST_VIEWPORT, &ovb, th->text_primary, hclip);
                        (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_DETAIL_OVERFLOW, &ovb, &hclip_box, 0, 0);
                        observed_edit_button(ui, ipc, ovb, &hclip_box, hclip, mouse_in_ext_vp);
                    }

                    /* Sticky 8-Column CatalogueTrackTable Header */
                    float hdr_y = top_y + vis_hero_h;
                    bool is_album_detail = ipc->ext_has_detail_root &&
                        (strcasecmp(ipc->ext_detail_root.kind, "release") == 0 ||
                         strcasecmp(ipc->ext_detail_root.kind, "release_group") == 0 ||
                         strcasecmp(ipc->ext_detail_root.kind, "album") == 0);
                    mzt_col_table ctbl;
                    mzt_col_solved csolved;
                    float rel_xs[MZT_MAX_TABLE_COLS];
                    ext_solve_track_columns(ui, ipc, true, !is_album_detail, content_w, &ctbl, &csolved, rel_xs);
                    emit_ext_track_table_header(ui, &vp, content_x, hdr_y, content_w, 0,
                                                &ctbl, &csolved, rel_xs, mouse_in_ext_vp, eclip);

                    /* Scrollable Track Rows Viewport (no fixed overlay footer; inline tail scrolls inside) */
                    float rows_top = hdr_y + table_hdr_h;
                    float rows_h = (vp.y + vp.height) - rows_top;
                    ui->ext_last_vp_h = vp.height - (top_y - vp.y);
                    if (rows_h > 4.0f) {
                        gishur_box rvp = {content_x, rows_top, content_w, rows_h, gishur_attach_idx_invalid(), 0U};
                        uint16_t rclip = mzt_push_clip(ui, &rvp);
                        float tbl_scroll = (float)fmax(0.0, ui->ext_scroll_y - (double)hero_full_h);
                        int vis_slot = 0;

                        if (ext_ensure_sorted_cache(ui, ipc) && ipc->ext_section_count > 0U &&
                            ui->ext_sort_cache_sec_cnt[0] == sec->row_count) {
                            const int *srows = ui->ext_sort_cache_rows + ui->ext_sort_cache_sec_off[0];
                            const int *spos = ui->ext_sort_cache_pos + ui->ext_sort_cache_sec_off[0];
                            const char *prev_hdr = "";
                            for (int m = 0; m < sec->row_count; ++m) {
                                int ridx = srows[m];
                                if (ridx < 0 || (size_t)ridx >= ipc->ext_item_count) continue;
                                const char *shdr = ui->ext_sort_col < 0 ? ipc->ext_items[ridx].section_header : "";
                                if (shdr[0] != '\0' && strcmp(shdr, prev_hdr) != 0) {
                                    float sy = rows_top + (float)vis_slot * ext_row_h - tbl_scroll;
                                    if (sy + ext_row_h >= rows_top - 2.0f && sy <= rows_top + rows_h + 2.0f) {
                                        gishur_box sbox = {content_x, sy, content_w, ext_row_h,
                                                           gishur_attach_idx_invalid(), 0U};
                                        emit_table_section_separator_text(ui, ID_LIST_VIEWPORT, &sbox, shdr, 8.0f, rclip);
                                    }
                                    prev_hdr = shdr;
                                    vis_slot++;
                                } else if (shdr[0] == '\0') {
                                    prev_hdr = "";
                                }
                                float content_row_y = hero_full_h + table_hdr_h + (float)vis_slot * ext_row_h;
                                (void)mzt_ext_vis_order_push(ui, ridx, content_row_y, ext_row_h);
                                float ry = rows_top + (float)vis_slot * ext_row_h - tbl_scroll;
                                vis_slot++;
                                if (ry + ext_row_h < rows_top - 2.0f) continue;
                                if (ry > rows_top + rows_h + 2.0f) continue;
                                emit_ext_track_table_row(ui, ipc, &rvp, content_x, ry, content_w, ext_row_h,
                                                         0, ridx, spos[m] + 1, m, &ipc->ext_items[ridx], true,
                                                         &ctbl, &csolved, rel_xs, mouse_in_ext_vp, rclip);
                            }
                        }

                        float tail_y = rows_top + (float)vis_slot * ext_row_h - tbl_scroll;
                        if (tail_skel_count > 0) {
                            for (int k = 0; k < tail_skel_count; ++k) {
                                float ry = tail_y + (float)k * ext_row_h;
                                if (ry + ext_row_h < rows_top - 2.0f) continue;
                                if (ry > rows_top + rows_h + 2.0f) break;
                                mzt_emit_skel_ext_table_row(ui, ID_LIST_VIEWPORT, content_x, ry, content_w, ext_row_h,
                                                            sec->row_count + k, &ctbl, &csolved, rel_xs, 1.0f, rclip);
                                gishur_box sb = {content_x, ry, content_w, ext_row_h, gishur_attach_idx_invalid(), 0U};
                                mzt_union_clipped_box(&ui->ext_skel_tail_box, &sb, &rvp);
                            }
                        } else if ((tail_expired || tail_failed || tail_manual) &&
                                   tail_y + 36.0f >= rows_top - 2.0f && tail_y <= rows_top + rows_h + 2.0f) {
                            if (tail_expired) {
                                emit_ext_inline_tail_action(ui, content_x, tail_y, content_w, &rvp,
                                                            "This list expired.", "Refresh",
                                                            mouse_in_ext_vp, !ipc->ext_loading, rclip);
                            } else if (tail_failed) {
                                emit_ext_inline_tail_action(ui, content_x, tail_y, content_w, &rvp,
                                                            "Could not load more tracks.", "Retry",
                                                            mouse_in_ext_vp, !ipc->ext_loading, rclip);
                            } else {
                                emit_ext_inline_tail_action(ui, content_x, tail_y, content_w, &rvp,
                                                            NULL, mzt_ext_page_label(ipc, NULL),
                                                            mouse_in_ext_vp, !ipc->ext_loading, rclip);
                            }
                        }
                    }

                    emit_overlay_scrollbar(ui, &ui->ext_sb, &vp, ui->ext_scroll_y,
                                           ui->last_ext_max_scroll, (double)vp.height, ID_SCROLLBAR_THUMB);
                } else {
                    /* General Browse / Search / Multi-Shelf Artist Detail Canvas */
                    bool multi_section = (visible_sec_count > 1) || (has_hero && ipc->ext_detail_has_shelves);

                    /* Pass 1: Measure exact total content height */
                    float total_h = 8.0f;
                    if (has_hero) {
                        total_h += hero_full_h + 6.0f;
                    } else if (hero_act_count > 0) {
                        total_h += 36.0f;
                    }

                    for (size_t si = 0U; si < ipc->ext_section_count; ++si) {
                        const mzt_ext_section *sec = &ipc->ext_sections[si];
                        if (sec->row_count <= 0) continue;
                        char skey[128];
                        mzt_ext_normalize_shelf_key(sec->title, (int)si, skey, sizeof(skey));
                        if (is_browse_page && mzt_ext_shelf_is_hidden(ui, ext_id_key, cur_dest_key, skey)) continue;
                        total_h += 30.0f;
                        if (!mzt_ext_sec_is_collapsed(ui, (int)si)) {
                            if (sec->is_list) {
                                int hdr_sep_count = ext_section_header_count(ipc, sec, ui->ext_sort_col);
                                total_h += 26.0f + (float)(sec->row_count + hdr_sep_count) * ext_row_h + 6.0f;
                            } else if (multi_section) {
                                /* Single-row horizontal carousel */
                                total_h += card_h + 22.0f;
                            } else {
                                int nrows = (sec->row_count + grid_cols - 1) / grid_cols;
                                total_h += (float)nrows * (card_h + 10.0f) + 6.0f;
                            }
                            if (sec->has_more) total_h += 34.0f;
                        }
                        total_h += 8.0f;
                    }
                    bool finite_detail = mzt_ext_is_finite_detail(ipc);
                    bool last_sec_is_list = false;
                    int last_list_sec_rows = 0;
                    for (size_t si = 0U; si < ipc->ext_section_count; ++si) {
                        const mzt_ext_section *sec = &ipc->ext_sections[si];
                        if (sec->row_count <= 0) continue;
                        char skey[128];
                        mzt_ext_normalize_shelf_key(sec->title, (int)si, skey, sizeof(skey));
                        if (is_browse_page && mzt_ext_shelf_is_hidden(ui, ext_id_key, cur_dest_key, skey)) continue;
                        last_sec_is_list = sec->is_list && !mzt_ext_sec_is_collapsed(ui, (int)si);
                        last_list_sec_rows = sec->row_count;
                    }
                    bool page_tail_allowed = !ipc->ext_cached && !ipc->ext_quiet_refresh && !ipc->ext_saved_tail;
                    bool page_tail_expired = page_tail_allowed && ipc->ext_cursor_expired;
                    bool page_tail_failed = page_tail_allowed && !page_tail_expired &&
                                            ipc->ext_detail_load_failed && !ext_ui_loading;
                    bool page_tail_skel = page_tail_allowed && !page_tail_expired && !page_tail_failed &&
                                          last_sec_is_list &&
                                          (ext_ui_loading || (finite_detail && ipc->ext_has_more));
                    bool page_tail_manual = page_tail_allowed && !page_tail_expired && !page_tail_failed &&
                                            !page_tail_skel && ipc->ext_has_more;
                    int page_tail_skel_count = 0;
                    if (page_tail_skel) {
                        int page = 50;
                        int rem = (ipc->ext_total_count > (int)ipc->ext_item_count)
                            ? (ipc->ext_total_count - (int)ipc->ext_item_count) : page;
                        page_tail_skel_count = rem < 1 ? 1 : (rem > page ? page : rem);
                    }
                    float real_total_h = total_h + ((page_tail_expired || page_tail_failed || page_tail_manual) ? 44.0f : 0.0f) + 12.0f;
                    float full_total_h = real_total_h + (float)page_tail_skel_count * ext_row_h;

                    double real_max_sc = (double)real_total_h - (double)vp.height;
                    if (real_max_sc < 0.0) real_max_sc = 0.0;
                    double max_sc = (double)full_total_h - (double)vp.height;
                    if (max_sc < 0.0) max_sc = 0.0;
                    ui->last_ext_real_max_scroll = real_max_sc;
                    ui->last_ext_max_scroll = max_sc;
                    if (ui->ext_scroll_y < 0.0) ui->ext_scroll_y = 0.0;
                    if (ui->ext_scroll_y > max_sc) ui->ext_scroll_y = max_sc;

                    /* Pass 2: Emit visible scrolled elements */
                    float cy = vp.y + 8.0f - (float)ui->ext_scroll_y;
                    float vis_top = vp.y - 4.0f;
                    float vis_bot = vp.y + vp.height + 4.0f;

                    if (has_hero) {
                        if (cy + hero_full_h >= vis_top && cy <= vis_bot) {
                            gishur_box hb = {content_x, cy, content_w, hero_full_h - 6.0f, gishur_attach_idx_invalid(), 0U};
                            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &hb, 8.0f,
                                          th->is_dark ? th->row_alt : th->surface_content, eclip);
                            mzt_emit_border(ui, ID_LIST_VIEWPORT, &hb, 8.0f, 1.0f, th->border_subtle, eclip);

                            float art_s = 104.0f;
                            gishur_box artb = {hb.x + 10.0f, hb.y + 9.0f, art_s, art_s, gishur_attach_idx_invalid(), 0U};
                            emit_ext_cover_art(ui, ipc, ID_LIST_VIEWPORT, &artb, -1,
                                               ipc->ext_has_detail_root ? &ipc->ext_detail_root : NULL,
                                               512, true, 6.0f, eclip);

                            float tx = artb.x + artb.width + 16.0f;
                            float tw = hb.width - (artb.width + 36.0f);
                            const char *kind_s = ipc->ext_has_detail_root
                                ? ext_kind_label_str(ipc->ext_detail_root.kind) : "Item";
                            const char *meta_line = ipc->ext_detail_header_sub[0] != '\0'
                                ? mzt_arena_printf(ui, "%s · %s", kind_s, ipc->ext_detail_header_sub)
                                : kind_s;
                            emit_ext_detail_labels(ui, ipc, tx, hb.y, tw, meta_line, eclip, &vp, mouse_in_ext_vp);
                            if (has_bio) {
                                char short_bio[248];
                                copy_short_bio(short_bio, sizeof(short_bio), ipc->ext_detail_bio);
                                gishur_box biob = {tx, hb.y + 72.0f, tw, 36.0f, gishur_attach_idx_invalid(), 0U};
                                mzt_emit_text(ui, ID_LIST_VIEWPORT, &biob, short_bio, STYLE_CAPTION,
                                              th->text_muted, false, false, eclip);
                            }

                            /* Primary button + Overflow (...) button */
                            float ax = tx;
                            float ay = has_bio ? (hb.y + 114.0f) : (hb.y + 78.0f);
                            if (hero_act_count > 0) {
                                const mzt_ext_comp_action *first_act = &ipc->ext_actions[hero_act_indices[0]];
                                const char *plbl = first_act->label[0] ? first_act->label : "Play now";
                                float aw = mzt_measure_text_w(ui, plbl, STYLE_SMALL_BOLD) + 26.0f;
                                if (aw < 82.0f) aw = 82.0f;
                                gishur_box ab = {ax, ay, aw, 28.0f, gishur_attach_idx_invalid(), 0U};
                                bool ahov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ab);
                                mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &ab, plbl, true, false, ahov, eclip);
                                (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_COMP_ACTION, &ab, &vp, hero_act_indices[0], 0);
                                ax += aw + 8.0f;
                            } else if (ipc->ext_has_detail_root &&
                                       (ipc->ext_detail_root.playable ||
                                        (mzt_ext_item_is_playable_collection(&ipc->ext_detail_root) &&
                                         (has_playable_detail_tracks || can_play_coll)))) {
                                float aw = mzt_measure_text_w(ui, "Play now", STYLE_SMALL_BOLD) + 26.0f;
                                gishur_box ab = {ax, ay, aw, 28.0f, gishur_attach_idx_invalid(), 0U};
                                bool ahov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ab);
                                mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &ab, "Play now", true, false, ahov, eclip);
                                (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_COMP_ACTION, &ab, &vp, -2, 0);
                                ax += aw + 8.0f;
                            }
                            gishur_box ovb = {ax, ay, 34.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
                            bool ovhov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ovb);
                            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &ovb, 5.0f, ovhov ? th->btn_hover : th->btn_normal, eclip);
                            mzt_emit_border(ui, ID_LIST_VIEWPORT, &ovb, 5.0f, 1.0f, th->btn_border, eclip);
                            emit_dots_icon(ui, ID_LIST_VIEWPORT, &ovb, th->text_primary, eclip);
                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_DETAIL_OVERFLOW, &ovb, &vp, 0, 0);
                            observed_edit_button(ui, ipc, ovb, &vp, eclip, mouse_in_ext_vp);
                        }
                        cy += hero_full_h + 6.0f;
                    } else if (hero_act_count > 0) {
                        if (cy + 30.0f >= vis_top && cy <= vis_bot) {
                            float ax = content_x;
                            for (int bi = 0; bi < hero_act_count; ++bi) {
                                const mzt_ext_comp_action *act = &ipc->ext_actions[hero_act_indices[bi]];
                                float aw = mzt_measure_text_w(ui, act->label, STYLE_SMALL_BOLD) + 20.0f;
                                if (aw < 60.0f) aw = 60.0f;
                                if (ax + aw > content_x + content_w) break;
                                gishur_box ab = {ax, cy, aw, 26.0f, gishur_attach_idx_invalid(), 0U};
                                bool ahov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ab);
                                mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &ab, act->label, bi == 0, false, ahov, eclip);
                                (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_COMP_ACTION, &ab, &vp, hero_act_indices[bi], 0);
                                ax += aw + 6.0f;
                            }
                        }
                        cy += 36.0f;
                    }

                    bool is_liked_page = (!ipc->ext_in_detail && strcasecmp(cur_dest_key, "liked") == 0);
                    for (size_t si = 0U; si < ipc->ext_section_count; ++si) {
                        const mzt_ext_section *sec = &ipc->ext_sections[si];
                        if (sec->row_count <= 0) continue;
                        char skey[128];
                        mzt_ext_normalize_shelf_key(sec->title, (int)si, skey, sizeof(skey));
                        if (is_browse_page && mzt_ext_shelf_is_hidden(ui, ext_id_key, cur_dest_key, skey)) continue;

                        bool collapsed = mzt_ext_sec_is_collapsed(ui, (int)si);

                        /* Section header */
                        if (cy + 28.0f >= vis_top && cy <= vis_bot) {
                            gishur_box shb = {content_x, cy, content_w, 26.0f, gishur_attach_idx_invalid(), 0U};
                            bool shov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &shb);
                            if (shov) mzt_emit_fill(ui, ID_LIST_VIEWPORT, &shb, 4.0f, th->row_hover, eclip);
                            mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT,
                                                collapsed ? MZT_IMG_TRI_RIGHT : MZT_IMG_TRI_DOWN,
                                                shb.x + 2.0f, shb.y + 8.0f, 10.0f, 10.0f, 0.0f, th->text_primary, eclip);
                            const char *stitle = sec->title[0] ? sec->title : "Section";
                            float stw = mzt_measure_text_w(ui, stitle, STYLE_SMALL_BOLD);
                            gishur_box lb = {shb.x + 18.0f, shb.y, fminf(stw + 8.0f, content_w - 80.0f), shb.height,
                                             gishur_attach_idx_invalid(), 0U};
                            mzt_emit_text(ui, ID_LIST_VIEWPORT, &lb, stitle, STYLE_SMALL_BOLD,
                                          th->text_primary, false, false, eclip);
                            gishur_box cntb = {lb.x + lb.width + 4.0f, shb.y, 48.0f, shb.height,
                                               gishur_attach_idx_invalid(), 0U};
                            mzt_emit_text(ui, ID_LIST_VIEWPORT, &cntb,
                                          mzt_arena_printf(ui, "%d", sec->row_count),
                                          STYLE_CAPTION, th->text_muted, false, false, eclip);
                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_SEC_HDR, &shb, &vp, (int)si, 0);

                            float rax = shb.x + shb.width;
                            for (size_t ai = 0U; ai < ipc->ext_action_count; ++ai) {
                                const mzt_ext_comp_action *act = &ipc->ext_actions[ai];
                                if (act->section_index != (int)si) continue;
                                float aw = mzt_measure_text_w(ui, act->label, STYLE_CAPTION) + 18.0f;
                                if (aw < 52.0f) aw = 52.0f;
                                rax -= aw;
                                if (rax <= cntb.x + 48.0f) break;
                                gishur_box ab = {rax, shb.y + 2.0f, aw, 22.0f, gishur_attach_idx_invalid(), 0U};
                                bool ahov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ab);
                                mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &ab, act->label, false, false, ahov, eclip);
                                (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_COMP_ACTION, &ab, &vp, (int)ai, 0);
                                rax -= 6.0f;
                            }
                        }
                        cy += 30.0f;

                        if (!collapsed) {
                            if (sec->is_list) {
                                /* 8-Column Responsive Sortable CatalogueTrackTable */
                                mzt_col_table ctbl;
                                mzt_col_solved csolved;
                                float rel_xs[MZT_MAX_TABLE_COLS];
                                bool show_pos = ipc->ext_in_detail || is_liked_page;
                                ext_solve_track_columns(ui, ipc, show_pos, true, content_w, &ctbl, &csolved, rel_xs);

                                if (cy + 24.0f >= vis_top && cy <= vis_bot) {
                                    emit_ext_track_table_header(ui, &vp, content_x, cy, content_w, (int)si,
                                                                &ctbl, &csolved, rel_xs, mouse_in_ext_vp, eclip);
                                }
                                cy += 26.0f;

                                int vis_slot = 0;
                                if (ext_ensure_sorted_cache(ui, ipc) && si < ipc->ext_section_count &&
                                    ui->ext_sort_cache_sec_cnt[si] == sec->row_count) {
                                    const int *srows = ui->ext_sort_cache_rows + ui->ext_sort_cache_sec_off[si];
                                    const int *spos = ui->ext_sort_cache_pos + ui->ext_sort_cache_sec_off[si];
                                    const char *prev_hdr = "";
                                    for (int m = 0; m < sec->row_count; ++m) {
                                        int ridx = srows[m];
                                        if (ridx < 0 || (size_t)ridx >= ipc->ext_item_count) continue;
                                        const char *shdr = ui->ext_sort_col < 0 ? ipc->ext_items[ridx].section_header : "";
                                        if (shdr[0] != '\0' && strcmp(shdr, prev_hdr) != 0) {
                                            float sy = cy + (float)vis_slot * ext_row_h;
                                            if (sy + ext_row_h >= vis_top && sy <= vis_bot) {
                                                gishur_box sbox = {content_x, sy, content_w, ext_row_h,
                                                                   gishur_attach_idx_invalid(), 0U};
                                                emit_table_section_separator_text(ui, ID_LIST_VIEWPORT, &sbox, shdr, 8.0f, eclip);
                                            }
                                            prev_hdr = shdr;
                                            vis_slot++;
                                        } else if (shdr[0] == '\0') {
                                            prev_hdr = "";
                                        }
                                        float ry = cy + (float)vis_slot * ext_row_h;
                                        vis_slot++;
                                        float content_y = (ry - vp.y) + (float)ui->ext_scroll_y;
                                        (void)mzt_ext_vis_order_push(ui, ridx, content_y, ext_row_h);
                                        if (ry + ext_row_h < vis_top || ry > vis_bot) continue;
                                        emit_ext_track_table_row(ui, ipc, &vp, content_x, ry, content_w, ext_row_h,
                                                                 (int)si, ridx, spos[m] + 1, m, &ipc->ext_items[ridx],
                                                                 ipc->ext_in_detail, &ctbl, &csolved, rel_xs,
                                                                 mouse_in_ext_vp, eclip);
                                    }
                                }
                                cy += (float)(vis_slot > 0 ? vis_slot : sec->row_count) * ext_row_h + 6.0f;
                            } else if (multi_section) {
                                /* Horizontal Single-Row Scrollable Carousel (Qt ExtensionCatalogueView.cpp:2993-3006) */
                                float total_w = (float)sec->row_count * (card_w + card_gap) - card_gap;
                                const float end_pad = 44.0f;
                                double max_sx = (total_w > content_w)
                                    ? ((double)(total_w + end_pad) - (double)content_w) : 0.0;
                                double car_sx = mzt_ext_sec_get_scroll_x(ui, (int)si);
                                mzt_ext_sec_set_scroll_x(ui, (int)si, car_sx, max_sx);
                                if ((int)si < ui->ext_sec_scroll_cap) {
                                    ui->ext_sec_scroll[si].viewport = content_w;
                                    ui->ext_sec_scroll[si].card_width = card_w;
                                    ui->ext_sec_scroll[si].pitch = card_w + card_gap;
                                }
                                car_sx = mzt_ext_sec_get_scroll_x(ui, (int)si);

                                gishur_box car_box = {content_x, cy, content_w, card_h + 18.0f,
                                                      gishur_attach_idx_invalid(), 0U};
                                float content_y = (cy - vp.y) + (float)ui->ext_scroll_y;
                                for (int k = 0; k < sec->row_count; ++k) {
                                    int ridx = sec->row_indices[k];
                                    if (ridx >= 0 && (size_t)ridx < ipc->ext_item_count) {
                                        (void)mzt_ext_vis_order_push(ui, ridx, content_y, card_h);
                                    }
                                }

                                if (cy + card_h + 18.0f >= vis_top && cy <= vis_bot) {
                                    gishur_box cclip_rect = {
                                        car_box.x > vp.x ? car_box.x : vp.x,
                                        car_box.y > vp.y ? car_box.y : vp.y,
                                        0.0f, 0.0f, gishur_attach_idx_invalid(), 0U
                                    };
                                    float cx1 = (car_box.x + car_box.width) < (vp.x + vp.width)
                                        ? (car_box.x + car_box.width) : (vp.x + vp.width);
                                    float cy1 = (car_box.y + car_box.height) < (vp.y + vp.height)
                                        ? (car_box.y + car_box.height) : (vp.y + vp.height);
                                    cclip_rect.width = cx1 - cclip_rect.x;
                                    cclip_rect.height = cy1 - cclip_rect.y;

                                    if (cclip_rect.width > 2.0f && cclip_rect.height > 2.0f) {
                                        (void)mzt_ext_carousels_push(ui, (int)si, &cclip_rect);
                                        uint16_t car_clip = mzt_push_clip(ui, &cclip_rect);
                                        bool car_hov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cclip_rect);
                                        for (int k = 0; k < sec->row_count; ++k) {
                                            float cx = content_x - (float)car_sx + (float)k * (card_w + card_gap);
                                            if (cx + card_w < content_x - 4.0f) continue;
                                            if (cx > content_x + content_w + 4.0f) break;
                                            int ridx = sec->row_indices[k];
                                            if (ridx < 0 || (size_t)ridx >= ipc->ext_item_count) continue;
                                            const mzt_ext_item *it = &ipc->ext_items[ridx];
                                            gishur_box cb = {cx, cy, card_w, card_h, gishur_attach_idx_invalid(), 0U};
                                            bool sel = mzt_ext_sel_contains(ui, ridx);
                                            bool hov = car_hov && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
                                            if (sel) {
                                                mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 6.0f, th->album_card_selected, car_clip);
                                                mzt_emit_border(ui, ID_LIST_VIEWPORT, &cb, 6.0f, 1.25f, th->accent, car_clip);
                                            } else if (hov) {
                                                mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 6.0f, th->row_hover, car_clip);
                                            }
                                            float cs = cb.width - 12.0f;
                                            if (cs < 60.0f) cs = 60.0f;
                                            gishur_box cov = {cb.x + 6.0f, cb.y + 6.0f, cs, cs, gishur_attach_idx_invalid(), 0U};
                                            float csx = (ui->scale_x > 0.0f) ? ui->scale_x : 1.0f;
                                            float csy = (ui->scale_y > 0.0f) ? ui->scale_y : 1.0f;
                                            int card_phys = (int)ceilf(fmaxf(cov.width * csx, cov.height * csy));
                                            int card_req = mzt_artwork_canonical_tier(card_phys, false);
                                            if (card_req < 128) card_req = 128;
                                            emit_ext_cover_art(ui, ipc, ID_LIST_VIEWPORT, &cov, ridx, it,
                                                               card_req, ipc->ext_in_detail, 4.0f, car_clip);
                                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CARD, &cb, &cclip_rect, ridx, (int)si);

                                            bool card_playable = it->playable ||
                                                (can_play_coll && mzt_ext_item_is_playable_collection(it));
                                            if (card_playable && !mzt_catalogue_saved_row(ipc, (size_t)ridx)) {
                                                gishur_box pbtn = {cov.x + cov.width - 48.0f, cov.y + cov.height - 48.0f,
                                                                   44.0f, 44.0f, gishur_attach_idx_invalid(), 0U};
                                                if (sel || hov) {
                                                    mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT, MZT_IMG_PLAY_OVERLAY,
                                                                        pbtn.x, pbtn.y, pbtn.width, pbtn.height,
                                                                        0.0f, MZT_RGBA(255, 255, 255, 255), car_clip);
                                                    (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CARD_PLAY, &pbtn, &cclip_rect, ridx, (int)si);
                                                }
                                            }

                                            emit_ext_card_caption(ui, &cb, &cov, ridx, car_clip,
                                                                  it, it->title, mzt_catalogue_saved_row(ipc, (size_t)ridx) ?
                                                                  "Saved" : it->artist[0] ? it->artist : ext_kind_label_str(it->kind));
                                        }

                                        /* Unified hover-expanding horizontal overlay scrollbar & hover < > buttons */
                                        if (max_sx > 1.0) {
                                            mzt_overlay_scrollbar *csb = mzt_ext_sec_get_sb(ui, (int)si);
                                            if (csb != NULL) {
                                                mzt_emit_overlay_scrollbar_h_ex(
                                                    ui, csb, &car_box, car_sx, max_sx, (double)content_w,
                                                    ID_LIST_VIEWPORT, car_clip,
                                                    !mzt_has_any_overlay(ui) && mouse_in_ext_vp);
                                            }

                                            if (car_hov && car_sx > 1.0) {
                                                gishur_box lbtn = {content_x + 4.0f, floorf(cy + card_h * 0.35f) - 4.0f,
                                                                   36.0f, 36.0f, gishur_attach_idx_invalid(), 0U};
                                                bool lhov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &lbtn);
                                                mzt_emit_fill(ui, ID_LIST_VIEWPORT, &lbtn, 18.0f,
                                                              lhov ? th->accent : th->popup_bg, car_clip);
                                                mzt_emit_border(ui, ID_LIST_VIEWPORT, &lbtn, 18.0f, 1.0f, th->border_subtle, car_clip);
                                                mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT, MZT_IMG_CHEVRON_LEFT,
                                                                    floorf(lbtn.x + (lbtn.width - 12.0f) * 0.5f),
                                                                    floorf(lbtn.y + (lbtn.height - 12.0f) * 0.5f),
                                                                    12.0f, 12.0f, 0.0f,
                                                                    lhov ? th->text_on_accent : th->text_primary, car_clip);
                                                (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CAROUSEL_PREV, &lbtn, &cclip_rect, (int)si, 0);
                                            }
                                            if (car_hov && car_sx < max_sx - 1.0) {
                                                gishur_box rbtn = {content_x + content_w - 40.0f, floorf(cy + card_h * 0.35f) - 4.0f,
                                                                   36.0f, 36.0f, gishur_attach_idx_invalid(), 0U};
                                                bool rhov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rbtn);
                                                mzt_emit_fill(ui, ID_LIST_VIEWPORT, &rbtn, 18.0f,
                                                              rhov ? th->accent : th->popup_bg, car_clip);
                                                mzt_emit_border(ui, ID_LIST_VIEWPORT, &rbtn, 18.0f, 1.0f, th->border_subtle, car_clip);
                                                mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT, MZT_IMG_CHEVRON_RIGHT,
                                                                    floorf(rbtn.x + (rbtn.width - 12.0f) * 0.5f),
                                                                    floorf(rbtn.y + (rbtn.height - 12.0f) * 0.5f),
                                                                    12.0f, 12.0f, 0.0f,
                                                                    rhov ? th->text_on_accent : th->text_primary, car_clip);
                                                (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CAROUSEL_NEXT, &rbtn, &cclip_rect, (int)si, 0);
                                            }
                                        }
                                    }
                                }
                                cy += card_h + 22.0f;
                            } else {
                                /* Single-Section Wrapped Card Grid */
                                int nrows = (sec->row_count + grid_cols - 1) / grid_cols;
                                float row_pitch = card_h + 10.0f;
                                for (int gr = 0; gr < nrows; ++gr) {
                                    float ry = cy + (float)gr * row_pitch;
                                    float content_y = (ry - vp.y) + (float)ui->ext_scroll_y;
                                    bool row_vis = (ry + card_h >= vis_top && ry <= vis_bot);
                                    for (int gc = 0; gc < grid_cols; ++gc) {
                                        int k = gr * grid_cols + gc;
                                        if (k >= sec->row_count) break;
                                        int ridx = sec->row_indices[k];
                                        if (ridx < 0 || (size_t)ridx >= ipc->ext_item_count) continue;
                                        (void)mzt_ext_vis_order_push(ui, ridx, content_y, card_h);
                                        if (!row_vis) continue;
                                        const mzt_ext_item *it = &ipc->ext_items[ridx];
                                        float cx = content_x + (float)gc * (card_w + card_gap);
                                        gishur_box cb = {cx, ry, card_w, card_h, gishur_attach_idx_invalid(), 0U};
                                        bool sel = mzt_ext_sel_contains(ui, ridx);
                                        bool hov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
                                        if (sel) {
                                            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 6.0f, th->album_card_selected, eclip);
                                            mzt_emit_border(ui, ID_LIST_VIEWPORT, &cb, 6.0f, 1.25f, th->accent, eclip);
                                        } else if (hov) {
                                            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 6.0f, th->row_hover, eclip);
                                        }
                                        float cs = cb.width - 12.0f;
                                        if (cs < 60.0f) cs = 60.0f;
                                        gishur_box cov = {cb.x + 6.0f, cb.y + 6.0f, cs, cs, gishur_attach_idx_invalid(), 0U};
                                        float csx = (ui->scale_x > 0.0f) ? ui->scale_x : 1.0f;
                                        float csy = (ui->scale_y > 0.0f) ? ui->scale_y : 1.0f;
                                        int card_phys = (int)ceilf(fmaxf(cov.width * csx, cov.height * csy));
                                        int card_req = mzt_artwork_canonical_tier(card_phys, false);
                                        if (card_req < 128) card_req = 128;
                                        emit_ext_cover_art(ui, ipc, ID_LIST_VIEWPORT, &cov, ridx, it,
                                                           card_req, ipc->ext_in_detail, 4.0f, eclip);
                                        (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CARD, &cb, &vp, ridx, (int)si);

                                        bool card_playable = it->playable ||
                                            (can_play_coll && mzt_ext_item_is_playable_collection(it));
                                        if (card_playable && !mzt_catalogue_saved_row(ipc, (size_t)ridx)) {
                                            gishur_box pbtn = {cov.x + cov.width - 48.0f, cov.y + cov.height - 48.0f,
                                                               44.0f, 44.0f, gishur_attach_idx_invalid(), 0U};
                                            if (sel || hov) {
                                                mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT, MZT_IMG_PLAY_OVERLAY,
                                                                    pbtn.x, pbtn.y, pbtn.width, pbtn.height,
                                                                    0.0f, MZT_RGBA(255, 255, 255, 255), eclip);
                                                (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CARD_PLAY, &pbtn, &vp, ridx, (int)si);
                                            }
                                        }

                                        emit_ext_card_caption(ui, &cb, &cov, ridx, eclip,
                                                              it, it->title, mzt_catalogue_saved_row(ipc, (size_t)ridx) ?
                                                                  "Saved" : it->artist[0] ? it->artist : ext_kind_label_str(it->kind));
                                    }
                                }
                                cy += (float)nrows * row_pitch + 6.0f;
                            }
                            if (sec->has_more) {
                                if (cy + 28.0f >= vis_top && cy <= vis_bot) {
                                    gishur_box lmb = {content_x, cy, 128.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                                    bool hov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &lmb);
                                    mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &lmb, mzt_ext_page_label(ipc, sec),
                                                       false, false, hov, eclip);
                                    if (!ipc->ext_loading)
                                        (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_SEC_LOAD_MORE, &lmb, &vp, (int)si, 0);
                                }
                                cy += 34.0f;
                            }
                        }
                        cy += 8.0f;
                    }

                    /* Unified inline page tail */
                    if (page_tail_skel_count > 0) {
                        mzt_col_table ctbl;
                        mzt_col_solved csolved;
                        float rel_xs[MZT_MAX_TABLE_COLS];
                        bool show_pos = ipc->ext_in_detail || is_liked_page;
                        ext_solve_track_columns(ui, ipc, show_pos, true, content_w, &ctbl, &csolved, rel_xs);
                        for (int k = 0; k < page_tail_skel_count; ++k) {
                            float ry = cy + (float)k * ext_row_h;
                            if (ry + ext_row_h < vis_top) continue;
                            if (ry > vis_bot) break;
                            mzt_emit_skel_ext_table_row(ui, ID_LIST_VIEWPORT, content_x, ry, content_w, ext_row_h,
                                                        last_list_sec_rows + k, &ctbl, &csolved, rel_xs, 1.0f, eclip);
                            gishur_box sb = {content_x, ry, content_w, ext_row_h, gishur_attach_idx_invalid(), 0U};
                            mzt_union_clipped_box(&ui->ext_skel_tail_box, &sb, &vp);
                        }
                    } else if ((page_tail_expired || page_tail_failed || page_tail_manual) &&
                               cy + 36.0f >= vis_top && cy <= vis_bot) {
                        if (page_tail_expired) {
                            emit_ext_inline_tail_action(ui, content_x, cy, content_w, &vp,
                                                        "This list expired.", "Refresh",
                                                        mouse_in_ext_vp, !ipc->ext_loading, eclip);
                        } else if (page_tail_failed) {
                            emit_ext_inline_tail_action(ui, content_x, cy, content_w, &vp,
                                                        "Could not load more tracks.", "Retry",
                                                        mouse_in_ext_vp, !ipc->ext_loading, eclip);
                        } else {
                            emit_ext_inline_tail_action(ui, content_x, cy, content_w, &vp,
                                                        NULL, mzt_ext_page_label(ipc, NULL),
                                                        mouse_in_ext_vp, !ipc->ext_loading, eclip);
                        }
                    }

                    emit_overlay_scrollbar(ui, &ui->ext_sb, &vp, ui->ext_scroll_y,
                                           ui->last_ext_max_scroll, (double)vp.height, ID_SCROLLBAR_THUMB);
                }
                mzt_ext_cache_layout(ui, ipc);
            } else {
                /* Demo / offline preview: multi-section horizontal carousels + 8-col CatalogueTrackTable */
                static const char *const sec_titles[3] = {"Listen again", "Song mixes", "Recaps"};
                static const int sec_counts[3] = {6, 6, 5};
                ui->ext_last_hero_full_h = 0.0f;
                int vis_demo_secs = 0;
                for (int s = 0; s < 3; ++s) {
                    char skey[128];
                    mzt_ext_normalize_shelf_key(sec_titles[s], s, skey, sizeof(skey));
                    (void)mzt_ext_disc_shelves_push(ui, skey, sec_titles[s]);
                    if (!mzt_ext_shelf_is_hidden(ui, "demo", cur_dest_key, skey)) vis_demo_secs++;
                }

                if (vis_demo_secs == 0) {
                    ui->last_ext_max_scroll = 0.0;
                    ui->last_ext_real_max_scroll = 0.0;
                    ui->ext_scroll_y = 0.0;
                    gishur_box emsgb = {content_x, vp.y + vp.height * 0.5f - 36.0f, content_w, 24.0f,
                                        gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, ID_LIST_VIEWPORT, &emsgb, "All shelves on this page are hidden.",
                                  STYLE_BODY_BOLD, th->text_primary, true, false, eclip);
                    gishur_box rbtn = {floorf(vp.x + (vp.width - 190.0f) * 0.5f), vp.y + vp.height * 0.5f,
                                       190.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
                    bool rhov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rbtn);
                    mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &rbtn, "Customize page shelves...",
                                       true, false, rhov, eclip);
                    (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_EMPTY_RESTORE_SHELVES, &rbtn, &vp, 0, 0);
                } else {
                    bool multi_demo = (vis_demo_secs > 1);
                    float total_h = 8.0f;
                    for (int s = 0; s < 3; ++s) {
                        char skey[128];
                        mzt_ext_normalize_shelf_key(sec_titles[s], s, skey, sizeof(skey));
                        if (mzt_ext_shelf_is_hidden(ui, "demo", cur_dest_key, skey)) continue;
                        total_h += 30.0f;
                        if (!mzt_ext_sec_is_collapsed(ui, s)) {
                            if (s == 1) {
                                total_h += 26.0f + (float)sec_counts[s] * ext_row_h + 6.0f;
                            } else if (multi_demo) {
                                total_h += card_h + 22.0f;
                            } else {
                                int nrows = (sec_counts[s] + grid_cols - 1) / grid_cols;
                                total_h += (float)nrows * (card_h + 10.0f) + 6.0f;
                            }
                        }
                        total_h += 8.0f;
                    }
                    double max_sc = (double)total_h - (double)vp.height;
                    if (max_sc < 0.0) max_sc = 0.0;
                    ui->last_ext_real_max_scroll = max_sc;
                    ui->last_ext_max_scroll = max_sc;
                    if (ui->ext_scroll_y < 0.0) ui->ext_scroll_y = 0.0;
                    if (ui->ext_scroll_y > max_sc) ui->ext_scroll_y = max_sc;

                    float cy = vp.y + 8.0f - (float)ui->ext_scroll_y;
                    float vis_top = vp.y - 4.0f;
                    float vis_bot = vp.y + vp.height + 4.0f;

                    for (int s = 0; s < 3; ++s) {
                        char skey[128];
                        mzt_ext_normalize_shelf_key(sec_titles[s], s, skey, sizeof(skey));
                        if (mzt_ext_shelf_is_hidden(ui, "demo", cur_dest_key, skey)) continue;
                        bool collapsed = mzt_ext_sec_is_collapsed(ui, s);
                        if (cy + 28.0f >= vis_top && cy <= vis_bot) {
                            gishur_box shb = {content_x, cy, content_w, 26.0f, gishur_attach_idx_invalid(), 0U};
                            mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT,
                                                collapsed ? MZT_IMG_TRI_RIGHT : MZT_IMG_TRI_DOWN,
                                                shb.x + 2.0f, shb.y + 8.0f, 10.0f, 10.0f, 0.0f, th->text_primary, eclip);
                            gishur_box lb = {shb.x + 18.0f, shb.y, 180.0f, shb.height, gishur_attach_idx_invalid(), 0U};
                            mzt_emit_text(ui, ID_LIST_VIEWPORT, &lb, sec_titles[s], STYLE_SMALL_BOLD,
                                          th->text_primary, false, false, eclip);
                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_SEC_HDR, &shb, &vp, s, 0);
                        }
                        cy += 30.0f;
                        if (!collapsed) {
                            if (s == 1) {
                                mzt_col_table ctbl;
                                mzt_col_solved csolved;
                                float rel_xs[MZT_MAX_TABLE_COLS];
                                ext_solve_track_columns(ui, NULL, true, true, content_w, &ctbl, &csolved, rel_xs);
                                if (cy + 24.0f >= vis_top && cy <= vis_bot) {
                                    emit_ext_track_table_header(ui, &vp, content_x, cy, content_w, s,
                                                                &ctbl, &csolved, rel_xs, mouse_in_ext_vp, eclip);
                                }
                                cy += 26.0f;
                                for (int m = 0; m < sec_counts[s] && m < ui->catalog.track_count; ++m) {
                                    int ridx = 100 + m;
                                    float ry = cy + (float)m * ext_row_h;
                                    float content_y = (ry - vp.y) + (float)ui->ext_scroll_y;
                                    (void)mzt_ext_vis_order_push(ui, ridx, content_y, ext_row_h);
                                    if (ry + ext_row_h < vis_top || ry > vis_bot) continue;
                                    const mzt_cat_track *tr = &ui->catalog.tracks[m];
                                    mzt_ext_item dit;
                                    memset(&dit, 0, sizeof(dit));
                                    cat_copy(dit.kind, sizeof(dit.kind), "recording");
                                    cat_copy(dit.title, sizeof(dit.title), tr->title);
                                    cat_copy(dit.artist, sizeof(dit.artist), tr->artist);
                                    cat_copy(dit.album, sizeof(dit.album), tr->album);
                                    cat_copy(dit.released, sizeof(dit.released), tr->release_date[0] ? tr->release_date : tr->year);
                                    dit.duration_sec = tr->duration_sec;
                                    dit.track_number = m + 1;
                                    dit.rating = tr->rating;
                                    dit.playable = true;
                                    dit.deliverable = true;
                                    emit_ext_track_table_row(ui, NULL, &vp, content_x, ry, content_w, ext_row_h,
                                                             s, ridx, m + 1, m, &dit, false,
                                                             &ctbl, &csolved, rel_xs, mouse_in_ext_vp, eclip);
                                }
                                cy += (float)sec_counts[s] * ext_row_h + 6.0f;
                            } else if (multi_demo) {
                                float total_w = (float)sec_counts[s] * (card_w + card_gap) - card_gap;
                                const float end_pad = 44.0f;
                                double max_sx = (total_w > content_w)
                                    ? ((double)(total_w + end_pad) - (double)content_w) : 0.0;
                                double car_sx = mzt_ext_sec_get_scroll_x(ui, s);
                                mzt_ext_sec_set_scroll_x(ui, s, car_sx, max_sx);
                                car_sx = mzt_ext_sec_get_scroll_x(ui, s);

                                gishur_box car_box = {content_x, cy, content_w, card_h + 18.0f,
                                                      gishur_attach_idx_invalid(), 0U};
                                float content_y = (cy - vp.y) + (float)ui->ext_scroll_y;
                                for (int k = 0; k < sec_counts[s]; ++k) {
                                    (void)mzt_ext_vis_order_push(ui, s * 100 + k, content_y, card_h);
                                }
                                if (cy + card_h + 18.0f >= vis_top && cy <= vis_bot) {
                                    (void)mzt_ext_carousels_push(ui, s, &car_box);
                                    uint16_t car_clip = mzt_push_clip(ui, &car_box);
                                    bool car_hov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &car_box);
                                    for (int k = 0; k < sec_counts[s]; ++k) {
                                        float cx = content_x - (float)car_sx + (float)k * (card_w + card_gap);
                                        if (cx + card_w < content_x - 4.0f || cx > content_x + content_w + 4.0f) continue;
                                        int ridx = s * 100 + k;
                                        const char *ctitle = (s == 0) ? EXT_CAROUSEL_LISTEN[k].title : EXT_CAROUSEL_RECAPS[k].title;
                                        const char *csub = (s == 0) ? EXT_CAROUSEL_LISTEN[k].sub : EXT_CAROUSEL_RECAPS[k].sub;
                                        gishur_box cb = {cx, cy, card_w, card_h, gishur_attach_idx_invalid(), 0U};
                                        bool sel = mzt_ext_sel_contains(ui, ridx);
                                        bool hov = car_hov && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
                                        if (sel) {
                                            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 6.0f, th->album_card_selected, car_clip);
                                            mzt_emit_border(ui, ID_LIST_VIEWPORT, &cb, 6.0f, 1.25f, th->accent, car_clip);
                                        } else if (hov) {
                                            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 6.0f, th->row_hover, car_clip);
                                        }
                                        float cs = cb.width - 12.0f;
                                        if (cs < 60.0f) cs = 60.0f;
                                        gishur_box cov = {cb.x + 6.0f, cb.y + 6.0f, cs, cs, gishur_attach_idx_invalid(), 0U};
                                        emit_cover_art(ui, ID_LIST_VIEWPORT, &cov, "", ctitle, 4.0f, false, car_clip, NULL, NULL, NULL);
                                        (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CARD, &cb, &car_box, ridx, s);
                                        gishur_box pbtn = {cov.x + cov.width - 48.0f, cov.y + cov.height - 48.0f,
                                                           44.0f, 44.0f, gishur_attach_idx_invalid(), 0U};
                                        if (sel || hov) {
                                            mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT, MZT_IMG_PLAY_OVERLAY,
                                                                pbtn.x, pbtn.y, pbtn.width, pbtn.height,
                                                                0.0f, MZT_RGBA(255, 255, 255, 255), car_clip);
                                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CARD_PLAY, &pbtn, &car_box, ridx, s);
                                        }
                                        emit_ext_card_caption(ui, &cb, &cov, ridx, car_clip,
                                                              NULL, ctitle, csub);
                                    }
                                    if (max_sx > 1.0) {
                                        mzt_overlay_scrollbar *csb = mzt_ext_sec_get_sb(ui, s);
                                        if (csb != NULL) {
                                            mzt_emit_overlay_scrollbar_h_ex(
                                                ui, csb, &car_box, car_sx, max_sx, (double)content_w,
                                                ID_LIST_VIEWPORT, car_clip,
                                                !mzt_has_any_overlay(ui) && mouse_in_ext_vp);
                                        }
                                        if (car_hov && car_sx > 1.0) {
                                            gishur_box lbtn = {content_x + 4.0f, floorf(cy + card_h * 0.35f) - 4.0f,
                                                               36.0f, 36.0f, gishur_attach_idx_invalid(), 0U};
                                            bool lhov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &lbtn);
                                            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &lbtn, 18.0f,
                                                          lhov ? th->accent : th->popup_bg, car_clip);
                                            mzt_emit_border(ui, ID_LIST_VIEWPORT, &lbtn, 18.0f, 1.0f, th->border_subtle, car_clip);
                                            mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT, MZT_IMG_CHEVRON_LEFT,
                                                                floorf(lbtn.x + (lbtn.width - 12.0f) * 0.5f),
                                                                floorf(lbtn.y + (lbtn.height - 12.0f) * 0.5f),
                                                                12.0f, 12.0f, 0.0f,
                                                                lhov ? th->text_on_accent : th->text_primary, car_clip);
                                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CAROUSEL_PREV, &lbtn, &car_box, s, 0);
                                        }
                                        if (car_hov && car_sx < max_sx - 1.0) {
                                            gishur_box rbtn = {content_x + content_w - 40.0f, floorf(cy + card_h * 0.35f) - 4.0f,
                                                               36.0f, 36.0f, gishur_attach_idx_invalid(), 0U};
                                            bool rhov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rbtn);
                                            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &rbtn, 18.0f,
                                                          rhov ? th->accent : th->popup_bg, car_clip);
                                            mzt_emit_border(ui, ID_LIST_VIEWPORT, &rbtn, 18.0f, 1.0f, th->border_subtle, car_clip);
                                            mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT, MZT_IMG_CHEVRON_RIGHT,
                                                                floorf(rbtn.x + (rbtn.width - 12.0f) * 0.5f),
                                                                floorf(rbtn.y + (rbtn.height - 12.0f) * 0.5f),
                                                                12.0f, 12.0f, 0.0f,
                                                                rhov ? th->text_on_accent : th->text_primary, car_clip);
                                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CAROUSEL_NEXT, &rbtn, &car_box, s, 0);
                                        }
                                    }
                                }
                                cy += card_h + 22.0f;
                            } else {
                                int nrows = (sec_counts[s] + grid_cols - 1) / grid_cols;
                                float row_pitch = card_h + 10.0f;
                                for (int gr = 0; gr < nrows; ++gr) {
                                    float ry = cy + (float)gr * row_pitch;
                                    if (ry + card_h < vis_top || ry > vis_bot) continue;
                                    for (int gc = 0; gc < grid_cols; ++gc) {
                                        int k = gr * grid_cols + gc;
                                        if (k >= sec_counts[s]) break;
                                        int ridx = s * 100 + k;
                                        const char *ctitle = (s == 0) ? EXT_CAROUSEL_LISTEN[k].title : EXT_CAROUSEL_RECAPS[k].title;
                                        const char *csub = (s == 0) ? EXT_CAROUSEL_LISTEN[k].sub : EXT_CAROUSEL_RECAPS[k].sub;
                                        gishur_box cb = {content_x + (float)gc * (card_w + card_gap), ry, card_w, card_h,
                                                         gishur_attach_idx_invalid(), 0U};
                                        bool sel = mzt_ext_sel_contains(ui, ridx);
                                        bool hov = mouse_in_ext_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
                                        if (sel) mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 6.0f, th->album_card_selected, eclip);
                                        else if (hov) mzt_emit_fill(ui, ID_LIST_VIEWPORT, &cb, 6.0f, th->row_hover, eclip);
                                        float cs = cb.width - 12.0f;
                                        if (cs < 60.0f) cs = 60.0f;
                                        gishur_box cov = {cb.x + 6.0f, cb.y + 6.0f, cs, cs, gishur_attach_idx_invalid(), 0U};
                                        emit_cover_art(ui, ID_LIST_VIEWPORT, &cov, "", ctitle, 4.0f, false, eclip, NULL, NULL, NULL);
                                        (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CARD, &cb, &vp, ridx, s);
                                        if (sel || hov) {
                                            gishur_box pbtn = {cov.x + cov.width - 48.0f, cov.y + cov.height - 48.0f,
                                                               44.0f, 44.0f, gishur_attach_idx_invalid(), 0U};
                                            mzt_emit_image_xywh(ui, ID_LIST_VIEWPORT, MZT_IMG_PLAY_OVERLAY,
                                                                pbtn.x, pbtn.y, pbtn.width, pbtn.height,
                                                                0.0f, MZT_RGBA(255, 255, 255, 255), eclip);
                                            (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_CARD_PLAY, &pbtn, &vp, ridx, s);
                                        }
                                        emit_ext_card_caption(ui, &cb, &cov, ridx, eclip,
                                                              NULL, ctitle, csub);
                                    }
                                }
                                cy += (float)nrows * row_pitch + 6.0f;
                            }
                        }
                        cy += 8.0f;
                    }
                    emit_overlay_scrollbar(ui, &ui->ext_sb, &vp, ui->ext_scroll_y,
                                           ui->last_ext_max_scroll, (double)vp.height, ID_SCROLLBAR_THUMB);
                }
            }
        }
    } else if (ui->view == MZT_VIEW_DIAGNOSTICS) {
        if (mzt_find_box_ui(ui, &gf, ID_VIEW_TOOLBAR, &b)) {
            mzt_emit_fill(ui, ID_VIEW_TOOLBAR, &b, 0.0f, th->chrome_elev, 0U);
            mzt_emit_fill_xywh(ui, ID_VIEW_TOOLBAR, b.x, b.y + b.height - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
        }
        if (mzt_find_box_ui(ui, &gf, ID_TOOLBAR_SUMMARY, &b)) {
            mzt_emit_text(ui, ID_TOOLBAR_SUMMARY, &b,
                          mzt_arena_printf(ui, "Runtime Diagnostics · %d connected clients", ipc->diag_connected_clients),
                          STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
        }
        if (mzt_find_box_ui(ui, &gf, ID_BTN_ACTION_AUX, &b)) {
            mzt_emit_kv_button(ui, ID_BTN_ACTION_AUX, &b, "Refresh", false, false,
                               allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        const mzt_render_timings *tm = renderer != NULL ? mzt_renderer_timings(renderer) : NULL;
        double ff = (tm != NULL) ? ((tm->first_frame_ms > 0.0 ? tm->first_frame_ms : mzt_now_ms()) - tm->exec_start_ms) : 0.0;
        const struct { const char *label, *val, *sub; uint32_t accent; } cards[4] = {
            {"CONNECTED CLIENTS", mzt_arena_printf(ui, "%d", ipc->diag_connected_clients),
             mzt_arena_printf(ui, "%d sub · %d slow", ipc->diag_subscribed_clients, ipc->diag_slow_clients), th->ok_green},
            {"EFFECT WATERMARK", mzt_arena_printf(ui, "%llu", (unsigned long long)ipc->effect_watermark),
             mzt_arena_printf(ui, "ack:%llu · drop:%llu", (unsigned long long)ipc->acked_watermark, (unsigned long long)ipc->diag_dropped_deltas), th->accent},
            {"QUEUE REVISION", mzt_arena_printf(ui, "%llu", (unsigned long long)ipc->queue_revision),
             mzt_arena_printf(ui, "%d tracks · rebase:%llu", ipc->queue_total, (unsigned long long)ipc->diag_rebase_transitions), th->text_primary},
            {"RENDER STARTUP", mzt_arena_printf(ui, "%.1f ms", ff),
             mzt_arena_printf(ui, "draw %.2f ms · %llu fr", tm != NULL ? tm->last_draw_ms : 0.0,
                              tm != NULL ? (unsigned long long)tm->frames_presented : 0ULL), th->accent},
        };
        for (int i = 0; i < 4; ++i) {
            if (mzt_find_box_ui(ui, &gf, (uint64_t)(ID_DIAG_CARD_0 + i), &b)) {
                mzt_emit_fill(ui, (uint32_t)(ID_DIAG_CARD_0 + i), &b, 6.0f, th->surface_content, 0U);
                mzt_emit_border(ui, (uint32_t)(ID_DIAG_CARD_0 + i), &b, 6.0f, 1.0f, th->border_subtle, 0U);
            }
            uint64_t cb = (uint64_t)ID_DIAG_CARD_CHILD_BASE + (uint64_t)i * UINT64_C(3);
            if (mzt_find_box_ui(ui, &gf, cb + 0ULL, &b)) mzt_emit_text(ui, (uint32_t)(cb + 0ULL), &b, cards[i].label, STYLE_CAPTION, th->text_secondary, false, false, 0U);
            if (mzt_find_box_ui(ui, &gf, cb + 1ULL, &b)) mzt_emit_text(ui, (uint32_t)(cb + 1ULL), &b, cards[i].val, STYLE_METRIC_VAL, cards[i].accent, false, false, 0U);
            if (mzt_find_box_ui(ui, &gf, cb + 2ULL, &b)) mzt_emit_text(ui, (uint32_t)(cb + 2ULL), &b, cards[i].sub, STYLE_CAPTION, th->text_muted, false, false, 0U);
        }
        if (mzt_find_box_ui(ui, &gf, ID_DIAG_RUNTIME, &b)) {
            mzt_emit_fill(ui, ID_DIAG_RUNTIME, &b, 0.0f, th->status_bg, 0U);
            mzt_emit_fill_xywh(ui, ID_DIAG_RUNTIME, b.x, b.y, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
            mzt_emit_fill_xywh(ui, ID_DIAG_RUNTIME, b.x, b.y + b.height - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
        }
        const char *rt_lines[4] = {
            mzt_arena_printf(ui, "Socket: %s", ipc->socket_path[0] ? ipc->socket_path : "(standalone preview)"),
            mzt_arena_printf(ui, "Generation: %s  |  Output: %s / %s",
                             ipc->store_generation[0] ? ipc->store_generation : "none",
                             ipc->output_route[0] ? ipc->output_route : "-",
                             ipc->output_transport[0] ? ipc->output_transport : "-"),
            mzt_arena_printf(ui, "Renderer: %s  |  Preset: %s (%s)",
                             renderer != NULL ? mzt_renderer_device_desc(renderer) : "CPU",
                             mzt_preset_label(cfg->preset), mzt_theme_label(cfg->theme)),
            mzt_arena_printf(ui, "Last Event: %s", ipc->last_event[0] ? ipc->last_event : "(idle)"),
        };
        for (int i = 0; i < 4; ++i) {
            if (mzt_find_box_ui(ui, &gf, (uint64_t)(ID_DIAG_RT_LINE0 + i), &b)) {
                mzt_emit_text(ui, (uint32_t)(ID_DIAG_RT_LINE0 + i), &b, rt_lines[i], STYLE_MONO,
                              i == 0 ? th->text_primary : th->text_secondary, false, false, 0U);
            }
        }
        static const char *const dh_labels[6] = {"Client ID", "Actor", "Tier", "Sub", "Ack Rev", "Peak Outbound"};
        if (mzt_find_box_ui(ui, &gf, ID_TABLE_HEADER, &b)) mzt_emit_fill(ui, ID_TABLE_HEADER, &b, 0.0f, th->table_header_bg, 0U);
        for (int c = 0; c < 6; ++c) {
            if (mzt_find_box_ui(ui, &gf, (uint64_t)(ID_TH_BASE + c), &b)) {
                mzt_emit_text(ui, (uint32_t)(ID_TH_BASE + c), &b, dh_labels[c], STYLE_CAPTION, th->text_secondary, false, c >= 4, 0U);
            }
        }
        uint16_t dclip = 0U;
        if (mzt_find_box_ui(ui, &gf, ID_LIST_VIEWPORT, &b)) {
            mzt_emit_fill(ui, ID_LIST_VIEWPORT, &b, 0.0f, th->surface_content, 0U);
            dclip = mzt_push_clip(ui, &b);
        }
        size_t dc_cnt = ipc->diag_client_count;
        if (dc_cnt > 1000U) dc_cnt = 1000U;
        for (size_t i = 0U; i < dc_cnt; ++i) {
            const mzt_diag_client *ci = &ipc->diag_clients[i];
            uint64_t rid = (uint64_t)ID_ROW_BASE + (uint64_t)i * 16ULL;
            if (mzt_find_box_ui(ui, &gf, rid, &b)) {
                mzt_emit_fill(ui, (uint32_t)rid, &b, 0.0f, (i % 2U == 1U) ? th->row_alt : th->surface_content, dclip);
            }
            const char *vals[6] = {
                ci->client_id, ci->actor_id[0] ? ci->actor_id : "-", ci->tier,
                ci->subscribed ? "yes" : "no",
                mzt_arena_printf(ui, "%llu", (unsigned long long)ci->ack_revision),
                mzt_arena_printf(ui, "%llu B", (unsigned long long)ci->peak_outbound_bytes),
            };
            for (int c = 0; c < 6; ++c) {
                if (mzt_find_box_ui(ui, &gf, rid + UINT64_C(1) + (uint64_t)c, &b)) {
                    mzt_emit_text(ui, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), &b, vals[c], STYLE_MONO,
                                  c == 0 ? th->text_primary : th->text_secondary, false, c >= 4, dclip);
                }
            }
        }
    }

    /* 4b-common. Emit standard table (Queue, Library TrackTable, Playlists, Files) */
    bool has_std_table = (ui->view == MZT_VIEW_QUEUE) ||
                         (ui->view == MZT_VIEW_LIBRARY && !ui->library_music_explorer) ||
                         (ui->view == MZT_VIEW_PLAYLISTS) ||
                         (ui->view == MZT_VIEW_FILES);
    if (has_std_table) {
        if (ui->view == MZT_VIEW_LIBRARY && mzt_find_box_ui(ui, &gf, ID_TABLE_PANE, &b)) {
            ui->last_track_pane_box = b;
        }

        if (saved_view) {
            if (mzt_find_box_ui(ui, &gf, ID_TOOLBAR_SUMMARY, &b))
                mzt_emit_text(ui, ID_TOOLBAR_SUMMARY, &b, ui->observed.summary,
                              STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
            for (uint32_t action = ID_OBS_PLAY; action <= ID_OBS_RECOVER; ++action) {
                const char *label = mzt_observed_label(ui, ipc, action);
                if (label && mzt_find_box_ui(ui, &gf, action, &b))
                    mzt_emit_kv_button(ui, action, &b, label, action == ID_OBS_PLAY, false,
                                       allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
            }
        }
        if ((ui->view == MZT_VIEW_FILES || ui->view == MZT_VIEW_QUEUE ||
             (ui->view == MZT_VIEW_PLAYLISTS && !saved_view && mzt_has_writable_playlist_extension(ipc))) &&
            mzt_find_box_ui(ui, &gf, ID_VIEW_TOOLBAR, &b)) {
            mzt_emit_fill(ui, ID_VIEW_TOOLBAR, &b, 0.0f, th->window_base, 0U);
            mzt_emit_fill_xywh(ui, ID_VIEW_TOOLBAR, b.x, b.y + b.height - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
            if (ui->view == MZT_VIEW_PLAYLISTS) {
                if (mzt_find_box_ui(ui, &gf, ID_TOOLBAR_SUMMARY, &b)) {
                    const char *pl_name = (!ui->selected_is_snapshot && ui->selected_playlist >= 0 &&
                        (size_t)ui->selected_playlist < ipc->playlist_count &&
                        ipc->playlists[ui->selected_playlist].name[0] != '\0')
                        ? ipc->playlists[ui->selected_playlist].name : "Playlists";
                    mzt_emit_text(ui, ID_TOOLBAR_SUMMARY, &b, pl_name,
                                  STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
                }
                if (mzt_find_box_ui(ui, &gf, ID_PL_REMOTE_REVIEW, &b)) {
                    mzt_emit_kv_button(ui, ID_PL_REMOTE_REVIEW, &b, "Review upstream...", false, false,
                                       allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
                }
                if (mzt_find_box_ui(ui, &gf, ID_PL_REMOTE_CREATE, &b)) {
                    mzt_emit_kv_button(ui, ID_PL_REMOTE_CREATE, &b, "New service playlist...", false, false,
                                       allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
                }
            } else if (ui->view == MZT_VIEW_FILES) {
                if (files_ipc != NULL) mzt_files_build_toolbar(ui, files_ipc, &b, allow_hover);
            } else if (ui->view == MZT_VIEW_QUEUE) {
                if (mzt_find_box_ui(ui, &gf, ID_TOOLBAR_SUMMARY, &b)) {
                    const char *name = ipc->queue_source_name[0] != '\0' ? ipc->queue_source_name : "Playlist";
                    const char *qsum = mzt_arena_printf(ui, "%s: Live Mirror active", name);
                    if (ipc->queue_observed_id[0]) {
                        qsum = mzt_arena_printf(ui, "%s: local playlist draft", name);
                    } else if (ipc->diff_added_count > 0 || ipc->diff_removed_count > 0 || ipc->diff_moved_count > 0) {
                        qsum = mzt_arena_printf(ui, "%s: +%d -%d%s", name, ipc->diff_added_count, ipc->diff_removed_count,
                            ipc->diff_moved_count > 0 ? mzt_arena_printf(ui, " ↕%d", ipc->diff_moved_count) : "");
                    } else if (ipc->diff_ephemeral_count > 0) {
                        qsum = mzt_arena_printf(ui, "%s: in sync (%d temporary detour%s)", name,
                            ipc->diff_ephemeral_count, ipc->diff_ephemeral_count == 1 ? "" : "s");
                    } else if (!ipc->diff_loaded || ipc->diff_loading) {
                        qsum = mzt_arena_printf(ui, "%s: checking for differences...", name);
                    }
                    mzt_emit_text(ui, ID_TOOLBAR_SUMMARY, &b, qsum, STYLE_SMALL, th->text_secondary, false, false, 0U);
                }
                if (mzt_find_box_ui(ui, &gf, ID_BTN_QUEUE_DIFF, &b)) {
                    mzt_emit_kv_button(ui, ID_BTN_QUEUE_DIFF, &b, "Review Diff...", false, false,
                                       allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
                }
                if (mzt_find_box_ui(ui, &gf, ID_CHK_LIVE_MIRROR, &b)) {
                    mzt_emit_adwaita_checkbox_row(ui, ID_CHK_LIVE_MIRROR, &b, "Live Mirror", ui->queue_live_mirror,
                                                  allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
                }
            }
        }

        /* Extension Radio tuner title, checkable chips and dismiss action. */
        if (ui->view == MZT_VIEW_QUEUE && ipc->radio_tuner_active && !ipc->radio_tuner_dismissed &&
            mzt_find_box_ui(ui, &gf, ID_QUEUE_RADIO_TUNER, &b)) {
            ui->last_tuner_bar_box = b;
            mzt_emit_fill(ui, ID_QUEUE_RADIO_TUNER, &b, 0.0f, th->window_base, 0U);
            mzt_emit_fill_xywh(ui, ID_QUEUE_RADIO_TUNER, b.x, b.y + b.height - 1.0f, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
            const char *ttitle = ipc->radio_tuner_title[0]
                ? mzt_arena_printf(ui, "%s:", ipc->radio_tuner_title) : "Radio:";
            float tw = mzt_measure_text_w(ui, ttitle, STYLE_SMALL_BOLD) + 8.0f;
            float tx = b.x + 10.0f;
            gishur_box tlb = {tx, b.y, tw, b.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_QUEUE_RADIO_TUNER, &tlb, ttitle, STYLE_SMALL_BOLD, th->text_primary, false, false, 0U);
            tx += tw + 6.0f;

            float right_lim = b.x + b.width - 34.0f;
            if (ipc->radio_tuner_chip_count > (size_t)ui->tuner_chip_box_cap) {
                int ncap = (int)ipc->radio_tuner_chip_count < 8 ? 8 : (int)ipc->radio_tuner_chip_count * 2;
                gishur_box *nb = (gishur_box *)realloc(ui->tuner_chip_boxes, (size_t)ncap * sizeof(*nb));
                if (nb != NULL) { ui->tuner_chip_boxes = nb; ui->tuner_chip_box_cap = ncap; }
            }
            ui->tuner_chip_box_count = 0;
            for (size_t ci = 0U; ci < ipc->radio_tuner_chip_count && (int)ci < ui->tuner_chip_box_cap; ++ci) {
                const mzt_radio_tuner_chip *ch = &ipc->radio_tuner_chips[ci];
                float cw = mzt_measure_text_w(ui, ch->label, STYLE_CAPTION) + 18.0f;
                if (tx + cw > right_lim) break;
                gishur_box cb = {tx, b.y + 5.0f, cw, 22.0f, gishur_attach_idx_invalid(), 0U};
                ui->tuner_chip_boxes[ui->tuner_chip_box_count++] = cb;
                bool hov = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb);
                mzt_emit_fill(ui, ID_QUEUE_RADIO_TUNER, &cb, 11.0f,
                              ch->active ? th->accent : (hov ? th->btn_hover : th->btn_normal), 0U);
                mzt_emit_border(ui, ID_QUEUE_RADIO_TUNER, &cb, 11.0f, 1.0f,
                                ch->active ? th->accent : th->btn_border, 0U);
                mzt_emit_text(ui, ID_QUEUE_RADIO_TUNER, &cb, ch->label, STYLE_CAPTION,
                              ch->active ? th->text_on_accent : th->text_primary, true, false, 0U);
                tx += cw + 6.0f;
            }
            gishur_box cb_x = {b.x + b.width - 28.0f, b.y + 5.0f, 22.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
            ui->last_tuner_close_box = cb_x;
            if (allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb_x)) {
                mzt_emit_fill(ui, ID_QUEUE_RADIO_TUNER, &cb_x, 4.0f, th->btn_hover, 0U);
            }
            mzt_emit_image_xywh(ui, ID_QUEUE_RADIO_TUNER, MZT_IMG_CLOSE_X,
                                cb_x.x + 5.0f, cb_x.y + 5.0f, 12.0f, 12.0f, 0.0f, th->text_secondary, 0U);
        }

        /* Table Header (22 px, clickable sort indicators on TrackTable, column handle + drag highlights) */
        gishur_box hdr_box_saved = {0};
        bool has_hdr_box = mzt_find_box_ui(ui, &gf, ID_TABLE_HEADER, &hdr_box_saved);
        if (has_hdr_box) {
            mzt_emit_fill(ui, ID_TABLE_HEADER, &hdr_box_saved, 0.0f, th->table_header_bg, 0U);
            mzt_emit_fill_xywh(ui, ID_TABLE_HEADER, hdr_box_saved.x,
                               hdr_box_saved.y + hdr_box_saved.height - 1.0f,
                               hdr_box_saved.width, 1.0f, 0.0f, th->hairline_dark, 0U);
        }
        for (int c = 0; c < ui->active_col_count; ++c) {
            if (!mzt_find_box_ui(ui, &gf, (uint64_t)(ID_TH_BASE + c), &b)) continue;
            ui->last_col_x[c] = b.x;
            ui->last_col_w[c] = b.width;
            bool dragging_col = !ui->drag_col_reorder_is_ext && (ui->drag_col_reorder_vis == c && ui->drag_col_reorder_active);
            bool sorted_col = (ui->view == MZT_VIEW_LIBRARY &&
                               ui->track_sort_col >= 0 &&
                               ui->active_cols[c].col_kind == ui->track_sort_col);
            if (dragging_col) {
                mzt_emit_fill(ui, (uint32_t)(ID_TH_BASE + c), &b, 3.0f, th->tab_active_bg, 0U);
                mzt_emit_border(ui, (uint32_t)(ID_TH_BASE + c), &b, 3.0f, 1.0f, th->accent, 0U);
            }
            uint32_t hdr_fg = (dragging_col || sorted_col) ? th->accent : th->text_secondary;
            uint32_t hdr_st = sorted_col ? STYLE_SMALL_BOLD : STYLE_CAPTION_BOLD;
            gishur_box htb = b;
            /* The columns button stands at the end of the header. */
            if (ui->view == MZT_VIEW_LIBRARY && has_hdr_box)
                htb.width = fminf(htb.width, fmaxf(1.0f, hdr_box_saved.x + hdr_box_saved.width - 26.0f - htb.x));
            if (sorted_col && ui->active_cols[c].right_align && htb.width > 20.0f) {
                htb.width -= 14.0f;
            }
            mzt_emit_text(ui, (uint32_t)(ID_TH_BASE + c), &htb, ui->active_cols[c].label,
                          hdr_st, hdr_fg,
                          ui->active_cols[c].col_kind == COL_KIND_ART,
                          ui->active_cols[c].right_align, 0U);
            if (sorted_col && b.width > 16.0f) {
                float lw = mzt_measure_text_w(ui, ui->active_cols[c].label, hdr_st);
                float ix = ui->active_cols[c].right_align
                    ? (b.x + htb.width + 3.0f)
                    : fminf(b.x + lw + 5.0f, b.x + htb.width - 11.0f);
                mzt_emit_image_xywh(ui, (uint32_t)(ID_TH_BASE + c),
                                    ui->track_sort_desc ? MZT_IMG_CHEVRON_DOWN : MZT_IMG_CHEVRON_UP,
                                    ix, floorf(b.y + (b.height - 10.0f) * 0.5f),
                                    10.0f, 10.0f, 0.0f, hdr_fg, 0U);
            }
            if (c + 1 < ui->active_col_count) {
                bool h_act = !ui->drag_col_is_ext &&
                             (ui->drag_col_handle == c || (allow_hover && ui->hover_col_handle == c));
                mzt_emit_fill_xywh(ui, (uint32_t)(ID_TH_BASE + c),
                                   b.x + b.width + (h_act ? 2.0f : 3.0f), b.y + 2.0f,
                                   h_act ? 2.0f : 1.0f, b.height - 4.0f, 0.0f,
                                   h_act ? th->accent : th->hairline_dark, 0U);
            }
        }

        uint16_t list_clip = 0U;
        gishur_box table_vp = {0};
        bool has_table_vp = false;
        if (mzt_find_box_ui(ui, &gf, ID_LIST_ROW_AREA, &b)) {
            mzt_emit_fill(ui, ID_LIST_ROW_AREA, &b, 0.0f, th->surface_content, 0U);
        }
        if (mzt_find_box_ui(ui, &gf, ID_LIST_VIEWPORT, &table_vp)) {
            /* Strictly clip track rows below the table header bottom edge so partially scrolled rows never bleed upward. */
            if (has_hdr_box) {
                float min_y = hdr_box_saved.y + hdr_box_saved.height;
                if (table_vp.y < min_y) {
                    float dy = min_y - table_vp.y;
                    table_vp.y = min_y;
                    table_vp.height = table_vp.height > dy ? (table_vp.height - dy) : 0.0f;
                }
            }
            list_clip = mzt_push_clip(ui, &table_vp);
            has_table_vp = true;
            if (vis_count == 0U) {
                bool local_loading = false;
                uint64_t local_key = 0ULL;
                const char *empty_msg = "No tracks in this view.";
                if (ui->link_notice != NULL) {
                    empty_msg = "Not connected to the player.";
                } else if (ui->view == MZT_VIEW_LIBRARY && live_v2) {
                    if (ipc->last_error[0] != '\0') empty_msg = ipc->last_error;
                    else if (!ipc->lib_tracks_loaded || ipc->lib_tracks_loading) {
                        local_loading = true;
                        local_key = UINT64_C(0x4C000001) ^ ipc->lib_revision;
                        empty_msg = "Loading library...";
                    }
                } else if (saved_view) {
                    empty_msg = saved_record ? "No tracks in this saved version." :
                        ipc->workflows[MZT_WORKFLOW_OBS_READ].pending ? "Loading saved tracks..." :
                        "Saved tracks are unavailable. Reload to try again.";
                } else if (ui->view == MZT_VIEW_PLAYLISTS && live_playlists &&
                           ui->selected_is_snapshot && !ipc->snapshot_tracks_loaded) {
                    local_loading = true;
                    local_key = UINT64_C(0x50000001);
                    empty_msg = "Loading saved queue...";
                } else if (ui->view == MZT_VIEW_PLAYLISTS && live_playlists &&
                           (pl_table_loading || pl_table_load_failed)) {
                    empty_msg = "";
                } else if (ui->view == MZT_VIEW_FILES && live_v2 &&
                           ipc->read_failures[MZT_READ_SCOPE_FILES].failed_request == 0ULL &&
                           (ipc->files_read == MZT_READ_LOADING ||
                            (ipc->files_read == MZT_READ_IDLE && !ipc->files_loaded))) {
                    local_loading = true;
                    local_key = UINT64_C(0x46000001) ^ ipc->files_request_generation;
                    empty_msg = "";
                } else if (ui->view == MZT_VIEW_FILES) {
                    if (ui->files_restore_pending || (live_v2 && !ipc->files_loaded)) empty_msg = "";
                    else empty_msg = ui->files_x.filter[0] ? "No names match the filter." : "This folder is empty.";
                }
                if (local_loading) {
                    float lfade = mzt_skel_local_fade(ui, local_key);
                    if (lfade > 0.0f) {
                        ui->list_local_loading_skel = true;
                        int nskel = (int)ceilf(table_vp.height / (float)row_h);
                        if (nskel < 1) nskel = 1;
                        if (nskel > 50) nskel = 50;
                        for (int k = 0; k < nskel; ++k) {
                            float ry = table_vp.y + (float)k * (float)row_h;
                            if (ry > table_vp.y + table_vp.height + 2.0f) break;
                            gishur_box rb = {table_vp.x, ry, table_vp.width, (float)row_h,
                                             gishur_attach_idx_invalid(), 0U};
                            uint32_t rbg = ((k & 1) != 0) ? th->row_alt : th->surface_content;
                            if (rbg != th->surface_content) {
                                mzt_emit_fill(ui, ID_LIST_VIEWPORT, &rb, 0.0f, rbg, list_clip);
                            }
                            for (int c = 0; c < ui->active_col_count; ++c) {
                                int ck = ui->active_cols[c].col_kind;
                                if (ck == COL_KIND_RATING) continue;
                                float cx = ui->last_col_x[c];
                                float cw = ui->last_col_w[c];
                                if (ck == COL_KIND_ART) {
                                    float s = fminf(cw, (float)row_h);
                                    if (s >= 8.0f) {
                                        gishur_box ab = {
                                            floorf(cx + (cw - s) * 0.5f),
                                            floorf(ry + ((float)row_h - s) * 0.5f),
                                            s, s, gishur_attach_idx_invalid(), 0U
                                        };
                                        emit_skel_vinyl_slot(ui, ID_LIST_VIEWPORT, &ab, 2.0f, list_clip);
                                    }
                                    continue;
                                }
                                if (ck == COL_KIND_TITLE &&
                                    (ui->view == MZT_VIEW_LIBRARY || ui->view == MZT_VIEW_QUEUE || ui->view == MZT_VIEW_PLAYLISTS) &&
                                    (cfg->tracks_art_mode == MZT_ART_INLINE || cfg->tracks_art_mode == MZT_ART_BOTH)) {
                                    float thumb_sz = (float)row_h - 2.0f;
                                    if (thumb_sz < 14.0f) thumb_sz = 14.0f;
                                    if (thumb_sz > 42.0f) thumb_sz = 42.0f;
                                    gishur_box art_cell = {cx, floorf(ry + ((float)row_h - thumb_sz) * 0.5f),
                                                           thumb_sz, thumb_sz, gishur_attach_idx_invalid(), 0U};
                                    emit_skel_vinyl_slot(ui, ID_LIST_VIEWPORT, &art_cell, 2.0f, list_clip);
                                    float pad = thumb_sz + 6.0f;
                                    float tw = cw > pad ? (cw - pad) : 0.0f;
                                    float bw = mzt_skel_col_width(k, COL_KIND_TITLE, tw);
                                    if (bw >= 1.0f) {
                                        mzt_emit_skel_bar(ui, ID_LIST_VIEWPORT, cx + pad,
                                                          floorf(ry + ((float)row_h - 8.0f) * 0.5f),
                                                          bw, 8.0f, lfade, list_clip);
                                    }
                                    continue;
                                }
                                if (cw <= 16.0f) continue;
                                float bh = (ck == COL_KIND_TITLE) ? 8.0f : 6.0f;
                                float bw = mzt_skel_col_width(k, ck, cw);
                                if (bw < 1.0f) continue;
                                float bx = ui->active_cols[c].right_align ? (cx + cw - bw - 2.0f) : cx;
                                if (bx < cx) bx = cx;
                                mzt_emit_skel_bar(ui, ID_LIST_VIEWPORT, bx,
                                                  floorf(ry + ((float)row_h - bh) * 0.5f),
                                                  bw, bh, lfade, list_clip);
                            }
                        }
                    }
                } else if (empty_msg[0] != '\0') {
                    mzt_emit_text(ui, ID_LIST_VIEWPORT, &table_vp, empty_msg,
                                  STYLE_BODY, th->text_muted, true, false, list_clip);
                }
            }
        }

        uint32_t table_cmd_start = ui->cmd_count;
        int main_queue_sep = (ui->view == MZT_VIEW_QUEUE && queue_sep > 0 &&
                              ((uint64_t)queue_sep < queue_track_total ||
                               (eff_rs != NULL && (uint64_t)queue_sep <= queue_track_total)))
            ? queue_sep : -1;
        bool radio_slow = radio_pending && radio_start_since > 0.0 &&
                          (ui->skel_now_ms - radio_start_since) >= 5000.0;
        for (uint32_t slot = 0U; slot < vis_count; ++slot) {
            uint64_t vidx = sl_win.first_item + (uint64_t)slot;
            uint64_t rid = (uint64_t)ID_ROW_BASE + (uint64_t)slot * 16ULL;

            if (main_queue_sep > 0 && (int)vidx == main_queue_sep) {
                if (mzt_ui_ensure_vis_rows(ui, ui->vis_row_count + 1)) {
                    mzt_visible_row_meta *rm = &ui->vis_rows[ui->vis_row_count++];
                    memset(rm, 0, sizeof(*rm));
                    rm->global_index = -1;
                    rm->catalog_index = -1;
                    rm->is_separator = true;
                }
                if (mzt_find_box_ui(ui, &gf, rid, &b) &&
                    (!has_table_vp || (b.y < table_vp.y + table_vp.height - 0.5f && b.y + b.height > table_vp.y + 0.5f))) {
                    if (radio_failed) {
                        emit_queue_radio_failed_divider(ui, (uint32_t)rid, &b, has_table_vp ? &table_vp : NULL,
                                                        8.0f, allow_hover, false,
                                                        eff_rs != NULL ? eff_rs->id : 0, list_clip);
                    } else {
                        const char *sep_left = NULL, *sep_right = NULL;
                        mzt_queue_sep_labels_ex(ui, ipc, &sep_left, &sep_right);
                        emit_table_section_separator_ex(ui, (uint32_t)rid, &b, sep_left, sep_right,
                                                        radio_slow ? "Still loading radio..." : NULL,
                                                        8.0f, list_clip);
                    }
                }
                continue;
            }
            if (ui->view == MZT_VIEW_PLAYLISTS && pl_table_show_skels) {
                if (mzt_ui_ensure_vis_rows(ui, ui->vis_row_count + 1)) {
                    mzt_visible_row_meta *rm = &ui->vis_rows[ui->vis_row_count++];
                    memset(rm, 0, sizeof(*rm));
                    rm->global_index = -1;
                    rm->catalog_index = -1;
                    rm->is_separator = false;
                    rm->is_skeleton = true;
                    rm->renders_artwork = false;
                }
                if (mzt_find_box_ui(ui, &gf, rid, &b) &&
                    (!has_table_vp || (b.y < table_vp.y + table_vp.height - 0.5f && b.y + b.height > table_vp.y + 0.5f))) {
                    mzt_emit_skel_table_row(ui, (uint32_t)rid, &b, &gf, (int)vidx, pl_table_skel_fade, list_clip);
                }
                continue;
            }
            if (ui->view == MZT_VIEW_QUEUE &&
                ((radio_pending && main_queue_sep > 0 && (int)vidx > main_queue_sep) ||
                 (!radio_pending && vidx >= queue_real_vis_total))) {
                if (mzt_ui_ensure_vis_rows(ui, ui->vis_row_count + 1)) {
                    mzt_visible_row_meta *rm = &ui->vis_rows[ui->vis_row_count++];
                    memset(rm, 0, sizeof(*rm));
                    rm->global_index = -1;
                    rm->catalog_index = -1;
                    rm->is_separator = false;
                    rm->is_skeleton = true;
                    rm->renders_artwork = false;
                }
                if (mzt_find_box_ui(ui, &gf, rid, &b) &&
                    (!has_table_vp || (b.y < table_vp.y + table_vp.height - 0.5f && b.y + b.height > table_vp.y + 0.5f))) {
                    int abs_row = (main_queue_sep > 0 && (int)vidx > main_queue_sep) ? (int)(vidx - 1ULL) : (int)vidx;
                    mzt_emit_skel_table_row(ui, (uint32_t)rid, &b, &gf, abs_row, 1.0f, list_clip);
                }
                continue;
            }
            uint64_t gidx = (main_queue_sep > 0 && (int)vidx > main_queue_sep) ? (vidx - 1ULL) : vidx;

            const mzt_cat_track *ctr = NULL;
            const mzt_track *live_tr = NULL;
            const mzt_playlist_track *pl_row = NULL;
            mzt_track saved_track;
            const mzt_file_entry *fe = NULL;
            const mzt_history_row *hrow = NULL;
            int cat_idx = -1;
            bool is_cur = false;

            if (ui->view == MZT_VIEW_FILES) {
                if (gidx < (uint64_t)ui->files_entry_count) fe = &ui->files_entries[gidx];
            } else if (ui->view == MZT_VIEW_LIBRARY && gidx < (uint64_t)ui->catalog.filtered_count) {
                cat_idx = ui->catalog.filtered_indices[gidx];
                ctr = &ui->catalog.tracks[cat_idx];
            } else if (ui->view == MZT_VIEW_QUEUE) {
                if (ipc->conn == MZT_CONN_CONNECTED || ipc->conn == MZT_CONN_DEMO) {
                    if (eff_rs != NULL && gidx == 0ULL &&
                        ipc->conn == MZT_CONN_CONNECTED &&
                        ipc->queue_slice_revision != ipc->queue_revision &&
                        (ipc->queue_total == 1 || (radio_pending && main_queue_sep == 1))) {
                        live_tr = mzt_ipc_queue_item_for_radio_seed(ipc, eff_rs, &saved_track);
                    } else {
                        live_tr = mzt_ipc_queue_item_at(ipc, (int)gidx);
                    }
                }
                if (live_tr == NULL && ipc->conn != MZT_CONN_CONNECTED && gidx < (uint64_t)ui->catalog.track_count) {
                    cat_idx = (int)gidx;
                    ctr = &ui->catalog.tracks[cat_idx];
                }
                if (live_tr == NULL && ipc->conn == MZT_CONN_CONNECTED) {
                    float lfade = mzt_skel_local_fade(ui, UINT64_C(0x51000001) ^ ipc->queue_revision);
                    if (lfade > 0.0f) {
                        if (mzt_ui_ensure_vis_rows(ui, ui->vis_row_count + 1)) {
                            mzt_visible_row_meta *rm = &ui->vis_rows[ui->vis_row_count++];
                            memset(rm, 0, sizeof(*rm));
                            rm->global_index = -1;
                            rm->catalog_index = -1;
                            rm->is_separator = false;
                            rm->is_skeleton = true;
                            rm->renders_artwork = false;
                        }
                        if (mzt_find_box_ui(ui, &gf, rid, &b) &&
                            (!has_table_vp || (b.y < table_vp.y + table_vp.height - 0.5f && b.y + b.height > table_vp.y + 0.5f))) {
                            mzt_emit_skel_table_row_ex(ui, (uint32_t)rid, &b, &gf, (int)gidx, lfade, true, list_clip);
                        }
                        continue;
                    }
                }
            } else if (ui->view == MZT_VIEW_PLAYLISTS) {
                if (saved_view) {
                    mzt_observed_track(mzt_json_at(saved_items, (size_t)gidx), &saved_track);
                    live_tr = &saved_track;
                } else if (live_playlists) {
                    if (ui->selected_is_snapshot) {
                        if (gidx < ipc->snapshot_track_count) live_tr = &ipc->snapshot_tracks[gidx];
                    } else if (gidx < ipc->playlist_track_count) {
                        int source = mzt_playlist_source_row(ui, ipc, (int)gidx);
                        pl_row = &ipc->playlist_tracks[source];
                        live_tr = &pl_row->track;
                    }
                } else if (gidx < (uint64_t)filtered_count) {
                    int source = ipc->conn == MZT_CONN_DEMO && !ui->selected_is_snapshot &&
                        ui->playlist_sort == MZT_PL_NEWEST ? filtered_count - 1 - (int)gidx : (int)gidx;
                    cat_idx = ui->tmp_filtered_indices[source];
                    ctr = &ui->catalog.tracks[cat_idx];
                }
            } else if (ui->view == MZT_VIEW_HISTORY) {
                if (live_history) {
                    if (gidx < ipc->history_count) {
                        hrow = &ipc->history_rows[gidx];
                        live_tr = &hrow->track;
                    }
                } else if (gidx < (uint64_t)ui->catalog.track_count) {
                    cat_idx = (int)gidx;
                    ctr = &ui->catalog.tracks[cat_idx];
                }
            }

            const mzt_track *queue_track = (ui->view == MZT_VIEW_QUEUE ||
                (ui->view == MZT_VIEW_PLAYLISTS && ui->selected_is_snapshot)) ? live_tr : NULL;
            const char *t_title = fe != NULL ? fe->name : (live_tr != NULL ? live_tr->title : (ctr != NULL ? ctr->title : ""));
            const char *t_artist = fe != NULL ? fe->artist : (live_tr != NULL ? live_tr->artist : (ctr != NULL ? ctr->artist : ""));
            const char *t_album = fe != NULL ? fe->album : (live_tr != NULL ? live_tr->album : (ctr != NULL ? ctr->album : ""));
            const char *t_year = (live_tr != NULL && live_tr->date[0] != '\0') ? live_tr->date
                               : (ctr != NULL ? ctr->year : "");
            const char *t_date = (live_tr != NULL && live_tr->date[0] != '\0') ? live_tr->date
                               : (ctr != NULL && ctr->release_date[0] != '\0' ? ctr->release_date : t_year);
            const char *t_path = fe != NULL ? fe->full_path : (live_tr != NULL ? live_tr->path : (ctr != NULL ? ctr->path : ""));
            const char *t_pdir = live_tr != NULL ? live_tr->parent_dir : (ctr != NULL ? ctr->parent_dir : "");
            const char *t_eid = live_tr != NULL ? live_tr->ext_id : (ctr != NULL ? ctr->ext_id : "");
            const char *t_ecid = live_tr != NULL ? live_tr->ext_connection_id : (ctr != NULL ? ctr->ext_connection_id : "");
            const char *t_eref = live_tr != NULL ? live_tr->ext_artwork_ref : (ctr != NULL ? ctr->ext_artwork_ref : "");
            const char *t_esha = live_tr != NULL ? live_tr->ext_artwork_sha256 : (ctr != NULL ? ctr->ext_artwork_sha256 : "");
            const char *t_rec = (pl_row != NULL && pl_row->recording_id[0] != '\0') ? pl_row->recording_id
                              : (live_tr != NULL ? live_tr->recording_id : (ctr != NULL ? ctr->recording_id : ""));
            const char *t_rel = live_tr != NULL ? live_tr->release_id : (ctr != NULL ? ctr->release_id : "");
            const char *t_lid = live_tr != NULL ? live_tr->listing_id : (ctr ? ctr->listing_id : "");
            const char *t_raw_ak = live_tr != NULL ? live_tr->artwork_key : (ctr != NULL ? ctr->artwork_key : "");
            char t_artk[384];
            mzt_format_track_art_key(t_raw_ak, t_eid, t_ecid, t_eref, t_esha, t_path,
                                     t_lid, t_rec, t_rel, t_artk);
            const char *t_occ = live_tr != NULL ? live_tr->occurrence_id : (ctr != NULL ? ctr->occurrence_id : "");
            double t_dur = fe != NULL ? fe->duration_sec : (live_tr != NULL ? live_tr->duration_sec : (ctr != NULL ? ctr->duration_sec : 0.0));
            int t_rating = fe != NULL ? fe->rating
                         : (live_tr != NULL
                            ? ((ipc->conn == MZT_CONN_CONNECTED)
                               ? (live_tr->effective_rating >= 0 ? live_tr->effective_rating : 0)
                               : (live_tr->effective_rating > 0 ? live_tr->effective_rating : cat_lookup_rating(&ui->catalog, t_title, 0)))
                            : (ctr != NULL ? ctr->rating : cat_lookup_rating(&ui->catalog, t_title, 0)));
            int t_num = (live_tr != NULL && live_tr->track_number > 0) ? live_tr->track_number
                      : (ctr != NULL ? ctr->track_number : (int)(gidx + 1ULL));

            if (!saved_view && ui->view != MZT_VIEW_FILES && ui->view != MZT_VIEW_HISTORY) {
                if (ipc->current_occurrence_id[0] != '\0' && t_occ[0] != '\0') {
                    is_cur = (strcmp(ipc->current_occurrence_id, t_occ) == 0);
                } else if (ipc->current_path[0] != '\0' && t_path[0] != '\0') {
                    is_cur = (strcmp(ipc->current_path, t_path) == 0);
                } else if (active_tr != NULL && t_title[0] != '\0') {
                    is_cur = (strcmp(active_tr->title, t_title) == 0);
                }
            }
            bool is_sel = !pl_table_hold_prev && mzt_sel_contains(ui, (int)gidx);
            if (pl_table_hold_prev) is_cur = false;
            bool full_accent_sel = is_sel && (ui->view == MZT_VIEW_FILES);

            mzt_visible_row_meta *row_rm = NULL;
            if (mzt_ui_ensure_vis_rows(ui, ui->vis_row_count + 1)) {
                row_rm = &ui->vis_rows[ui->vis_row_count++];
                memset(row_rm, 0, sizeof(*row_rm));
                row_rm->global_index = pl_table_hold_prev ? -1
                    : ((ui->view == MZT_VIEW_QUEUE && live_tr != NULL && live_tr->index >= 0)
                        ? live_tr->index : (int)gidx);
                row_rm->playlist_item_id = pl_row ? pl_row->item_id : 0;
                row_rm->catalog_index = cat_idx;
                row_rm->is_dir = (fe != NULL && fe->is_dir);
                row_rm->is_separator = false;
                row_rm->is_held = pl_table_hold_prev;
                cat_copy(row_rm->occurrence_id, sizeof(row_rm->occurrence_id), t_occ);
                cat_copy(row_rm->title, sizeof(row_rm->title), t_title);
                cat_copy(row_rm->path, sizeof(row_rm->path), t_path);
                cat_copy(row_rm->parent_dir, sizeof(row_rm->parent_dir), t_pdir);
                cat_copy(row_rm->artwork_key, sizeof(row_rm->artwork_key), t_artk);
                cat_copy(row_rm->ext_id, sizeof(row_rm->ext_id), t_eid);
                if (row_rm->ext_id[0] == '\0' && strncmp(t_path, "muzaiten-ext:", 13U) == 0) {
                    (void)build_extract_ext_id_from_uri(t_path, row_rm->ext_id, sizeof(row_rm->ext_id));
                }
                cat_copy(row_rm->ext_connection_id, sizeof(row_rm->ext_connection_id), t_ecid);
                cat_copy(row_rm->ext_artwork_ref, sizeof(row_rm->ext_artwork_ref), t_eref);
                cat_copy(row_rm->ext_artwork_sha256, sizeof(row_rm->ext_artwork_sha256), t_esha);
                cat_copy(row_rm->recording_id, sizeof(row_rm->recording_id), t_rec);
                cat_copy(row_rm->release_id, sizeof(row_rm->release_id), t_rel);
                cat_copy(row_rm->listing_id, sizeof(row_rm->listing_id), t_lid);
            }

            /* Saved / imported playlist match-state styling (matches Qt PlaylistView roles). */
            int pl_match_kind = 0; /* 0=matched/normal, 1=approx, 2=multi, 3=pending, 4=missing */
            const char *pl_status_tag = NULL;
            const bool pl_route_blocked = pl_row != NULL && pl_row->route_kind[0] != '\0';
            if (pl_row != NULL && pl_row->status[0] != '\0') {
                if (strcasecmp(pl_row->status, "approximate") == 0) {
                    pl_match_kind = 1;
                    pl_status_tag = "[approx]";
                } else if (strcasecmp(pl_row->status, "multi_match") == 0) {
                    pl_match_kind = 2;
                    pl_status_tag = "[multi]";
                } else if (strcasecmp(pl_row->status, "pending") == 0) {
                    pl_match_kind = 3;
                    pl_status_tag = "[pending]";
                } else if (strcasecmp(pl_row->status, "missing") == 0) {
                    pl_match_kind = 4;
                    pl_status_tag = "[missing]";
                }
            }
            uint32_t pl_status_fg = 0U;
            uint32_t pl_status_bar = 0U;
            if (pl_match_kind == 1) {
                pl_status_fg = th->is_dark ? MZT_RGBA(240, 158, 72, 255) : MZT_RGBA(186, 94, 18, 255);
                pl_status_bar = pl_status_fg;
            } else if (pl_match_kind == 2) {
                pl_status_fg = th->is_dark ? MZT_RGBA(236, 198, 76, 255) : MZT_RGBA(154, 116, 12, 255);
                pl_status_bar = pl_status_fg;
            } else if (pl_match_kind == 3) {
                pl_status_fg = th->is_dark ? MZT_RGBA(232, 138, 138, 255) : MZT_RGBA(182, 82, 82, 255);
                pl_status_bar = pl_status_fg;
            } else if (pl_match_kind == 4) {
                pl_status_fg = th->is_dark ? MZT_RGBA(244, 108, 108, 255) : MZT_RGBA(180, 48, 48, 255);
                pl_status_bar = pl_status_fg;
            }

            bool row_hov = false;
            bool mouse_in_table_vp = !pl_table_hold_prev && allow_hover && has_table_vp &&
                                     mzt_point_in_box(ui->mouse_x, ui->mouse_y, &table_vp);
            int priority = queue_priority(ipc, queue_track, ui->view == MZT_VIEW_QUEUE);
            if (mzt_find_box_ui(ui, &gf, rid, &b)) {
                if (has_table_vp && (b.y >= table_vp.y + table_vp.height - 0.5f || b.y + b.height <= table_vp.y + 0.5f)) {
                    continue;
                }
                row_hov = mouse_in_table_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
                const char *row_tip = hover_track(ui, ipc, live_tr, pl_row, priority);
                if (row_tip != NULL && mzt_hover_hit(ui, &b, mouse_in_table_vp)) {
                    ui->hover_text = row_tip;
                }
                uint32_t row_bg = full_accent_sel ? th->accent
                    : (is_sel ? th->row_selected
                       : (is_cur ? th->row_playing
                          : (row_hov ? th->row_hover
                             : ((gidx % 2ULL == 1ULL) ? th->row_alt : th->surface_content))));
                if (full_accent_sel || row_bg != th->surface_content) {
                    mzt_emit_fill(ui, (uint32_t)rid, &b, full_accent_sel ? 3.0f : 0.0f, row_bg, list_clip);
                }
                if (pl_match_kind > 0 && !full_accent_sel) {
                    mzt_emit_fill_xywh(ui, (uint32_t)rid, b.x, b.y, 3.0f, b.height, 0.0f, pl_status_bar, list_clip);
                }
            }

            char dur_str[32] = "";
            if (t_dur > 0.01) mzt_format_duration(t_dur, dur_str);
            char sz_str[24] = "";
            if (fe != NULL && !fe->is_dir) mzt_format_bytes(fe->size_bytes, sz_str);
            const char *disp_title = (pl_status_tag != NULL)
                ? mzt_arena_printf(ui, "%s %s", t_title, pl_status_tag)
                : t_title;
            if (pl_route_blocked) disp_title = mzt_arena_printf(ui, "⊘ %s", disp_title);
            disp_title = queue_indicator_title(ui, ipc, queue_track, disp_title);
            mzt_label cell = {
                .surface = ID_TABLE_HEADER + (uint32_t)ui->view,
                .occurrence = pl_row && pl_row->occurrence_id[0] ? pl_row->occurrence_id : t_occ[0] ? t_occ : t_path,
                .serial = pl_row ? (uint64_t)pl_row->item_id : hrow ? (uint64_t)hrow->id : 0,
                .focused = ui->focused_row == (int)gidx &&
                    (ui->view != MZT_VIEW_LIBRARY || ui->lib_focus_panel == MZT_LP_TRACKS) &&
                    (ui->view != MZT_VIEW_PLAYLISTS || ui->playlist_items_focused)
            };

            for (int c = 0; c < ui->active_col_count; ++c) {
                if (!mzt_find_box_ui(ui, &gf, rid + UINT64_C(1) + (uint64_t)c, &b)) continue;
                int ck = ui->active_cols[c].col_kind;
                cell.field = (uint32_t)ck;
                uint32_t fg_pri = full_accent_sel ? th->text_on_accent
                    : (pl_match_kind > 0 ? pl_status_fg
                       : (is_sel ? th->text_primary : (is_cur ? th->row_playing_text : th->text_primary)));
                uint32_t fg_sec = full_accent_sel ? th->text_on_accent
                    : (pl_match_kind > 0 ? pl_status_fg
                       : mzt_row_detail(th, is_sel, is_cur, th->text_secondary));
                uint32_t fg_mut = full_accent_sel ? MZT_RGBA(255, 255, 255, 210)
                    : (pl_match_kind > 0 ? pl_status_fg
                       : mzt_row_detail(th, is_sel, is_cur, th->text_muted));

                if (queue_track != NULL && (queue_track->missing || queue_track->route_issue_kind[0] != '\0')) {
                    fg_pri = queue_track->missing ? th->err_text : th->text_muted;
                    fg_sec = fg_pri;
                    fg_mut = fg_pri;
                } else if (pl_route_blocked) {
                    fg_pri = fg_sec = fg_mut = th->text_muted;
                }

                if (ck == COL_KIND_ART) {
                    if (row_rm != NULL && ui->view != MZT_VIEW_FILES) row_rm->renders_artwork = true;
                    mzt_art_fallback_kind fk = emit_cover_art_fit(ui, ipc, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), &b,
                                       cfg->tracks_art_fit, t_path, t_artk, 2.0f, list_clip);
                    if (row_rm != NULL && ui->view != MZT_VIEW_FILES) row_rm->fallback_kind = (uint8_t)fk;
                } else if (ck == COL_KIND_RATING) {
                    bool show_unrated = !fe || fe->is_audio;
                    if (mzt_hover_hit(ui, &b, row_hov && show_unrated)) {
                        int exact = live_tr != NULL ? live_tr->effective_rating : t_rating;
                        ui->hover_text = hover_rating(ui, exact);
                    }
                    mzt_emit_stars_row(ui, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c),
                                       b.x + 6.0f, b.y + b.height * 0.5f,
                                       t_rating, 18.0f, 16.0f, full_accent_sel, show_unrated, list_clip);
                } else if (ck == COL_KIND_TITLE && ui->view == MZT_VIEW_FILES && fe != NULL) {
                    uint32_t ico = fe->is_dir ? MZT_IMG_FOLDER_FILLED : (fe->is_audio ? MZT_IMG_MUSIC_NOTE : MZT_IMG_DOCUMENT);
                    uint32_t ic = full_accent_sel ? th->text_on_accent
                                : (fe->is_dir ? th->folder_blue : th->text_secondary);
                    mzt_emit_image_xywh(ui, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), ico,
                                        b.x + 2.0f, floorf(b.y + (b.height - 15.0f) * 0.5f),
                                        15.0f, 15.0f, 0.0f, ic, list_clip);
                    gishur_box tb = {b.x + 22.0f, b.y, b.width - 22.0f, b.height, gishur_attach_idx_invalid(), 0U};
                    hover_append_if_truncated(ui, &tb, row_hov, t_title, STYLE_SMALL);
                    emit_label(ui, cell, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), &tb, t_title, STYLE_SMALL, fg_pri, false, false, list_clip);
                } else if (ck == COL_KIND_TITLE &&
                           (ui->view == MZT_VIEW_LIBRARY || ui->view == MZT_VIEW_QUEUE || ui->view == MZT_VIEW_PLAYLISTS) &&
                           (cfg->tracks_art_mode == MZT_ART_INLINE || cfg->tracks_art_mode == MZT_ART_BOTH)) {
                    if (row_rm != NULL) row_rm->renders_artwork = true;
                    float thumb_sz = b.height - 2.0f;
                    if (thumb_sz < 14.0f) thumb_sz = 14.0f;
                    if (thumb_sz > 42.0f) thumb_sz = 42.0f;
                    gishur_box art_cell = {b.x, floorf(b.y + (b.height - thumb_sz) * 0.5f),
                                           thumb_sz, thumb_sz, gishur_attach_idx_invalid(), 0U};
                    mzt_art_fallback_kind fk = emit_cover_art_fit(ui, ipc, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), &art_cell,
                                       cfg->tracks_art_fit, t_path, t_artk, 2.0f, list_clip);
                    if (row_rm != NULL) row_rm->fallback_kind = (uint8_t)fk;
                    float pad = thumb_sz + 6.0f;
                    gishur_box tb = {b.x + pad, b.y, b.width > pad ? b.width - pad : 0.0f, b.height,
                                     gishur_attach_idx_invalid(), 0U};
                    emit_queue_title(ui, cell, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), tb, queue_track,
                                     priority, disp_title, is_cur ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, fg_pri,
                                     row_hov, list_clip);
                } else {
                    const char *txt = "";
                    uint32_t st_id = STYLE_SMALL;
                    uint32_t col = fg_pri;
                    if (ck == COL_KIND_INDEX) {
                        if (emit_queue_number_indicator(ui, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c),
                                                        &b, queue_track, priority, list_clip)) continue;
                        if (is_cur) {
                            float isz = 11.0f;
                            emit_playing_eq_glyph(ui, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), ipc,
                                                  b.x + b.width - isz - 2.0f,
                                                  floorf(b.y + (b.height - isz) * 0.5f),
                                                  isz, th->ok_green, list_clip);
                            continue;
                        }
                        if (pl_match_kind == 4) {
                            float isz = 10.0f;
                            mzt_emit_image_xywh(ui, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), MZT_IMG_CLOSE_X,
                                                b.x + b.width - isz - 2.0f,
                                                floorf(b.y + (b.height - isz) * 0.5f),
                                                isz, isz, 0.0f, pl_status_fg, list_clip);
                            continue;
                        }
                        txt = mzt_arena_printf(ui, "%d", (ui->view == MZT_VIEW_LIBRARY) ? t_num : (int)(gidx + 1ULL));
                        st_id = STYLE_MONO;
                        col = fg_mut;
                    } else if (ck == COL_KIND_TITLE) {
                        emit_queue_title(ui, cell, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), b, queue_track,
                                         priority, disp_title, is_cur ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, fg_pri,
                                         row_hov, list_clip);
                        continue;
                    } else if (ck == COL_KIND_ARTIST) {
                        txt = t_artist;
                        col = fg_sec;
                    } else if (ck == COL_KIND_ALBUM) {
                        txt = t_album;
                        col = fg_sec;
                    } else if (ck == COL_KIND_DURATION) {
                        txt = dur_str;
                        st_id = STYLE_MONO;
                        col = fg_sec;
                    } else if (ck == COL_KIND_YEAR) {
                        txt = t_year;
                        st_id = STYLE_MONO;
                        col = fg_mut;
                    } else if (ck == COL_KIND_DATE) {
                        txt = t_date;
                        st_id = STYLE_MONO;
                        col = fg_mut;
                    } else if (ck == COL_KIND_SIZE) {
                        txt = sz_str;
                        st_id = STYLE_MONO;
                        col = fg_mut;
                    } else if (ck == COL_KIND_LISTENED) {
                        if (hrow != NULL) {
                            if (hrow->time_known && hrow->listened_at_secs > 0) {
                                time_t ts = (time_t)hrow->listened_at_secs;
                                struct tm tmv;
                                char tbuf[32] = "";
                                if (localtime_r(&ts, &tmv) != NULL) {
                                    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M", &tmv);
                                }
                                txt = mzt_arena_printf(ui, "%s", tbuf);
                            } else {
                                txt = "Unknown";
                            }
                        } else {
                            txt = mzt_arena_printf(ui, "2026-12-08 16:%02u", (unsigned)(54U - (gidx * 3U) % 50U));
                        }
                        st_id = STYLE_MONO;
                        col = fg_mut;
                    } else if (ck == COL_KIND_SCROBBLED) {
                        if (hrow != NULL) {
                            txt = hrow->dest_summary;
                            col = hrow->any_sent ? th->ok_green : th->text_muted;
                        } else {
                            bool sent = (gidx % 5ULL != 3ULL);
                            txt = sent ? "Scrobbled" : "Pending";
                            col = sent ? th->ok_green : th->text_muted;
                        }
                    }
                    if (ck == COL_KIND_ARTIST || ck == COL_KIND_ALBUM) {
                        hover_append_if_truncated(ui, &b, row_hov, txt, st_id);
                    }
                    emit_label(ui, cell, (uint32_t)(rid + UINT64_C(1) + (uint64_t)c), &b, txt,
                                  st_id, col, false, ui->active_cols[c].right_align, list_clip);
                }
            }
        }
        mzt_sort_list_cmds_by_layer(ui, table_cmd_start);

        if (has_table_vp && ui->row_drag_active && ui->row_drag_view == ui->view &&
            (ui->view == MZT_VIEW_QUEUE || (ui->view == MZT_VIEW_PLAYLISTS && !ui->selected_is_snapshot)) &&
            ui->row_drag_drop_row >= 0) {
            int draw_drop = ui->row_drag_drop_row;
            if (main_queue_sep > 0 && draw_drop > main_queue_sep) draw_drop++;
            float dy = table_vp.y + (float)((double)draw_drop * (double)row_h - *scroll_ref);
            if (dy < table_vp.y + 1.0f) dy = table_vp.y + 1.0f;
            if (dy > table_vp.y + table_vp.height - 3.0f) dy = table_vp.y + table_vp.height - 3.0f;
            mzt_emit_fill_xywh(ui, ID_LIST_VIEWPORT, table_vp.x + 6.0f, dy - 1.0f,
                               table_vp.width - 12.0f, 2.5f, 1.0f, th->accent, list_clip);
            mzt_emit_fill_xywh(ui, ID_LIST_VIEWPORT, table_vp.x + 4.0f, dy - 3.5f,
                               6.0f, 7.0f, 3.0f, th->accent, list_clip);
        }

        if (has_table_vp) {
            if (queue_footer) emit_queue_more(ui, ipc, &gf, &table_vp, list_clip, false, allow_hover);
            if (!pl_table_show_skels) {
                emit_overlay_scrollbar(ui, &ui->list_sb, &table_vp, *active_scroll_ref,
                                       ui->last_list_max_scroll, (double)table_vp.height, ID_SCROLLBAR_THUMB);
            }
            if (ui->view == MZT_VIEW_LIBRARY && ui->last_track_pane_box.width > 40.0f) {
                /* In the header, where it covers no song. */
                gishur_box cbtn = {
                    ui->last_track_pane_box.x + ui->last_track_pane_box.width - 25.0f,
                    has_hdr_box ? hdr_box_saved.y : table_vp.y + 6.0f,
                    24.0f, has_hdr_box ? hdr_box_saved.height - 1.0f : 24.0f, gishur_attach_idx_invalid(), 0U
                };
                ui->last_track_corner_box = cbtn;
                if (has_hdr_box) {
                    const bool open = ui->track_cols_popover_open, filtered = trk_flt[0] != '\0';
                    if (open || (allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn)))
                        mzt_emit_fill(ui, ID_TRACK_CORNER_BTN, &cbtn, 3.0f, open ? th->tab_active_bg : th->btn_hover, 0U);
                    mzt_emit_image_xywh(ui, ID_TRACK_CORNER_BTN, MZT_IMG_COLUMNS,
                                        floorf(cbtn.x + (cbtn.width - 13.0f) * 0.5f),
                                        floorf(cbtn.y + (cbtn.height - 13.0f) * 0.5f), 13.0f, 13.0f, 0.0f,
                                        open || filtered ? th->accent : th->text_secondary, 0U);
                    if (mzt_hover_hit(ui, &cbtn, allow_hover)) ui->hover_text = "Columns and filter";
                } else {
                    emit_floating_corner_btn(ui, ID_TRACK_CORNER_BTN, &cbtn, MZT_IMG_COLUMNS,
                                             ui->track_cols_popover_open, trk_flt[0] != '\0', allow_hover, list_clip);
                }
            }
        }

        if (ui->psb_open &&
            ((ui->view == MZT_VIEW_LIBRARY && ui->psb_target == MZT_PSB_LIB_TRACKS) ||
             (ui->view == MZT_VIEW_QUEUE && ui->psb_target == MZT_PSB_QUEUE) ||
             (ui->view == MZT_VIEW_PLAYLISTS && ui->psb_target == MZT_PSB_PLAYLISTS) ||
             (ui->view == MZT_VIEW_FILES && ui->psb_target == MZT_PSB_FILES)) &&
            mzt_find_box_ui(ui, &gf, ID_PANEL_SEARCH_BAR, &b)) {
            emit_panel_search_bar(ui, &b, ipc);
        }

        if (ui->view == MZT_VIEW_FILES && ui->kb.explorer_show_hints &&
            mzt_find_box_ui(ui, &gf, ID_FILES_HINT_BAR, &b)) {
            mzt_emit_fill(ui, ID_FILES_HINT_BAR, &b, 0.0f, th->window_base, 0U);
            mzt_emit_fill_xywh(ui, ID_FILES_HINT_BAR, b.x, b.y, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
            char htxt[256] = "";
            mzt_kb_explorer_hint_text(&ui->kb, htxt, sizeof(htxt));
            gishur_box hlb = {b.x + 10.0f, b.y, b.width - 36.0f, b.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_FILES_HINT_BAR, &hlb, htxt, STYLE_CAPTION, th->text_muted, false, false, 0U);
            gishur_box hcl = {b.x + b.width - 24.0f, b.y + 3.0f, 18.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
            ui->last_files_hint_close_box = hcl;
            if (allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &hcl)) {
                mzt_emit_fill(ui, ID_FILES_HINT_CLOSE, &hcl, 4.0f, th->btn_hover, 0U);
            }
            mzt_emit_image_xywh(ui, ID_FILES_HINT_CLOSE, MZT_IMG_CLOSE_X,
                                hcl.x + 4.0f, hcl.y + 4.0f, 10.0f, 10.0f, 0.0f, th->text_secondary, 0U);
        }

    }

    if (files_ipc != NULL) {
        if (mzt_find_box_ui(ui, &gf, ID_FILES_SIDE, &b)) {
            if (cfg->files_layout == MZT_FILES_LAYOUT_COVERS) mzt_files_build_tree(ui, files_ipc, &b, allow_hover);
            else mzt_files_build_places(ui, files_ipc, &b, allow_hover);
        }
        if (mzt_find_box_ui(ui, &gf, ID_FILES_CANVAS, &b)) {
            if (cfg->files_layout == MZT_FILES_LAYOUT_COVERS) mzt_files_build_tiles(ui, files_ipc, &b, allow_hover);
            else mzt_files_build_columns(ui, files_ipc, &b, allow_hover);
        }
        if (mzt_find_box_ui(ui, &gf, ID_FILES_NOTE, &b)) mzt_files_build_note(ui, &b);
        if (mzt_find_box_ui(ui, &gf, ID_FILES_PREVIEW, &b))
            mzt_files_build_preview(ui, files_ipc, &b, allow_hover);
    }

    /* 4c. RightSidebar (Compact Queue #|Art|Title|★ / 6-line TrackInfo / Bottom Square Art) */
    if (mzt_right_sidebar_active(cfg, ui->view) && mzt_find_box_ui(ui, &gf, ID_RIGHT_SIDEBAR, &b)) {
        mzt_emit_fill(ui, ID_RIGHT_SIDEBAR, &b, 0.0f, th->surface_content, 0U);
        mzt_emit_fill_xywh(ui, ID_RIGHT_SIDEBAR, b.x, b.y, 1.0f, b.height, 0.0f, th->hairline_dark, 0U);

        if (cfg->show_right_queue) {
            if (mzt_find_box_ui(ui, &gf, ID_RS_QUEUE_HDR, &b)) {
                mzt_emit_fill_xywh(ui, ID_RS_QUEUE_HDR, b.x + 1.0f, b.y, b.width - 1.0f, b.height, 0.0f, th->table_header_bg, 0U);
                gishur_box nb = {b.x + 4.0f, b.y, 24.0f, b.height, gishur_attach_idx_invalid(), 0U};
                gishur_box ab = {b.x + 30.0f, b.y, 24.0f, b.height, gishur_attach_idx_invalid(), 0U};
                gishur_box lb = {b.x + 56.0f, b.y, b.width - 108.0f, b.height, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, ID_RS_QUEUE_HDR, &nb, "#", STYLE_CAPTION_BOLD, th->text_secondary, false, true, 0U);
                mzt_emit_text(ui, ID_RS_QUEUE_HDR, &ab, "Art", STYLE_CAPTION_BOLD, th->text_secondary, true, false, 0U);
                mzt_emit_text(ui, ID_RS_QUEUE_HDR, &lb, "Title", STYLE_CAPTION_BOLD, th->text_secondary, false, false, 0U);
                /* Crisp star icon header (ZERO clipped "ting (sho" text!) */
                mzt_emit_image_xywh(ui, ID_RS_QUEUE_HDR, MZT_IMG_STAR_FULL,
                                    b.x + b.width - 24.0f, floorf(b.y + (b.height - 11.0f) * 0.5f),
                                    11.0f, 11.0f, 0.0f, th->text_secondary, 0U);
                mzt_emit_fill_xywh(ui, ID_RS_QUEUE_HDR, b.x + 29.0f, b.y + 3.0f, 1.0f, b.height - 6.0f, 0.0f, th->hairline_dark, 0U);
                mzt_emit_fill_xywh(ui, ID_RS_QUEUE_HDR, b.x + 54.0f, b.y + 3.0f, 1.0f, b.height - 6.0f, 0.0f, th->hairline_dark, 0U);
                mzt_emit_fill_xywh(ui, ID_RS_QUEUE_HDR, b.x + b.width - 48.0f, b.y + 3.0f, 1.0f, b.height - 6.0f, 0.0f, th->hairline_dark, 0U);
            }
            uint16_t rq_clip = 0U;
            gishur_box rq_vp = {0};
            bool has_rq_vp = mzt_find_box_ui(ui, &gf, ID_RS_QUEUE_LIST, &rq_vp);
            if (has_rq_vp) {
                ui->rs_queue_vp = rq_vp;
                gishur_box cb = {rq_vp.x + 1.0f, rq_vp.y, rq_vp.width - 1.0f, rq_vp.height, gishur_attach_idx_invalid(), 0U};
                rq_clip = mzt_push_clip(ui, &cb);
            }
            bool mouse_in_rq = allow_hover && has_rq_vp && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rq_vp);
            size_t focus_row;
            bool queue_focused = mzt_rs_queue_focused(ui) && ush_selection_focus(ui->rs_queue_sel, &focus_row);
            uint32_t rq_cmd_start = ui->cmd_count;
            bool rs_radio_slow = radio_pending && radio_start_since > 0.0 &&
                                 (ui->skel_now_ms - radio_start_since) >= 5000.0;
            for (int i = 0; i < rs_q_vis; ++i) {
                int vqi = rs_q_first + i;
                uint64_t rrid = (uint64_t)(ID_RS_QUEUE_ROW_BASE + i);
                if (!mzt_find_box_ui(ui, &gf, rrid, &b)) continue;
                if (rs_q_sep > 0 && vqi == rs_q_sep) {
                    if (mzt_ui_ensure_vis_rs_rows(ui, ui->vis_rs_row_count + 1)) {
                        mzt_visible_row_meta *rm = &ui->vis_rs_rows[ui->vis_rs_row_count++];
                        memset(rm, 0, sizeof(*rm));
                        rm->global_index = -1;
                        rm->catalog_index = -1;
                        rm->is_separator = true;
                    }
                    if (!has_rq_vp || (b.y < rq_vp.y + rq_vp.height - 0.5f && b.y + b.height > rq_vp.y + 0.5f)) {
                        if (radio_failed) {
                            emit_queue_radio_failed_divider(ui, (uint32_t)rrid, &b, has_rq_vp ? &rq_vp : NULL,
                                                            6.0f, allow_hover, true,
                                                            eff_rs != NULL ? eff_rs->id : 0, rq_clip);
                        } else {
                            const char *sep_left = NULL, *sep_right = NULL;
                            mzt_queue_sep_labels_ex(ui, ipc, &sep_left, &sep_right);
                            emit_table_section_separator_ex(ui, (uint32_t)rrid, &b, sep_left, sep_right,
                                                            rs_radio_slow ? "Still loading radio..." : NULL,
                                                            6.0f, rq_clip);
                        }
                    }
                    continue;
                }
                if ((radio_pending && rs_q_sep > 0 && vqi > rs_q_sep) ||
                    (!radio_pending && vqi >= rs_q_real_vis_total)) {
                    if (mzt_ui_ensure_vis_rs_rows(ui, ui->vis_rs_row_count + 1)) {
                        mzt_visible_row_meta *rm = &ui->vis_rs_rows[ui->vis_rs_row_count++];
                        memset(rm, 0, sizeof(*rm));
                        rm->global_index = -1;
                        rm->catalog_index = -1;
                        rm->is_separator = false;
                        rm->is_skeleton = true;
                        rm->renders_artwork = false;
                    }
                    if (!has_rq_vp || (b.y < rq_vp.y + rq_vp.height - 0.5f && b.y + b.height > rq_vp.y + 0.5f)) {
                        int abs_row = mzt_queue_visual_to_track(rs_q_sep, vqi);
                        mzt_emit_skel_rs_queue_row(ui, (uint32_t)rrid, &b, abs_row, 1.0f, rq_clip);
                    }
                    continue;
                }
                int qi = mzt_queue_visual_to_track(rs_q_sep, vqi);
                const char *title = "";
                const char *occ = "";
                const char *path = "";
                const char *pdir = "";
                const char *raw_ak = "";
                const char *eid = "";
                const char *ecid = "";
                const char *eref = "";
                const char *esha = "";
                const char *rec_id = "";
                const char *rel_id = "";
                const char *lid = "";
                int rat = 0;
                const mzt_track *qt = NULL;
                mzt_track rs_seed_fallback;
                if (rs_owned && eff_rs != NULL && qi == 0 &&
                    ipc->conn == MZT_CONN_CONNECTED &&
                    ipc->queue_slice_revision != ipc->queue_revision &&
                    (ipc->queue_total == 1 || (radio_pending && rs_q_sep == 1))) {
                    qt = mzt_ipc_queue_item_for_radio_seed(ipc, eff_rs, &rs_seed_fallback);
                } else if (rs_current || (rs_owned && (!eff_rs || (radio_pending && rs_q_sep > 0 && qi < rs_q_sep)))) {
                    qt = mzt_ipc_queue_item_at(ipc, qi);
                }
                if (qt != NULL) {
                    title = qt->title;
                    occ = qt->occurrence_id;
                    path = qt->path;
                    pdir = qt->parent_dir;
                    raw_ak = qt->artwork_key;
                    eid = qt->ext_id;
                    ecid = qt->ext_connection_id;
                    eref = qt->ext_artwork_ref;
                    esha = qt->ext_artwork_sha256;
                    rec_id = qt->recording_id;
                    rel_id = qt->release_id;
                    lid = qt->listing_id;
                    rat = qt->effective_rating > 0 ? qt->effective_rating : 0;
                }
                if (qt == NULL && ipc->conn == MZT_CONN_CONNECTED) {
                    float lfade = mzt_skel_local_fade(ui, UINT64_C(0x52000001) ^ ipc->queue_revision);
                    if (lfade > 0.0f) {
                        if (mzt_ui_ensure_vis_rs_rows(ui, ui->vis_rs_row_count + 1)) {
                            mzt_visible_row_meta *rm = &ui->vis_rs_rows[ui->vis_rs_row_count++];
                            memset(rm, 0, sizeof(*rm));
                            rm->global_index = -1;
                            rm->catalog_index = -1;
                            rm->is_separator = false;
                            rm->is_skeleton = true;
                            rm->renders_artwork = false;
                        }
                        if (!has_rq_vp || (b.y < rq_vp.y + rq_vp.height - 0.5f && b.y + b.height > rq_vp.y + 0.5f)) {
                            mzt_emit_skel_rs_queue_row_ex(ui, (uint32_t)rrid, &b, qi, lfade, true, rq_clip);
                        }
                        continue;
                    }
                }
                char artk[384];
                mzt_format_track_art_key(raw_ak, eid, ecid, eref, esha, path,
                                         lid, rec_id, rel_id, artk);
                mzt_visible_row_meta *rs_rm = NULL;
                if (mzt_ui_ensure_vis_rs_rows(ui, ui->vis_rs_row_count + 1)) {
                    rs_rm = &ui->vis_rs_rows[ui->vis_rs_row_count++];
                    memset(rs_rm, 0, sizeof(*rs_rm));
                    rs_rm->is_held = !rs_current;
                    rs_rm->global_index = qi;
                    rs_rm->catalog_index = qi;
                    rs_rm->is_dir = false;
                    rs_rm->is_separator = false;
                    cat_copy(rs_rm->occurrence_id, sizeof(rs_rm->occurrence_id), occ);
                    cat_copy(rs_rm->title, sizeof(rs_rm->title), title);
                    cat_copy(rs_rm->path, sizeof(rs_rm->path), path);
                    cat_copy(rs_rm->parent_dir, sizeof(rs_rm->parent_dir), pdir);
                    cat_copy(rs_rm->artwork_key, sizeof(rs_rm->artwork_key), artk);
                    cat_copy(rs_rm->ext_id, sizeof(rs_rm->ext_id), eid);
                    if (rs_rm->ext_id[0] == '\0' && strncmp(path, "muzaiten-ext:", 13U) == 0) {
                        (void)build_extract_ext_id_from_uri(path, rs_rm->ext_id, sizeof(rs_rm->ext_id));
                    }
                    cat_copy(rs_rm->ext_connection_id, sizeof(rs_rm->ext_connection_id), ecid);
                    cat_copy(rs_rm->ext_artwork_ref, sizeof(rs_rm->ext_artwork_ref), eref);
                    cat_copy(rs_rm->ext_artwork_sha256, sizeof(rs_rm->ext_artwork_sha256), esha);
                    cat_copy(rs_rm->recording_id, sizeof(rs_rm->recording_id), rec_id);
                    cat_copy(rs_rm->release_id, sizeof(rs_rm->release_id), rel_id);
                    cat_copy(rs_rm->listing_id, sizeof(rs_rm->listing_id), lid);
                }
                if (has_rq_vp && (b.y >= rq_vp.y + rq_vp.height - 0.5f || b.y + b.height <= rq_vp.y + 0.5f)) {
                    continue;
                }
                bool is_cur = ipc->current_occurrence_id[0] != '\0'
                    ? strcmp(ipc->current_occurrence_id, occ) == 0 : ipc->current_index == qi;
                bool hov = mouse_in_rq && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
                int priority = queue_priority(ipc, qt, true);
                bool on_rating = (ui->mouse_x >= b.x + b.width - 48.0f && qt != NULL);
                if (on_rating) {
                    if (mzt_hover_hit(ui, &b, mouse_in_rq)) {
                        ui->hover_text = hover_rating(ui, qt->effective_rating);
                    }
                } else {
                    const char *rq_tip = hover_track(ui, ipc, qt, NULL, priority);
                    if (rq_tip != NULL && mzt_hover_hit(ui, &b, mouse_in_rq)) {
                        ui->hover_text = rq_tip;
                    }
                }
                bool selected = ush_selection_contains(ui->rs_queue_sel, (size_t)qi);
                uint32_t rbg = selected ? th->row_selected : is_cur ? th->row_playing
                    : hov ? th->row_hover : (qi % 2 == 1 ? th->row_alt : th->surface_content);
                if (rbg != th->surface_content) {
                    mzt_emit_fill_xywh(ui, (uint32_t)rrid, b.x + 1.0f, b.y, b.width - 1.0f, b.height, 0.0f, rbg, rq_clip);
                }
                if (!ui->player_focus && queue_focused && focus_row == (size_t)qi) {
                    gishur_box focus_box = b;
                    focus_box.x += 5.0f;
                    focus_box.width -= 6.0f;
                    mzt_emit_border(ui, (uint32_t)rrid, &focus_box, 2.0f, 1.0f, th->accent, rq_clip);
                }

                gishur_box nb = {b.x + 4.0f, b.y, 24.0f, b.height, gishur_attach_idx_invalid(), 0U};
                uint32_t detail_fg = mzt_row_detail(th, selected, is_cur, th->text_muted);
                bool has_number_badge = emit_queue_number_indicator(ui, (uint32_t)rrid, &nb, qt, priority, rq_clip);
                if (is_cur && !has_number_badge) {
                    float isz = 11.0f;
                    emit_playing_eq_glyph(ui, (uint32_t)rrid, ipc,
                                          nb.x + nb.width - isz - 1.0f,
                                          floorf(nb.y + (nb.height - isz) * 0.5f),
                                          isz, th->ok_green, rq_clip);
                } else if (!has_number_badge) {
                    const char *nstr = mzt_arena_printf(ui, "%d", qi + 1);
                    if (mzt_measure_text_w(ui, nstr, STYLE_CAPTION) > nb.width) {
                        /* From row 1000 on, use the margins between the edge and the cover. */
                        nb.x = b.x + 1.0f;
                        nb.width = 32.0f;
                    }
                    mzt_emit_text(ui, (uint32_t)rrid, &nb, nstr, STYLE_CAPTION, detail_fg, false, true, rq_clip);
                }

                float rs_th = b.height - 2.0f;
                if (rs_th > 28.0f) rs_th = 28.0f;
                if (rs_th < 14.0f) rs_th = 14.0f;
                gishur_box thb = {b.x + 34.0f, floorf(b.y + (b.height - rs_th) * 0.5f), rs_th, rs_th,
                                  gishur_attach_idx_invalid(), 0U};
                if (rs_rm != NULL) rs_rm->renders_artwork = true;
                mzt_art_fallback_kind rsfk = emit_cover_art_live(ui, ipc, (uint32_t)rrid, &thb, path,
                                    artk, NULL, NULL, 2.0f, false, rq_clip,
                                    NULL, NULL, NULL);
                if (rs_rm != NULL) rs_rm->fallback_kind = (uint8_t)rsfk;

                if (rat > 0) {
                    const char *rstr = mzt_arena_printf(ui, "%.1f", (double)rat / 20.0);
                    gishur_box db = {b.x + b.width - 46.0f, b.y, 28.0f, b.height, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, (uint32_t)rrid, &db, rstr, STYLE_CAPTION, detail_fg, false, true, rq_clip);
                    mzt_emit_image_xywh(ui, (uint32_t)rrid, MZT_IMG_STAR_FULL,
                                        b.x + b.width - 15.0f, floorf(b.y + (b.height - 10.0f) * 0.5f),
                                        10.0f, 10.0f, 0.0f, th->star_filled, rq_clip);
                }

                gishur_box tb = {b.x + 38.0f + rs_th, b.y, b.width - (86.0f + rs_th), b.height, gishur_attach_idx_invalid(), 0U};
                uint32_t title_fg = qt != NULL && qt->missing ? th->err_text
                    : qt != NULL && qt->route_issue_kind[0] != '\0' ? th->text_muted
                    : (is_cur && !selected) ? th->row_playing_text : th->text_primary;
                mzt_label label = {ID_RS_QUEUE_LIST, COL_KIND_TITLE, occ[0] ? occ : path,
                                   .focused = queue_focused && focus_row == (size_t)qi};
                emit_queue_title(ui, label, (uint32_t)rrid, tb, qt, priority, queue_indicator_title(ui, ipc, qt, title),
                                 is_cur ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, title_fg,
                                 hov && !on_rating, rq_clip);
            }
            mzt_sort_list_cmds_by_layer(ui, rq_cmd_start);
            if (has_rq_vp) {
                if (ui->rs_queue_drag_active && ui->rs_queue_drop_row >= 0) {
                    int draw_drop = ui->rs_queue_drop_row;
                    if (rs_q_sep > 0 && draw_drop > rs_q_sep) draw_drop++;
                    float y = rq_vp.y + (float)((double)draw_drop * rs_q_row_h - ui->rs_queue_scroll_y);
                    y = fmaxf(rq_vp.y + 1.0f, fminf(y, rq_vp.y + rq_vp.height - 2.0f));
                    mzt_emit_fill_xywh(ui, ID_RS_QUEUE_LIST, rq_vp.x + 4.0f, y - 1.0f,
                                       rq_vp.width - 8.0f, 2.5f, 1.0f, th->accent, rq_clip);
                }
                if (rs_footer) emit_queue_more(ui, ipc, &gf, &rq_vp, rq_clip, true, allow_hover);
                emit_overlay_scrollbar(ui, &ui->rs_queue_sb, &rq_vp, ui->rs_queue_scroll_y,
                                       ui->last_rs_queue_max_scroll, (double)rq_vp.height, ID_RS_QUEUE_LIST);
            }
            if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_QUEUE &&
                mzt_find_box_ui(ui, &gf, ID_PANEL_SEARCH_BAR, &b)) {
                emit_panel_search_bar(ui, &b, ipc);
            }
        }

        if (cfg->show_right_track_info && mzt_find_box_ui(ui, &gf, ID_RS_INFO_PANE, &b)) {
            mzt_emit_fill_xywh(ui, ID_RS_INFO_PANE, b.x + 1.0f, b.y, b.width - 1.0f, b.height, 0.0f, th->window_base, 0U);
            mzt_emit_fill_xywh(ui, ID_RS_INFO_PANE, b.x + 1.0f, b.y, b.width - 1.0f, 1.0f, 0.0f, th->hairline_dark, 0U);
            const gishur_box pane = b;
            uint16_t ri_clip = mzt_push_clip(ui, &pane);
            const mzt_track_details *td = ipc->active_details.loaded ? &ipc->active_details : NULL;

            /* Build per-field RGBA from configured opacity (10..100%) */
            uint8_t br = th->is_dark ? 235U : 36U;
            uint32_t ramp[6];
            static const int DEF_OP[6] = {90, 55, 55, 42, 42, 36};
            for (int fi = 0; fi < 6; ++fi) {
                int op = cfg->ti_field_opacity[fi];
                if (op < 10 || op > 100) op = DEF_OP[fi];
                int a = (op * 255 + 50) / 100;
                if (a < 25) a = 25;
                if (a > 255) a = 255;
                ramp[fi] = MZT_RGBA(br, br, br, (uint8_t)a);
            }

            if (mzt_ipc_has_active_track(ipc)) {
                ui->rs_info_navigation = ipc->current_navigation;
                if (ipc->current_path[0] == '/' && td != NULL && td->track.navigation.local_library)
                    ui->rs_info_navigation.local_library = true;
            }
            const mzt_track_navigation *nav = &ui->rs_info_navigation;
            const bool field_link[6] = {
                false, nav->local_library || (nav->artist.key[0] != '\0' && ipc->current_occurrence_id[0] != '\0'),
                nav->local_library || (nav->album.key[0] != '\0' && ipc->current_occurrence_id[0] != '\0'),
                false, false, !service_track(ipc) && ipc->current_path[0] == '/'
            };
            bool ti_center = (strcasecmp(cfg->ti_align, "center") == 0);
            bool ti_right = (strcasecmp(cfg->ti_align, "right") == 0);
            for (int pos = 0; pos < 6; ++pos) {
                int fid = cfg->ti_field_order[pos];
                if (fid < 0 || fid > 5) fid = pos;
                if (!(info_mask & (1U << fid))) continue;
                if (!mzt_find_box_ui(ui, &gf, (uint64_t)(ID_RS_INFO_ROW_BASE + fid), &b)) break;
                int fsz = cfg->ti_field_size[fid];
                uint32_t st_id;
                if (fid == 0) {
                    st_id = (fsz >= 2) ? STYLE_HEADING : ((fsz <= -1) ? STYLE_SMALL_BOLD : STYLE_BODY_BOLD);
                } else if (fsz >= 1) {
                    st_id = STYLE_BODY;
                } else if (fsz <= -1 || fid == 5) {
                    st_id = STYLE_CAPTION;
                } else {
                    st_id = STYLE_SMALL;
                }
                const char *raw_line = info_lines[fid];
                bool is_link = field_link[fid] && raw_line[0] != '\0' && strcmp(raw_line, "-") != 0;
                gishur_box hit = b;
                hit.y = fmaxf(b.y, pane.y);
                hit.height = fminf(b.y + b.height, pane.y + pane.height) - hit.y;
                if (hit.height <= 0) continue;
                if (mzt_hover_hit(ui, &hit, allow_hover)) ui->hover_text = raw_line;
                bool hov = is_link && allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &hit);
                if (is_link) {
                    ui->rs_info_link_boxes[fid] = hit;
                    ui->rs_info_link_valid[fid] = true;
                    if (hov) ui->rs_info_hover_field = fid;
                }
                const uint32_t col = hov ? th->accent : ramp[fid];
                const uint32_t elem = ID_RS_INFO_ROW_BASE + (uint32_t)fid;
                const mzt_label label = playback_label(ipc, (uint32_t)fid, true);
                const char *draw = raw_line;
                if (cfg->ti_overflow_scroll && !ui->system_reduced_motion) {
                    emit_label(ui, label, elem, &b, draw, st_id, col, ti_center, ti_right, ri_clip);
                } else {
                    if (fid == 5 && is_link && mzt_measure_text_w(ui, raw_line, st_id) > b.width)
                        draw = compact_path(ui, raw_line, st_id, b.width);
                    mzt_emit_text(ui, elem, &b, draw, st_id, col, ti_center, ti_right, ri_clip);
                }
                if (hov) {
                    float tw = fminf(b.width, mzt_measure_text_w(ui, draw, st_id));
                    float ux = ti_center ? (b.x + (b.width - tw) * 0.5f) : (ti_right ? (b.x + b.width - tw) : b.x);
                    mzt_emit_fill_xywh(ui, (uint32_t)(ID_RS_INFO_ROW_BASE + fid), ux, b.y + b.height - 1.0f,
                                       tw, 1.0f, 0.0f, th->accent, ri_clip);
                }
            }
        }

        if (cfg->show_right_album_art && mzt_find_box_ui(ui, &gf, ID_RS_ART_PANE, &b)) {
            mzt_emit_fill_xywh(ui, ID_RS_ART_PANE, b.x + 1.0f, b.y, b.width - 1.0f, b.height, 0.0f, th->window_base, 0U);
            mzt_emit_fill_xywh(ui, ID_RS_ART_PANE, b.x + 1.0f, b.y, b.width - 1.0f, 1.0f, 0.0f, th->hairline_dark, 0U);
            uint16_t ra_clip = mzt_push_clip(ui, &b);
            if (mzt_ipc_has_active_track(ipc) && mzt_find_box_ui(ui, &gf, ID_RS_ART_BOX, &b)) {
                float side = b.width < b.height ? b.width : b.height;
                if (side < 64.0f) side = 64.0f;
                gishur_box sq = {
                    floorf(b.x + (b.width - side) * 0.5f),
                    floorf(b.y + (b.height - side) * 0.5f),
                    side, side, gishur_attach_idx_invalid(), 0U
                };
                emit_current_cover_art(ui, ipc, ID_RS_ART_BOX, &sq, ipc->current_path,
                                       ipc->current_artwork_key[0] ? ipc->current_artwork_key : ipc->current_path,
                                       ra_clip);
            }
        }
    }

    /* 5b. Record & draw splitter hover/drag highlights */
    record_and_emit_splitters(ui, &gf);

    /* 5. Transient Bottom Status Bar (docked ONLY while an active long-running job is running) */
    if (show_status_bar && mzt_find_box_ui(ui, &gf, ID_STATUS_BAR, &b)) {
        mzt_emit_fill(ui, ID_STATUS_BAR, &b, 0.0f, th->status_bg, 0U);
        mzt_emit_fill_xywh(ui, ID_STATUS_BAR, b.x, b.y, b.width, 1.0f, 0.0f, th->hairline_dark, 0U);
        const char *job_txt = "Working...";
        double job_prog = -1.0;
        if (ipc->scan_running) {
            job_txt = ipc->scan_text[0] != '\0' ? ipc->scan_text : "Scanning library...";
            job_prog = ipc->scan_progress;
        } else if (ipc->backfill_running) {
            job_txt = ipc->backfill_text[0] != '\0' ? ipc->backfill_text : "Backfilling metadata...";
            job_prog = ipc->backfill_progress;
        } else if (ipc->analysis_running) {
            job_txt = ipc->analysis_text[0] != '\0' ? ipc->analysis_text : "Analyzing audio...";
            job_prog = ipc->analysis_progress;
        }
        if (mzt_find_box_ui(ui, &gf, ID_STATUS_LEFT, &b)) {
            mzt_emit_fill_xywh(ui, ID_STATUS_LEFT, b.x, floorf(b.y + (b.height - 7.0f) * 0.5f),
                               7.0f, 7.0f, 3.5f, th->accent, 0U);
            gishur_box tb = {b.x + 13.0f, b.y, b.width - 13.0f, b.height, gishur_attach_idx_invalid(), 0U};
            if (ui->view == MZT_VIEW_FILES) {
                const char *files_txt = mzt_files_status_text(ui, ipc);
                if (files_txt != NULL && files_txt[0] != '\0')
                    job_txt = mzt_arena_printf(ui, "%s  |  %s", job_txt, files_txt);
            }
            mzt_emit_text(ui, ID_STATUS_LEFT, &tb, job_txt, STYLE_CAPTION, th->text_primary, false, false, 0U);
        }
        if (mzt_find_box_ui(ui, &gf, ID_STATUS_BACKEND, &b)) {
            float bar_w = b.width - 44.0f;
            if (bar_w > 30.0f) {
                float by = floorf(b.y + (b.height - 6.0f) * 0.5f);
                mzt_emit_fill_xywh(ui, ID_STATUS_BACKEND, b.x, by, bar_w, 6.0f, 3.0f, th->slider_trough, 0U);
                double p = job_prog;
                if (p < 0.0) p = 0.35; /* indeterminate activity pulse */
                if (p > 1.0) p = 1.0;
                mzt_emit_fill_xywh(ui, ID_STATUS_BACKEND, b.x, by, bar_w * (float)p, 6.0f, 3.0f, th->accent, 0U);
            }
            const char *pct = (job_prog >= 0.0 && job_prog <= 1.0)
                ? mzt_arena_printf(ui, "%d%%", (int)lround(job_prog * 100.0))
                : "...";
            gishur_box pb_lbl = {b.x + b.width - 38.0f, b.y, 38.0f, b.height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_STATUS_BACKEND, &pb_lbl, pct, STYLE_CAPTION, th->text_secondary, false, true, 0U);
        }
    }

    ui->dsd_drawn_id = 0ULL;
    ui->dsd_seconds_drawn = dsd_seconds;
    ui->output_warning_box = (gishur_box){0};
    memset(ui->read_retry_boxes, 0, sizeof(ui->read_retry_boxes));
    memset(ui->read_dismiss_boxes, 0, sizeof(ui->read_dismiss_boxes));
    if (dsd_seconds > 0 && mzt_find_box_ui(ui, &gf, ID_S3D_DSD, &b)) {
        ui->dsd_drawn_id = ipc->dsd_prompt_id;
        const char *prompt = mzt_arena_printf(ui, "Take over %s (%ds)", ipc->dsd_device, dsd_seconds);
        emit_status_strip(ui, ID_S3D_DSD, &b, prompt, 176.0f, th->status_warn);
        if (mzt_hover_hit(ui, &b, allow_hover)) ui->hover_text = prompt;
        ui->dsd_accept_box = status_action(&b, 80.0f, 88.0f);
        ui->dsd_decline_box = status_action(&b, 8.0f, 66.0f);
        mzt_emit_kv_button(ui, ID_S3D_DSD, &ui->dsd_accept_box, "Take Over", true, false,
                           allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ui->dsd_accept_box), 0U);
        mzt_emit_kv_button(ui, ID_S3D_DSD, &ui->dsd_decline_box, "Decline", false, false,
                           allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ui->dsd_decline_box), 0U);
    }
    if (output_warning && mzt_find_box_ui(ui, &gf, ID_S3D_OUTPUT, &b)) {
        ui->output_warning_box = b;
        const bool hover = allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
        emit_status_strip(ui, ID_S3D_OUTPUT, &b, ipc->output_warning, 106.0f, th->status_warn);
        gishur_box button = status_action(&b, 8.0f, 92.0f);
        mzt_emit_kv_button(ui, ID_S3D_OUTPUT, &button, "Audio Output", false, false, hover, 0U);
        if (mzt_hover_hit(ui, &b, allow_hover)) {
            ui->hover_text = mzt_arena_printf(ui, "%s\nOpen the playback profile to change the output.", ipc->output_warning);
        }
    }
    if (stalled && mzt_find_box_ui(ui, &gf, ID_S3D_STALL, &b)) {
        const char *notice = mzt_arena_printf(ui, "Playback stalled: %s", ipc->stall_message);
        emit_status_strip(ui, ID_S3D_STALL, &b, notice, 0.0f, th->status_warn);
        if (mzt_hover_hit(ui, &b, allow_hover)) ui->hover_text = notice;
    }
    ui->report_warning_box = (gishur_box){0};
    if (catalogue_notice != NULL && mzt_find_box_ui(ui, &gf, ID_S3D_CATALOGUE, &b)) {
        const bool reports = catalogue_ext && catalogue_ext->report_warnings > 0;
        emit_status_strip(ui, ID_S3D_CATALOGUE, &b, catalogue_notice, reports ? 132.0f : 0.0f, th->status_warn);
        if (reports) {
            ui->report_warning_box = b;
            snprintf(ui->report_warning_id, sizeof(ui->report_warning_id), "%s", catalogue_ext->id);
            const gishur_box manage = status_action(&b, 8.0f, 120.0f);
            mzt_emit_kv_button(ui, ID_S3D_CATALOGUE, &manage, "Manage reports", false, false,
                               allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), 0U);
        }
        if (mzt_hover_hit(ui, &b, allow_hover)) {
            ui->hover_text = catalogue_state_tooltip(ui, ipc, catalogue_ext, catalogue_notice);
        }
    }
    for (unsigned i = 1U; failed_reads != 0U && i < MZT_READ_SCOPE_COUNT; ++i) {
        if ((failed_reads & READ_SCOPE_BIT(i)) != 0U && mzt_find_box_ui(ui, &gf, ID_S3D_READ_BASE + i, &b)) {
            emit_read_failure_banner(ui, &ipc->read_failures[i], i, &b, allow_hover);
        }
    }

    /* 6. Floating Popovers, Dropdown Menus & Active Modular Dialog (drawn over main workspace) */
    if (no_sheet) {
        emit_floating_popovers(ui, &gf, ipc, active_tr, vw, vh);
        if (ui->dlg.active != MZT_DLG_NONE) {
            mzt_dialogs_emit(ui, ipc, vw, vh);
        }
    }

    if (no_sheet) {
        emit_hover_tooltip(ui, vw, vh);
        if (ui->drop.collecting || ui->drop_notice) emit_status_notice_toast(ui, ipc, vw, vh);
    }
    memset(out_frame, 0, sizeof(*out_frame));
    out_frame->commands = ui->cmds;
    out_frame->count = ui->cmd_count;
    out_frame->clips = ui->clips;
    out_frame->clip_count = ui->clip_count;
    out_frame->clear = th->window_base;
    ui->marquees.count = ui->marquees.seen;
    ui->marquees.tapped = false;
    if (ui->marquees.tap_id) {
        size_t i = 0;
        while (i < ui->marquees.count && ui->marquees.runs[i].content_id != ui->marquees.tap_id) ++i;
        if (i == ui->marquees.count) ui->marquees.tap_id = 0;
    }
    mzt_skel_end_frame(ui, ipc);

    if (ui->active_sheet == MZT_SHEET_NONE) {
        ui->has_sheet_gframe = false;
    } else {
        mzt_ui_build_sheet_overlay(ui, ipc, vw, vh, out_frame);
        out_frame->clip_count = ui->clip_count;
        emit_hover_tooltip(ui, vw, vh);
        if (ui->drop.collecting || ui->drop_notice) emit_status_notice_toast(ui, ipc, vw, vh);
    }
    if (ui->tray_prompt_until) emit_tray_prompt(ui, vw, vh);
    out_frame->count = ui->cmd_count;
    return true;
}
