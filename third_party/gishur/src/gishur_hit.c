#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

#ifdef __FAST_MATH__
#error "gishur requires IEEE-754 floating-point arithmetic; disable -ffast-math"
#endif

#include "src/gishur_private.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct hit_query {
    const gishur_topo_slot *topo;
    const gishur_pos_slot *pos;
    gishur_hit_config cfg;
    float px;
    float py;
    gishur_hit_result *out_hits;
    uint32_t out_cap;
    uint32_t hit_count;
    bool stop_on_first;
} hit_query;

static bool hit_f_is_finite(float v) {
    return (v - v) == 0.0f;
}

static bool hit_normalize_config(const gishur_hit_config *config, gishur_hit_config *out) {
    if (config == NULL) {
        *out = gishur_hit_config_default();
        return true;
    }
    if (config->flags != 0U || !hit_f_is_finite(config->scale_x) || !hit_f_is_finite(config->scale_y)) {
        return false;
    }
    out->scale_x = (config->scale_x > 0.0f) ? config->scale_x : 1.0f;
    out->scale_y = (config->scale_y > 0.0f) ? config->scale_y : 1.0f;
    out->snap = config->snap;
    out->snap_user_data = config->snap_user_data;
    out->flags = 0U;
    return true;
}

static gishur_rect hit_box_to_rect(const gishur_box *b, const gishur_hit_config *cfg) {
    gishur_rect r = {b->x, b->y, b->width, b->height};
    if (cfg->snap != NULL) {
        return cfg->snap(cfg->snap_user_data, r, cfg->scale_x, cfg->scale_y);
    }
    r.x *= cfg->scale_x;
    r.y *= cfg->scale_y;
    r.width *= cfg->scale_x;
    r.height *= cfg->scale_y;
    return r;
}

static bool hit_axis_valid(float origin, float extent) {
    return hit_f_is_finite(origin) && extent > 0.0f && hit_f_is_finite(origin + extent);
}

static bool hit_clip_interval(float *lo, float *hi, float c_origin, float c_extent) {
    if (!hit_axis_valid(c_origin, c_extent)) {
        return false;
    }
    float c_hi = c_origin + c_extent;
    if (c_origin > *lo) {
        *lo = c_origin;
    }
    if (c_hi < *hi) {
        *hi = c_hi;
    }
    return *hi > *lo;
}

static bool hit_rect_contains(const gishur_rect *r, float px, float py) {
    return px >= r->x && px < r->x + r->width && py >= r->y && py < r->y + r->height;
}

static bool hit_node_is_popover(const gishur_topo_slot *topo, const gishur_pos_slot *pos, uint32_t idx) {
    if ((gishur_algo)topo->pos_nodes[idx].algo == GISHUR_ALGO_POPOVER) {
        return true;
    }
    gishur_attach_idx ai = pos->boxes[idx].attach;
    return gishur_attach_idx_is_valid(ai) && ai.value < pos->attach_count &&
           pos->attachments[ai.value].kind == GISHUR_ATTACH_POPOVER;
}

static uint32_t hit_node_clip_mask(const gishur_pos_slot *pos, uint32_t idx) {
    const gishur_box *b = &pos->boxes[idx];
    gishur_attach_idx ai = b->attach;
    if (gishur_attach_idx_is_valid(ai) && ai.value < pos->attach_count) {
        const gishur_attach *att = &pos->attachments[ai.value];
        if (att->kind == GISHUR_ATTACH_CLIP_SCROLL) {
            uint32_t mask = att->flags & (GISHUR_SCROLL_CLIP_X | GISHUR_SCROLL_CLIP_Y);
            return (mask != 0U) ? mask : (GISHUR_SCROLL_CLIP_X | GISHUR_SCROLL_CLIP_Y);
        }
        if (att->kind == GISHUR_ATTACH_SLIVER) {
            return GISHUR_SCROLL_CLIP_X | GISHUR_SCROLL_CLIP_Y;
        }
    }
    return ((b->flags & GISHUR_BOX_CLIPPED) != 0U) ? (GISHUR_SCROLL_CLIP_X | GISHUR_SCROLL_CLIP_Y) : 0U;
}

static bool hit_compute_visible_rect(const gishur_topo_slot *topo, const gishur_pos_slot *pos, uint32_t node,
                                     const gishur_hit_config *cfg, bool check_pt, float px, float py,
                                     gishur_rect *out_rect) {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    uint32_t cur = node;
    for (uint32_t steps = 0U; steps <= pos->node_count; steps++) {
        uint32_t mask = (steps == 0U) ? (GISHUR_SCROLL_CLIP_X | GISHUR_SCROLL_CLIP_Y) : hit_node_clip_mask(pos, cur);
        if (mask != 0U) {
            gishur_rect r = hit_box_to_rect(&pos->boxes[cur], cfg);
            if (steps == 0U) {
                if (!hit_axis_valid(r.x, r.width) || !hit_axis_valid(r.y, r.height)) {
                    return false;
                }
                x0 = r.x;
                y0 = r.y;
                x1 = r.x + r.width;
                y1 = r.y + r.height;
                if (check_pt && !(px >= x0 && px < x1 && py >= y0 && py < y1)) {
                    return false;
                }
            } else if (((mask & GISHUR_SCROLL_CLIP_X) != 0U && !hit_clip_interval(&x0, &x1, r.x, r.width)) ||
                       ((mask & GISHUR_SCROLL_CLIP_Y) != 0U && !hit_clip_interval(&y0, &y1, r.y, r.height))) {
                return false;
            }
        }
        uint32_t anc = GISHUR_INVALID_NODE_VALUE;
        gishur_attach_idx ai = pos->boxes[cur].attach;
        if (gishur_attach_idx_is_valid(ai) && ai.value < pos->attach_count) {
            gishur_node_idx cp = pos->attachments[ai.value].topology.clip_parent;
            if (gishur_node_idx_is_valid(cp) && cp.value < pos->node_count) {
                anc = cp.value;
            }
        }
        if (anc == GISHUR_INVALID_NODE_VALUE && !hit_node_is_popover(topo, pos, cur)) {
            anc = topo->pos_nodes[cur].parent;
        }
        if (anc == GISHUR_INVALID_NODE_VALUE || anc == cur) {
            break;
        }
        cur = anc;
    }
    gishur_rect vis = {x0, y0, x1 - x0, y1 - y0};
    if (!hit_axis_valid(vis.x, vis.width) || !hit_axis_valid(vis.y, vis.height)) {
        return false;
    }
    if (check_pt && !hit_rect_contains(&vis, px, py)) {
        return false;
    }
    *out_rect = vis;
    return true;
}

static uint32_t hit_step_rev(const gishur_topo_slot *topo, const gishur_pos_slot *pos, uint32_t root, uint32_t cur,
                             bool skip_popovers) {
    uint32_t next;
    if (cur == GISHUR_INVALID_NODE_VALUE) {
        next = root;
    } else if (cur == root) {
        return GISHUR_INVALID_NODE_VALUE;
    } else {
        uint32_t prev = topo->pos_nodes[cur].prev_sibling;
        while (prev != GISHUR_INVALID_NODE_VALUE && skip_popovers && hit_node_is_popover(topo, pos, prev)) {
            prev = topo->pos_nodes[prev].prev_sibling;
        }
        if (prev == GISHUR_INVALID_NODE_VALUE) {
            return topo->pos_nodes[cur].parent;
        }
        next = prev;
    }
    for (;;) {
        uint32_t c = topo->pos_nodes[next].last_child;
        while (c != GISHUR_INVALID_NODE_VALUE && skip_popovers && hit_node_is_popover(topo, pos, c)) {
            c = topo->pos_nodes[c].prev_sibling;
        }
        if (c == GISHUR_INVALID_NODE_VALUE) {
            return next;
        }
        next = c;
    }
}

static bool hit_visit_subtree(hit_query *q, uint32_t root) {
    uint32_t cur = GISHUR_INVALID_NODE_VALUE;
    while ((cur = hit_step_rev(q->topo, q->pos, root, cur, true)) != GISHUR_INVALID_NODE_VALUE) {
        gishur_rect vis;
        if (hit_compute_visible_rect(q->topo, q->pos, cur, &q->cfg, true, q->px, q->py, &vis)) {
            if (q->out_hits != NULL && q->hit_count < q->out_cap) {
                q->out_hits[q->hit_count] = (gishur_hit_result){
                    .node = gishur_node_idx_make(cur),
                    .id = q->topo->ids[cur],
                    .visible_rect = vis,
                };
            }
            q->hit_count++;
            if (q->stop_on_first) {
                return true;
            }
        }
    }
    return false;
}

static uint32_t hit_exec_query(const gishur_ctx *ctx, float px, float py, const gishur_hit_config *config,
                               gishur_hit_result *out_hits, uint32_t out_cap, bool stop_on_first) {
    if (ctx == NULL || !hit_f_is_finite(px) || !hit_f_is_finite(py)) {
        return 0U;
    }
    const gishur_pos_slot *pos = &ctx->pos_slots[ctx->active_pos];
    if (pos->node_count == 0U || pos->boxes == NULL) {
        return 0U;
    }
    hit_query q = {
        .topo = &ctx->topo_slots[ctx->active_topo],
        .pos = pos,
        .px = px,
        .py = py,
        .out_hits = out_hits,
        .out_cap = out_cap,
        .hit_count = 0U,
        .stop_on_first = stop_on_first,
    };
    if (!hit_normalize_config(config, &q.cfg)) {
        return 0U;
    }
    uint32_t n = pos->node_count;
    if (q.topo->has_popovers) {
        for (uint32_t r = n; r-- > 0U;) {
            if (q.topo->pos_nodes[r].parent != GISHUR_INVALID_NODE_VALUE) {
                continue;
            }
            uint32_t cur = GISHUR_INVALID_NODE_VALUE;
            while ((cur = hit_step_rev(q.topo, pos, r, cur, false)) != GISHUR_INVALID_NODE_VALUE) {
                if (hit_node_is_popover(q.topo, pos, cur) && hit_visit_subtree(&q, cur)) {
                    return q.hit_count;
                }
            }
        }
    }
    for (uint32_t r = n; r-- > 0U;) {
        if (q.topo->pos_nodes[r].parent == GISHUR_INVALID_NODE_VALUE && !hit_node_is_popover(q.topo, pos, r) &&
            hit_visit_subtree(&q, r)) {
            return q.hit_count;
        }
    }
    return q.hit_count;
}

bool gishur_ctx_node_visible_rect(const gishur_ctx *ctx, gishur_node_idx node, const gishur_hit_config *config,
                                  gishur_rect *out_rect) {
    if (ctx == NULL || !gishur_node_idx_is_valid(node)) {
        return false;
    }
    const gishur_pos_slot *pos = &ctx->pos_slots[ctx->active_pos];
    if (node.value >= pos->node_count || pos->boxes == NULL) {
        return false;
    }
    gishur_hit_config cfg;
    if (!hit_normalize_config(config, &cfg)) {
        return false;
    }
    gishur_rect vis;
    if (!hit_compute_visible_rect(&ctx->topo_slots[ctx->active_topo], pos, node.value, &cfg, false, 0.0f, 0.0f, &vis)) {
        return false;
    }
    if (out_rect != NULL) {
        *out_rect = vis;
    }
    return true;
}

bool gishur_ctx_hit_test(const gishur_ctx *ctx, float px, float py, const gishur_hit_config *config,
                         gishur_hit_result *out_hit) {
    return hit_exec_query(ctx, px, py, config, out_hit, (out_hit != NULL) ? 1U : 0U, true) > 0U;
}

uint32_t gishur_ctx_hit_test_all(const gishur_ctx *ctx, float px, float py, const gishur_hit_config *config,
                                 gishur_hit_result *out_hits, uint32_t out_cap) {
    return hit_exec_query(ctx, px, py, config, out_hits, out_cap, false);
}
