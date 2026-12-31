#include "ui_access.h"
#include "ui_internal.h"
#include "ui_files.h"
#include "p6/p6_utf8.h"
#include "sha256.h"

#include <assert.h>
#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define ENABLED USH_ACCESS_ENABLED
#define ACT USH_ACCESS_ACTIVATE
#define FOCUS USH_ACCESS_FOCUS
#define SCROLL USH_ACCESS_SCROLL
#define PRIVATE USH_ACCESS_PROTECTED
#define FOCUSED USH_ACCESS_FOCUSED
#define MODAL USH_ACCESS_MODAL
#define SELECTED(x) (USH_ACCESS_SELECTABLE | ((x) ? USH_ACCESS_SELECTED : 0U))
#define CHECKED(x) (USH_ACCESS_CHECKABLE | ((x) ? USH_ACCESS_CHECKED : 0U))
#define EXPANDED(x) ((x) ? USH_ACCESS_EXPANDED : 0U)

/* Independent slabs keep parent IDs and text stable while the node array grows. */
typedef struct page {
    struct page *next;
    size_t size, used;
    char data[];
} page;

struct mzt_access {
    ush_access_tree tree;
    ush_access_node *nodes;
    size_t cap;
    page *pages, *cursor;
    bool failed, focused;
    uint64_t signature;
    mzt_ui *ui;
    const mzt_ipc_state *st;
    const umber_frame *frame;
};

mzt_access *mzt_access_create(void) { return calloc(1, sizeof(mzt_access)); }

void mzt_access_destroy(mzt_access *a) {
    if (!a) return;
    while (a->pages) {
        page *next = a->pages->next;
        free(a->pages);
        a->pages = next;
    }
    free(a->nodes);
    free(a);
}

static char *slab_alloc(mzt_access *a, size_t n) {
    if (a->failed) return NULL;
    page **p = a->cursor ? &a->cursor : &a->pages;
    while (*p && n >= (*p)->size - (*p)->used) p = &(*p)->next;
    if (!*p) {
        size_t size = n < 16384 ? 16384 : n + 1;
        if (size > SIZE_MAX - sizeof(page) || !(*p = malloc(sizeof(page) + size))) {
            a->failed = true;
            return NULL;
        }
        **p = (page){.size = size};
    }
    a->cursor = *p;
    char *out = (*p)->data + (*p)->used;
    (*p)->used += n + 1;
    return out;
}

static void sanitize_utf8(char *out, size_t n) {
    /* Fixed-size IPC fields can end in an incomplete code point. */
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t next;
        if ((unsigned char)out[i] < 128) ++i;
        else if (p6_utf8_decode_next(out, n, i, &cp, &next)) i = next;
        else out[i++] = '?';
    }
}

static const char *copy(mzt_access *a, const char *s) {
    if (a->failed || !s || !*s) return "";
    size_t n = strlen(s);
    char *out = slab_alloc(a, n);
    if (!out) return "";
    memcpy(out, s, n + 1);
    sanitize_utf8(out, n);
    return out;
}

static const char *format(mzt_access *a, const char *fmt, ...) {
    if (a->failed || !fmt) return "";
    char buf[256];
    va_list args, again;
    va_start(args, fmt);
    va_copy(again, args);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n < 0) {
        va_end(again);
        a->failed = true;
        return "";
    }
    if ((size_t)n < sizeof(buf)) {
        va_end(again);
        return copy(a, buf);
    }
    char *out = slab_alloc(a, (size_t)n);
    if (!out) {
        va_end(again);
        return "";
    }
    int written = vsnprintf(out, (size_t)n + 1U, fmt, again);
    va_end(again);
    if (written < 0) {
        out[0] = '\0';
        a->failed = true;
        return "";
    }
    sanitize_utf8(out, (size_t)n);
    return out;
}

static gishur_box box(mzt_access *a, uint64_t id) {
    gishur_box b = {0};
    if (!mzt_ui_find_node_box(a->ui, id, &b)) return (gishur_box){0};
    return b;
}

static gishur_box popup(mzt_popup_rect r) {
    if (!r.visible) return (gishur_box){0};
    return (gishur_box){.x=r.x, .y=r.y, .width=r.w, .height=r.h};
}

static gishur_box intersect(gishur_box b, gishur_box clip) {
    float x = fmaxf(b.x, clip.x), y = fmaxf(b.y, clip.y);
    return (gishur_box){.x=x, .y=y,
        .width=fminf(b.x + b.width, clip.x + clip.width) - x,
        .height=fminf(b.y + b.height, clip.y + clip.height) - y};
}

static const char *node(mzt_access *a, const char *parent, gishur_box b,
                        const char *id, const char *role, const char *name, const char *value,
                        uint32_t flags, uint32_t actions) {
    if (!parent || a->failed || !(b.width > 0 && b.height > 0)) return NULL;
    if (!isfinite(b.x) || !isfinite(b.y) || !isfinite(b.width) || !isfinite(b.height)) {
        a->failed = true;
        return NULL;
    }
    double x = ceil(fmax(0, b.x)), y = ceil(fmax(0, b.y));
    double r = floor(fmin(a->tree.width, (double)b.x + b.width));
    double end = floor(fmin(a->tree.height, (double)b.y + b.height));
    if (!(x < r && y < end)) return NULL;
    if (a->tree.count == a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 128;
        ush_access_node *nodes = cap > SIZE_MAX / sizeof(*nodes) ? NULL : realloc(a->nodes, cap * sizeof(*nodes));
        if (!nodes) { a->failed = true; return NULL; }
        a->cap = cap;
        a->nodes = nodes;
    }
    if (!(flags & ENABLED)) actions = 0;
    if (flags & PRIVATE) {
        value = "";
        actions = 0;
    }
    if (flags & FOCUSED) {
        if (a->focused) flags &= ~FOCUSED;
        a->focused = true;
    }
    if ((flags & FOCUSED) || (actions & FOCUS)) flags |= USH_ACCESS_FOCUSABLE;
    ush_access_node *n = &a->nodes[a->tree.count++];
    *n = (ush_access_node){copy(a, id), parent, role, copy(a, name && *name ? name : role), "", copy(a, value),
                            (int32_t)x, (int32_t)y, (int32_t)(r-x), (int32_t)(end-y), flags, actions};
    return n->id;
}

static const char *node_with_desc(mzt_access *a, const char *parent, gishur_box b,
                                  const char *id, const char *role, const char *name,
                                  const char *description, const char *value,
                                  uint32_t flags, uint32_t actions) {
    const char *out = node(a, parent, b, id, role, name, value, flags, actions);
    if (out != NULL && description != NULL && *description != '\0') {
        a->nodes[a->tree.count - 1].description = copy(a, description);
    }
    return out;
}

static void button(mzt_access *a, const char *parent, gishur_box b, const char *id, const char *name) {
    node(a, parent, b, id, "button", name, "", ENABLED, ACT);
}

static void entry(mzt_access *a, const char *parent, gishur_box b, const char *id, const char *name,
                  const char *value, bool focus, bool secret) {
    node(a, parent, b, id, "entry", name, value,
         ENABLED | USH_ACCESS_EDITABLE | (focus ? FOCUSED : 0) | (secret ? PRIVATE : 0),
         ACT | FOCUS | USH_ACCESS_TEXT);
}

static void editor(mzt_access *a, const char *parent, gishur_box b, const char *id, const char *name,
                   const p6_text_input *input, bool secret) {
    entry(a, parent, b, id, name, secret ? "" : p6_text_input_text(input), input->focused, secret);
}

static const struct { uint64_t box; const char *id, *name; } player[] = {
    {ID_BTN_PREV, "frame/previous", "Previous"},
    {ID_BTN_PLAY, "frame/play-pause", "Play"},
    {ID_BTN_NEXT, "frame/next", "Next"},
    {ID_PB_FAV_BTN, "frame/favorite", "Like"},
    {ID_PB_DISLIKE_BTN, "frame/dislike", "Clear dislike"},
    {ID_SEEK_TRACK, "frame/seek", "Seek"},
    {ID_PB_STOP_AFTER, "frame/stop-after", "Stop after"},
    {ID_BTN_VOL_ICON, "frame/volume", "Mute"},
    {ID_BTN_REPEAT, "frame/repeat", "Repeat"},
    {ID_BTN_SHUFFLE, "frame/shuffle", "Shuffle"},
    {ID_BTN_RADIO_IND, "frame/radio", "Radio"},
    {ID_BTN_AUTOPLAY, "frame/autoplay", "Autoplay"},
};

uint64_t mzt_access_player_id(const char *id) {
    for (size_t i = 0; id && i < COUNT(player); ++i)
        if (!strcmp(id, player[i].id)) return player[i].box;
    return 0;
}

static const char *option(const p6_select *sel) {
    return sel->selected_index < sel->option_count ? sel->options[sel->selected_index].label : "";
}

/* Describe a miss on inspection of its owner. No live announcement is
 * emitted for loading, successful delivery or quality changes. */
static void describe_artwork(mzt_access *a, const char *id, const char *key) {
    if (!id || !key || !*key || !a->tree.count || a->st->conn != MZT_CONN_CONNECTED) return;
    const mzt_art_entry *e = mzt_ipc_artwork_entry(a->st, key);
    if (!e || *e->path) return;
    const char *reason = e->status == MZT_ART_DEFINITIVE_MISS ? "No artwork found." :
                         e->status == MZT_ART_TRANSIENT_MISS ? "Artwork temporarily unavailable." : NULL;
    if (reason) a->nodes[a->tree.count - 1].description = a->st->art_sync_unsupported ? reason :
        format(a, "%s Choose Retry missing artwork in View.", reason);
}

static void transport(mzt_access *a, const char *root) {
    mzt_ui *u = a->ui;
    const mzt_ipc_state *s = a->st;
    const char *p = node(a, root, box(a, ID_PLAYER_BAR), "frame/player", "panel", "Playback", "", ENABLED, 0);
    if (mzt_ipc_has_active_track(s)) describe_artwork(a, p, "__current__");
    for (size_t i = 0; i < COUNT(player); ++i) {
        uint64_t id = player[i].box;
        gishur_box b = box(a, id), usable;
        bool enabled = mzt_player_control_box(u, s, id, &usable);
        uint32_t flags = enabled ? ENABLED : 0;
        if (enabled && u->player_focus == id) flags |= FOCUSED;
        const char *value = "", *name = player[i].name;
        switch (id) {
        case ID_BTN_PLAY: if (s->is_playing) name = "Pause"; break;
        case ID_PB_FAV_BTN: flags |= CHECKED(u->track_preference > 0); break;
        case ID_PB_DISLIKE_BTN: if (u->track_preference >= 0) continue; break;
        case ID_PB_STOP_AFTER: if (!s->stop_after_active) continue; break;
        case ID_SEEK_TRACK:
            value = format(a, "%.0f of %.0f seconds", s->elapsed_sec, s->duration_sec);
            break;
        case ID_BTN_VOL_ICON:
            if (!mzt_ui_shows_player_volume(s)) continue;
            if (s->volume_percent <= 0) name = "Unmute";
            value = format(a, "%.0f%%", s->volume_percent);
            break;
        case ID_BTN_REPEAT: value = option(&u->repeat_select); break;
        case ID_BTN_SHUFFLE: value = option(&u->shuffle_select); break;
        case ID_BTN_RADIO_IND:
            if (!s->radio_active && u->shuffle_select.selected_index != 3) continue;
            flags |= CHECKED(s->radio_active);
            break;
        case ID_BTN_AUTOPLAY:
            if (!u->autoplay_enabled) continue;
            flags |= CHECKED(true);
            break;
        }
        node(a, p, b, player[i].id, id == ID_SEEK_TRACK ? "slider" : "button", name, value, flags, id == ID_SEEK_TRACK ? FOCUS : ACT | FOCUS);
    }
    mzt_active_track_labels labels = mzt_get_active_track_labels(s);
    if (labels.title && *labels.title)
        node(a, p, box(a, ID_PB_TITLE_GRP), "frame/now-playing", "label", labels.title, labels.artist, ENABLED, 0);
    node(a, p, box(a, ID_PB_RATING_STRIP), "frame/rating", "slider", "Track rating", "",
         mzt_ipc_has_active_track(s) ? ENABLED : 0, 0);
}

/* Identity follows a queue occurrence or playlist item through reordering.
 * A missing occurrence uses the absolute source position to distinguish
 * repeated tracks in offline and incomplete slices. Paths stay private. */
static void row_id(const mzt_ui *u, const mzt_visible_row_meta *r, const char *kind, char out[128]) {
    char key[1024], digest[65];
    if (!strcmp(kind, "row") && u->view == MZT_VIEW_PLAYLISTS && r->playlist_item_id)
        snprintf(key, sizeof(key), "playlist:%" PRId64 ":%" PRId64, u->selected_playlist_id, r->playlist_item_id);
    else if (*r->occurrence_id)
        snprintf(key, sizeof(key), "occurrence:%s", r->occurrence_id);
    else {
        int pos = (u->view == MZT_VIEW_QUEUE || u->view == MZT_VIEW_PLAYLISTS || !strcmp(kind, "queue-row") ||
                   !*r->path) ? r->global_index : -1;
        snprintf(key, sizeof(key), "source:%d:%s", pos, *r->path ? r->path : r->title);
    }
    mzt_sha256_hex((const uint8_t *)key, strlen(key), digest);
    snprintf(out, 128, "%s/%s[%.32s]", mzt_view_name(u->view), kind, digest);
}

int mzt_access_table_row(const mzt_ui *u, const char *id) {
    if (!u || !id || !strstr(id, "/row[")) return -1;
    const char *suffix = strchr(id, '#');
    size_t len = suffix ? (size_t)(suffix - id) : strlen(id);
    unsigned occurrence = 0;
    gishur_box vp;
    if (!mzt_ui_find_node_box(u, ID_LIST_VIEWPORT, &vp)) return -1;
    for (int i = 0; i < u->vis_row_count; ++i) {
        if (u->vis_rows[i].is_skeleton || u->vis_rows[i].is_separator || u->vis_rows[i].global_index < 0) continue;
        char key[128];
        row_id(u, &u->vis_rows[i], "row", key);
        if (strlen(key) != len || strncmp(id, key, len)) continue;
        gishur_box b;
        if (!mzt_ui_find_node_box(u, ID_ROW_BASE + (uint64_t)i * 16U, &b)) continue;
        b = intersect(b, vp);
        if (b.width < 1 || b.height < 1) continue;
        char number[24] = "";
        if (++occurrence > 1) snprintf(number, sizeof(number), "#%u", occurrence);
        if (!strcmp(id + len, number)) return u->vis_rows[i].global_index;
    }
    return -1;
}

static const char *keyed(mzt_access *a, const char *prefix, const char *key) {
    char digest[65];
    mzt_sha256_hex((const uint8_t *)key, strlen(key), digest);
    return format(a, "%s[%.32s]", prefix, digest);
}

static bool selection_focus(const ush_selection *sel, int index) {
    size_t position;
    return sel && ush_selection_focus(sel, &position) && position == (size_t)index;
}

static bool pane_focus(mzt_ui *u) {
    return !u->player_focus && !mzt_ui_has_focused_text_input(u);
}

static void rows(mzt_access *a, const char *parent, bool sidebar) {
    mzt_ui *u = a->ui;
    gishur_box vp = box(a, sidebar ? ID_RS_QUEUE_LIST : ID_LIST_VIEWPORT);
    const char *view = mzt_view_name(u->view);
    const char *p = node(a, parent, vp, format(a, "%s/%s", view, sidebar ? "queue" : "list"),
                         "list", sidebar ? "Queue" : mzt_view_label(u->view), "", ENABLED, SCROLL);
    bool focused = pane_focus(u) && (sidebar ? mzt_rs_queue_focused(u) :
        (u->view != MZT_VIEW_LIBRARY || u->lib_focus_panel == MZT_LP_TRACKS) &&
        (u->view != MZT_VIEW_PLAYLISTS || u->playlist_items_focused));
    int count = sidebar ? u->vis_rs_row_count : u->vis_row_count;
    bool has_skeletons = false;
    gishur_box skel_box = {0};
    for (int i = 0; p && i < count; ++i) {
        const mzt_visible_row_meta *r = sidebar ? &u->vis_rs_rows[i] : &u->vis_rows[i];
        uint64_t tag = sidebar ? ID_RS_QUEUE_ROW_BASE + (uint64_t)i : ID_ROW_BASE + (uint64_t)i * 16U;
        gishur_box b = intersect(box(a, tag), vp);
        if (b.height < 1 || b.width < 1) continue;
        if (r->is_skeleton) {
            if (!has_skeletons) {
                skel_box = b;
                has_skeletons = true;
            } else {
                float x0 = fminf(skel_box.x, b.x);
                float y0 = fminf(skel_box.y, b.y);
                float x1 = fmaxf(skel_box.x + skel_box.width, b.x + b.width);
                float y1 = fmaxf(skel_box.y + skel_box.height, b.y + b.height);
                skel_box.x = x0;
                skel_box.y = y0;
                skel_box.width = x1 - x0;
                skel_box.height = y1 - y0;
            }
            continue;
        }
        if (r->is_separator || r->global_index < 0) {
            double radio_since = 0.0;
            bool radio_pending = mzt_ui_radio_start_is_pending(u, a->st, &radio_since);
            bool radio_failed = mzt_ui_radio_start_is_failed(u, a->st);
            if (radio_failed) {
                node(a, p, b, format(a, "%s/%s-separator", view, sidebar ? "queue" : "list"),
                     "separator", "Could not load radio", "", ENABLED, 0);
                gishur_box rbox = sidebar ? u->last_rs_radio_retry_box : u->last_queue_radio_retry_box;
                int64_t rreq = sidebar ? u->last_rs_radio_retry_req_id : u->last_queue_radio_retry_req_id;
                if (rbox.width > 0.0f && rbox.height > 0.0f &&
                    rreq > 0 && a->st != NULL && a->st->queue_radio_start.id == rreq) {
                    button(a, p, rbox, sidebar ? "frame/radio-retry" : "queue/radio-retry", "Retry");
                }
            } else {
                const char *sep_left = NULL, *sep_right = NULL;
                mzt_queue_sep_labels_ex(u, a->st, &sep_left, &sep_right);
                bool radio_slow = radio_pending && radio_since > 0.0 &&
                                  (u->skel_now_ms - radio_since) >= 5000.0;
                const char *sep_lbl = (sep_right != NULL && sep_right[0] != '\0')
                    ? format(a, "%s \xC2\xB7 %s", sep_left, sep_right)
                    : copy(a, sep_left);
                node(a, p, b, format(a, "%s/%s-separator", view, sidebar ? "queue" : "list"),
                     "separator", sep_lbl, radio_slow ? "Still loading radio..." : "", ENABLED, 0);
            }
            continue;
        }
        if (r->is_held) continue;
        int j = r->global_index;
        bool selected = sidebar ? ush_selection_contains(u->rs_queue_sel, (size_t)j) :
            mzt_sel_contains(u, j) || (u->view == MZT_VIEW_FILES && !i && u->selected_row < 0 && !u->selected_row_count);
        bool focus = focused && (sidebar ? selection_focus(u->rs_queue_sel, j) : u->focused_row == j);
        char key[128];
        row_id(u, r, sidebar ? "queue-row" : "row", key);
        bool enabled = *r->title || *r->path || *r->occurrence_id;
        const char *id = node(a, p, b, key, "row", *r->title ? r->title : enabled ? "Untitled" : "Loading", "",
             (enabled ? ENABLED : 0) | SELECTED(selected) | (focus ? FOCUSED : 0), ACT | FOCUS);
        if (r->renders_artwork) describe_artwork(a, id, r->artwork_key);
    }
    if (!has_skeletons && !sidebar && u->list_local_loading_skel && vp.width >= 1.0f && vp.height >= 1.0f) {
        has_skeletons = true;
        skel_box = vp;
    }
    if (p && has_skeletons && skel_box.width >= 1.0f && skel_box.height >= 1.0f) {
        node(a, p, skel_box, format(a, "%s/%s-loading", view, sidebar ? "queue" : "list"),
             "status", "Loading tracks", "", ENABLED, 0);
    }
}

static void library(mzt_access *a, const char *p) {
    mzt_ui *u = a->ui;
    bool focus = pane_focus(u);
    gishur_box vp = box(a, ID_AS_VIEWPORT);
    const char *list = node(a, p, vp, "library/facets", "list", mzt_group_mode_label(mzt_effective_group_mode(u)),
                            "", ENABLED, SCROLL);
    for (int i = 0; list && i < u->vis_facet_count; ++i) {
        int idx = u->vis_facet_indices[i];
        if (idx < 0 || idx >= u->catalog.facet_count) continue;
        const mzt_cat_facet *f = &u->catalog.facets[idx];
        bool selected = *u->selected_facet && !strcmp(f->label, u->selected_facet);
        const char *key = keyed(a, "library/facet", *f->selection_key ? f->selection_key : f->label);
        node(a, list, intersect(box(a, ID_AS_ROW_BASE + (uint64_t)i), vp), key, "row", f->label, "",
             ENABLED | SELECTED(selected) | (focus && selected && u->lib_focus_panel == MZT_LP_ARTISTS ? FOCUSED : 0), ACT);
    }
    vp = box(a, ID_ALBUM_GRID);
    list = node(a, p, vp, "library/albums", "list", "Albums", "", ENABLED, SCROLL);
    for (int i = 0; list && i < u->vis_album_count; ++i) {
        int idx = u->vis_album_indices[i];
        if (idx < 0 || idx >= u->catalog.album_count) continue;
        const mzt_cat_album *al = &u->catalog.albums[idx];
        const char *key = *al->selection_key ? al->selection_key : al->album;
        bool selected = u->library_music_explorer ? !strcmp(key, u->explorer_expanded_album_key) :
            ((*u->selected_album_key && *al->selection_key ? !strcmp(key, u->selected_album_key) :
              !strcmp(al->album, u->selected_album)) || mzt_album_is_marked(u, al) ||
             (!*u->selected_album_key && !*u->selected_album && !u->album_marked_count && !i));
        const char *id = node(a, list, intersect(box(a, ID_ALBUM_TILE_BASE + (uint64_t)i), vp), keyed(a, "library/album", key),
             "row", al->album, al->artist, ENABLED | SELECTED(selected) | EXPANDED(selected && u->library_music_explorer) |
             (focus && u->lib_focus_panel == MZT_LP_ALBUMS && idx == u->album_cursor_idx ? FOCUSED : 0), ACT);
        char art[384];
        mzt_format_album_art_key(al, art);
        describe_artwork(a, id, art);
    }
    for (int i = 0; list && i < u->vis_drawer_row_count; ++i) {
        const mzt_visible_row_meta *r = &u->vis_drawer_rows[i];
        gishur_rect hit = r->hit_rect;
        gishur_box b = {.x=hit.x, .y=hit.y, .width=hit.width, .height=hit.height};
        char id[128];
        row_id(u, r, "drawer-row", id);
        const char *row = node(a, list, b, id, "row", r->title, "", ENABLED, ACT);
        if (r->renders_artwork) describe_artwork(a, row, r->artwork_key);
    }
    button(a, p, u->last_as_corner_box, "library/group", "Group by");
    button(a, p, u->last_album_corner_box, "library/sort", "Sort albums");
}

static void playlists(mzt_access *a, const char *p) {
    mzt_ui *u = a->ui;
    if (u->observed.id[0]) {
        node(a, p, box(a, ID_TOOLBAR_SUMMARY), "playlists/saved", "label", u->observed.summary, "", ENABLED, 0);
        static const char *const ids[] = {"playlists/play", "playlists/online", "playlists/export",
                                         "playlists/edit", "playlists/older",
                                         "playlists/newer", "playlists/current", "playlists/recover"};
        for (uint64_t action = ID_OBS_PLAY; action <= ID_OBS_RECOVER; ++action) {
            const char *label = mzt_observed_label(u, a->st, action);
            if (label) button(a, p, box(a, action), ids[action - ID_OBS_PLAY], label);
        }
    } else if (mzt_has_writable_playlist_extension(a->st)) {
        gishur_box rev = box(a, ID_PL_REMOTE_REVIEW);
        if (rev.width > 0.0f && rev.height > 0.0f)
            button(a, p, rev, "playlists/remote-review", "Review upstream...");
        gishur_box cr = box(a, ID_PL_REMOTE_CREATE);
        if (cr.width > 0.0f && cr.height > 0.0f)
            button(a, p, cr, "playlists/remote-create", "New service playlist...");
    }
    gishur_box vp = box(a, ID_PL_SB_VIEWPORT);
    const char *list = node(a, p, vp, "playlists/sidebar", "list", "Playlists and saved queues", "", ENABLED, SCROLL);
    if (list && u->pl_sb_loading_skel && u->pl_sb_skel_box.width >= 1.0f && u->pl_sb_skel_box.height >= 1.0f) {
        node(a, list, u->pl_sb_skel_box, "playlists/sidebar-loading", "status", "Loading playlists", "", ENABLED, 0);
    }
    for (int i = 0; list && i < u->vis_pl_sb_count; ++i) {
        int j = u->vis_pl_sb_indices[i];
        if (j < 0 || j >= u->pl_sb_count) continue;
        const mzt_pl_sb_entry *e = &u->pl_sb_entries[j];
        if (e->kind == MZT_PL_SB_SPACER) continue;
        gishur_box b = intersect(box(a, ID_PL_SB_ROW_BASE + (uint64_t)i), vp);
        if (e->kind == MZT_PL_SB_PROVIDER) {
            node(a, list, b, keyed(a, "playlists/provider", e->key), "button", e->subtitle, "",
                 ENABLED | EXPANDED(!u->observed.groups[e->index].folded), ACT);
        } else if (e->kind == MZT_PL_SB_OBSERVED) {
            bool focused = pane_focus(u) && !u->playlist_items_focused && u->pl_sb_focus_row == j;
            node(a, list, b, keyed(a, "playlists/observed", e->key), "row", e->label, e->subtitle,
                 ENABLED | SELECTED(!strcmp(e->key, u->observed.id)) | (focused ? FOCUSED : 0), ACT);
        } else if (e->kind == MZT_PL_SB_GROUP_HDR) {
            node(a, list, b, format(a, "playlists/group[%d]", e->index), "button", e->label, "",
                 ENABLED | EXPANDED(e->index >= 0 && e->index < 3 && u->saved_queue_group_open[e->index]), ACT);
        } else {
            const char *id = *e->key ? keyed(a, "playlists/item", e->key) :
                format(a, "playlists/item[%" PRId64 "]", e->playlist_id);
            bool focused = pane_focus(u) && !u->playlist_items_focused && u->pl_sb_focus_row == j;
            node(a, list, b, id, "row", e->label, "", ENABLED | SELECTED(e->selected || mzt_pl_sb_sel_contains(u, j)) |
                 (focused ? FOCUSED : 0), ACT);
        }
    }
}

static void history(mzt_access *a, const char *p) {
    mzt_ui *u = a->ui;
    mzt_history_pane *pane = mzt_ui_active_history_pane(u);
    int tab = mzt_ui_active_history_subtab(u);
    static const char *const names[] = {
        "", "Listening history", "Scrobblers", "Destinations", "Listen", "Scrobble selected",
        "Forget track's listening behavior", "Retry pending", "Clear backlog", "Refresh", "Enabled",
        "Destination name", "Destination URL", "Test", "Credentials", "Manage credentials", "Remove",
        "Add destination", "Offline", "Last.fm API", "Backfill service", "Start", "Cancel", "Reset",
        "Scrobble threshold percentage", "Scrobble threshold seconds"
    };
    static_assert(COUNT(names) == MZT_HHIT_SCROB_THRESH_SECS + 1, "history access names");
    if (!pane || tab < 0 || tab > 1) return;
    gishur_box vp = pane->tabs[tab].viewport;
    const char *list = node(a, p, vp, "history/list", "list", names[1 + tab], "", ENABLED, SCROLL);
    for (int i = 0; i < u->hist_hit_count; ++i) {
        const mzt_hist_hit *h = &u->hist_hits[i];
        int j = h->index;
        const char *name = names[h->control], *role = "button", *parent = p;
        const char *id = format(a, "history/control[%d,%d]", h->control, j);
        uint32_t flags = h->kind == MZT_HHIT_NONE ? 0 : ENABLED, actions = ACT;
        gishur_box b = h->rect;
        if (h->control == MZT_HHIT_ROW) {
            if (h->kind == MZT_HHIT_NONE) {
                if (j >= 0 && j < u->catalog.track_count) {
                    const mzt_cat_track *track = &u->catalog.tracks[j];
                    node(a, list, b, keyed(a, "history/row", track->path), "row", track->title, "", 0, 0);
                }
                continue;
            }
            if ((size_t)j >= a->st->history_count) continue;
            const mzt_history_row *r = &a->st->history_rows[j];
            id = *r->listen_id ? keyed(a, "history/row", r->listen_id) : format(a, "history/row[%" PRId64 "]", r->id);
            parent = list;
            name = r->track.title;
            role = "row";
            flags = (r->placeholder ? 0 : ENABLED) | SELECTED(ush_selection_contains(pane->selection, (size_t)j));
            if (!pane->inline_input.focused && !pane->thresh_input.focused && !u->player_focus &&
                selection_focus(pane->selection, j)) flags |= FOCUSED;
        } else if (h->control == MZT_HHIT_TAB_LOG || h->control == MZT_HHIT_TAB_SCROB) {
            role = "tab";
            flags |= SELECTED(tab == j);
        } else if (h->control >= MZT_HHIT_SCROB_TOGGLE && h->control <= MZT_HHIT_SCROB_REMOVE) {
            if ((size_t)j >= a->st->scrobbler_count) continue;
            parent = list;
            b = intersect(b, vp);
            if (h->control == MZT_HHIT_SCROB_TOGGLE) {
                role = "checkbox";
                flags |= CHECKED(a->st->scrobblers[j].enabled);
            } else if (h->control == MZT_HHIT_SCROB_NAME || h->control == MZT_HHIT_SCROB_URL) {
                bool active = pane->inline_row == j && pane->inline_field == (h->control == MZT_HHIT_SCROB_URL);
                entry(a, parent, b, id, name, "", active && pane->inline_input.focused, true);
                continue;
            }
        } else if (h->control == MZT_HHIT_SCROB_OFFLINE) {
            role = "checkbox";
            flags |= CHECKED(u->scrobbler_offline_mode);
        } else if (h->control == MZT_HHIT_SCROB_THRESH_PCT || h->control == MZT_HHIT_SCROB_THRESH_SECS) {
            bool is_pct = (h->control == MZT_HHIT_SCROB_THRESH_PCT);
            mzt_scrob_thresh_field field = is_pct ? MZT_THRESH_PERCENT : MZT_THRESH_SECONDS;
            bool editing = (pane->thresh_field == field && pane->thresh_input.focused);
            bool dragging = (pane->thresh_drag_active && pane->thresh_drag_field == field);
            int cur_val = dragging ? pane->thresh_drag_preview
                : (is_pct ? mzt_scrob_threshold_percent(a->st) : mzt_scrob_threshold_seconds(a->st));
            const char *val = editing ? p6_text_input_text(&pane->thresh_input)
                : (is_pct ? format(a, "%d%%", cur_val) : format(a, "%d s", cur_val));
            const char *desc = is_pct
                ? "1 to 100 percent. Tracks of unknown duration use seconds. The first threshold reached counts."
                : "1 to 3600 seconds. Tracks of unknown duration use this value. The first threshold reached counts.";
            uint32_t tflags = (h->kind == MZT_HHIT_NONE ? 0U : (ENABLED | USH_ACCESS_EDITABLE)) |
                              (editing ? FOCUSED : 0U);
            node_with_desc(a, parent, b,
                           is_pct ? "history/threshold-percent" : "history/threshold-seconds",
                           "entry", name, desc, val, tflags, ACT | FOCUS | USH_ACCESS_TEXT | SCROLL);
            continue;
        }
        node(a, parent, b, id, role, name, "", flags, actions);
    }
    if (list && tab == 0 && u->history_loading_skel &&
        u->history_skel_box.width >= 1.0f && u->history_skel_box.height >= 1.0f) {
        node(a, list, u->history_skel_box, "history/list-loading", "status", "Loading tracks", "", ENABLED, 0);
    }
}

static const char *destination(mzt_access *a, int j) {
    static const char *const labels[] = {"Home", "Mixes & Radio", "Explore", "Library", "Playlists", "Liked Songs", "History"};
    const mzt_ext_info *ext = mzt_pick_browsable_ext(a->st);
    if (ext && j >= 0 && j < ext->destination_count) return ext->destinations[j].label;
    return (size_t)j < COUNT(labels) ? labels[j] : "Destination";
}

static void extensions(mzt_access *a, const char *p) {
    mzt_ui *u = a->ui;
    const mzt_ipc_state *s = a->st;
    const mzt_ext_history *history_state = u->ext_history;
    node(a, p, box(a, ID_EXT_BACK), "extensions/back", "button", "Back", "",
         history_state && history_state->cursor ? ENABLED : 0, ACT);
    node(a, p, box(a, ID_EXT_FORWARD), "extensions/forward", "button", "Forward", "",
         history_state && history_state->cursor + 1 < history_state->count ? ENABLED : 0, ACT);
    gishur_box qbox = u->ext_search_pill_box.width > 0.0f ? u->ext_search_pill_box : box(a, ID_EXT_SEARCH_BOX);
    editor(a, p, qbox, "extensions/query", "Search catalogue", &u->ext_search_input, false);
    if (u->ext_search_clear_box.width > 0.0f)
        button(a, p, u->ext_search_clear_box, "extensions/clear", "Clear search");
    {
        const mzt_ext_info *aext = mzt_pick_browsable_ext(s);
        mzt_ext_acct_btn_mode amode = mzt_ext_acct_button_mode(u, s, aext);
        if (amode == MZT_EXT_ACCT_BTN_SIGN_IN)
            button(a, p, box(a, ID_EXT_ACCT_BTN), "extensions/accounts", "Sign in");
        else if (amode == MZT_EXT_ACCT_BTN_AVATAR)
            button(a, p, box(a, ID_EXT_ACCT_BTN), "extensions/accounts", "Account");
        if (amode != MZT_EXT_ACCT_BTN_AVATAR)
            button(a, p, box(a, ID_EXT_MORE_BTN), "extensions/more", "More");
    }
    button(a, p, box(a, ID_EXT_RETRY_BTN), "extensions/retry", "Retry");
    char progress[96];
    const char *label = mzt_ext_refresh_label(s, progress, sizeof(progress));
    if (label) node(a, p, box(a, ID_EXT_TITLE), "extensions/refresh", "status", label, "", ENABLED, 0);
    const char *list = node(a, p, box(a, ID_LIST_VIEWPORT), "extensions/list", "list", "Catalogue", "", ENABLED, SCROLL);
    static const char *const labels[] = {
        "", "Destination", "More destinations", "Back", "Section", "Album", "Play", "Tracks", "Column", "Track",
        "Rating", "Play", "More actions", "Previous", "Next", "Load more", "Load more", "Restore shelves",
        [MZT_EXT_HIT_EDIT_OBSERVED] = "Edit playlist",
        [MZT_EXT_HIT_DETAIL_CREDIT] = "Artist"
    };
    for (int i = 0; i < u->ext_hit_count; ++i) {
        const mzt_ext_hit *h = &u->ext_hits[i];
        int j = h->index;
        char row_name[sizeof(s->ext_items[0].title) + 64];
        const char *role = "button", *name = (size_t)h->kind < COUNT(labels) ? labels[h->kind] : "Action";
        const char *id = format(a, "extensions/control[%d,%d,%d]", h->kind, j, h->aux);
        const char *parent = h->kind <= MZT_EXT_HIT_BREADCRUMB || !list ? p : list;
        uint32_t flags = ENABLED, actions = ACT;
        if (h->kind == MZT_EXT_HIT_DEST_PILL) {
            role = "tab";
            name = destination(a, j);
            flags |= SELECTED(u->ext_subtab == j);
        } else if (h->kind == MZT_EXT_HIT_LIST_ROW || h->kind == MZT_EXT_HIT_CARD ||
                   h->kind == MZT_EXT_HIT_LIST_RATING || h->kind == MZT_EXT_HIT_CARD_PLAY) {
            if ((size_t)j < s->ext_item_count) {
                const mzt_ext_item *item = &s->ext_items[j];
                const char *key = *item->occurrence_key ? item->occurrence_key : *item->key ? item->key : item->title;
                id = keyed(a, format(a, "extensions/item-%d-%d-%d", h->kind, h->aux, j), key);
                if (h->kind == MZT_EXT_HIT_CARD || h->kind == MZT_EXT_HIT_LIST_ROW) {
                    name = item->title;
                    if (s->ext_cached || s->ext_saved_tail) {
                        bool saved = mzt_catalogue_saved_row(s, (size_t)j);
                        snprintf(row_name, sizeof(row_name), "%s, %s", name,
                                 saved ? "Saved, awaiting confirmation" : "Confirmed");
                        name = row_name;
                    }
                }
            }
            if (h->kind == MZT_EXT_HIT_CARD || h->kind == MZT_EXT_HIT_LIST_ROW) {
                if (s->conn == MZT_CONN_DEMO) name = mzt_demo_extension_title(u, j);
                role = "row";
                flags |= SELECTED(mzt_ext_sel_contains(u, j));
                if (pane_focus(u) && mzt_ext_sel_focus(u) == j) flags |= FOCUSED;
            } else if (h->kind == MZT_EXT_HIT_LIST_RATING) {
                role = "slider";
                actions = 0;
            }
        } else if (h->kind == MZT_EXT_HIT_PAGE_LOAD_MORE || h->kind == MZT_EXT_HIT_SEC_LOAD_MORE) {
            name = mzt_ext_page_label(s, h->kind == MZT_EXT_HIT_SEC_LOAD_MORE && (size_t)j < s->ext_section_count
                                          ? &s->ext_sections[j] : NULL);
        } else if (h->kind == MZT_EXT_HIT_COMP_ACTION && (size_t)j < s->ext_action_count) {
            name = s->ext_actions[j].label;
        } else if (h->kind == MZT_EXT_HIT_DETAIL_CREDIT) {
            role = "link";
            if (s->ext_has_detail_root) {
                if (j >= 0 && j < s->ext_detail_root.credit_count) {
                    const mzt_ext_credit *cr = &s->ext_detail_root.credits[j];
                    name = cr->name[0] ? cr->name : (cr->artist_key[0] ? cr->artist_key : "Artist");
                } else if (j == -1) {
                    name = s->ext_detail_root.artist_name[0]
                        ? s->ext_detail_root.artist_name
                        : (s->ext_detail_root.artist[0] ? s->ext_detail_root.artist : "Artist");
                }
            }
        } else if (h->kind == MZT_EXT_HIT_SEC_HDR) {
            if ((size_t)j < s->ext_section_count) name = s->ext_sections[j].title;
            else if (j >= 0 && j < u->ext_disc_shelf_count) name = u->ext_disc_shelves[j].title;
            flags |= EXPANDED(!mzt_ext_sec_is_collapsed(u, j));
        }
        const char *control = node(a, parent, h->rect, id, role, name, "", flags, actions);
        if ((h->kind == MZT_EXT_HIT_CARD || h->kind == MZT_EXT_HIT_LIST_ROW) && (size_t)j < s->ext_item_count) {
            char art[384];
            mzt_ext_format_art_key(s, &s->ext_items[j], art);
            describe_artwork(a, control, art);
        }
    }
    if (list && u->ext_skel_tail_box.width >= 1.0f && u->ext_skel_tail_box.height >= 1.0f) {
        node(a, list, u->ext_skel_tail_box, "extensions/list-loading", "status", "Loading tracks", "", ENABLED, 0);
    }
}

static bool files_playing(const mzt_ipc_state *s, const char *path) {
    return *s->current_path && !strcmp(s->current_path, path);
}

/* The explorer draws its panes itself and lists what can be clicked, so the
 * nodes follow that list. The details table is described by rows(). */
static void files_explorer(mzt_access *a, const char *parent) {
    mzt_ui *u = a->ui;
    const mzt_files_explorer *x = &u->files_x;
    const bool covers = u->layout.files_layout == MZT_FILES_LAYOUT_COVERS;
    const bool focused = pane_focus(u);
    const char *side = node(a, parent, box(a, ID_FILES_SIDE), "files/folders", "list",
                            covers ? "Folder tree" : "Places", "", ENABLED, SCROLL);
    const char *canvas = node(a, parent, box(a, ID_FILES_CANVAS), "files/canvas", "list",
                              covers ? "Folders and files" : "Columns", "", ENABLED, SCROLL);
    const char *preview = node(a, parent, box(a, ID_FILES_PREVIEW), "files/preview", "panel", "Preview", "", ENABLED, 0);
    static const char *const layouts[] = {"Places and details", "Columns", "Folder tree and covers"};
    for (int i = 0; i < x->hit_count; ++i) {
        const mzt_files_hit *h = &x->hits[i];
        const char *path = h->path ? h->path : "", *name = mzt_files_label(path);
        gishur_box b = {.x = h->x, .y = h->y, .width = h->w, .height = h->h};
        const char *aside = preview ? preview : canvas;
        switch (h->kind) {
        case MZT_FILES_HIT_BACK: button(a, parent, b, "files/back", "Back"); break;
        case MZT_FILES_HIT_FORWARD: button(a, parent, b, "files/forward", "Forward"); break;
        case MZT_FILES_HIT_UP: button(a, parent, b, "files/up", "Up one folder"); break;
        case MZT_FILES_HIT_PATH_EDIT:
            entry(a, parent, b, "files/path", "Folder path",
                  x->path_editing ? x->path_edit : mzt_files_label(u->files_current_path), x->path_editing, false);
            break;
        case MZT_FILES_HIT_FILTER:
            entry(a, parent, b, "files/filter", "Filter this folder", x->filter, x->filter_focused, false);
            break;
        case MZT_FILES_HIT_LAYOUT:
            node(a, parent, b, format(a, "files/layout[%d]", h->index), "button", layouts[h->index], "",
                 ENABLED | SELECTED(u->layout.files_layout == h->index), ACT);
            break;
        case MZT_FILES_HIT_CRUMB: button(a, parent, b, keyed(a, "files/crumb", path), name); break;
        case MZT_FILES_HIT_PLACE: button(a, side, b, keyed(a, "files/place", path), name); break;
        case MZT_FILES_HIT_UNPIN:
            button(a, side, b, keyed(a, "files/unpin", path), format(a, "Unpin %s", name));
            break;
        case MZT_FILES_HIT_TREE_OPEN:
            node(a, side, b, keyed(a, "files/tree", path), "row", name, "",
                 ENABLED | SELECTED(!strcmp(path, u->files_current_path)) |
                 EXPANDED(mzt_files_tree_is_expanded(u, path)), ACT);
            break;
        case MZT_FILES_HIT_TREE_TOGGLE:
            button(a, side, b, keyed(a, "files/toggle", path),
                   format(a, "%s %s", mzt_files_tree_is_expanded(u, path) ? "Collapse" : "Expand", name));
            break;
        case MZT_FILES_HIT_COLUMN_ROW: {
            bool last = h->dir && !strcmp(h->dir, u->files_current_path);
            node(a, canvas, b, keyed(a, h->is_dir ? "files/column-folder" : "files/column-file", path), "row", name,
                 files_playing(a->st, path) ? "Playing" : "",
                 ENABLED | SELECTED(last && mzt_sel_contains(u, h->index)) |
                 (focused && last && u->focused_row == h->index ? FOCUSED : 0), ACT);
            break;
        }
        case MZT_FILES_HIT_TILE: {
            int tracks = h->index < u->files_entry_count ? u->files_entries[h->index].track_count : -1;
            node(a, canvas, b, keyed(a, h->is_dir ? "files/tile" : "files/file", path), "row", name,
                 files_playing(a->st, path) ? "Playing" :
                 h->is_dir && tracks >= 0 ? format(a, tracks == 1 ? "%d track" : "%d tracks", tracks) : "",
                 ENABLED | SELECTED(mzt_sel_contains(u, h->index)) |
                 (focused && u->focused_row == h->index ? FOCUSED : 0), ACT);
            break;
        }
        case MZT_FILES_HIT_PLAY: button(a, aside, b, "files/play", h->is_dir ? "Play folder" : "Play"); break;
        case MZT_FILES_HIT_PLAY_NEXT: button(a, aside, b, "files/play-next", "Play next"); break;
        case MZT_FILES_HIT_QUEUE: button(a, aside, b, "files/queue", h->is_dir ? "Add folder to queue" : "Add to queue"); break;
        case MZT_FILES_HIT_NONE: case MZT_FILES_HIT_SCROLL: case MZT_FILES_HIT_SCROLLBAR: break;
        }
    }
}

static void workspace(mzt_access *a, const char *root) {
    mzt_ui *u = a->ui;
    const char *menu = node(a, root, box(a, ID_MENU_STRIP), "frame/menubar", "menu", "Main menu", "", ENABLED, 0);
    if (u->menu_compact_menu) button(a, menu, box(a, ID_MENU_ITEM_BASE), "frame/compact-menu", "Menu");
    else for (int i = 0; i < 10; ++i)
        node(a, menu, box(a, ID_MENU_ITEM_BASE + (uint64_t)i), format(a, "frame/menu[%d]", i),
             "menuitem", MZT_MENU_ITEMS[i], "", ENABLED, ACT);
    transport(a, root);
    const char *nav = node(a, root, box(a, ID_NAV_BAR), "frame/navigation", "panel", "Views", "", ENABLED, 0);
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        mzt_view v = u->layout.tab_order[i];
        if ((unsigned)v >= MZT_NAV_TAB_COUNT || !u->layout.tab_visible[v]) continue;
        gishur_box b = box(a, ID_NAV_TAB_BASE + (uint64_t)v);
        const char *label = mzt_view_label(v);
        if (v == MZT_VIEW_EXTENSIONS) {
            const mzt_ext_info *ext = mzt_pick_browsable_ext(a->st);
            label = ext && *ext->name ? ext->name : "Extensions";
        }
        node(a, nav, b, format(a, "frame/tab[%s]", mzt_view_name(v)),
             "tab", label, "", ENABLED | SELECTED(v == u->view), ACT);
        if (v == MZT_VIEW_EXTENSIONS && b.width > 20) {
            b.x += b.width - 20;
            b.width = 20;
            button(a, nav, b, "frame/extension-menu", "Extension destinations");
        }
    }
    button(a, nav, u->last_nav_ext_attn_box, "frame/attention", "Extension needs attention");
    const char *p = node(a, root, box(a, ID_BODY), format(a, "%s/view", a->tree.screen), "panel",
                         mzt_view_label(u->view), "", ENABLED, 0);
    if (u->psb_open && box(a, ID_PANEL_SEARCH_BAR).width > 0) {
        static const char *const labels[] = {"Find", "Search artists", "Search albums", "Search tracks",
                                             "Search queue", "Search queue", "Search playlists", "Search files"};
        editor(a, p, u->last_psb_text_box, "frame/find", labels[u->psb_target], &u->psb_input, false);
        button(a, p, u->last_psb_prev_box, "frame/find-previous", "Previous match");
        button(a, p, u->last_psb_next_box, "frame/find-next", "Next match");
        button(a, p, u->last_psb_close_box, "frame/find-close", "Close search");
    }
    switch (u->view) {
    case MZT_VIEW_LIBRARY: library(a, p); break;
    case MZT_VIEW_PLAYLISTS: playlists(a, p); break;
    case MZT_VIEW_SEARCH:
        editor(a, p, box(a, ID_SEARCH_BOX), "search/query", "Search", &u->search_input, false);
        button(a, p, box(a, ID_SEARCH_CLEAR), "search/clear", "Clear search");
        break;
    case MZT_VIEW_QUEUE:
        button(a, p, box(a, ID_BTN_QUEUE_DIFF), "queue/diff", "Review diff");
        node(a, p, box(a, ID_CHK_LIVE_MIRROR), "queue/mirror", "checkbox", "Live Mirror", "",
             ENABLED | CHECKED(u->queue_live_mirror), ACT);
        button(a, p, u->last_tuner_close_box, "queue/close-radio", "Close radio");
        for (int i = 0; i < u->tuner_chip_box_count && (size_t)i < a->st->radio_tuner_chip_count; ++i) {
            const mzt_radio_tuner_chip *chip = &a->st->radio_tuner_chips[i];
            node(a, p, u->tuner_chip_boxes[i], keyed(a, "queue/tune", chip->id), "button", chip->label,
                 "", ENABLED | SELECTED(chip->active), ACT);
        }
        break;
    case MZT_VIEW_FILES:
        files_explorer(a, p);
        button(a, p, u->last_files_hint_close_box, "files/close-hint", "Close hint");
        break;
    case MZT_VIEW_HISTORY: history(a, p); break;
    case MZT_VIEW_EXTENSIONS: extensions(a, p); break;
    case MZT_VIEW_DIAGNOSTICS: button(a, p, box(a, ID_BTN_ACTION_AUX), "diagnostics/refresh", "Refresh"); break;
    }
    if (u->view <= MZT_VIEW_FILES) {
        for (int i = 0; i < u->active_col_count; ++i)
            button(a, p, box(a, ID_TH_BASE + (uint64_t)i), format(a, "%s/column[%d]", a->tree.screen, u->active_cols[i].col_kind),
                   u->active_cols[i].label);
        rows(a, p, false);
        if (u->view == MZT_VIEW_QUEUE) {
            char q_more_lbl[128];
            node(a, p, u->last_queue_load_more_box, "queue/load-more", "button",
                 mzt_queue_more_label_buf(u, a->st, q_more_lbl, sizeof(q_more_lbl)),
                 "", mzt_queue_busy(a->st) ? 0U : ENABLED, ACT);
            if (u->last_queue_autoplay_reason_box.width > 0.0f && a->st && a->st->queue_autoplay_reason[0] != '\0')
                node(a, p, u->last_queue_autoplay_reason_box, "queue/autoplay-reason", "text",
                     a->st->queue_autoplay_reason, "", ENABLED, 0);
            if (u->last_queue_autoplay_action_box.width > 0.0f)
                node(a, p, u->last_queue_autoplay_action_box, "queue/autoplay-action", "button",
                     mzt_queue_autoplay_is_pinned(a->st) ? "Use Automatic" : "Autoplay source...", "", ENABLED, ACT);
        }
        if (u->view == MZT_VIEW_LIBRARY) button(a, p, u->last_track_corner_box, "library/columns", "Track columns");
    }
    if (mzt_right_sidebar_active(&u->layout, u->view)) {
        rows(a, p, true);
        char rs_more_lbl[128];
        node(a, p, u->last_rs_load_more_box, "frame/load-queue", "button",
             mzt_queue_more_label_buf(u, a->st, rs_more_lbl, sizeof(rs_more_lbl)),
             "", mzt_queue_busy(a->st) ? 0U : ENABLED, ACT);
        if (u->last_rs_autoplay_reason_box.width > 0.0f && a->st && a->st->queue_autoplay_reason[0] != '\0')
            node(a, p, u->last_rs_autoplay_reason_box, "frame/autoplay-reason", "text",
                 a->st->queue_autoplay_reason, "", ENABLED, 0);
        if (u->last_rs_autoplay_action_box.width > 0.0f)
            node(a, p, u->last_rs_autoplay_action_box, "frame/autoplay-action", "button",
                 mzt_queue_autoplay_is_pinned(a->st) ? "Use Automatic" : "Autoplay source...", "", ENABLED, ACT);
        static const char *const info[] = {"Track", "Artist", "Album", "Genre", "Year", "Source"};
        for (int i = 0; i < 6; ++i) if (u->rs_info_link_valid[i])
            node(a, p, u->rs_info_link_boxes[i], format(a, "frame/info[%d]", i), "link", info[i], "", ENABLED, ACT);
    }
    for (int i = 0; i < MZT_READ_SCOPE_COUNT; ++i) {
        button(a, root, u->read_retry_boxes[i], format(a, "frame/retry[%d]", i), "Retry");
        button(a, root, u->read_dismiss_boxes[i], format(a, "frame/dismiss[%d]", i), "Dismiss");
    }
    button(a, root, u->dsd_accept_box, "frame/accept", "Accept");
    button(a, root, u->dsd_decline_box, "frame/decline", "Decline");
    button(a, root, u->report_warning_box, "frame/manage-reports", "Manage undelivered reports");
}

static gishur_box settings_bounds(mzt_ui *u, gishur_box body) {
    if (mzt_settings_hosted(u) && u->hub.rail.width > 0) {
        body.x = u->hub.rail.x;
        body.width += u->hub.rail.width;
    }
    return body;
}

static void categories(mzt_access *a, const char *parent) {
    const mzt_settings_hub *h = &a->ui->hub;
    if (!mzt_settings_hosted(a->ui)) return;
    for (int i = 0; i < h->count; ++i) {
        const mzt_settings_hit *item = &h->hits[i];
        if (item->action == MZT_SETTINGS_FIND) {
            entry(a, parent, item->box, "settings/find", item->label, h->query, h->searching, false);
            continue;
        }
        bool category = item->action < MZT_SETTINGS_PAGES;
        const char *id = format(a, category ? "settings/category[%d]" : "settings/action[%d]", item->action);
        const char *role = item->tab ? "tab" : item->toggle ? "checkbox" : "button";
        uint32_t state = item->toggle ? CHECKED(item->selected) : SELECTED(item->selected);
        node(a, parent, item->box, id, role, item->label, "",
             ENABLED | state | (h->keyboard == item->action ? FOCUSED : 0), ACT);
    }
}

static void settings(mzt_access *a, const char *root) {
    mzt_ui *u = a->ui;
    const char *p = node(a, root, settings_bounds(u, u->hub.body), "settings/sheet", "dialog", "Settings", "",
                         ENABLED | MODAL, 0);
    categories(a, p);
}

static void manager(mzt_access *a, const char *root, bool menu) {
    mzt_ui *u = a->ui;
    const mzt_ipc_state *s = a->st;
    gishur_box card = menu ? (u->ext_mgr_prefs_choice_open >= 0 ? u->ext_mgr_prefs_choice_rect
                              : (u->ext_mgr_storage_open ? u->ext_mgr_storage_rect : u->ext_mgr_manage_rect))
                           : box(a, ID_SH_CARD);
    const char *p = node(a, root, card, menu ? "extensions-manager/menu" : "extensions-manager/sheet",
                         menu ? "menu" : "dialog", "Extensions", "", ENABLED | MODAL, 0);
    const char *list = NULL, *details = NULL;
    if (!menu) {
        button(a, p, box(a, ID_SH_CLOSE), "extensions-manager/close", "Close");
        button(a, p, box(a, ID_SH_EXT_INSTALL_BROWSE), "extensions-manager/browse", "Browse");
        button(a, p, box(a, ID_SH_EXT_INSTALL_FOLDER), "extensions-manager/folder", "Folder");
        button(a, p, box(a, ID_SH_EXT_INSTALL_BTN), "extensions-manager/install", "Install");
        button(a, p, box(a, ID_SH_EXT_INSTALL_CANCEL), "extensions-manager/cancel", "Cancel");
        editor(a, p, box(a, ID_SH_EXT_INSTALL_BOX), "extensions-manager/source", "Installation source", &u->ext_install_input, true);
        node(a, p, box(a, ID_SH_EXT_ONLINE_CHK), "extensions-manager/online", "checkbox", "Check GitHub Releases for extension updates",
             "", ENABLED | CHECKED(s->ext_online_checks), ACT);
        const char *storage_label = mzt_vault_labels[mzt_vault_choice(s->ext_vault.backend)];
        node(a, p, box(a, ID_SH_VAULT_COMBO), "extensions-manager/storage", "combobox", "Credential storage",
             storage_label, ENABLED, ACT);
        node(a, p, box(a, ID_SH_VAULT_TOGGLE), "extensions-manager/vault-toggle", "button", "Vault", "",
             ENABLED | EXPANDED(u->ext_mgr_vault_expanded), ACT);
        button(a, p, box(a, ID_SH_VAULT_CREATE), "extensions-manager/create", "Create vault");
        button(a, p, box(a, ID_SH_VAULT_UNLOCK), "extensions-manager/unlock", "Unlock vault");
        button(a, p, box(a, ID_SH_VAULT_LOCK), "extensions-manager/lock", "Lock vault");
        entry(a, p, box(a, ID_SH_PW_FIELD), "extensions-manager/password", "Vault passphrase", "", u->auth_password.focused, true);
        node(a, p, box(a, ID_SH_REVEAL_ROW), "extensions-manager/reveal", "checkbox", "Reveal secret", "",
             PRIVATE | ENABLED | CHECKED(u->auth_reveal_toggle.checked) | (u->auth_reveal_toggle.focused ? FOCUSED : 0), 0);
        node(a, p, box(a, ID_SH_BTN_SUBMIT), "extensions-manager/submit", "button", "Submit", "", ENABLED | PRIVATE, 0);
        if (*u->ext_disable_target) {
            node(a, p, u->ext_disable_confirm_box, "extensions-manager/disable", "button", "Disable", "",
                 mzt_ext_storage_waiting(s) ? 0 : ENABLED, ACT);
            button(a, p, u->ext_disable_cancel_box, "extensions-manager/keep", "Cancel");
        }
        list = node(a, p, box(a, ID_SH_EXT_LIST_VP), "extensions-manager/list", "list", "Installed extensions", "", ENABLED, SCROLL);
        details = node(a, p, box(a, ID_SH_EXT_DETAIL_VP), "extensions-manager/details", "panel", "Details", "", ENABLED, SCROLL);
    }
    static const char *const names[] = {
        "", "Extension", "Enabled", "Automatic updates", "Update", "Sign in", "Connect", "Open", "Remove account",
        "Show retired accounts", "Sign-in choice", "Copy code", "Open in browser", "Submit", "Cancel", "Sign-in input",
        "Manage", "Manage extension", "Storage", "Install",
        "Retry on the same destination", "Hide warning and retain reports", "Review discard",
        "Cancel", "Discard reports and keep listening history",
        "Preferences", "Back", "Reset to defaults",
        "Preference toggle", "Preference choice", "Preference option",
        "Decrease", "Increase", "Preference value"
    };
    static_assert(COUNT(names) == (size_t)MZT_MGR_HIT_PREF_TEXT + 1U, "ext manager hit names");
    static const char *const manage[] = {
        "Sign in", "Accounts and retired", "Enable", "Check for updates", "Install from path or URL",
        "Grant capabilities", "Run action", "Copy credentials", "Preferences"
    };
    for (int i = 0; i < u->ext_mgr_hit_count; ++i) {
        const mzt_ext_mgr_hit *h = &u->ext_mgr_hits[i];
        if (menu != (h->kind == MZT_MGR_HIT_MANAGE_ITEM || h->kind == MZT_MGR_HIT_STORAGE_ITEM ||
                     h->kind == MZT_MGR_HIT_PREF_CHOICE_ITEM)) continue;
        int k = h->aux_index, j = h->ext_index;
        const mzt_ext_info *e = (size_t)j < s->extension_count ? &s->extensions[j] : NULL;
        const char *name = (size_t)h->kind < COUNT(names) ? names[h->kind] : "Control";
        const char *role = menu ? "menuitem" : "button";
        const char *value = "";
        const char *id = format(a, "extensions-manager/control[%d,%d,%d]", h->kind, j, k);
        uint32_t flags = ENABLED;
        if (h->kind >= MZT_MGR_HIT_REPORT_RETRY && h->kind <= MZT_MGR_HIT_REPORT_CONFIRM) {
            if (!e || (size_t)k >= e->report_count || strcmp(h->report_target, e->reports[k].target)) continue;
            const mzt_report_group *group = &e->reports[k];
            if (u->report_focus_kind == h->kind && !strcmp(u->report_focus, group->target)) flags |= FOCUSED;
            name = format(a, "%s, %lld report%s, %s%s%.8s", name, (long long)group->count,
                          group->count == 1 ? "" : "s", group->reason,
                          group->connection[0] ? ", connection " : "", group->connection);
            id = format(a, "extensions-manager/reports[%d,%s]", h->kind, group->target);
            node(a, details, intersect(h->rect, card), id, role, name, "", flags, ACT);
            continue;
        }
        if (h->kind == MZT_MGR_HIT_PREF_TEXT) {
            const mzt_ext_setting_field *pf = (s->ext_settings.loaded && k >= 0 && k < s->ext_settings.field_count)
                ? &s->ext_settings.fields[k] : NULL;
            const char *plbl = pf ? pf->label : name;
            if (u->ext_mgr_prefs_focus_field == k && u->ext_prefs_input.focused) {
                editor(a, details, intersect(h->rect, card), id, plbl, &u->ext_prefs_input, false);
            } else {
                const char *pval = (k >= 0 && k < u->ext_mgr_prefs_field_count) ? u->ext_mgr_prefs_draft[k].text : "";
                entry(a, details, intersect(h->rect, card), id, plbl, pval, false, false);
            }
            continue;
        }
        if (h->kind == MZT_MGR_HIT_PREF_BOOL || h->kind == MZT_MGR_HIT_PREF_CHOICE ||
            h->kind == MZT_MGR_HIT_PREF_INT_DEC || h->kind == MZT_MGR_HIT_PREF_INT_INC) {
            const mzt_ext_setting_field *pf = (s->ext_settings.loaded && k >= 0 && k < s->ext_settings.field_count)
                ? &s->ext_settings.fields[k] : NULL;
            if (pf != NULL) {
                if (h->kind == MZT_MGR_HIT_PREF_BOOL) {
                    name = pf->label;
                    role = "checkbox";
                    flags |= CHECKED(k < u->ext_mgr_prefs_field_count && u->ext_mgr_prefs_draft[k].b);
                } else if (h->kind == MZT_MGR_HIT_PREF_CHOICE) {
                    name = pf->label;
                    role = "combobox";
                    int ci = (k < u->ext_mgr_prefs_field_count) ? u->ext_mgr_prefs_draft[k].choice_idx : 0;
                    if (ci >= 0 && ci < pf->option_count) value = pf->options[ci].label;
                } else if (h->kind == MZT_MGR_HIT_PREF_INT_DEC) {
                    name = format(a, "Decrease %s", pf->label);
                } else {
                    name = format(a, "Increase %s", pf->label);
                }
            }
            node(a, details, intersect(h->rect, card), id, role, name, value, flags, ACT);
            continue;
        }
        if (h->kind == MZT_MGR_HIT_PREF_CHOICE_ITEM) {
            const mzt_ext_setting_field *pf = (s->ext_settings.loaded && j >= 0 && j < s->ext_settings.field_count)
                ? &s->ext_settings.fields[j] : NULL;
            if (pf != NULL && pf->type == MZT_EXT_SETTING_CHOICE && k >= 0 && k < pf->option_count) {
                name = pf->options[k].label;
                flags |= SELECTED(j < u->ext_mgr_prefs_field_count && u->ext_mgr_prefs_draft[j].choice_idx == k);
            }
            node(a, p, intersect(h->rect, card), id, "menuitem", name, "", flags, ACT);
            continue;
        }
        if (h->kind == MZT_MGR_HIT_SIGNIN_INPUT) {
            editor(a, p, intersect(h->rect, card), id, name, &u->ext_signin_text_input, true);
            continue;
        }
        if (h->kind == MZT_MGR_HIT_EXT_ROW && e) {
            name = e->name;
            id = keyed(a, "extensions-manager/extension", e->id);
            role = "row";
            flags |= SELECTED(j == u->ext_mgr_selected);
        }
        if (h->kind == MZT_MGR_HIT_EXT_AUTO_UPD && e) {
            role = "checkbox";
            flags |= CHECKED(e->auto_update);
        }
        if (h->kind == MZT_MGR_HIT_MANAGE_ITEM) {
            name = (size_t)k < COUNT(manage) ? manage[k] : "Remove account";
            if (k == 2 && e) name = mzt_ext_toggle_label(s, e->enabled);
            if (k >= 7 && k != 8) flags |= PRIVATE;
        }
        if ((h->kind == MZT_MGR_HIT_EXT_TOGGLE || (h->kind == MZT_MGR_HIT_MANAGE_ITEM && k == 2)) &&
            mzt_ext_storage_waiting(s)) flags &= ~ENABLED;
        if (h->kind == MZT_MGR_HIT_STORAGE_ITEM && (size_t)k < COUNT(mzt_vault_labels)) {
            name = mzt_vault_labels[k];
            flags |= SELECTED(k == mzt_vault_choice(s->ext_vault.backend));
        }
        if (h->kind == MZT_MGR_HIT_SIGNIN_COPY || h->kind == MZT_MGR_HIT_SIGNIN_SUBMIT ||
            h->kind == MZT_MGR_HIT_CONN_REMOVE || h->kind == MZT_MGR_HIT_SIGNIN_CHOICE) flags |= PRIVATE;
        const char *parent = h->kind == MZT_MGR_HIT_EXT_ROW ? list :
            ((h->kind >= MZT_MGR_HIT_EXT_TOGGLE && h->kind <= MZT_MGR_HIT_TOGGLE_RETIRED) ||
             h->kind == MZT_MGR_HIT_MANAGE_BTN ||
             (h->kind >= MZT_MGR_HIT_EXT_PREFS_OPEN && h->kind <= MZT_MGR_HIT_PREF_RESET)) ? details : p;
        node(a, parent, intersect(h->rect, card), id, role, name, value, flags, ACT);
    }
}

static gishur_box line(gishur_box vp, float y, float height) {
    return intersect((gishur_box){.x=vp.x + 4, .y=y, .width=vp.width - 8, .height=height}, vp);
}

static void dialog(mzt_access *a, const char *root) {
    const mzt_dialog_state *d = &a->ui->dlg;
    bool sensitive = d->active == MZT_DLG_SCROBBLE_CREDS || d->active == MZT_DLG_EXTENSION_WORKFLOW ||
                     d->active == MZT_DLG_MPD_CONFIG || d->active == MZT_DLG_REMOTE_PUSH || d->editor_remote;
    if (d->combo.open) {
        const mzt_dlg_combo_popup *c = &d->combo;
        const char *p = node(a, root, c->rect, format(a, "dialog/options[%d,%d]", d->active, c->combo_id),
                             "menu", "Options", "", ENABLED | MODAL, SCROLL);
        for (int i = 0; i < c->count; ++i) {
            float y = c->rect.y + 4 + (float)i * 26 - (float)c->scroll_y;
            node(a, p, line(c->rect, y, 26), format(a, "dialog/option[%d,%d,%d]", d->active, c->combo_id, c->values[i]),
                 "menuitem", sensitive ? "Option" : c->labels[i], "", ENABLED | (sensitive ? PRIVATE : 0) |
                 SELECTED(i == c->selected_idx) |
                 (i == c->hover_idx ? FOCUSED : 0), ACT);
        }
        return;
    }
    const char *dlg_title = mzt_dialog_title(d->editor_remote ? MZT_DLG_REMOTE_PUSH : d->active);
    if (d->active == MZT_DLG_CONFIRM_ACTION && d->confirm_action == MZT_CONFIRM_DELETE_PLAYLIST) {
        dlg_title = "Delete playlist?";
    } else if (d->active == MZT_DLG_CONFIRM_ACTION && d->confirm_action == MZT_CONFIRM_DELETE_SELECTION) {
        dlg_title = "Delete selected playlists?";
    }
    const char *p = node(a, root, a->ui->hub.page == MZT_SETTINGS_SCROBBLING ? d->card_rect : settings_bounds(a->ui, d->card_rect), format(a, "dialog/window[%d]", d->active),
                         "dialog", dlg_title, "", ENABLED | MODAL, SCROLL);
    if (a->ui->hub.page != MZT_SETTINGS_SCROBBLING) categories(a, p);
    static const char *const roles[] = {"", "button", "button", "checkbox", "row", "entry", "entry", "slider", "tab", "combobox", "label"};
    for (int i = 0; i < d->hit_count; ++i) {
        const mzt_dlg_hit *h = &d->hits[i];
        int j = h->index;
        gishur_box b = intersect(h->rect, d->card_rect);
        if (h->control == MZT_DHIT_PW_INPUT || h->control == MZT_DHIT_TEXT_INPUT) {
            bool pw = h->control == MZT_DHIT_PW_INPUT;
            bool secret = pw || sensitive || h->multiline || d->active == MZT_DLG_PLAYLIST_IMPORT ||
                          (d->active == MZT_DLG_PLAYLIST_ACTION && d->pl_action == MZT_PLAYLIST_DIALOG_EXPORT_HISTORY && j == 1);
            const char *id = format(a, "dialog/%s[%d,%d]", pw ? "password" : "entry", d->active, j);
            const char *name = *h->label ? h->label : "Text field";
            bool focus = pw ? h->active : d->inputs[j].focused;
            entry(a, p, b, id, name, secret ? "" : p6_text_input_text(&d->inputs[j]), focus, secret);
            continue;
        }
        const char *role = roles[h->control], *name = h->label;
        uint32_t flags = h->kind == MZT_DHIT_NONE ? 0 : ENABLED;
        if (d->editor && d->editor_focus == i) flags |= FOCUSED;
        if (h->control == MZT_DHIT_TOGGLE) flags |= CHECKED(h->active);
        if (h->control == MZT_DHIT_ROW || h->control == MZT_DHIT_TAB ||
            (h->control == MZT_DHIT_BTN && h->active)) flags |= SELECTED(h->active);
        if (h->control == MZT_DHIT_CLOSE && !*name) name = "Close";
        if (sensitive && h->control == MZT_DHIT_COMBO) name = "Options";
        if (sensitive && h->control != MZT_DHIT_CLOSE) flags |= PRIVATE;
        const char *id = h->control == MZT_DHIT_ROW && *name && !sensitive
            ? keyed(a, format(a, "dialog/row-%d-%d", d->active, h->action_id), name)
            : format(a, "dialog/%s[%d,%d,%d,%d]", role, d->active, h->action_id, j, h->aux);
        node(a, p, b, id, role, *name ? name : mzt_dialog_title(d->active), "", flags,
             h->control == MZT_DHIT_STARS ? 0 : ACT);
    }
}

static void customize(mzt_access *a, const char *p, mzt_modal_kind k, gishur_box card) {
    mzt_ui *u = a->ui;
    const mzt_ext_info *ext = mzt_pick_browsable_ext(a->st);
    const char *eid = ext && *ext->id ? ext->id : "demo";
    const char *dest = *u->ext_active_dest ? u->ext_active_dest : "home";
    gishur_box vp = popup(u->popup_modal_scroll_rect);
    const char *list = node(a, p, vp, "modal/options", "list", "Options", "", ENABLED, SCROLL);
    int order[64];
    int count = k == MZT_MODAL_CUSTOMIZE_TABS ? MZT_NAV_TAB_COUNT :
                k == MZT_MODAL_SKIN_PICKER ? u->visible_skin_count :
                k == MZT_MODAL_EXT_CUSTOMIZE_SHELVES ? u->ext_disc_shelf_count :
                mzt_ext_build_ordered_dests(u, ext, order, 64, true);
    bool visible[64];
    int checked = 0;
    if (k == MZT_MODAL_CUSTOMIZE_TABS || k == MZT_MODAL_EXT_CUSTOMIZE_TABS) {
        static const char *const ids[] = {"home", "mixes", "explore", "library", "playlists", "liked", "history"};
        for (int i = 0; i < count; ++i) {
            if (k == MZT_MODAL_CUSTOMIZE_TABS) visible[i] = u->layout.tab_visible[u->layout.tab_order[i]];
            else {
                int j = order[i];
                const char *key = ext && j < ext->destination_count ? ext->destinations[j].id : ids[j % 7];
                visible[i] = !mzt_ext_dest_is_hidden(u, eid, key);
            }
            if (visible[i]) ++checked;
        }
    }
    float y = vp.y - (float)u->popup_scroll[MZT_POPUP_SCROLL_MODAL_LIST].y;
    for (int i = 0; i < count && y < vp.y + vp.height; ++i, y += 34) {
        if (y + 32 <= vp.y) continue;
        if (k == MZT_MODAL_SKIN_PICKER) {
            const char *skin = u->visible_skins[i];
            const char *active = *u->layout.skin_name ? u->layout.skin_name : "classic";
            node(a, list, line(vp, y, 30), keyed(a, "modal/skin", skin), "row", skin, "",
                 ENABLED | SELECTED(!strcasecmp(skin, active)), ACT);
        } else if (k == MZT_MODAL_EXT_CUSTOMIZE_SHELVES) {
            const mzt_ext_discovered_shelf *shelf = &u->ext_disc_shelves[i];
            bool on = !mzt_ext_shelf_is_hidden(u, eid, dest, shelf->key);
            node(a, list, line(vp, y + 4, 24), keyed(a, "modal/shelf", shelf->key), "checkbox",
                 shelf->title, "", ENABLED | CHECKED(on), ACT);
        } else {
            bool nav = k == MZT_MODAL_CUSTOMIZE_TABS;
            int j = nav ? (int)u->layout.tab_order[i] : order[i];
            const char *name = nav ? mzt_view_label((mzt_view)j) : destination(a, j);
            gishur_box b = line(vp, y + 4, 24);
            b.x = vp.x + 8;
            b.width = nav ? 200 : 220;
            node(a, list, b, format(a, "modal/tab[%d,%d]", k, j), "checkbox", name, "",
                 CHECKED(visible[i]) | (!visible[i] || checked > 1 ? ENABLED : 0), ACT);
            b.x = vp.x + vp.width - 72;
            b.width = 32;
            node(a, list, b, format(a, "modal/up[%d,%d]", k, j), "button", "Move up", name, i ? ENABLED : 0, ACT);
            b.x += 36;
            node(a, list, b, format(a, "modal/down[%d,%d]", k, j), "button", "Move down", name, i+1 < count ? ENABLED : 0, ACT);
        }
    }
    if (k == MZT_MODAL_EXT_CUSTOMIZE_TABS || k == MZT_MODAL_EXT_CUSTOMIZE_SHELVES) {
        gishur_box reset = {.x=card.x + 16, .y=card.y + card.height - 40, .width=92, .height=26};
        button(a, p, reset, "modal/restore", k == MZT_MODAL_EXT_CUSTOMIZE_TABS ? "Reset" : "Show all");
    }
}

static void modal(mzt_access *a, const char *root) {
    mzt_ui *u = a->ui;
    mzt_modal_kind k = u->active_modal ? u->active_modal : MZT_MODAL_QUEUE_DIFF;
    static const char *const titles[] = {"", "Customize navigation tabs", "Album art resolution", "About Muzaiten",
        "Add to playlist", "Review queue changes", "Listening statistics", "Text prompt", "Customize extension tabs",
        "Customize page shelves", "Scrobbling", "Forget listening behavior", "Select skin"};
    bool secret = k == MZT_MODAL_TEXT_PROMPT && u->prompt_action == MZT_PROMPT_EXTENSION_ACTION;
    gishur_box card = popup(u->popup_modal_rect);
    const char *title = k == MZT_MODAL_TEXT_PROMPT && !secret ? u->prompt_title : titles[k];
    const char *p = node(a, root, settings_bounds(u, card), format(a, "modal/window[%d]", k), "dialog", title, "", ENABLED | MODAL, 0);
    if (u->popup_modal_scroll_rect.visible) customize(a, p, k, card);
    if (k == MZT_MODAL_SCROBBLING) { categories(a, p); history(a, p); }
    if (k == MZT_MODAL_ART_RES) {
        gishur_box b = {.x=card.x + 18, .y=card.y + 84, .width=54, .height=26};
        button(a, p, b, "modal/decrease", "Decrease by 64 px");
        b.x += 60;
        button(a, p, b, "modal/increase", "Increase by 64 px");
        b.width = 52;
        for (int i = 0; i < 4; ++i) {
            int size = 256 << i;
            b.x = card.x + 146 + (float)i * 58;
            node(a, p, b, format(a, "modal/resolution[%d]", size), "button", format(a, "%d px", size),
                 "", ENABLED | SELECTED(size == u->layout.album_art_resolution), ACT);
        }
    }
    if (k == MZT_MODAL_TEXT_PROMPT) {
        if (u->popup_prompt_close_x_rect.visible) {
            button(a, p, popup(u->popup_prompt_close_x_rect), "modal/dismiss", "Close");
        }
        editor(a, p, popup(u->popup_prompt_input_rect), "modal/prompt", secret ? "Extension input" : u->prompt_label,
               &u->modal_text_input, secret);
        if (u->popup_prompt_back_rect.visible) {
            button(a, p, popup(u->popup_prompt_back_rect), "modal/back", "Existing playlists");
        }
        bool ok_enabled = !mzt_prompt_is_playlist_action(u->prompt_action) || mzt_prompt_has_trimmed_text(u);
        node(a, p, popup(u->popup_prompt_ok_rect), "modal/accept", "button",
             !secret && *u->prompt_ok_label ? u->prompt_ok_label : "OK", "",
             (ok_enabled ? ENABLED : 0) | (secret ? PRIVATE : 0), ok_enabled ? ACT : 0);
    } else if (k == MZT_MODAL_CONFIRM_FORGET) {
        node(a, p, popup(u->forget_imported_rect), "modal/imported", "checkbox", "Include imported listens", "",
             ENABLED | CHECKED(u->forget_include_imported), ACT);
        button(a, p, popup(u->popup_confirm_ok_rect), "modal/forget", "Forget");
    } else if (k == MZT_MODAL_QUEUE_DIFF) {
        node(a, p, popup(u->popup_diff_include_rect), "modal/ephemeral", "checkbox", "Include ephemeral tracks", "",
             ENABLED | CHECKED(u->diff_include_ephemeral), ACT);
        gishur_box vp = popup(u->popup_diff_list_rect);
        const char *list = node(a, p, vp, "modal/diff", "list", "Queue changes", "", ENABLED, SCROLL);
        for (size_t i = (size_t)(u->diff_modal_scroll_y / 26); !a->st->diff_loading && i < a->st->diff_entry_count; ++i) {
            const mzt_diff_entry *e = &a->st->diff_entries[i];
            float top = vp.y + (float)i * 26 - (float)u->diff_modal_scroll_y + 1;
            if (top > vp.y + vp.height) break;
            node(a, list, line(vp, top, 24), format(a, "modal/change[%d,%d,%d]", e->hunk_id, e->old_index, e->new_index),
                 "row", e->title, e->kind, e->selectable ? ENABLED | CHECKED(e->selected) : 0, ACT);
        }
        bool selected = a->st->diff_selected_count != 0;
        button(a, p, popup(u->popup_diff_btn_update_rect), "modal/update", selected ? "Apply selected changes" : "Update playlist from queue");
        button(a, p, popup(u->popup_diff_btn_reset_rect), "modal/reset", selected ? "Revert selected changes" : "Reset queue to playlist");
        button(a, p, popup(u->popup_diff_fork_rect), "modal/fork", "Fork queue");
        button(a, p, popup(u->popup_diff_remote_rect), "modal/push", "Review upstream");
    } else if (k == MZT_MODAL_ADD_TO_PLAYLIST) {
        if (u->popup_add_pl_close_x_rect.visible) {
            button(a, p, popup(u->popup_add_pl_close_x_rect), "modal/dismiss", "Close");
        }
        gishur_box sbox = popup(u->popup_add_pl_search_rect);
        if (u->popup_add_pl_search_clear_rect.visible && sbox.width > 30.0f) {
            sbox.width -= 26.0f;
        }
        editor(a, p, sbox, "modal/playlist-search", "Find a playlist", &u->add_pl_search_input, false);
        if (u->popup_add_pl_search_clear_rect.visible) {
            button(a, p, popup(u->popup_add_pl_search_clear_rect), "modal/playlist-search-clear", "Clear playlist search");
        }
        gishur_box vp = popup(u->popup_add_pl_list_rect);
        const char *list = node(a, p, vp, "modal/playlists", "list", "Playlists", "", ENABLED, SCROLL);
        bool live = false;
        int vis_count = mzt_add_pl_visible_count(u, a->st, &live);
        int sel_idx = mzt_add_pl_resolve_selected(u, a->st);
        float pitch = (float)MZT_ADD_PL_ROW_PITCH;
        int first = (int)(u->add_pl_scroll_y / (double)pitch);
        if (first < 0) first = 0;
        for (int vi = first; vi < vis_count; ++vi) {
            float y = vp.y + (float)vi * pitch - (float)u->add_pl_scroll_y + 1.0f;
            if (y >= vp.y + vp.height) break;
            int idx = mzt_add_pl_visible_at(u, a->st, vi);
            if (idx < 0) continue;
            const char *pname = mzt_add_pl_item_name(a->st, live, idx);
            if (pname == NULL || pname[0] == '\0') pname = "Untitled playlist";
            int cnt = mzt_add_pl_item_track_count(a->st, live, idx);
            const char *obs_id = NULL;
            char origin[128] = "";
            bool is_obs = live && mzt_add_pl_is_observed(u, a->st, idx, &obs_id, origin, sizeof(origin));
            const char *rid = is_obs
                ? format(a, "modal/observed[%s]", obs_id)
                : (live && (size_t)idx < a->st->playlist_count && a->st->playlists[idx].core_id[0])
                ? format(a, "modal/playlist[%s]", a->st->playlists[idx].core_id)
                : format(a, "modal/playlist[%" PRId64 "]",
                         (live && (size_t)idx < a->st->playlist_count && a->st->playlists[idx].id > 0)
                             ? a->st->playlists[idx].id : (int64_t)idx);
            const char *desc = is_obs && origin[0] != '\0'
                ? format(a, "%d %s, %s", cnt, cnt == 1 ? "song" : "songs", origin)
                : format(a, "%d %s", cnt, cnt == 1 ? "song" : "songs");
            node(a, list, line(vp, y, pitch - 2.0f), rid, "button", pname, desc,
                 ENABLED | SELECTED(idx == sel_idx), ACT);
        }
        if (u->popup_add_pl_new_rect.visible) {
            button(a, p, popup(u->popup_add_pl_new_rect), "modal/new", "New playlist");
        }
        bool can_add = sel_idx >= 0 && (u->album_add.count == 0U || live);
        node(a, p, popup(u->popup_add_pl_confirm_rect), "modal/add", "button", "Add", "",
             can_add ? ENABLED : 0, can_add ? ACT : 0);
    }
    button(a, p, popup(u->popup_modal_close_rect), "modal/close",
           k == MZT_MODAL_TEXT_PROMPT || k == MZT_MODAL_CONFIRM_FORGET || k == MZT_MODAL_ADD_TO_PLAYLIST
               ? "Cancel" : "Close");
}

static void menus(mzt_access *a, const char *root, uint64_t owner) {
    mzt_ui *u = a->ui;
    const mzt_ipc_state *s = a->st;
    mzt_popup_scroll_id scroll;
    const char *name;
    switch (owner) {
    case MZT_OVERLAY_MENU:
        if ((unsigned)u->open_menu_idx >= COUNT(MZT_MENU_ITEMS)) { a->failed = true; return; }
        scroll = MZT_POPUP_SCROLL_MENU;
        name = MZT_MENU_ITEMS[u->open_menu_idx];
        break;
    case MZT_OVERLAY_CONTEXT: scroll = MZT_POPUP_SCROLL_CONTEXT; name = "Context menu"; break;
    case MZT_OVERLAY_COMPACT_MENU: scroll = MZT_POPUP_SCROLL_COMPACT_MENU; name = "Main menu"; break;
    case MZT_OVERLAY_EXTENSIONS: scroll = MZT_POPUP_SCROLL_EXTENSIONS; name = "Extensions"; break;
    case MZT_OVERLAY_EXT_ACCOUNT: scroll = MZT_POPUP_SCROLL_EXT_ACCOUNT; name = "Accounts"; break;
    case MZT_OVERLAY_EXT_DEST: scroll = MZT_POPUP_SCROLL_EXT_DEST; name = "Destinations"; break;
    case MZT_OVERLAY_GROUP_BY: scroll = MZT_POPUP_SCROLL_GROUP_BY; name = "Group by"; break;
    case MZT_OVERLAY_ALBUM_SORT: scroll = MZT_POPUP_SCROLL_ALBUM_SORT; name = "Sort albums"; break;
    case MZT_OVERLAY_TRACK_COLUMNS: scroll = MZT_POPUP_SCROLL_TRACK_COLUMNS; name = "Columns"; break;
    case MZT_OVERLAY_HISTORY_DEST: scroll = MZT_POPUP_SCROLL_HISTORY_DEST; name = "Scrobble destinations"; break;
    case MZT_OVERLAY_HEART: scroll = MZT_POPUP_SCROLL_COUNT; name = "Preference"; break;
    case MZT_OVERLAY_FILES_ROOT: scroll = MZT_POPUP_SCROLL_COUNT; name = "Root folders"; break;
    case MZT_OVERLAY_VOLUME: {
        const char *p = node(a, root, popup(u->popup_vol_rect), "volume/popover", "dialog", "Volume", "", ENABLED | MODAL, 0);
        node(a, p, popup(u->popup_vol_slider_rect), "volume/slider", "slider", "Volume",
             format(a, "%.0f%%", s->volume_percent), ENABLED, 0);
        return;
    }
    default: a->failed = true; return;
    }
    const mzt_popup_rect *rect = scroll != MZT_POPUP_SCROLL_COUNT ? mzt_popup_scroll_viewport(u, scroll) :
        owner == MZT_OVERLAY_HEART ? &u->popup_heart_rect : &u->popup_files_root_rect;
    if (!rect) { a->failed = true; return; }
    gishur_box vp = popup(*rect);
    const char *p = node(a, root, vp, format(a, "menu/popup[%" PRIu64 ",%d]", owner, u->open_menu_idx),
                         "menu", name, "", ENABLED | MODAL, SCROLL);
    float y = vp.y + (owner == MZT_OVERLAY_CONTEXT ? mzt_ctx_menu_top_offset(&u->ctx_menu) : 4.0f);
    if (scroll != MZT_POPUP_SCROLL_COUNT) y -= (float)u->popup_scroll[scroll].y;
    if (owner == MZT_OVERLAY_FILES_ROOT) y -= (float)u->files_root_scroll_y;
    const mzt_menu_def *md = owner == MZT_OVERLAY_MENU ? mzt_visible_menu_def(u->open_menu_idx, s) : NULL;
    for (int i = 0; p && y < vp.y + vp.height; ++i) {
        float height = 24;
        bool focus = u->menu_cursor.owner == owner && u->menu_cursor.row == i;
        uint32_t flags = ENABLED;
        const char *label = "", *id = format(a, "menu/item[%" PRIu64 ",%d]", owner, i);
        if (owner == MZT_OVERLAY_MENU) {
            if (!md) return;
            if (i < md->count) {
                const mzt_menu_entry *e = &md->entries[i];
                if (e->is_sep) { y += 9; continue; }
                id = format(a, "menu/action[%d,%d]", u->open_menu_idx, e->action_id);
                label = e->label;
                if (e->is_check) flags |= CHECKED(mzt_menu_entry_checked(u, e->action_id));
            } else {
                if (u->open_menu_idx != 7 || (size_t)(i - md->count) >= u->top_extension_count) return;
                const mzt_top_extension_item *e = &u->top_extension_items[i - md->count];
                id = keyed(a, "menu/extension", e->target);
                label = e->label;
            }
        } else if (owner == MZT_OVERLAY_CONTEXT) {
            if (i >= u->ctx_menu.count) break;
            const mzt_ctx_item *e = &u->ctx_menu.items[i];
            height = mzt_ctx_menu_item_height(&u->ctx_menu, e);
            if (e->is_sep || e->is_header) { y += height; continue; }
            focus = u->context_keyboard && !u->ctx_menu.focus_in_submenu && u->ctx_menu.hover_idx == i;
            id = e->has_submenu ? format(a, "menu/context-sub[%d]", e->submenu_idx)
                                : format(a, "menu/context[%d,%d]", e->action_id, e->arg_int);
            label = e->label;
            if (e->disabled) flags = 0;
            if (e->is_check) flags |= CHECKED(e->checked);
            if (e->has_submenu && u->ctx_menu.open_submenu_parent == i) flags |= SELECTED(true);
        } else if (owner == MZT_OVERLAY_COMPACT_MENU) {
            if (i >= 10) return;
            label = MZT_MENU_ITEMS[i];
            focus = u->menu_cursor.owner && u->compact_picker_hover == i;
        } else if (owner == MZT_OVERLAY_HEART) {
            static const char *const values[] = {"Like", "Dislike", "Clear preference"};
            if (i >= 3) return;
            label = values[i];
            height = 26;
        } else if (owner == MZT_OVERLAY_EXTENSIONS) {
            if (i >= u->ext_drop_count) return;
            const mzt_ext_drop_item *e = &u->ext_drop_items[i];
            if (e->is_sep || e->is_header) { y += e->is_sep ? 9 : 20; continue; }
            height = 26;
            label = e->label;
        } else if (owner == MZT_OVERLAY_EXT_ACCOUNT) {
            const mzt_ext_info *aext = mzt_pick_browsable_ext(s);
            bool has_sign_out = false;
            if (s->conn == MZT_CONN_CONNECTED && aext != NULL) {
                for (int ci = 0; ci < aext->connection_count; ++ci) {
                    if (aext->connections[ci].connected && !aext->connections[ci].retired) {
                        has_sign_out = true;
                        break;
                    }
                }
            }
            bool accts_match = (s->ext_accounts_ext_id[0] == '\0' || aext == NULL ||
                                strcmp(s->ext_accounts_ext_id, aext->id) == 0);
            size_t acnt = accts_match ? s->ext_account_count : 0U;
            size_t count = acnt ? acnt : 1U;
            size_t total = count + 1U + (has_sign_out ? 1U : 0U);
            if ((size_t)i >= total) return;
            if ((size_t)i == count) {
                y += 9;
                height = 28;
                label = "Manage accounts";
            } else if (has_sign_out && (size_t)i == count + 1U) {
                height = 28;
                label = "Sign out";
            } else {
                height = 38;
                label = acnt ? "Account" : "No signed-in accounts";
                flags = PRIVATE | (acnt ? ENABLED | SELECTED(s->ext_accounts[i].active) : 0);
            }
        } else if (owner == MZT_OVERLAY_EXT_DEST) {
            if (i >= u->ext_dest_overflow_count) return;
            int j = u->ext_dest_overflow_ids[i];
            height = 26;
            label = destination(a, j);
            flags |= SELECTED(j == u->ext_subtab);
        } else if (owner == MZT_OVERLAY_FILES_ROOT) {
            size_t count = s->files_root_count + (*s->files_home_dir ? 1U : 0U);
            if ((size_t)i >= (count ? count : s->conn == MZT_CONN_DEMO ? 2U : 0U)) return;
            const char *path = count ? ((size_t)i < s->files_root_count ? s->files_roots[i] : s->files_home_dir)
                                     : i ? "/music" : "Library/music";
            id = keyed(a, "files/root", path);
            label = strrchr(path, '/');
            label = label && label[1] ? label + 1 : path;
            flags |= SELECTED(!strcmp(path, u->files_current_path));
        } else if (owner == MZT_OVERLAY_HISTORY_DEST) {
            if ((size_t)i > s->scrobbler_count) return;
            if (i == 1) y += 9;
            label = i ? "Destination" : "Show all destinations";
            flags |= CHECKED(i ? mzt_hist_dest_is_selected(u, s->scrobblers[i-1].id) :
                             !mzt_ui_active_history_pane(u)->destination_count);
        } else {
            if (!i) y += 20;
            if (owner == MZT_OVERLAY_GROUP_BY) {
                static const char *const groups[] = {"album_artist", "track_artist", "genre", "label", "year", "directory", "rating", "unrated"};
                if (i >= 10) return;
                if (i == 8) y += 9;
                label = i < 8 ? mzt_group_mode_label(groups[i]) : i == 8 ? "Show counts" : "Filter artists";
                if (i < 9) flags |= CHECKED(i == 8 ? u->layout.artists_show_counts : !strcmp(mzt_effective_group_mode(u), groups[i]));
            } else if (owner == MZT_OVERLAY_TRACK_COLUMNS) {
                int n = u->layout.track_cols.count;
                if (i > n + 1) return;
                if (i == n) y += 9;
                if (i < n) {
                    const mzt_col_spec *col = &u->layout.track_cols.cols[i];
                    label = *col->label ? col->label : col->key;
                    flags |= CHECKED(col->visible);
                } else label = i == n ? "Responsive options" : "Filter tracks";
            } else {
                static const char *const sorts[] = {"artist", "year", "title", "added", "rating", "plays"};
                if (i > 8) return;
                if (i < 6) {
                    label = mzt_album_sort_label(sorts[i]);
                    flags |= CHECKED(!strcmp(u->layout.albums_sort, sorts[i]));
                } else if (i == 6) {
                    y += 9;
                    label = "Descending";
                    flags |= CHECKED(u->layout.albums_sort_desc);
                } else if (i == 7) {
                    label = "Reverse groups too";
                    flags = (u->layout.albums_sort_desc ? ENABLED : 0) | CHECKED(u->layout.albums_reverse_groups);
                } else {
                    y += 29;
                    bool left = !strcasecmp(u->layout.albums_text_align, "left");
                    for (int align = 0; align < 2; ++align) {
                        gishur_box b = line(vp, y + 1, 22);
                        b.width = (vp.width - 22) / 2;
                        b.x = vp.x + 8 + (float)align * (b.width + 6);
                        node(a, p, b, format(a, "menu/align[%d]", align), "button", align ? "Center" : "Left",
                             "", ENABLED | SELECTED(align ? !left : left), ACT);
                    }
                    y += 33;
                    label = "Filter albums";
                }
            }
        }
        node(a, p, line(vp, y, height), id, "menuitem", label, "", flags | (focus ? FOCUSED : 0), ACT);
        y += height;
    }
    if (owner == MZT_OVERLAY_CONTEXT && p) {
        int sub_idx = -1;
        const mzt_ctx_submenu *sub = mzt_ctx_active_submenu_const(u, &sub_idx);
        if (sub != NULL && sub->rect.visible && sub->count > 0) {
            const char *sub_name = (u->ctx_menu.open_submenu_parent >= 0 &&
                                    u->ctx_menu.open_submenu_parent < u->ctx_menu.count)
                ? u->ctx_menu.items[u->ctx_menu.open_submenu_parent].label : "Submenu";
            gishur_box svp = popup(sub->rect);
            const char *sp = node(a, root, svp, format(a, "menu/popup[%" PRIu64 ",sub,%d]", owner, sub_idx),
                                  "menu", sub_name, "", ENABLED | MODAL, SCROLL);
            float sy = svp.y + mzt_ctx_sub_top_offset(sub) - (float)u->popup_scroll[MZT_POPUP_SCROLL_CONTEXT_SUB].y;
            for (int j = 0; sp && j < sub->count && sy < svp.y + svp.height; ++j) {
                const mzt_ctx_item *ce = &sub->items[j];
                float ch = mzt_ctx_sub_item_height(sub, ce);
                if (ce->is_sep || ce->is_header) { sy += ch; continue; }
                bool cfocus = u->context_keyboard && u->ctx_menu.focus_in_submenu && sub->hover_idx == j;
                uint32_t cflags = ce->disabled ? 0U : ENABLED;
                const char *cname = ce->label;
                if (sub->is_account_picker && ce->is_account_row) {
                    cflags |= PRIVATE;
                    cname = "Account";
                    if (ce->checked) cflags |= SELECTED(true);
                }
                if (ce->is_check) cflags |= CHECKED(ce->checked);
                const char *cid = format(a, "menu/context[%d,%d]", ce->action_id, ce->arg_int);
                node(a, sp, line(svp, sy, ch), cid, "menuitem", cname, "",
                     cflags | (cfocus ? FOCUSED : 0), ACT);
                sy += ch;
            }
        }
    }
}

static void overlay(mzt_access *a, const char *root, uint64_t owner) {
    if (owner == MZT_OVERLAY_TRAY_PROMPT) {
        mzt_ui *u = a->ui;
        const char *p = node(a, root, popup(u->tray_card), "tray/dialog", "dialog", "Muzaiten keeps playing in the tray",
                             "Click the tray icon or launch Muzaiten again. Use Help > Quit or Quit in the tray menu.",
                             ENABLED | MODAL, 0);
        button(a, p, popup(u->tray_quit), "tray/quit", "Quit");
        button(a, p, popup(u->tray_hide), "tray/hide", "Hide");
    } else if (owner == MZT_OVERLAY_SHEET_BASE + MZT_SHEET_SETTINGS) settings(a, root);
    else if (owner == MZT_OVERLAY_SHEET_BASE + MZT_SHEET_AUTH || owner == MZT_OVERLAY_EXT_MANAGER_MENU)
        manager(a, root, owner == MZT_OVERLAY_EXT_MANAGER_MENU);
    else if (owner >= MZT_OVERLAY_DIALOG_BASE || owner == MZT_OVERLAY_DIALOG_COMBO) dialog(a, root);
    else if (owner >= MZT_OVERLAY_MODAL_BASE || owner == MZT_OVERLAY_QUEUE_DIFF) modal(a, root);
    else menus(a, root, owner);
}

/* What a listener reads on the screen and no node says yet. Controls and rows
 * get it as their description. Anything else becomes a label in its panel. */
typedef struct drawn_label {
    size_t parent;
    const char *role, *text;
    float x, y, w, h, size;
    uint32_t colour;
} drawn_label;

static bool readable(const char *s) {
    for (; *s; ++s) {
        if ((unsigned char)*s < 0x80 ? isalnum((unsigned char)*s) : (unsigned char)*s >= 0xC3 &&
            (unsigned char)*s != 0xE2 && (unsigned char)*s != 0xEE && (unsigned char)*s != 0xEF) return true;
    }
    return false;
}

static bool says(const ush_access_node *n, const char *text) {
    return strstr(n->name, text) || strstr(n->value, text) || strstr(n->description, text);
}

/* A fitted text ends in an ellipsis that no name has. */
static void trim(char *s) {
    size_t n = strlen(s);
    if (n >= 3 && (!strcmp(s + n - 3, "\xE2\x80\xA6") || !strcmp(s + n - 3, "..."))) s[n -= 3] = '\0';
    while (n && s[n - 1] == ' ') s[--n] = '\0';
}

static bool holds(const ush_access_node *n, float x, float y) {
    return x >= (float)n->x && y >= (float)n->y && x < (float)(n->x + n->width) && y < (float)(n->y + n->height);
}

/* A panel groups controls and a leaf is one. */
static bool groups(const ush_access_node *n) {
    static const char *const roles[] = {"window", "panel", "list", "dialog", "menu", "label", "status", "separator"};
    for (size_t i = 0; i < COUNT(roles); ++i) if (!strcmp(n->role, roles[i])) return true;
    return false;
}

static const char *drawn_role(uint32_t element) {
    return element == ID_TOAST_BUBBLE || element == ID_S3D_DSD || element == ID_S3D_OUTPUT ||
           element == ID_S3D_STALL || element == ID_S3D_CATALOGUE ||
           (element > ID_S3D_READ_BASE && element < ID_S3D_READ_BASE + MZT_READ_SCOPE_COUNT) ? "status" : "label";
}

typedef struct drawn_labels {
    drawn_label *items;
    size_t count, cap;
} drawn_labels;

/* Attach one drawn text to what it belongs to. The first OWN nodes are described
 * controls and FRONT says that a window owns the screen. */
static void attach(mzt_access *a, drawn_labels *labels, size_t own, bool front, char *text, drawn_label l) {
    const float px = l.x + 1, py = l.y + l.h / 2;
    trim(text);
    if (!readable(text)) return;
    size_t at = own;
    while (at > 0 && !holds(&a->nodes[at - 1], px, py)) --at;
    if (!at-- || (front && !at)) return;
    /* A message lies over the view and belongs to the window. */
    if (!strcmp(l.role, "status")) at = front;
    ush_access_node *n = &a->nodes[at];
    if ((n->flags & PRIVATE) || ((n->flags & USH_ACCESS_EDITABLE) && *n->value) || says(n, text)) return;
    if (!groups(n)) {
        n->description = *n->description ? format(a, "%s, %s", n->description, text) : copy(a, text);
        return;
    }
    /* The name of a switch or a field stands beside it. */
    for (size_t j = 0; j < own; ++j) {
        const ush_access_node *o = &a->nodes[j];
        if (py >= (float)o->y && py < (float)(o->y + o->height) && !groups(o) && strstr(o->name, text)) return;
    }
    drawn_label *last = labels->count ? &labels->items[labels->count - 1] : NULL;
    if (last && last->parent == at && last->role == l.role && last->colour == l.colour && last->size == l.size &&
        fabsf(last->x - l.x) < 1 && l.y > last->y && l.y - (last->y + last->h) < l.h * 0.75f) {
        /* The next line of one paragraph. */
        last->text = format(a, "%s %s", last->text, text);
        last->w = fmaxf(last->w, l.w);
        last->h = l.y + l.h - last->y;
        return;
    }
    if (labels->count == labels->cap) {
        size_t cap = labels->cap ? labels->cap * 2 : 64;
        drawn_label *items = realloc(labels->items, cap * sizeof(*items));
        if (!items) { a->failed = true; return; }
        labels->items = items;
        labels->cap = cap;
    }
    l.parent = at;
    l.text = copy(a, text);
    labels->items[labels->count++] = l;
}

/* Labels stand before the controls of their panel, so a control keeps the
 * points that it shares with one. */
static void insert(mzt_access *a, const drawn_labels *labels, size_t own) {
    ush_access_node *nodes = malloc((own + labels->count) * sizeof(*nodes));
    if (!nodes) { a->failed = true; return; }
    size_t to = 0;
    for (size_t i = 0; i < own; ++i) {
        const ush_access_node *p = &a->nodes[i];
        nodes[to++] = *p;
        for (size_t j = 0; j < labels->count; ++j) {
            const drawn_label *l = &labels->items[j];
            if (l->parent != i) continue;
            const gishur_box b = intersect((gishur_box){.x = l->x, .y = l->y, .width = l->w, .height = l->h},
                (gishur_box){.x = (float)p->x, .y = (float)p->y, .width = (float)p->width, .height = (float)p->height});
            if (b.width < 1 || b.height < 1) continue;
            /* The place names a label, so a text that changes is the same label with a new name. */
            nodes[to++] = (ush_access_node){
                format(a, "%s/text[%d,%d]", p->id, (int)l->x - p->x, (int)l->y - p->y), p->id, l->role, l->text, "", "",
                (int32_t)b.x, (int32_t)b.y, (int32_t)b.width, (int32_t)b.height, ENABLED, 0};
        }
    }
    a->cap = own + labels->count;
    free(a->nodes);
    a->nodes = nodes;
    a->tree.count = to;
}

static void drawn_text(mzt_access *a, const umber_frame *f, uint64_t owner) {
    mzt_ui *u = a->ui;
    if (!f || !f->commands || a->failed || mzt_ui_surface_is_sensitive(u)) return;
    const size_t own = a->tree.count;
    /* The native bridge has no place for values. */
    for (size_t i = 0; i < own; ++i) {
        ush_access_node *n = &a->nodes[i];
        if (*n->value && !(n->flags & (PRIVATE | USH_ACCESS_EDITABLE)) && !strstr(n->description, n->value))
            n->description = *n->description ? format(a, "%s, %s", n->value, n->description) : n->value;
    }
    const float sx = u->scale_x > 0 ? u->scale_x : 1, sy = u->scale_y > 0 ? u->scale_y : 1;
    const ush_access_node *front = owner && own > 1 ? &a->nodes[1] : NULL;
    uint32_t from = 0;
    /* The fill of the front window hides what was drawn before it. */
    for (uint32_t i = 0; front && i < f->count; ++i) {
        const umber_command *c = &f->commands[i];
        if (c->kind == UMBER_FILL && fabsf(c->x / sx - (float)front->x) < 3 && fabsf(c->y / sy - (float)front->y) < 3 &&
            fabsf(c->w / sx - (float)front->width) < 4 && fabsf(c->h / sy - (float)front->height) < 4) from = i;
    }
    drawn_labels labels = {0};
    for (uint32_t i = from; i < f->count && !a->failed; ++i) {
        const umber_command *c = &f->commands[i];
        if (c->kind != UMBER_TEXT || !c->text || !c->length || c->length > 1024 || c->element == ID_S3D_TOOLTIP) continue;
        if (c->clip && c->clip <= f->clip_count) {
            const int32_t *clip = &f->clips[(size_t)(c->clip - 1) * 4];
            const float px = c->x + sx, py = c->y + c->h / 2;
            if (px < (float)clip[0] || py < (float)clip[1] || px >= (float)(clip[0] + clip[2]) ||
                py >= (float)(clip[1] + clip[3])) continue;
        }
        char text[1025];
        memcpy(text, c->text, c->length);
        text[c->length] = '\0';
        sanitize_utf8(text, strlen(text));
        attach(a, &labels, own, front != NULL, text,
               (drawn_label){.role = drawn_role(c->element), .x = c->x / sx, .y = c->y / sy, .w = c->w / sx,
                             .h = c->h / sy, .size = c->p[0], .colour = c->colour});
    }
    /* Rows of stars are pictures. */
    for (int i = 0; i < u->drawn_star_count && !a->failed; ++i) {
        const mzt_drawn_stars *s = &u->drawn_stars[i];
        if (s->command < from || s->rating < 10) continue;
        char text[32];
        const double stars = fmin(10, s->rating / 10) / 2.0;   /* Drawn in half stars, rounded down. */
        snprintf(text, sizeof(text), "%g %s", stars, stars == 1.0 ? "star" : "stars");
        attach(a, &labels, own, front != NULL, text,
               (drawn_label){.role = "label", .x = s->x, .y = s->y - 8, .w = 80, .h = 16});
    }
    if (labels.count && !a->failed) insert(a, &labels, own);
    free(labels.items);
}

void mzt_access_use_frame(mzt_access *a, const umber_frame *frame) {
    if (a) a->frame = frame;
}

/* Ignore paint-only changes such as caret blinking. Comparing public values
 * also keeps secret edits out of the observable revision. */
static uint64_t mix(uint64_t h, const char *s) {
    do { h = (h ^ (unsigned char)*s) * UINT64_C(1099511628211); } while (*s++);
    return h;
}

static bool finish(mzt_access *a) {
    uint64_t h = mix(UINT64_C(14695981039346656037), a->tree.screen);
    size_t cap = 1;
    while (cap < 2 * a->tree.count) cap *= 2;
    const char **seen = calloc(cap, sizeof(*seen));
    if (!seen) return false;
    for (size_t i = 0; i < a->tree.count; ++i) {
        ush_access_node *n = &a->nodes[i];
        const char *base = n->id;
        for (unsigned repeat = 1; ; ++repeat) {
            size_t k = mix(0, n->id) & (cap - 1);
            while (seen[k] && strcmp(seen[k], n->id)) k = (k + 1) & (cap - 1);
            if (!seen[k]) { seen[k] = n->id; break; }
            n->id = format(a, "%s#%u", base, repeat + 1);
            if (a->failed) { free(seen); return false; }
        }
        h = mix(mix(mix(mix(mix(h, n->id), n->parent_id), n->role), n->name), n->value);
        h = mix(h, n->description);
        const uint32_t fields[] = {n->flags, n->actions, n->x, n->y, n->width, n->height};
        for (size_t j = 0; j < COUNT(fields); ++j) h = (h ^ fields[j]) * UINT64_C(1099511628211);
    }
    free(seen);
    if (a->st != NULL && mzt_queue_radio_start_active(a->st)) {
        uint64_t rid = (uint64_t)a->st->queue_radio_start.id;
        h = (h ^ (uint32_t)(rid & 0xFFFFFFFFULL)) * UINT64_C(1099511628211);
        h = (h ^ (uint32_t)(rid >> 32)) * UINT64_C(1099511628211);
        h = mix(mix(h, a->st->queue_radio_start.state), a->st->queue_radio_start.seed_occurrence_id);
    }
    if (!a->tree.revision || h != a->signature) ++a->tree.revision;
    a->signature = h;
    a->tree.nodes = a->nodes;
    return true;
}

const ush_access_tree *mzt_access_build(mzt_access *a, mzt_ui *ui, const mzt_ipc_state *state,
                                       int width, int height, bool at_rest) {
    if (!a) return NULL;
    const umber_frame *frame = a->frame;
    a->frame = NULL;
    a->tree = (ush_access_tree){.revision=a->tree.revision, .width=width, .height=height,
                               .application="Muzaiten", .at_rest=at_rest};
    if (!ui || !state || !ui->has_gframe || width <= 0 || height <= 0 ||
        (unsigned)ui->view > MZT_VIEW_DIAGNOSTICS ||
        (unsigned)ui->active_modal > MZT_MODAL_SKIN_PICKER ||
        (unsigned)ui->active_sheet > MZT_SHEET_AUTH ||
        (unsigned)ui->dlg.active >= MZT_DLG_COUNT) return NULL;
    a->tree.screen = mzt_view_name(ui->view);
    a->ui = ui;
    a->st = state;
    a->failed = a->focused = false;
    for (page *p = a->pages; p; p = p->next) p->used = 0;
    a->cursor = a->pages;
    const char *root = node(a, "", (gishur_box){.width=(float)width, .height=(float)height},
                            "frame/window", "window", "Muzaiten", "", ENABLED, 0);
    uint64_t owner = mzt_visible_overlay(ui);
    if (owner) overlay(a, root, owner);
    else workspace(a, root);
    drawn_text(a, frame, owner);
    if (a->failed || (owner && a->tree.count < 2) || !finish(a)) {
        a->tree.count = 0;
        return NULL;
    }
    return &a->tree;
}
