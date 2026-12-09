#ifndef MUZAITEN_LAYOUT_CONFIG_H
#define MUZAITEN_LAYOUT_CONFIG_H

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
} mzt_theme_id;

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

typedef struct mzt_layout_config {
    int version;
    mzt_preset preset;
    mzt_theme_id theme;
    mzt_view default_view;

    /* Chrome & pane visibility */
    bool show_menu_bar;
    bool show_nav_bar;
    bool show_artist_sidebar;
    bool show_album_grid;
    bool show_right_sidebar;
    bool show_right_queue;
    bool show_right_track_info;
    bool show_right_album_art;
    bool show_status_bar;
    bool player_bar_bottom;

    /* Pane sizing */
    float artist_sidebar_width;
    float right_sidebar_width;
    float album_grid_ratio;

    /* Navigation tabs: ordered sequence of views (0..6) and per-view visibility */
    mzt_view tab_order[MZT_NAV_TAB_COUNT];
    bool tab_visible[MZT_NAV_TAB_COUNT];

    /* Track / queue table column visibility */
    bool col_index;
    bool col_title;
    bool col_artist;
    bool col_album;
    bool col_rating;
    bool col_duration;
} mzt_layout_config;

void mzt_layout_apply_preset(mzt_layout_config *cfg, mzt_preset preset);
bool mzt_layout_move_tab(mzt_layout_config *cfg, mzt_view tab, int delta);
bool mzt_layout_equals(const mzt_layout_config *a, const mzt_layout_config *b);

const char *mzt_preset_name(mzt_preset preset);
const char *mzt_preset_label(mzt_preset preset);
bool mzt_preset_from_name(const char *name, mzt_preset *out);

const char *mzt_theme_name(mzt_theme_id theme);
const char *mzt_theme_label(mzt_theme_id theme);
bool mzt_theme_from_name(const char *name, mzt_theme_id *out);

const char *mzt_view_name(mzt_view view);
const char *mzt_view_label(mzt_view view);
bool mzt_view_from_name(const char *name, mzt_view *out);

size_t mzt_layout_format_json(const mzt_layout_config *cfg, char *out, size_t cap);
bool mzt_layout_parse_json(mzt_layout_config *cfg, const char *json_str, size_t len);
bool mzt_layout_load_json_file(mzt_layout_config *cfg, const char *path, char *err, size_t err_cap);
bool mzt_layout_save_json_file(const mzt_layout_config *cfg, const char *path, char *err, size_t err_cap);

#endif
