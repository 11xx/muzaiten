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
    if (a->count != b->count || a->drop_order_count != b->drop_order_count) return false;
    for (int i = 0; i < a->drop_order_count; ++i) {
        if (strcmp(a->drop_order[i], b->drop_order[i]) != 0) return false;
    }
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

bool mzt_col_table_swap(mzt_col_table *tbl, int idx_a, int idx_b) {
    if (tbl == NULL || idx_a < 0 || idx_b < 0 || idx_a >= tbl->count || idx_b >= tbl->count || idx_a == idx_b) {
        return false;
    }
    mzt_col_spec tmp = tbl->cols[idx_a];
    tbl->cols[idx_a] = tbl->cols[idx_b];
    tbl->cols[idx_b] = tmp;
    return true;
}

bool mzt_col_table_move(mzt_col_table *tbl, int from_idx, int to_idx) {
    if (tbl == NULL || from_idx < 0 || to_idx < 0 ||
        from_idx >= tbl->count || to_idx >= tbl->count || from_idx == to_idx) {
        return false;
    }
    mzt_col_spec moved = tbl->cols[from_idx];
    if (from_idx < to_idx) {
        for (int i = from_idx; i < to_idx; ++i) {
            tbl->cols[i] = tbl->cols[i + 1];
        }
    } else {
        for (int i = from_idx; i > to_idx; --i) {
            tbl->cols[i] = tbl->cols[i - 1];
        }
    }
    tbl->cols[to_idx] = moved;
    return true;
}

enum { MZT_COL_ROLE_COVER = 1U };

static gishur_track_priority column_priority(mzt_col_priority priority) {
    switch (priority) {
    case MZT_COL_KEEP: return GISHUR_TRACK_KEEP;
    case MZT_COL_HIDE_EARLY: return GISHUR_TRACK_HIDE_EARLY;
    case MZT_COL_NORMAL: return GISHUR_TRACK_NORMAL;
    }
    return GISHUR_TRACK_NORMAL;
}

void mzt_columns_solve(const mzt_col_table *tbl, mzt_art_mode art_mode,
                       float available_width, float gap, mzt_col_solved *out) {
    if (out == NULL) return;
    *out = (mzt_col_solved){0};
    if (tbl == NULL || tbl->count <= 0 || tbl->count > MZT_MAX_TABLE_COLS) return;

    ush_table_col_item items[MZT_MAX_TABLE_COLS];
    for (int i = 0; i < tbl->count; ++i) {
        const mzt_col_spec *col = &tbl->cols[i];
        items[i] = (ush_table_col_item){
            .preferred_width = fmaxf(0.0f, col->baseline_width),
            .min_width = fmaxf(0.0f, col->min_width),
            .priority = column_priority(col->priority),
            .drop_rank = UINT32_MAX,
            .role_mask = col->kind == MZT_CK_COVER ? MZT_COL_ROLE_COVER : 0U,
            .absorber = col->absorber,
            .visible = col->visible,
            .mandatory = col->kind == MZT_CK_TITLE,
        };
    }
    for (int rank = 0; rank < tbl->drop_order_count; ++rank) {
        int index = mzt_col_table_find_key(tbl, tbl->drop_order[rank]);
        if (index >= 0 && items[index].drop_rank == UINT32_MAX) {
            items[index].drop_rank = (uint32_t)rank;
        }
    }

    ush_table_solve_policy policy = ush_table_solve_policy_default();
    if (art_mode == MZT_ART_INLINE) policy.suppress_roles = MZT_COL_ROLE_COVER;
    ush_table_col_layout layouts[MZT_MAX_TABLE_COLS];
    size_t count = 0U;
    if (ush_table_columns_solve_values(items, (size_t)tbl->count, fmaxf(0.0f, available_width),
                                       gap, &policy, layouts, MZT_MAX_TABLE_COLS, &count,
                                       &out->needs_hscroll) != USH_OK) return;
    out->count = (int)count;
    for (size_t i = 0U; i < count; ++i) {
        out->col_indices[i] = (int)layouts[i].col_index;
        out->widths[i] = layouts[i].width;
    }
}

bool mzt_columns_trade_resize(mzt_col_table *tbl, mzt_col_solved *solved,
                              int vis_pos, float delta_px) {
    if (tbl == NULL || solved == NULL || solved->count > MZT_MAX_TABLE_COLS ||
        solved->count < 2 || vis_pos < 0 || vis_pos >= solved->count - 1) return false;
    int left = solved->col_indices[vis_pos];
    int right = solved->col_indices[vis_pos + 1];
    if (left < 0 || left >= tbl->count || right < 0 || right >= tbl->count || left == right) {
        return false;
    }

    ush_table_col_item items[2] = {
        {.min_width = tbl->cols[left].min_width},
        {.min_width = tbl->cols[right].min_width},
    };
    ush_table_col_layout layouts[2] = {
        {.col_index = 0U, .width = solved->widths[vis_pos]},
        {.col_index = 1U, .width = solved->widths[vis_pos + 1]},
    };
    bool changed;
    if (ush_table_columns_trade_pair_values(items, 2U, layouts, 2U, 0U,
                                            delta_px, NULL, &changed) != USH_OK) return false;
    solved->widths[vis_pos] = tbl->cols[left].baseline_width = items[0].preferred_width;
    solved->widths[vis_pos + 1] = tbl->cols[right].baseline_width = items[1].preferred_width;
    return changed;
}

int mzt_columns_hit_handle(const float col_x[], const float col_w[], int count, float mx) {
    if (col_x == NULL || col_w == NULL || count <= 1 || count > MZT_MAX_TABLE_COLS) return -1;
    ush_table_col_layout layouts[MZT_MAX_TABLE_COLS];
    for (int i = 0; i < count; ++i) {
        layouts[i] = (ush_table_col_layout){.x = col_x[i], .width = col_w[i]};
    }
    size_t pos;
    return ush_table_columns_hit_grip_layouts(layouts, (size_t)count, 6.0f, MZT_COL_HANDLE_GRIP_PX, mx, &pos)
        ? (int)pos : -1;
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
