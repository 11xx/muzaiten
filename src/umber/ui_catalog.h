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
    char composer[96];
    char label[64];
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
    char ext_id[96];
    char ext_connection_id[128];
    char ext_artwork_ref[256];
    char ext_artwork_sha256[96];
    char listing_id[128];
    char recording_id[128];
    char release_id[128];
    char preference[16];
    double duration_sec;
    int rating; /* -1 = unrated in runtime data, otherwise 0..100 */
} mzt_cat_track;

typedef struct mzt_cat_facet {
    char label[128];
    char selection_key[192];
    int count; /* album count in Artists mode, track count in Genres/Years */
} mzt_cat_facet;

typedef struct mzt_cat_album {
    bool invalid_playlist_key;
    uint64_t library_revision, connection_generation;
    bool empty_album_artist;
    char album[128];
    char selection_key[192];
    char artist[128];
    char year[16];
    char release_date[16];
    char sample_path[512];
    char representative_dir[512];
    char artwork_token[96];
    char release_id[128];
    char edition_badge[32];
    int track_count;
    int avg_rating; /* -1 = unrated in runtime data, otherwise 0..100 */
    bool has_duplicate_title;
} mzt_cat_album;

typedef struct mzt_cat_rating_override {
    char title[192];
    int value;
} mzt_cat_rating_override;

typedef struct mzt_catalog {
    mzt_cat_track *tracks;
    int track_count;
    int track_cap;

    /* Per-title rating overrides (0..100) so interactive half-star ratings persist across frames */
    mzt_cat_rating_override *rated;
    int rated_count;
    int rated_cap;
    uint64_t rating_version;

    /* Derived alphabetical sidebar facets and filtered albums/tracks */
    mzt_cat_facet *facets;
    int facet_count;
    int facet_cap;

    mzt_cat_album *albums;
    int album_count;
    int album_cap;

    int *filtered_indices;
    int filtered_count;
    int filtered_cap;
} mzt_catalog;

static inline void mzt_catalog_free(mzt_catalog *cat) {
    if (cat == NULL) return;
    free(cat->tracks);
    free(cat->rated);
    free(cat->facets);
    free(cat->albums);
    free(cat->filtered_indices);
    memset(cat, 0, sizeof(*cat));
}

static inline bool cat_ensure_tracks(mzt_catalog *cat, int need) {
    if (need <= cat->track_cap) return true;
    int ncap = cat->track_cap == 0 ? 128 : cat->track_cap * 2;
    while (ncap < need) ncap *= 2;
    mzt_cat_track *nt = (mzt_cat_track *)realloc(cat->tracks, (size_t)ncap * sizeof(*nt));
    if (nt == NULL) return false;
    cat->tracks = nt;
    cat->track_cap = ncap;
    return true;
}

static inline bool cat_ensure_facets(mzt_catalog *cat, int need) {
    if (need <= cat->facet_cap) return true;
    int ncap = cat->facet_cap == 0 ? 128 : cat->facet_cap * 2;
    while (ncap < need) ncap *= 2;
    mzt_cat_facet *nf = (mzt_cat_facet *)realloc(cat->facets, (size_t)ncap * sizeof(*nf));
    if (nf == NULL) return false;
    cat->facets = nf;
    cat->facet_cap = ncap;
    return true;
}

static inline bool cat_ensure_albums(mzt_catalog *cat, int need) {
    if (need <= cat->album_cap) return true;
    int ncap = cat->album_cap == 0 ? 128 : cat->album_cap * 2;
    while (ncap < need) ncap *= 2;
    mzt_cat_album *na = (mzt_cat_album *)realloc(cat->albums, (size_t)ncap * sizeof(*na));
    if (na == NULL) return false;
    cat->albums = na;
    cat->album_cap = ncap;
    return true;
}

static inline bool cat_ensure_filtered(mzt_catalog *cat, int need) {
    if (need <= cat->filtered_cap) return true;
    int ncap = cat->filtered_cap == 0 ? 128 : cat->filtered_cap * 2;
    while (ncap < need) ncap *= 2;
    int *ni = (int *)realloc(cat->filtered_indices, (size_t)ncap * sizeof(*ni));
    if (ni == NULL) return false;
    cat->filtered_indices = ni;
    cat->filtered_cap = ncap;
    return true;
}

static inline bool cat_ensure_rated(mzt_catalog *cat, int need) {
    if (need <= cat->rated_cap) return true;
    int ncap = cat->rated_cap == 0 ? 64 : cat->rated_cap * 2;
    while (ncap < need) ncap *= 2;
    mzt_cat_rating_override *nr = (mzt_cat_rating_override *)realloc(cat->rated, (size_t)ncap * sizeof(*nr));
    if (nr == NULL) return false;
    cat->rated = nr;
    cat->rated_cap = ncap;
    return true;
}

static inline uint64_t cat_hash_str(const char *s, bool icase) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; ++p) {
        unsigned char c = icase ? (unsigned char)tolower(*p) : *p;
        h ^= (uint64_t)c;
        h *= 1099511628211ULL;
    }
    return h;
}

static inline void cat_mark_duplicate_albums(mzt_catalog *cat) {
    if (cat == NULL || cat->album_count <= 1) return;
    size_t hcap = 64U;
    while (hcap < (size_t)cat->album_count * 2U) hcap *= 2U;
    int *ht = (int *)malloc(hcap * sizeof(*ht));
    if (ht == NULL) {
        /* Fallback O(n^2) only on OOM */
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
        return;
    }
    for (size_t i = 0U; i < hcap; ++i) ht[i] = -1;
    size_t mask = hcap - 1U;
    for (int a = 0; a < cat->album_count; ++a) {
        uint64_t h = cat_hash_str(cat->albums[a].album, true);
        size_t pos = (size_t)(h & (uint64_t)mask);
        while (ht[pos] >= 0) {
            int prev = ht[pos];
            if (strcasecmp(cat->albums[prev].album, cat->albums[a].album) == 0) {
                cat->albums[prev].has_duplicate_title = true;
                cat->albums[a].has_duplicate_title = true;
                snprintf(cat->albums[prev].edition_badge, sizeof(cat->albums[prev].edition_badge),
                         "%d tracks", cat->albums[prev].track_count);
                snprintf(cat->albums[a].edition_badge, sizeof(cat->albums[a].edition_badge),
                         "%d tracks", cat->albums[a].track_count);
                break;
            }
            pos = (pos + 1U) & mask;
        }
        if (ht[pos] < 0) ht[pos] = a;
    }
    free(ht);
}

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
        if (strcmp(cat->rated[i].title, title) == 0) return cat->rated[i].value;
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
        if (strcmp(cat->rated[i].title, title) == 0) {
            cat->rated[i].value = rating0to100;
            cat->rating_version++;
            return;
        }
    }
    if (cat_ensure_rated(cat, cat->rated_count + 1)) {
        cat_copy(cat->rated[cat->rated_count].title, sizeof(cat->rated[0].title), title);
        cat->rated[cat->rated_count].value = rating0to100;
        cat->rated_count++;
        cat->rating_version++;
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

static inline void cat_infer_composer(const char *artist, const char *title, char out[96]) {
    const char *comp = "Traditional";
    if (title != NULL && strcmp(title, "Take Five") == 0) comp = "Paul Desmond";
    else if (title != NULL && strcmp(title, "Autumn Leaves") == 0) comp = "Joseph Kosma";
    else if (title != NULL && strcmp(title, "Blue in Green") == 0) comp = "Bill Evans";
    else if (title != NULL && strcmp(title, "Moanin'") == 0) comp = "Bobby Timmons";
    else if (title != NULL && strcmp(title, "Along Came Betty") == 0) comp = "Benny Golson";
    else if (artist != NULL && strstr(artist, "Miles Davis") != NULL) comp = "Miles Davis";
    else if (artist != NULL && strstr(artist, "Coltrane") != NULL) comp = "John Coltrane";
    else if (artist != NULL && strstr(artist, "Brubeck") != NULL) comp = "Dave Brubeck";
    else if (artist != NULL && strstr(artist, "Hancock") != NULL) comp = "Herbie Hancock";
    else if (artist != NULL && strstr(artist, "Bill Evans") != NULL) comp = "Bill Evans";
    else if (artist != NULL && strstr(artist, "Mingus") != NULL) comp = "Charles Mingus";
    else if (artist != NULL && strstr(artist, "Shorter") != NULL) comp = "Wayne Shorter";
    else if (artist != NULL && strstr(artist, "Nelson") != NULL) comp = "Oliver Nelson";
    else if (artist != NULL && strstr(artist, "Ellington") != NULL) comp = "Duke Ellington";
    else if (artist != NULL && artist[0] != '\0') comp = artist;
    cat_copy(out, 96U, comp);
}

static inline void cat_infer_label(const char *album, char out[64]) {
    const char *lb = "Independent";
    if (album != NULL) {
        if (strstr(album, "Kind of Blue") != NULL || strstr(album, "Time Out") != NULL ||
            strstr(album, "Head Hunters") != NULL || strstr(album, "Mingus Ah Um") != NULL) {
            lb = "Columbia";
        } else if (strstr(album, "Giant Steps") != NULL) {
            lb = "Atlantic";
        } else if (strstr(album, "Somethin") != NULL || strstr(album, "Maiden Voyage") != NULL ||
                   strstr(album, "Moanin") != NULL || strstr(album, "Speak No Evil") != NULL) {
            lb = "Blue Note";
        } else if (strstr(album, "Waltz for Debby") != NULL) {
            lb = "Riverside";
        } else if (strstr(album, "Abstract Truth") != NULL || strstr(album, "Duke") != NULL) {
            lb = "Impulse!";
        }
    }
    cat_copy(out, 64U, lb);
}

static inline int cat_cmp_album_artist_asc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    int ar = strcasecmp(aa->artist, ab->artist);
    if (ar != 0) return ar;
    return strcasecmp(aa->album, ab->album);
}

static inline int cat_cmp_album_artist_desc(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    int ar = strcasecmp(ab->artist, aa->artist);
    if (ar != 0) return ar;
    return strcasecmp(aa->album, ab->album);
}

static inline int cat_cmp_album_year_desc_rev(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    int ar = strcasecmp(ab->artist, aa->artist);
    if (ar != 0) return ar;
    int yr = strcmp(ab->release_date, aa->release_date);
    if (yr != 0) return yr;
    return strcasecmp(ab->album, aa->album);
}

static inline int cat_cmp_album_artist_desc_rev(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    int ar = strcasecmp(ab->artist, aa->artist);
    if (ar != 0) return ar;
    return strcasecmp(ab->album, aa->album);
}

static inline int cat_cmp_album_rating_desc_rev(const void *a, const void *b) {
    const mzt_cat_album *aa = (const mzt_cat_album *)a;
    const mzt_cat_album *ab = (const mzt_cat_album *)b;
    if (ab->avg_rating != aa->avg_rating) return ab->avg_rating - aa->avg_rating;
    return strcasecmp(ab->album, aa->album);
}

static inline void cat_sort_albums_ex(mzt_catalog *cat, const char *sort_mode,
                                      bool desc, bool reverse_groups) {
    if (cat == NULL || cat->album_count <= 1) return;
    bool rev = desc && reverse_groups;
    int (*cmp)(const void *, const void *) = desc
        ? (rev ? cat_cmp_album_year_desc_rev : cat_cmp_album_year_desc)
        : cat_cmp_album_year_asc;
    if (sort_mode != NULL) {
        if (strcmp(sort_mode, "title") == 0) {
            cmp = desc ? cat_cmp_album_title_desc : cat_cmp_album_title_asc;
        } else if (strcmp(sort_mode, "artist") == 0) {
            cmp = desc ? (rev ? cat_cmp_album_artist_desc_rev : cat_cmp_album_artist_desc)
                       : cat_cmp_album_artist_asc;
        } else if (strcmp(sort_mode, "rating") == 0) {
            cmp = desc ? (rev ? cat_cmp_album_rating_desc_rev : cat_cmp_album_rating_desc)
                       : cat_cmp_album_rating_asc;
        } else if (strcmp(sort_mode, "track_count") == 0 || strcmp(sort_mode, "tracks") == 0 ||
                   strcmp(sort_mode, "plays") == 0) {
            cmp = desc ? cat_cmp_album_tracks_desc : cat_cmp_album_tracks_asc;
        } else if (strcmp(sort_mode, "added") == 0 || strcmp(sort_mode, "recent") == 0) {
            cmp = desc ? (rev ? cat_cmp_album_year_desc_rev : cat_cmp_album_year_desc)
                       : cat_cmp_album_year_asc;
        }
    }
    qsort(cat->albums, (size_t)cat->album_count, sizeof(cat->albums[0]), cmp);
}

static inline void cat_sort_albums_by(mzt_catalog *cat, const char *sort_mode, bool desc) {
    cat_sort_albums_ex(cat, sort_mode, desc, false);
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

static inline const char *cat_track_facet_val(const mzt_cat_track *tr, const char *group_mode) {
    if (tr == NULL) return "";
    if (group_mode == NULL || group_mode[0] == '\0' || strcmp(group_mode, "album_artist") == 0 ||
        strcmp(group_mode, "album_artist_combined") == 0) {
        return tr->album_artist[0] != '\0' ? tr->album_artist : tr->artist;
    }
    if (strcmp(group_mode, "track_artist") == 0 || strcmp(group_mode, "artist") == 0) return tr->artist;
    if (strcmp(group_mode, "genre") == 0) return tr->genre;
    if (strcmp(group_mode, "label") == 0) return tr->label[0] != '\0' ? tr->label : "Independent";
    if (strcmp(group_mode, "year") == 0) return tr->year;
    if (strcmp(group_mode, "composer") == 0) return tr->composer[0] != '\0' ? tr->composer : tr->artist;
    if (strcmp(group_mode, "directory") == 0) {
        if (tr->parent_dir[0] != '\0') return tr->parent_dir;
        return "/music";
    }
    if (strcmp(group_mode, "rating") == 0) {
        if (tr->rating >= 95) return "5.0 stars";
        if (tr->rating >= 85) return "4.5 stars";
        if (tr->rating >= 75) return "4.0 stars";
        if (tr->rating >= 55) return "3.0 stars";
        if (tr->rating > 0) return "1-2 stars";
        return "Unrated";
    }
    if (strcmp(group_mode, "unrated") == 0) {
        return tr->rating > 0 ? "Rated" : "Unrated";
    }
    return tr->album_artist[0] != '\0' ? tr->album_artist : tr->artist;
}

static inline void cat_rebuild_ex(mzt_catalog *cat, const mzt_ipc_state *ipc,
                                  const char *group_mode,
                                  const char *selected_facet,
                                  const char *selected_album,
                                  const char *artist_filter,
                                  const char *album_filter,
                                  const char *track_filter) {
    if (cat == NULL) return;
    const char *gmode = (group_mode != NULL && group_mode[0] != '\0') ? group_mode : "album_artist";
    cat->track_count = 0;
    cat->facet_count = 0;
    cat->album_count = 0;
    cat->filtered_count = 0;

    /* Live IPC v2 path: populate directly from server library queries without synthetic metadata. */
    if (ipc != NULL && ipc->conn == MZT_CONN_CONNECTED && ipc->protocol_version >= 2) {
        size_t nf = ipc->lib_artist_count;
        if (nf > 0U && cat_ensure_facets(cat, (int)nf)) {
            for (size_t i = 0U; i < nf; ++i) {
                mzt_cat_facet *df = &cat->facets[cat->facet_count++];
                memset(df, 0, sizeof(*df));
                cat_copy(df->label, sizeof(df->label), ipc->lib_artists[i].name);
                cat_copy(df->selection_key, sizeof(df->selection_key), ipc->lib_artists[i].selection_key);
                df->count = ipc->lib_artists[i].album_count;
            }
        }

        size_t na = ipc->lib_album_count;
        if (na > 0U && cat_ensure_albums(cat, (int)na)) {
            for (size_t i = 0U; i < na; ++i) {
                const mzt_lib_album *sa = &ipc->lib_albums[i];
                mzt_cat_album *da = &cat->albums[cat->album_count++];
                memset(da, 0, sizeof(*da));
                da->invalid_playlist_key = sa->invalid_playlist_key || strlen(sa->album_artist) >= sizeof(da->artist);
                da->library_revision = ipc->lib_album_revision;
                da->connection_generation = ipc->connection_generation;
                da->empty_album_artist = !sa->album_artist[0];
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
                cat_copy(da->release_id, sizeof(da->release_id), sa->release_id);
                da->track_count = sa->track_count;
                if (sa->effective_rating >= 0) {
                    da->avg_rating = sa->effective_rating;
                } else if (sa->average_rating >= 0) {
                    da->avg_rating = sa->average_rating;
                } else {
                    da->avg_rating = -1;
                }
            }
        }

        cat_mark_duplicate_albums(cat);

        size_t nt = ipc->lib_track_count;
        if (nt > 0U && cat_ensure_tracks(cat, (int)nt) && cat_ensure_filtered(cat, (int)nt)) {
            /* Build O(Q) hash index of active queue paths so queue_index matching is O(1)/track. */
            size_t qh_cap = 0U;
            size_t *qh = NULL;
            if (ipc->queue_count > 0U && ipc->queue_items != NULL) {
                qh_cap = 64U;
                while (qh_cap < ipc->queue_count * 2U) qh_cap *= 2U;
                qh = (size_t *)malloc(qh_cap * sizeof(*qh));
                if (qh != NULL) {
                    for (size_t i = 0U; i < qh_cap; ++i) qh[i] = SIZE_MAX;
                    size_t qmask = qh_cap - 1U;
                    for (size_t q = 0U; q < ipc->queue_count; ++q) {
                        if (ipc->queue_items[q].path[0] == '\0') continue;
                        size_t pos = (size_t)(cat_hash_str(ipc->queue_items[q].path, false) & (uint64_t)qmask);
                        while (qh[pos] != SIZE_MAX) {
                            if (strcmp(ipc->queue_items[qh[pos]].path, ipc->queue_items[q].path) == 0) break;
                            pos = (pos + 1U) & qmask;
                        }
                        if (qh[pos] == SIZE_MAX) qh[pos] = q;
                    }
                }
            }
            size_t qmask = qh_cap > 0U ? qh_cap - 1U : 0U;

            for (size_t i = 0U; i < nt; ++i) {
                const mzt_track *st = &ipc->lib_tracks[i];
                int idx = cat->track_count++;
                mzt_cat_track *dt = &cat->tracks[idx];
                memset(dt, 0, sizeof(*dt));
                dt->queue_index = -1;
                if (st->path[0] != '\0' && qh != NULL) {
                    size_t pos = (size_t)(cat_hash_str(st->path, false) & (uint64_t)qmask);
                    while (qh[pos] != SIZE_MAX) {
                        size_t qi = qh[pos];
                        if (strcmp(ipc->queue_items[qi].path, st->path) == 0) {
                            dt->queue_index = ipc->queue_items[qi].index;
                            cat_copy(dt->occurrence_id, sizeof(dt->occurrence_id),
                                     ipc->queue_items[qi].occurrence_id);
                            break;
                        }
                        pos = (pos + 1U) & qmask;
                    }
                } else if (st->path[0] != '\0' && ipc->queue_items != NULL) {
                    for (size_t q = 0U; q < ipc->queue_count; ++q) {
                        if (strcmp(ipc->queue_items[q].path, st->path) == 0) {
                            dt->queue_index = ipc->queue_items[q].index;
                            cat_copy(dt->occurrence_id, sizeof(dt->occurrence_id),
                                     ipc->queue_items[q].occurrence_id);
                            break;
                        }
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
                cat_copy(dt->ext_id, sizeof(dt->ext_id), st->ext_id);
                cat_copy(dt->ext_connection_id, sizeof(dt->ext_connection_id), st->ext_connection_id);
                cat_copy(dt->ext_artwork_ref, sizeof(dt->ext_artwork_ref), st->ext_artwork_ref);
                cat_copy(dt->ext_artwork_sha256, sizeof(dt->ext_artwork_sha256), st->ext_artwork_sha256);
                cat_copy(dt->listing_id, sizeof(dt->listing_id), st->listing_id);
                cat_copy(dt->recording_id, sizeof(dt->recording_id), st->recording_id);
                cat_copy(dt->release_id, sizeof(dt->release_id), st->release_id);
                cat_copy(dt->preference, sizeof(dt->preference), st->preference);
                dt->duration_sec = st->duration_sec;
                int base_r = st->effective_rating >= 0 ? st->effective_rating : 0;
                dt->rating = (ipc->conn == MZT_CONN_CONNECTED)
                    ? st->effective_rating
                    : cat_lookup_rating(cat, dt->title, base_r);
                cat->filtered_indices[cat->filtered_count++] = idx;
            }
            free(qh);
        }
        return;
    }

    if (ipc != NULL && ipc->queue_count > 0U) {
        size_t n = ipc->queue_count;
        if (cat_ensure_tracks(cat, (int)n)) {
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
                cat_copy(dst->parent_dir, sizeof(dst->parent_dir), src->parent_dir);
                cat_copy(dst->occurrence_id, sizeof(dst->occurrence_id), src->occurrence_id);
                cat_copy(dst->artwork_key, sizeof(dst->artwork_key), src->artwork_key);
                cat_copy(dst->ext_id, sizeof(dst->ext_id), src->ext_id);
                cat_copy(dst->ext_connection_id, sizeof(dst->ext_connection_id), src->ext_connection_id);
                cat_copy(dst->ext_artwork_ref, sizeof(dst->ext_artwork_ref), src->ext_artwork_ref);
                cat_copy(dst->ext_artwork_sha256, sizeof(dst->ext_artwork_sha256), src->ext_artwork_sha256);
                cat_copy(dst->listing_id, sizeof(dst->listing_id), src->listing_id);
                cat_copy(dst->recording_id, sizeof(dst->recording_id), src->recording_id);
                cat_copy(dst->release_id, sizeof(dst->release_id), src->release_id);
                dst->duration_sec = src->duration_sec;
                int def_r = 80;
                int def_tn = (int)i + 1;
                cat_infer_meta(dst->artist, dst->album, dst->title, dst->path, (int)i,
                               dst->genre, dst->year, dst->release_date, dst->format,
                               dst->codec_summary, dst->file_size, dst->source, &def_r, &def_tn);
                cat_infer_composer(dst->artist, dst->title, dst->composer);
                cat_infer_label(dst->album, dst->label);
                if (dst->parent_dir[0] == '\0' && dst->path[0] != '\0') {
                    const char *sl = strrchr(dst->path, '/');
                    if (sl != NULL && sl > dst->path) {
                        size_t dlen = (size_t)(sl - dst->path);
                        if (dlen >= sizeof(dst->parent_dir)) dlen = sizeof(dst->parent_dir) - 1U;
                        memcpy(dst->parent_dir, dst->path, dlen);
                        dst->parent_dir[dlen] = '\0';
                    }
                }
                dst->track_number = def_tn;
                dst->rating = (ipc->conn == MZT_CONN_CONNECTED)
                    ? src->effective_rating
                    : cat_lookup_rating(cat, dst->title, def_r);
            }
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
        if (cat_ensure_tracks(cat, n)) {
            for (int i = 0; i < n; ++i) {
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
                cat_infer_composer(dst->artist, dst->title, dst->composer);
                cat_infer_label(dst->album, dst->label);
                snprintf(dst->parent_dir, sizeof(dst->parent_dir), "/music/jazz/%s", fallback_lib[i].album);
                dst->track_number = def_tn;
                dst->rating = cat_lookup_rating(cat, dst->title, def_r);
            }
        }
    }

    for (int i = 0; i < cat->track_count; ++i) {
        int tn = 1;
        for (int j = 0; j < i; ++j) {
            if (strcmp(cat->tracks[j].album, cat->tracks[i].album) == 0) tn++;
        }
        cat->tracks[i].track_number = tn;
    }

    bool has_art_flt = (artist_filter != NULL && artist_filter[0] != '\0');
    bool has_alb_flt = (album_filter != NULL && album_filter[0] != '\0');
    bool has_trk_flt = (track_filter != NULL && track_filter[0] != '\0');
    bool facet_counts_albums = (strcmp(gmode, "album_artist") == 0 ||
                                strcmp(gmode, "album_artist_combined") == 0 ||
                                strcmp(gmode, "track_artist") == 0);

    for (int i = 0; i < cat->track_count; ++i) {
        const char *val = cat_track_facet_val(&cat->tracks[i], gmode);
        if (has_art_flt && !str_contains_ci(val, artist_filter)) continue;
        int found = -1;
        for (int f = 0; f < cat->facet_count; ++f) {
            if (strcmp(cat->facets[f].label, val) == 0) {
                found = f;
                break;
            }
        }
        if (found < 0 && cat_ensure_facets(cat, cat->facet_count + 1)) {
            cat_copy(cat->facets[cat->facet_count].label, sizeof(cat->facets[0].label), val);
            cat_copy(cat->facets[cat->facet_count].selection_key, sizeof(cat->facets[0].selection_key), val);
            cat->facets[cat->facet_count].count = 0;
            cat->facet_count++;
        }
    }
    if (cat->facet_count > 1) {
        qsort(cat->facets, (size_t)cat->facet_count, sizeof(cat->facets[0]), cat_cmp_facet);
    }
    const char **seen_alb = NULL;
    int seen_cap = 0;
    for (int f = 0; f < cat->facet_count; ++f) {
        if (facet_counts_albums) {
            int seen_cnt = 0;
            for (int i = 0; i < cat->track_count; ++i) {
                if (strcmp(cat_track_facet_val(&cat->tracks[i], gmode), cat->facets[f].label) != 0) continue;
                bool dup = false;
                for (int s = 0; s < seen_cnt; ++s) {
                    if (strcmp(seen_alb[s], cat->tracks[i].album) == 0) { dup = true; break; }
                }
                if (!dup) {
                    if (seen_cnt >= seen_cap) {
                        int ncap = seen_cap == 0 ? 64 : seen_cap * 2;
                        const char **ns = (const char **)realloc((void *)seen_alb, (size_t)ncap * sizeof(*ns));
                        if (ns == NULL) break;
                        seen_alb = ns;
                        seen_cap = ncap;
                    }
                    seen_alb[seen_cnt++] = cat->tracks[i].album;
                }
            }
            cat->facets[f].count = seen_cnt > 0 ? seen_cnt : 1;
        } else {
            int cnt = 0;
            for (int i = 0; i < cat->track_count; ++i) {
                const char *val = cat_track_facet_val(&cat->tracks[i], gmode);
                if (strcmp(val, cat->facets[f].label) == 0) cnt++;
            }
            cat->facets[f].count = cnt;
        }
    }
    free((void *)seen_alb);

    bool has_facet = (selected_facet != NULL && selected_facet[0] != '\0');
    bool has_album = (selected_album != NULL && selected_album[0] != '\0');

    int *album_rating_sum = NULL;
    int *album_rated_cnt = NULL;
    int album_stat_cap = 0;

    for (int i = 0; i < cat->track_count; ++i) {
        const mzt_cat_track *tr = &cat->tracks[i];
        const char *fval = cat_track_facet_val(tr, gmode);
        if (has_facet && strcmp(fval, selected_facet) != 0) continue;

        bool alb_matches = !has_alb_flt ||
                           str_contains_ci(tr->album, album_filter) ||
                           str_contains_ci(tr->artist, album_filter) ||
                           str_contains_ci(tr->year, album_filter);
        if (alb_matches) {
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
                if (tr->rating > 0 && af < album_stat_cap) {
                    album_rating_sum[af] += tr->rating;
                    album_rated_cnt[af]++;
                }
            } else if (cat_ensure_albums(cat, cat->album_count + 1)) {
                int idx_a = cat->album_count++;
                if (idx_a >= album_stat_cap) {
                    int ncap = album_stat_cap == 0 ? 64 : album_stat_cap * 2;
                    while (ncap <= idx_a) ncap *= 2;
                    int *nsum = (int *)realloc(album_rating_sum, (size_t)ncap * sizeof(*nsum));
                    int *ncnt = (int *)realloc(album_rated_cnt, (size_t)ncap * sizeof(*ncnt));
                    if (nsum != NULL) album_rating_sum = nsum;
                    if (ncnt != NULL) album_rated_cnt = ncnt;
                    if (nsum != NULL && ncnt != NULL) {
                        memset(album_rating_sum + album_stat_cap, 0, (size_t)(ncap - album_stat_cap) * sizeof(int));
                        memset(album_rated_cnt + album_stat_cap, 0, (size_t)(ncap - album_stat_cap) * sizeof(int));
                        album_stat_cap = ncap;
                    }
                }
                mzt_cat_album *al = &cat->albums[idx_a];
                memset(al, 0, sizeof(*al));
                cat_copy(al->album, sizeof(al->album), tr->album);
                cat_copy(al->selection_key, sizeof(al->selection_key), tr->album);
                cat_copy(al->artist, sizeof(al->artist), tr->artist);
                cat_copy(al->year, sizeof(al->year), tr->year);
                cat_copy(al->release_date, sizeof(al->release_date), tr->release_date);
                cat_copy(al->sample_path, sizeof(al->sample_path), tr->path);
                al->track_count = 1;
                if (tr->rating > 0 && idx_a < album_stat_cap) {
                    album_rating_sum[idx_a] = tr->rating;
                    album_rated_cnt[idx_a] = 1;
                }
            }
        }

        if (has_album && strcmp(tr->album, selected_album) != 0) continue;
        if (has_trk_flt &&
            !str_contains_ci(tr->title, track_filter) &&
            !str_contains_ci(tr->artist, track_filter) &&
            !str_contains_ci(tr->album, track_filter)) {
            continue;
        }
        if (cat_ensure_filtered(cat, cat->filtered_count + 1)) {
            cat->filtered_indices[cat->filtered_count++] = i;
        }
    }

    for (int a = 0; a < cat->album_count; ++a) {
        if (a < album_stat_cap && album_rated_cnt[a] > 0) {
            int avg = album_rating_sum[a] / album_rated_cnt[a];
            cat->albums[a].avg_rating = ((avg + 5) / 10) * 10;
        } else {
            cat->albums[a].avg_rating = 0;
        }
    }
    free(album_rating_sum);
    free(album_rated_cnt);

    if (cat->album_count > 1) {
        qsort(cat->albums, (size_t)cat->album_count, sizeof(cat->albums[0]), cat_cmp_album_year_desc);
    }

    cat_mark_duplicate_albums(cat);
}

static inline void cat_sort_filtered_tracks(mzt_catalog *cat, int col_kind, bool desc) {
    if (cat == NULL || cat->filtered_count <= 1 || col_kind < 0) return;
    int n = cat->filtered_count;
    for (int gap = n / 2; gap > 0; gap /= 2) {
        for (int i = gap; i < n; ++i) {
            int tmp = cat->filtered_indices[i];
            const mzt_cat_track *tt = &cat->tracks[tmp];
            int j = i;
            while (j >= gap) {
                const mzt_cat_track *tj = &cat->tracks[cat->filtered_indices[j - gap]];
                int c = 0;
                switch (col_kind) {
                case 0: c = tj->track_number - tt->track_number; break;
                case 2: c = strcasecmp(tj->title, tt->title); break;
                case 3: c = strcasecmp(tj->artist, tt->artist); break;
                case 4: c = strcasecmp(tj->album, tt->album); break;
                case 5: c = (tj->duration_sec > tt->duration_sec) ? 1 : (tj->duration_sec < tt->duration_sec ? -1 : 0); break;
                case 6:
                case 7: c = strcmp(tj->release_date, tt->release_date); break;
                case 8: c = tj->rating - tt->rating; break;
                default: c = 0; break;
                }
                if (desc) c = -c;
                if (c <= 0) break;
                cat->filtered_indices[j] = cat->filtered_indices[j - gap];
                j -= gap;
            }
            cat->filtered_indices[j] = tmp;
        }
    }
}

static inline void cat_rebuild(mzt_catalog *cat, const mzt_ipc_state *ipc,
                               mzt_sidebar_tab sidebar_tab,
                               const char *selected_facet,
                               const char *selected_album) {
    const char *gm = (sidebar_tab == MZT_SIDEBAR_GENRES) ? "genre"
                   : (sidebar_tab == MZT_SIDEBAR_YEARS ? "year" : "album_artist");
    cat_rebuild_ex(cat, ipc, gm, selected_facet, selected_album, NULL, NULL, NULL);
}

#endif
