#ifndef MUZAITEN_UI_ICONS_H
#define MUZAITEN_UI_ICONS_H

#include "renderer.h"
#include "ui_theme.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Reserved UMBER_IMAGE slot indices (1..63 icons & fallbacks, 64..1463 cover art LRU pool,
 * 1464 Studio thumb, 1465..1475 pre-composited 5-star rating strips,
 * 1476..1599 content-addressed placeholder/1 ThumbHash LRU pool). */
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
    MZT_IMG_PENCIL = 55,
    MZT_IMG_KEY = 56,
    MZT_IMG_SERVER = 57,
    MZT_IMG_WAVE = 58,
    MZT_IMG_PLUS = 59,
    MZT_IMG_HOME = 60,

    /* Cover art LRU pool bounds (64..1463; 1464 reserved for MZT_STUDIO_THUMB_IMAGE_REF) */
    MZT_IMG_COVER_BASE = MZT_RENDERER_COVER_BASE,
    MZT_IMG_COVER_MAX = MZT_RENDERER_COVER_MAX,

    /* Pre-composited 5-star rating strips (11 half-star states 0..10, theme-synced) */
    MZT_IMG_STAR_STRIP_TABLE_BASE = 1465, /* 1465..1475: step=18, sz=16 */
    MZT_IMG_STAR_STRIP_MAX = 1475,

    /* Content-addressed placeholder/1 ThumbHash LRU pool (1476..1599, 124 slots, outside cover LRU) */
    MZT_IMG_PLACEHOLDER_BASE = 1476,
    MZT_IMG_PLACEHOLDER_MAX = 1599,
} mzt_icon_slot;

enum {
    MZT_COVER_CACHE_SLOTS = 1400,
    MZT_COVER_KEY_CAP = 384,
    MZT_COVER_PATH_CAP = 512,
    MZT_PLACEHOLDER_POOL_SLOTS = 124,
    MZT_COVER_HASH_CAP = 4096,
    MZT_COVER_FALLBACK_BUCKETS = 1024,
    MZT_COVER_RESIDENT_BUDGET_BYTES = 160U * 1024U * 1024U,
    MZT_ICON_MAX_WORKERS = 4,
    MZT_DECODE_PENDING_LIMIT = 128,
    MZT_DECODE_RESULT_LIMIT = 48,
    MZT_DECODE_RESULT_BYTES = 12U * 1024U * 1024U,
    MZT_DECODE_CRITICAL_RESERVE = 2,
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
    char key[MZT_COVER_KEY_CAP];
    char file_path[MZT_COVER_PATH_CAP];
    char content_id[65];
    uint64_t identity_hash;
    uint32_t slot;        /* 0 if miss (no sidecar PNG on disk), else MZT_IMG_COVER_BASE.. */
    uint32_t pixel_bytes; /* w * h * 4 resident byte footprint */
    uint16_t bucket_px;
    uint8_t avg_r;
    uint8_t avg_g;
    uint8_t avg_b;
    uint64_t last_used;
    uint64_t resident_id;
    int64_t file_mtime_sec;
    int64_t file_mtime_nsec;
    int64_t file_size;
    uint64_t critical_frame;
    uint64_t trace_id;
    double queued_ms;
    double uploaded_ms;
    double retry_ms;      /* earliest next read of a file that could not be decoded */
    bool has_file_stat;
    bool stale;
    bool occupied;
    bool is_sidecar;
} mzt_cover_entry;

typedef struct mzt_png_presentation {
    uint64_t key_hash;
    uint64_t resident_id;
    uint64_t last_used;
    uint32_t slot;
} mzt_png_presentation;

typedef struct mzt_icon_decode_job {
    char cache_key[MZT_COVER_KEY_CAP];
    char path[PATH_MAX];
    char content_id[65];
    uint64_t identity_hash;
    int max_dim;
    bool is_sidecar;
    bool is_critical;
    uint64_t trace_id;
    double queued_ms;
    uint64_t last_requested_frame;
} mzt_icon_decode_job;

typedef struct mzt_icon_decode_result {
    char cache_key[MZT_COVER_KEY_CAP];
    char file_path[MZT_COVER_PATH_CAP];
    char content_id[65];
    uint64_t identity_hash;
    uint8_t *rgba;
    char *enoent_path;
    int width;
    int height;
    int bucket_px;
    uint8_t avg_r;
    uint8_t avg_g;
    uint8_t avg_b;
    int64_t file_mtime_sec;
    int64_t file_mtime_nsec;
    int64_t file_size;
    bool has_file_stat;
    bool ok;
    bool enoent;
    bool is_opaque;
    bool is_sidecar;
    bool is_critical;
    uint64_t trace_id;
    double queued_ms;
    uint64_t last_requested_frame;
} mzt_icon_decode_result;

typedef struct mzt_icon_bank mzt_icon_bank;

typedef struct mzt_icon_worker_arg {
    mzt_icon_bank *bank;
    int worker_idx;
} mzt_icon_worker_arg;

typedef struct mzt_placeholder_pool_slot {
    uint64_t hash;
    uint8_t bytes[48];
    uint8_t len;
    uint64_t last_used;
    uint64_t last_frame; /* frame_epoch of the last use */
    bool used;
} mzt_placeholder_pool_slot;

struct mzt_icon_bank {
    bool static_uploaded;
    bool theme_uploaded;
    mzt_theme_id uploaded_theme;
    uint32_t uploaded_star_filled;
    uint32_t uploaded_star_empty;
    uint32_t uploaded_accent;
    int uploaded_scale_key;
    uint64_t lru_clock;
    size_t resident_bytes;
    mzt_cover_entry *covers; /* Heap-allocated MZT_COVER_CACHE_SLOTS entries */
    int16_t cover_hash[MZT_COVER_HASH_CAP];
    int cover_hash_live;
    int cover_hash_tombstones;
    int16_t cover_cid_heads[MZT_COVER_FALLBACK_BUCKETS];
    int16_t cover_cid_next[MZT_COVER_CACHE_SLOTS];
    int16_t cover_id_heads[MZT_COVER_FALLBACK_BUCKETS];
    int16_t cover_id_next[MZT_COVER_CACHE_SLOTS];
    mzt_png_presentation png_presentations[MZT_PNG_PRESENTATION_BUCKETS][MZT_PNG_PRESENTATION_WAYS];
    mzt_sidecar_miss_entry sidecar_misses[MZT_SIDECAR_MISS_CAP];
    mzt_placeholder_pool_slot placeholder_pool[MZT_PLACEHOLDER_POOL_SLOTS];
    uint64_t placeholder_tick;
    char **enoent_paths;
    size_t enoent_count;
    size_t enoent_cap;

    /* Async background cover image decode worker pool (2..4 pthreads; disabled when sync_decode == true) */
    bool sync_decode;
    bool sync_inited;
    bool worker_started;
    bool worker_stop;
    int worker_count;
    uint32_t ready_event;
    bool trace_enabled;
    uint64_t frame_epoch;
    pthread_t worker_threads[MZT_ICON_MAX_WORKERS];
    mzt_icon_worker_arg worker_args[MZT_ICON_MAX_WORKERS];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    mzt_icon_decode_job *pending;
    size_t pending_count;
    unsigned critical_dispatches;
    unsigned critical_uploads;
    char inflight_keys[MZT_ICON_MAX_WORKERS][MZT_COVER_KEY_CAP];
    uint64_t inflight_requested_frames[MZT_ICON_MAX_WORKERS];
    bool inflight_critical[MZT_ICON_MAX_WORKERS];
    bool has_inflight[MZT_ICON_MAX_WORKERS];
    mzt_icon_decode_result *completed;
    size_t completed_count;
    /* Reservations include running workers and the result borrowed by the upload pump. */
    size_t reserved_count;
    size_t reserved_bytes;
};

void mzt_icon_bank_init(mzt_icon_bank *bank);
void mzt_icon_bank_destroy(mzt_icon_bank *bank);
void mzt_icon_bank_set_sync_decode(mzt_icon_bank *bank, bool sync_decode);
void mzt_icon_bank_begin_frame(mzt_icon_bank *bank);
/* Retire work untouched by any resolver in the complete display list. */
void mzt_icon_bank_end_frame(mzt_icon_bank *bank);
void mzt_icon_bank_trace_submission(mzt_icon_bank *bank, const umber_frame *frame, int width, int height);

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

/* Rehydrates straight-RGBA8 pixels for a resident cover slot on demand (for backend replay / UMBF).
 * Caller must free() the returned buffer. */
uint8_t *mzt_icon_bank_rehydrate_cover_rgba(void *ctx, uint32_t slot, int *out_w, int *out_h);

/* Keeps the last presented image for a cover identity until its next artwork file is ready. */
uint32_t mzt_icon_bank_resolve_png_presented(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                             const char *png_path, const char *display_key, int target_phys_px,
                                             uint8_t *out_r, uint8_t *out_g, uint8_t *out_b);

/* Extended presentation resolver with content_id/identity cross-tier frame-0 fallback and critical flag. */
uint32_t mzt_icon_bank_resolve_png_presented_ex(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                                const char *png_path, const char *display_key,
                                                const char *content_id, bool is_critical,
                                                int target_phys_px,
                                                uint8_t *out_r, uint8_t *out_g, uint8_t *out_b);

/* Looks up any already-resident cover tier matching content_id or display_key (O(1) frame-0 fallback). */
uint32_t mzt_icon_bank_find_resident_fallback(mzt_icon_bank *bank, const char *content_id,
                                              const char *identity_key, int target_phys_px,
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

/* Decodes Swatch 0 (dominant OKLab color) of a music-data palette/1 blob to sRGB [0..255].
 * Validates length, swatch count [1..5], and 1024-cell sum; returns false on malformed input. */
bool mzt_palette1_dominant_rgb(const uint8_t *bytes, size_t len, uint8_t *r, uint8_t *g, uint8_t *b);

/* Validates a music-data placeholder/1 ThumbHash header and exact byte length without decoding pixels. */
bool mzt_placeholder1_validate(const uint8_t *bytes, size_t len);

/* Decodes a music-data placeholder/1 ThumbHash blob to an opaque <= 32px long-side RGBA8888 image.
 * Caller owns *out_rgba and frees it with free(). Returns false on malformed input. */
bool mzt_placeholder1_decode_rgba(const uint8_t *bytes, size_t len,
                                  uint8_t **out_rgba, int *out_w, int *out_h);

/* Resolves a music-data placeholder/1 ThumbHash blob into the 124-slot content-addressed
 * placeholder LRU pool (MZT_IMG_PLACEHOLDER_BASE..MZT_IMG_PLACEHOLDER_MAX).
 * Identical ThumbHash bytes share one cached texture slot with zero decode or upload on hits.
 * Returns the resolved slot ID on success, or 0 on invalid/malformed input. */
uint32_t mzt_icon_bank_resolve_placeholder(mzt_icon_bank *bank, mzt_renderer *r,
                                           const uint8_t *bytes, size_t len);

#endif
