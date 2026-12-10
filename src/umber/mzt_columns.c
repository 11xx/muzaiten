#include "mzt_columns.h"

#include <umber-shell/controls.h>

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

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

bool mzt_col_kind_from_key(const char *key, mzt_col_kind *out_kind,
                           const char **out_label, bool *out_right_align, float *out_min_w) {
    if (key == NULL) return false;
    static const struct {
        const char *key;
        mzt_col_kind kind;
        const char *label;
        bool right_align;
        float min_w;
    } defs[] = {
        {"track",     MZT_CK_TRACK,     "Track",     true,  36.0f},
        {"position",  MZT_CK_TRACK,     "#",         true,  28.0f},
        {"cover",     MZT_CK_COVER,     "Art",       false, 28.0f},
        {"art",       MZT_CK_COVER,     "Art",       false, 28.0f},
        {"title",     MZT_CK_TITLE,     "Title",     false, 120.0f},
        {"album",     MZT_CK_ALBUM,     "Album",     false, 84.0f},
        {"artist",    MZT_CK_ARTIST,    "Artist",    false, 84.0f},
        {"duration",  MZT_CK_DURATION,  "Duration",  true,  52.0f},
        {"year",      MZT_CK_YEAR,      "Year",      true,  44.0f},
        {"date",      MZT_CK_DATE,      "Date",      true,  68.0f},
        {"rating",    MZT_CK_RATING,    "Rating",    false, 92.0f},
        {"size",      MZT_CK_SIZE,      "Size",      true,  60.0f},
        {"listened",  MZT_CK_LISTENED,  "Listened",  false, 110.0f},
        {"scrobbled", MZT_CK_SCROBBLED, "Scrobbled", false, 84.0f},
    };
    for (size_t i = 0U; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (strcasecmp(key, defs[i].key) == 0) {
            if (out_kind != NULL) *out_kind = defs[i].kind;
            if (out_label != NULL) *out_label = defs[i].label;
            if (out_right_align != NULL) *out_right_align = defs[i].right_align;
            if (out_min_w != NULL) *out_min_w = defs[i].min_w;
            return true;
        }
    }
    return false;
}

void mzt_col_table_init_tracks(mzt_col_table *tbl) {
    if (tbl == NULL) return;
    memset(tbl, 0, sizeof(*tbl));

    static const struct {
        mzt_col_kind kind;
        const char *key;
        const char *label;
        float w;
        float min_w;
        mzt_col_priority prio;
        bool absorber;
        bool visible;
        bool right_align;
    } defaults[9] = {
        {MZT_CK_TRACK,    "track",    "Track",    48.0f,  36.0f,  MZT_COL_HIDE_EARLY, false, true,  true},
        {MZT_CK_COVER,    "cover",    "Art",      36.0f,  28.0f,  MZT_COL_NORMAL,     false, true,  false},
        {MZT_CK_TITLE,    "title",    "Title",    360.0f, 120.0f, MZT_COL_KEEP,       true,  true,  false},
        {MZT_CK_ALBUM,    "album",    "Album",    180.0f, 84.0f,  MZT_COL_NORMAL,     false, true,  false},
        {MZT_CK_ARTIST,   "artist",   "Artist",   160.0f, 84.0f,  MZT_COL_NORMAL,     false, true,  false},
        {MZT_CK_DURATION, "duration", "Duration", 70.0f,  52.0f,  MZT_COL_HIDE_EARLY, false, true,  true},
        {MZT_CK_YEAR,     "year",     "Year",     58.0f,  44.0f,  MZT_COL_HIDE_EARLY, false, true,  true},
        {MZT_CK_DATE,     "date",     "Date",     96.0f,  68.0f,  MZT_COL_HIDE_EARLY, false, false, true},
        {MZT_CK_RATING,   "rating",   "Rating",   96.0f,  92.0f,  MZT_COL_HIDE_EARLY, false, true,  false},
    };

    tbl->count = 9;
    for (int i = 0; i < 9; ++i) {
        mzt_col_spec *c = &tbl->cols[i];
        c->kind = defaults[i].kind;
        ccopy(c->key, sizeof(c->key), defaults[i].key);
        ccopy(c->label, sizeof(c->label), defaults[i].label);
        c->baseline_width = defaults[i].w;
        c->min_width = defaults[i].min_w;
        c->priority = defaults[i].prio;
        c->absorber = defaults[i].absorber;
        c->visible = defaults[i].visible;
        c->right_align = defaults[i].right_align;
        c->inline_art = false;
    }

    /* Default responsive drop order: metadata extras first, then rating/duration, then album/artist. */
    static const char *const drop_keys[9] = {
        "date", "year", "track", "rating", "duration", "album", "artist", "cover", "title"
    };
    tbl->drop_order_count = 9;
    for (int i = 0; i < 9; ++i) {
        ccopy(tbl->drop_order[i], sizeof(tbl->drop_order[i]), drop_keys[i]);
    }
}

void mzt_col_table_init_queue(mzt_col_table *tbl) {
    if (tbl == NULL) return;
    memset(tbl, 0, sizeof(*tbl));

    static const struct {
        mzt_col_kind kind;
        const char *key;
        const char *label;
        float w;
        float min_w;
        mzt_col_priority prio;
        bool absorber;
        bool visible;
        bool right_align;
    } defaults[8] = {
        {MZT_CK_COVER,    "cover",    "Art",      36.0f,  28.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_ARTIST,   "artist",   "Artist",  210.0f,  84.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_TITLE,    "title",    "Title",   360.0f, 120.0f, MZT_COL_KEEP,       true,  true, false},
        {MZT_CK_ALBUM,    "album",    "Album",   220.0f,  84.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_DURATION, "duration", "Duration", 64.0f,  52.0f, MZT_COL_HIDE_EARLY, false, true, true},
        {MZT_CK_YEAR,     "year",     "Year",     54.0f,  44.0f, MZT_COL_HIDE_EARLY, false, true, true},
        {MZT_CK_TRACK,    "position", "#",        40.0f,  28.0f, MZT_COL_HIDE_EARLY, false, true, true},
        {MZT_CK_RATING,   "rating",   "Rating",  104.0f,  92.0f, MZT_COL_HIDE_EARLY, false, true, false},
    };

    tbl->count = 8;
    for (int i = 0; i < 8; ++i) {
        mzt_col_spec *c = &tbl->cols[i];
        c->kind = defaults[i].kind;
        ccopy(c->key, sizeof(c->key), defaults[i].key);
        ccopy(c->label, sizeof(c->label), defaults[i].label);
        c->baseline_width = defaults[i].w;
        c->min_width = defaults[i].min_w;
        c->priority = defaults[i].prio;
        c->absorber = defaults[i].absorber;
        c->visible = defaults[i].visible;
        c->right_align = defaults[i].right_align;
        c->inline_art = false;
    }

    static const char *const drop_keys[8] = {
        "year", "position", "rating", "duration", "album", "artist", "cover", "title"
    };
    tbl->drop_order_count = 8;
    for (int i = 0; i < 8; ++i) {
        ccopy(tbl->drop_order[i], sizeof(tbl->drop_order[i]), drop_keys[i]);
    }
}

void mzt_col_table_init_playlists(mzt_col_table *tbl) {
    if (tbl == NULL) return;
    memset(tbl, 0, sizeof(*tbl));

    static const struct {
        mzt_col_kind kind;
        const char *key;
        const char *label;
        float w;
        float min_w;
        mzt_col_priority prio;
        bool absorber;
        bool visible;
        bool right_align;
    } defaults[7] = {
        {MZT_CK_TRACK,    "position", "#",       40.0f,  28.0f, MZT_COL_HIDE_EARLY, false, true, true},
        {MZT_CK_COVER,    "cover",    "Art",     36.0f,  28.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_TITLE,    "title",    "Title",  340.0f, 120.0f, MZT_COL_KEEP,       true,  true, false},
        {MZT_CK_ALBUM,    "album",    "Album",  200.0f,  84.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_ARTIST,   "artist",   "Artist", 180.0f,  84.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_DURATION, "duration", "Length",  64.0f,  52.0f, MZT_COL_HIDE_EARLY, false, true, true},
        {MZT_CK_RATING,   "rating",   "Rating", 104.0f,  92.0f, MZT_COL_HIDE_EARLY, false, true, false},
    };

    tbl->count = 7;
    for (int i = 0; i < 7; ++i) {
        mzt_col_spec *c = &tbl->cols[i];
        c->kind = defaults[i].kind;
        ccopy(c->key, sizeof(c->key), defaults[i].key);
        ccopy(c->label, sizeof(c->label), defaults[i].label);
        c->baseline_width = defaults[i].w;
        c->min_width = defaults[i].min_w;
        c->priority = defaults[i].prio;
        c->absorber = defaults[i].absorber;
        c->visible = defaults[i].visible;
        c->right_align = defaults[i].right_align;
        c->inline_art = false;
    }

    static const char *const drop_keys[7] = {
        "position", "rating", "duration", "album", "artist", "cover", "title"
    };
    tbl->drop_order_count = 7;
    for (int i = 0; i < 7; ++i) {
        ccopy(tbl->drop_order[i], sizeof(tbl->drop_order[i]), drop_keys[i]);
    }
}

void mzt_col_table_init_files(mzt_col_table *tbl) {
    if (tbl == NULL) return;
    memset(tbl, 0, sizeof(*tbl));

    static const struct {
        mzt_col_kind kind;
        const char *key;
        const char *label;
        float w;
        float min_w;
        mzt_col_priority prio;
        bool absorber;
        bool visible;
        bool right_align;
    } defaults[6] = {
        {MZT_CK_TITLE,    "title",    "Name",    360.0f, 120.0f, MZT_COL_KEEP,       true,  true, false},
        {MZT_CK_ARTIST,   "artist",   "Artist",  190.0f,  84.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_ALBUM,    "album",    "Album",   190.0f,  84.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_DURATION, "duration", "Duration", 64.0f,  52.0f, MZT_COL_HIDE_EARLY, false, true, true},
        {MZT_CK_RATING,   "rating",   "Rating",  104.0f,  92.0f, MZT_COL_HIDE_EARLY, false, true, false},
        {MZT_CK_SIZE,     "size",     "Size",     74.0f,  60.0f, MZT_COL_HIDE_EARLY, false, true, true},
    };

    tbl->count = 6;
    for (int i = 0; i < 6; ++i) {
        mzt_col_spec *c = &tbl->cols[i];
        c->kind = defaults[i].kind;
        ccopy(c->key, sizeof(c->key), defaults[i].key);
        ccopy(c->label, sizeof(c->label), defaults[i].label);
        c->baseline_width = defaults[i].w;
        c->min_width = defaults[i].min_w;
        c->priority = defaults[i].prio;
        c->absorber = defaults[i].absorber;
        c->visible = defaults[i].visible;
        c->right_align = defaults[i].right_align;
        c->inline_art = false;
    }

    static const char *const drop_keys[6] = {
        "size", "rating", "duration", "album", "artist", "title"
    };
    tbl->drop_order_count = 6;
    for (int i = 0; i < 6; ++i) {
        ccopy(tbl->drop_order[i], sizeof(tbl->drop_order[i]), drop_keys[i]);
    }
}

void mzt_col_table_init_history(mzt_col_table *tbl) {
    if (tbl == NULL) return;
    memset(tbl, 0, sizeof(*tbl));

    static const struct {
        mzt_col_kind kind;
        const char *key;
        const char *label;
        float w;
        float min_w;
        mzt_col_priority prio;
        bool absorber;
        bool visible;
        bool right_align;
    } defaults[6] = {
        {MZT_CK_LISTENED,  "listened",  "Listened", 128.0f, 100.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_TITLE,     "title",     "Title",    320.0f, 120.0f, MZT_COL_KEEP,       true,  true, false},
        {MZT_CK_ARTIST,    "artist",    "Artist",   220.0f,  84.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_ALBUM,     "album",     "Album",    220.0f,  84.0f, MZT_COL_NORMAL,     false, true, false},
        {MZT_CK_DURATION,  "duration",  "Length",    62.0f,  52.0f, MZT_COL_HIDE_EARLY, false, true, true},
        {MZT_CK_SCROBBLED, "scrobbled", "Status",   104.0f,  76.0f, MZT_COL_HIDE_EARLY, false, true, false},
    };

    tbl->count = 6;
    for (int i = 0; i < 6; ++i) {
        mzt_col_spec *c = &tbl->cols[i];
        c->kind = defaults[i].kind;
        ccopy(c->key, sizeof(c->key), defaults[i].key);
        ccopy(c->label, sizeof(c->label), defaults[i].label);
        c->baseline_width = defaults[i].w;
        c->min_width = defaults[i].min_w;
        c->priority = defaults[i].prio;
        c->absorber = defaults[i].absorber;
        c->visible = defaults[i].visible;
        c->right_align = defaults[i].right_align;
        c->inline_art = false;
    }

    static const char *const drop_keys[6] = {
        "scrobbled", "duration", "album", "artist", "listened", "title"
    };
    tbl->drop_order_count = 6;
    for (int i = 0; i < 6; ++i) {
        ccopy(tbl->drop_order[i], sizeof(tbl->drop_order[i]), drop_keys[i]);
    }
}

void mzt_col_table_init_ext_tracks(mzt_col_table *tbl) {
    if (tbl == NULL) return;
    memset(tbl, 0, sizeof(*tbl));

    static const struct {
        mzt_col_kind kind;
        const char *key;
        const char *label;
        float w;
        float min_w;
        mzt_col_priority prio;
        bool absorber;
        bool visible;
        bool right_align;
    } defaults[8] = {
        {MZT_CK_TRACK,    "position", "#",        40.0f,  28.0f, MZT_COL_HIDE_EARLY, false, true,  true},
        {MZT_CK_COVER,    "cover",    "Art",      44.0f,  20.0f, MZT_COL_NORMAL,     false, true,  false},
        {MZT_CK_TITLE,    "title",    "Title",   320.0f, 140.0f, MZT_COL_KEEP,       true,  true,  false},
        {MZT_CK_ARTIST,   "artist",   "Artist",  200.0f,  90.0f, MZT_COL_NORMAL,     false, true,  false},
        {MZT_CK_ALBUM,    "album",    "Album",   180.0f,  80.0f, MZT_COL_HIDE_EARLY, false, true,  false},
        {MZT_CK_DATE,     "date",     "Date",     96.0f,  60.0f, MZT_COL_HIDE_EARLY, false, true,  false},
        {MZT_CK_RATING,   "rating",   "Rating",   96.0f,  56.0f, MZT_COL_HIDE_EARLY, false, true,  false},
        {MZT_CK_DURATION, "duration", "Duration", 64.0f,  44.0f, MZT_COL_NORMAL,     false, true,  true},
    };

    tbl->count = 8;
    for (int i = 0; i < 8; ++i) {
        mzt_col_spec *c = &tbl->cols[i];
        c->kind = defaults[i].kind;
        ccopy(c->key, sizeof(c->key), defaults[i].key);
        ccopy(c->label, sizeof(c->label), defaults[i].label);
        c->baseline_width = defaults[i].w;
        c->min_width = defaults[i].min_w;
        c->priority = defaults[i].prio;
        c->absorber = defaults[i].absorber;
        c->visible = defaults[i].visible;
        c->right_align = defaults[i].right_align;
        c->inline_art = false;
    }

    /* Qt CatalogueTrackTable drop order: date, album, rating, position, duration, cover, artist, title. */
    static const char *const drop_keys[8] = {
        "date", "album", "rating", "position", "duration", "cover", "artist", "title"
    };
    tbl->drop_order_count = 8;
    for (int i = 0; i < 8; ++i) {
        ccopy(tbl->drop_order[i], sizeof(tbl->drop_order[i]), drop_keys[i]);
    }
}

int mzt_col_table_find_key(const mzt_col_table *tbl, const char *key) {
    if (tbl == NULL || key == NULL) return -1;
    for (int i = 0; i < tbl->count; ++i) {
        if (strcasecmp(tbl->cols[i].key, key) == 0) return i;
    }
    if (strcasecmp(key, "art") == 0) {
        for (int i = 0; i < tbl->count; ++i) {
            if (tbl->cols[i].kind == MZT_CK_COVER) return i;
        }
    }
    return -1;
}

int mzt_col_table_find_kind(const mzt_col_table *tbl, mzt_col_kind kind) {
    if (tbl == NULL) return -1;
    for (int i = 0; i < tbl->count; ++i) {
        if (tbl->cols[i].kind == kind) return i;
    }
    return -1;
}

bool mzt_col_table_equals(const mzt_col_table *a, const mzt_col_table *b) {
    if (a == NULL || b == NULL) return false;
    if (a->count != b->count) return false;
    for (int i = 0; i < a->count; ++i) {
        const mzt_col_spec *ca = &a->cols[i];
        const mzt_col_spec *cb = &b->cols[i];
        if (ca->kind != cb->kind ||
            strcmp(ca->key, cb->key) != 0 ||
            fabsf(ca->baseline_width - cb->baseline_width) > 0.5f ||
            fabsf(ca->min_width - cb->min_width) > 0.5f ||
            ca->priority != cb->priority ||
            ca->absorber != cb->absorber ||
            ca->visible != cb->visible ||
            ca->inline_art != cb->inline_art) {
            return false;
        }
    }
    return true;
}

/* Keep the workspace's copyable column records, including artwork metadata. */
static bool reorder_columns(mzt_col_table *tbl, int from, int to, bool move) {
    if (tbl == NULL || from < 0 || to < 0 || from >= tbl->count || to >= tbl->count || from == to) return false;
    ush_table_columns *columns = NULL;
    if (ush_table_columns_open(&columns) != USH_OK) return false;
    bool ok = true;
    for (int i = 0; ok && i < tbl->count; ++i) {
        char ordinal[] = {(char)('A' + i), '\0'};
        ok = ush_table_columns_add(columns, &(ush_table_col_spec){.key = ordinal}) == USH_OK;
    }
    if (ok) {
        ok = (move ? ush_table_columns_move(columns, (size_t)from, (size_t)to)
                   : ush_table_columns_swap(columns, (size_t)from, (size_t)to)) == USH_OK;
    }
    if (ok) {
        mzt_col_table original = *tbl;
        for (int i = 0; i < tbl->count; ++i) {
            ush_table_col_spec spec;
            (void)ush_table_columns_get(columns, (size_t)i, &spec);
            tbl->cols[i] = original.cols[spec.key[0] - 'A'];
        }
    }
    ush_table_columns_close(columns);
    return ok;
}

bool mzt_col_table_swap(mzt_col_table *tbl, int idx_a, int idx_b) {
    return reorder_columns(tbl, idx_a, idx_b, false);
}

bool mzt_col_table_move(mzt_col_table *tbl, int from_idx, int to_idx) {
    return reorder_columns(tbl, from_idx, to_idx, true);
}

static float col_min(const mzt_col_spec *c) {
    return c->min_width >= 16.0f ? c->min_width : 16.0f;
}

static float col_base(const mzt_col_spec *c) {
    float mn = col_min(c);
    return c->baseline_width >= mn ? c->baseline_width : mn;
}

static bool fits_without_hiding(const mzt_col_table *tbl, const int vis[], int vis_count,
                                float avail_no_gaps) {
    if (vis_count <= 0) return true;
    float base_total = 0.0f;
    float shrink_abs = 0.0f;
    float min_total = 0.0f;
    bool all_keep = true;

    for (int i = 0; i < vis_count; ++i) {
        const mzt_col_spec *c = &tbl->cols[vis[i]];
        float b = col_base(c);
        float m = col_min(c);
        base_total += b;
        min_total += m;
        if (c->absorber) shrink_abs += (b - m);
        if (c->priority != MZT_COL_KEEP) all_keep = false;
    }
    if (base_total - shrink_abs <= avail_no_gaps + 0.5f) {
        return true;
    }
    if (!all_keep) {
        return false;
    }
    return min_total <= avail_no_gaps + 0.5f;
}

static bool int_array_contains(const int arr[], int count, int val) {
    for (int i = 0; i < count; ++i) {
        if (arr[i] == val) return true;
    }
    return false;
}

/* Bound integer conversion and keep sums of the small table exact as floats. */
static bool pixel_width(float width) {
    return width >= 0.0f && width <= 65536.0f && floorf(width) == width;
}

static bool column_visible(const mzt_col_spec *c, mzt_art_mode art_mode) {
    return c->kind == MZT_CK_TITLE ||
           (c->visible && (c->kind != MZT_CK_COVER || art_mode != MZT_ART_INLINE));
}

static bool solve_pixel_columns(const mzt_col_table *tbl, mzt_art_mode art_mode,
                                float available, float gap, mzt_col_solved *out) {
    if (!pixel_width(available) || !pixel_width(gap)) return false;
    static const gishur_track_priority priorities[] = {
        GISHUR_TRACK_KEEP, GISHUR_TRACK_NORMAL, GISHUR_TRACK_HIDE_EARLY,
    };
    ush_table_col_spec specs[MZT_MAX_TABLE_COLS];
    int visible = 0;
    int absorbers = 0;
    bool has_keep = false;
    for (int i = 0; i < tbl->count; ++i) {
        const mzt_col_spec *c = &tbl->cols[i];
        bool shown = column_visible(c, art_mode);
        float min = col_min(c);
        float base = col_base(c);
        if (!pixel_width(min) || !pixel_width(base) || (unsigned)c->priority >= 3U) return false;
        visible += shown;
        absorbers += shown && c->absorber;
        has_keep |= shown && c->priority == MZT_COL_KEEP;
        specs[i] = (ush_table_col_spec){
            .key = c->key, .label = c->label, .preferred_width = base + gap, .min_width = min + gap,
            .priority = priorities[c->priority], .absorber = c->absorber, .visible = shown,
            .drop_rank = (uint32_t)(MZT_MAX_TABLE_COLS + tbl->count - 1 - i),
        };
    }
    if (!has_keep || absorbers > 1 || available - gap * (float)(visible - 1) < 60.0f) return false;

    for (int rank = 0; rank < tbl->drop_order_count; ++rank) {
        int i = mzt_col_table_find_key(tbl, tbl->drop_order[rank]);
        if (i >= 0 && specs[i].drop_rank >= MZT_MAX_TABLE_COLS) specs[i].drop_rank = (uint32_t)rank;
    }

    ush_table_columns *columns = NULL;
    if (ush_table_columns_open(&columns) != USH_OK) return false;
    bool ok = true;
    for (int i = 0; ok && i < tbl->count; ++i) {
        ok = ush_table_columns_add(columns, &specs[i]) == USH_OK;
    }
    bool needs_hscroll;
    /* Charge each shown column one gap, offset by a gap in the budget. A drop
     * then returns its own gap in the same solve. */
    if (ok) ok = ush_table_columns_solve(columns, available + gap, 0.0f, &needs_hscroll) == USH_OK;
    if (ok) {
        size_t count;
        const ush_table_col_layout *layout = ush_table_columns_solved(columns, &count);
        float min = 0.0f;
        float base_after_absorber = 0.0f;
        for (size_t i = 0; i < count; ++i) {
            const ush_table_col_spec *spec = &specs[layout[i].col_index];
            min += spec->min_width;
            base_after_absorber += spec->absorber ? spec->min_width : spec->preferred_width;
        }
        /* The shared solver assigns proportional shrink remainders by drop
         * rank. Workspace tables assign them in reverse display order. */
        if (available + gap > min && available + gap < base_after_absorber) {
            ok = false;
        } else {
            out->count = (int)count;
            out->needs_hscroll = needs_hscroll;
            for (size_t i = 0; i < count; ++i) {
                out->col_indices[i] = (int)layout[i].col_index;
                out->widths[i] = layout[i].width - gap;
            }
        }
    }
    ush_table_columns_close(columns);
    return ok;
}

void mzt_columns_solve(const mzt_col_table *tbl, mzt_art_mode art_mode,
                       float available_width, float gap, mzt_col_solved *out) {
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (tbl == NULL || tbl->count <= 0 || tbl->count > MZT_MAX_TABLE_COLS) return;
    if (solve_pixel_columns(tbl, art_mode, available_width, gap, out)) return;

    int vis[MZT_MAX_TABLE_COLS];
    int vis_count = 0;
    for (int i = 0; i < tbl->count && vis_count < MZT_MAX_TABLE_COLS; ++i) {
        const mzt_col_spec *c = &tbl->cols[i];
        if (column_visible(c, art_mode)) {
            vis[vis_count++] = i;
        }
    }
    if (vis_count == 0) return;

    /* Build ordered droppable list: HideEarly first in drop_order, then Normal in drop_order. */
    int droppable[MZT_MAX_TABLE_COLS * 2];
    int drop_count = 0;
    static const mzt_col_priority prio_phases[2] = {MZT_COL_HIDE_EARLY, MZT_COL_NORMAL};
    for (int ph = 0; ph < 2; ++ph) {
        mzt_col_priority target_prio = prio_phases[ph];
        for (int d = 0; d < tbl->drop_order_count; ++d) {
            int idx = mzt_col_table_find_key(tbl, tbl->drop_order[d]);
            if (idx >= 0 && tbl->cols[idx].priority == target_prio &&
                int_array_contains(vis, vis_count, idx) &&
                !int_array_contains(droppable, drop_count, idx)) {
                droppable[drop_count++] = idx;
            }
        }
        for (int i = vis_count - 1; i >= 0; --i) {
            int idx = vis[i];
            if (tbl->cols[idx].priority == target_prio &&
                !int_array_contains(droppable, drop_count, idx)) {
                droppable[drop_count++] = idx;
            }
        }
    }

    float avail = available_width;
    if (avail <= 0.0f) {
        avail = 0.0f;
        for (int i = 0; i < vis_count; ++i) {
            avail += col_base(&tbl->cols[vis[i]]);
        }
        if (vis_count > 1) avail += gap * (float)(vis_count - 1);
    }

    while (vis_count > 1) {
        float gaps_total = gap * (float)(vis_count - 1);
        float avail_net = avail - gaps_total;
        if (avail_net < 60.0f) avail_net = 60.0f;
        if (fits_without_hiding(tbl, vis, vis_count, avail_net)) {
            break;
        }
        int drop_idx = -1;
        for (int d = 0; d < drop_count; ++d) {
            if (int_array_contains(vis, vis_count, droppable[d])) {
                drop_idx = droppable[d];
                break;
            }
        }
        if (drop_idx < 0) break;
        int w = 0;
        for (int i = 0; i < vis_count; ++i) {
            if (vis[i] != drop_idx) vis[w++] = vis[i];
        }
        vis_count = w;
    }

    /* Compute widths matching Qt ResponsiveColumnLayout::computeWidths. */
    float gaps_total = vis_count > 1 ? gap * (float)(vis_count - 1) : 0.0f;
    float avail_net = avail - gaps_total;
    if (avail_net < 1.0f) avail_net = 1.0f;

    float base_total = 0.0f;
    float min_total = 0.0f;
    int abs_pos = -1;
    for (int i = 0; i < vis_count; ++i) {
        const mzt_col_spec *c = &tbl->cols[vis[i]];
        base_total += col_base(c);
        min_total += col_min(c);
        if (c->absorber) abs_pos = i;
    }

    out->count = vis_count;
    out->needs_hscroll = (min_total > avail_net + 0.5f);
    for (int i = 0; i < vis_count; ++i) {
        out->col_indices[i] = vis[i];
        out->widths[i] = col_base(&tbl->cols[vis[i]]);
    }

    float target = avail_net > min_total ? avail_net : min_total;
    if (base_total <= target) {
        float extra = target - base_total;
        if (abs_pos >= 0) {
            out->widths[abs_pos] += extra;
        } else if (vis_count > 0) {
            out->widths[vis_count - 1] += extra;
        }
    } else {
        float cur_total = base_total;
        if (abs_pos >= 0) {
            float abs_min = col_min(&tbl->cols[vis[abs_pos]]);
            float shrink = cur_total - target;
            float max_shrink = out->widths[abs_pos] - abs_min;
            if (shrink > max_shrink) shrink = max_shrink;
            if (shrink > 0.0f) {
                out->widths[abs_pos] -= shrink;
                cur_total -= shrink;
            }
        }
        if (cur_total > target + 0.01f) {
            float excess = cur_total - target;
            float total_shrinkable = 0.0f;
            for (int i = 0; i < vis_count; ++i) {
                float s = out->widths[i] - col_min(&tbl->cols[vis[i]]);
                if (s > 0.0f) total_shrinkable += s;
            }
            if (total_shrinkable <= 0.01f || excess >= total_shrinkable) {
                for (int i = 0; i < vis_count; ++i) {
                    out->widths[i] = col_min(&tbl->cols[vis[i]]);
                }
            } else {
                float rem = excess;
                for (int i = 0; i < vis_count && rem > 0.0f; ++i) {
                    float s = out->widths[i] - col_min(&tbl->cols[vis[i]]);
                    if (s <= 0.0f) continue;
                    float cut = floorf((excess * s) / total_shrinkable);
                    if (cut > s) cut = s;
                    if (cut > rem) cut = rem;
                    out->widths[i] -= cut;
                    rem -= cut;
                }
                for (int pass = 0; pass < 2 && rem >= 1.0f; ++pass) {
                    for (int i = vis_count - 1; i >= 0 && rem >= 1.0f; --i) {
                        float mn = col_min(&tbl->cols[vis[i]]);
                        if (out->widths[i] - 1.0f >= mn) {
                            out->widths[i] -= 1.0f;
                            rem -= 1.0f;
                        }
                    }
                }
            }
        }
    }

    for (int i = 0; i < vis_count; ++i) {
        out->widths[i] = floorf(out->widths[i] + 0.5f);
        float mn = col_min(&tbl->cols[vis[i]]);
        if (out->widths[i] < mn) out->widths[i] = mn;
    }
}

static bool add_fixed_column(ush_table_columns *columns, float width, const char *key) {
    return ush_table_columns_add(columns, &(ush_table_col_spec){
        .key = key, .preferred_width = width, .min_width = width,
        .priority = GISHUR_TRACK_KEEP, .visible = true,
    }) == USH_OK;
}

static bool resize_pixel_pair(float left, float right, float left_min, float right_min,
                              float delta, float *out_left, float *out_right) {
    if (!pixel_width(left) || !pixel_width(right) || !pixel_width(left_min) || !pixel_width(right_min) ||
        left < left_min || right < right_min || !isfinite(delta)) return false;
    ush_table_columns *columns = NULL;
    if (ush_table_columns_open(&columns) != USH_OK) return false;
    bool ok = ush_table_columns_add(columns, &(ush_table_col_spec){
        .key = "left", .preferred_width = left, .min_width = left_min,
        .priority = GISHUR_TRACK_KEEP, .visible = true,
    }) == USH_OK && ush_table_columns_add(columns, &(ush_table_col_spec){
        .key = "right", .preferred_width = right, .min_width = right_min,
        .priority = GISHUR_TRACK_KEEP, .visible = true,
    }) == USH_OK && ush_table_columns_solve(columns, left + right, 0.0f, NULL) == USH_OK;
    /* Round the requested edge in workspace coordinates before the pair trade. */
    float requested = floorf((left + delta) + 0.5f);
    if (ok) ok = ush_table_columns_resize_pair(columns, 0, requested - left, NULL) == USH_OK;
    if (ok) {
        const ush_table_col_layout *layout = ush_table_columns_solved(columns, NULL);
        *out_left = layout[0].width;
        *out_right = layout[1].width;
    }
    ush_table_columns_close(columns);
    return ok;
}

bool mzt_columns_trade_resize(mzt_col_table *tbl, mzt_col_solved *solved,
                              int vis_pos, float delta_px) {
    if (tbl == NULL || solved == NULL) return false;
    /* Right edge of the last visible column is locked (no neighbor to trade with). */
    if (vis_pos < 0 || vis_pos + 1 >= solved->count) return false;
    int left_idx = solved->col_indices[vis_pos];
    int right_idx = solved->col_indices[vis_pos + 1];
    if (left_idx < 0 || left_idx >= tbl->count || right_idx < 0 || right_idx >= tbl->count) {
        return false;
    }

    float left_old = solved->widths[vis_pos];
    float right_old = solved->widths[vis_pos + 1];
    float pair_total = left_old + right_old;
    float left_min = col_min(&tbl->cols[left_idx]);
    float right_min = col_min(&tbl->cols[right_idx]);

    float new_left, new_right;
    if (!resize_pixel_pair(left_old, right_old, left_min, right_min, delta_px, &new_left, &new_right)) {
        float max_left = pair_total - right_min;
        if (max_left < left_min) max_left = left_min;

        new_left = left_old + delta_px;
        if (new_left < left_min) new_left = left_min;
        if (new_left > max_left) new_left = max_left;
        new_left = floorf(new_left + 0.5f);
        if (new_left < left_min) new_left = left_min;
        if (new_left > max_left) new_left = max_left;

        new_right = pair_total - new_left;
        if (new_right < right_min) {
            new_right = right_min;
            new_left = pair_total - new_right;
        }

    }

    bool changed = (fabsf(new_left - left_old) > 0.1f || fabsf(new_right - right_old) > 0.1f);
    solved->widths[vis_pos] = new_left;
    solved->widths[vis_pos + 1] = new_right;

    /* Persist both neighbors' baselines so ResponsiveColumnLayout preserves the trade. */
    tbl->cols[left_idx].baseline_width = new_left;
    tbl->cols[right_idx].baseline_width = new_right;
    return changed;
}

static bool hit_pixel_grip(const float col_x[], const float col_w[], int count, float mx, int *out) {
    if (!pixel_width(col_x[0]) || !isfinite(mx) || fabsf(mx) > 65536.0f) return false;
    float next_x = col_x[0];
    for (int i = 0; i < count; ++i) {
        if (col_x[i] != next_x || !pixel_width(col_w[i]) || col_w[i] < 1.0f) return false;
        next_x += col_w[i] + 6.0f;
    }
    ush_table_columns *columns = NULL;
    if (ush_table_columns_open(&columns) != USH_OK) return false;
    bool ok = true;
    for (int i = 0; ok && i < count; ++i) {
        ok = add_fixed_column(columns, col_w[i], "column");
    }
    if (ok) ok = ush_table_columns_solve(columns, next_x - col_x[0] - 6.0f, 6.0f, NULL) == USH_OK;
    if (ok) {
        size_t hit;
        *out = ush_table_columns_hit_grip(columns, MZT_COL_HANDLE_GRIP_PX, mx - col_x[0], &hit) ? (int)hit : -1;
    }
    ush_table_columns_close(columns);
    return ok;
}

int mzt_columns_hit_handle(const float col_x[], const float col_w[], int count, float mx) {
    if (col_x == NULL || col_w == NULL || count <= 1) return -1;
    int best = -1;
    if (hit_pixel_grip(col_x, col_w, count, mx, &best)) return best;
    float best_dist = (float)MZT_COL_HANDLE_GRIP_PX;
    /* Last visible column has no handle (locked right edge). */
    for (int i = 0; i < count - 1; ++i) {
        float edge = col_x[i] + col_w[i] + 3.0f;
        float d = fabsf(mx - edge);
        if (d <= best_dist) {
            best_dist = d;
            best = i;
        }
    }
    return best;
}

const char *mzt_col_priority_name(mzt_col_priority prio) {
    switch (prio) {
    case MZT_COL_KEEP:       return "keep";
    case MZT_COL_HIDE_EARLY: return "hide-early";
    default:                 return "normal";
    }
}

bool mzt_col_priority_from_name(const char *s, mzt_col_priority *out) {
    if (s == NULL || out == NULL) return false;
    if (strcasecmp(s, "keep") == 0) { *out = MZT_COL_KEEP; return true; }
    if (strcasecmp(s, "normal") == 0) { *out = MZT_COL_NORMAL; return true; }
    if (strcasecmp(s, "hide-early") == 0 || strcasecmp(s, "hideEarly") == 0 ||
        strcasecmp(s, "hide_early") == 0) {
        *out = MZT_COL_HIDE_EARLY;
        return true;
    }
    return false;
}

const char *mzt_art_mode_name(mzt_art_mode mode) {
    switch (mode) {
    case MZT_ART_INLINE: return "inline";
    case MZT_ART_BOTH:   return "both";
    default:             return "separate";
    }
}

bool mzt_art_mode_from_name(const char *s, mzt_art_mode *out) {
    if (s == NULL || out == NULL) return false;
    if (strcasecmp(s, "separate") == 0) { *out = MZT_ART_SEPARATE; return true; }
    if (strcasecmp(s, "inline") == 0) { *out = MZT_ART_INLINE; return true; }
    if (strcasecmp(s, "both") == 0) { *out = MZT_ART_BOTH; return true; }
    return false;
}

const char *mzt_art_fit_name(mzt_art_fit fit) {
    switch (fit) {
    case MZT_ART_FILL_CELL:   return "fill-cell";
    case MZT_ART_FILL_WIDTH:  return "fill-width";
    case MZT_ART_FILL_HEIGHT: return "fill-height";
    default:                  return "fit";
    }
}

const char *mzt_art_fit_label(mzt_art_fit fit) {
    switch (fit) {
    case MZT_ART_FILL_CELL:   return "Fill cell (crop)";
    case MZT_ART_FILL_WIDTH:  return "Fill width";
    case MZT_ART_FILL_HEIGHT: return "Fill height";
    default:                  return "Fit inside cell";
    }
}

bool mzt_art_fit_from_name(const char *s, mzt_art_fit *out) {
    if (s == NULL || out == NULL) return false;
    if (strcasecmp(s, "fit") == 0) { *out = MZT_ART_FIT; return true; }
    if (strcasecmp(s, "fill-cell") == 0 || strcasecmp(s, "fillCell") == 0 ||
        strcasecmp(s, "fill_cell") == 0 || strcasecmp(s, "crop") == 0) {
        *out = MZT_ART_FILL_CELL;
        return true;
    }
    if (strcasecmp(s, "fill-width") == 0 || strcasecmp(s, "fillWidth") == 0 ||
        strcasecmp(s, "fill_width") == 0) {
        *out = MZT_ART_FILL_WIDTH;
        return true;
    }
    if (strcasecmp(s, "fill-height") == 0 || strcasecmp(s, "fillHeight") == 0 ||
        strcasecmp(s, "fill_height") == 0) {
        *out = MZT_ART_FILL_HEIGHT;
        return true;
    }
    return false;
}
