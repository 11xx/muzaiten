#include "layout_config.h"
#include "json.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static void set_default_tabs(mzt_layout_config *cfg) {
    cfg->tab_order[0] = MZT_VIEW_QUEUE;
    cfg->tab_order[1] = MZT_VIEW_LIBRARY;
    cfg->tab_order[2] = MZT_VIEW_PLAYLISTS;
    cfg->tab_order[3] = MZT_VIEW_SEARCH;
    cfg->tab_order[4] = MZT_VIEW_FILES;
    cfg->tab_order[5] = MZT_VIEW_HISTORY;
    cfg->tab_order[6] = MZT_VIEW_EXTENSIONS;
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        cfg->tab_visible[i] = true;
    }
}

void mzt_layout_apply_preset(mzt_layout_config *cfg, mzt_preset preset) {
    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->version = 2;
    cfg->preset = preset;
    cfg->theme = MZT_THEME_LIGHT;
    cfg->artist_sidebar_width = 198.0f;
    cfg->right_sidebar_width = 294.0f;
    cfg->album_grid_ratio = 0.50f;
    set_default_tabs(cfg);

    cfg->col_index = true;
    cfg->col_title = true;
    cfg->col_artist = true;
    cfg->col_album = true;
    cfg->col_rating = true;
    cfg->col_duration = true;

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
    if (target < 0 || target >= MZT_NAV_TAB_COUNT) return false;
    mzt_view tmp = cfg->tab_order[target];
    cfg->tab_order[target] = cfg->tab_order[pos];
    cfg->tab_order[pos] = tmp;
    return true;
}

bool mzt_layout_equals(const mzt_layout_config *a, const mzt_layout_config *b) {
    if (a == NULL || b == NULL) return false;
    if (a->version != b->version || a->preset != b->preset || a->theme != b->theme ||
        a->default_view != b->default_view) return false;
    if (a->show_menu_bar != b->show_menu_bar ||
        a->show_nav_bar != b->show_nav_bar ||
        a->show_artist_sidebar != b->show_artist_sidebar ||
        a->show_album_grid != b->show_album_grid ||
        a->show_right_sidebar != b->show_right_sidebar ||
        a->show_right_queue != b->show_right_queue ||
        a->show_right_track_info != b->show_right_track_info ||
        a->show_right_album_art != b->show_right_album_art ||
        a->show_status_bar != b->show_status_bar ||
        a->player_bar_bottom != b->player_bar_bottom) {
        return false;
    }
    if (fabsf(a->artist_sidebar_width - b->artist_sidebar_width) > 0.5f ||
        fabsf(a->right_sidebar_width - b->right_sidebar_width) > 0.5f ||
        fabsf(a->album_grid_ratio - b->album_grid_ratio) > 0.01f) {
        return false;
    }
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        if (a->tab_order[i] != b->tab_order[i] || a->tab_visible[i] != b->tab_visible[i]) return false;
    }
    if (a->col_index != b->col_index ||
        a->col_title != b->col_title ||
        a->col_artist != b->col_artist ||
        a->col_album != b->col_album ||
        a->col_rating != b->col_rating ||
        a->col_duration != b->col_duration) {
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
    return theme == MZT_THEME_DARK ? "dark" : "light";
}

const char *mzt_theme_label(mzt_theme_id theme) {
    return theme == MZT_THEME_DARK ? "Dark" : "Light";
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
        "  \"artist_sidebar_width\": %.1f,\n"
        "  \"right_sidebar_width\": %.1f,\n"
        "  \"album_grid_ratio\": %.2f,\n"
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
        cfg->version = (int)mzt_json_i64(ver, 2);
    }

    const char *th = mzt_json_str(mzt_json_get(root, "theme"), NULL);
    mzt_theme_id parsed_theme;
    if (th != NULL && mzt_theme_from_name(th, &parsed_theme)) {
        cfg->theme = parsed_theme;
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

    float aw = (float)mzt_json_num(mzt_json_get(root, "artist_sidebar_width"), (double)cfg->artist_sidebar_width);
    if (aw >= 140.0f && aw <= 360.0f) cfg->artist_sidebar_width = aw;
    float rw = (float)mzt_json_num(mzt_json_get(root, "right_sidebar_width"), (double)cfg->right_sidebar_width);
    if (rw >= 200.0f && rw <= 460.0f) cfg->right_sidebar_width = rw;
    float ar = (float)mzt_json_num(mzt_json_get(root, "album_grid_ratio"), (double)cfg->album_grid_ratio);
    if (ar >= 0.25f && ar <= 0.75f) cfg->album_grid_ratio = ar;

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
        cfg->col_title = mzt_json_bool(mzt_json_get(cols, "title"), cfg->col_title);
        cfg->col_artist = mzt_json_bool(mzt_json_get(cols, "artist"), cfg->col_artist);
        cfg->col_album = mzt_json_bool(mzt_json_get(cols, "album"), cfg->col_album);
        cfg->col_rating = mzt_json_bool(mzt_json_get(cols, "rating"), cfg->col_rating);
        cfg->col_duration = mzt_json_bool(mzt_json_get(cols, "duration"), cfg->col_duration);
        /* Title always remains visible so rows are never empty */
        cfg->col_title = true;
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
