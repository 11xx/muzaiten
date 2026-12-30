#include "layout_config.h"
#include "json.h"
#include "mzt_paths.h"
#include "p6/p6_utf8.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* Compile the supported date tokens once per sidebar. Each input byte expands
 * to at most three bytes. Only defined tokens can produce strftime directives. */
bool mzt_playlist_date_pattern(const char *format, char pattern[MZT_PL_PATTERN_CAP]) {
    static const struct { const char *token; const char *code; } fields[] = {
        {"yyyy", "%Y"}, {"yy", "%y"}, {"MMMM", "%B"}, {"MMM", "%b"}, {"MM", "%m"}, {"M", "%-m"},
        {"dddd", "%A"}, {"ddd", "%a"}, {"dd", "%d"}, {"d", "%-d"},
        {"HH", "%H"}, {"H", "%-H"}, {"mm", "%M"}, {"m", "%-M"}, {"ss", "%S"}, {"s", "%-S"},
    };
    const size_t len = strlen(format);
    if (len >= MZT_PL_DATE_CAP || p6_utf8_validate_single_line(format, len) != P6_OK) return false;
    bool literal = false, has_field = false;
    char *out = pattern;
    while (*format) {
        if (*format == '\'') {
            if (format[1] == '\'') {
                *out++ = '\'';
                ++format;
            } else {
                literal = !literal;
            }
            ++format;
        } else if (!literal && ((*format >= 'a' && *format <= 'z') || (*format >= 'A' && *format <= 'Z'))) {
            size_t i = 0;
            while (i < sizeof(fields) / sizeof(fields[0]) &&
                   strncmp(format, fields[i].token, strlen(fields[i].token)) != 0) ++i;
            if (i == sizeof(fields) / sizeof(fields[0])) return false;
            format += strlen(fields[i].token);
            const size_t n = strlen(fields[i].code);
            memcpy(out, fields[i].code, n);
            out += n;
            has_field = true;
        } else {
            if (*format == '%') *out++ = '%';
            *out++ = *format++;
        }
    }
    *out = '\0';
    return has_field && !literal;
}

static void set_default_tabs(mzt_layout_config *cfg) {
    cfg->tab_order[0] = MZT_VIEW_QUEUE;
    cfg->tab_order[1] = MZT_VIEW_LIBRARY;
    cfg->tab_order[2] = MZT_VIEW_PLAYLISTS;
    cfg->tab_order[3] = MZT_VIEW_SEARCH;
    cfg->tab_order[4] = MZT_VIEW_FILES;
    cfg->tab_order[5] = MZT_VIEW_HISTORY;
    cfg->tab_order[6] = MZT_VIEW_EXTENSIONS;

    static const char *const icons[MZT_NAV_TAB_COUNT] = {
        "queue", "library", "playlists", "search", "files", "history", "radio"
    };
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        cfg->tab_visible[i] = true;
        snprintf(cfg->tab_icons[i], sizeof(cfg->tab_icons[i]), "%s", icons[i]);
    }
}

void mzt_layout_sync_cols_from_table(mzt_layout_config *cfg) {
    if (cfg == NULL) return;
    int idx = -1;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_TRACK);
    if (idx >= 0) cfg->col_index = cfg->track_cols.cols[idx].visible;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_TITLE);
    if (idx >= 0) {
        cfg->track_cols.cols[idx].visible = true;
        cfg->col_title = true;
    }
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_ARTIST);
    if (idx >= 0) cfg->col_artist = cfg->track_cols.cols[idx].visible;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_ALBUM);
    if (idx >= 0) cfg->col_album = cfg->track_cols.cols[idx].visible;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_RATING);
    if (idx >= 0) cfg->col_rating = cfg->track_cols.cols[idx].visible;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_DURATION);
    if (idx >= 0) cfg->col_duration = cfg->track_cols.cols[idx].visible;
}

void mzt_layout_sync_table_from_legacy_cols(mzt_layout_config *cfg) {
    if (cfg == NULL) return;
    int idx = -1;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_TRACK);
    if (idx >= 0) cfg->track_cols.cols[idx].visible = cfg->col_index;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_TITLE);
    if (idx >= 0) cfg->track_cols.cols[idx].visible = true;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_ARTIST);
    if (idx >= 0) cfg->track_cols.cols[idx].visible = cfg->col_artist;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_ALBUM);
    if (idx >= 0) cfg->track_cols.cols[idx].visible = cfg->col_album;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_RATING);
    if (idx >= 0) cfg->track_cols.cols[idx].visible = cfg->col_rating;
    idx = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_DURATION);
    if (idx >= 0) cfg->track_cols.cols[idx].visible = cfg->col_duration;
    cfg->col_title = true;
}

int mzt_layout_interface_step(int percent, int step) {
    static const int sizes[] = {MZT_INTERFACE_MIN, 90, 100, 110, 125, 150, 175, MZT_INTERFACE_MAX};
    const int count = (int)(sizeof(sizes) / sizeof(sizes[0]));
    if (step > 0) {
        for (int i = 0; i < count; ++i)
            if (sizes[i] > percent) return sizes[i];
        return MZT_INTERFACE_MAX;
    }
    for (int i = count - 1; i >= 0; --i)
        if (sizes[i] < percent) return sizes[i];
    return MZT_INTERFACE_MIN;
}

void mzt_layout_apply_preset(mzt_layout_config *cfg, mzt_preset preset) {
    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->version = 1;
    cfg->preset = preset;
    cfg->theme = MZT_THEME_LIGHT;
    snprintf(cfg->skin_name, sizeof(cfg->skin_name), "classic");

    cfg->compact_menu = false;
    cfg->player_bar_height = 62.0f;
    cfg->player_cover_size = 50.0f;
    cfg->rating_stars = 5;
    cfg->rating_half = true;
    cfg->preference_split = true;
    snprintf(cfg->volume_mode, sizeof(cfg->volume_mode), "popover");
    snprintf(cfg->tabs_position, sizeof(cfg->tabs_position), "top");
    cfg->tabs_width = 186.0f;

    cfg->artist_sidebar_width = 197.0f;
    cfg->right_sidebar_width = 298.0f;
    cfg->album_grid_ratio = 540.0f / (540.0f + 430.0f);

    cfg->lib_split_sizes[0] = 197.0f;
    cfg->lib_split_sizes[1] = 1296.0f;
    cfg->lib_split_sizes[2] = 298.0f;
    cfg->lib_split_mins[0] = MZT_SPLIT_LIB_MIN_LEFT;
    cfg->lib_split_mins[1] = MZT_SPLIT_LIB_MIN_CENTER;
    cfg->lib_split_mins[2] = MZT_SPLIT_LIB_MIN_RIGHT;

    cfg->center_split_sizes[0] = 540.0f;
    cfg->center_split_sizes[1] = 430.0f;
    cfg->center_split_mins[0] = MZT_SPLIT_CENTER_MIN_ALBUMS;
    cfg->center_split_mins[1] = MZT_SPLIT_CENTER_MIN_TRACKS;

    cfg->right_split_sizes[0] = 519.0f;
    cfg->right_split_sizes[1] = 152.0f;
    cfg->right_split_sizes[2] = 286.0f;
    cfg->right_split_mins[0] = MZT_SPLIT_RS_MIN_QUEUE;
    cfg->right_split_mins[1] = MZT_SPLIT_RS_MIN_INFO;
    cfg->right_split_mins[2] = MZT_SPLIT_RS_MIN_ART;

    cfg->playlists_split_sizes[0] = 269.0f;
    cfg->playlists_split_sizes[1] = 331.0f;
    cfg->playlists_split_mins[0] = MZT_SPLIT_PL_MIN_LIST;
    cfg->playlists_split_mins[1] = MZT_SPLIT_PL_MIN_TABLE;

    set_default_tabs(cfg);
    cfg->show_tracks_pane = true;
    cfg->panel_order[0] = 0;
    cfg->panel_order[1] = 1;
    cfg->panel_order[2] = 2;
    cfg->panel_order[3] = 3;

    cfg->library_explorer_mode = false;
    cfg->artists_row_height = 18;
    cfg->artists_show_counts = true;
    snprintf(cfg->artists_group_by, sizeof(cfg->artists_group_by), "album_artist");
    cfg->albums_art_size = 176;
    snprintf(cfg->albums_sort, sizeof(cfg->albums_sort), "year");
    cfg->albums_sort_desc = true;
    cfg->albums_reverse_groups = false;
    snprintf(cfg->albums_text_align, sizeof(cfg->albums_text_align), "center");
    cfg->interface_percent = 100;
    cfg->tracks_row_height = 20;
    cfg->tracks_art_mode = MZT_ART_SEPARATE;
    cfg->tracks_art_fit = MZT_ART_FIT;
    cfg->queue_row_height = 20;
    cfg->rs_queue_row_height = 18;
    cfg->playlists_list_row_height = 18;
    cfg->playlists_row_height = 20;
    cfg->playlist_subtitle = MZT_PL_CLASSIC;
    strcpy(cfg->playlist_date_format, MZT_PL_DATE_DEFAULT);
    cfg->search_row_pad = 16;
    cfg->files_system_mode = false;
    cfg->files_row_height = 18;
    cfg->files_layout = 0; /* places */
    snprintf(cfg->files_sort_field, sizeof(cfg->files_sort_field), "name");
    cfg->files_sort_desc = false;
    cfg->files_sort_reverse_groups = false;
    cfg->files_start_dir[0] = '\0';
    cfg->history_row_height = 18;
    cfg->ext_grid_cover = 152;
    cfg->ext_list_row_height = 48;
    cfg->album_art_resolution = 512;

    snprintf(cfg->ti_align, sizeof(cfg->ti_align), "left");
    snprintf(cfg->ti_vert_align, sizeof(cfg->ti_vert_align), "top");
    cfg->ti_line_spacing = 2;
    cfg->ti_overflow_scroll = true;
    snprintf(cfg->ti_separator, sizeof(cfg->ti_separator), " · ");
    cfg->ti_item_spacing = 1;
    static const int DEF_TI_OPACITY[6] = {90, 55, 55, 42, 42, 36};
    static const int DEF_TI_SIZE[6] = {1, 0, 0, 0, 0, -1};
    for (int i = 0; i < 6; ++i) {
        cfg->ti_field_order[i] = i;
        cfg->ti_field_visible[i] = true;
        cfg->ti_field_opacity[i] = DEF_TI_OPACITY[i];
        cfg->ti_field_size[i] = DEF_TI_SIZE[i];
    }
    for (int i = 0; i < MZT_TI_META_COUNT; ++i) {
        cfg->ti_meta_order[i] = i;
        cfg->ti_meta_visible[i] = (i < 3);
        cfg->ti_meta_when[i] = 0;
    }

    mzt_col_table_init_tracks(&cfg->track_cols);
    mzt_col_table_init_queue(&cfg->queue_cols);
    mzt_col_table_init_playlists(&cfg->playlist_cols);
    mzt_col_table_init_history(&cfg->history_cols);
    mzt_col_table_init_files(&cfg->files_cols);
    mzt_col_table_init_ext_tracks(&cfg->ext_track_cols);
    mzt_layout_sync_cols_from_table(cfg);

    switch (preset) {
    case MZT_PRESET_CLASSIC:
        cfg->default_view = MZT_VIEW_LIBRARY;
        cfg->show_menu_bar = true;
        cfg->show_nav_bar = true;
        cfg->show_artist_sidebar = true;
        cfg->show_album_grid = true;
        cfg->show_right_sidebar = true;
        cfg->show_right_queue = true;
        cfg->show_right_track_info = true;
        cfg->show_right_album_art = true;
        cfg->show_status_bar = false;
        cfg->player_bar_bottom = false;
        break;
    case MZT_PRESET_QUEUE_FOCUS:
        cfg->default_view = MZT_VIEW_QUEUE;
        cfg->show_menu_bar = true;
        cfg->show_nav_bar = true;
        cfg->show_artist_sidebar = false;
        cfg->show_album_grid = false;
        cfg->show_right_sidebar = true;
        cfg->show_right_queue = false;
        cfg->show_right_track_info = true;
        cfg->show_right_album_art = true;
        cfg->show_status_bar = false;
        cfg->player_bar_bottom = false;
        break;
    case MZT_PRESET_COMPACT:
        cfg->default_view = MZT_VIEW_QUEUE;
        cfg->show_menu_bar = false;
        cfg->show_nav_bar = true;
        cfg->show_artist_sidebar = false;
        cfg->show_album_grid = false;
        cfg->show_right_sidebar = false;
        cfg->show_right_queue = false;
        cfg->show_right_track_info = false;
        cfg->show_right_album_art = false;
        cfg->show_status_bar = false;
        cfg->player_bar_bottom = true;
        break;
    }
}

bool mzt_layout_move_tab(mzt_layout_config *cfg, mzt_view tab, int delta) {
    if (cfg == NULL || delta == 0) return false;
    if ((int)tab < 0 || (int)tab >= MZT_NAV_TAB_COUNT) return false;
    int pos = -1;
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        if (cfg->tab_order[i] == tab) {
            pos = i;
            break;
        }
    }
    if (pos < 0) return false;
    int target = pos + (delta < 0 ? -1 : 1);
    return mzt_layout_swap_tabs(cfg, pos, target);
}

bool mzt_layout_swap_tabs(mzt_layout_config *cfg, int pos_a, int pos_b) {
    if (cfg == NULL || pos_a < 0 || pos_b < 0 ||
        pos_a >= MZT_NAV_TAB_COUNT || pos_b >= MZT_NAV_TAB_COUNT || pos_a == pos_b) {
        return false;
    }
    mzt_view tmp = cfg->tab_order[pos_b];
    cfg->tab_order[pos_b] = cfg->tab_order[pos_a];
    cfg->tab_order[pos_a] = tmp;
    return true;
}

bool mzt_layout_split_stable(const float sizes[], const float mins[], int count, float min_total) {
    if (sizes == NULL || mins == NULL || count <= 0) return false;
    float sum = 0.0f;
    for (int i = 0; i < count; ++i) {
        if (!isfinite(sizes[i]) || sizes[i] + 0.5f < mins[i]) {
            return false;
        }
        sum += sizes[i];
    }
    return sum + 0.5f >= min_total;
}

bool mzt_layout_equals(const mzt_layout_config *a, const mzt_layout_config *b) {
    if (a == NULL || b == NULL) return false;
    if (a->version != b->version || a->preset != b->preset || a->theme != b->theme ||
        a->default_view != b->default_view) return false;
    if (strcmp(a->skin_name, b->skin_name) != 0) return false;
    if (a->show_menu_bar != b->show_menu_bar ||
        a->compact_menu != b->compact_menu ||
        a->show_nav_bar != b->show_nav_bar ||
        a->show_artist_sidebar != b->show_artist_sidebar ||
        a->show_album_grid != b->show_album_grid ||
        a->show_tracks_pane != b->show_tracks_pane ||
        a->show_right_sidebar != b->show_right_sidebar ||
        a->show_right_queue != b->show_right_queue ||
        a->show_right_track_info != b->show_right_track_info ||
        a->show_right_album_art != b->show_right_album_art ||
        a->show_status_bar != b->show_status_bar ||
        a->interface_percent != b->interface_percent ||
        a->player_bar_bottom != b->player_bar_bottom) {
        return false;
    }
    if (fabsf(a->player_bar_height - b->player_bar_height) > 0.5f ||
        fabsf(a->player_cover_size - b->player_cover_size) > 0.5f ||
        a->rating_stars != b->rating_stars ||
        a->rating_half != b->rating_half ||
        a->preference_split != b->preference_split ||
        strcmp(a->volume_mode, b->volume_mode) != 0 ||
        strcmp(a->tabs_position, b->tabs_position) != 0 ||
        fabsf(a->tabs_width - b->tabs_width) > 0.5f) {
        return false;
    }
    if (fabsf(a->artist_sidebar_width - b->artist_sidebar_width) > 0.5f ||
        fabsf(a->right_sidebar_width - b->right_sidebar_width) > 0.5f ||
        fabsf(a->album_grid_ratio - b->album_grid_ratio) > 0.01f) {
        return false;
    }
    for (int i = 0; i < 3; ++i) {
        if (fabsf(a->lib_split_sizes[i] - b->lib_split_sizes[i]) > 0.5f ||
            fabsf(a->lib_split_mins[i] - b->lib_split_mins[i]) > 0.5f ||
            fabsf(a->right_split_sizes[i] - b->right_split_sizes[i]) > 0.5f) {
            return false;
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (fabsf(a->center_split_sizes[i] - b->center_split_sizes[i]) > 0.5f ||
            fabsf(a->center_split_mins[i] - b->center_split_mins[i]) > 0.5f ||
            fabsf(a->playlists_split_sizes[i] - b->playlists_split_sizes[i]) > 0.5f) {
            return false;
        }
    }
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        if (a->tab_order[i] != b->tab_order[i] || a->tab_visible[i] != b->tab_visible[i]) return false;
    }
    if (a->library_explorer_mode != b->library_explorer_mode ||
        a->artists_row_height != b->artists_row_height ||
        a->artists_show_counts != b->artists_show_counts ||
        strcmp(a->artists_group_by, b->artists_group_by) != 0 ||
        a->albums_art_size != b->albums_art_size ||
        strcmp(a->albums_sort, b->albums_sort) != 0 ||
        a->albums_sort_desc != b->albums_sort_desc ||
        a->albums_reverse_groups != b->albums_reverse_groups ||
        strcmp(a->albums_text_align, b->albums_text_align) != 0 ||
        a->tracks_row_height != b->tracks_row_height ||
        a->tracks_art_mode != b->tracks_art_mode ||
        a->tracks_art_fit != b->tracks_art_fit ||
        a->queue_row_height != b->queue_row_height ||
        a->rs_queue_row_height != b->rs_queue_row_height ||
        a->playlists_list_row_height != b->playlists_list_row_height ||
        a->playlists_row_height != b->playlists_row_height ||
        a->playlist_subtitle != b->playlist_subtitle ||
        strcmp(a->playlist_date_format, b->playlist_date_format) != 0 ||
        a->search_row_pad != b->search_row_pad ||
        a->files_system_mode != b->files_system_mode ||
        a->files_row_height != b->files_row_height ||
        a->files_layout != b->files_layout ||
        strcmp(a->files_start_dir, b->files_start_dir) != 0 ||
        strcmp(a->files_sort_field, b->files_sort_field) != 0 ||
        a->files_sort_desc != b->files_sort_desc ||
        a->files_sort_reverse_groups != b->files_sort_reverse_groups ||
        a->history_row_height != b->history_row_height ||
        a->ext_grid_cover != b->ext_grid_cover ||
        a->ext_list_row_height != b->ext_list_row_height ||
        a->album_art_resolution != b->album_art_resolution) {
        return false;
    }
    for (int i = 0; i < 4; ++i) {
        if (a->panel_order[i] != b->panel_order[i]) return false;
    }
    if (strcasecmp(a->ti_align, b->ti_align) != 0 ||
        strcasecmp(a->ti_vert_align, b->ti_vert_align) != 0 ||
        a->ti_line_justify != b->ti_line_justify ||
        a->ti_line_spacing != b->ti_line_spacing ||
        a->ti_overflow_scroll != b->ti_overflow_scroll ||
        strcmp(a->ti_separator, b->ti_separator) != 0 ||
        a->ti_item_spacing != b->ti_item_spacing) {
        return false;
    }
    for (int i = 0; i < 6; ++i) {
        if (a->ti_field_order[i] != b->ti_field_order[i] ||
            a->ti_field_visible[i] != b->ti_field_visible[i] ||
            a->ti_field_opacity[i] != b->ti_field_opacity[i] ||
            a->ti_field_size[i] != b->ti_field_size[i]) {
            return false;
        }
    }
    for (int i = 0; i < MZT_TI_META_COUNT; ++i) {
        if (a->ti_meta_order[i] != b->ti_meta_order[i] || a->ti_meta_visible[i] != b->ti_meta_visible[i] ||
            a->ti_meta_when[i] != b->ti_meta_when[i]) {
            return false;
        }
    }
    if (!mzt_col_table_equals(&a->track_cols, &b->track_cols) ||
        !mzt_col_table_equals(&a->queue_cols, &b->queue_cols) ||
        !mzt_col_table_equals(&a->playlist_cols, &b->playlist_cols) ||
        !mzt_col_table_equals(&a->history_cols, &b->history_cols) ||
        !mzt_col_table_equals(&a->files_cols, &b->files_cols) ||
        !mzt_col_table_equals(&a->ext_track_cols, &b->ext_track_cols)) {
        return false;
    }
    return true;
}

const char *mzt_preset_name(mzt_preset preset) {
    switch (preset) {
    case MZT_PRESET_QUEUE_FOCUS: return "queue-focus";
    case MZT_PRESET_COMPACT:     return "compact";
    default:                     return "classic";
    }
}

const char *mzt_preset_label(mzt_preset preset) {
    switch (preset) {
    case MZT_PRESET_QUEUE_FOCUS: return "Queue Focus";
    case MZT_PRESET_COMPACT:     return "Compact";
    default:                     return "Classic";
    }
}

bool mzt_preset_from_name(const char *name, mzt_preset *out) {
    if (name == NULL || out == NULL) return false;
    if (strcasecmp(name, "classic") == 0) {
        *out = MZT_PRESET_CLASSIC;
        return true;
    }
    if (strcasecmp(name, "queue-focus") == 0 || strcasecmp(name, "queue_focus") == 0) {
        *out = MZT_PRESET_QUEUE_FOCUS;
        return true;
    }
    if (strcasecmp(name, "compact") == 0) {
        *out = MZT_PRESET_COMPACT;
        return true;
    }
    return false;
}

const char *mzt_theme_name(mzt_theme_id theme) {
    switch (theme) {
    case MZT_THEME_DARK:   return "dark";
    case MZT_THEME_SYSTEM: return "system";
    default:               return "light";
    }
}

const char *mzt_theme_label(mzt_theme_id theme) {
    switch (theme) {
    case MZT_THEME_DARK:   return "Dark";
    case MZT_THEME_SYSTEM: return "System";
    default:               return "Light";
    }
}

bool mzt_theme_from_name(const char *name, mzt_theme_id *out) {
    if (name == NULL || out == NULL) return false;
    if (strcasecmp(name, "light") == 0 || strcasecmp(name, "adwaita-light") == 0) {
        *out = MZT_THEME_LIGHT;
        return true;
    }
    if (strcasecmp(name, "dark") == 0 || strcasecmp(name, "adwaita-dark") == 0) {
        *out = MZT_THEME_DARK;
        return true;
    }
    if (strcasecmp(name, "system") == 0 || strcasecmp(name, "auto") == 0 ||
        strcasecmp(name, "follow") == 0) {
        *out = MZT_THEME_SYSTEM;
        return true;
    }
    return false;
}

const char *mzt_view_name(mzt_view view) {
    switch (view) {
    case MZT_VIEW_QUEUE:       return "queue";
    case MZT_VIEW_LIBRARY:     return "library";
    case MZT_VIEW_PLAYLISTS:   return "playlists";
    case MZT_VIEW_SEARCH:      return "search";
    case MZT_VIEW_FILES:       return "files";
    case MZT_VIEW_HISTORY:     return "history";
    case MZT_VIEW_EXTENSIONS:  return "extensions";
    case MZT_VIEW_DIAGNOSTICS: return "diagnostics";
    default:                   return "library";
    }
}

const char *mzt_view_label(mzt_view view) {
    switch (view) {
    case MZT_VIEW_QUEUE:       return "Queue";
    case MZT_VIEW_LIBRARY:     return "Library";
    case MZT_VIEW_PLAYLISTS:   return "Playlists";
    case MZT_VIEW_SEARCH:      return "Search";
    case MZT_VIEW_FILES:       return "Files";
    case MZT_VIEW_HISTORY:     return "History";
    case MZT_VIEW_EXTENSIONS:  return "Extensions";
    case MZT_VIEW_DIAGNOSTICS: return "Diagnostics";
    default:                   return "Library";
    }
}

bool mzt_view_from_name(const char *name, mzt_view *out) {
    if (name == NULL || out == NULL) return false;
    if (strcasecmp(name, "queue") == 0) { *out = MZT_VIEW_QUEUE; return true; }
    if (strcasecmp(name, "library") == 0) { *out = MZT_VIEW_LIBRARY; return true; }
    if (strcasecmp(name, "playlists") == 0 || strcasecmp(name, "playlist") == 0) { *out = MZT_VIEW_PLAYLISTS; return true; }
    if (strcasecmp(name, "search") == 0) { *out = MZT_VIEW_SEARCH; return true; }
    if (strcasecmp(name, "files") == 0) { *out = MZT_VIEW_FILES; return true; }
    if (strcasecmp(name, "history") == 0) { *out = MZT_VIEW_HISTORY; return true; }
    if (strcasecmp(name, "extensions") == 0 || strcasecmp(name, "ext") == 0) { *out = MZT_VIEW_EXTENSIONS; return true; }
    if (strcasecmp(name, "diagnostics") == 0 || strcasecmp(name, "diag") == 0) { *out = MZT_VIEW_DIAGNOSTICS; return true; }
    return false;
}

static const char *bstr(bool v) {
    return v ? "true" : "false";
}

size_t mzt_layout_format_json(const mzt_layout_config *cfg, char *out, size_t cap) {
    if (cfg == NULL || out == NULL || cap == 0U) return 0U;

    char order_buf[256] = "";
    size_t op = 0U;
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        int n = snprintf(order_buf + op, sizeof(order_buf) - op, "%s\"%s\"",
                         i > 0 ? "," : "", mzt_view_name(cfg->tab_order[i]));
        if (n > 0 && op + (size_t)n < sizeof(order_buf)) op += (size_t)n;
    }

    char vis_buf[256] = "";
    size_t vp = 0U;
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        int n = snprintf(vis_buf + vp, sizeof(vis_buf) - vp, "%s\"%s\":%s",
                         i > 0 ? "," : "", mzt_view_name((mzt_view)i), bstr(cfg->tab_visible[i]));
        if (n > 0 && vp + (size_t)n < sizeof(vis_buf)) vp += (size_t)n;
    }

    int written = snprintf(
        out, cap,
        "{\n"
        "  \"version\": %d,\n"
        "  \"preset\": \"%s\",\n"
        "  \"theme\": \"%s\",\n"
        "  \"skin\": \"%s\",\n"
        "  \"default_view\": \"%s\",\n"
        "  \"show_menu_bar\": %s,\n"
        "  \"show_nav_bar\": %s,\n"
        "  \"show_artist_sidebar\": %s,\n"
        "  \"show_album_grid\": %s,\n"
        "  \"show_right_sidebar\": %s,\n"
        "  \"show_right_queue\": %s,\n"
        "  \"show_right_track_info\": %s,\n"
        "  \"show_right_album_art\": %s,\n"
        "  \"show_status_bar\": %s,\n"
        "  \"player_bar_bottom\": %s,\n"
        "  \"interface_percent\": %d,\n"
        "  \"artist_sidebar_width\": %.1f,\n"
        "  \"right_sidebar_width\": %.1f,\n"
        "  \"album_grid_ratio\": %.4f,\n"
        "  \"tab_order\": [%s],\n"
        "  \"tab_visible\": {%s},\n"
        "  \"columns\": {\n"
        "    \"index\": %s,\n"
        "    \"title\": %s,\n"
        "    \"artist\": %s,\n"
        "    \"album\": %s,\n"
        "    \"rating\": %s,\n"
        "    \"duration\": %s\n"
        "  }\n"
        "}\n",
        cfg->version,
        mzt_preset_name(cfg->preset),
        mzt_theme_name(cfg->theme),
        cfg->skin_name[0] ? cfg->skin_name : "classic",
        mzt_view_name(cfg->default_view),
        bstr(cfg->show_menu_bar),
        bstr(cfg->show_nav_bar),
        bstr(cfg->show_artist_sidebar),
        bstr(cfg->show_album_grid),
        bstr(cfg->show_right_sidebar),
        bstr(cfg->show_right_queue),
        bstr(cfg->show_right_track_info),
        bstr(cfg->show_right_album_art),
        bstr(cfg->show_status_bar),
        bstr(cfg->player_bar_bottom),
        cfg->interface_percent,
        (double)cfg->artist_sidebar_width,
        (double)cfg->right_sidebar_width,
        (double)cfg->album_grid_ratio,
        order_buf,
        vis_buf,
        bstr(cfg->col_index),
        bstr(cfg->col_title),
        bstr(cfg->col_artist),
        bstr(cfg->col_album),
        bstr(cfg->col_rating),
        bstr(cfg->col_duration));

    if (written < 0) {
        out[0] = '\0';
        return 0U;
    }
    return (size_t)written;
}

bool mzt_layout_parse_json(mzt_layout_config *cfg, const char *json_str, size_t len) {
    if (cfg == NULL || json_str == NULL || len == 0U) return false;
    mzt_json *root = mzt_json_parse(json_str, len);
    if (root == NULL || root->type != MZT_JSON_OBJECT) {
        mzt_json_free(root);
        return false;
    }

    mzt_preset pr = cfg->preset;
    const char *pstr = mzt_json_str(mzt_json_get(root, "preset"), NULL);
    if (pstr != NULL && mzt_preset_from_name(pstr, &pr)) {
        mzt_layout_apply_preset(cfg, pr);
    }

    const mzt_json *ver = mzt_json_get(root, "version");
    if (ver != NULL && ver->type == MZT_JSON_NUMBER) {
        cfg->version = (int)mzt_json_i64(ver, 1);
    }

    const char *th = mzt_json_str(mzt_json_get(root, "theme"), NULL);
    mzt_theme_id parsed_theme;
    if (th != NULL && mzt_theme_from_name(th, &parsed_theme)) {
        cfg->theme = parsed_theme;
    }

    const char *sk = mzt_json_str(mzt_json_get(root, "skin"), NULL);
    if (sk != NULL && mzt_paths_is_safe_name(sk)) {
        snprintf(cfg->skin_name, sizeof(cfg->skin_name), "%s", sk);
    }

    const char *dv = mzt_json_str(mzt_json_get(root, "default_view"), NULL);
    mzt_view parsed_view;
    if (dv != NULL && mzt_view_from_name(dv, &parsed_view)) {
        cfg->default_view = parsed_view;
    }

    cfg->show_menu_bar = mzt_json_bool(mzt_json_get(root, "show_menu_bar"), cfg->show_menu_bar);
    cfg->show_nav_bar = mzt_json_bool(mzt_json_get(root, "show_nav_bar"), cfg->show_nav_bar);
    cfg->show_artist_sidebar = mzt_json_bool(mzt_json_get(root, "show_artist_sidebar"), cfg->show_artist_sidebar);
    cfg->show_album_grid = mzt_json_bool(mzt_json_get(root, "show_album_grid"), cfg->show_album_grid);
    cfg->show_right_sidebar = mzt_json_bool(mzt_json_get(root, "show_right_sidebar"), cfg->show_right_sidebar);
    cfg->show_right_queue = mzt_json_bool(mzt_json_get(root, "show_right_queue"), cfg->show_right_queue);
    cfg->show_right_track_info = mzt_json_bool(mzt_json_get(root, "show_right_track_info"), cfg->show_right_track_info);
    cfg->show_right_album_art = mzt_json_bool(mzt_json_get(root, "show_right_album_art"), cfg->show_right_album_art);
    cfg->show_status_bar = mzt_json_bool(mzt_json_get(root, "show_status_bar"), cfg->show_status_bar);
    cfg->player_bar_bottom = mzt_json_bool(mzt_json_get(root, "player_bar_bottom"), cfg->player_bar_bottom);
    int size = (int)mzt_json_i64(mzt_json_get(root, "interface_percent"), cfg->interface_percent);
    if (size >= MZT_INTERFACE_MIN && size <= MZT_INTERFACE_MAX) cfg->interface_percent = size;

    float aw = (float)mzt_json_num(mzt_json_get(root, "artist_sidebar_width"), (double)cfg->artist_sidebar_width);
    if (aw >= 140.0f && aw <= 500.0f) {
        cfg->artist_sidebar_width = aw;
        cfg->lib_split_sizes[0] = aw;
    }
    float rw = (float)mzt_json_num(mzt_json_get(root, "right_sidebar_width"), (double)cfg->right_sidebar_width);
    if (rw >= 200.0f && rw <= 600.0f) {
        cfg->right_sidebar_width = rw;
        cfg->lib_split_sizes[2] = rw;
    }
    float ar = (float)mzt_json_num(mzt_json_get(root, "album_grid_ratio"), (double)cfg->album_grid_ratio);
    if (ar >= 0.20f && ar <= 0.80f && fabsf(ar - cfg->album_grid_ratio) > 0.005f) {
        cfg->album_grid_ratio = ar;
        cfg->center_split_sizes[0] = floorf(ar * 970.0f + 0.5f);
        cfg->center_split_sizes[1] = 970.0f - cfg->center_split_sizes[0];
    }

    const mzt_json *ord = mzt_json_get(root, "tab_order");
    if (ord != NULL && ord->type == MZT_JSON_ARRAY) {
        bool seen[MZT_NAV_TAB_COUNT] = {false};
        mzt_view next_order[MZT_NAV_TAB_COUNT];
        int count = 0;
        size_t n = mzt_json_len(ord);
        for (size_t i = 0U; i < n && count < MZT_NAV_TAB_COUNT; ++i) {
            const char *tname = mzt_json_str(mzt_json_at(ord, i), NULL);
            mzt_view tv;
            if (tname != NULL && mzt_view_from_name(tname, &tv) &&
                (int)tv >= 0 && (int)tv < MZT_NAV_TAB_COUNT && !seen[(int)tv]) {
                seen[(int)tv] = true;
                next_order[count++] = tv;
            }
        }
        for (int i = 0; i < MZT_NAV_TAB_COUNT && count < MZT_NAV_TAB_COUNT; ++i) {
            if (!seen[i]) {
                next_order[count++] = (mzt_view)i;
            }
        }
        for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
            cfg->tab_order[i] = next_order[i];
        }
    }

    const mzt_json *vis = mzt_json_get(root, "tab_visible");
    if (vis != NULL && vis->type == MZT_JSON_OBJECT) {
        for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
            const mzt_json *fv = mzt_json_get(vis, mzt_view_name((mzt_view)i));
            if (fv != NULL && fv->type == MZT_JSON_BOOL) {
                cfg->tab_visible[i] = fv->u.b;
            }
        }
    }

    const mzt_json *cols = mzt_json_get(root, "columns");
    if (cols != NULL && cols->type == MZT_JSON_OBJECT) {
        cfg->col_index = mzt_json_bool(mzt_json_get(cols, "index"), cfg->col_index);
        cfg->col_title = true;
        cfg->col_artist = mzt_json_bool(mzt_json_get(cols, "artist"), cfg->col_artist);
        cfg->col_album = mzt_json_bool(mzt_json_get(cols, "album"), cfg->col_album);
        cfg->col_rating = mzt_json_bool(mzt_json_get(cols, "rating"), cfg->col_rating);
        cfg->col_duration = mzt_json_bool(mzt_json_get(cols, "duration"), cfg->col_duration);
        mzt_layout_sync_table_from_legacy_cols(cfg);
    }

    mzt_json_free(root);
    return true;
}

static void mkdir_parent(const char *path) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash == path) return;
    char tmp[PATH_MAX];
    size_t len = (size_t)(slash - path);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, path, len);
    tmp[len] = '\0';
    for (size_t i = 1U; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0755);
}

bool mzt_layout_load_json_file(mzt_layout_config *cfg, const char *path, char *err, size_t err_cap) {
    if (cfg == NULL || path == NULL || path[0] == '\0') {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid layout path");
        return false;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "open %s: %s", path, strerror(errno));
        return false;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 262144L) {
        fclose(fp);
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid layout file size");
        return false;
    }
    rewind(fp);
    char *buf = (char *)malloc((size_t)sz + 1U);
    if (buf == NULL) {
        fclose(fp);
        return false;
    }
    size_t rd = fread(buf, 1U, (size_t)sz, fp);
    fclose(fp);
    buf[rd] = '\0';
    bool ok = mzt_layout_parse_json(cfg, buf, rd);
    free(buf);
    if (!ok && err != NULL && err_cap > 0U) {
        snprintf(err, err_cap, "failed parsing layout JSON: %s", path);
    }
    return ok;
}

bool mzt_layout_save_json_file(const mzt_layout_config *cfg, const char *path, char *err, size_t err_cap) {
    if (cfg == NULL || path == NULL || path[0] == '\0') {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "invalid layout path");
        return false;
    }
    mkdir_parent(path);
    char buf[4096];
    size_t len = mzt_layout_format_json(cfg, buf, sizeof(buf));
    if (len == 0U || len >= sizeof(buf)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "layout JSON overflow");
        return false;
    }
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "write %s: %s", path, strerror(errno));
        return false;
    }
    size_t wr = fwrite(buf, 1U, len, fp);
    int cl = fclose(fp);
    if (wr != len || cl != 0) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "write failed for %s", path);
        return false;
    }
    return true;
}
