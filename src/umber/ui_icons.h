#ifndef MUZAITEN_UI_ICONS_H
#define MUZAITEN_UI_ICONS_H

#include "renderer.h"
#include "ui_theme.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Reserved UMBER_IMAGE slot indices (1..63 icons & fallbacks, 64..510 cover art LRU pool, 511 Studio thumb). */
typedef enum mzt_icon_slot {
    MZT_IMG_STAR_FULL = 1,
    MZT_IMG_STAR_HALF = 2,
    MZT_IMG_STAR_HALF_SEL = 3,
    MZT_IMG_STAR_EMPTY = 4,
    MZT_IMG_HEART_OUTLINE = 5,
    MZT_IMG_HEART_FILLED = 6,
    MZT_IMG_DISLIKE = 7,
    MZT_IMG_CHEVRON_DOWN = 8,
    MZT_IMG_CHEVRON_RIGHT = 9,
    MZT_IMG_UP_ARROW = 10,
    MZT_IMG_CHECK = 11,
    MZT_IMG_CLEAR_X = 12,

    /* 7 NavigationBar icons (exact 16x16 @ 2x DPR geometry from Qt NavigationBar.cpp) */
    MZT_IMG_NAV_QUEUE = 13,
    MZT_IMG_NAV_LIBRARY = 14,
    MZT_IMG_NAV_PLAYLISTS = 15,
    MZT_IMG_NAV_SEARCH = 16,
    MZT_IMG_NAV_FILES = 17,
    MZT_IMG_NAV_HISTORY = 18,
    MZT_IMG_NAV_EXTENSION = 19,

    /* Transport & playback mode icons */
    MZT_IMG_PREV = 20,
    MZT_IMG_PLAY = 21,
    MZT_IMG_PAUSE = 22,
    MZT_IMG_NEXT = 23,
    MZT_IMG_VOL_MUTE = 24,
    MZT_IMG_VOL_LOW = 25,
    MZT_IMG_VOL_MED = 26,
    MZT_IMG_VOL_HIGH = 27,
    MZT_IMG_REPEAT = 28,
    MZT_IMG_REPEAT_ONE = 29,
    MZT_IMG_SHUFFLE = 30,
    MZT_IMG_SHUFFLE_LIB = 31,
    MZT_IMG_SHUFFLE_RADIO = 32,
    MZT_IMG_RADIO = 33,

    /* View & control icons */
    MZT_IMG_MUSIC_NOTE = 34,
    MZT_IMG_PERSON = 35,
    MZT_IMG_DISC = 36,
    MZT_IMG_FOLDER_OUTLINE = 37,
    MZT_IMG_FOLDER_FILLED = 38,
    MZT_IMG_DOCUMENT = 39,
    MZT_IMG_TRASH = 40,
    MZT_IMG_PLAY_OVERLAY = 41,
    MZT_IMG_TRI_DOWN = 42,
    MZT_IMG_TRI_RIGHT = 43,
    MZT_IMG_POINTER_UP = 44,
    MZT_IMG_FILTER = 45,
    MZT_IMG_SORT = 46,
    MZT_IMG_COLUMNS = 47,

    /* Vinyl-peeking-from-sleeve album fallback artwork */
    MZT_IMG_ALBUM_FALLBACK_LIGHT = 48,
    MZT_IMG_ALBUM_FALLBACK_DARK = 49,
    MZT_IMG_ALERT = 50,
    MZT_IMG_CHEVRON_UP = 51,
    MZT_IMG_CHEVRON_LEFT = 52,
    MZT_IMG_CLOSE_X = 53,
    MZT_IMG_AUTOPLAY = 54,

    /* Cover art LRU pool bounds (64..510; 511 reserved for MZT_STUDIO_THUMB_IMAGE_REF) */
    MZT_IMG_COVER_BASE = 64,
    MZT_IMG_COVER_MAX = 510,

    /* Pre-composited 5-star rating strips (11 half-star states 0..10, theme-synced) */
    MZT_IMG_STAR_STRIP_TABLE_BASE = 512, /* 512..522: step=18, sz=16 */
    MZT_IMG_STAR_STRIP_MAX = 522,
} mzt_icon_slot;

enum {
    MZT_COVER_CACHE_SLOTS = 446,
    MZT_COVER_HASH_CAP = 1024,
    MZT_PNG_PRESENTATION_BUCKETS = 256,
    MZT_PNG_PRESENTATION_WAYS = 4,
    MZT_SIDECAR_MISS_CAP = 1024,
    MZT_SIDECAR_MISS_MASK = MZT_SIDECAR_MISS_CAP - 1,
};

typedef struct mzt_sidecar_miss_entry {
    uint64_t hash;
    int bucket;
    uint32_t len;
    char sample[64];
    bool valid;
} mzt_sidecar_miss_entry;

typedef struct mzt_cover_entry {
    char key[384];
    uint32_t slot;        /* 0 if miss (no sidecar PNG on disk), else MZT_IMG_COVER_BASE.. */
    uint8_t avg_r;
    uint8_t avg_g;
    uint8_t avg_b;
    uint64_t last_used;
    uint64_t resident_id;
    int64_t file_mtime_sec;
    int64_t file_mtime_nsec;
    int64_t file_size;
    bool has_file_stat;
    bool stale;
    bool occupied;
} mzt_cover_entry;

typedef struct mzt_png_presentation {
    uint64_t key_hash;
    uint64_t resident_id;
    uint64_t last_used;
    uint32_t slot;
} mzt_png_presentation;

typedef struct mzt_icon_decode_job {
    char cache_key[384];
    char path[PATH_MAX];
    int max_dim;
    bool is_sidecar;
    uint64_t generation;
    uint64_t last_requested_frame;
} mzt_icon_decode_job;

typedef struct mzt_icon_decode_result {
    char cache_key[384];
    uint8_t *rgba;
    char *enoent_path;
    int width;
    int height;
    uint8_t avg_r;
    uint8_t avg_g;
    uint8_t avg_b;
    int64_t file_mtime_sec;
    int64_t file_mtime_nsec;
    int64_t file_size;
    bool has_file_stat;
    bool ok;
    bool enoent;
    bool is_sidecar;
    uint64_t generation;
    uint64_t last_requested_frame;
} mzt_icon_decode_result;

typedef struct mzt_icon_bank {
    bool static_uploaded;
    bool theme_uploaded;
    mzt_theme_id uploaded_theme;
    uint32_t uploaded_star_filled;
    uint32_t uploaded_star_empty;
    uint32_t uploaded_accent;
    int uploaded_scale_key;
    uint64_t lru_clock;
    mzt_cover_entry covers[MZT_COVER_CACHE_SLOTS];
    int16_t cover_hash[MZT_COVER_HASH_CAP];
    mzt_png_presentation png_presentations[MZT_PNG_PRESENTATION_BUCKETS][MZT_PNG_PRESENTATION_WAYS];
    mzt_sidecar_miss_entry sidecar_misses[MZT_SIDECAR_MISS_CAP];
    char **enoent_paths;
    size_t enoent_count;
    size_t enoent_cap;

    /* Async background cover image decode worker (disabled when sync_decode == true) */
    bool sync_decode;
    bool sync_inited;
    bool worker_started;
    bool worker_stop;
    uint64_t invalidation_gen;
    uint64_t frame_epoch;
    pthread_t worker_thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    mzt_icon_decode_job *pending;
    size_t pending_count;
    size_t pending_cap;
    char inflight_key[384];
    uint64_t inflight_requested_frame;
    bool has_inflight;
    mzt_icon_decode_result *completed;
    size_t completed_count;
    size_t completed_cap;
} mzt_icon_bank;

void mzt_icon_bank_init(mzt_icon_bank *bank);
void mzt_icon_bank_destroy(mzt_icon_bank *bank);
void mzt_icon_bank_set_sync_decode(mzt_icon_bank *bank, bool sync_decode);
void mzt_icon_bank_begin_frame(mzt_icon_bank *bank);

/* Uploads up to max_uploads_per_frame completed background image decodes into R.
 * Returns true if at least one cover texture landed or an evicted file failed with ENOENT. */
bool mzt_icon_bank_pump_decoded(mzt_icon_bank *bank, mzt_renderer *r, int max_uploads_per_frame);

/* Pops one runtime artwork path whose decode failed with ENOENT (for example after disk LRU eviction).
 * Returns false when no pending ENOENT notifications remain. */
bool mzt_icon_bank_pop_enoent(mzt_icon_bank *bank, char out_path[PATH_MAX]);

/* Returns true if async cover decodes are queued, in flight, or awaiting GPU upload. */
bool mzt_icon_bank_has_pending(mzt_icon_bank *bank);

/* Ensures all DPI-scaled crisp UI icons & vinyl fallbacks are uploaded to R for TH.
 * Static white-mask icons upload once per DPI scale; theme-dependent multi-color icons regenerate on theme/DPI switch. */
void mzt_icon_bank_sync(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th);

/* Exact rounded physical pixel extent for a logical UI icon dimension at DPI_SCALE. */
int mzt_icon_phys_px(float logical_px, float dpi_scale);

/* Bucketed cover-art texture resolution for a physical draw extent (in-memory area downsampling). */
int mzt_cover_bucket_px(int phys_px);

/* Rasterizes the nav.queue 3-bar icon alpha mask (SZ x SZ bytes) with integer bar thickness and symmetric spacing. */
void mzt_icon_raster_nav_queue_alpha(int sz, uint8_t *out_alpha);

/* Resolves a track's sidecar cover image (cover/folder/front/album PNG or JPEG beside audio_path)
 * into an LRU UMBER_IMAGE slot area-downsampled in memory for TARGET_PHYS_PX (<=0 uses default full tier).
 * Never modifies files on disk. */
uint32_t mzt_icon_bank_resolve_cover_sized(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                           const char *audio_path, const char *album_key,
                                           int target_phys_px,
                                           uint8_t *out_r, uint8_t *out_g, uint8_t *out_b);

/* Resolves a track's sidecar cover image using default full-res tier. */
uint32_t mzt_icon_bank_resolve_cover(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                     const char *audio_path, const char *album_key,
                                     uint8_t *out_r, uint8_t *out_g, uint8_t *out_b);

/* Loads a runtime-resolved local JPEG/PNG artwork path into an LRU UMBER_IMAGE slot area-downsampled
 * in memory for TARGET_PHYS_PX (<=0 uses default full tier). Never modifies files on disk. */
uint32_t mzt_icon_bank_resolve_png_file_sized(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                              const char *png_path, int target_phys_px,
                                              uint8_t *out_r, uint8_t *out_g, uint8_t *out_b);

/* Keeps the last presented image for a cover identity until its next artwork file is ready. */
uint32_t mzt_icon_bank_resolve_png_presented(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                             const char *png_path, const char *display_key, int target_phys_px,
                                             uint8_t *out_r, uint8_t *out_g, uint8_t *out_b);

/* Loads a runtime-resolved local JPEG/PNG artwork path using default full-res tier. */
uint32_t mzt_icon_bank_resolve_png_file(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                        const char *png_path,
                                        uint8_t *out_r, uint8_t *out_g, uint8_t *out_b);

/* Invalidates a cached runtime artwork entry (or all runtime artwork entries when png_path is NULL/empty)
 * so refreshed artwork files reload cleanly on the next frame. */
void mzt_icon_bank_invalidate_png(mzt_icon_bank *bank, const char *png_path);

/* Maps a mzt_view to its NavigationBar UMBER_IMAGE icon slot. */
uint32_t mzt_icon_slot_for_nav(mzt_view view);

#endif
