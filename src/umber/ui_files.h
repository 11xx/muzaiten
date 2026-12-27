#ifndef MZT_UI_FILES_H
#define MZT_UI_FILES_H

/* Files explorer drawing. Each builder draws into an absolute box and appends
 * its clickable areas to ui->files_x.hits. None of them performs I/O: a folder
 * whose listing is absent is requested with mzt_ipc_files_want(). */

#include "ui_internal.h"

/* Starts a frame: drops the previous hits. */
void mzt_files_hits_reset(mzt_ui *ui);
/* Copies path and dir. */
void mzt_files_hit_add(mzt_ui *ui, const gishur_box *b, mzt_files_hit_kind kind, int index,
                       bool is_dir, const char *path, const char *dir);
/* Topmost hit under the point, or NULL. */
const mzt_files_hit *mzt_files_hit_at(const mzt_ui *ui, float x, float y);
void mzt_files_explorer_free(mzt_files_explorer *x);

/* Back, forward, up, path bar, filter field and layout switch. */
void mzt_files_build_toolbar(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover);
/* Library roots, home, start folder, pinned and recent folders. */
void mzt_files_build_places(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover);
/* Expandable folder tree rooted at the same places. */
void mzt_files_build_tree(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover);
/* Column strip for the current path with the preview filling the remaining width. */
void mzt_files_build_columns(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover);
/* Cover tiles for folders, then a list of the folder's files. */
void mzt_files_build_tiles(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover);
/* Selected file, or the current folder when nothing or several rows are selected. */
void mzt_files_build_preview(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover);
/* Item count, total length and selection summary for the status bar; arena text. */
const char *mzt_files_status_text(mzt_ui *ui, const mzt_ipc_state *st);

/* Tile geometry shared with keyboard navigation. */
int mzt_files_tiles_per_row(const mzt_ui *ui, float width);
/* Folders and files among ui->files_entries, in either order. Tiles always draw
 * the folders first. */
typedef struct mzt_files_spans {
    int dir_from, dir_count;
    int file_from, file_count;
} mzt_files_spans;
mzt_files_spans mzt_files_entry_spans(const mzt_ui *ui);
/* Track and thumb of a scroll area along its axis. False when nothing scrolls. */
bool mzt_files_scroll_geometry(const mzt_ui *ui, int id, const gishur_box *vp, double pos,
                               float *start, float *length);
/* Resolves "//", "." and ".." in an absolute path the way the runtime does. */
void mzt_files_path_clean(char *path);
/* The open folder lies outside every library root. While the roots are unknown,
 * the last known side counts. */
bool mzt_files_outside_library(const mzt_ui *ui);
/* The details list shows remembered rows of a folder that could not be read. */
bool mzt_files_has_note(const mzt_ui *ui);
void mzt_files_build_note(mzt_ui *ui, const gishur_box *b);
bool mzt_files_in_library(const mzt_ipc_state *st, const char *path);
/* Row numbers in the order the Files sort settings ask for; NULL for no rows or
 * no memory. The caller frees it. */
int *mzt_files_sort_order(const mzt_ui *ui, const mzt_file_entry *rows, int n);
/* The path or filter field takes typed text. */
bool mzt_files_text_active(const mzt_ui *ui);
/* Focuses the path or filter field when set_focus is true; reports whether it has the focus. */
bool mzt_files_focus_text(mzt_ui *ui, SDL_Window *win, bool path, bool set_focus);

/* Tree expansion, by absolute path. */
bool mzt_files_tree_is_expanded(const mzt_ui *ui, const char *path);
void mzt_files_tree_set_expanded(mzt_ui *ui, const char *path, bool expanded);

/* Row and tile metrics. */
enum {
    MZT_FILES_ROW_H = 26,      /* column rows, place rows and the file rows under the tiles */
    MZT_FILES_COLUMN_PAD = 4,  /* above the first and below the last column row */
    MZT_FILES_TREE_ROW_H = 25,
    MZT_FILES_TILE_PAD = 16,   /* around the tile grid */
    MZT_FILES_TILE_GAP = 15,   /* between tiles, both ways */
    MZT_FILES_TILE_TEXT_H = 44, /* title and track count under a cover */
    MZT_FILES_NOTE_H = 28      /* note above the details list */
};

/* What the current folder can show. */
typedef enum mzt_files_state {
    MZT_FILES_STATE_READY = 0, /* ui->files_entries belongs to the current folder */
    MZT_FILES_STATE_WAIT,      /* the first read is pending */
    MZT_FILES_STATE_EMPTY,
    MZT_FILES_STATE_NO_MATCH,  /* the filter hides every entry */
    MZT_FILES_STATE_FAILED
} mzt_files_state;

/* Shared by ui_files.c and ui_files_views.c. */
static inline gishur_box mzt_files_box(float x, float y, float w, float h) {
    return (gishur_box){x, y, w > 0.0f ? w : 0.0f, h > 0.0f ? h : 0.0f, gishur_attach_idx_invalid(), 0U};
}
const char *mzt_files_label(const char *path);
bool mzt_files_wants_other(const mzt_ui *ui);
double mzt_files_now(const mzt_ui *ui);
const mzt_files_listing *mzt_files_listing_of(const mzt_ui *ui, const mzt_ipc *ipc, const char *dir);
mzt_files_state mzt_files_current_state(const mzt_ui *ui, const mzt_ipc *ipc);
const char *mzt_files_state_text(mzt_files_state state);
/* Library roots, home, start folder and pinned folders without repeats. */
int mzt_files_root_list(const mzt_ui *ui, const mzt_ipc_state *st, const char **out, int cap);
/* Lengths of the prefixes of path naming each folder from its root down to
 * path itself. The deepest cap folders are kept. */
int mzt_files_chain(const mzt_ui *ui, const mzt_ipc_state *st, const char *path, size_t *ends, int cap);
/* Stores the scroll range, clamps the offset, adds the scroll hit and returns the offset. */
double mzt_files_scroll_area(mzt_ui *ui, int id, const gishur_box *vp, double content, double page);
void mzt_files_scroll_thumb(mzt_ui *ui, int id, const gishur_box *vp, uint32_t elem, uint16_t clip);
/* Adds the part of b inside vp; false when none is visible. */
bool mzt_files_hit_add_in(mzt_ui *ui, const gishur_box *b, const gishur_box *vp, mzt_files_hit_kind kind,
                          int index, bool is_dir, const char *path, const char *dir);
bool mzt_files_hovered(const mzt_ui *ui, const gishur_box *b, const gishur_box *vp, bool allow_hover);
void mzt_files_emit_entry_icon(mzt_ui *ui, const mzt_ipc_state *st, uint32_t elem, const mzt_file_entry *e,
                               float x, float cy, bool on_accent, uint16_t clip);
/* Cover of an audio file, requested when absent; a folder glyph when path is empty. */
void mzt_files_emit_cover(mzt_ui *ui, mzt_ipc *ipc, uint32_t elem, const gishur_box *b,
                          const char *path, float radius, uint16_t clip);

/* Defined in ui_build.c. */
mzt_art_fallback_kind emit_cover_art_fit(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                         const gishur_box *cell, mzt_art_fit fit,
                                         const char *audio_path, const char *art_key,
                                         float radius, uint16_t parent_clip);

#endif
