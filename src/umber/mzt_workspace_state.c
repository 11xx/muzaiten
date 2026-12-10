#include "mzt_workspace_state.h"
#include "mzt_layout_dsl.h"

#include <umber-shell/plat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
    size_t len = mzt_layout_dsl_format(&def_cfg, buf, sizeof(buf));
    ush_sha256_hex((const unsigned char *)buf, len, out_sha256);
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
    buf[rd] = '\0';
    *out_buf = buf;
    *out_len = rd;
    return true;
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
        }
    }

    /* 2. Inspect <state>/umber/workspace.state and compare stored SHA-256. */
    char ws_path[PATH_MAX] = "";
    if (paths != NULL) {
        mzt_paths_workspace_state_file(paths, ws_path, sizeof(ws_path));
    }
    char *ws_buf = NULL;
    size_t ws_len = 0U;
    if (ws_path[0] != '\0' && read_whole_file(ws_path, &ws_buf, &ws_len)) {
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

        bool sha_matches = (stored_sha[0] != '\0' && strcmp(stored_sha, res.base_layout_sha256) == 0);
        bool path_matches = (stored_path[0] == '\0' || strcmp(stored_path, eff_base) == 0);

        if (sha_matches && path_matches && body_start < ws_len) {
            mzt_layout_config delta_cfg = *out_cfg;
            if (mzt_layout_dsl_parse(&delta_cfg, ws_buf + body_start, ws_len - body_start,
                                     ws_path, NULL, 0U)) {
                *out_cfg = delta_cfg;
                res.applied_workspace_state = true;
            }
        } else if (stored_sha[0] != '\0' && !sha_matches) {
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

    char body[8192];
    size_t blen = mzt_layout_dsl_format(cfg, body, sizeof(body));
    if (blen == 0U || blen >= sizeof(body)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "workspace state overflow");
        return false;
    }

    /* The workspace loader expects the base-layout header and DSL body. */
    char full[12288];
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
        }
    }
    mzt_workspace_load_result res;
    bool ok = mzt_workspace_load(paths, base_layout_path, fallback_preset, out_cfg, &res, err, err_cap);
    if (ok && out_base_sha256 != NULL) {
        memcpy(out_base_sha256, res.base_layout_sha256, 65U);
    }
    return ok;
}

bool mzt_session_load(const mzt_paths *paths, mzt_session_state *out) {
    if (paths == NULL || out == NULL) return false;
    char spath[PATH_MAX];
    mzt_paths_session_state_file(paths, spath, sizeof(spath));
    FILE *fp = fopen(spath, "r");
    if (fp == NULL) return false;

    char line[PATH_MAX + 128];
    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0U && (line[len - 1U] == '\n' || line[len - 1U] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0U || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (eq == NULL) continue;
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;

        if (strcmp(k, "window_w") == 0) out->window_w = atoi(v);
        else if (strcmp(k, "window_h") == 0) out->window_h = atoi(v);
        else if (strcmp(k, "active_view") == 0) (void)mzt_view_from_name(v, &out->active_view);
        else if (strcmp(k, "library_explorer") == 0) out->library_explorer = (strcmp(v, "1") == 0 || strcmp(v, "yes") == 0);
        else if (strcmp(k, "explorer_expanded_album") == 0) ccopy(out->explorer_expanded_album, sizeof(out->explorer_expanded_album), v);
        else if (strcmp(k, "selected_facet") == 0) ccopy(out->selected_facet, sizeof(out->selected_facet), v);
        else if (strcmp(k, "selected_album") == 0) ccopy(out->selected_album, sizeof(out->selected_album), v);
        else if (strcmp(k, "selected_playlist") == 0) out->selected_playlist = atoi(v);
        else if (strcmp(k, "files_freeroam") == 0) out->files_freeroam = (strcmp(v, "1") == 0 || strcmp(v, "yes") == 0);
        else if (strcmp(k, "files_current_path") == 0) ccopy(out->files_current_path, sizeof(out->files_current_path), v);
        else if (strcmp(k, "search_query") == 0) ccopy(out->search_query, sizeof(out->search_query), v);
        else if (strcmp(k, "queue_scroll_y") == 0) out->queue_scroll_y = strtod(v, NULL);
        else if (strcmp(k, "library_scroll_y") == 0) out->library_scroll_y = strtod(v, NULL);
        else if (strcmp(k, "search_scroll_y") == 0) out->search_scroll_y = strtod(v, NULL);
        else if (strcmp(k, "facet_scroll_y") == 0) out->facet_scroll_y = strtod(v, NULL);
    }
    fclose(fp);
    return true;
}

bool mzt_session_save(const mzt_paths *paths, const mzt_session_state *st) {
    if (paths == NULL || st == NULL) return false;
    char spath[PATH_MAX];
    mzt_paths_session_state_file(paths, spath, sizeof(spath));

    char buf[8192];
    int n = snprintf(buf, sizeof(buf),
                     "# Muzaiten ephemeral session state\n"
                     "window_w=%d\n"
                     "window_h=%d\n"
                     "active_view=%s\n"
                     "library_explorer=%d\n"
                     "explorer_expanded_album=%s\n"
                     "selected_facet=%s\n"
                     "selected_album=%s\n"
                     "selected_playlist=%d\n"
                     "files_freeroam=%d\n"
                     "files_current_path=%s\n"
                     "search_query=%s\n"
                     "queue_scroll_y=%.1f\n"
                     "library_scroll_y=%.1f\n"
                     "search_scroll_y=%.1f\n"
                     "facet_scroll_y=%.1f\n",
                     st->window_w,
                     st->window_h,
                     mzt_view_name(st->active_view),
                     st->library_explorer ? 1 : 0,
                     st->explorer_expanded_album,
                     st->selected_facet,
                     st->selected_album,
                     st->selected_playlist,
                     st->files_freeroam ? 1 : 0,
                     st->files_current_path,
                     st->search_query,
                     st->queue_scroll_y,
                     st->library_scroll_y,
                     st->search_scroll_y,
                     st->facet_scroll_y);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return false;
    return ush_file_write_atomic(spath, buf, (size_t)n) == USH_OK;
}
