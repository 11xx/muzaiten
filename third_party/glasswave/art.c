#define SLEEVE_V2_IMPLEMENTATION
#include "sleeve_v2.h"

#include "art.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
    GW_ART_CACHE_CAP = 16,
    GW_ART_MAX_DIM = 16384,
    GW_ART_STRIP_ROWS = 32,
    GW_ART_TILE_BYTES = GW_ART_SIDE * GW_ART_SIDE * 4,
    GW_ART_ATLAS_BYTES = GW_ART_W * GW_ART_H * 4,
    GW_ART_BG_R = 10,
    GW_ART_BG_G = 12,
    GW_ART_BG_B = 16,
};

typedef enum gw_art_kind {
    GW_ART_EMPTY = 0,
    GW_ART_SLEEVE = 1,
    GW_ART_REAL = 2,
} gw_art_kind;

typedef struct gw_art_key {
    gw_art_kind kind;
    uint64_t seed;
    uint64_t image_revision;
    int family;
    char id[128];
} gw_art_key;

typedef struct gw_art_entry {
    bool used;
    bool ready;
    gw_art_key key;
    sleeve_v2_cover cover;
    uint64_t lru_tick;
    uint64_t pending_token;
    uint64_t content_gen;
    uint8_t *pixels;
} gw_art_entry;

typedef struct gw_art_slot_state {
    bool empty;
    int entry_idx;
    uint64_t content_gen;
} gw_art_slot_state;

typedef struct gw_art_job {
    uint64_t token;
    sleeve_v2_cover cover;
} gw_art_job;

typedef struct gw_art_completed {
    bool valid;
    uint64_t token;
    uint8_t *pixels;
} gw_art_completed;

struct gw_art {
    bool synchronous;
    bool pending;
    uint64_t revision;
    uint64_t lru_clock;
    uint64_t next_token;
    uint64_t next_gen;

    uint8_t *atlas;
    uint8_t *tile_slab;
    gw_art_entry cache[GW_ART_CACHE_CAP];
    gw_art_slot_state slots[GW_TRACKS];

    /* Async worker state protected by mutex. */
    SDL_Mutex *mutex;
    SDL_Condition *cond;
    SDL_Thread *worker;
    bool stop;
    bool in_flight;
    bool in_flight_cancelled;
    uint64_t in_flight_token;
    int desired_count;
    gw_art_job desired[GW_TRACKS];
    gw_art_completed completed[GW_TRACKS];
    uint8_t *worker_scratch;
};

static size_t gw_strnlen_c11(const char *s, size_t max_len) {
    size_t n = 0;
    while (n < max_len && s[n] != '\0') {
        n++;
    }
    return n;
}

static void gw_copy_id(char dst[128], const char src[128]) {
    memset(dst, 0, 128);
    size_t len = gw_strnlen_c11(src, 127);
    if (len > 0) {
        memcpy(dst, src, len);
    }
}

static bool gw_key_equal(const gw_art_key *a, const gw_art_key *b) {
    return a->kind == b->kind && a->seed == b->seed && a->image_revision == b->image_revision &&
           a->family == b->family && memcmp(a->id, b->id, sizeof(a->id)) == 0;
}

static int gw_sanitize_family(int family) {
    if (family >= SLEEVE_V2_AUTO && family < SLEEVE_V2_FAMILIES) {
        return family;
    }
    return SLEEVE_V2_AUTO;
}

static uint8_t gw_clamp_u8(float v) {
    if (v <= 0.0f) {
        return 0;
    }
    if (v >= 255.0f) {
        return 255;
    }
    return (uint8_t)(v + 0.5f);
}

static uint8_t gw_blend_u8(uint8_t fg, uint8_t bg, uint8_t a) {
    return (uint8_t)(((unsigned)fg * (unsigned)a + (unsigned)bg * (unsigned)(255u - (unsigned)a) + 127u) / 255u);
}

static void gw_premul_dark(const uint8_t *px, float out[3]) {
    uint8_t a8 = px[3];
    if (a8 == 255) {
        out[0] = (float)px[0];
        out[1] = (float)px[1];
        out[2] = (float)px[2];
        return;
    }
    if (a8 == 0) {
        out[0] = (float)GW_ART_BG_R;
        out[1] = (float)GW_ART_BG_G;
        out[2] = (float)GW_ART_BG_B;
        return;
    }
    float a = (float)a8 * (1.0f / 255.0f);
    float inv_a = 1.0f - a;
    out[0] = (float)px[0] * a + (float)GW_ART_BG_R * inv_a;
    out[1] = (float)px[1] * a + (float)GW_ART_BG_G * inv_a;
    out[2] = (float)px[2] * a + (float)GW_ART_BG_B * inv_a;
}

static void gw_fill_atlas_dark(uint8_t *atlas) {
    for (int i = 0; i < GW_ART_W * GW_ART_H; i++) {
        uint8_t *p = atlas + (size_t)i * 4u;
        p[0] = GW_ART_BG_R;
        p[1] = GW_ART_BG_G;
        p[2] = GW_ART_BG_B;
        p[3] = 255;
    }
}

static bool gw_clear_atlas_slot(uint8_t *atlas, int slot) {
    int tile_x = (slot % 3) * GW_ART_SIDE;
    int tile_y = (slot / 3) * GW_ART_SIDE;
    uint8_t dark_row[GW_ART_SIDE * 4];
    for (int x = 0; x < GW_ART_SIDE; x++) {
        dark_row[4 * x + 0] = GW_ART_BG_R;
        dark_row[4 * x + 1] = GW_ART_BG_G;
        dark_row[4 * x + 2] = GW_ART_BG_B;
        dark_row[4 * x + 3] = 255;
    }
    bool changed = false;
    for (int y = 0; y < GW_ART_SIDE; y++) {
        uint8_t *dst = atlas + ((size_t)(tile_y + y) * (size_t)GW_ART_W + (size_t)tile_x) * 4u;
        if (memcmp(dst, dark_row, sizeof(dark_row)) != 0) {
            memcpy(dst, dark_row, sizeof(dark_row));
            changed = true;
        }
    }
    return changed;
}

static bool gw_blit_tile_to_atlas(uint8_t *atlas, int slot, const uint8_t *tile) {
    int tile_x = (slot % 3) * GW_ART_SIDE;
    int tile_y = (slot / 3) * GW_ART_SIDE;
    size_t row_bytes = (size_t)GW_ART_SIDE * 4u;
    bool changed = false;
    for (int y = 0; y < GW_ART_SIDE; y++) {
        uint8_t *dst = atlas + ((size_t)(tile_y + y) * (size_t)GW_ART_W + (size_t)tile_x) * 4u;
        const uint8_t *src = tile + (size_t)y * row_bytes;
        if (memcmp(dst, src, row_bytes) != 0) {
            memcpy(dst, src, row_bytes);
            changed = true;
        }
    }
    return changed;
}

/* Fast deterministic opaque placeholder derived directly from the sleeve palette. */
static void gw_render_placeholder(const sleeve_v2_cover *cover, uint8_t *dst) {
    sleeve_v2_colour deep = cover->palette[SLEEVE_V2_DEEP];
    sleeve_v2_colour mid = cover->palette[SLEEVE_V2_MID];
    sleeve_v2_colour accent = cover->palette[SLEEVE_V2_ACCENT];
    int horizon = (GW_ART_SIDE * 2) / 3;

    for (int y = 0; y < GW_ART_SIDE; y++) {
        float r, g, b;
        if (y < horizon) {
            float t = (float)y / (float)horizon;
            float glow = t * t * 0.25f;
            r = (float)deep.r + ((float)mid.r - (float)deep.r) * t;
            g = (float)deep.g + ((float)mid.g - (float)deep.g) * t;
            b = (float)deep.b + ((float)mid.b - (float)deep.b) * t;
            r += ((float)accent.r - r) * glow;
            g += ((float)accent.g - g) * glow;
            b += ((float)accent.b - b) * glow;
        } else {
            float t = (float)(y - horizon) / (float)(GW_ART_SIDE - horizon);
            float base_r = (float)mid.r * 0.75f + (float)accent.r * 0.25f;
            float base_g = (float)mid.g * 0.75f + (float)accent.g * 0.25f;
            float base_b = (float)mid.b * 0.75f + (float)accent.b * 0.25f;
            r = base_r + ((float)deep.r - base_r) * t;
            g = base_g + ((float)deep.g - base_g) * t;
            b = base_b + ((float)deep.b - base_b) * t;
        }
        uint8_t cr = gw_clamp_u8(r);
        uint8_t cg = gw_clamp_u8(g);
        uint8_t cb = gw_clamp_u8(b);
        uint8_t *row = dst + (size_t)y * (size_t)GW_ART_SIDE * 4u;
        for (int x = 0; x < GW_ART_SIDE; x++) {
            row[4 * x + 0] = cr;
            row[4 * x + 1] = cg;
            row[4 * x + 2] = cb;
            row[4 * x + 3] = 255;
        }
    }
}

/* Resamples straight RGBA8 source to a square GW_ART_SIDE x GW_ART_SIDE opaque tile
 * using center-crop and premultiplication onto the dark backdrop. */
static void gw_resample_real(const uint8_t *src, int src_w, int src_h, uint8_t *dst) {
    int side = src_w < src_h ? src_w : src_h;
    int crop_x = (src_w - side) / 2;
    int crop_y = (src_h - side) / 2;

    if (side == GW_ART_SIDE) {
        for (int y = 0; y < GW_ART_SIDE; y++) {
            const uint8_t *srow = src + ((size_t)(crop_y + y) * (size_t)src_w + (size_t)crop_x) * 4u;
            uint8_t *drow = dst + (size_t)y * (size_t)GW_ART_SIDE * 4u;
            for (int x = 0; x < GW_ART_SIDE; x++) {
                uint8_t a = srow[4 * x + 3];
                drow[4 * x + 0] = gw_blend_u8(srow[4 * x + 0], GW_ART_BG_R, a);
                drow[4 * x + 1] = gw_blend_u8(srow[4 * x + 1], GW_ART_BG_G, a);
                drow[4 * x + 2] = gw_blend_u8(srow[4 * x + 2], GW_ART_BG_B, a);
                drow[4 * x + 3] = 255;
            }
        }
        return;
    }

    if (side > GW_ART_SIDE) {
        /* Exact separable box/area downscale with zero dynamic allocation and 1x row reads. */
        double scale = (double)side / (double)GW_ART_SIDE;
        float inv_scale = (float)(1.0 / scale);
        int h_ix0[GW_ART_SIDE];
        int h_ix1[GW_ART_SIDE];
        float h_fw[GW_ART_SIDE];
        float h_lw[GW_ART_SIDE];
        for (int dx = 0; dx < GW_ART_SIDE; dx++) {
            double sx0 = (double)dx * scale;
            double sx1 = (double)(dx + 1) * scale;
            int ix0 = (int)sx0;
            int ix1 = (int)sx1;
            if ((double)ix1 < sx1) {
                ix1++;
            }
            if (ix0 < 0) {
                ix0 = 0;
            }
            if (ix1 > side) {
                ix1 = side;
            }
            double first_hi = (double)(ix0 + 1) < sx1 ? (double)(ix0 + 1) : sx1;
            h_ix0[dx] = ix0;
            h_ix1[dx] = ix1;
            h_fw[dx] = (float)(first_hi - sx0);
            h_lw[dx] = (ix1 - 1 > ix0) ? (float)(sx1 - (double)(ix1 - 1)) : 0.0f;
        }

        float accum[GW_ART_SIDE][3];
        float hrow[GW_ART_SIDE][3];
        int cached_sy = -1;

        for (int dy = 0; dy < GW_ART_SIDE; dy++) {
            double sy0 = (double)dy * scale;
            double sy1 = (double)(dy + 1) * scale;
            int iy0 = (int)sy0;
            int iy1 = (int)sy1;
            if ((double)iy1 < sy1) {
                iy1++;
            }
            if (iy0 < 0) {
                iy0 = 0;
            }
            if (iy1 > side) {
                iy1 = side;
            }
            memset(accum, 0, sizeof(accum));
            double inv_h = 1.0 / (sy1 - sy0);

            for (int sy = iy0; sy < iy1; sy++) {
                double y_lo = (double)sy > sy0 ? (double)sy : sy0;
                double y_hi = (double)(sy + 1) < sy1 ? (double)(sy + 1) : sy1;
                float wy = (float)((y_hi - y_lo) * inv_h);

                if (sy != cached_sy) {
                    const uint8_t *srow = src + ((size_t)(crop_y + sy) * (size_t)src_w + (size_t)crop_x) * 4u;
                    for (int dx = 0; dx < GW_ART_SIDE; dx++) {
                        int ix0 = h_ix0[dx];
                        int ix1 = h_ix1[dx];
                        float rgb[3];
                        gw_premul_dark(srow + (size_t)ix0 * 4u, rgb);
                        float fw = h_fw[dx];
                        float hr = rgb[0] * fw;
                        float hg = rgb[1] * fw;
                        float hb = rgb[2] * fw;
                        for (int sx = ix0 + 1; sx < ix1 - 1; sx++) {
                            gw_premul_dark(srow + (size_t)sx * 4u, rgb);
                            hr += rgb[0];
                            hg += rgb[1];
                            hb += rgb[2];
                        }
                        if (ix1 - 1 > ix0) {
                            float lw = h_lw[dx];
                            gw_premul_dark(srow + (size_t)(ix1 - 1) * 4u, rgb);
                            hr += rgb[0] * lw;
                            hg += rgb[1] * lw;
                            hb += rgb[2] * lw;
                        }
                        hrow[dx][0] = hr * inv_scale;
                        hrow[dx][1] = hg * inv_scale;
                        hrow[dx][2] = hb * inv_scale;
                    }
                    cached_sy = sy;
                }

                for (int dx = 0; dx < GW_ART_SIDE; dx++) {
                    accum[dx][0] += hrow[dx][0] * wy;
                    accum[dx][1] += hrow[dx][1] * wy;
                    accum[dx][2] += hrow[dx][2] * wy;
                }
            }

            uint8_t *drow = dst + (size_t)dy * (size_t)GW_ART_SIDE * 4u;
            for (int dx = 0; dx < GW_ART_SIDE; dx++) {
                drow[4 * dx + 0] = gw_clamp_u8(accum[dx][0]);
                drow[4 * dx + 1] = gw_clamp_u8(accum[dx][1]);
                drow[4 * dx + 2] = gw_clamp_u8(accum[dx][2]);
                drow[4 * dx + 3] = 255;
            }
        }
        return;
    }

    /* Bilinear upscale for smaller sources. */
    float scale = (float)side / (float)GW_ART_SIDE;
    for (int dy = 0; dy < GW_ART_SIDE; dy++) {
        float fy = ((float)dy + 0.5f) * scale - 0.5f;
        int y0 = (int)floorf(fy);
        float ty = fy - (float)y0;
        int y1 = y0 + 1;
        if (y0 < 0) {
            y0 = 0;
        }
        if (y1 < 0) {
            y1 = 0;
        }
        if (y0 >= side) {
            y0 = side - 1;
        }
        if (y1 >= side) {
            y1 = side - 1;
        }
        const uint8_t *srow0 = src + ((size_t)(crop_y + y0) * (size_t)src_w + (size_t)crop_x) * 4u;
        const uint8_t *srow1 = src + ((size_t)(crop_y + y1) * (size_t)src_w + (size_t)crop_x) * 4u;
        uint8_t *drow = dst + (size_t)dy * (size_t)GW_ART_SIDE * 4u;

        for (int dx = 0; dx < GW_ART_SIDE; dx++) {
            float fx = ((float)dx + 0.5f) * scale - 0.5f;
            int x0 = (int)floorf(fx);
            float tx = fx - (float)x0;
            int x1 = x0 + 1;
            if (x0 < 0) {
                x0 = 0;
            }
            if (x1 < 0) {
                x1 = 0;
            }
            if (x0 >= side) {
                x0 = side - 1;
            }
            if (x1 >= side) {
                x1 = side - 1;
            }
            float c00[3], c10[3], c01[3], c11[3];
            gw_premul_dark(srow0 + (size_t)x0 * 4u, c00);
            gw_premul_dark(srow0 + (size_t)x1 * 4u, c10);
            gw_premul_dark(srow1 + (size_t)x0 * 4u, c01);
            gw_premul_dark(srow1 + (size_t)x1 * 4u, c11);
            for (int c = 0; c < 3; c++) {
                float top = c00[c] + (c10[c] - c00[c]) * tx;
                float bot = c01[c] + (c11[c] - c01[c]) * tx;
                drow[4 * dx + c] = gw_clamp_u8(top + (bot - top) * ty);
            }
            drow[4 * dx + 3] = 255;
        }
    }
}

static int gw_cache_find(const gw_art *art, const gw_art_key *key) {
    for (int i = 0; i < GW_ART_CACHE_CAP; i++) {
        if (art->cache[i].used && gw_key_equal(&art->cache[i].key, key)) {
            return i;
        }
    }
    return -1;
}

static int gw_cache_alloc(const gw_art *art, const bool pinned[GW_ART_CACHE_CAP]) {
    for (int i = 0; i < GW_ART_CACHE_CAP; i++) {
        if (!art->cache[i].used) {
            return i;
        }
    }
    int victim = -1;
    uint64_t best_tick = UINT64_MAX;
    for (int i = 0; i < GW_ART_CACHE_CAP; i++) {
        if (pinned[i]) {
            continue;
        }
        if (victim < 0 || art->cache[i].lru_tick < best_tick) {
            victim = i;
            best_tick = art->cache[i].lru_tick;
        }
    }
    return victim;
}

static int gw_art_worker_main(void *userdata) {
    gw_art *art = (gw_art *)userdata;

    SDL_LockMutex(art->mutex);
    for (;;) {
        while (!art->stop && art->desired_count == 0) {
            SDL_WaitCondition(art->cond, art->mutex);
        }
        if (art->stop) {
            break;
        }
        gw_art_job job = art->desired[0];
        for (int i = 1; i < art->desired_count; i++) {
            art->desired[i - 1] = art->desired[i];
        }
        art->desired_count--;
        art->in_flight = true;
        art->in_flight_cancelled = false;
        art->in_flight_token = job.token;
        SDL_UnlockMutex(art->mutex);

        bool ok = true;
        for (int row0 = 0; row0 < GW_ART_SIDE; row0 += GW_ART_STRIP_ROWS) {
            int row1 = row0 + GW_ART_STRIP_ROWS;
            if (row1 > GW_ART_SIDE) {
                row1 = GW_ART_SIDE;
            }
            if (sleeve_v2_render_rows(&job.cover, GW_ART_SIDE, GW_ART_SIDE, row0, row1, art->worker_scratch,
                                      (ptrdiff_t)GW_ART_SIDE * 4) != 0) {
                ok = false;
                break;
            }
            SDL_LockMutex(art->mutex);
            bool aborted = art->stop || art->in_flight_cancelled;
            SDL_UnlockMutex(art->mutex);
            if (aborted) {
                ok = false;
                break;
            }
        }

        SDL_LockMutex(art->mutex);
        if (ok && !art->stop && !art->in_flight_cancelled) {
            int dst_slot = -1;
            for (int j = 0; j < GW_TRACKS; j++) {
                if (!art->completed[j].valid) {
                    dst_slot = j;
                    break;
                }
            }
            if (dst_slot >= 0) {
                uint8_t *tmp = art->completed[dst_slot].pixels;
                art->completed[dst_slot].pixels = art->worker_scratch;
                art->worker_scratch = tmp;
                art->completed[dst_slot].token = job.token;
                art->completed[dst_slot].valid = true;
            }
        }
        art->in_flight = false;
        art->in_flight_cancelled = false;
        art->in_flight_token = 0;
    }
    SDL_UnlockMutex(art->mutex);
    return 0;
}

static void gw_art_drain_completed(gw_art *art) {
    if (art->synchronous) {
        return;
    }
    SDL_LockMutex(art->mutex);
    for (int j = 0; j < GW_TRACKS; j++) {
        if (!art->completed[j].valid) {
            continue;
        }
        uint64_t tok = art->completed[j].token;
        for (int i = 0; i < GW_ART_CACHE_CAP; i++) {
            gw_art_entry *e = &art->cache[i];
            if (e->used && !e->ready && e->pending_token == tok) {
                uint8_t *tmp = e->pixels;
                e->pixels = art->completed[j].pixels;
                art->completed[j].pixels = tmp;
                e->ready = true;
                e->pending_token = 0;
                e->content_gen = ++art->next_gen;
                break;
            }
        }
        art->completed[j].valid = false;
        art->completed[j].token = 0;
    }
    SDL_UnlockMutex(art->mutex);
}

static void gw_art_publish_desired(gw_art *art, const int slot_entry[GW_TRACKS], int count) {
    if (art->synchronous) {
        return;
    }
    gw_art_job needed[GW_TRACKS];
    int needed_count = 0;
    for (int s = 0; s < count; s++) {
        int idx = slot_entry[s];
        if (idx < 0) {
            continue;
        }
        const gw_art_entry *e = &art->cache[idx];
        if (e->ready || e->pending_token == 0) {
            continue;
        }
        bool dup = false;
        for (int k = 0; k < needed_count; k++) {
            if (needed[k].token == e->pending_token) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            needed[needed_count].token = e->pending_token;
            needed[needed_count].cover = e->cover;
            needed_count++;
        }
    }

    SDL_LockMutex(art->mutex);

    /* Drop stale completed receipts that arrived while main thread prepared the frame. */
    for (int j = 0; j < GW_TRACKS; j++) {
        if (!art->completed[j].valid) {
            continue;
        }
        bool still_needed = false;
        for (int k = 0; k < needed_count; k++) {
            if (needed[k].token == art->completed[j].token) {
                still_needed = true;
                break;
            }
        }
        if (!still_needed) {
            art->completed[j].valid = false;
            art->completed[j].token = 0;
        }
    }

    /* Cancel an active worker render if its token is no longer needed. */
    if (art->in_flight && !art->in_flight_cancelled) {
        bool still_needed = false;
        for (int k = 0; k < needed_count; k++) {
            if (needed[k].token == art->in_flight_token) {
                still_needed = true;
                break;
            }
        }
        if (!still_needed) {
            art->in_flight_cancelled = true;
        }
    }

    /* Replace desired queue with only jobs neither actively in flight nor already completed. */
    art->desired_count = 0;
    for (int k = 0; k < needed_count; k++) {
        uint64_t tok = needed[k].token;
        bool already_in_flight = (art->in_flight && !art->in_flight_cancelled && art->in_flight_token == tok);
        bool already_completed = false;
        for (int j = 0; j < GW_TRACKS; j++) {
            if (art->completed[j].valid && art->completed[j].token == tok) {
                already_completed = true;
                break;
            }
        }
        if (!already_in_flight && !already_completed) {
            art->desired[art->desired_count++] = needed[k];
        }
    }

    if (art->desired_count > 0) {
        SDL_SignalCondition(art->cond);
    }
    SDL_UnlockMutex(art->mutex);
}

gw_art *gw_art_open(bool synchronous) {
    gw_art *art = (gw_art *)calloc(1, sizeof(*art));
    if (!art) {
        return NULL;
    }
    art->synchronous = synchronous;
    art->revision = 1;

    art->atlas = (uint8_t *)malloc((size_t)GW_ART_ATLAS_BYTES);
    if (!art->atlas) {
        free(art);
        return NULL;
    }
    gw_fill_atlas_dark(art->atlas);

    int num_tiles = synchronous ? GW_ART_CACHE_CAP : (GW_ART_CACHE_CAP + GW_TRACKS + 1);
    art->tile_slab = (uint8_t *)malloc((size_t)num_tiles * (size_t)GW_ART_TILE_BYTES);
    if (!art->tile_slab) {
        free(art->atlas);
        free(art);
        return NULL;
    }

    for (int i = 0; i < GW_ART_CACHE_CAP; i++) {
        art->cache[i].pixels = art->tile_slab + (size_t)i * (size_t)GW_ART_TILE_BYTES;
    }
    for (int s = 0; s < GW_TRACKS; s++) {
        art->slots[s].empty = true;
        art->slots[s].entry_idx = -1;
        art->slots[s].content_gen = 0;
    }

    if (!synchronous) {
        for (int j = 0; j < GW_TRACKS; j++) {
            art->completed[j].pixels = art->tile_slab + (size_t)(GW_ART_CACHE_CAP + j) * (size_t)GW_ART_TILE_BYTES;
        }
        art->worker_scratch = art->tile_slab + (size_t)(GW_ART_CACHE_CAP + GW_TRACKS) * (size_t)GW_ART_TILE_BYTES;

        art->mutex = SDL_CreateMutex();
        art->cond = SDL_CreateCondition();
        if (!art->mutex || !art->cond) {
            gw_art_close(art);
            return NULL;
        }
        art->worker = SDL_CreateThread(gw_art_worker_main, "gw-art", art);
        if (!art->worker) {
            gw_art_close(art);
            return NULL;
        }
    }

    return art;
}

void gw_art_close(gw_art *art) {
    if (!art) {
        return;
    }
    if (art->worker) {
        SDL_LockMutex(art->mutex);
        art->stop = true;
        art->in_flight_cancelled = true;
        SDL_SignalCondition(art->cond);
        SDL_UnlockMutex(art->mutex);
        SDL_WaitThread(art->worker, NULL);
        art->worker = NULL;
    }
    if (art->cond) {
        SDL_DestroyCondition(art->cond);
        art->cond = NULL;
    }
    if (art->mutex) {
        SDL_DestroyMutex(art->mutex);
        art->mutex = NULL;
    }
    free(art->tile_slab);
    free(art->atlas);
    free(art);
}

static void gw_build_sleeve_key(const gw_track *t, gw_art_key *key, sleeve_v2_cover *cover) {
    int req_family = gw_sanitize_family(t->family);
    (void)sleeve_v2_generate(t->seed, req_family, cover);
    memset(key, 0, sizeof(*key));
    key->kind = GW_ART_SLEEVE;
    key->seed = t->seed;
    key->image_revision = 0;
    key->family = cover->family;
    gw_copy_id(key->id, t->id);
}

static void gw_build_real_key(const gw_track *t, gw_art_key *key) {
    memset(key, 0, sizeof(*key));
    key->kind = GW_ART_REAL;
    key->seed = t->seed;
    key->image_revision = t->image_revision;
    key->family = gw_sanitize_family(t->family);
    gw_copy_id(key->id, t->id);
}

bool gw_art_update(gw_art *art, const gw_frame *frame) {
    if (!art || !frame) {
        return false;
    }

    gw_art_drain_completed(art);

    int count = frame->count;
    if (count < 0) {
        count = 0;
    }
    if (count > GW_TRACKS) {
        count = GW_TRACKS;
    }

    gw_art_key keys[GW_TRACKS];
    sleeve_v2_cover covers[GW_TRACKS];
    int slot_entry[GW_TRACKS];
    bool pinned[GW_ART_CACHE_CAP];
    memset(pinned, 0, sizeof(pinned));
    for (int s = 0; s < GW_TRACKS; s++) {
        slot_entry[s] = -1;
    }

    /* Pass 1: classify each visible slot and pin already-resident cache entries. */
    for (int s = 0; s < count; s++) {
        const gw_track *t = &frame->tracks[s];
        bool has_pixels = (t->rgba != NULL && t->width > 0 && t->height > 0 && t->width <= GW_ART_MAX_DIM &&
                           t->height <= GW_ART_MAX_DIM);
        if (t->image_revision != 0 && has_pixels) {
            gw_build_real_key(t, &keys[s]);
            int idx = gw_cache_find(art, &keys[s]);
            if (idx >= 0) {
                slot_entry[s] = idx;
                pinned[idx] = true;
                art->cache[idx].lru_tick = ++art->lru_clock;
            }
        } else if (t->image_revision != 0 && !has_pixels) {
            gw_build_real_key(t, &keys[s]);
            int idx = gw_cache_find(art, &keys[s]);
            if (idx >= 0) {
                slot_entry[s] = idx;
                pinned[idx] = true;
                art->cache[idx].lru_tick = ++art->lru_clock;
            } else {
                gw_build_sleeve_key(t, &keys[s], &covers[s]);
                idx = gw_cache_find(art, &keys[s]);
                if (idx >= 0) {
                    slot_entry[s] = idx;
                    pinned[idx] = true;
                    art->cache[idx].lru_tick = ++art->lru_clock;
                }
            }
        } else {
            gw_build_sleeve_key(t, &keys[s], &covers[s]);
            int idx = gw_cache_find(art, &keys[s]);
            if (idx >= 0) {
                slot_entry[s] = idx;
                pinned[idx] = true;
                art->cache[idx].lru_tick = ++art->lru_clock;
            }
        }
    }

    /* Pass 2: populate missing entries without evicting any slot pinned in Pass 1. */
    for (int s = 0; s < count; s++) {
        if (slot_entry[s] >= 0) {
            continue;
        }
        int existing = gw_cache_find(art, &keys[s]);
        if (existing >= 0) {
            slot_entry[s] = existing;
            pinned[existing] = true;
            art->cache[existing].lru_tick = ++art->lru_clock;
            continue;
        }

        int idx = gw_cache_alloc(art, pinned);
        if (idx < 0) {
            return false;
        }
        gw_art_entry *e = &art->cache[idx];
        e->used = true;
        e->key = keys[s];
        e->lru_tick = ++art->lru_clock;
        pinned[idx] = true;

        if (keys[s].kind == GW_ART_REAL) {
            const gw_track *t = &frame->tracks[s];
            gw_resample_real(t->rgba, t->width, t->height, e->pixels);
            e->ready = true;
            e->pending_token = 0;
            e->content_gen = ++art->next_gen;
        } else {
            e->cover = covers[s];
            if (art->synchronous) {
                (void)sleeve_v2_render(&e->cover, GW_ART_SIDE, GW_ART_SIDE, e->pixels, (ptrdiff_t)GW_ART_SIDE * 4);
                e->ready = true;
                e->pending_token = 0;
                e->content_gen = ++art->next_gen;
            } else {
                gw_render_placeholder(&e->cover, e->pixels);
                e->ready = false;
                e->pending_token = ++art->next_token;
                e->content_gen = ++art->next_gen;
            }
        }
        slot_entry[s] = idx;
    }

    /* Pass 3: update atlas tiles for changed slots and track visibility/pending state. */
    bool atlas_changed = false;
    bool any_pending = false;
    for (int s = 0; s < GW_TRACKS; s++) {
        if (s >= count) {
            if (!art->slots[s].empty) {
                if (gw_clear_atlas_slot(art->atlas, s)) {
                    atlas_changed = true;
                }
                art->slots[s].empty = true;
                art->slots[s].entry_idx = -1;
                art->slots[s].content_gen = 0;
            }
            continue;
        }

        int idx = slot_entry[s];
        const gw_art_entry *e = &art->cache[idx];
        if (!e->ready) {
            any_pending = true;
        }
        if (art->slots[s].empty || art->slots[s].entry_idx != idx || art->slots[s].content_gen != e->content_gen) {
            if (gw_blit_tile_to_atlas(art->atlas, s, e->pixels)) {
                atlas_changed = true;
            }
            art->slots[s].empty = false;
            art->slots[s].entry_idx = idx;
            art->slots[s].content_gen = e->content_gen;
        }
    }

    if (atlas_changed) {
        art->revision++;
    }
    art->pending = any_pending;

    gw_art_publish_desired(art, slot_entry, count);
    return true;
}

const uint8_t *gw_art_pixels(const gw_art *art) {
    return art ? art->atlas : NULL;
}

uint64_t gw_art_revision(const gw_art *art) {
    return art ? art->revision : 0;
}

bool gw_art_pending(const gw_art *art) {
    return art ? art->pending : false;
}
