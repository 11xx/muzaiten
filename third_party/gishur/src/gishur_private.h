#ifndef GISHUR_PRIVATE_H
#define GISHUR_PRIVATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "suhush/suhush.h"
#include "gishur.h"

typedef struct gishur_cache_key {
    gishur_id id;
    gishur_rev decl_rev;
    gishur_rev env_rev;
    uint32_t max_w_bits;
    uint32_t max_h_bits;
    uint32_t style_id;
    uint32_t flags;
} gishur_cache_key;

typedef struct gishur_cache_entry {
    gishur_cache_key key;
    gishur_paragraph_result result;
    bool occupied;
} gishur_cache_entry;

struct gishur_cache {
    gishur_cache_entry *entries;
    uint32_t capacity;
    uint32_t count;
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
};

typedef struct gishur_pos_node {
    uint32_t parent;
    uint32_t first_child;
    uint32_t last_child;
    uint32_t prev_sibling;
    uint32_t next_sibling;
    uint32_t topo_order;
    float solved_width;
    float solved_height;
    gishur_edges padding;
    float gap;
    uint8_t algo;
    uint8_t axis;
    uint8_t main_align;
    uint8_t cross_align;
} gishur_pos_node;

typedef struct gishur_topo_slot {
    gishur_reasons *reasons;
    gishur_id *ids;
    gishur_paragraph_entry *paragraphs;
    gishur_pos_node *pos_nodes;
    uint32_t *scroll_table;
    uint32_t scroll_table_cap;
    uint32_t scroll_count;
    uint32_t paragraph_count;
    bool scroll_overflow;
    bool has_popovers;
} gishur_topo_slot;

typedef struct gishur_pos_slot {
    gishur_box *boxes;
    gishur_attach *attachments;
    uint64_t sequence;
    float viewport_width;
    float viewport_height;
    uint32_t mode_flags;
    uint32_t node_count;
    uint32_t attach_count;
} gishur_pos_slot;

typedef struct gishur_scratch {
    uint32_t *first_child;
    uint32_t *last_child;
    uint32_t *next_sibling;
    uint32_t *child_count;
    uint32_t *depth;
    uint32_t *topo_order;
    uint8_t *visited;
    float *width;
    float *min_width;
    float *height;
    float *min_height;
    uint8_t *reason_x;
    uint8_t *reason_y;
    uint32_t *box_flags;
    uint32_t *para_index;
    uint32_t *work_children;
    uint8_t *work_active;
} gishur_scratch;

struct gishur_ctx {
    gishur_limits limits;
    SUHUSH_SYM(arena) arena;
    gishur_topo_slot topo_slots[2];
    gishur_pos_slot pos_slots[2];
    uint32_t active_topo;
    uint32_t active_pos;
    uint64_t next_sequence;
    struct gishur_cache cache;

    gishur_decl *staged_decls;
    gishur_attach *staged_attachments;
    uint32_t staged_decl_count;
    uint32_t staged_attach_count;
    gishur_solve_config staged_config;
    bool building_frame;

    gishur_decl *retained_decls;
    gishur_attach *retained_attachments;
    uint32_t retained_decl_count;
    uint32_t retained_attach_count;

    gishur_scratch scratch;
};

void gishur_internal_cache_init(struct gishur_cache *cache, gishur_cache_entry *entries, uint32_t capacity);
void gishur_internal_cache_clear(struct gishur_cache *cache);
bool gishur_internal_cache_lookup(struct gishur_cache *cache, const gishur_cache_key *key,
                                  gishur_paragraph_result *out_result);
void gishur_internal_cache_store(struct gishur_cache *cache, const gishur_cache_key *key,
                                 const gishur_paragraph_result *result);

gishur_status gishur_internal_solve_tree(gishur_ctx *ctx, const gishur_solve_config *config, const gishur_decl *decls,
                                         uint32_t decl_count, const gishur_attach *attachments, uint32_t attach_count,
                                         gishur_topo_slot *dst_topo, gishur_pos_slot *dst_pos);

#endif
