#ifndef MUZAITEN_UI_CATALOG_H
#define MUZAITEN_UI_CATALOG_H

#include "ipc.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum {
    MZT_CAT_MAX_TRACKS = 512,
    MZT_CAT_MAX_FACETS = 256,
    MZT_CAT_MAX_ALBUMS = 128,
};

typedef enum mzt_sidebar_tab {
    MZT_SIDEBAR_ARTISTS = 0,
    MZT_SIDEBAR_GENRES,
    MZT_SIDEBAR_YEARS,
} mzt_sidebar_tab;

typedef struct mzt_cat_track {
    int queue_index; /* >= 0 if present in active queue, else -1 */
    int track_number;
    char title[192];
    char artist[128];
    char album[128];
    char album_artist[128];
    char genre[48];
    char year[16];
    char release_date[16]; /* YYYY-MM-DD */
    char format[64];
    char codec_summary[64]; /* e.g. "FLAC · 96 kHz · 2840k" */
    char file_size[24];     /* e.g. "34.8 MB" */
    char source[48];
    char path[512];
    char parent_dir[512];
    char occurrence_id[128];
    char artwork_key[96];
    char preference[16];
    double duration_sec;
    int rating; /* 0 = unrated, 10..100 in 10-point half-star steps (90 = 4.5 stars, 100 = 5.0 stars) */
} mzt_cat_track;

typedef struct mzt_cat_facet {
    char label[128];
    char selection_key[192];
    int count; /* album count in Artists mode, track count in Genres/Years */
} mzt_cat_facet;

typedef struct mzt_cat_album {
    char album[128];
    char selection_key[192];
    char artist[128];
    char year[16];
    char release_date[16];
    char sample_path[512];
    char representative_dir[512];
    char artwork_token[96];
    char edition_badge[32];
    int track_count;
    int avg_rating; /* 0 = unrated, 10..100 */
    bool has_duplicate_title;
} mzt_cat_album;

typedef struct mzt_catalog {
    mzt_cat_track tracks[MZT_CAT_MAX_TRACKS];
    int track_count;

    /* Per-title rating overrides (0..100) so interactive half-star ratings persist across frames */
    char rated_titles[64][192];
    int rated_values[64];
    int rated_count;

    /* Derived alphabetical sidebar facets and filtered albums/tracks */
    mzt_cat_facet facets[MZT_CAT_MAX_FACETS];
    int facet_count;

    mzt_cat_album albums[MZT_CAT_MAX_ALBUMS];
    int album_count;

    int filtered_indices[MZT_CAT_MAX_TRACKS];
    int filtered_count;
} mzt_catalog;

static inline void cat_copy(char *dst, size_t cap, const char *src) {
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

static inline void cat_format_bytes(int64_t bytes, char out[24]) {
    if (bytes <= 0) {
        cat_copy(out, 24U, "");
        return;
    }
    if (bytes < 1024) {
        snprintf(out, 24U, "%lld B", (long long)bytes);
    } else if (bytes < 1024LL * 1024LL) {
        snprintf(out, 24U, "%.1f KB", (double)bytes / 1024.0);
    } else if (bytes < 1024LL * 1024LL * 1024LL) {
        snprintf(out, 24U, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else {
        snprintf(out, 24U, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    }
}

static inline void cat_format_live_audio(const mzt_track *src, char fmt_out[64], char codec_out[64]) {
    const char *codec = src->codec[0] != '\0' ? src->codec : "Audio";
    if (src->sample_rate_hz > 0 && src->bit_depth > 0) {
        snprintf(fmt_out, 64U, "%s · %.1f kHz · %d-bit",
                 codec, (double)src->sample_rate_hz / 1000.0, src->bit_depth);
    } else if (src->sample_rate_hz > 0) {
        snprintf(fmt_out, 64U, "%s · %.1f kHz", codec, (double)src->sample_rate_hz / 1000.0);
    } else {
        cat_copy(fmt_out, 64U, codec);
    }

    if (src->sample_rate_hz > 0 && src->bitrate_kbps > 0) {
        snprintf(codec_out, 64U, "%s · %.1f kHz · %dk",
                 codec, (double)src->sample_rate_hz / 1000.0, src->bitrate_kbps);
    } else if (src->bitrate_kbps > 0) {
        snprintf(codec_out, 64U, "%s · %dk", codec, src->bitrate_kbps);
    } else {
        cat_copy(codec_out, 64U, fmt_out);
    }
}

static inline void cat_infer_meta(const char *artist, const char *album, const char *title,
                                  const char *path, int idx,
                                  char genre_out[48], char year_out[16], char date_out[16],
                                  char fmt_out[64], char codec_out[64], char size_out[24],
                                  char src_out[48], int *def_rating, int *def_track_no) {
    const char *g = "Jazz";
    const char *y = "1959";
    const char *dt = "1959-08-17";
    int r = 80; /* 4.0 stars */
    int tn = (idx % 9) + 1;
    if (album != NULL) {
        if (strstr(album, "Kind of Blue") != NULL) { g = "Modal Jazz"; y = "1959"; dt = "1959-08-17"; r = (idx % 3 == 1) ? 90 : 100; }
        else if (strstr(album, "Giant Steps") != NULL) { g = "Hard Bop"; y = "1960"; dt = "1960-01-27"; r = 100; }
        else if (strstr(album, "Time Out") != NULL) { g = "Cool Jazz"; y = "1959"; dt = "1959-12-14"; r = 90; }
        else if (strstr(album, "Somethin") != NULL) { g = "Hard Bop"; y = "1958"; dt = "1958-08-01"; r = 80; }
        else if (strstr(album, "Maiden Voyage") != NULL) { g = "Post-Bop"; y = "1965"; dt = "1965-05-01"; r = 100; }
        else if (strstr(album, "Waltz for Debby") != NULL) { g = "Piano Trio"; y = "1961"; dt = "1961-06-25"; r = 90; }
        else if (strstr(album, "Moanin") != NULL) { g = "Hard Bop"; y = "1958"; dt = "1958-10-30"; r = 0; }
        else if (strstr(album, "Abstract Truth") != NULL) { g = "Post-Bop"; y = "1961"; dt = "1961-08-01"; r = 80; }
        else if (strstr(album, "Duke") != NULL) { g = "Swing / Bop"; y = "1963"; dt = "1963-02-01"; r = 0; }
        else if (strstr(album, "Head Hunters") != NULL) { g = "Jazz Fusion"; y = "1973"; dt = "1973-10-13"; r = 100; }
        else if (strstr(album, "Mingus Ah Um") != NULL) { g = "Post-Bop"; y = "1959"; dt = "1959-09-14"; r = 90; }
        else if (strstr(album, "Speak No Evil") != NULL) { g = "Post-Bop"; y = "1966"; dt = "1966-06-01"; r = 0; }
        else if (artist != NULL && strstr(artist, "Davis") != NULL) { g = "Modal Jazz"; y = "1959"; dt = "1959-08-17"; r = 100; }
    }
    if (title != NULL && strcmp(title, "Blue in Green") == 0) {
        r = 90; /* 4.5 stars */
    } else if (title != NULL && strcmp(title, "All Blues") == 0) {
        r = 0;
    }
    cat_copy(genre_out, 48U, g);
    cat_copy(year_out, 16U, y);
    cat_copy(date_out, 16U, dt);
    if (path != NULL && (strstr(path, ".wav") != NULL || strstr(path, ".WAV") != NULL)) {
        cat_copy(fmt_out, 64U, "WAV · 44.1 kHz · 16-bit");
        cat_copy(codec_out, 64U, "WAV · 44.1 kHz · 1411k");
        snprintf(size_out, 24U, "%.1f MB", 18.4 + (double)(idx % 7) * 4.2);
    } else {
        cat_copy(fmt_out, 64U, "FLAC · 96 kHz · 24-bit");
        cat_copy(codec_out, 64U, "FLAC · 96 kHz · 2840k");
        snprintf(size_out, 24U, "%.1f MB", 24.6 + (double)(idx % 6) * 5.1);
    }
    cat_copy(src_out, 48U, "Local Library");
    if (def_rating != NULL) *def_rating = r;
    if (def_track_no != NULL) *def_track_no = tn;
}

static inline int cat_lookup_rating(const mzt_catalog *cat, const char *title, int fallback) {
    if (cat == NULL || title == NULL || title[0] == '\0') return fallback;
    for (int i = 0; i < cat->rated_count; ++i) {
        if (strcmp(cat->rated_titles[i], title) == 0) return cat->rated_values[i];
    }
    return fallback;
}

static inline void cat_set_rating(mzt_catalog *cat, const char *title, int rating0to100) {
    if (cat == NULL || title == NULL || title[0] == '\0') return;
    if (rating0to100 < 0) rating0to100 = 0;
    if (rating0to100 > 100) rating0to100 = 100;
    /* Normalize to 10-point half-star steps */
    rating0to100 = ((rating0to100 + 5) / 10) * 10;
    for (int i = 0; i < cat->rated_count; ++i) {
        if (strcmp(cat->rated_titles[i], title) == 0) {
            cat->rated_values[i] = rating0to100;
            return;
        }
    }
    if (cat->rated_count < 64) {
        cat_copy(cat->rated_titles[cat->rated_count], 192U, title);
        cat->rated_values[cat->rated_count] = rating0to100;
        cat->rated_count++;
    }
}

static inline bool str_contains_ci(const char *hay, const char *needle) {
    if (needle == NULL || needle[0] == '\0') return true;
    if (hay == NULL || hay[0] == '\0') return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; ++p) {
        size_t i = 0U;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static inline int cat_cmp_facet(const void *a, const void *b) {
    const mzt_cat_facet *fa = (const mzt_cat_facet *)a;
    const mzt_cat_facet *fb = (const mzt_cat_facet *)b;
    return strcasecmp(fa->label, fb->label);
}

static inline int cat_cmp_album_year_desc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    int yr = strcmp(ab->release_date, aa->release_date);
    if (yr != 0) return yr;
    return strcasecmp(aa->album, ab->album);
}

static inline int cat_cmp_album_year_asc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    int yr = strcmp(aa->release_date, ab->release_date);
    if (yr != 0) return yr;
    return strcasecmp(aa->album, ab->album);
}

static inline int cat_cmp_album_title_asc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    return strcasecmp(aa->album, ab->album);
}

static inline int cat_cmp_album_title_desc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    return strcasecmp(ab->album, aa->album);
}

static inline int cat_cmp_album_rating_desc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    if (ab->avg_rating != aa->avg_rating) return ab->avg_rating - aa->avg_rating;
    return strcasecmp(aa->album, ab->album);
}

static inline int cat_cmp_album_rating_asc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    if (aa->avg_rating != ab->avg_rating) return aa->avg_rating - ab->avg_rating;
    return strcasecmp(aa->album, ab->album);
}

static inline int cat_cmp_album_tracks_desc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    if (ab->track_count != aa->track_count) return ab->track_count - aa->track_count;
    return strcasecmp(aa->album, ab->album);
}

static inline int cat_cmp_album_tracks_asc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    if (aa->track_count != ab->track_count) return aa->track_count - ab->track_count;
    return strcasecmp(aa->album, ab->album);
}

static inline void cat_sort_albums_by(mzt_catalog *cat, const char *sort_mode, bool desc) {
    if (cat == NULL || cat->album_count <= 1) return;
    int (*cmp)(const void *, const void *) = desc ? cat_cmp_album_year_desc : cat_cmp_album_year_asc;
    if (sort_mode != NULL) {
        if (strcmp(sort_mode, "title") == 0) {
            cmp = desc ? cat_cmp_album_title_desc : cat_cmp_album_title_asc;
        } else if (strcmp(sort_mode, "rating") == 0) {
            cmp = desc ? cat_cmp_album_rating_desc : cat_cmp_album_rating_asc;
        } else if (strcmp(sort_mode, "track_count") == 0) {
            cmp = desc ? cat_cmp_album_tracks_desc : cat_cmp_album_tracks_asc;
        }
    }
    qsort(cat->albums, (size_t)cat->album_count, sizeof(cat->albums[0]), cmp);
}

static inline void cat_extract_year(const char *date_str, char year_out[16]) {
    if (date_str == NULL || date_str[0] == '\0') {
        year_out[0] = '\0';
        return;
    }
    size_t n = strlen(date_str);
    if (n > 4U) n = 4U;
    memcpy(year_out, date_str, n);
    year_out[n] = '\0';
}

static inline void cat_rebuild(mzt_catalog *cat, const mzt_ipc_state *ipc,
                               mzt_sidebar_tab sidebar_tab,
                               const char *selected_facet,
                               const char *selected_album) {
    if (cat == NULL) return;
    cat->track_count = 0;
    cat->facet_count = 0;
    cat->album_count = 0;
    cat->filtered_count = 0;

    /* Live IPC v2 path: populate directly from server library queries without synthetic metadata. */
    if (ipc != NULL && ipc->conn == MZT_CONN_CONNECTED && ipc->protocol_version >= 2 &&
        (ipc->lib_artists_loaded || ipc->lib_albums_loaded || ipc->lib_tracks_loaded)) {
        size_t nf = ipc->lib_artist_count;
        if (nf > (size_t)MZT_CAT_MAX_FACETS) nf = (size_t)MZT_CAT_MAX_FACETS;
        for (size_t i = 0U; i < nf; ++i) {
            mzt_cat_facet *df = &cat->facets[cat->facet_count++];
            memset(df, 0, sizeof(*df));
            cat_copy(df->label, sizeof(df->label), ipc->lib_artists[i].name);
            cat_copy(df->selection_key, sizeof(df->selection_key), ipc->lib_artists[i].selection_key);
            df->count = ipc->lib_artists[i].album_count;
        }

        size_t na = ipc->lib_album_count;
        if (na > (size_t)MZT_CAT_MAX_ALBUMS) na = (size_t)MZT_CAT_MAX_ALBUMS;
        for (size_t i = 0U; i < na; ++i) {
            const mzt_lib_album *sa = &ipc->lib_albums[i];
            mzt_cat_album *da = &cat->albums[cat->album_count++];
            memset(da, 0, sizeof(*da));
            cat_copy(da->album, sizeof(da->album), sa->title[0] ? sa->title : "Unknown Album");
            cat_copy(da->selection_key, sizeof(da->selection_key),
                     sa->selection_key[0] ? sa->selection_key : da->album);
            cat_copy(da->artist, sizeof(da->artist),
                     sa->album_artist[0] ? sa->album_artist : "Unknown Artist");
            const char *dt = sa->date[0] ? sa->date : sa->original_date;
            cat_copy(da->release_date, sizeof(da->release_date), dt);
            cat_extract_year(dt, da->year);
            cat_copy(da->sample_path, sizeof(da->sample_path), sa->representative_path);
            cat_copy(da->representative_dir, sizeof(da->representative_dir), sa->representative_dir);
            cat_copy(da->artwork_token, sizeof(da->artwork_token), sa->artwork_token);
            da->track_count = sa->track_count;
            if (sa->effective_rating >= 0) {
                da->avg_rating = sa->effective_rating;
            } else if (sa->average_rating >= 0) {
                da->avg_rating = sa->average_rating;
            } else {
                da->avg_rating = 0;
            }
        }

        for (int a = 0; a < cat->album_count; ++a) {
            for (int b = a + 1; b < cat->album_count; ++b) {
                if (strcasecmp(cat->albums[a].album, cat->albums[b].album) == 0) {
                    cat->albums[a].has_duplicate_title = true;
                    cat->albums[b].has_duplicate_title = true;
                    snprintf(cat->albums[a].edition_badge, sizeof(cat->albums[a].edition_badge),
                             "%d tracks", cat->albums[a].track_count);
                    snprintf(cat->albums[b].edition_badge, sizeof(cat->albums[b].edition_badge),
                             "%d tracks", cat->albums[b].track_count);
                }
            }
        }

        size_t nt = ipc->lib_track_count;
        if (nt > (size_t)MZT_CAT_MAX_TRACKS) nt = (size_t)MZT_CAT_MAX_TRACKS;
        for (size_t i = 0U; i < nt; ++i) {
            const mzt_track *st = &ipc->lib_tracks[i];
            int idx = cat->track_count++;
            mzt_cat_track *dt = &cat->tracks[idx];
            memset(dt, 0, sizeof(*dt));
            dt->queue_index = -1;
            for (size_t q = 0U; q < ipc->queue_count; ++q) {
                if (st->path[0] != '\0' && strcmp(ipc->queue_items[q].path, st->path) == 0) {
                    dt->queue_index = ipc->queue_items[q].index;
                    cat_copy(dt->occurrence_id, sizeof(dt->occurrence_id), ipc->queue_items[q].occurrence_id);
                    break;
                }
            }
            dt->track_number = st->track_number > 0 ? st->track_number : (int)i + 1;
            cat_copy(dt->title, sizeof(dt->title), st->title[0] ? st->title : "Untitled Track");
            cat_copy(dt->artist, sizeof(dt->artist), st->artist[0] ? st->artist : "Unknown Artist");
            cat_copy(dt->album, sizeof(dt->album), st->album[0] ? st->album : "Unknown Album");
            cat_copy(dt->album_artist, sizeof(dt->album_artist),
                     st->album_artist[0] ? st->album_artist : dt->artist);
            cat_copy(dt->release_date, sizeof(dt->release_date), st->date);
            cat_extract_year(st->date, dt->year);
            cat_format_live_audio(st, dt->format, dt->codec_summary);
            cat_format_bytes(st->file_size, dt->file_size);
            cat_copy(dt->source, sizeof(dt->source), "Local Library");
            cat_copy(dt->path, sizeof(dt->path), st->path);
            cat_copy(dt->parent_dir, sizeof(dt->parent_dir), st->parent_dir);
            cat_copy(dt->artwork_key, sizeof(dt->artwork_key), st->artwork_key);
            cat_copy(dt->preference, sizeof(dt->preference), st->preference);
            dt->duration_sec = st->duration_sec;
            int base_r = st->effective_rating >= 0 ? st->effective_rating : 0;
            dt->rating = cat_lookup_rating(cat, dt->title, base_r);
            cat->filtered_indices[cat->filtered_count++] = idx;
        }
        return;
    }

    if (ipc != NULL && ipc->queue_count > 0U) {
        size_t n = ipc->queue_count;
        if (n > (size_t)MZT_CAT_MAX_TRACKS) n = (size_t)MZT_CAT_MAX_TRACKS;
        for (size_t i = 0U; i < n; ++i) {
            const mzt_track *src = &ipc->queue_items[i];
            mzt_cat_track *dst = &cat->tracks[cat->track_count++];
            memset(dst, 0, sizeof(*dst));
            dst->queue_index = src->index;
            cat_copy(dst->title, sizeof(dst->title), src->title[0] ? src->title : "Untitled Track");
            cat_copy(dst->artist, sizeof(dst->artist), src->artist[0] ? src->artist : "Unknown Artist");
            cat_copy(dst->album, sizeof(dst->album), src->album[0] ? src->album : "Unknown Album");
            cat_copy(dst->album_artist, sizeof(dst->album_artist), dst->artist);
            cat_copy(dst->path, sizeof(dst->path), src->path);
            cat_copy(dst->occurrence_id, sizeof(dst->occurrence_id), src->occurrence_id);
            dst->duration_sec = src->duration_sec;
            int def_r = 80;
            int def_tn = (int)i + 1;
            cat_infer_meta(dst->artist, dst->album, dst->title, dst->path, (int)i,
                           dst->genre, dst->year, dst->release_date, dst->format,
                           dst->codec_summary, dst->file_size, dst->source, &def_r, &def_tn);
            dst->track_number = def_tn;
            dst->rating = cat_lookup_rating(cat, dst->title, def_r);
        }
    } else if (ipc == NULL || ipc->conn == MZT_CONN_DEMO) {
        static const struct {
            const char *title;
            const char *artist;
            const char *album;
            double dur;
        } fallback_lib[] = {
            {"So What", "Miles Davis", "Kind of Blue", 562.0},
            {"Freddie Freeloader", "Miles Davis", "Kind of Blue", 589.0},
            {"Blue in Green", "Miles Davis", "Kind of Blue", 337.0},
            {"All Blues", "Miles Davis", "Kind of Blue", 693.0},
            {"Flamenco Sketches", "Miles Davis", "Kind of Blue", 566.0},
            {"Naima", "John Coltrane", "Giant Steps", 261.0},
            {"Giant Steps", "John Coltrane", "Giant Steps", 283.0},
            {"Take Five", "Dave Brubeck Quartet", "Time Out", 324.0},
            {"Blue Rondo a la Turk", "Dave Brubeck Quartet", "Time Out", 404.0},
            {"Autumn Leaves", "Cannonball Adderley", "Somethin' Else", 659.0},
            {"Maiden Voyage", "Herbie Hancock", "Maiden Voyage", 473.0},
            {"Dolphin Dance", "Herbie Hancock", "Maiden Voyage", 556.0},
            {"Waltz for Debby", "Bill Evans Trio", "Waltz for Debby", 418.0},
            {"Moanin'", "Art Blakey & The Jazz Messengers", "Moanin'", 575.0},
            {"Stolen Moments", "Oliver Nelson", "The Blues and the Abstract Truth", 527.0},
            {"In a Sentimental Mood", "Duke Ellington & John Coltrane", "Duke & Trane", 256.0},
            {"Better Git It in Your Soul", "Charles Mingus", "Mingus Ah Um", 442.0},
            {"Witch Hunt", "Wayne Shorter", "Speak No Evil", 487.0},
        };
        const int n = (int)(sizeof(fallback_lib) / sizeof(fallback_lib[0]));
        for (int i = 0; i < n && cat->track_count < MZT_CAT_MAX_TRACKS; ++i) {
            mzt_cat_track *dst = &cat->tracks[cat->track_count++];
            memset(dst, 0, sizeof(*dst));
            dst->queue_index = i;
            cat_copy(dst->title, sizeof(dst->title), fallback_lib[i].title);
            cat_copy(dst->artist, sizeof(dst->artist), fallback_lib[i].artist);
            cat_copy(dst->album, sizeof(dst->album), fallback_lib[i].album);
            cat_copy(dst->album_artist, sizeof(dst->album_artist), fallback_lib[i].artist);
            snprintf(dst->path, sizeof(dst->path), "/music/jazz/%s/%02d - %s.flac",
                     fallback_lib[i].album, i + 1, fallback_lib[i].title);
            snprintf(dst->occurrence_id, sizeof(dst->occurrence_id), "preview-occ-%04d", i + 1);
            dst->duration_sec = fallback_lib[i].dur;
            int def_r = 80;
            int def_tn = i + 1;
            cat_infer_meta(dst->artist, dst->album, dst->title, dst->path, i,
                           dst->genre, dst->year, dst->release_date, dst->format,
                           dst->codec_summary, dst->file_size, dst->source, &def_r, &def_tn);
            dst->track_number = def_tn;
            dst->rating = cat_lookup_rating(cat, dst->title, def_r);
        }
    }

    for (int i = 0; i < cat->track_count; ++i) {
        int tn = 1;
        for (int j = 0; j < i; ++j) {
            if (strcmp(cat->tracks[j].album, cat->tracks[i].album) == 0) tn++;
        }
        cat->tracks[i].track_number = tn;
    }

    for (int i = 0; i < cat->track_count; ++i) {
        const char *val = (sidebar_tab == MZT_SIDEBAR_ARTISTS) ? cat->tracks[i].artist
                        : (sidebar_tab == MZT_SIDEBAR_GENRES ? cat->tracks[i].genre : cat->tracks[i].year);
        int found = -1;
        for (int f = 0; f < cat->facet_count; ++f) {
            if (strcmp(cat->facets[f].label, val) == 0) {
                found = f;
                break;
            }
        }
        if (found < 0 && cat->facet_count < MZT_CAT_MAX_FACETS) {
            cat_copy(cat->facets[cat->facet_count].label, sizeof(cat->facets[0].label), val);
            cat_copy(cat->facets[cat->facet_count].selection_key, sizeof(cat->facets[0].selection_key), val);
            cat->facets[cat->facet_count].count = 0;
            cat->facet_count++;
        }
    }
    if (cat->facet_count > 1) {
        qsort(cat->facets, (size_t)cat->facet_count, sizeof(cat->facets[0]), cat_cmp_facet);
    }
    for (int f = 0; f < cat->facet_count; ++f) {
        if (sidebar_tab == MZT_SIDEBAR_ARTISTS) {
            const char *seen_alb[MZT_CAT_MAX_ALBUMS];
            int seen_cnt = 0;
            for (int i = 0; i < cat->track_count; ++i) {
                if (strcmp(cat->tracks[i].artist, cat->facets[f].label) != 0) continue;
                bool dup = false;
                for (int s = 0; s < seen_cnt; ++s) {
                    if (strcmp(seen_alb[s], cat->tracks[i].album) == 0) { dup = true; break; }
                }
                if (!dup && seen_cnt < MZT_CAT_MAX_ALBUMS) {
                    seen_alb[seen_cnt++] = cat->tracks[i].album;
                }
            }
            cat->facets[f].count = seen_cnt > 0 ? seen_cnt : 1;
        } else {
            int cnt = 0;
            for (int i = 0; i < cat->track_count; ++i) {
                const char *val = (sidebar_tab == MZT_SIDEBAR_GENRES) ? cat->tracks[i].genre : cat->tracks[i].year;
                if (strcmp(val, cat->facets[f].label) == 0) cnt++;
            }
            cat->facets[f].count = cnt;
        }
    }

    bool has_facet = (selected_facet != NULL && selected_facet[0] != '\0');
    bool has_album = (selected_album != NULL && selected_album[0] != '\0');

    int album_rating_sum[MZT_CAT_MAX_ALBUMS] = {0};
    int album_rated_cnt[MZT_CAT_MAX_ALBUMS] = {0};

    for (int i = 0; i < cat->track_count; ++i) {
        const mzt_cat_track *tr = &cat->tracks[i];
        const char *fval = (sidebar_tab == MZT_SIDEBAR_ARTISTS) ? tr->artist
                         : (sidebar_tab == MZT_SIDEBAR_GENRES ? tr->genre : tr->year);
        if (has_facet && strcmp(fval, selected_facet) != 0) continue;

        int af = -1;
        for (int a = 0; a < cat->album_count; ++a) {
            if (strcmp(cat->albums[a].album, tr->album) == 0 &&
                strcmp(cat->albums[a].artist, tr->artist) == 0) {
                af = a;
                break;
            }
        }
        if (af >= 0) {
            cat->albums[af].track_count++;
            if (tr->rating > 0) {
                album_rating_sum[af] += tr->rating;
                album_rated_cnt[af]++;
            }
        } else if (cat->album_count < MZT_CAT_MAX_ALBUMS) {
            int idx_a = cat->album_count++;
            mzt_cat_album *al = &cat->albums[idx_a];
            memset(al, 0, sizeof(*al));
            cat_copy(al->album, sizeof(al->album), tr->album);
            cat_copy(al->selection_key, sizeof(al->selection_key), tr->album);
            cat_copy(al->artist, sizeof(al->artist), tr->artist);
            cat_copy(al->year, sizeof(al->year), tr->year);
            cat_copy(al->release_date, sizeof(al->release_date), tr->release_date);
            cat_copy(al->sample_path, sizeof(al->sample_path), tr->path);
            al->track_count = 1;
            if (tr->rating > 0) {
                album_rating_sum[idx_a] = tr->rating;
                album_rated_cnt[idx_a] = 1;
            }
        }

        if (has_album && strcmp(tr->album, selected_album) != 0) continue;
        cat->filtered_indices[cat->filtered_count++] = i;
    }

    for (int a = 0; a < cat->album_count; ++a) {
        if (album_rated_cnt[a] > 0) {
            int avg = album_rating_sum[a] / album_rated_cnt[a];
            cat->albums[a].avg_rating = ((avg + 5) / 10) * 10;
        } else {
            cat->albums[a].avg_rating = 0;
        }
    }

    if (cat->album_count > 1) {
        qsort(cat->albums, (size_t)cat->album_count, sizeof(cat->albums[0]), cat_cmp_album_year_desc);
    }

    for (int a = 0; a < cat->album_count; ++a) {
        for (int b = a + 1; b < cat->album_count; ++b) {
            if (strcasecmp(cat->albums[a].album, cat->albums[b].album) == 0) {
                cat->albums[a].has_duplicate_title = true;
                cat->albums[b].has_duplicate_title = true;
                snprintf(cat->albums[a].edition_badge, sizeof(cat->albums[a].edition_badge),
                         "%d tracks", cat->albums[a].track_count);
                snprintf(cat->albums[b].edition_badge, sizeof(cat->albums[b].edition_badge),
                         "%d tracks", cat->albums[b].track_count);
            }
        }
    }
}

#endif
