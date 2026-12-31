#ifndef MUZAITEN_LAYOUT_CONFIG_H
#define MUZAITEN_LAYOUT_CONFIG_H

#include "mzt_columns.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum mzt_preset {
    MZT_PRESET_CLASSIC = 0,
    MZT_PRESET_QUEUE_FOCUS,
    MZT_PRESET_COMPACT,
} mzt_preset;

typedef enum mzt_theme_id {
    MZT_THEME_LIGHT = 0,
    MZT_THEME_DARK,
    MZT_THEME_SYSTEM,
} mzt_theme_id;

typedef enum mzt_playlist_subtitle {
    MZT_PL_CLASSIC = 0,
    MZT_PL_MODIFIED,
    MZT_PL_CREATED,
    MZT_PL_COMMENT,
    MZT_PL_NONE,
    MZT_PL_SUBTITLE_COUNT,
} mzt_playlist_subtitle;

#define MZT_PL_DATE_DEFAULT "yyyy-MM-dd HH:mm"
enum { MZT_PL_DATE_CAP = 64, MZT_PL_PATTERN_CAP = 3 * MZT_PL_DATE_CAP };
bool mzt_playlist_date_pattern(const char *format, char pattern[MZT_PL_PATTERN_CAP]);

typedef enum mzt_view {
    MZT_VIEW_QUEUE = 0,
    MZT_VIEW_LIBRARY,
    MZT_VIEW_PLAYLISTS,
    MZT_VIEW_SEARCH,
    MZT_VIEW_FILES,
    MZT_VIEW_HISTORY,
    MZT_VIEW_EXTENSIONS,
    MZT_VIEW_DIAGNOSTICS,
} mzt_view;

enum {
    MZT_NAV_TAB_COUNT = 7, /* Queue, Library, Playlists, Search, Files, History, Extensions */
};

/* Exact Qt splitter minimum floors and combined minimum totals. */
#define MZT_SPLIT_LIB_MIN_LEFT      180.0f
#define MZT_SPLIT_LIB_MIN_CENTER    500.0f
#define MZT_SPLIT_LIB_MIN_RIGHT     220.0f
#define MZT_SPLIT_LIB_MIN_TOTAL     800.0f

#define MZT_SPLIT_CENTER_MIN_ALBUMS 140.0f
#define MZT_SPLIT_CENTER_MIN_TRACKS 140.0f
#define MZT_SPLIT_CENTER_MIN_TOTAL  300.0f

#define MZT_SPLIT_RS_MIN_QUEUE      60.0f
#define MZT_SPLIT_RS_MIN_INFO       48.0f
#define MZT_SPLIT_RS_MIN_ART        120.0f
#define MZT_SPLIT_RS_MIN_TOTAL      300.0f

#define MZT_SPLIT_PL_MIN_LIST       180.0f
#define MZT_SPLIT_PL_MIN_TABLE      360.0f
#define MZT_SPLIT_PL_MIN_TOTAL      600.0f

typedef enum mzt_track_info_metadata {
    MZT_TI_FORMAT, MZT_TI_DURATION, MZT_TI_SIZE, MZT_TI_BITRATE,
    MZT_TI_SAMPLE_RATE, MZT_TI_BIT_DEPTH, MZT_TI_CHANNELS, MZT_TI_CODEC,
    MZT_TI_META_COUNT,
} mzt_track_info_metadata;

enum { MZT_INTERFACE_MIN = 80, MZT_INTERFACE_MAX = 200 };

/* The next larger (step > 0) or smaller size, or the same one at either end. */
int mzt_layout_interface_step(int percent, int step);

typedef struct mzt_layout_config {
    int version;
    mzt_preset preset;
    mzt_theme_id theme;
    mzt_view default_view;
    char skin_name[64];

    /* Chrome & pane visibility */
    bool show_menu_bar;
    bool compact_menu;
    bool show_nav_bar;
    bool show_artist_sidebar;
    bool show_album_grid;
    bool show_tracks_pane;
    bool show_right_sidebar;
    int panel_order[4]; /* 0=Artists, 1=Albums, 2=Tracks, 3=Right Sidebar */
    bool show_right_queue;
    bool show_right_track_info;
    bool show_right_album_art;
    bool show_status_bar;
    bool player_bar_bottom;
    int interface_percent; /* size of everything, MZT_INTERFACE_MIN..MAX, on top of the display's scale */

    /* Chrome declarative attributes */
    float player_bar_height;
    float player_cover_size;
    int rating_stars;
    bool rating_half;
    bool preference_split;
    char volume_mode[16];
    char tabs_position[16]; /* "top" or "left" */
    float tabs_width;

    /* Pane & splitter sizing */
    float artist_sidebar_width;
    float right_sidebar_width;
    float album_grid_ratio;
    float lib_split_sizes[3];       /* artists, center, right-sidebar */
    float lib_split_mins[3];        /* 180, 500, 220 */
    float center_split_sizes[2];    /* albums, tracks */
    float center_split_mins[2];     /* 140, 140 */
    float right_split_sizes[3];     /* queue, track-info, album-art */
    float right_split_mins[3];      /* 60, 48, 120 */
    float playlists_split_sizes[2]; /* playlist-list, item-table */
    float playlists_split_mins[2];  /* 180, 360 */

    /* Navigation tabs: ordered sequence of views (0..6) and per-view visibility */
    mzt_view tab_order[MZT_NAV_TAB_COUNT];
    bool tab_visible[MZT_NAV_TAB_COUNT];
    char tab_icons[MZT_NAV_TAB_COUNT][24];

    /* View submodes & panel densities (exact Qt Ctrl+Scroll bounds) */
    bool library_explorer_mode;
    int artists_row_height;         /* 18..40, default 18 */
    bool artists_show_counts;       /* default true */
    char artists_group_by[32];      /* album_artist|album_artist_combined|track_artist|genre|year|composer */
    int albums_art_size;            /* 96..260, default 176 */
    char albums_sort[24];           /* artist|year|title|added|rating|plays|track_count|recent */
    bool albums_sort_desc;          /* default true */
    bool albums_reverse_groups;     /* default false; enabled when descending */
    char albums_text_align[16];     /* left|center|right, default center */
    int tracks_row_height;          /* 18..48, default 20 */
    mzt_art_mode tracks_art_mode;   /* separate|inline|both */
    mzt_art_fit tracks_art_fit;     /* fit|fill-cell|fill-width|fill-height */
    int queue_row_height;           /* 18..48, default 20 */
    int rs_queue_row_height;        /* 18..48, default 18 */
    mzt_playlist_subtitle playlist_subtitle;
    char playlist_date_format[MZT_PL_DATE_CAP];
    int playlists_list_row_height;  /* 18..48, default 18 */
    int playlists_row_height;       /* 18..48, default 20 */
    int search_row_pad;             /* 6..40, default 16 */
    bool files_system_mode;         /* library vs system */
    int files_row_height;           /* 16..40, default 18 */
    int files_layout;               /* mzt_files_layout: places|columns|covers, default places */
    char files_sort_field[24];      /* name|size|date|artist|album|rating */
    bool files_sort_desc;
    bool files_sort_reverse_groups;
    char files_start_dir[512];
    int history_row_height;         /* 18..48, default 18 */
    int ext_grid_cover;             /* 72..240, default 152 */
    int ext_list_row_height;        /* 18..64, default 48 */
    int album_art_resolution;       /* 128..4096 step 64, default 512 */

    /* RightSidebar TrackInfoPanel configuration */
    char ti_align[16];              /* left|center|right, default left */
    char ti_vert_align[16];         /* top|center|bottom, default top */
    bool ti_line_justify;
    int ti_line_spacing;            /* 0..12, default 2 */
    bool ti_overflow_scroll;        /* false=truncate, true=scroll */
    char ti_separator[128];          /* default " · " */
    int ti_item_spacing;            /* 0..12, default 1 */
    int ti_field_order[6];          /* 0=Title, 1=Artist, 2=Album, 3=Year, 4=Format, 5=File */
    bool ti_field_visible[6];
    int ti_field_opacity[6];        /* 10..100 */
    int ti_field_size[6];           /* -4..6 */
    int ti_meta_order[MZT_TI_META_COUNT];
    bool ti_meta_visible[MZT_TI_META_COUNT];
    int ti_meta_when[MZT_TI_META_COUNT];            /* 0=Always, 1=If available, 2=Never */

    /* Responsive column table definitions per track-table view */
    mzt_col_table track_cols;
    mzt_col_table queue_cols;
    mzt_col_table playlist_cols;
    mzt_col_table history_cols;
    mzt_col_table files_cols;
    mzt_col_table ext_track_cols;

    /* Legacy column visibility flags kept synced with track_cols */
    bool col_index;
    bool col_title;
    bool col_artist;
    bool col_album;
    bool col_rating;
    bool col_duration;
} mzt_layout_config;

void mzt_layout_apply_preset(mzt_layout_config *cfg, mzt_preset preset);
bool mzt_layout_move_tab(mzt_layout_config *cfg, mzt_view tab, int delta);
bool mzt_layout_swap_tabs(mzt_layout_config *cfg, int pos_a, int pos_b);
void mzt_layout_sync_cols_from_table(mzt_layout_config *cfg);
void mzt_layout_sync_table_from_legacy_cols(mzt_layout_config *cfg);
bool mzt_layout_equals(const mzt_layout_config *a, const mzt_layout_config *b);

/* Stability checks for splitter persistence. */
bool mzt_layout_split_stable(const float sizes[], const float mins[], int count, float min_total);

const char *mzt_preset_name(mzt_preset preset);
const char *mzt_preset_label(mzt_preset preset);
bool mzt_preset_from_name(const char *name, mzt_preset *out);

const char *mzt_theme_name(mzt_theme_id theme);
const char *mzt_theme_label(mzt_theme_id theme);
bool mzt_theme_from_name(const char *name, mzt_theme_id *out);

const char *mzt_view_name(mzt_view view);
const char *mzt_view_label(mzt_view view);
bool mzt_view_from_name(const char *name, mzt_view *out);

/* Legacy JSON format/load helpers retained for backward-compatible reads. */
size_t mzt_layout_format_json(const mzt_layout_config *cfg, char *out, size_t cap);
bool mzt_layout_parse_json(mzt_layout_config *cfg, const char *json_str, size_t len);
bool mzt_layout_load_json_file(mzt_layout_config *cfg, const char *path, char *err, size_t err_cap);
bool mzt_layout_save_json_file(const mzt_layout_config *cfg, const char *path, char *err, size_t err_cap);

#endif
