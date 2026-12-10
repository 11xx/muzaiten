#ifndef MUZAITEN_MZT_COLUMNS_H
#define MUZAITEN_MZT_COLUMNS_H

#include <stdbool.h>
#include <stddef.h>

enum {
    MZT_MAX_TABLE_COLS = 12,
    MZT_COL_HANDLE_GRIP_PX = 6,
};

/* Column kinds shared across workspace tables. */
typedef enum mzt_col_kind {
    MZT_CK_TRACK = 0,     /* # / Track */
    MZT_CK_COVER,         /* Art (separate cover thumbnail column) */
    MZT_CK_TITLE,         /* Title / Name (may optionally host inline art) */
    MZT_CK_ALBUM,         /* Album */
    MZT_CK_ARTIST,        /* Artist */
    MZT_CK_DURATION,      /* Duration / Length */
    MZT_CK_YEAR,          /* Year */
    MZT_CK_DATE,          /* Release date (YYYY-MM-DD) */
    MZT_CK_RATING,        /* 5-star half-step rating */
    MZT_CK_SIZE,          /* File size */
    MZT_CK_LISTENED,      /* Listened timestamp */
    MZT_CK_SCROBBLED,     /* Scrobble status */
} mzt_col_kind;

typedef enum mzt_col_priority {
    MZT_COL_KEEP = 0,
    MZT_COL_NORMAL,
    MZT_COL_HIDE_EARLY,
} mzt_col_priority;

typedef enum mzt_art_mode {
    MZT_ART_SEPARATE = 0, /* Dedicated Art column (default) */
    MZT_ART_INLINE,       /* Artwork rendered inline inside Title column */
    MZT_ART_BOTH,         /* Both separate Art column and inline art */
} mzt_art_mode;

typedef enum mzt_art_fit {
    MZT_ART_FIT = 0,      /* Fit inside cell */
    MZT_ART_FILL_CELL,    /* Fill cell (crop) */
    MZT_ART_FILL_WIDTH,   /* Fill width */
    MZT_ART_FILL_HEIGHT,  /* Fill height */
} mzt_art_fit;

typedef struct mzt_col_spec {
    mzt_col_kind kind;
    char key[24];
    char label[32];
    float baseline_width;
    float min_width;
    mzt_col_priority priority;
    bool absorber;
    bool visible;
    bool right_align;
    bool inline_art; /* For title column: art=inline vs art=none */
} mzt_col_spec;

typedef struct mzt_col_table {
    mzt_col_spec cols[MZT_MAX_TABLE_COLS];
    int count;
    /* Drop order holds column keys in the order HideEarly / Normal columns drop. */
    char drop_order[MZT_MAX_TABLE_COLS][24];
    int drop_order_count;
} mzt_col_table;

typedef struct mzt_col_solved {
    int col_indices[MZT_MAX_TABLE_COLS];
    float widths[MZT_MAX_TABLE_COLS];
    int count;
    bool needs_hscroll;
} mzt_col_solved;

/* Initializes canonical default Library TrackTable columns. */
void mzt_col_table_init_tracks(mzt_col_table *tbl);

/* Initializes per-view default column tables for Queue, Playlists, Files, and History. */
void mzt_col_table_init_queue(mzt_col_table *tbl);
void mzt_col_table_init_playlists(mzt_col_table *tbl);
void mzt_col_table_init_files(mzt_col_table *tbl);
void mzt_col_table_init_history(mzt_col_table *tbl);

/* Initializes Qt-HEAD 8-column responsive CatalogueTrackTable columns. */
void mzt_col_table_init_ext_tracks(mzt_col_table *tbl);

/* Looks up a column index by key (e.g. "title", "cover", "rating") or kind. */
int mzt_col_table_find_key(const mzt_col_table *tbl, const char *key);
int mzt_col_table_find_kind(const mzt_col_table *tbl, mzt_col_kind kind);

/* Equality helper for round-trip verification. */
bool mzt_col_table_equals(const mzt_col_table *a, const mzt_col_table *b);

/* Reorders columns by swapping or moving visual positions. */
bool mzt_col_table_swap(mzt_col_table *tbl, int idx_a, int idx_b);
bool mzt_col_table_move(mzt_col_table *tbl, int from_idx, int to_idx);

/* ResponsiveColumnLayout solver: drops HideEarly then Normal in drop order when
 * baseline_total - shrinkable_absorber > available_width, allocates surplus to
 * absorber, and shrinks absorber before shrinking remaining columns proportionally. */
void mzt_columns_solve(const mzt_col_table *tbl, mzt_art_mode art_mode,
                       float available_width, float gap, mzt_col_solved *out);

/* NeighborColumnResizer two-column trade math: trades delta_px strictly between
 * vis_pos and vis_pos+1, locking the rightmost visible column edge and clamping
 * both columns to their min_width so total width stays strictly constant. */
bool mzt_columns_trade_resize(mzt_col_table *tbl, mzt_col_solved *solved,
                              int vis_pos, float delta_px);

/* Hit-tests a 6 px grip around visible column right edges (excluding the last
 * visible column whose right edge is locked). Returns vis_pos or -1. */
int mzt_columns_hit_handle(const float col_x[], const float col_w[], int count, float mx);

/* Enum string conversions for DSL and state persistence. */
const char *mzt_col_priority_name(mzt_col_priority prio);
bool mzt_col_priority_from_name(const char *s, mzt_col_priority *out);

const char *mzt_art_mode_name(mzt_art_mode mode);
bool mzt_art_mode_from_name(const char *s, mzt_art_mode *out);

const char *mzt_art_fit_name(mzt_art_fit fit);
const char *mzt_art_fit_label(mzt_art_fit fit);
bool mzt_art_fit_from_name(const char *s, mzt_art_fit *out);

bool mzt_col_kind_from_key(const char *key, mzt_col_kind *out_kind,
                           const char **out_label, bool *out_right_align, float *out_min_w);

#endif
