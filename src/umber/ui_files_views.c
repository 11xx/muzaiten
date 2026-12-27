#include "ui_files.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static const char *const OFFLINE_LINES[2] = {"Folder unavailable.", "Showing what the library remembers."};

static bool in_view(const gishur_box *b, const gishur_box *vp) {
    return b->y + b->height > vp->y && b->y < vp->y + vp->height &&
           b->x + b->width > vp->x && b->x < vp->x + vp->width;
}

static void hover_path(mzt_ui *ui, const gishur_box *b, const gishur_box *vp, bool allow_hover, const char *path) {
    if (mzt_files_hovered(ui, b, vp, allow_hover) && mzt_hover_hit(ui, b, true)) {
        ui->hover_text = mzt_arena_printf(ui, "%s", path);
    }
}

/* First and one past the last row that a scrolled run of equal rows shows. */
static void visible_range(float top, float row_h, int count, const gishur_box *vp, int *from, int *to) {
    double lo = floor((double)(vp->y - top) / (double)row_h);
    double hi = ceil((double)(vp->y + vp->height - top) / (double)row_h);
    if (lo < 0.0) lo = 0.0;
    if (hi < 0.0) hi = 0.0;
    *from = lo < (double)count ? (int)lo : count;
    *to = hi < (double)count ? (int)hi : count;
}

/* Moves a scroll offset as little as needed to show a span of the content. The
 * scroll area clamps the result. */
static void reveal_span(mzt_ui *ui, int id, double at, double size, double page) {
    double *pos = &ui->files_x.scroll[id];
    if (at < *pos || size > page) *pos = at;
    else if (at + size > *pos + page) *pos = at + size - page;
}

/* Row to scroll to, once: -1 without a request or while the place in the folder
 * is still being restored. */
static int take_focus(mzt_ui *ui) {
    if (!ui->files_x.reveal_focus || ui->files_restore_pending) return -1;
    ui->files_x.reveal_focus = false;
    int row = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    return row < ui->files_entry_count ? row : -1;
}

static void emit_centered_note(mzt_ui *ui, uint32_t elem, const gishur_box *b, const char *text, uint16_t clip) {
    gishur_box line = mzt_files_box(b->x + 10.0f, b->y + 16.0f, b->width - 20.0f, 20.0f);
    mzt_emit_text(ui, elem, &line, text, STYLE_SMALL, ui->theme->text_muted, true, false, clip);
}

static bool current_offline(const mzt_ui *ui, const mzt_ipc *ipc) {
    const mzt_files_listing *list = mzt_files_listing_of(ui, ipc, ui->files_current_path);
    return list != NULL && list->offline;
}

bool mzt_files_has_note(const mzt_ui *ui) {
    return ui->view == MZT_VIEW_FILES && ui->layout.files_layout == MZT_FILES_LAYOUT_PLACES &&
           current_offline(ui, ui->files_ipc);
}

void mzt_files_build_note(mzt_ui *ui, const gishur_box *b) {
    gishur_box line = mzt_files_box(b->x + 16.0f, b->y, b->width - 32.0f, b->height);
    mzt_emit_fill(ui, ID_FILES_NOTE, b, 0.0f, ui->theme->info_bg, 0U);
    mzt_emit_text(ui, ID_FILES_NOTE, &line, mzt_arena_printf(ui, "%s %s", OFFLINE_LINES[0], OFFLINE_LINES[1]),
                  STYLE_SMALL, ui->theme->info_text, false, false, 0U);
}

/* ==================== Tree ==================== */

enum { TREE_WANT_MAX = 8, TREE_DEPTH_MAX = 64, TREE_SKEL_ROWS = 2 };

typedef struct tree_walk {
    mzt_ui *ui;
    const mzt_ipc *ipc;
    const gishur_box *vp;
    float top;
    int row;
    int current_row; /* -1 until the current folder is met */
    bool draw;
    bool allow_hover;
    bool pending;
    uint16_t clip;
    float fade;
    int want_count;
    const char *want[TREE_WANT_MAX]; /* arena text, requested once the walk is over */
} tree_walk;

static gishur_box tree_row_box(const tree_walk *w) {
    return mzt_files_box(w->vp->x + 6.0f, w->top + (float)w->row * (float)MZT_FILES_TREE_ROW_H,
                         w->vp->width - 12.0f, (float)MZT_FILES_TREE_ROW_H);
}

static float tree_indent(const tree_walk *w, int depth) {
    return fminf(6.0f + (float)depth * 15.0f, w->vp->width * 0.55f);
}

static void tree_emit_row(tree_walk *w, const gishur_box *row, const char *path, const char *label,
                          int depth, bool expanded, bool leaf) {
    mzt_ui *ui = w->ui;
    const mzt_theme *th = ui->theme;
    bool current = w->row == w->current_row;
    if (current || mzt_files_hovered(ui, row, w->vp, w->allow_hover)) {
        mzt_emit_fill(ui, ID_FILES_SIDE, row, 5.0f, current ? th->tab_active_bg : th->row_hover, w->clip);
    }
    float x = row->x + tree_indent(w, depth);
    float cy = row->y + row->height * 0.5f;
    (void)mzt_files_hit_add_in(ui, row, w->vp, MZT_FILES_HIT_TREE_OPEN, w->row, true, path, NULL);
    hover_path(ui, row, w->vp, w->allow_hover, path);
    if (!leaf) {
        gishur_box toggle = mzt_files_box(x - 4.0f, row->y, 18.0f, row->height);
        mzt_emit_image_xywh(ui, ID_FILES_SIDE, expanded ? MZT_IMG_TRI_DOWN : MZT_IMG_TRI_RIGHT,
                            x, floorf(cy - 4.5f), 9.0f, 9.0f, 0.0f, th->text_muted, w->clip);
        (void)mzt_files_hit_add_in(ui, &toggle, w->vp, MZT_FILES_HIT_TREE_TOGGLE, w->row, true, path, NULL);
    }
    mzt_emit_image_xywh(ui, ID_FILES_SIDE, MZT_IMG_FOLDER_FILLED, x + 15.0f, floorf(cy - 7.0f), 14.0f, 14.0f,
                        0.0f, th->folder_blue, w->clip);
    gishur_box text = mzt_files_box(x + 35.0f, row->y, row->x + row->width - x - 41.0f, row->height);
    mzt_emit_text(ui, ID_FILES_SIDE, &text, label, current ? STYLE_SMALL_SEMIBOLD : STYLE_SMALL_MEDIUM,
                  th->text_primary, false, false, w->clip);
}

static void tree_note(tree_walk *w, int depth, const char *text) {
    gishur_box row = tree_row_box(w);
    if (w->draw && in_view(&row, w->vp)) {
        float x = row.x + tree_indent(w, depth) + 15.0f;
        gishur_box line = mzt_files_box(x, row.y, row.x + row.width - x - 6.0f, row.height);
        mzt_emit_text(w->ui, ID_FILES_SIDE, &line, text, STYLE_CAPTION, w->ui->theme->text_muted,
                      false, false, w->clip);
    }
    w->row++;
}

static void tree_visit(tree_walk *w, const char *path, const char *label, int depth) {
    mzt_ui *ui = w->ui;
    bool expanded = mzt_files_tree_is_expanded(ui, path);
    gishur_box row = tree_row_box(w);
    bool shown = w->draw && in_view(&row, w->vp);
    if (!w->draw && w->current_row < 0 && strcmp(path, ui->files_current_path) == 0) w->current_row = w->row;
    const mzt_files_listing *list = expanded || shown ? mzt_files_listing_of(ui, w->ipc, path) : NULL;
    if (shown) {
        /* Entries are ordered folders first, so the first one tells whether any folder is inside. */
        bool leaf = list != NULL && list->complete && !list->failed &&
                    (list->count == 0U || !list->entries[0].is_dir);
        tree_emit_row(w, &row, path, label, depth, expanded, leaf);
    }
    w->row++;
    if (!expanded || depth >= TREE_DEPTH_MAX) return;
    if (list == NULL && mzt_ipc_get_state(w->ipc)->conn == MZT_CONN_DEMO) return;

    if (list == NULL || (list->count == 0U && !list->complete && !list->failed)) {
        w->pending = true;
        if (!w->draw && w->want_count < (int)TREE_WANT_MAX) {
            w->want[w->want_count++] = mzt_arena_printf(ui, "%s", path);
        }
        for (int i = 0; i < (int)TREE_SKEL_ROWS; ++i) {
            gishur_box bar = tree_row_box(w);
            if (w->draw && in_view(&bar, w->vp)) {
                float x = bar.x + tree_indent(w, depth + 1) + 15.0f;
                mzt_emit_skel_bar(ui, ID_FILES_SIDE, x, bar.y + 8.0f,
                                  mzt_skel_col_width(w->row, COL_KIND_ARTIST, bar.x + bar.width - x), 8.0f,
                                  w->fade, w->clip);
            }
            w->row++;
        }
        return;
    }
    if (list->failed && list->count == 0U) {
        tree_note(w, depth + 1, "Could not read this folder");
        return;
    }
    for (size_t i = 0U; i < list->count && list->entries[i].is_dir; ++i) {
        tree_visit(w, list->entries[i].full_path, list->entries[i].name, depth + 1);
    }
}

static void tree_visit_roots(tree_walk *w, const char *const *roots, int count, const char *home) {
    w->row = 0;
    for (int i = 0; i < count; ++i) {
        bool is_home = home != NULL && strcmp(roots[i], home) == 0;
        tree_visit(w, roots[i], is_home ? "Home" : mzt_files_label(roots[i]), 0);
    }
}

void mzt_files_build_tree(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover) {
    if (ui == NULL || b == NULL || b->width < 40.0f || b->height < 20.0f) return;
    const mzt_theme *th = ui->theme;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_files_explorer *x = &ui->files_x;
    mzt_emit_fill(ui, ID_FILES_SIDE, b, 0.0f, th->popup_bg, 0U);
    mzt_emit_fill_xywh(ui, ID_FILES_SIDE, b->x + b->width - 1.0f, b->y, 1.0f, b->height, 0.0f,
                       th->hairline_dark, 0U);

    const char *roots[128];
    int root_count = mzt_files_root_list(ui, st, roots, 128);
    const char *home = st != NULL && st->files_home_dir[0] == '/' ? st->files_home_dir : NULL;

    if (x->reveal_tree) {
        size_t ends[TREE_DEPTH_MAX];
        int n = mzt_files_chain(ui, st, ui->files_current_path, ends, TREE_DEPTH_MAX);
        for (int i = 0; i + 1 < n; ++i) {
            mzt_files_tree_set_expanded(ui, mzt_arena_printf(ui, "%.*s", (int)ends[i], ui->files_current_path), true);
        }
    }

    /* The first walk measures the tree and finds the current folder, the second draws. */
    tree_walk walk = {
        .ui = ui, .ipc = ipc, .vp = b, .top = b->y, .current_row = -1,
        .allow_hover = allow_hover, .fade = 0.0f,
    };
    tree_visit_roots(&walk, roots, root_count, home);
    const double row_h = (double)MZT_FILES_TREE_ROW_H;
    double content = 16.0 + (double)walk.row * row_h;
    if (x->reveal_tree && walk.current_row >= 0) {
        double at = 8.0 + (double)walk.current_row * row_h;
        double *pos = &x->scroll[MZT_FILES_SCROLL_SIDE];
        if (at < *pos + row_h) *pos = at - row_h;
        else if (at + row_h * 2.0 > *pos + (double)b->height) *pos = at + row_h * 2.0 - (double)b->height;
        x->reveal_tree = false;
    } else if (x->reveal_tree && !walk.pending) {
        x->reveal_tree = false;
    }
    double scroll = mzt_files_scroll_area(ui, MZT_FILES_SCROLL_SIDE, b, content, (double)b->height);

    walk.draw = true;
    walk.top = floorf(b->y + 8.0f - (float)scroll);
    walk.clip = mzt_push_clip(ui, b);
    if (walk.pending) walk.fade = mzt_skel_local_fade(ui, UINT64_C(0xF11E000000000002));
    tree_visit_roots(&walk, roots, root_count, home);
    mzt_files_scroll_thumb(ui, MZT_FILES_SCROLL_SIDE, b, ID_FILES_SIDE, walk.clip);

    /* A request may change the cache, so none is made while a listing is borrowed. */
    for (int i = 0; i < walk.want_count; ++i) {
        mzt_ipc_files_want(ipc, walk.want[i], mzt_files_wants_other(ui), false, mzt_files_now(ui));
    }
}

/* ==================== Columns ==================== */

enum { COLUMN_CAP = MZT_FILES_SCROLL_COUNT - MZT_FILES_SCROLL_COLUMN_0 };

static const float COLUMN_W = 220.0f;
static const float COLUMN_LAST_W = 240.0f;
static const float PREVIEW_MIN_W = 260.0f;

typedef struct column_rows {
    const mzt_file_entry *entries;
    int count;
    const char *dir;  /* folder the rows belong to */
    const char *next; /* child folder on the path, or NULL in the last column */
    bool last;
} column_rows;

static void column_emit_row(mzt_ui *ui, const mzt_ipc_state *st, const column_rows *c, int i,
                            const gishur_box *row, const gishur_box *vp, bool allow_hover, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    const mzt_file_entry *e = &c->entries[i];
    bool on_path = c->next != NULL && strcmp(e->full_path, c->next) == 0;
    bool selected = c->last && mzt_sel_contains(ui, i);
    bool hov = mzt_files_hovered(ui, row, vp, allow_hover);
    if (selected || on_path || hov) {
        uint32_t bg = selected ? th->accent : (on_path ? th->btn_pressed : th->row_hover);
        mzt_emit_fill(ui, ID_FILES_CANVAS, row, 0.0f, bg, clip);
    }
    if (c->last && ui->focused_row == i && ui->selected_row_count > 1) {
        mzt_emit_border(ui, ID_FILES_CANVAS, row, 0.0f, 1.0f, selected ? th->text_on_accent : th->accent, clip);
    }
    float cy = row->y + row->height * 0.5f;
    mzt_files_emit_entry_icon(ui, st, ID_FILES_CANVAS, e, row->x + 10.0f, cy, selected, clip);
    bool dim = e->unavailable || (!e->is_dir && !e->is_audio);
    uint32_t col = selected ? th->text_on_accent : (dim ? th->text_muted : th->text_primary);
    float tail = 10.0f;
    if (e->is_dir) {
        tail = 24.0f;
        mzt_emit_image_xywh(ui, ID_FILES_CANVAS, MZT_IMG_CHEVRON_RIGHT, row->x + row->width - 17.0f,
                            floorf(cy - 4.0f), 8.0f, 8.0f, 0.0f, selected ? th->text_on_accent : th->text_muted, clip);
    }
    gishur_box text = mzt_files_box(row->x + 32.0f, row->y, row->width - 32.0f - tail, row->height);
    mzt_emit_text(ui, ID_FILES_CANVAS, &text, e->name, STYLE_SMALL_MEDIUM, col, false, false, clip);
    if (hov && mzt_measure_text_w(ui, e->name, STYLE_SMALL_MEDIUM) > text.width) {
        hover_path(ui, row, vp, allow_hover, e->name);
    }
    (void)mzt_files_hit_add_in(ui, row, vp, MZT_FILES_HIT_COLUMN_ROW, i, e->is_dir, e->full_path, c->dir);
}

static void column_skeleton(mzt_ui *ui, const gishur_box *col, float fade, uint16_t clip) {
    const float row_h = (float)MZT_FILES_ROW_H;
    int rows = (int)(col->height / row_h);
    if (rows > 12) rows = 12;
    for (int i = 0; i < rows; ++i) {
        float y = col->y + (float)MZT_FILES_COLUMN_PAD + (float)i * row_h;
        mzt_emit_skel_bar(ui, ID_FILES_CANVAS, col->x + 10.0f, y + 6.0f, 14.0f, 14.0f, fade, clip);
        mzt_emit_skel_bar(ui, ID_FILES_CANVAS, col->x + 32.0f, y + 9.0f,
                          mzt_skel_col_width(i, COL_KIND_ARTIST, col->width - 32.0f), 8.0f, fade, clip);
    }
}

static void build_column(mzt_ui *ui, const mzt_ipc_state *st, const column_rows *c, int id,
                         const gishur_box *col, const gishur_box *strip, bool reveal, bool offline,
                         bool allow_hover) {
    const mzt_theme *th = ui->theme;
    const float row_h = (float)MZT_FILES_ROW_H;
    const float pad = (float)MZT_FILES_COLUMN_PAD;
    float x0 = fmaxf(col->x, strip->x);
    float x1 = fminf(col->x + col->width, strip->x + strip->width);
    gishur_box vp = mzt_files_box(x0, col->y, x1 - x0, col->height);
    if (offline) {
        uint16_t note_clip = mzt_push_clip(ui, &vp);
        gishur_box note = mzt_files_box(col->x, col->y, col->width - 1.0f, 38.0f);
        mzt_emit_fill(ui, ID_FILES_CANVAS, &note, 0.0f, th->info_bg, note_clip);
        for (int i = 0; i < 2; ++i) {
            gishur_box line = mzt_files_box(note.x + 10.0f, note.y + 4.0f + (float)i * 15.0f, note.width - 14.0f, 15.0f);
            mzt_emit_text(ui, ID_FILES_CANVAS, &line, OFFLINE_LINES[i], STYLE_CAPTION, th->info_text,
                          false, false, note_clip);
        }
        vp.y += 38.0f;
        vp.height = fmaxf(vp.height - 38.0f, 0.0f);
    }
    if (vp.width <= 0.0f || vp.height <= 0.0f) return;

    if (reveal && c->next != NULL) {
        for (int i = 0; i < c->count; ++i) {
            if (strcmp(c->entries[i].full_path, c->next) != 0) continue;
            reveal_span(ui, id, (double)pad + (double)i * (double)row_h, (double)row_h, (double)vp.height);
            break;
        }
    }
    int focus = c->last ? take_focus(ui) : -1;
    if (focus >= 0) reveal_span(ui, id, (double)pad + (double)focus * (double)row_h, (double)row_h, (double)vp.height);
    double content = (double)pad * 2.0 + (double)c->count * (double)row_h;
    double scroll = mzt_files_scroll_area(ui, id, &vp, content, (double)vp.height);
    uint16_t clip = mzt_push_clip(ui, &vp);
    float top = floorf(vp.y + pad - (float)scroll);
    int from = 0, to = 0;
    visible_range(top, row_h, c->count, &vp, &from, &to);
    for (int i = from; i < to; ++i) {
        gishur_box row = mzt_files_box(col->x, top + (float)i * row_h, col->width - 1.0f, row_h);
        column_emit_row(ui, st, c, i, &row, &vp, allow_hover, clip);
    }
    gishur_box bar = mzt_files_box(col->x, vp.y, col->width - 1.0f, vp.height);
    if (bar.x + bar.width <= strip->x + strip->width) mzt_files_scroll_thumb(ui, id, &bar, ID_FILES_CANVAS, clip);
}

void mzt_files_build_columns(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover) {
    if (ui == NULL || b == NULL || b->width < 40.0f || b->height < 20.0f) return;
    const mzt_theme *th = ui->theme;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_files_explorer *x = &ui->files_x;
    mzt_emit_fill(ui, ID_FILES_CANVAS, b, 0.0f, th->surface_content, 0U);

    const char *path = ui->files_current_path;
    size_t ends[COLUMN_CAP];
    const char *dirs[COLUMN_CAP] = {0};
    int n = mzt_files_chain(ui, st, path, ends, COLUMN_CAP);
    if (n <= 0) return;
    if (n > 1 && st != NULL && st->conn == MZT_CONN_DEMO) {
        /* The demo holds rows for the open folder only. */
        ends[0] = ends[n - 1];
        n = 1;
    }
    if (x->reset_column) {
        x->scroll[MZT_FILES_SCROLL_COLUMN_0 + n - 1] = 0.0;
        x->reset_column = false;
    }
    bool other = mzt_files_wants_other(ui);
    double now = mzt_files_now(ui);
    /* Every request precedes the first borrowed listing. */
    for (int i = 0; i < n; ++i) {
        dirs[i] = mzt_arena_printf(ui, "%.*s", (int)ends[i], path);
        if (ipc != NULL && i + 1 < n && dirs[i][0] == '/') mzt_ipc_files_want(ipc, dirs[i], other, true, now);
    }

    float total = (float)(n - 1) * COLUMN_W + COLUMN_LAST_W;
    float strip_w = fminf(total, b->width);
    if (b->width - PREVIEW_MIN_W >= fminf(total, COLUMN_W + COLUMN_LAST_W)) {
        strip_w = fminf(total, b->width - PREVIEW_MIN_W);
    }
    gishur_box strip = mzt_files_box(b->x, b->y, strip_w, b->height);
    if (x->reveal_columns || (x->reveal_focus && !ui->files_restore_pending))
        x->scroll[MZT_FILES_SCROLL_COLUMNS] = (double)total;
    float offset = floorf((float)mzt_files_scroll_area(ui, MZT_FILES_SCROLL_COLUMNS, &strip,
                                                       (double)total, (double)strip_w));

    mzt_files_state state = mzt_files_current_state(ui, ipc);
    bool offline = current_offline(ui, ipc);
    bool settled = state != MZT_FILES_STATE_WAIT;
    uint16_t strip_clip = mzt_push_clip(ui, &strip);
    for (int i = 0; i < n; ++i) {
        bool last = i == n - 1;
        gishur_box col = mzt_files_box(strip.x - offset + (float)i * COLUMN_W, strip.y,
                                       last ? COLUMN_LAST_W : COLUMN_W, strip.height);
        column_rows rows = {.dir = dirs[i], .next = last ? NULL : dirs[i + 1], .last = last};
        mzt_files_state here = state;
        if (last) {
            if (state == MZT_FILES_STATE_READY) {
                rows.entries = ui->files_entries;
                rows.count = ui->files_entry_count;
            }
        } else {
            const mzt_files_listing *list = mzt_files_listing_of(ui, ipc, dirs[i]);
            here = MZT_FILES_STATE_WAIT;
            if (list != NULL && list->count > 0U) {
                here = MZT_FILES_STATE_READY;
                rows.entries = list->entries;
                rows.count = (int)list->count;
            } else if (list != NULL && list->failed) {
                here = MZT_FILES_STATE_FAILED;
            } else if (list != NULL && list->complete) {
                here = MZT_FILES_STATE_EMPTY;
            }
            if (here == MZT_FILES_STATE_WAIT) settled = false;
        }
        if (!in_view(&col, &strip)) continue;
        mzt_emit_fill_xywh(ui, ID_FILES_CANVAS, col.x + col.width - 1.0f, col.y, 1.0f, col.height, 0.0f,
                           th->hairline_dark, strip_clip);
        if (here == MZT_FILES_STATE_READY) {
            build_column(ui, st, &rows, (int)MZT_FILES_SCROLL_COLUMN_0 + i, &col, &strip, x->reveal_columns,
                         last && offline, allow_hover);
        } else if (here == MZT_FILES_STATE_WAIT) {
            column_skeleton(ui, &col, mzt_skel_local_fade(ui, UINT64_C(0xF11E000000000003)), strip_clip);
        } else {
            emit_centered_note(ui, ID_FILES_CANVAS, &col, mzt_files_state_text(here), strip_clip);
        }
    }
    if (settled) {
        x->reveal_columns = false;
        /* Nothing is left to reveal once the folder is known to have no rows. */
        if (ui->files_entry_count == 0 && !ui->files_restore_pending) x->reveal_focus = false;
    }
    mzt_files_scroll_thumb(ui, MZT_FILES_SCROLL_COLUMNS, &strip, ID_FILES_CANVAS, strip_clip);

    gishur_box rest = mzt_files_box(b->x + strip_w, b->y, b->width - strip_w, b->height);
    if (rest.width >= PREVIEW_MIN_W) mzt_files_build_preview(ui, ipc, &rest, allow_hover);
}

/* ==================== Tiles ==================== */

static const float TILE_IDEAL_W = 150.0f;
static const float TILES_NOTE_H = 28.0f;
static const float TILES_SECTION_H = 32.0f;

int mzt_files_tiles_per_row(const mzt_ui *ui, float width) {
    (void)ui;
    const float gap = (float)MZT_FILES_TILE_GAP;
    float usable = width - (float)MZT_FILES_TILE_PAD * 2.0f + gap;
    int n = (int)floorf(usable / (TILE_IDEAL_W + gap));
    return n > 1 ? n : 1;
}

/* Index of the first entry whose kind differs from the first one. Sorting keeps
 * folders and files in two runs, in either order. */
static int first_run_length(const mzt_file_entry *entries, int count) {
    if (count <= 0) return 0;
    bool kind = entries[0].is_dir;
    int lo = 1;
    int hi = count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (entries[mid].is_dir == kind) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

mzt_files_spans mzt_files_entry_spans(const mzt_ui *ui) {
    const int total = ui->files_entry_count;
    if (total <= 0) return (mzt_files_spans){0};
    const int run = first_run_length(ui->files_entries, total);
    return ui->files_entries[0].is_dir
        ? (mzt_files_spans){.dir_count = run, .file_from = run, .file_count = total - run}
        : (mzt_files_spans){.dir_from = run, .dir_count = total - run, .file_count = run};
}

static void emit_folder_tile(mzt_ui *ui, mzt_ipc *ipc, int row, const gishur_box *tile, const gishur_box *vp,
                             bool allow_hover, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    const mzt_file_entry *e = &ui->files_entries[row];
    gishur_box halo = mzt_files_box(tile->x - 7.0f, tile->y - 7.0f, tile->width + 14.0f, tile->height + 9.0f);
    bool selected = mzt_sel_contains(ui, row);
    if (selected || mzt_files_hovered(ui, tile, vp, allow_hover)) {
        mzt_emit_fill(ui, ID_FILES_CANVAS, &halo, 5.0f, selected ? th->album_card_selected : th->row_hover, clip);
    }
    if (ui->focused_row == row && ui->selected_row_count > 1) {
        mzt_emit_border(ui, ID_FILES_CANVAS, &halo, 5.0f, 1.0f, th->accent, clip);
    }
    gishur_box cover = mzt_files_box(tile->x, tile->y, tile->width, tile->width);
    mzt_files_emit_cover(ui, ipc, ID_FILES_CANVAS, &cover, e->cover_path, 4.0f, clip);
    gishur_box name = mzt_files_box(tile->x, tile->y + tile->width + 5.0f, tile->width, 19.0f);
    mzt_emit_text(ui, ID_FILES_CANVAS, &name, e->name, STYLE_SMALL_SEMIBOLD,
                  e->unavailable ? th->text_muted : th->text_primary, false, false, clip);
    if (e->track_count >= 0) {
        const char *count = e->track_count == 0 ? "No tracks"
            : mzt_arena_printf(ui, "%d %s", e->track_count, e->track_count == 1 ? "track" : "tracks");
        gishur_box line = mzt_files_box(tile->x, name.y + 19.0f, tile->width, 16.0f);
        mzt_emit_text(ui, ID_FILES_CANVAS, &line, count, STYLE_CAPTION, th->text_muted, false, false, clip);
    }
    (void)mzt_files_hit_add_in(ui, tile, vp, MZT_FILES_HIT_TILE, row, true, e->full_path, NULL);
    hover_path(ui, tile, vp, allow_hover, e->full_path);
}

static void emit_file_row(mzt_ui *ui, const mzt_ipc_state *st, int row, int slot, const gishur_box *line,
                          const gishur_box *vp, bool allow_hover, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    const mzt_file_entry *e = &ui->files_entries[row];
    const float pad = (float)MZT_FILES_TILE_PAD;
    bool selected = mzt_sel_contains(ui, row);
    bool hov = mzt_files_hovered(ui, line, vp, allow_hover);
    if (selected || hov || (slot & 1) != 0) {
        mzt_emit_fill(ui, ID_FILES_CANVAS, line, 0.0f,
                      selected ? th->accent : (hov ? th->row_hover : th->row_alt), clip);
    }
    if (ui->focused_row == row && ui->selected_row_count > 1) {
        mzt_emit_border(ui, ID_FILES_CANVAS, line, 0.0f, 1.0f, selected ? th->text_on_accent : th->accent, clip);
    }
    mzt_files_emit_entry_icon(ui, st, ID_FILES_CANVAS, e, line->x + pad, line->y + line->height * 0.5f, selected, clip);
    bool dim = !e->is_audio || e->unavailable;
    uint32_t name_col = selected ? th->text_on_accent : (dim ? th->text_muted : th->text_primary);
    uint32_t fact_col = selected ? th->text_on_accent : th->text_muted;
    float right = line->x + line->width - pad;
    float name_x = line->x + pad + 22.0f;
    char size[24];
    mzt_format_bytes(e->size_bytes, size);
    gishur_box size_box = mzt_files_box(right - 74.0f, line->y, 74.0f, line->height);
    mzt_emit_text(ui, ID_FILES_CANVAS, &size_box, size, STYLE_MONO, fact_col, false, true, clip);
    if (e->is_audio && e->duration_sec > 0.0) {
        char length[32];
        mzt_format_duration(e->duration_sec, length);
        gishur_box len_box = mzt_files_box(right - 150.0f, line->y, 66.0f, line->height);
        mzt_emit_text(ui, ID_FILES_CANVAS, &len_box, length, STYLE_MONO, fact_col, false, true, clip);
    }
    gishur_box name = mzt_files_box(name_x, line->y, right - 160.0f - name_x, line->height);
    mzt_emit_text(ui, ID_FILES_CANVAS, &name, e->name, STYLE_SMALL_MEDIUM, name_col, false, false, clip);
    (void)mzt_files_hit_add_in(ui, line, vp, MZT_FILES_HIT_TILE, row, false, e->full_path, NULL);
}

void mzt_files_build_tiles(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover) {
    if (ui == NULL || b == NULL || b->width < 60.0f || b->height < 20.0f) return;
    const mzt_theme *th = ui->theme;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_emit_fill(ui, ID_FILES_CANVAS, b, 0.0f, th->surface_content, 0U);
    gishur_box vp = *b;
    if (current_offline(ui, ipc)) {
        gishur_box note = mzt_files_box(b->x, b->y, b->width, TILES_NOTE_H);
        gishur_box line = mzt_files_box(b->x + 16.0f, b->y, b->width - 32.0f, TILES_NOTE_H);
        mzt_emit_fill(ui, ID_FILES_CANVAS, &note, 0.0f, th->info_bg, 0U);
        mzt_emit_text(ui, ID_FILES_CANVAS, &line, mzt_arena_printf(ui, "%s %s", OFFLINE_LINES[0], OFFLINE_LINES[1]),
                      STYLE_SMALL, th->info_text, false, false, 0U);
        vp = mzt_files_box(b->x, b->y + TILES_NOTE_H, b->width, b->height - TILES_NOTE_H);
        if (vp.height <= 0.0f) return;
    }

    const float pad = (float)MZT_FILES_TILE_PAD;
    const float gap = (float)MZT_FILES_TILE_GAP;
    const float row_h = (float)MZT_FILES_ROW_H;
    int per_row = mzt_files_tiles_per_row(ui, vp.width);
    float tile_w = floorf((vp.width - pad * 2.0f - (float)(per_row - 1) * gap) / (float)per_row);
    float tile_h = tile_w + (float)MZT_FILES_TILE_TEXT_H;
    float stride = tile_h + gap;
    uint16_t clip = mzt_push_clip(ui, &vp);

    mzt_files_state state = mzt_files_current_state(ui, ipc);
    if (state != MZT_FILES_STATE_READY) {
        ui->files_x.scroll_max[MZT_FILES_SCROLL_TILES] = 0.0;
        if (state != MZT_FILES_STATE_WAIT) {
            emit_centered_note(ui, ID_FILES_CANVAS, &vp, mzt_files_state_text(state), clip);
            return;
        }
        float fade = mzt_skel_local_fade(ui, UINT64_C(0xF11E000000000004));
        if (fade <= 0.0f) return;
        int shown = ((int)(vp.height / stride) + 1) * per_row;
        for (int i = 0; i < shown; ++i) {
            /* The skeleton card insets its cover by 6 from the top. */
            gishur_box card = mzt_files_box(vp.x + pad + (float)(i % per_row) * (tile_w + gap),
                                            vp.y + pad - 6.0f + (float)(i / per_row) * stride, tile_w, tile_h);
            mzt_emit_skel_card(ui, ID_FILES_CANVAS, &card, tile_w, i, fade, clip);
        }
        return;
    }

    const mzt_files_spans spans = mzt_files_entry_spans(ui);
    const int dir_from = spans.dir_from, dir_count = spans.dir_count;
    const int file_from = spans.file_from, file_count = spans.file_count;
    int tile_rows = (dir_count + per_row - 1) / per_row;
    double tiles_h = tile_rows > 0 ? (double)pad + (double)tile_rows * (double)stride : 0.0;
    double files_h = file_count > 0 ? (double)TILES_SECTION_H + (double)file_count * (double)row_h + 8.0 : 0.0;
    int focus = take_focus(ui);
    if (focus >= 0) {
        bool dir = ui->files_entries[focus].is_dir;
        double at = dir ? (double)pad * 0.5 + (double)((focus - dir_from) / per_row) * (double)stride
                        : tiles_h + (double)TILES_SECTION_H + (double)(focus - file_from) * (double)row_h;
        reveal_span(ui, MZT_FILES_SCROLL_TILES, at, dir ? (double)stride : (double)row_h, (double)vp.height);
    }
    double scroll = mzt_files_scroll_area(ui, MZT_FILES_SCROLL_TILES, &vp, tiles_h + files_h, (double)vp.height);

    float tiles_top = floorf((float)((double)(vp.y + pad) - scroll));
    int from = 0, to = 0;
    visible_range(tiles_top, stride, tile_rows, &vp, &from, &to);
    for (int i = from * per_row; i < to * per_row && i < dir_count; ++i) {
        gishur_box tile = mzt_files_box(vp.x + pad + (float)(i % per_row) * (tile_w + gap),
                                        tiles_top + (float)(i / per_row) * stride, tile_w, tile_h);
        emit_folder_tile(ui, ipc, dir_from + i, &tile, &vp, allow_hover, clip);
    }
    if (file_count > 0) {
        float section_y = floorf((float)((double)vp.y + tiles_h - scroll));
        gishur_box head = mzt_files_box(vp.x + pad, section_y + 9.0f, vp.width - pad * 2.0f, 16.0f);
        if (in_view(&head, &vp)) {
            mzt_emit_text(ui, ID_FILES_CANVAS, &head, "Files in this folder", STYLE_CAPTION_BOLD, th->text_muted,
                          false, false, clip);
        }
        float rows_top = section_y + TILES_SECTION_H;
        visible_range(rows_top, row_h, file_count, &vp, &from, &to);
        for (int i = from; i < to; ++i) {
            gishur_box line = mzt_files_box(vp.x, rows_top + (float)i * row_h, vp.width, row_h);
            emit_file_row(ui, st, file_from + i, i, &line, &vp, allow_hover, clip);
        }
    }
    mzt_files_scroll_thumb(ui, MZT_FILES_SCROLL_TILES, &vp, ID_FILES_CANVAS, clip);
}
