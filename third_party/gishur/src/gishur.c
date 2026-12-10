#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

#ifdef __FAST_MATH__
#error "gishur requires IEEE-754 floating-point arithmetic; disable -ffast-math"
#endif

#include "src/gishur_private.h"

#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static const char *const status_names[] = {
    [GISHUR_OK] = "ok",
    [GISHUR_ERR_INVALID_ARG] = "invalid_arg",
    [GISHUR_ERR_NO_CAPACITY] = "no_capacity",
    [GISHUR_ERR_OVERFLOW] = "overflow",
    [GISHUR_ERR_DEPTH_LIMIT] = "depth_limit",
    [GISHUR_ERR_BUDGET_EXCEEDED] = "budget_exceeded",
    [GISHUR_ERR_CYCLE] = "cycle",
    [GISHUR_ERR_INVALID_TREE] = "invalid_tree",
    [GISHUR_ERR_TEXT_MEASURE] = "text_measure",
    [GISHUR_ERR_STATE] = "state",
};
GISHUR_STATIC_ASSERT(sizeof status_names / sizeof *status_names == GISHUR_STATUS_COUNT, "status_names length");

static const char *const reason_names[] = {
    [GISHUR_REASON_NONE] = "none",
    [GISHUR_REASON_FIXED] = "fixed",
    [GISHUR_REASON_FIT_CONTENT] = "fit_content",
    [GISHUR_REASON_FIT_TEXT] = "fit_text",
    [GISHUR_REASON_PERCENT] = "percent",
    [GISHUR_REASON_GROW_WATERFILL] = "grow_waterfill",
    [GISHUR_REASON_GROW_PROPORTIONAL] = "grow_proportional",
    [GISHUR_REASON_SHRINK_WATERFILL] = "shrink_waterfill",
    [GISHUR_REASON_SHRINK_PROPORTIONAL] = "shrink_proportional",
    [GISHUR_REASON_STRETCH] = "stretch",
    [GISHUR_REASON_CLAMP_MIN] = "clamp_min",
    [GISHUR_REASON_CLAMP_MAX] = "clamp_max",
    [GISHUR_REASON_CACHED] = "cached",
};
GISHUR_STATIC_ASSERT(sizeof reason_names / sizeof *reason_names == GISHUR_REASON_COUNT, "reason_names length");

GISHUR_STATIC_ASSERT(alignof(gishur_box) <= alignof(gishur_ctx), "box align");
GISHUR_STATIC_ASSERT(alignof(gishur_reasons) <= alignof(gishur_ctx), "reasons align");
GISHUR_STATIC_ASSERT(alignof(gishur_id) <= alignof(gishur_ctx), "id align");
GISHUR_STATIC_ASSERT(alignof(gishur_attach) <= alignof(gishur_ctx), "attach align");
GISHUR_STATIC_ASSERT(alignof(gishur_paragraph_entry) <= alignof(gishur_ctx), "paragraph align");
GISHUR_STATIC_ASSERT(alignof(gishur_decl) <= alignof(gishur_ctx), "decl align");
GISHUR_STATIC_ASSERT(alignof(gishur_cache_entry) <= alignof(gishur_ctx), "cache entry align");
GISHUR_STATIC_ASSERT(alignof(gishur_pos_node) <= alignof(gishur_ctx), "pos_node align");

static bool limits_valid(const gishur_limits *lim) {
    return lim != NULL && lim->max_nodes > 0U && lim->max_depth > 0U && lim->max_evals > 0U;
}

static SUHUSH_SYM(storage_kind) storage_kind_to_base(gishur_storage_kind kind) {
    switch (kind) {
    case GISHUR_STORAGE_RAW_BYTES:
        return SUHUSH_STORAGE_RAW_BYTES;
    case GISHUR_STORAGE_ALLOCATED:
        return SUHUSH_STORAGE_ALLOCATED;
    case GISHUR_STORAGE_TYPED_POOL:
        return SUHUSH_STORAGE_TYPED_POOL;
    }
    return SUHUSH_STORAGE_RAW_BYTES;
}

static bool plan_reserve(size_t *offset, size_t count, size_t elem_size, size_t elem_align) {
    if (count == 0U) {
        return true;
    }
    size_t aligned = 0U;
    size_t bytes = 0U;
    size_t next = 0U;
    if (!SUHUSH_SYM(align_up)(*offset, elem_align, &aligned)) {
        return false;
    }
    if (!SUHUSH_SYM(size_mul)(count, elem_size, &bytes)) {
        return false;
    }
    if (!SUHUSH_SYM(size_add)(aligned, bytes, &next)) {
        return false;
    }
    *offset = next;
    return true;
}

typedef struct mem_plan_entry {
    size_t count;
    size_t elem_size;
    size_t elem_align;
} mem_plan_entry;

static bool plan_reserve_list(size_t *offset, const mem_plan_entry *items, size_t item_count) {
    for (size_t i = 0U; i < item_count; i++) {
        if (!plan_reserve(offset, items[i].count, items[i].elem_size, items[i].elem_align)) {
            return false;
        }
    }
    return true;
}

static bool compute_scroll_table_cap(const gishur_limits *lim, uint32_t *out_cap) {
    uint32_t bound = (lim->max_attachments < lim->max_nodes) ? lim->max_attachments : lim->max_nodes;
    if (bound == 0U) {
        *out_cap = 0U;
        return true;
    }
    if (bound > (UINT32_MAX / 4U)) {
        return false;
    }
    uint32_t want = bound * 2U;
    uint32_t cap = 8U;
    while (cap < want) {
        cap *= 2U;
    }
    *out_cap = cap;
    return true;
}

size_t gishur_required_memory(const gishur_limits *limits) {
    if (!limits_valid(limits)) {
        return 0U;
    }
    uint32_t scroll_cap = 0U;
    size_t n = (size_t)limits->max_nodes;
    size_t a = (size_t)limits->max_attachments;
    size_t c = (size_t)limits->max_cache_entries;
    size_t n9 = 0U;
    size_t n4 = 0U;
    if (!compute_scroll_table_cap(limits, &scroll_cap) || !SUHUSH_SYM(size_mul)(n, 9U, &n9) ||
        !SUHUSH_SYM(size_mul)(n, 4U, &n4)) {
        return 0U;
    }
    const mem_plan_entry slot_items[] = {
        {n, sizeof(gishur_reasons), alignof(gishur_reasons)},
        {n, sizeof(gishur_id), alignof(gishur_id)},
        {n, sizeof(gishur_paragraph_entry), alignof(gishur_paragraph_entry)},
        {n, sizeof(gishur_pos_node), alignof(gishur_pos_node)},
        {(size_t)scroll_cap, sizeof(uint32_t), alignof(uint32_t)},
        {n, sizeof(gishur_box), alignof(gishur_box)},
        {a, sizeof(gishur_attach), alignof(gishur_attach)},
    };
    const mem_plan_entry tail_items[] = {
        {c, sizeof(gishur_cache_entry), alignof(gishur_cache_entry)},
        {n, sizeof(gishur_decl), alignof(gishur_decl)},
        {a, sizeof(gishur_attach), alignof(gishur_attach)},
        {n, sizeof(gishur_decl), alignof(gishur_decl)},
        {a, sizeof(gishur_attach), alignof(gishur_attach)},
        {n9, sizeof(uint32_t), alignof(uint32_t)},
        {n4, sizeof(float), alignof(float)},
        {n4, sizeof(uint8_t), alignof(uint8_t)},
    };
    size_t off = 0U;
    bool ok = plan_reserve(&off, 1U, sizeof(gishur_ctx), alignof(gishur_ctx)) &&
              plan_reserve_list(&off, slot_items, sizeof slot_items / sizeof slot_items[0]) &&
              plan_reserve_list(&off, slot_items, sizeof slot_items / sizeof slot_items[0]) &&
              plan_reserve_list(&off, tail_items, sizeof tail_items / sizeof tail_items[0]);
    return ok ? off : 0U;
}

static bool alloc_output_pair(SUHUSH_SYM(arena) * arena, const gishur_limits *lim, gishur_topo_slot *topo,
                              gishur_pos_slot *pos) {
    size_t n = (size_t)lim->max_nodes;
    size_t a = (size_t)lim->max_attachments;
    uint32_t scroll_cap = 0U;
    if (!compute_scroll_table_cap(lim, &scroll_cap)) {
        return false;
    }
    topo->reasons =
        (gishur_reasons *)SUHUSH_SYM(arena_alloc_array)(arena, n, sizeof(gishur_reasons), alignof(gishur_reasons));
    topo->ids = (gishur_id *)SUHUSH_SYM(arena_alloc_array)(arena, n, sizeof(gishur_id), alignof(gishur_id));
    topo->paragraphs = (gishur_paragraph_entry *)SUHUSH_SYM(arena_alloc_array)(arena, n, sizeof(gishur_paragraph_entry),
                                                                               alignof(gishur_paragraph_entry));
    topo->pos_nodes =
        (gishur_pos_node *)SUHUSH_SYM(arena_alloc_array)(arena, n, sizeof(gishur_pos_node), alignof(gishur_pos_node));
    topo->scroll_table_cap = scroll_cap;
    if (scroll_cap > 0U) {
        topo->scroll_table =
            (uint32_t *)SUHUSH_SYM(arena_alloc_array)(arena, (size_t)scroll_cap, sizeof(uint32_t), alignof(uint32_t));
        if (topo->scroll_table == NULL) {
            return false;
        }
    }
    pos->boxes = (gishur_box *)SUHUSH_SYM(arena_alloc_array)(arena, n, sizeof(gishur_box), alignof(gishur_box));
    if (a > 0U) {
        pos->attachments =
            (gishur_attach *)SUHUSH_SYM(arena_alloc_array)(arena, a, sizeof(gishur_attach), alignof(gishur_attach));
        if (pos->attachments == NULL) {
            return false;
        }
    }
    return topo->reasons != NULL && topo->ids != NULL && topo->paragraphs != NULL && topo->pos_nodes != NULL &&
           pos->boxes != NULL;
}

static bool alloc_scratch(SUHUSH_SYM(arena) * arena, const gishur_limits *lim, gishur_scratch *sc) {
    size_t n = (size_t)lim->max_nodes;
    size_t n9 = 0U;
    size_t n4 = 0U;
    if (!SUHUSH_SYM(size_mul)(n, 9U, &n9) || !SUHUSH_SYM(size_mul)(n, 4U, &n4)) {
        return false;
    }
    uint32_t *u32s = (uint32_t *)SUHUSH_SYM(arena_alloc_array)(arena, n9, sizeof(uint32_t), alignof(uint32_t));
    float *f32s = (float *)SUHUSH_SYM(arena_alloc_array)(arena, n4, sizeof(float), alignof(float));
    uint8_t *u8s = (uint8_t *)SUHUSH_SYM(arena_alloc_array)(arena, n4, sizeof(uint8_t), alignof(uint8_t));
    if (u32s == NULL || f32s == NULL || u8s == NULL) {
        return false;
    }
    sc->first_child = u32s;
    sc->last_child = u32s + n;
    sc->next_sibling = u32s + n * 2U;
    sc->child_count = u32s + n * 3U;
    sc->depth = u32s + n * 4U;
    sc->topo_order = u32s + n * 5U;
    sc->box_flags = u32s + n * 6U;
    sc->para_index = u32s + n * 7U;
    sc->work_children = u32s + n * 8U;

    sc->width = f32s;
    sc->min_width = f32s + n;
    sc->height = f32s + n * 2U;
    sc->min_height = f32s + n * 3U;

    sc->visited = u8s;
    sc->reason_x = u8s + n;
    sc->reason_y = u8s + n * 2U;
    sc->work_active = u8s + n * 3U;
    return true;
}

gishur_status gishur_init(gishur_mem_desc mem, const gishur_limits *limits, gishur_ctx **out_ctx) {
    if (out_ctx == NULL || !limits_valid(limits)) {
        return GISHUR_ERR_INVALID_ARG;
    }
    size_t required = gishur_required_memory(limits);
    if (required == 0U) {
        return GISHUR_ERR_OVERFLOW;
    }
    if (mem.alignment < alignof(gishur_ctx)) {
        return GISHUR_ERR_INVALID_ARG;
    }
    SUHUSH_SYM(storage) storage;
    if (!SUHUSH_SYM(storage_init)(mem.data, mem.size, mem.alignment, storage_kind_to_base(mem.kind), &storage)) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (mem.size < required) {
        return GISHUR_ERR_NO_CAPACITY;
    }

    SUHUSH_SYM(arena) arena;
    if (!SUHUSH_SYM(arena_init)(storage, &arena)) {
        return GISHUR_ERR_INVALID_ARG;
    }

    gishur_ctx *ctx = (gishur_ctx *)SUHUSH_SYM(arena_alloc_zero)(&arena, sizeof *ctx, alignof(gishur_ctx));
    if (ctx == NULL) {
        return GISHUR_ERR_NO_CAPACITY;
    }
    SUHUSH_SYM(copy)(&ctx->limits, limits, sizeof ctx->limits);

    bool ok = alloc_output_pair(&arena, limits, &ctx->topo_slots[0], &ctx->pos_slots[0]) &&
              alloc_output_pair(&arena, limits, &ctx->topo_slots[1], &ctx->pos_slots[1]);
    gishur_cache_entry *cache_entries = NULL;
    if (ok && limits->max_cache_entries > 0U) {
        cache_entries = (gishur_cache_entry *)SUHUSH_SYM(arena_alloc_array)(
            &arena, (size_t)limits->max_cache_entries, sizeof(gishur_cache_entry), alignof(gishur_cache_entry));
        ok = cache_entries != NULL;
    }

    size_t n = (size_t)limits->max_nodes;
    size_t a = (size_t)limits->max_attachments;
    if (ok) {
        ctx->staged_decls =
            (gishur_decl *)SUHUSH_SYM(arena_alloc_array)(&arena, n, sizeof(gishur_decl), alignof(gishur_decl));
        ok = ctx->staged_decls != NULL;
    }
    if (ok && a > 0U) {
        ctx->staged_attachments =
            (gishur_attach *)SUHUSH_SYM(arena_alloc_array)(&arena, a, sizeof(gishur_attach), alignof(gishur_attach));
        ok = ctx->staged_attachments != NULL;
    }
    if (ok) {
        ctx->retained_decls =
            (gishur_decl *)SUHUSH_SYM(arena_alloc_array)(&arena, n, sizeof(gishur_decl), alignof(gishur_decl));
        ok = ctx->retained_decls != NULL;
    }
    if (ok && a > 0U) {
        ctx->retained_attachments =
            (gishur_attach *)SUHUSH_SYM(arena_alloc_array)(&arena, a, sizeof(gishur_attach), alignof(gishur_attach));
        ok = ctx->retained_attachments != NULL;
    }
    if (ok) {
        ok = alloc_scratch(&arena, limits, &ctx->scratch);
    }
    if (!ok) {
        return GISHUR_ERR_NO_CAPACITY;
    }

    gishur_internal_cache_init(&ctx->cache, cache_entries, limits->max_cache_entries);
    ctx->arena = arena;
    ctx->active_topo = 0U;
    ctx->active_pos = 0U;
    ctx->next_sequence = 0U;
    *out_ctx = ctx;
    return GISHUR_OK;
}

void gishur_reset(gishur_ctx *ctx) {
    if (ctx == NULL) {
        return;
    }
    for (uint32_t s = 0U; s < 2U; s++) {
        ctx->topo_slots[s].paragraph_count = 0U;
        ctx->topo_slots[s].scroll_count = 0U;
        ctx->topo_slots[s].scroll_overflow = false;
        ctx->topo_slots[s].has_popovers = false;
        ctx->pos_slots[s].sequence = 0U;
        ctx->pos_slots[s].viewport_width = 0.0f;
        ctx->pos_slots[s].viewport_height = 0.0f;
        ctx->pos_slots[s].mode_flags = 0U;
        ctx->pos_slots[s].node_count = 0U;
        ctx->pos_slots[s].attach_count = 0U;
    }
    ctx->active_topo = 0U;
    ctx->active_pos = 0U;
    ctx->next_sequence = 0U;
    ctx->staged_decl_count = 0U;
    ctx->staged_attach_count = 0U;
    ctx->building_frame = false;
    ctx->retained_decl_count = 0U;
    ctx->retained_attach_count = 0U;
    gishur_internal_cache_clear(&ctx->cache);
    ctx->cache.hits = 0U;
    ctx->cache.misses = 0U;
    ctx->cache.evictions = 0U;
}

static gishur_frame frame_from_slots(const gishur_topo_slot *topo, const gishur_pos_slot *pos) {
    gishur_frame frame = {
        .sequence = pos->sequence,
        .viewport_width = pos->viewport_width,
        .viewport_height = pos->viewport_height,
        .mode_flags = pos->mode_flags,
        .node_count = pos->node_count,
        .attach_count = pos->attach_count,
        .paragraph_count = topo->paragraph_count,
        .boxes = pos->boxes,
        .reasons = topo->reasons,
        .ids = topo->ids,
        .attachments = pos->attachments,
        .paragraphs = topo->paragraphs,
    };
    return frame;
}

static void publish_slots(gishur_ctx *ctx, uint32_t dst_topo, uint32_t dst_pos, gishur_frame *out_frame) {
    gishur_pos_slot *pos = &ctx->pos_slots[dst_pos];
    ctx->next_sequence++;
    pos->sequence = ctx->next_sequence;
    ctx->active_topo = dst_topo;
    ctx->active_pos = dst_pos;
    if (out_frame != NULL) {
        *out_frame = gishur_committed_frame(ctx);
    }
}

static gishur_status solve_and_publish(gishur_ctx *ctx, const gishur_solve_config *config, const gishur_decl *decls,
                                       uint32_t decl_count, const gishur_attach *attachments, uint32_t attach_count,
                                       gishur_frame *out_frame) {
    uint32_t dst_topo = 1U - ctx->active_topo;
    uint32_t dst_pos = 1U - ctx->active_pos;
    gishur_status status = gishur_internal_solve_tree(ctx, config, decls, decl_count, attachments, attach_count,
                                                      &ctx->topo_slots[dst_topo], &ctx->pos_slots[dst_pos]);
    if (status != GISHUR_OK) {
        return status;
    }
    publish_slots(ctx, dst_topo, dst_pos, out_frame);
    return GISHUR_OK;
}

gishur_status gishur_solve_decls(gishur_ctx *ctx, const gishur_solve_config *config, const gishur_decl *decls,
                                 uint32_t decl_count, const gishur_attach *attachments, uint32_t attach_count,
                                 gishur_frame *out_frame) {
    if (ctx == NULL || config == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (decl_count > 0U && decls == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (ctx->building_frame) {
        return GISHUR_ERR_STATE;
    }
    return solve_and_publish(ctx, config, decls, decl_count, attachments, attach_count, out_frame);
}

gishur_status gishur_frame_begin(gishur_ctx *ctx, const gishur_solve_config *config) {
    if (ctx == NULL || config == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (ctx->building_frame) {
        return GISHUR_ERR_STATE;
    }
    SUHUSH_SYM(copy)(&ctx->staged_config, config, sizeof ctx->staged_config);
    ctx->staged_decl_count = 0U;
    ctx->staged_attach_count = 0U;
    ctx->building_frame = true;
    return GISHUR_OK;
}

gishur_status gishur_node_push(gishur_ctx *ctx, const gishur_decl *decl, gishur_node_idx *out_idx) {
    if (ctx == NULL || decl == NULL || out_idx == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (!ctx->building_frame) {
        return GISHUR_ERR_STATE;
    }
    if (ctx->staged_decl_count >= ctx->limits.max_nodes) {
        return GISHUR_ERR_NO_CAPACITY;
    }
    uint32_t idx = ctx->staged_decl_count++;
    SUHUSH_SYM(copy)(&ctx->staged_decls[idx], decl, sizeof *decl);
    *out_idx = gishur_node_idx_make(idx);
    return GISHUR_OK;
}

gishur_status gishur_attach_push(gishur_ctx *ctx, const gishur_attach *attach, gishur_attach_idx *out_idx) {
    if (ctx == NULL || attach == NULL || out_idx == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (!ctx->building_frame) {
        return GISHUR_ERR_STATE;
    }
    if (ctx->staged_attach_count >= ctx->limits.max_attachments) {
        return GISHUR_ERR_NO_CAPACITY;
    }
    uint32_t idx = ctx->staged_attach_count++;
    SUHUSH_SYM(copy)(&ctx->staged_attachments[idx], attach, sizeof *attach);
    *out_idx = gishur_attach_idx_make(idx);
    return GISHUR_OK;
}

gishur_status gishur_frame_commit(gishur_ctx *ctx, gishur_frame *out_frame) {
    if (ctx == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (!ctx->building_frame) {
        return GISHUR_ERR_STATE;
    }
    gishur_status status = solve_and_publish(ctx, &ctx->staged_config, ctx->staged_decls, ctx->staged_decl_count,
                                             ctx->staged_attachments, ctx->staged_attach_count, out_frame);
    ctx->building_frame = false;
    ctx->staged_decl_count = 0U;
    ctx->staged_attach_count = 0U;
    return status;
}

void gishur_frame_abort(gishur_ctx *ctx) {
    if (ctx == NULL) {
        return;
    }
    ctx->building_frame = false;
    ctx->staged_decl_count = 0U;
    ctx->staged_attach_count = 0U;
}

gishur_status gishur_retain_decls(gishur_ctx *ctx, const gishur_decl *decls, uint32_t decl_count,
                                  const gishur_attach *attachments, uint32_t attach_count) {
    if (ctx == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if ((decl_count > 0U && decls == NULL) || (attach_count > 0U && attachments == NULL)) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (decl_count > ctx->limits.max_nodes || attach_count > ctx->limits.max_attachments) {
        return GISHUR_ERR_NO_CAPACITY;
    }
    if (decl_count > 0U) {
        SUHUSH_SYM(copy)(ctx->retained_decls, decls, (size_t)decl_count * sizeof *decls);
    }
    if (attach_count > 0U) {
        SUHUSH_SYM(copy)(ctx->retained_attachments, attachments, (size_t)attach_count * sizeof *attachments);
    }
    ctx->retained_decl_count = decl_count;
    ctx->retained_attach_count = attach_count;
    return GISHUR_OK;
}

gishur_status gishur_solve_retained(gishur_ctx *ctx, const gishur_solve_config *config, gishur_frame *out_frame) {
    if (ctx == NULL || config == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (ctx->building_frame) {
        return GISHUR_ERR_STATE;
    }
    return solve_and_publish(ctx, config, ctx->retained_decls, ctx->retained_decl_count, ctx->retained_attachments,
                             ctx->retained_attach_count, out_frame);
}

uint32_t gishur_retained_count(const gishur_ctx *ctx) {
    return (ctx != NULL) ? ctx->retained_decl_count : 0U;
}

gishur_frame gishur_committed_frame(const gishur_ctx *ctx) {
    if (ctx == NULL) {
        gishur_frame empty;
        SUHUSH_SYM(zero)(&empty, sizeof empty);
        return empty;
    }
    return frame_from_slots(&ctx->topo_slots[ctx->active_topo], &ctx->pos_slots[ctx->active_pos]);
}

const gishur_cache *gishur_ctx_cache(const gishur_ctx *ctx) {
    return (ctx != NULL) ? &ctx->cache : NULL;
}

gishur_cache_stats gishur_cache_stats_of(const gishur_cache *cache) {
    gishur_cache_stats stats = {0};
    if (cache == NULL) {
        return stats;
    }
    stats.entries = cache->count;
    stats.capacity = cache->capacity;
    stats.hits = cache->hits;
    stats.misses = cache->misses;
    stats.evictions = cache->evictions;
    return stats;
}

void gishur_cache_clear(gishur_ctx *ctx) {
    if (ctx == NULL) {
        return;
    }
    gishur_internal_cache_clear(&ctx->cache);
}

bool gishur_frame_find_box(const gishur_frame *frame, gishur_id id, gishur_node_idx *out_idx, gishur_box *out_box) {
    if (frame == NULL || frame->ids == NULL || frame->boxes == NULL) {
        return false;
    }
    for (uint32_t i = 0U; i < frame->node_count; i++) {
        if (gishur_id_equal(frame->ids[i], id)) {
            if (out_idx != NULL) {
                *out_idx = gishur_node_idx_make(i);
            }
            if (out_box != NULL) {
                SUHUSH_SYM(copy)(out_box, &frame->boxes[i], sizeof *out_box);
            }
            return true;
        }
    }
    return false;
}

bool gishur_frame_find_paragraph(const gishur_frame *frame, gishur_node_idx node, gishur_paragraph_result *out_result) {
    if (frame == NULL || out_result == NULL || frame->paragraphs == NULL) {
        return false;
    }
    for (uint32_t i = 0U; i < frame->paragraph_count; i++) {
        if (frame->paragraphs[i].node.value == node.value) {
            SUHUSH_SYM(copy)(out_result, &frame->paragraphs[i].result, sizeof *out_result);
            return true;
        }
    }
    return false;
}

const char *gishur_status_name(gishur_status status) {
    size_t idx = (size_t)status;
    if (idx >= (sizeof status_names / sizeof *status_names)) {
        return "unknown";
    }
    return status_names[idx];
}

const char *gishur_reason_name(gishur_reason reason) {
    size_t idx = (size_t)reason;
    if (idx >= (sizeof reason_names / sizeof *reason_names)) {
        return "unknown";
    }
    return reason_names[idx];
}
