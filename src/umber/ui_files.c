#include "ui_files.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==================== Hit list and explorer state ==================== */

static char *files_dup(const char *s) {
    if (s == NULL) return NULL;
    size_t n = strlen(s) + 1U;
    char *copy = (char *)malloc(n);
    if (copy != NULL) memcpy(copy, s, n);
    return copy;
}

void mzt_files_hits_reset(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_files_explorer *x = &ui->files_x;
    for (int i = 0; i < x->hit_count; ++i) {
        free(x->hits[i].path);
        free(x->hits[i].dir);
    }
    x->hit_count = 0;
}

void mzt_files_hit_add(mzt_ui *ui, const gishur_box *b, mzt_files_hit_kind kind, int index,
                       bool is_dir, const char *path, const char *dir) {
    if (ui == NULL || b == NULL || b->width <= 0.0f || b->height <= 0.0f) return;
    mzt_files_explorer *x = &ui->files_x;
    if (x->hit_count >= x->hit_cap) {
        int cap = x->hit_cap > 0 ? x->hit_cap * 2 : 128;
        mzt_files_hit *grown = (mzt_files_hit *)realloc(x->hits, (size_t)cap * sizeof(*grown));
        if (grown == NULL) return;
        x->hits = grown;
        x->hit_cap = cap;
    }
    char *path_copy = files_dup(path);
    char *dir_copy = files_dup(dir);
    if ((path != NULL && path_copy == NULL) || (dir != NULL && dir_copy == NULL)) {
        free(path_copy);
        free(dir_copy);
        return;
    }
    x->hits[x->hit_count++] = (mzt_files_hit){
        .x = b->x, .y = b->y, .w = b->width, .h = b->height,
        .kind = kind, .index = index, .is_dir = is_dir,
        .path = path_copy, .dir = dir_copy,
    };
}

bool mzt_files_hit_add_in(mzt_ui *ui, const gishur_box *b, const gishur_box *vp, mzt_files_hit_kind kind,
                          int index, bool is_dir, const char *path, const char *dir) {
    float x0 = fmaxf(b->x, vp->x);
    float y0 = fmaxf(b->y, vp->y);
    float x1 = fminf(b->x + b->width, vp->x + vp->width);
    float y1b = fminf(b->y + b->height, vp->y + vp->height);
    if (x1 <= x0 || y1b <= y0) return false;
    gishur_box part = mzt_files_box(x0, y0, x1 - x0, y1b - y0);
    mzt_files_hit_add(ui, &part, kind, index, is_dir, path, dir);
    return true;
}

const mzt_files_hit *mzt_files_hit_at(const mzt_ui *ui, float x, float y) {
    if (ui == NULL) return NULL;
    for (int i = ui->files_x.hit_count - 1; i >= 0; --i) {
        const mzt_files_hit *h = &ui->files_x.hits[i];
        if (x >= h->x && x < h->x + h->w && y >= h->y && y < h->y + h->h) return h;
    }
    return NULL;
}

bool mzt_files_text_active(const mzt_ui *ui) {
    return ui != NULL && ui->view == MZT_VIEW_FILES && (ui->files_x.path_editing || ui->files_x.filter_focused);
}

static void free_paths(char **paths, int count) {
    for (int i = 0; i < count; ++i) free(paths[i]);
    free(paths);
}

void mzt_files_explorer_free(mzt_files_explorer *x) {
    if (x == NULL) return;
    for (int i = 0; i < x->hit_count; ++i) {
        free(x->hits[i].path);
        free(x->hits[i].dir);
    }
    free(x->hits);
    free_paths(x->expanded, x->expanded_count);
    free_paths(x->places.pinned, x->places.pinned_count);
    free_paths(x->places.recent, x->places.recent_count);
    memset(x, 0, sizeof(*x));
}

/* The set stays in strcmp order, so a tree row costs one binary search. */
static int expanded_find(const mzt_files_explorer *x, const char *path, bool *found) {
    int lo = 0;
    int hi = x->expanded_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        int cmp = strcmp(x->expanded[mid], path);
        if (cmp == 0) {
            *found = true;
            return mid;
        }
        if (cmp < 0) lo = mid + 1;
        else hi = mid;
    }
    *found = false;
    return lo;
}

bool mzt_files_tree_is_expanded(const mzt_ui *ui, const char *path) {
    if (ui == NULL || path == NULL || path[0] == '\0') return false;
    bool found = false;
    (void)expanded_find(&ui->files_x, path, &found);
    return found;
}

void mzt_files_tree_set_expanded(mzt_ui *ui, const char *path, bool expanded) {
    if (ui == NULL || path == NULL || path[0] == '\0') return;
    mzt_files_explorer *x = &ui->files_x;
    bool found = false;
    int at = expanded_find(x, path, &found);
    if (found == expanded) return;
    if (!expanded) {
        free(x->expanded[at]);
        x->expanded_count--;
        memmove(&x->expanded[at], &x->expanded[at + 1],
                (size_t)(x->expanded_count - at) * sizeof(*x->expanded));
        return;
    }
    if (x->expanded_count >= x->expanded_cap) {
        int cap = x->expanded_cap > 0 ? x->expanded_cap * 2 : 32;
        char **grown = (char **)realloc(x->expanded, (size_t)cap * sizeof(*grown));
        if (grown == NULL) return;
        x->expanded = grown;
        x->expanded_cap = cap;
    }
    char *copy = files_dup(path);
    if (copy == NULL) return;
    memmove(&x->expanded[at + 1], &x->expanded[at],
            (size_t)(x->expanded_count - at) * sizeof(*x->expanded));
    x->expanded[at] = copy;
    x->expanded_count++;
}

/* ==================== Paths ==================== */

const char *mzt_files_label(const char *path) {
    if (path == NULL) return "";
    const char *slash = strrchr(path, '/');
    return (slash != NULL && slash[1] != '\0') ? slash + 1 : path;
}

static bool path_contains(const char *root, const char *path) {
    size_t n = strlen(root);
    if (n == 0U || strncmp(root, path, n) != 0) return false;
    return root[n - 1U] == '/' || path[n] == '\0' || path[n] == '/';
}

static bool list_has(const char *const *list, int count, const char *path) {
    for (int i = 0; i < count; ++i) {
        if (strcmp(list[i], path) == 0) return true;
    }
    return false;
}

void mzt_files_path_clean(char *path) {
    if (path == NULL || path[0] != '/') return;
    size_t out = 0U;
    for (size_t at = 0U; path[at] != '\0';) {
        while (path[at] == '/') ++at;
        size_t len = strcspn(path + at, "/");
        if (len == 0U) break;
        if (len == 2U && path[at] == '.' && path[at + 1U] == '.') {
            while (out > 0U && path[--out] != '/') {}
        } else if (len != 1U || path[at] != '.') {
            path[out++] = '/';
            memmove(path + out, path + at, len);
            out += len;
        }
        at += len;
    }
    if (out == 0U) path[out++] = '/';
    path[out] = '\0';
}

bool mzt_files_in_library(const mzt_ipc_state *st, const char *path) {
    for (size_t i = 0U; st != NULL && i < st->files_root_count; ++i) {
        if (path_contains(st->files_roots[i], path)) return true;
    }
    return false;
}

bool mzt_files_outside_library(const mzt_ui *ui) {
    const char *path = ui->files_current_path;
    const mzt_ipc_state *st = ui->files_ipc != NULL ? mzt_ipc_get_state(ui->files_ipc) : NULL;
    if (path[0] == '/' && st != NULL && st->conn != MZT_CONN_DEMO) {
        return st->files_roots_loaded ? !mzt_files_in_library(st, path) : ui->files_outside;
    }
    return ui->files_freeroam;
}

int mzt_files_root_list(const mzt_ui *ui, const mzt_ipc_state *st, const char **out, int cap) {
    int n = 0;
    if (st != NULL) {
        for (size_t i = 0U; i < st->files_root_count && n < cap; ++i) {
            if (!list_has(out, n, st->files_roots[i])) out[n++] = st->files_roots[i];
        }
        if (n < cap && st->files_home_dir[0] == '/' && !list_has(out, n, st->files_home_dir)) {
            out[n++] = st->files_home_dir;
        }
    }
    if (n < cap && ui->layout.files_start_dir[0] == '/' && !list_has(out, n, ui->layout.files_start_dir)) {
        out[n++] = ui->layout.files_start_dir;
    }
    for (int i = 0; i < ui->files_x.places.pinned_count && n < cap; ++i) {
        const char *pin = ui->files_x.places.pinned[i];
        if (pin != NULL && !list_has(out, n, pin)) out[n++] = pin;
    }
    return n;
}

static size_t chain_root_len(const mzt_ui *ui, const mzt_ipc_state *st, const char *path) {
    size_t best = 0U;
    if (st != NULL) {
        for (size_t i = 0U; i < st->files_root_count; ++i) {
            size_t n = strlen(st->files_roots[i]);
            if (n > best && path_contains(st->files_roots[i], path)) best = n;
        }
        if (best == 0U && path_contains(st->files_home_dir, path)) best = strlen(st->files_home_dir);
    }
    if (best > 0U) return best;
    if (path_contains(ui->layout.files_start_dir, path)) return strlen(ui->layout.files_start_dir);
    for (int i = 0; i < ui->files_x.places.pinned_count; ++i) {
        const char *pin = ui->files_x.places.pinned[i];
        if (pin == NULL || !path_contains(pin, path)) continue;
        size_t n = strlen(pin);
        if (best == 0U || n < best) best = n;
    }
    if (best > 0U) return best;
    if (path[0] == '/') return 1U;
    const char *slash = strchr(path, '/');
    return slash != NULL ? (size_t)(slash - path) : strlen(path);
}

static size_t chain_next(const char *path, size_t from) {
    size_t i = from;
    while (path[i] == '/') i++;
    while (path[i] != '\0' && path[i] != '/') i++;
    return i;
}

int mzt_files_chain(const mzt_ui *ui, const mzt_ipc_state *st, const char *path, size_t *ends, int cap) {
    if (path == NULL || path[0] == '\0' || cap <= 0) return 0;
    size_t len = strlen(path);
    while (len > 1U && path[len - 1U] == '/') len--;
    size_t root = chain_root_len(ui, st, path);
    if (root > len) root = len;
    int total = 1;
    for (size_t at = root; at < len; ++total) at = chain_next(path, at);
    int skip = total > cap ? total - cap : 0;
    int n = 0;
    size_t at = root;
    for (int i = 0; i < total; ++i) {
        if (i >= skip) ends[n++] = at < len ? at : len;
        at = chain_next(path, at < len ? at : len);
    }
    return n;
}

/* ==================== Listings ==================== */

bool mzt_files_wants_other(const mzt_ui *ui) {
    return ui->files_freeroam && ui->files_show_unsupported;
}

double mzt_files_now(const mzt_ui *ui) {
    return ui->frame_now_ms > 0.0 ? ui->frame_now_ms : mzt_now_ms();
}

const mzt_files_listing *mzt_files_listing_of(const mzt_ui *ui, const mzt_ipc *ipc, const char *dir) {
    if (ipc == NULL || dir == NULL || dir[0] != '/') return NULL;
    return mzt_ipc_files_cached(ipc, dir, mzt_files_wants_other(ui));
}

mzt_files_state mzt_files_current_state(const mzt_ui *ui, const mzt_ipc *ipc) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const char *dir = ui->files_current_path;
    bool filtered = ui->files_x.filter[0] != '\0';
    if (st == NULL || st->conn != MZT_CONN_CONNECTED) {
        if (ui->files_entry_count > 0) return MZT_FILES_STATE_READY;
        return filtered ? MZT_FILES_STATE_NO_MATCH : MZT_FILES_STATE_EMPTY;
    }
    if (ui->files_entry_count > 0 && strcmp(ui->files_loaded_dir, dir) == 0) return MZT_FILES_STATE_READY;
    const mzt_files_listing *list = mzt_files_listing_of(ui, ipc, dir);
    if (list != NULL) {
        if (list->count > 0U) return filtered && list->complete ? MZT_FILES_STATE_NO_MATCH : MZT_FILES_STATE_WAIT;
        if (list->failed) return MZT_FILES_STATE_FAILED;
        return list->complete ? MZT_FILES_STATE_EMPTY : MZT_FILES_STATE_WAIT;
    }
    return MZT_FILES_STATE_WAIT;
}

const char *mzt_files_state_text(mzt_files_state state) {
    switch (state) {
    case MZT_FILES_STATE_EMPTY:    return "This folder is empty";
    case MZT_FILES_STATE_NO_MATCH: return "No names match the filter";
    case MZT_FILES_STATE_FAILED:   return "Could not read this folder";
    case MZT_FILES_STATE_READY:
    case MZT_FILES_STATE_WAIT:
    default:                       return "";
    }
}

/* ==================== Shared drawing ==================== */

double mzt_files_scroll_area(mzt_ui *ui, int id, const gishur_box *vp, double content, double page) {
    if (id < 0 || id >= (int)MZT_FILES_SCROLL_COUNT) return 0.0;
    mzt_files_explorer *x = &ui->files_x;
    double max = content - page;
    if (max < 0.0) max = 0.0;
    x->scroll_max[id] = max;
    if (!(x->scroll[id] > 0.0)) x->scroll[id] = 0.0;
    if (x->scroll[id] > max) x->scroll[id] = max;
    mzt_files_hit_add(ui, vp, MZT_FILES_HIT_SCROLL, id, false, NULL, NULL);
    return x->scroll[id];
}

bool mzt_files_scroll_geometry(const mzt_ui *ui, int id, const gishur_box *vp, double pos,
                               float *start, float *length) {
    if (id < 0 || id >= (int)MZT_FILES_SCROLL_COUNT || ui->files_x.scroll_max[id] <= 0.5) return false;
    const bool strip = id == (int)MZT_FILES_SCROLL_COLUMNS;
    const double max = ui->files_x.scroll_max[id];
    mzt_sb_rect area = {vp->x, vp->y, vp->width, vp->height};
    mzt_sb_rect thumb = {0};
    if (!(strip ? mzt_overlay_sb_h_handle_rect(area, pos, max, (double)vp->width, &thumb)
                : mzt_overlay_sb_handle_rect(area, pos, max, (double)vp->height, &thumb))) return false;
    *start = strip ? thumb.x : thumb.y;
    *length = strip ? thumb.w : thumb.h;
    return true;
}

void mzt_files_scroll_thumb(mzt_ui *ui, int id, const gishur_box *vp, uint32_t elem, uint16_t clip) {
    float start = 0.0f, length = 0.0f;
    if (!mzt_files_scroll_geometry(ui, id, vp, ui->files_x.scroll[id], &start, &length)) return;
    const float thick = (float)MZT_OVERLAY_SB_IDLE_W;
    const float reach = 10.0f;
    uint32_t col = ui->theme->is_dark ? MZT_RGBA(255, 255, 255, 58) : MZT_RGBA(0, 0, 0, 52);
    gishur_box track = *vp;
    if (id == (int)MZT_FILES_SCROLL_COLUMNS) {
        mzt_emit_fill_xywh(ui, elem, start, vp->y + vp->height - thick - 2.0f, length, thick, 1.0f, col, clip);
        track.y = vp->y + vp->height - reach;
        track.height = reach;
    } else {
        mzt_emit_fill_xywh(ui, elem, vp->x + vp->width - thick - 2.0f, start, thick, length, 1.0f, col, clip);
        track.x = vp->x + vp->width - reach;
        track.width = reach;
    }
    mzt_files_hit_add(ui, &track, MZT_FILES_HIT_SCROLLBAR, id, false, NULL, NULL);
}

bool mzt_files_hovered(const mzt_ui *ui, const gishur_box *b, const gishur_box *vp, bool allow_hover) {
    return allow_hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, vp) &&
           mzt_point_in_box(ui->mouse_x, ui->mouse_y, b);
}

static void files_hover_text(mzt_ui *ui, const gishur_box *b, const gishur_box *vp, bool allow_hover,
                             const char *text) {
    if (mzt_files_hovered(ui, b, vp, allow_hover) && mzt_hover_hit(ui, b, true)) {
        ui->hover_text = mzt_arena_printf(ui, "%s", text);
    }
}

void mzt_files_emit_entry_icon(mzt_ui *ui, const mzt_ipc_state *st, uint32_t elem, const mzt_file_entry *e,
                               float x, float cy, bool on_accent, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    const float sz = 14.0f;
    float top = floorf(cy - sz * 0.5f);
    if (e->is_audio && st != NULL && st->current_path[0] != '\0' &&
        strcmp(st->current_path, e->full_path) == 0) {
        static const float bar_h[3] = {8.0f, 12.0f, 10.0f};
        uint32_t col = on_accent ? th->text_on_accent : th->ok_green;
        for (int i = 0; i < 3; ++i) {
            mzt_emit_fill_xywh(ui, elem, x + 1.0f + (float)i * 4.0f, top + sz - 1.0f - bar_h[i],
                               3.0f, bar_h[i], 0.5f, col, clip);
        }
        return;
    }
    uint32_t slot = e->is_dir ? (uint32_t)MZT_IMG_FOLDER_FILLED
                              : (e->is_audio ? (uint32_t)MZT_IMG_MUSIC_NOTE : (uint32_t)MZT_IMG_DOCUMENT);
    uint32_t col = on_accent ? th->text_on_accent
                 : (e->is_dir ? th->folder_blue : (e->is_audio ? th->text_secondary : th->text_muted));
    mzt_emit_image_xywh(ui, elem, slot, x, top, sz, sz, 0.0f, col, clip);
}

static void want_cover(mzt_ipc *ipc, const mzt_ipc_state *st, const char *key, const char *path,
                       int px, double now_ms) {
    if (ipc == NULL || st == NULL || st->conn != MZT_CONN_CONNECTED || path[0] != '/') return;
    const mzt_art_entry *e = mzt_ipc_artwork_entry(st, key);
    int tier = mzt_artwork_canonical_tier(px > 0 ? px : 256, false);
    bool force = false;
    if (e != NULL && e->status != MZT_ART_NONE) {
        bool retry = e->needs_recheck ||
                     (e->status == MZT_ART_TRANSIENT_MISS && e->next_retry_ms > 0.0 && now_ms >= e->next_retry_ms);
        bool sharper = e->status == MZT_ART_READY && e->delivered_tier > 0 &&
                       e->delivered_tier < tier && e->requested_tier < tier;
        if (!retry && !sharper) return;
        force = retry;
    }
    char dir[1024];
    const char *slash = strrchr(path, '/');
    size_t n = slash != NULL ? (size_t)(slash - path) : 0U;
    if (n >= sizeof(dir)) return;
    memcpy(dir, path, n);
    dir[n] = '\0';
    (void)mzt_ipc_artwork_resolve_local_ex(ipc, key, dir, path, tier, force);
}

void mzt_files_emit_cover(mzt_ui *ui, mzt_ipc *ipc, uint32_t elem, const gishur_box *b,
                          const char *path, float radius, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    if (path == NULL || path[0] == '\0') {
        float sz = floorf(b->width * 0.36f);
        mzt_emit_fill(ui, elem, b, radius, th->placeholder_bg, clip);
        mzt_emit_image_xywh(ui, elem, MZT_IMG_FOLDER_FILLED, floorf(b->x + (b->width - sz) * 0.5f),
                            floorf(b->y + (b->height - sz) * 0.5f), sz, sz, 0.0f, th->folder_blue, clip);
        return;
    }
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    char key[384];
    mzt_format_track_art_key("", "", "", "", "", path, "", "", "", key);
    if (key[0] == '\0') return;
    float scale = ui->scale_x > 0.0f ? ui->scale_x : 1.0f;
    want_cover(ipc, st, key, path, (int)lroundf(b->width * scale), mzt_files_now(ui));
    (void)emit_cover_art_fit(ui, st, elem, b, MZT_ART_FIT, path, key, radius, clip);
}

static void emit_drive(mzt_ui *ui, uint32_t elem, float x, float cy, uint32_t col, uint16_t clip) {
    float top = floorf(cy - 5.0f);
    mzt_emit_border_xywh(ui, elem, x, top, 14.0f, 10.0f, 2.0f, 1.4f, col, clip);
    mzt_emit_fill_xywh(ui, elem, x + 9.0f, top + 5.5f, 2.0f, 2.0f, 1.0f, col, clip);
}

/* ==================== Status text ==================== */

static const char *plural(int n, const char *one, const char *many) {
    return n == 1 ? one : many;
}

static const char *length_words(mzt_ui *ui, double seconds) {
    if (!(seconds > 0.0) || !isfinite(seconds)) return "";
    long total = lround(seconds);
    long hours = total / 3600;
    long minutes = (total % 3600) / 60;
    if (hours > 0) return mzt_arena_printf(ui, "%ld h %ld min", hours, minutes);
    if (minutes > 0) return mzt_arena_printf(ui, "%ld min %ld s", minutes, total % 60);
    return mzt_arena_printf(ui, "%ld s", total);
}

const char *mzt_files_status_text(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL) return "";
    (void)st;
    int tracks = 0, folders = 0, others = 0;
    double seconds = 0.0;
    for (int i = 0; i < ui->files_entry_count; ++i) {
        const mzt_file_entry *e = &ui->files_entries[i];
        if (e->is_dir) {
            folders++;
        } else if (e->is_audio) {
            tracks++;
            if (e->duration_sec > 0.0) seconds += e->duration_sec;
        } else {
            others++;
        }
    }
    const char *text = "";
    if (tracks > 0) text = mzt_arena_printf(ui, "%d %s", tracks, plural(tracks, "track", "tracks"));
    if (folders > 0) {
        text = mzt_arena_printf(ui, "%s%s%d %s", text, text[0] != '\0' ? ", " : "", folders,
                                plural(folders, "folder", "folders"));
    }
    if (others > 0) {
        text = mzt_arena_printf(ui, "%s%s%d other %s", text, text[0] != '\0' ? ", " : "", others,
                                plural(others, "file", "files"));
    }
    const char *length = length_words(ui, seconds);
    if (length[0] != '\0') text = mzt_arena_printf(ui, "%s    %s", text, length);
    if (ui->selected_row_count > 1) {
        double picked = 0.0;
        for (int i = 0; i < ui->selected_row_count; ++i) {
            int row = ui->selected_rows[i];
            if (row < 0 || row >= ui->files_entry_count) continue;
            if (ui->files_entries[row].duration_sec > 0.0) picked += ui->files_entries[row].duration_sec;
        }
        const char *picked_text = length_words(ui, picked);
        text = mzt_arena_printf(ui, "%s    %d selected%s%s", text, ui->selected_row_count,
                                picked_text[0] != '\0' ? ", " : "", picked_text);
    }
    return text;
}

/* ==================== Toolbar ==================== */

enum { FILES_TOOL_ELEM = ID_FILES_ROOT_BTN };

static void emit_tool_button(mzt_ui *ui, const gishur_box *b, const gishur_box *bar, uint32_t slot,
                             mzt_files_hit_kind kind, bool enabled, bool allow_hover, const char *hint) {
    const mzt_theme *th = ui->theme;
    if (enabled && mzt_files_hovered(ui, b, bar, allow_hover)) {
        mzt_emit_fill(ui, FILES_TOOL_ELEM, b, 5.0f, th->btn_hover, 0U);
    }
    mzt_emit_image_xywh(ui, FILES_TOOL_ELEM, slot, floorf(b->x + (b->width - 14.0f) * 0.5f),
                        floorf(b->y + (b->height - 14.0f) * 0.5f), 14.0f, 14.0f, 0.0f,
                        enabled ? th->text_primary : (th->text_muted & UINT32_C(0x80FFFFFF)), 0U);
    if (!enabled) return;
    mzt_files_hit_add(ui, b, kind, 0, false, NULL, NULL);
    files_hover_text(ui, b, bar, allow_hover, hint);
}

/* A single line field whose text slides so the caret stays inside. */
static void emit_field_text(mzt_ui *ui, const gishur_box *text, const char *value, int caret, bool focused) {
    const mzt_theme *th = ui->theme;
    size_t len = strlen(value);
    size_t at = caret < 0 ? 0U : (size_t)caret;
    if (at > len) at = len;
    uint16_t clip = mzt_push_clip(ui, text);
    float before = at > 0U
        ? mzt_measure_text_w(ui, mzt_arena_printf(ui, "%.*s", (int)at, value), STYLE_SMALL) : 0.0f;
    float shift = focused && before > text->width - 3.0f ? before - text->width + 3.0f : 0.0f;
    if (len > 0U) {
        float full = mzt_measure_text_w(ui, value, STYLE_SMALL);
        gishur_box line = mzt_files_box(text->x - shift, text->y, full + 8.0f, text->height);
        mzt_emit_text(ui, FILES_TOOL_ELEM, &line, value, STYLE_SMALL, th->text_primary, false, false, clip);
    }
    if (focused) {
        mzt_emit_fill_xywh(ui, FILES_TOOL_ELEM, floorf(text->x + before - shift),
                           floorf(text->y + (text->height - 15.0f) * 0.5f), 1.0f, 15.0f, 0.0f,
                           th->text_primary, clip);
    }
}

static void emit_path_bar(mzt_ui *ui, const mzt_ipc_state *st, const gishur_box *b, bool allow_hover) {
    enum { CRUMB_MAX = 64 };
    const mzt_theme *th = ui->theme;
    const uint32_t elem = FILES_TOOL_ELEM;
    bool editing = ui->files_x.path_editing;
    mzt_emit_fill(ui, elem, b, 6.0f, th->input_bg, 0U);
    mzt_emit_border(ui, elem, b, 6.0f, editing ? 1.5f : 1.0f, editing ? th->accent : th->btn_border, 0U);
    mzt_files_hit_add(ui, b, MZT_FILES_HIT_PATH_EDIT, 0, false, NULL, NULL);
    if (editing) {
        gishur_box text = mzt_files_box(b->x + 11.0f, b->y, b->width - 22.0f, b->height);
        emit_field_text(ui, &text, ui->files_x.path_edit, ui->files_x.path_caret, true);
        return;
    }

    const char *path = ui->files_current_path;
    size_t ends[CRUMB_MAX];
    int n = mzt_files_chain(ui, st, path, ends, CRUMB_MAX);
    if (n <= 0) return;
    const float pad = 7.0f;
    const float sep_w = 10.0f;
    const float icon_w = 20.0f;
    const char *labels[CRUMB_MAX] = {0};
    float widths[CRUMB_MAX] = {0};
    float avail = b->width - 10.0f;
    float used = 0.0f;
    int first = n;
    for (int i = n - 1; i >= 0; --i) {
        const char *prefix = mzt_arena_printf(ui, "%.*s", (int)ends[i], path);
        labels[i] = mzt_files_label(prefix);
        widths[i] = ceilf(mzt_measure_text_w(ui, labels[i], i == n - 1 ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM)) +
                    pad * 2.0f + 2.0f + (i == 0 ? icon_w : 0.0f);
        float need = used + widths[i] + (i < n - 1 ? sep_w : 0.0f);
        /* Hidden folders leave room for the crumb that stands for them. */
        float reserve = i > 0 ? 24.0f + sep_w : 0.0f;
        if (need + reserve > avail && first < n) break;
        used = need;
        first = i;
    }

    float x = b->x + 5.0f;
    float cy = b->y + b->height * 0.5f;
    float right = b->x + b->width - 5.0f;
    uint16_t clip = mzt_push_clip(ui, b);
    for (int i = first > 0 ? first - 1 : 0; i < n; ++i) {
        bool hidden = i < first;
        bool last = i == n - 1;
        float w = hidden ? 24.0f : widths[i];
        if (x + w > right) w = right - x;
        if (w < 8.0f) break;
        gishur_box crumb = mzt_files_box(x, b->y + 3.0f, w, b->height - 6.0f);
        const char *prefix = mzt_arena_printf(ui, "%.*s", (int)ends[i], path);
        bool hov = mzt_files_hovered(ui, &crumb, b, allow_hover);
        if (hov) mzt_emit_fill(ui, elem, &crumb, 4.0f, th->row_hover, clip);
        uint32_t col = last || hov ? th->text_primary : th->text_secondary;
        if (hidden) {
            mzt_emit_text(ui, elem, &crumb, "\xE2\x80\xA6", STYLE_SMALL_MEDIUM, col, true, false, clip);
        } else {
            float tx = x + pad;
            if (i == 0) {
                emit_drive(ui, elem, tx, cy, th->text_secondary, clip);
                tx += icon_w;
            }
            gishur_box label = mzt_files_box(tx, crumb.y, x + w - tx - pad + 2.0f, crumb.height);
            mzt_emit_text(ui, elem, &label, labels[i], last ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM,
                          col, false, false, clip);
        }
        mzt_files_hit_add(ui, &crumb, MZT_FILES_HIT_CRUMB, i, true, prefix, NULL);
        files_hover_text(ui, &crumb, b, allow_hover, prefix);
        x += w;
        if (!last) {
            mzt_emit_image_xywh(ui, elem, MZT_IMG_CHEVRON_RIGHT, x + 1.0f, floorf(cy - 4.0f), 8.0f, 8.0f,
                                0.0f, th->text_muted, clip);
            x += sep_w;
        }
    }
}

static void emit_filter_field(mzt_ui *ui, const gishur_box *b) {
    const mzt_theme *th = ui->theme;
    const uint32_t elem = FILES_TOOL_ELEM;
    const mzt_files_explorer *x = &ui->files_x;
    mzt_emit_fill(ui, elem, b, 6.0f, th->input_bg, 0U);
    mzt_emit_border(ui, elem, b, 6.0f, x->filter_focused ? 1.5f : 1.0f,
                    x->filter_focused ? th->accent : th->btn_border, 0U);
    mzt_emit_image_xywh(ui, elem, MZT_IMG_NAV_SEARCH, b->x + 10.0f, floorf(b->y + (b->height - 14.0f) * 0.5f),
                        14.0f, 14.0f, 0.0f, th->text_muted, 0U);
    gishur_box text = mzt_files_box(b->x + 31.0f, b->y, b->width - 40.0f, b->height);
    if (x->filter[0] == '\0' && !x->filter_focused) {
        gishur_box key = mzt_files_box(b->x + b->width - 27.0f, b->y + 5.0f, 18.0f, b->height - 10.0f);
        text.width -= 22.0f;
        mzt_emit_fill(ui, elem, &key, 3.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, elem, &key, 3.0f, 1.0f, th->border_subtle, 0U);
        mzt_emit_text(ui, elem, &key, "/", STYLE_MONO, th->text_muted, true, false, 0U);
    }
    if (x->filter[0] == '\0') {
        gishur_box at = text;
        if (x->filter_focused) at.x += 3.0f;
        mzt_emit_text(ui, elem, &at, "Filter this folder", STYLE_SMALL, th->text_muted, false, false, 0U);
    }
    emit_field_text(ui, &text, x->filter, (int)strlen(x->filter), x->filter_focused);
    mzt_files_hit_add(ui, b, MZT_FILES_HIT_FILTER, 0, false, NULL, NULL);
}

static void emit_layout_glyph(mzt_ui *ui, int layout, float x, float y, uint32_t col) {
    const uint32_t elem = FILES_TOOL_ELEM;
    if (layout == (int)MZT_FILES_LAYOUT_PLACES) {
        for (int i = 0; i < 3; ++i) {
            mzt_emit_fill_xywh(ui, elem, x + 0.5f, y + 2.0f + (float)i * 4.0f, 13.0f, 1.5f, 0.0f, col, 0U);
        }
    } else if (layout == (int)MZT_FILES_LAYOUT_COLUMNS) {
        mzt_emit_border_xywh(ui, elem, x + 1.0f, y + 1.0f, 12.0f, 12.0f, 1.5f, 1.4f, col, 0U);
        mzt_emit_fill_xywh(ui, elem, x + 5.0f, y + 1.5f, 1.2f, 11.0f, 0.0f, col, 0U);
        mzt_emit_fill_xywh(ui, elem, x + 8.5f, y + 1.5f, 1.2f, 11.0f, 0.0f, col, 0U);
    } else {
        for (int i = 0; i < 4; ++i) {
            mzt_emit_border_xywh(ui, elem, x + 1.0f + (float)(i % 2) * 6.5f, y + 1.0f + (float)(i / 2) * 6.5f,
                                 5.5f, 5.5f, 0.5f, 1.4f, col, 0U);
        }
    }
}

void mzt_files_build_toolbar(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover) {
    if (ui == NULL || b == NULL || b->width < 40.0f || b->height < 20.0f) return;
    const mzt_theme *th = ui->theme;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_emit_fill(ui, FILES_TOOL_ELEM, b, 0.0f, th->window_base, 0U);
    mzt_emit_fill_xywh(ui, FILES_TOOL_ELEM, b->x, b->y + b->height - 1.0f, b->width, 1.0f, 0.0f,
                       th->hairline_dark, 0U);

    float mid = b->y + (b->height - 1.0f) * 0.5f;
    float x = b->x + 10.0f;
    const bool can[3] = {
        ui->files_history_count > 0U && ui->files_history_cursor > 0U,
        ui->files_history_cursor + 1U < ui->files_history_count,
        mzt_files_can_navigate_up(ui, st),
    };
    static const uint32_t slots[3] = {MZT_IMG_CHEVRON_LEFT, MZT_IMG_CHEVRON_RIGHT, MZT_IMG_CHEVRON_UP};
    static const mzt_files_hit_kind kinds[3] = {MZT_FILES_HIT_BACK, MZT_FILES_HIT_FORWARD, MZT_FILES_HIT_UP};
    static const char *const hints[3] = {"Back", "Forward", "Up one folder"};
    for (int i = 0; i < 3; ++i) {
        gishur_box btn = mzt_files_box(x, floorf(mid - 13.0f), 28.0f, 26.0f);
        emit_tool_button(ui, &btn, b, slots[i], kinds[i], can[i], allow_hover, hints[i]);
        x += 34.0f;
    }

    const float seg_w = 30.0f;
    float right = b->x + b->width - 10.0f;
    gishur_box seg = mzt_files_box(right - seg_w * 3.0f, floorf(mid - 13.0f), seg_w * 3.0f, 26.0f);
    static const char *const names[3] = {"Places and details", "Columns", "Folder tree and covers"};
    if (seg.x > x) {
        mzt_emit_fill(ui, FILES_TOOL_ELEM, &seg, 5.0f, th->btn_normal, 0U);
        for (int i = 0; i < (int)MZT_FILES_LAYOUT_COUNT; ++i) {
            gishur_box part = mzt_files_box(seg.x + (float)i * seg_w, seg.y, seg_w, seg.height);
            bool on = ui->layout.files_layout == i;
            if (on || mzt_files_hovered(ui, &part, b, allow_hover)) {
                mzt_emit_fill(ui, FILES_TOOL_ELEM, &part, 5.0f, on ? th->tab_active_bg : th->btn_hover, 0U);
            }
            emit_layout_glyph(ui, i, part.x + 8.0f, part.y + 6.0f, on ? th->tab_active_text : th->text_primary);
            mzt_files_hit_add(ui, &part, MZT_FILES_HIT_LAYOUT, i, false, NULL, NULL);
            files_hover_text(ui, &part, b, allow_hover, names[i]);
        }
        mzt_emit_border(ui, FILES_TOOL_ELEM, &seg, 5.0f, 1.0f, th->btn_border, 0U);
        right = seg.x - 6.0f;
    }

    float room = right - x;
    if (room >= 270.0f) {
        float filter_w = room >= 480.0f ? 190.0f : 130.0f;
        gishur_box field = mzt_files_box(right - filter_w, floorf(mid - 14.0f), filter_w, 28.0f);
        emit_filter_field(ui, &field);
        right = field.x - 10.0f;
    }
    gishur_box bar = mzt_files_box(x + 4.0f, floorf(mid - 14.0f), right - x - 4.0f, 28.0f);
    if (bar.width >= 40.0f) emit_path_bar(ui, st, &bar, allow_hover);
}

/* ==================== Places ==================== */

typedef enum place_icon { PLACE_DRIVE, PLACE_HOME, PLACE_FOLDER, PLACE_PIN, PLACE_RECENT } place_icon;

typedef struct places_pen {
    mzt_ui *ui;
    const gishur_box *vp;
    const char *active;
    float y;
    uint16_t clip;
    bool allow_hover;
    bool active_drawn;
} places_pen;

static bool pen_visible(const places_pen *p, float h) {
    return p->y + h > p->vp->y && p->y < p->vp->y + p->vp->height;
}

static void place_header(places_pen *p, const char *title, bool first) {
    float top = first ? 4.0f : 12.0f;
    float h = top + 17.0f;
    if (pen_visible(p, h)) {
        gishur_box line = mzt_files_box(p->vp->x + 14.0f, p->y + top - 2.0f, p->vp->width - 28.0f, 15.0f);
        mzt_emit_text(p->ui, ID_FILES_SIDE, &line, title, STYLE_CAPTION_BOLD, p->ui->theme->text_muted,
                      false, false, p->clip);
    }
    p->y += h;
}

static void place_row(places_pen *p, const char *path, const char *label, place_icon icon, int index) {
    const float h = (float)MZT_FILES_ROW_H;
    if (!pen_visible(p, h)) {
        p->y += h;
        return;
    }
    mzt_ui *ui = p->ui;
    const mzt_theme *th = ui->theme;
    gishur_box row = mzt_files_box(p->vp->x + 6.0f, p->y, p->vp->width - 12.0f, h);
    bool active = !p->active_drawn && icon != PLACE_RECENT && p->active != NULL && strcmp(p->active, path) == 0;
    bool hov = mzt_files_hovered(ui, &row, p->vp, p->allow_hover);
    if (active) p->active_drawn = true;
    if (active || hov) {
        mzt_emit_fill(ui, ID_FILES_SIDE, &row, 5.0f, active ? th->tab_active_bg : th->row_hover, p->clip);
    }
    (void)mzt_files_hit_add_in(ui, &row, p->vp, MZT_FILES_HIT_PLACE, index, true, path, NULL);
    files_hover_text(ui, &row, p->vp, p->allow_hover, path);

    float ix = row.x + 8.0f;
    float cy = row.y + h * 0.5f;
    if (icon == PLACE_DRIVE) {
        emit_drive(ui, ID_FILES_SIDE, ix, cy, th->text_primary, p->clip);
    } else {
        uint32_t slot = MZT_IMG_FOLDER_FILLED;
        uint32_t col = th->folder_blue;
        if (icon == PLACE_HOME) {
            slot = MZT_IMG_HOME;
            col = th->text_primary;
        } else if (icon == PLACE_PIN) {
            slot = MZT_IMG_STAR_EMPTY;
            col = th->text_primary;
        } else if (icon == PLACE_RECENT) {
            slot = MZT_IMG_NAV_HISTORY;
            col = th->text_primary;
        }
        mzt_emit_image_xywh(ui, ID_FILES_SIDE, slot, ix, floorf(cy - 7.0f), 14.0f, 14.0f, 0.0f, col, p->clip);
    }
    float tail = 8.0f;
    if (icon == PLACE_PIN && hov) {
        gishur_box drop = mzt_files_box(row.x + row.width - 24.0f, row.y + 3.0f, 20.0f, h - 6.0f);
        bool drop_hov = mzt_files_hovered(ui, &drop, p->vp, p->allow_hover);
        if (drop_hov) mzt_emit_fill(ui, ID_FILES_SIDE, &drop, 4.0f, th->btn_hover, p->clip);
        mzt_emit_image_xywh(ui, ID_FILES_SIDE, MZT_IMG_CLOSE_X, drop.x + 5.0f, floorf(cy - 5.0f), 10.0f, 10.0f,
                            0.0f, th->text_secondary, p->clip);
        (void)mzt_files_hit_add_in(ui, &drop, p->vp, MZT_FILES_HIT_UNPIN, index, true, path, NULL);
        files_hover_text(ui, &drop, p->vp, p->allow_hover, "Unpin this folder");
        tail = 28.0f;
    }
    gishur_box text = mzt_files_box(ix + 22.0f, row.y, row.x + row.width - tail - ix - 22.0f, h);
    mzt_emit_text(ui, ID_FILES_SIDE, &text, label, active ? STYLE_SMALL_SEMIBOLD : STYLE_SMALL_MEDIUM,
                  th->text_primary, false, false, p->clip);
    p->y += h;
}

void mzt_files_build_places(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover) {
    if (ui == NULL || b == NULL || b->width < 40.0f || b->height < 20.0f) return;
    const mzt_theme *th = ui->theme;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const mzt_files_places *pl = &ui->files_x.places;
    mzt_emit_fill(ui, ID_FILES_SIDE, b, 0.0f, th->popup_bg, 0U);
    mzt_emit_fill_xywh(ui, ID_FILES_SIDE, b->x + b->width - 1.0f, b->y, 1.0f, b->height, 0.0f,
                       th->hairline_dark, 0U);

    const char *roots[128];
    int root_total = mzt_files_root_list(ui, st, roots, 128);
    const char *active = NULL;
    size_t active_len = 0U;
    for (int i = 0; i < root_total; ++i) {
        size_t n = strlen(roots[i]);
        if (n > active_len && path_contains(roots[i], ui->files_current_path)) {
            active = roots[i];
            active_len = n;
        }
    }

    int library = st != NULL ? (int)(st->files_root_count < 128U ? st->files_root_count : 128U) : 0;
    const char *home = st != NULL && st->files_home_dir[0] == '/' ? st->files_home_dir : NULL;
    if (home != NULL && list_has(roots, library < root_total ? library : root_total, home)) home = NULL;
    const char *start = ui->layout.files_start_dir[0] == '/' ? ui->layout.files_start_dir : NULL;
    if (start != NULL && home != NULL && strcmp(start, home) == 0) start = NULL;
    for (int i = 0; start != NULL && i < library; ++i) {
        if (strcmp(st->files_roots[i], start) == 0) start = NULL;
    }

    int sections = (library > 0) + (home != NULL || start != NULL) + (pl->pinned_count > 0) + (pl->recent_count > 0);
    int rows = library + (home != NULL) + (start != NULL) + pl->pinned_count + pl->recent_count;
    double content = 16.0 + (double)sections * 29.0 + (double)rows * (double)MZT_FILES_ROW_H;
    double pos = mzt_files_scroll_area(ui, MZT_FILES_SCROLL_SIDE, b, content, (double)b->height);

    places_pen pen = {
        .ui = ui, .vp = b, .active = active, .y = floorf(b->y + 8.0f - (float)pos),
        .clip = mzt_push_clip(ui, b), .allow_hover = allow_hover, .active_drawn = false,
    };
    bool first = true;
    if (library > 0) {
        place_header(&pen, "Library", first);
        first = false;
        for (int i = 0; i < library; ++i) {
            place_row(&pen, st->files_roots[i], mzt_files_label(st->files_roots[i]), PLACE_DRIVE, i);
        }
    }
    if (home != NULL || start != NULL) {
        place_header(&pen, "Places", first);
        first = false;
        if (home != NULL) place_row(&pen, home, "Home", PLACE_HOME, 0);
        if (start != NULL) place_row(&pen, start, mzt_files_label(start), PLACE_FOLDER, 1);
    }
    if (pl->pinned_count > 0) {
        place_header(&pen, "Pinned", first);
        first = false;
        for (int i = 0; i < pl->pinned_count; ++i) {
            place_row(&pen, pl->pinned[i], mzt_files_label(pl->pinned[i]), PLACE_PIN, i);
        }
    }
    if (pl->recent_count > 0) {
        place_header(&pen, "Recent", first);
        for (int i = 0; i < pl->recent_count; ++i) {
            place_row(&pen, pl->recent[i], mzt_files_label(pl->recent[i]), PLACE_RECENT, i);
        }
    }
    mzt_files_scroll_thumb(ui, MZT_FILES_SCROLL_SIDE, b, ID_FILES_SIDE, pen.clip);
}

/* ==================== Preview ==================== */

static const char *format_text(mzt_ui *ui, const char *codec, int bits, int rate_hz) {
    char name[24];
    size_t n = 0U;
    for (; codec[n] != '\0' && n + 1U < sizeof(name); ++n) name[n] = (char)toupper((unsigned char)codec[n]);
    name[n] = '\0';
    const char *text = mzt_arena_printf(ui, "%s", name);
    if (bits > 0) text = mzt_arena_printf(ui, "%s%s%d bit", text, text[0] != '\0' ? ", " : "", bits);
    if (rate_hz > 0) {
        const char *join = text[0] != '\0' ? ", " : "";
        text = rate_hz % 1000 == 0
            ? mzt_arena_printf(ui, "%s%s%d kHz", text, join, rate_hz / 1000)
            : mzt_arena_printf(ui, "%s%s%.1f kHz", text, join, (double)rate_hz / 1000.0);
    }
    return text;
}

static const char *file_extension(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot != NULL && dot != name ? dot + 1 : "";
}

typedef struct preview_pen {
    mzt_ui *ui;
    const gishur_box *vp;
    float x, y, w;
    uint16_t clip;
} preview_pen;

static void preview_fact(preview_pen *p, const char *name, const char *value, uint32_t style, uint32_t col) {
    if (value[0] == '\0') return;
    gishur_box left = mzt_files_box(p->x, p->y, 66.0f, 18.0f);
    gishur_box right = mzt_files_box(p->x + 70.0f, p->y, p->w - 70.0f, 18.0f);
    mzt_emit_text(p->ui, ID_FILES_PREVIEW, &left, name, STYLE_SMALL, p->ui->theme->text_muted, false, false, p->clip);
    mzt_emit_text(p->ui, ID_FILES_PREVIEW, &right, value, style, col, false, false, p->clip);
    p->y += 21.0f;
}

static void preview_rating(preview_pen *p, int rating) {
    gishur_box left = mzt_files_box(p->x, p->y, 66.0f, 18.0f);
    mzt_emit_text(p->ui, ID_FILES_PREVIEW, &left, "Rating", STYLE_SMALL, p->ui->theme->text_muted,
                  false, false, p->clip);
    mzt_emit_stars_row(p->ui, ID_FILES_PREVIEW, p->x + 70.0f, p->y + 9.0f, rating, 13.0f, 12.0f,
                       false, true, p->clip);
    p->y += 21.0f;
}

static void preview_button(preview_pen *p, float *bx, const char *label, bool primary, mzt_files_hit_kind kind,
                           bool is_dir, const char *path, bool allow_hover) {
    mzt_ui *ui = p->ui;
    const mzt_theme *th = ui->theme;
    float text_w = ceilf(mzt_measure_text_w(ui, label, primary ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM));
    float w = text_w + 24.0f + (primary ? 15.0f : 0.0f);
    if (w > p->w) w = p->w;
    if (*bx > p->x && *bx + w > p->x + p->w) {
        *bx = p->x;
        p->y += 34.0f;
    }
    gishur_box btn = mzt_files_box(*bx, p->y, w, 28.0f);
    bool hov = mzt_files_hovered(ui, &btn, p->vp, allow_hover);
    mzt_emit_kv_button(ui, ID_FILES_PREVIEW, &btn, primary ? "" : label, primary, false, hov, p->clip);
    if (primary) {
        mzt_emit_image_xywh(ui, ID_FILES_PREVIEW, MZT_IMG_PLAY, btn.x + 11.0f, btn.y + 8.0f, 12.0f, 12.0f,
                            0.0f, th->text_on_accent, p->clip);
        gishur_box text = mzt_files_box(btn.x + 27.0f, btn.y, btn.width - 30.0f, btn.height);
        mzt_emit_text(ui, ID_FILES_PREVIEW, &text, label, STYLE_SMALL_BOLD, th->text_on_accent,
                      false, false, p->clip);
    }
    (void)mzt_files_hit_add_in(ui, &btn, p->vp, kind, 0, is_dir, path, NULL);
    *bx += w + 6.0f;
}

static const mzt_file_entry *preview_entry(const mzt_ui *ui, mzt_files_state state) {
    if (state != MZT_FILES_STATE_READY || ui->selected_row_count > 1) return NULL;
    int row = ui->selected_row_count == 1 ? ui->selected_rows[0] : ui->selected_row;
    return row >= 0 && row < ui->files_entry_count ? &ui->files_entries[row] : NULL;
}

static void preview_heading(preview_pen *p, const char *title, const char *detail) {
    gishur_box line = mzt_files_box(p->x, p->y, p->w, 22.0f);
    mzt_emit_text(p->ui, ID_FILES_PREVIEW, &line, title, STYLE_HEADING, p->ui->theme->text_primary,
                  false, false, p->clip);
    p->y += 23.0f;
    if (detail[0] != '\0') {
        gishur_box second = mzt_files_box(p->x, p->y, p->w, 17.0f);
        mzt_emit_text(p->ui, ID_FILES_PREVIEW, &second, detail, STYLE_SMALL, p->ui->theme->text_secondary,
                      false, false, p->clip);
        p->y += 18.0f;
    }
    p->y += 11.0f;
}

static void preview_file(preview_pen *p, const mzt_file_entry *e, const mzt_files_summary *sum, bool allow_hover) {
    mzt_ui *ui = p->ui;
    const mzt_theme *th = ui->theme;
    const char *ext = file_extension(e->name);
    size_t stem = strlen(e->name) - (ext[0] != '\0' ? strlen(ext) + 1U : 0U);
    const char *title = e->is_audio ? mzt_arena_printf(ui, "%.*s", (int)stem, e->name) : e->name;
    const char *join = e->artist[0] != '\0' && e->album[0] != '\0' ? ", " : "";
    preview_heading(p, title, mzt_arena_printf(ui, "%s%s%s", e->artist, join, e->album));
    if (e->is_audio && !e->unavailable) {
        float bx = p->x;
        preview_button(p, &bx, "Play", true, MZT_FILES_HIT_PLAY, false, e->full_path, allow_hover);
        preview_button(p, &bx, "Play next", false, MZT_FILES_HIT_PLAY_NEXT, false, e->full_path, allow_hover);
        preview_button(p, &bx, "Queue", false, MZT_FILES_HIT_QUEUE, false, e->full_path, allow_hover);
        p->y += 41.0f;
    }
    char size[24];
    mzt_format_bytes(e->size_bytes, size);
    if (e->is_audio && e->duration_sec > 0.0) {
        char length[32];
        mzt_format_duration(e->duration_sec, length);
        preview_fact(p, "Length", length, STYLE_SMALL, th->text_primary);
    }
    /* A shared codec describes every audio file in the folder, this one included. */
    bool shared = e->is_audio && sum != NULL && sum->valid && sum->codec[0] != '\0';
    preview_fact(p, e->is_audio ? "Format" : "Type",
                 shared ? format_text(ui, sum->codec, sum->bit_depth, sum->sample_rate_hz)
                        : format_text(ui, ext, 0, 0), STYLE_SMALL, th->text_primary);
    preview_fact(p, "Size", size, STYLE_SMALL, th->text_primary);
    if (!e->is_audio) return;
    preview_rating(p, e->rating);
    preview_fact(p, "In library", e->in_library ? "Yes" : "No", e->in_library ? STYLE_SMALL_SEMIBOLD : STYLE_SMALL,
                 e->in_library ? th->ok_green : th->text_primary);
}

static void preview_folder(preview_pen *p, const char *path, const mzt_file_entry *e,
                           const mzt_files_summary *sum, bool allow_hover) {
    mzt_ui *ui = p->ui;
    const mzt_theme *th = ui->theme;
    bool known = sum != NULL && sum->valid;
    const char *title = known && sum->title[0] != '\0' ? sum->title : mzt_files_label(path);
    const char *detail = "";
    if (known) {
        const char *join = sum->artist[0] != '\0' && sum->year[0] != '\0' ? ", " : "";
        detail = mzt_arena_printf(ui, "%s%s%s", sum->artist, join, sum->year);
    }
    preview_heading(p, title, detail);
    bool music = !(known && sum->track_count == 0 && sum->dir_count == 0) && !(e != NULL && e->track_count == 0);
    if (music) {
        float bx = p->x;
        preview_button(p, &bx, "Play folder", true, MZT_FILES_HIT_PLAY, true, path, allow_hover);
        preview_button(p, &bx, "Queue", false, MZT_FILES_HIT_QUEUE, true, path, allow_hover);
        p->y += 41.0f;
    }
    if (!known) {
        if (e != NULL && e->track_count >= 0) {
            preview_fact(p, "Tracks", mzt_arena_printf(ui, "%d", e->track_count), STYLE_SMALL, th->text_primary);
        }
        return;
    }
    if (sum->track_count > 0) {
        const char *length = length_words(ui, sum->duration_sec);
        preview_fact(p, "Tracks", mzt_arena_printf(ui, "%d%s%s", sum->track_count, length[0] != '\0' ? ", " : "", length),
                     STYLE_SMALL, th->text_primary);
        preview_fact(p, "Format", format_text(ui, sum->codec, sum->bit_depth, sum->sample_rate_hz),
                     STYLE_SMALL, th->text_primary);
    }
    if (sum->dir_count > 0) {
        preview_fact(p, "Folders", mzt_arena_printf(ui, "%d", sum->dir_count), STYLE_SMALL, th->text_primary);
    }
    if (sum->other_count > 0 && sum->track_count == 0) {
        preview_fact(p, "Other files", mzt_arena_printf(ui, "%d", sum->other_count), STYLE_SMALL, th->text_primary);
    }
    char size[24];
    mzt_format_bytes(sum->size_bytes, size);
    preview_fact(p, "Size", size, STYLE_SMALL, th->text_primary);
    if (sum->track_count <= 0) return;
    if (sum->in_library_count >= sum->track_count) {
        preview_fact(p, "In library", mzt_arena_printf(ui, "All %d %s", sum->track_count,
                                                       plural(sum->track_count, "track", "tracks")),
                     STYLE_SMALL_SEMIBOLD, th->ok_green);
    } else {
        preview_fact(p, "In library", mzt_arena_printf(ui, "%d of %d", sum->in_library_count, sum->track_count),
                     STYLE_SMALL, th->text_primary);
    }
    if (sum->average_rating > 0) preview_rating(p, sum->average_rating);
}

void mzt_files_build_preview(mzt_ui *ui, mzt_ipc *ipc, const gishur_box *b, bool allow_hover) {
    if (ui == NULL || b == NULL || b->width < 80.0f || b->height < 40.0f) return;
    const mzt_theme *th = ui->theme;
    mzt_emit_fill(ui, ID_FILES_PREVIEW, b, 0.0f, th->popup_bg, 0U);
    mzt_emit_fill_xywh(ui, ID_FILES_PREVIEW, b->x, b->y, 1.0f, b->height, 0.0f, th->hairline_dark, 0U);

    mzt_files_state state = mzt_files_current_state(ui, ipc);
    const mzt_file_entry *entry = preview_entry(ui, state);
    const char *dir = ui->files_current_path;
    const char *path = entry != NULL ? entry->full_path : dir;
    bool folder = entry == NULL || entry->is_dir;
    const mzt_files_listing *list = mzt_files_listing_of(ui, ipc, folder ? path : dir);
    const mzt_files_summary *sum = list != NULL && list->summary.valid ? &list->summary : NULL;

    bool wide = b->width >= 340.0f;
    float pad_x = wide ? 34.0f : 14.0f;
    float pad_y = wide ? 22.0f : 14.0f;
    float side = fminf(b->width - pad_x * 2.0f, 270.0f);
    side = floorf(fminf(side, fmaxf(b->height * 0.5f, 60.0f)));
    preview_pen pen = {
        .ui = ui, .vp = b, .x = b->x + pad_x, .y = b->y + pad_y,
        .w = b->width - pad_x * 2.0f, .clip = mzt_push_clip(ui, b),
    };
    gishur_box cover = mzt_files_box(pen.x, pen.y, side, side);
    pen.y += side + 12.0f;

    if (entry == NULL && sum == NULL && state == MZT_FILES_STATE_WAIT) {
        float fade = mzt_skel_local_fade(ui, UINT64_C(0xF11E000000000001));
        mzt_emit_skel_bar(ui, ID_FILES_PREVIEW, cover.x, cover.y, side, side, fade, pen.clip);
        preview_heading(&pen, mzt_files_label(dir), "");
        for (int i = 0; i < 3; ++i) {
            mzt_emit_skel_bar(ui, ID_FILES_PREVIEW, pen.x, pen.y + (float)i * 21.0f,
                              mzt_skel_col_width(i, COL_KIND_ARTIST, pen.w), 8.0f, fade, pen.clip);
        }
        return;
    }

    const char *art = "";
    if (!folder) {
        art = entry->is_audio ? entry->full_path : "";
    } else if (sum != NULL && sum->cover_path[0] != '\0') {
        art = sum->cover_path;
    } else if (entry != NULL) {
        art = entry->cover_path;
    }
    if (!folder && !entry->is_audio) {
        float sz = floorf(side * 0.36f);
        mzt_emit_fill(ui, ID_FILES_PREVIEW, &cover, 5.0f, th->placeholder_bg, pen.clip);
        mzt_emit_image_xywh(ui, ID_FILES_PREVIEW, MZT_IMG_DOCUMENT, floorf(cover.x + (side - sz) * 0.5f),
                            floorf(cover.y + (side - sz) * 0.5f), sz, sz, 0.0f, th->text_muted, pen.clip);
    } else {
        mzt_files_emit_cover(ui, ipc, ID_FILES_PREVIEW, &cover, art, 5.0f, pen.clip);
    }
    if (folder) preview_folder(&pen, path, entry, sum, allow_hover);
    else preview_file(&pen, entry, sum, allow_hover);
}
