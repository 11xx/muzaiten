/* Internal text shaping, measurement and FreeType glyph atlas for umber's core. */
#ifndef UMBER_TEXT_H
#define UMBER_TEXT_H

#include "backend.h"

typedef struct umber_text umber_text;

typedef struct umber_placed {
    float quad[4];
    float uv[4];
    bool colour;
    bool minified;
} umber_placed;

umber_text *umber_text_open(const umber_face *faces, int count, char *why, size_t why_size);
void umber_text_close(umber_text *t);
void umber_text_set_continuous(umber_text *t, bool continuous);
void umber_text_set_quarter(umber_text *t, bool enabled);
bool umber_text_get_continuous(const umber_text *t);

/* Starts tile pinning for an intake attempt. Reset cache counters on the first attempt. */
void umber_text_begin(umber_text *t, bool reset_counters);
bool umber_text_retry(umber_text *t);
void umber_text_end(umber_text *t);

/* Grows OUT as needed, skips glyphs provably outside CLIP (if non-NULL), and returns count or -1. */
int umber_text_place(umber_text *t, const char *text, uint32_t length, float size, int weight, uint32_t family,
                     const float box[4], const float clip[4], bool pen_on_edge, umber_placed **out, int *capacity,
                     float *right);

/* Returns the first sticky text error, or NULL if none. */
const char *umber_text_error(const umber_text *t);

bool umber_measure_checked(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family,
                           float wrap, uint32_t *breaks, uint32_t capacity, umber_extent *out);
bool umber_text_measure(umber_text *t, const char *text, uint32_t length, float size, int weight, uint32_t family,
                        float wrap, uint32_t *breaks, uint32_t capacity, umber_extent *out);
bool umber_text_query_hit(umber_text *t, const char *text, uint32_t length, float size, int weight, uint32_t family,
                          float x, umber_text_hit_result *out);
bool umber_text_query_caret(umber_text *t, const char *text, uint32_t length, float size, int weight, uint32_t family,
                            uint32_t byte_offset, umber_text_caret_rect *out);
uint32_t umber_text_query_selection(umber_text *t, const char *text, uint32_t length, float size, int weight,
                                    uint32_t family, uint32_t start_byte, uint32_t end_byte,
                                    umber_text_sel_rect *out_rects, uint32_t capacity);

uint64_t umber_text_atlas_generation(const umber_text *t);
/* Returns atlas R8 texels, writes bounding DIRTY (x, y, w, h) and disjoint RECTS (x, y, w, h). */
const uint8_t *umber_text_atlas(umber_text *t, int32_t dirty[4], int32_t rects[UMBER_ATLAS_DIRTY_MAX][4],
                                uint32_t *rect_count);
void umber_text_uploaded(umber_text *t);

typedef struct umber_text_stats {
    uint64_t run_cache_resets;
    uint64_t run_nursery_resets;
    uint64_t run_hot_rotations;
    uint64_t run_evictions;
    uint64_t run_promotions;
    uint64_t measure_hits;
    uint64_t measure_misses;
    uint64_t measure_nursery_resets;
    uint64_t measure_hot_rotations;
    uint64_t measure_evictions;
    uint64_t measure_promotions;
} umber_text_stats;

void umber_text_take(umber_text *t, umber_record *record);
void umber_text_take_measuring(umber_text *t, umber_record *record);
void umber_text_stats_get(const umber_text *t, umber_text_stats *out);
uint64_t umber_text_run_epoch(const umber_text *t);
bool umber_text_frame_cache_info(const umber_text *t, uint16_t *tile_mask, uint32_t *atlas_hits, uint32_t *run_hits);
void umber_text_reuse_frame(umber_text *t, uint16_t tile_mask, uint32_t atlas_hits, uint32_t run_hits);

#endif
