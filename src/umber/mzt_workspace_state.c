#include "mzt_workspace_state.h"
#include "mzt_layout_dsl.h"
#include "files_types.h"

#include <sys/stat.h>
#include <umber-shell/plat.h>

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { FILES_EXPANDED_MAX = 512 };

static void ccopy(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0U) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1U;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void mzt_workspace_compute_base_hash(const char *base_path, mzt_preset fallback_preset,
                                     char out_sha256[65], bool *out_from_disk) {
    if (out_from_disk != NULL) *out_from_disk = false;
    if (out_sha256 == NULL) return;
    out_sha256[0] = '\0';

    if (base_path != NULL && base_path[0] != '\0' && access(base_path, R_OK) == 0 &&
        ush_sha256_file_hex(base_path, out_sha256) == USH_OK) {
        if (out_from_disk != NULL) *out_from_disk = true;
        return;
    }

    mzt_layout_config def_cfg;
    mzt_layout_apply_preset(&def_cfg, fallback_preset);
    char buf[8192];
    size_t len = mzt_layout_dsl_format_builtin_base(&def_cfg, buf, sizeof(buf));
    ush_sha256_hex((const unsigned char *)buf, len, out_sha256);
}

/* Development builds wrote these while the built-in text named the Files layout. */
static bool is_former_preset_hash(mzt_preset preset, const char *sha256) {
    static const char *const former[] = {
        "7075a545f9270016b3fb63675196d7190fe051af6143ad809ec2461f46577dc5",
        "2620f014b3f04bef0810170b4216a77a1a1ae20cbde80c3e349599560eb1ee54",
        "83b28b3602f17b0cb41132d88f16eeb2273561e92ed924baadbcbccac8f23e02",
    };
    return (size_t)preset < sizeof(former) / sizeof(former[0]) && strcmp(former[preset], sha256) == 0;
}

static bool read_whole_file(const char *path, char **out_buf, size_t *out_len) {
    if (path == NULL || out_buf == NULL || out_len == NULL) return false;
    *out_buf = NULL;
    *out_len = 0U;
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return false;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 262144L) {
        fclose(fp);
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
    if (rd != (size_t)sz) {
        free(buf);
        return false;
    }
    buf[rd] = '\0';
    *out_buf = buf;
    *out_len = rd;
    return true;
}

static void read_base_header(const char *text, char path[PATH_MAX], char sha256[65]) {
    path[0] = '\0';
    sha256[0] = '\0';
    for (const char *line = text; *line == '#' || *line == '@';) {
        size_t len = strcspn(line, "\r\n");
        if (len > 18U && len - 18U < PATH_MAX && strncmp(line, "@base_layout_path ", 18U) == 0) {
            memcpy(path, line + 18, len - 18U);
            path[len - 18U] = '\0';
        } else if (len == 84U && strncmp(line, "@base_layout_sha256 ", 20U) == 0) {
            memcpy(sha256, line + 20, 64U);
            sha256[64] = '\0';
        }
        line += len;
        line += strspn(line, "\r\n");
    }
}

/* Replaces the hash of a preset with the one it has now. */
static bool current_preset_hash(char sha256[65]) {
    for (int preset = MZT_PRESET_CLASSIC; preset <= MZT_PRESET_COMPACT; ++preset) {
        char hash[65];
        mzt_workspace_compute_base_hash(NULL, (mzt_preset)preset, hash, NULL);
        if (strcmp(hash, sha256) != 0 && !is_former_preset_hash((mzt_preset)preset, sha256)) continue;
        memcpy(sha256, hash, sizeof(hash));
        return true;
    }
    return false;
}

/* A layout file is one base however often it is edited. Without a file, each preset is one. */
static bool parked_state_file(const char *ws_path, const char *base_path, const char *preset_hash,
                              char out[PATH_MAX]) {
    char key[PATH_MAX + 66], hash[65] = "";
    int n = snprintf(key, sizeof(key), "%s\n%s", base_path, preset_hash);
    if (n <= 0 || (size_t)n >= sizeof(key)) return false;
    ush_sha256_hex((const unsigned char *)key, (size_t)n, hash);
    n = snprintf(out, PATH_MAX, "%s.%.16s", ws_path, hash);
    return hash[0] != '\0' && n > 0 && n < PATH_MAX;
}

/* Parks the adjustments of another layout or preset and takes back those of this one. A base with
 * a file keeps its place also while that file is refused. False leaves the adjustments of the
 * other layout in the active file, also when that file cannot be read. */
static bool switch_base(const char *ws_path, const char *base_path, bool has_file, const char *base_sha256) {
    char *text = NULL;
    size_t len = 0U;
    char old_path[PATH_MAX] = "", old_sha[65] = "", parked[PATH_MAX];
    struct stat st;
    if (read_whole_file(ws_path, &text, &len)) read_base_header(text, old_path, old_sha);
    else if (stat(ws_path, &st) == 0 ? st.st_size > 0 : errno != ENOENT) return false;
    free(text);
    if (old_sha[0] != '\0') {
        bool same_path = old_path[0] == '\0' || strcmp(old_path, base_path) == 0;
        bool old_preset = current_preset_hash(old_sha);
        bool other_preset = old_preset && !has_file && strcmp(old_sha, base_sha256) != 0;
        if (same_path && !other_preset) return true;
        if (!parked_state_file(ws_path, old_path[0] != '\0' ? old_path : base_path, old_preset ? old_sha : "", parked) ||
            rename(ws_path, parked) != 0) return false;
    }
    if (!parked_state_file(ws_path, base_path, has_file ? "" : base_sha256, parked)) return false;
    return rename(parked, ws_path) == 0 || errno == ENOENT;
}

bool mzt_workspace_load(const mzt_paths *paths, const char *base_layout_path,
                        mzt_preset fallback_preset, mzt_layout_config *out_cfg,
                        mzt_workspace_load_result *out_res, char *err, size_t err_cap) {
    if (out_cfg == NULL) return false;

    mzt_workspace_load_result res;
    memset(&res, 0, sizeof(res));

    char eff_base[PATH_MAX] = "";
    if (base_layout_path != NULL && base_layout_path[0] != '\0') {
        ccopy(eff_base, sizeof(eff_base), base_layout_path);
    } else if (paths != NULL) {
        mzt_paths_layout_file(paths, eff_base, sizeof(eff_base));
    }
    ccopy(res.base_layout_path, sizeof(res.base_layout_path), eff_base);

    /* 1. Load base .layout (or built-in preset fallback) and compute its SHA-256. */
    mzt_layout_apply_preset(out_cfg, fallback_preset);
    bool from_disk = false;
    bool base_refused = false;
    mzt_workspace_compute_base_hash(eff_base, fallback_preset, res.base_layout_sha256, &from_disk);
    if (from_disk) {
        char lerr[256] = "";
        if (mzt_layout_dsl_load_file(out_cfg, eff_base, lerr, sizeof(lerr))) {
            res.loaded_base_from_disk = true;
        } else {
            if (err != NULL && err_cap > 0U) ccopy(err, err_cap, lerr);
            /* Fall back to preset cleanly without aborting startup. */
            mzt_layout_apply_preset(out_cfg, fallback_preset);
            mzt_workspace_compute_base_hash(NULL, fallback_preset, res.base_layout_sha256, NULL);
            from_disk = false;
            base_refused = true;
        }
    }

    /* 2. Inspect <state>/umber/workspace.state and compare stored SHA-256. */
    char ws_path[PATH_MAX] = "";
    if (paths != NULL) {
        mzt_paths_workspace_state_file(paths, ws_path, sizeof(ws_path));
    }
    if (ws_path[0] != '\0' && !switch_base(ws_path, eff_base, from_disk || base_refused, res.base_layout_sha256)) {
        res.workspace_locked = true;
        if (err != NULL && err_cap > 0U && err[0] == '\0')
            snprintf(err, err_cap, "The saved layout adjustments could not be read or set aside, so changes are not saved");
    }
    char *ws_buf = NULL;
    size_t ws_len = 0U;
    if (ws_path[0] != '\0' && !res.workspace_locked && read_whole_file(ws_path, &ws_buf, &ws_len)) {
        char stored_path[PATH_MAX] = "";
        char stored_sha[65] = "";
        size_t pos = 0U;
        size_t body_start = 0U;

        while (pos < ws_len) {
            size_t ls = pos;
            while (pos < ws_len && ws_buf[pos] != '\n') pos++;
            size_t le = pos;
            if (pos < ws_len && ws_buf[pos] == '\n') pos++;
            size_t raw_le = le;
            if (le > ls && ws_buf[le - 1U] == '\r') le--;

            if (le == ls || ws_buf[ls] == '#') {
                body_start = pos;
                continue;
            }
            if (ws_buf[ls] == '@') {
                size_t llen = le - ls;
                if (llen > 18U && strncmp(ws_buf + ls, "@base_layout_path ", 18U) == 0) {
                    size_t vlen = llen - 18U;
                    if (vlen >= sizeof(stored_path)) vlen = sizeof(stored_path) - 1U;
                    memcpy(stored_path, ws_buf + ls + 18U, vlen);
                    stored_path[vlen] = '\0';
                } else if (llen > 20U && strncmp(ws_buf + ls, "@base_layout_sha256 ", 20U) == 0) {
                    size_t vlen = llen - 20U;
                    if (vlen >= sizeof(stored_sha)) vlen = sizeof(stored_sha) - 1U;
                    memcpy(stored_sha, ws_buf + ls + 20U, vlen);
                    stored_sha[vlen] = '\0';
                }
                body_start = pos;
                (void)raw_le;
                continue;
            }
            body_start = ls;
            break;
        }

        bool sha_matches = (stored_sha[0] != '\0' && strcmp(stored_sha, res.base_layout_sha256) == 0) ||
                           (!from_disk && is_former_preset_hash(fallback_preset, stored_sha));
        bool path_matches = (stored_path[0] == '\0' || strcmp(stored_path, eff_base) == 0);
        /* A refused file says nothing about the wanted layout. Keep the last one, with the hash
         * it was saved against, so that a repaired file is still recognized as edited. */
        bool keep_last = base_refused && stored_sha[0] != '\0' && path_matches;

        if ((sha_matches || keep_last) && path_matches && body_start < ws_len) {
            mzt_layout_config delta_cfg = *out_cfg;
            if (mzt_layout_dsl_parse(&delta_cfg, ws_buf + body_start, ws_len - body_start,
                                     ws_path, NULL, 0U)) {
                *out_cfg = delta_cfg;
                res.applied_workspace_state = true;
                if (keep_last) ccopy(res.base_layout_sha256, sizeof(res.base_layout_sha256), stored_sha);
            }
        } else if (stored_sha[0] != '\0' && !sha_matches && !base_refused) {
            /* User edited .layout on disk: edited .layout wins immediately!
             * Clear stale workspace deltas and record the new base hash. */
            res.base_hash_changed = true;
            snprintf(res.notice, sizeof(res.notice), "Reloaded layout from config");
            (void)mzt_workspace_save_runtime(paths, eff_base, res.base_layout_sha256, out_cfg, NULL, 0U);
        }
        free(ws_buf);
    }

    if (out_res != NULL) *out_res = res;
    return true;
}

bool mzt_workspace_save_runtime(const mzt_paths *paths, const char *base_layout_path,
                                const char *base_layout_sha256,
                                const mzt_layout_config *cfg,
                                char *err, size_t err_cap) {
    if (paths == NULL || cfg == NULL) return false;
    char ws_path[PATH_MAX];
    mzt_paths_workspace_state_file(paths, ws_path, sizeof(ws_path));
    if (ws_path[0] == '\0') return false;

    char body[MZT_LAYOUT_DSL_CAP];
    size_t blen = mzt_layout_dsl_format(cfg, body, sizeof(body));
    if (blen == 0U || blen >= sizeof(body)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "workspace state overflow");
        return false;
    }

    /* The workspace loader expects the base-layout header and DSL body. */
    char full[MZT_LAYOUT_DSL_CAP + PATH_MAX + 256];
    int n = snprintf(full, sizeof(full),
                     "# Muzaiten runtime workspace state (auto-managed under state dir)\n"
                     "@base_layout_path %s\n"
                     "@base_layout_sha256 %s\n"
                     "%s",
                     base_layout_path != NULL ? base_layout_path : "",
                     base_layout_sha256 != NULL ? base_layout_sha256 : "",
                     body);
    if (n <= 0 || (size_t)n >= sizeof(full)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "workspace state format overflow");
        return false;
    }
    ush_status status = ush_file_write_atomic(ws_path, full, (size_t)n);
    if (status != USH_OK && err != NULL && err_cap > 0U) {
        snprintf(err, err_cap, "workspace state write failed (%s)", ush_status_name(status));
    }
    return status == USH_OK;
}

bool mzt_workspace_save_to_config(const mzt_paths *paths, const char *config_layout_path,
                                  const mzt_layout_config *cfg,
                                  char out_new_sha256[65],
                                  char *err, size_t err_cap) {
    if (cfg == NULL) return false;
    char dst[PATH_MAX] = "";
    if (config_layout_path != NULL && config_layout_path[0] != '\0') {
        ccopy(dst, sizeof(dst), config_layout_path);
    } else if (paths != NULL) {
        mzt_paths_layout_file(paths, dst, sizeof(dst));
    }
    if (dst[0] == '\0') {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "no config layout path");
        return false;
    }

    if (!mzt_layout_dsl_save_file(cfg, dst, err, err_cap)) {
        return false;
    }

    char sha[65] = "";
    if (ush_sha256_file_hex(dst, sha) != USH_OK) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "failed hashing saved layout");
        return false;
    }
    if (out_new_sha256 != NULL) {
        memcpy(out_new_sha256, sha, 65U);
    }

    /* Update workspace.state hash tag to match the freshly written config file. */
    if (paths != NULL) {
        (void)mzt_workspace_save_runtime(paths, dst, sha, cfg, NULL, 0U);
    }
    return true;
}

bool mzt_workspace_reset_to_base(const mzt_paths *paths, const char *base_layout_path,
                                 mzt_preset fallback_preset, mzt_layout_config *out_cfg,
                                 char out_base_sha256[65],
                                 char *err, size_t err_cap) {
    if (out_cfg == NULL) return false;
    if (paths != NULL) {
        char ws_path[PATH_MAX];
        mzt_paths_workspace_state_file(paths, ws_path, sizeof(ws_path));
        if (ws_path[0] != '\0') {
            (void)unlink(ws_path);
            char base[PATH_MAX] = "", hash[65], parked[PATH_MAX];
            if (base_layout_path != NULL && base_layout_path[0] != '\0') ccopy(base, sizeof(base), base_layout_path);
            else mzt_paths_layout_file(paths, base, sizeof(base));
            bool from_disk = false;
            mzt_workspace_compute_base_hash(base, fallback_preset, hash, &from_disk);
            if (parked_state_file(ws_path, base, from_disk ? "" : hash, parked)) (void)unlink(parked);
        }
    }
    mzt_workspace_load_result res;
    bool ok = mzt_workspace_load(paths, base_layout_path, fallback_preset, out_cfg, &res, err, err_cap);
    if (ok && out_base_sha256 != NULL) {
        memcpy(out_base_sha256, res.base_layout_sha256, 65U);
    }
    return ok;
}

/* The key is independent of C member names so old session files remain readable. */
#define SESSION_FIELDS(F) \
    F(INT, window_w, window.w) \
    F(INT, window_h, window.h) \
    F(BOOL, has_window_pos, window.has_pos) \
    F(INT, window_x, window.x) \
    F(INT, window_y, window.y) \
    F(BOOL, window_maximized, window.maximized) \
    F(BOOL, tray_explained, window.tray_explained) \
    F(BOOL, window_fullscreen, window.fullscreen) \
    F(VIEW, active_view, active_view) \
    F(FLAG, library_explorer, library_explorer) \
    F(TEXT, explorer_expanded_album, explorer_expanded_album) \
    F(TEXT, explorer_expanded_album_key, explorer_expanded_album_key) \
    F(TEXT, selected_facet, selected_facet) \
    F(TEXT, selected_album, selected_album) \
    F(TEXT, selected_album_key, selected_album_key) \
    F(INT, selected_playlist, selected_playlist) \
    F(ID, selected_playlist_id, selected_playlist_id) \
    F(TEXT, selected_playlist_core_id, selected_playlist_core_id) \
    F(TEXT, selected_playlist_name, selected_playlist_name) \
    F(BOOL, selected_is_snapshot, selected_is_snapshot) \
    F(TEXT, selected_snapshot_key, selected_snapshot_key) \
    F(FLAG, files_freeroam, files_freeroam) \
    F(BOOL, files_show_unsupported, files_show_unsupported) \
    F(TEXT, files_current_path, files_current_path) \
    F(PATH, files_lib_path, files_lib_path) \
    F(PATH, files_freeroam_path, files_freeroam_path) \
    F(TEXT, search_query, search_query) \
    F(INT, track_sort_col, track_sort_col) \
    F(BOOL, track_sort_desc, track_sort_desc) \
    F(INT, analysis_power, analysis_power) \
    F(INT, lib_focus_panel, lib_focus_panel) \
    F(BOOL, saved_queue_group_0_open, saved_queue_group_open[0]) \
    F(BOOL, saved_queue_group_1_open, saved_queue_group_open[1]) \
    F(BOOL, saved_queue_group_2_open, saved_queue_group_open[2]) \
    F(TEXT, ext_sec_collapsed, ext_sec_collapsed) \
    F(SCROLL, queue_scroll_y, queue_scroll_y) \
    F(SCROLL, library_scroll_y, library_scroll_y) \
    F(SCROLL, search_scroll_y, search_scroll_y) \
    F(SCROLL, facet_scroll_y, facet_scroll_y) \
    F(SCROLL, album_scroll_y, album_scroll_y) \
    F(SCROLL, rs_queue_scroll_y, rs_queue_scroll_y) \
    F(SCROLL, playlist_sidebar_scroll_y, playlist_sidebar_scroll_y) \
    F(SCROLL, files_scroll_y, files_scroll_y) \
    F(SCROLL, ext_scroll_y, ext_scroll_y) \
    F(SCROLL, history_scroll_y, history_scroll_y[0]) \
    F(SCROLL, scrobblers_scroll_y, history_scroll_y[1])

static int64_t parse_number(const char *value, int64_t fallback) {
    char *end;
    errno = 0;
    intmax_t n = strtoimax(value, &end, 10);
    return end != value && *end == '\0' && errno == 0 ? n : fallback;
}

static int parse_int(const char *value, int fallback) {
    int64_t n = parse_number(value, fallback);
    return n >= INT_MIN && n <= INT_MAX ? (int)n : fallback;
}

static double parse_scroll(const char *value) {
    char *end;
    double y = strtod(value, &end);
    return *end == '\0' && isfinite(y) && y > 0.0 && y < (double)INT_MAX ? y : 0.0;
}

static bool parse_bool(const char *value) {
    return strcmp(value, "1") == 0 || strcmp(value, "yes") == 0;
}

/* A line break or backslash in a value is escaped in versioned session files. */
static void session_copy_text(char *dst, size_t cap, const char *src, bool escaped) {
    if (!escaped) {
        ccopy(dst, cap, src);
        return;
    }
    size_t n = 0U;
    while (*src != '\0' && n + 1U < cap) {
        char c = *src++;
        if (c == '\\' && *src != '\0') {
            c = *src++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
        }
        dst[n++] = c;
    }
    dst[n] = '\0';
}

static void session_parse_field(mzt_session_state *out, const char *key, const char *value, bool escaped) {
#define READ_BOOL(field) out->field = parse_bool(value)
#define READ_INT(field) out->field = parse_int(value, out->field)
#define READ_ID(field) out->field = parse_number(value, out->field)
#define READ_SCROLL(field) out->field = parse_scroll(value)
#define READ_TEXT(field) session_copy_text(out->field, sizeof(out->field), value, escaped)
#define READ_PATH(field) READ_TEXT(field); out->has_##field = true
#define READ_FLAG(field) READ_BOOL(field); out->has_##field = true
#define READ_VIEW(field) out->has_##field = mzt_view_from_name(value, &out->field)
#define READ_FIELD(type, name, field) if (strcmp(key, #name) == 0) { READ_##type(field); return; }
    SESSION_FIELDS(READ_FIELD)
#undef READ_FIELD
#undef READ_VIEW
#undef READ_FLAG
#undef READ_PATH
#undef READ_TEXT
#undef READ_SCROLL
#undef READ_ID
#undef READ_INT
#undef READ_BOOL
}

bool mzt_session_load(const mzt_paths *paths, mzt_session_state *out) {
    if (paths == NULL || out == NULL) return false;
    char spath[PATH_MAX];
    mzt_paths_session_state_file(paths, spath, sizeof(spath));
    FILE *fp = fopen(spath, "r");
    if (fp == NULL) return false;

    memset(out, 0, sizeof(*out));
    out->selected_playlist = -1;
    out->track_sort_col = -1;
    out->lib_focus_panel = -1;
    bool escaped = false;
    char line[2 * PATH_MAX + 128];
    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0U && (line[len - 1U] == '\n' || line[len - 1U] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0U || line[0] == '#') continue;
        if (strcmp(line, "escaped_values=1") == 0) {
            escaped = true;
            continue;
        }
        char *eq = strchr(line, '=');
        if (eq == NULL) continue;
        *eq = '\0';
        session_parse_field(out, line, eq + 1, escaped);
    }
    bool ok = !ferror(fp);
    fclose(fp);
    if (out->has_files_freeroam && out->files_current_path[0] != '\0') {
        if (out->files_freeroam && !out->has_files_freeroam_path) {
            ccopy(out->files_freeroam_path, sizeof(out->files_freeroam_path), out->files_current_path);
            out->has_files_freeroam_path = true;
        } else if (!out->files_freeroam && !out->has_files_lib_path) {
            ccopy(out->files_lib_path, sizeof(out->files_lib_path), out->files_current_path);
            out->has_files_lib_path = true;
        }
    }
    return ok;
}

static void session_escape_text(char *dst, const char *src) {
    for (; *src != '\0'; ++src) {
        switch (*src) {
        case '\n': *dst++ = '\\'; *dst++ = 'n'; break;
        case '\r': *dst++ = '\\'; *dst++ = 'r'; break;
        case '\\': *dst++ = '\\'; *dst++ = '\\'; break;
        default: *dst++ = *src; break;
        }
    }
    *dst = '\0';
}

bool mzt_session_save(const mzt_paths *paths, const mzt_session_state *st) {
    if (paths == NULL || st == NULL) return false;
    char spath[PATH_MAX];
    mzt_paths_session_state_file(paths, spath, sizeof(spath));

    char buf[2 * sizeof(*st) + 4096];
    char text[2 * sizeof(st->files_current_path)];
    size_t used = sizeof("# Muzaiten ephemeral session state\nescaped_values=1\n") - 1U;
    memcpy(buf, "# Muzaiten ephemeral session state\nescaped_values=1\n", used);
#define WRITE_VAL(name, fmt, val) do { \
    int n = snprintf(buf + used, sizeof(buf) - used, name "=" fmt "\n", val); \
    if (n < 0 || (size_t)n >= sizeof(buf) - used) return false; \
    used += (size_t)n; \
} while (0)
#define WRITE_BOOL(name, field) WRITE_VAL(name, "%d", st->field ? 1 : 0)
#define WRITE_INT(name, field) WRITE_VAL(name, "%d", st->field)
#define WRITE_ID(name, field) WRITE_VAL(name, "%" PRId64, st->field)
#define WRITE_SCROLL(name, field) WRITE_VAL(name, "%.17g", st->field)
#define WRITE_TEXT(name, field) session_escape_text(text, st->field); WRITE_VAL(name, "%s", text)
#define WRITE_PATH(name, field) WRITE_TEXT(name, field)
#define WRITE_FLAG(name, field) WRITE_BOOL(name, field)
#define WRITE_VIEW(name, field) WRITE_VAL(name, "%s", mzt_view_name(st->field))
#define WRITE_FIELD(type, name, field) WRITE_##type(#name, field);
    SESSION_FIELDS(WRITE_FIELD)
#undef WRITE_FIELD
#undef WRITE_VIEW
#undef WRITE_FLAG
#undef WRITE_PATH
#undef WRITE_TEXT
#undef WRITE_SCROLL
#undef WRITE_ID
#undef WRITE_INT
#undef WRITE_BOOL
#undef WRITE_VAL
    return ush_file_write_atomic(spath, buf, used) == USH_OK;
}

static void files_state_path(const mzt_paths *paths, char *out, size_t cap) {
    char dir[PATH_MAX];
    out[0] = '\0';
    if (paths->state_dir[0] == '\0') return;
    mzt_paths_state_dir_umber(paths, dir, sizeof(dir));
    if (snprintf(out, cap, "%s/files.state", dir) >= (int)cap) out[0] = '\0';
}

static void files_folders_append(char ***list, int *count, int max, const char *path) {
    if (path[0] != '/' || *count >= max) return;
    char **grown = realloc(*list, (size_t)(*count + 1) * sizeof(*grown));
    if (grown == NULL) return;
    *list = grown;
    char *copy = strdup(path);
    if (copy != NULL) grown[(*count)++] = copy;
}

void mzt_files_folders_free(mzt_files_folders *folders) {
    if (folders == NULL) return;
    for (int i = 0; i < folders->pinned_count; ++i) free(folders->pinned[i]);
    for (int i = 0; i < folders->recent_count; ++i) free(folders->recent[i]);
    for (int i = 0; i < folders->expanded_count; ++i) free(folders->expanded[i]);
    free(folders->pinned);
    free(folders->recent);
    free(folders->expanded);
    *folders = (mzt_files_folders){0};
}

bool mzt_files_folders_load(const mzt_paths *paths, mzt_files_folders *out) {
    if (paths == NULL || out == NULL) return false;
    *out = (mzt_files_folders){0};
    char file[PATH_MAX];
    files_state_path(paths, file, sizeof(file));
    FILE *fp = file[0] != '\0' ? fopen(file, "r") : NULL;
    if (fp == NULL) return false;
    char line[2 * PATH_MAX + 32];
    char path[PATH_MAX];
    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0U && (line[len - 1U] == '\n' || line[len - 1U] == '\r')) line[--len] = '\0';
        char *eq = strchr(line, '=');
        if (line[0] == '#' || eq == NULL) continue;
        *eq = '\0';
        session_copy_text(path, sizeof(path), eq + 1, true);
        if (strcmp(line, "pinned") == 0)
            files_folders_append(&out->pinned, &out->pinned_count, MZT_FILES_PINNED_MAX, path);
        else if (strcmp(line, "recent") == 0)
            files_folders_append(&out->recent, &out->recent_count, MZT_FILES_RECENT_MAX, path);
        else if (strcmp(line, "expanded") == 0)
            files_folders_append(&out->expanded, &out->expanded_count, FILES_EXPANDED_MAX, path);
    }
    fclose(fp);
    return true;
}

static char *files_folders_write(char *dst, const char *key, char *const *list, int count) {
    for (int i = 0; i < count; ++i) {
        size_t n = strlen(key);
        memcpy(dst, key, n);
        dst += n;
        *dst++ = '=';
        session_escape_text(dst, list[i]);
        dst += strlen(dst);
        *dst++ = '\n';
    }
    return dst;
}

static size_t files_folders_size(char *const *list, int count) {
    size_t size = 0U;
    for (int i = 0; i < count; ++i) size += 2U * strlen(list[i]) + 16U;
    return size;
}

bool mzt_files_folders_save(const mzt_paths *paths, const mzt_files_folders *folders) {
    if (paths == NULL || folders == NULL) return false;
    if (paths->state_dir[0] == '\0') return true; /* a session without a state folder keeps nothing */
    char file[PATH_MAX];
    char dir[PATH_MAX];
    files_state_path(paths, file, sizeof(file));
    if (file[0] == '\0') return false;
    mzt_paths_state_dir_umber(paths, dir, sizeof(dir));
    if (!mzt_paths_mkdir_p(dir, 0700)) return false;
    int expanded = folders->expanded_count < FILES_EXPANDED_MAX ? folders->expanded_count : FILES_EXPANDED_MAX;
    static const char header[] = "# Muzaiten explorer folders\n";
    char *buf = malloc(sizeof(header) + files_folders_size(folders->pinned, folders->pinned_count) +
                       files_folders_size(folders->recent, folders->recent_count) +
                       files_folders_size(folders->expanded, expanded));
    if (buf == NULL) return false;
    memcpy(buf, header, sizeof(header) - 1U);
    char *end = buf + sizeof(header) - 1U;
    end = files_folders_write(end, "pinned", folders->pinned, folders->pinned_count);
    end = files_folders_write(end, "recent", folders->recent, folders->recent_count);
    end = files_folders_write(end, "expanded", folders->expanded, expanded);
    bool ok = ush_file_write_atomic(file, buf, (size_t)(end - buf)) == USH_OK;
    free(buf);
    return ok;
}
