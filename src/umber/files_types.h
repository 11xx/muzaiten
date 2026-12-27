#ifndef MZT_FILES_TYPES_H
#define MZT_FILES_TYPES_H

/* Files explorer data shared by the IPC cache, the view code and input. */

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ipc.h"

typedef enum mzt_files_layout {
    MZT_FILES_LAYOUT_PLACES = 0, /* places, details list, preview */
    MZT_FILES_LAYOUT_COLUMNS,    /* one column per folder on the path, preview */
    MZT_FILES_LAYOUT_COVERS,     /* folder tree beside cover tiles */
    MZT_FILES_LAYOUT_COUNT
} mzt_files_layout;

typedef enum mzt_files_hit_kind {
    MZT_FILES_HIT_NONE = 0,
    MZT_FILES_HIT_BACK,
    MZT_FILES_HIT_FORWARD,
    MZT_FILES_HIT_UP,
    MZT_FILES_HIT_CRUMB,       /* path: folder to open */
    MZT_FILES_HIT_PATH_EDIT,   /* empty area of the path bar */
    MZT_FILES_HIT_FILTER,
    MZT_FILES_HIT_LAYOUT,      /* index: mzt_files_layout */
    MZT_FILES_HIT_PLACE,       /* path: folder to open */
    MZT_FILES_HIT_UNPIN,       /* path: pinned folder */
    MZT_FILES_HIT_TREE_TOGGLE, /* path: folder to expand or collapse */
    MZT_FILES_HIT_TREE_OPEN,   /* path: folder to open */
    MZT_FILES_HIT_COLUMN_ROW,  /* path: entry; dir: its folder; index: row in that folder */
    MZT_FILES_HIT_TILE,        /* index: row in ui->files_entries */
    MZT_FILES_HIT_PLAY,        /* path: folder or file to play */
    MZT_FILES_HIT_PLAY_NEXT,
    MZT_FILES_HIT_QUEUE,
    MZT_FILES_HIT_SCROLL,      /* index: mzt_files_scroll_id; the whole pane */
    MZT_FILES_HIT_SCROLLBAR    /* index: mzt_files_scroll_id; the bar's track */
} mzt_files_hit_kind;

typedef enum mzt_files_scroll_id {
    MZT_FILES_SCROLL_SIDE = 0, /* places or tree */
    MZT_FILES_SCROLL_COLUMNS,  /* horizontal offset of the column strip */
    MZT_FILES_SCROLL_TILES,
    MZT_FILES_SCROLL_COLUMN_0, /* vertical offset of visible column n is COLUMN_0 + n */
    MZT_FILES_SCROLL_COUNT = MZT_FILES_SCROLL_COLUMN_0 + 24
} mzt_files_scroll_id;

typedef struct mzt_files_hit {
    float x, y, w, h;
    mzt_files_hit_kind kind;
    int index;
    bool is_dir;
    char *path; /* owned by the hit list; NULL when unused */
    char *dir;
} mzt_files_hit;

/* A remembered folder: pinned by the user, or recently opened. Newest first. */
typedef struct mzt_files_places {
    char **pinned;
    int pinned_count;
    char **recent; /* at most MZT_FILES_RECENT_MAX */
    int recent_count;
} mzt_files_places;

enum { MZT_FILES_RECENT_MAX = 6, MZT_FILES_PINNED_MAX = 64 };

/* Explorer state embedded in mzt_ui as `files_x`. */
typedef struct mzt_files_explorer {
    mzt_files_hit *hits; /* rebuilt every frame */
    int hit_count;
    int hit_cap;
    double scroll[MZT_FILES_SCROLL_COUNT];
    double scroll_max[MZT_FILES_SCROLL_COUNT];
    char **expanded; /* expanded tree folders, absolute paths */
    int expanded_count;
    int expanded_cap;
    mzt_files_places places;
    char filter[256];
    bool filter_focused;
    char path_edit[PATH_MAX];
    bool path_editing;
    int path_caret;
    bool reveal_tree;    /* scroll the tree to the current folder on the next build */
    bool reset_column; /* start the new folder at the top without moving its ancestors */
    bool reveal_columns; /* scroll the strip to its last column on the next build */
    bool reveal_focus;   /* scroll the tiles or the last column to the focused row on the next build */
} mzt_files_explorer;

#endif
