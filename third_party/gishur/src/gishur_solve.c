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

static const float GISHUR_EPS = 1e-4f;

typedef struct solve_state {
    gishur_ctx *ctx;
    const gishur_solve_config *config;
    const gishur_decl *decls;
    uint32_t decl_count;
    const gishur_attach *attachments;
    uint32_t attach_count;
    gishur_topo_slot *dst_topo;
    gishur_pos_slot *dst_pos;
    uint32_t eval_count;
    uint32_t text_calls;
} solve_state;

typedef struct dist_view {
    float *sizes;
    const float *min_sizes;
    uint8_t *reasons;
    bool is_x;
} dist_view;

static bool f_is_finite(float v) {
    return (v - v) == 0.0f;
}

static float f_max(float a, float b) {
    return (a > b) ? a : b;
}

static float f_min(float a, float b) {
    return (a < b) ? a : b;
}

static bool eval_tick(solve_state *st) {
    if (st->eval_count >= st->ctx->limits.max_evals) {
        return false;
    }
    st->eval_count++;
    return true;
}

static const gishur_axis_sizing *axis_sizing_of(const gishur_decl *d, bool is_x) {
    return is_x ? &d->width : &d->height;
}

static float axis_pad_of(const gishur_decl *d, bool is_x) {
    return is_x ? (d->padding.left + d->padding.right) : (d->padding.top + d->padding.bottom);
}

static float effective_max(const gishur_axis_sizing *s) {
    float lo = (s->min > 0.0f) ? s->min : 0.0f;
    return (s->max < lo) ? lo : s->max;
}

static float clamp_with_reason(float raw, const gishur_axis_sizing *s, uint8_t base_reason, uint8_t *out_reason) {
    float val = (raw > 0.0f) ? raw : 0.0f;
    uint8_t reason = base_reason;
    float lo = (s->min > 0.0f) ? s->min : 0.0f;
    if (s->max > 0.0f && val > s->max) {
        val = s->max;
        reason = (uint8_t)GISHUR_REASON_CLAMP_MAX;
    }
    if (val < lo) {
        val = lo;
        reason = (uint8_t)GISHUR_REASON_CLAMP_MIN;
    }
    *out_reason = reason;
    return val;
}

static bool attach_is_popover(gishur_attach_idx ai, const gishur_attach *atts, uint32_t attach_count) {
    return gishur_attach_idx_is_valid(ai) && ai.value < attach_count && atts[ai.value].kind == GISHUR_ATTACH_POPOVER;
}

static bool attach_clips_axis(gishur_attach_idx ai, const gishur_attach *atts, uint32_t attach_count, bool is_x) {
    if (!gishur_attach_idx_is_valid(ai) || ai.value >= attach_count) {
        return false;
    }
    const gishur_attach *att = &atts[ai.value];
    if (att->kind != GISHUR_ATTACH_CLIP_SCROLL) {
        return false;
    }
    uint32_t mask = att->flags & (GISHUR_SCROLL_CLIP_X | GISHUR_SCROLL_CLIP_Y);
    if (mask == 0U) {
        return true;
    }
    return (mask & (is_x ? GISHUR_SCROLL_CLIP_X : GISHUR_SCROLL_CLIP_Y)) != 0U;
}

static bool node_is_popover(const solve_state *st, uint32_t idx) {
    return attach_is_popover(st->decls[idx].attach, st->attachments, st->attach_count);
}

static bool node_clips_axis(const solve_state *st, uint32_t idx, bool is_x) {
    return attach_clips_axis(st->decls[idx].attach, st->attachments, st->attach_count, is_x);
}

static bool algo_is_supported(gishur_algo algo) {
    return algo == GISHUR_ALGO_CORE || algo == GISHUR_ALGO_TRACKS || algo == GISHUR_ALGO_SLIVER ||
           algo == GISHUR_ALGO_POPOVER;
}

static uint32_t algo_to_mode_flag(gishur_algo algo) {
    GISHUR_STATIC_ASSERT(GISHUR_MODE_CORE == (UINT32_C(1) << GISHUR_ALGO_CORE) &&
                             GISHUR_MODE_CUSTOM == (UINT32_C(1) << GISHUR_ALGO_CUSTOM),
                         "mode flags match algo enum");
    uint32_t idx = (uint32_t)algo;
    return (idx < (uint32_t)GISHUR_ALGO_COUNT) ? (UINT32_C(1) << idx) : 0U;
}

static bool f_nonneg(float v) {
    return f_is_finite(v) && v >= 0.0f;
}

static bool validate_sizing(const gishur_axis_sizing *s) {
    if (!f_is_finite(s->value) || !f_nonneg(s->min) || !f_nonneg(s->max) || !f_nonneg(s->weight)) {
        return false;
    }
    if ((s->kind == GISHUR_SIZE_FIXED || s->kind == GISHUR_SIZE_PERCENT) && s->value < 0.0f) {
        return false;
    }
    return true;
}

static gishur_status validate_inputs(const solve_state *st) {
    if (!f_nonneg(st->config->viewport_width) || !f_nonneg(st->config->viewport_height)) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (st->decl_count > st->ctx->limits.max_nodes || st->attach_count > st->ctx->limits.max_attachments) {
        return GISHUR_ERR_NO_CAPACITY;
    }
    if (st->attach_count > 0U && st->attachments == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }

    for (uint32_t i = 0U; i < st->decl_count; i++) {
        const gishur_decl *d = &st->decls[i];
        uint32_t req_flag = algo_to_mode_flag(d->algo);
        if (req_flag == 0U || (st->config->mode_flags & req_flag) == 0U || !algo_is_supported(d->algo)) {
            return GISHUR_ERR_INVALID_ARG;
        }
        if (!validate_sizing(&d->width) || !validate_sizing(&d->height) || !f_nonneg(d->gap) ||
            !f_nonneg(d->padding.left) || !f_nonneg(d->padding.right) || !f_nonneg(d->padding.top) ||
            !f_nonneg(d->padding.bottom)) {
            return GISHUR_ERR_INVALID_ARG;
        }
        if (gishur_attach_idx_is_valid(d->attach) && d->attach.value >= st->attach_count) {
            return GISHUR_ERR_INVALID_TREE;
        }
        if ((d->flags & GISHUR_DECL_HAS_TEXT) != 0U) {
            if (d->text.len > 0U && d->text.utf8 == NULL) {
                return GISHUR_ERR_INVALID_ARG;
            }
            if (!SUHUSH_SYM(utf8_validate)(d->text.utf8, (size_t)d->text.len)) {
                return GISHUR_ERR_INVALID_ARG;
            }
        }
    }
    return GISHUR_OK;
}

static bool valid_opt_node(gishur_node_idx idx, uint32_t decl_count) {
    return !gishur_node_idx_is_valid(idx) || idx.value < decl_count;
}

static gishur_status validate_attachments(const solve_state *st) {
    for (uint32_t i = 0U; i < st->attach_count; i++) {
        const gishur_attach *att = &st->attachments[i];
        const gishur_topology *t = &att->topology;
        if (!valid_opt_node(t->coord_space, st->decl_count) || !valid_opt_node(t->clip_parent, st->decl_count) ||
            !valid_opt_node(t->anchor_target, st->decl_count) || !valid_opt_node(t->sticky_region, st->decl_count) ||
            !valid_opt_node(t->collision_boundary, st->decl_count)) {
            return GISHUR_ERR_INVALID_TREE;
        }
        if (att->kind == GISHUR_ATTACH_CLIP_SCROLL) {
            const gishur_scroll_attach *sa = &att->data.scroll;
            if (!f_is_finite(sa->scroll_x) || !f_is_finite(sa->scroll_y)) {
                return GISHUR_ERR_INVALID_ARG;
            }
        } else if (att->kind == GISHUR_ATTACH_POPOVER) {
            const gishur_popover_attach *pa = &att->data.popover;
            if (!f_is_finite(pa->offset_x) || !f_is_finite(pa->offset_y) || !f_is_finite(pa->expand_x) ||
                !f_is_finite(pa->expand_y)) {
                return GISHUR_ERR_INVALID_ARG;
            }
        }
    }

    for (uint32_t i = 0U; i < st->decl_count; i++) {
        uint32_t cur = i;
        uint32_t steps = 0U;
        while (steps <= st->decl_count) {
            gishur_attach_idx ai = st->decls[cur].attach;
            if (!gishur_attach_idx_is_valid(ai)) {
                break;
            }
            gishur_node_idx target = st->attachments[ai.value].topology.anchor_target;
            if (!gishur_node_idx_is_valid(target)) {
                break;
            }
            cur = target.value;
            steps++;
            if (cur == i || steps > st->decl_count) {
                return GISHUR_ERR_CYCLE;
            }
        }
    }
    return GISHUR_OK;
}

static gishur_status build_topology(solve_state *st) {
    gishur_scratch *sc = &st->ctx->scratch;
    uint32_t n = st->decl_count;
    for (uint32_t i = 0U; i < n; i++) {
        sc->first_child[i] = GISHUR_INVALID_NODE_VALUE;
        sc->last_child[i] = GISHUR_INVALID_NODE_VALUE;
        sc->next_sibling[i] = GISHUR_INVALID_NODE_VALUE;
        sc->child_count[i] = 0U;
        sc->depth[i] = 0U;
        sc->visited[i] = 0U;
        sc->box_flags[i] = 0U;
        sc->para_index[i] = UINT32_MAX;
    }

    uint32_t tail = 0U;
    for (uint32_t i = 0U; i < n; i++) {
        gishur_node_idx p = st->decls[i].parent;
        if (!gishur_node_idx_is_valid(p)) {
            sc->visited[i] = 1U;
            sc->depth[i] = 1U;
            sc->topo_order[tail++] = i;
            continue;
        }
        if (p.value >= n) {
            return GISHUR_ERR_INVALID_TREE;
        }
        if (p.value == i) {
            return GISHUR_ERR_CYCLE;
        }
        if (sc->first_child[p.value] == GISHUR_INVALID_NODE_VALUE) {
            sc->first_child[p.value] = i;
            sc->last_child[p.value] = i;
        } else {
            sc->next_sibling[sc->last_child[p.value]] = i;
            sc->last_child[p.value] = i;
        }
        sc->child_count[p.value]++;
    }

    for (uint32_t head = 0U; head < tail; head++) {
        uint32_t u = sc->topo_order[head];
        if (sc->depth[u] > st->ctx->limits.max_depth) {
            return GISHUR_ERR_DEPTH_LIMIT;
        }
        for (uint32_t c = sc->first_child[u]; c != GISHUR_INVALID_NODE_VALUE; c = sc->next_sibling[c]) {
            if (sc->visited[c] != 0U) {
                return GISHUR_ERR_CYCLE;
            }
            sc->visited[c] = 1U;
            sc->depth[c] = sc->depth[u] + 1U;
            sc->topo_order[tail++] = c;
        }
    }

    if (tail != n) {
        return GISHUR_ERR_CYCLE;
    }
    return GISHUR_OK;
}

static gishur_status measure_node_text(solve_state *st, uint32_t node_idx, float max_width, float max_height,
                                       bool record_paragraph, gishur_paragraph_result *out_result) {
    const gishur_decl *d = &st->decls[node_idx];
    float norm_w = (max_width > 0.0f) ? max_width : 0.0f;
    float norm_h = (max_height > 0.0f) ? max_height : 0.0f;
    gishur_cache_key key = {
        .id = d->id,
        .decl_rev = d->rev,
        .env_rev = st->config->env_rev,
        .max_w_bits = SUHUSH_SYM(float_to_bits)(norm_w),
        .max_h_bits = SUHUSH_SYM(float_to_bits)(norm_h),
        .style_id = d->text.style_id,
        .flags = d->text.flags,
    };

    gishur_paragraph_result res;
    SUHUSH_SYM(zero)(&res, sizeof res);
    if (!gishur_internal_cache_lookup(&st->ctx->cache, &key, &res)) {
        if (st->config->text_host.measure == NULL) {
            return GISHUR_ERR_TEXT_MEASURE;
        }
        if (st->text_calls >= st->ctx->limits.max_text_calls) {
            return GISHUR_ERR_BUDGET_EXCEEDED;
        }
        st->text_calls++;

        gishur_text_constraint constraint = {
            .max_width = norm_w,
            .max_height = norm_h,
            .env_rev = st->config->env_rev,
            .flags = d->text.flags,
        };
        gishur_status status =
            st->config->text_host.measure(st->config->text_host.user_data, d->id, &d->text, &constraint, &res);
        if (status != GISHUR_OK) {
            return (status == GISHUR_ERR_TEXT_MEASURE) ? status : GISHUR_ERR_TEXT_MEASURE;
        }
        if (!f_is_finite(res.width) || !f_is_finite(res.height) || res.width < 0.0f || res.height < 0.0f) {
            return GISHUR_ERR_TEXT_MEASURE;
        }
        gishur_internal_cache_store(&st->ctx->cache, &key, &res);
    }

    if (record_paragraph) {
        uint32_t slot_idx = st->ctx->scratch.para_index[node_idx];
        if (slot_idx == UINT32_MAX) {
            if (st->dst_topo->paragraph_count >= st->ctx->limits.max_nodes) {
                return GISHUR_ERR_NO_CAPACITY;
            }
            slot_idx = st->dst_topo->paragraph_count++;
            st->ctx->scratch.para_index[node_idx] = slot_idx;
        }
        st->dst_topo->paragraphs[slot_idx].node = gishur_node_idx_make(node_idx);
        st->dst_topo->paragraphs[slot_idx].reserved = 0U;
        SUHUSH_SYM(copy)(&st->dst_topo->paragraphs[slot_idx].result, &res, sizeof res);
    }

    SUHUSH_SYM(copy)(out_result, &res, sizeof res);
    return GISHUR_OK;
}

static void finalize_axis_intrinsic(const solve_state *st, uint32_t u, bool is_x, float content_fit, float content_min,
                                    float pad, uint8_t base_fit_reason, float *out_size, float *out_min,
                                    uint8_t *out_reason) {
    const gishur_decl *d = &st->decls[u];
    const gishur_axis_sizing *s = axis_sizing_of(d, is_x);
    bool clips = node_clips_axis(st, u, is_x);
    uint8_t dummy_reason = 0U;

    switch (s->kind) {
    case GISHUR_SIZE_FIXED:
        *out_size = clamp_with_reason(s->value, s, (uint8_t)GISHUR_REASON_FIXED, out_reason);
        *out_min = *out_size;
        break;
    case GISHUR_SIZE_FIT:
    case GISHUR_SIZE_GROW:
        *out_size = clamp_with_reason(content_fit + pad, s, base_fit_reason, out_reason);
        if (clips) {
            *out_min = (s->min > 0.0f) ? s->min : 0.0f;
        } else {
            *out_min = clamp_with_reason(content_min + pad, s, base_fit_reason, &dummy_reason);
        }
        break;
    case GISHUR_SIZE_PERCENT:
        *out_size = (s->min > 0.0f) ? s->min : 0.0f;
        *out_min = *out_size;
        *out_reason = (uint8_t)GISHUR_REASON_PERCENT;
        break;
    }

    uint32_t whole_flag = is_x ? GISHUR_DECL_MIN_WHOLE_X : GISHUR_DECL_MIN_WHOLE_Y;
    uint32_t zero_flag = is_x ? GISHUR_DECL_MIN_ZERO_X : GISHUR_DECL_MIN_ZERO_Y;
    if ((d->flags & whole_flag) != 0U) {
        *out_min = *out_size;
    } else if ((d->flags & zero_flag) != 0U) {
        *out_min = 0.0f;
    }
}

static gishur_status pass_intrinsic_axis(solve_state *st, bool is_x) {
    gishur_scratch *sc = &st->ctx->scratch;
    float *sizes = is_x ? sc->width : sc->height;
    float *min_sizes = is_x ? sc->min_width : sc->min_height;
    uint8_t *reasons = is_x ? sc->reason_x : sc->reason_y;

    for (uint32_t pos = st->decl_count; pos-- > 0U;) {
        if (!eval_tick(st)) {
            return GISHUR_ERR_BUDGET_EXCEEDED;
        }
        uint32_t u = sc->topo_order[pos];
        const gishur_decl *d = &st->decls[u];
        float pad = axis_pad_of(d, is_x);
        bool main_is_axis = (is_x && d->axis == GISHUR_AXIS_HORIZONTAL) || (!is_x && d->axis == GISHUR_AXIS_VERTICAL);

        float child_fit = 0.0f;
        float child_min = 0.0f;
        uint32_t flow_children = 0U;
        for (uint32_t c = sc->first_child[u]; c != GISHUR_INVALID_NODE_VALUE; c = sc->next_sibling[c]) {
            if (node_is_popover(st, c)) {
                continue;
            }
            flow_children++;
            if (main_is_axis) {
                child_fit += sizes[c];
                child_min += min_sizes[c];
            } else {
                child_fit = f_max(child_fit, sizes[c]);
                child_min = f_max(child_min, min_sizes[c]);
            }
        }
        if (main_is_axis && flow_children > 1U) {
            float gaps = d->gap * (float)(flow_children - 1U);
            child_fit += gaps;
            child_min += gaps;
        }

        bool has_text = (d->flags & GISHUR_DECL_HAS_TEXT) != 0U;
        float text_fit = 0.0f;
        float text_min = 0.0f;
        if (has_text) {
            const gishur_axis_sizing *s = axis_sizing_of(d, is_x);
            float axis_cap = 0.0f;
            if (s->kind == GISHUR_SIZE_FIXED) {
                axis_cap = f_max(0.0f, s->value - pad);
            } else if (s->max > 0.0f) {
                axis_cap = f_max(0.0f, s->max - pad);
            }
            float max_w = is_x ? axis_cap : f_max(0.0f, sc->width[u] - axis_pad_of(d, true));
            float max_h = is_x ? 0.0f : axis_cap;
            gishur_paragraph_result pr;
            gishur_status status = measure_node_text(st, u, max_w, max_h, !is_x, &pr);
            if (status != GISHUR_OK) {
                return status;
            }
            if (is_x) {
                text_fit = pr.width;
                text_min = (pr.min_content_width > 0.0f) ? pr.min_content_width : pr.width;
                sc->box_flags[u] |= GISHUR_BOX_HAS_TEXT;
            } else {
                text_fit = pr.height;
                text_min = pr.height;
            }
        }

        float content_fit = f_max(child_fit, text_fit);
        float content_min = f_max(child_min, text_min);
        uint8_t base_fit_reason =
            (uint8_t)((has_text && text_fit >= child_fit) ? GISHUR_REASON_FIT_TEXT : GISHUR_REASON_FIT_CONTENT);
        finalize_axis_intrinsic(st, u, is_x, content_fit, content_min, pad, base_fit_reason, &sizes[u], &min_sizes[u],
                                &reasons[u]);
    }
    return GISHUR_OK;
}

static uint32_t mark_dist_candidates(solve_state *st, const dist_view *view, uint32_t count, bool is_grow) {
    gishur_scratch *sc = &st->ctx->scratch;
    uint32_t active = 0U;
    for (uint32_t i = 0U; i < count; i++) {
        uint32_t c = sc->work_children[i];
        const gishur_axis_sizing *s = axis_sizing_of(&st->decls[c], view->is_x);
        bool ok = is_grow ? ((s->kind == GISHUR_SIZE_GROW) &&
                             (s->max <= 0.0f || view->sizes[c] < effective_max(s) - GISHUR_EPS))
                          : ((s->kind == GISHUR_SIZE_FIT || s->kind == GISHUR_SIZE_GROW) &&
                             (view->sizes[c] > view->min_sizes[c] + GISHUR_EPS));
        sc->work_active[i] = ok ? (uint8_t)1U : (uint8_t)0U;
        if (ok) {
            active++;
        }
    }
    return active;
}

static gishur_status waterfill_distribute(solve_state *st, dist_view *view, uint32_t count, float amount, bool is_grow,
                                          float *out_remaining) {
    gishur_scratch *sc = &st->ctx->scratch;
    uint32_t active_count = mark_dist_candidates(st, view, count, is_grow);
    float sign = is_grow ? 1.0f : -1.0f;
    uint8_t clamp_reason = (uint8_t)(is_grow ? GISHUR_REASON_CLAMP_MAX : GISHUR_REASON_CLAMP_MIN);
    uint8_t step_reason = (uint8_t)(is_grow ? GISHUR_REASON_GROW_WATERFILL : GISHUR_REASON_SHRINK_WATERFILL);

    while (amount > GISHUR_EPS && active_count > 0U) {
        if (!eval_tick(st)) {
            return GISHUR_ERR_BUDGET_EXCEEDED;
        }
        float ext = 0.0f;
        bool has_ext = false;
        for (uint32_t i = 0U; i < count; i++) {
            if (sc->work_active[i] == 0U) {
                continue;
            }
            float v = view->sizes[sc->work_children[i]];
            if (!has_ext || v * sign < ext * sign) {
                ext = v;
                has_ext = true;
            }
        }

        float lim = ext + sign * GISHUR_EPS;
        float second = 0.0f;
        bool has_second = false;
        uint32_t group_count = 0U;
        float tight_room = 0.0f;
        bool has_room = false;
        for (uint32_t i = 0U; i < count; i++) {
            if (sc->work_active[i] == 0U) {
                continue;
            }
            uint32_t c = sc->work_children[i];
            float v = view->sizes[c];
            if (v * sign <= lim * sign) {
                group_count++;
                const gishur_axis_sizing *s = axis_sizing_of(&st->decls[c], view->is_x);
                if (!is_grow || s->max > 0.0f) {
                    float bound = is_grow ? effective_max(s) : view->min_sizes[c];
                    float room = f_max(0.0f, (bound - v) * sign);
                    if (!has_room || room < tight_room) {
                        tight_room = room;
                        has_room = true;
                    }
                }
            } else if (!has_second || v * sign < second * sign) {
                second = v;
                has_second = true;
            }
        }
        if (group_count == 0U) {
            break;
        }

        float step = amount / (float)group_count;
        float gap = (second - ext) * sign;
        if (has_second && gap < step) {
            step = gap;
        }
        if (has_room && tight_room < step) {
            step = tight_room;
        }

        for (uint32_t i = 0U; i < count; i++) {
            if (sc->work_active[i] == 0U) {
                continue;
            }
            uint32_t c = sc->work_children[i];
            if (view->sizes[c] * sign > lim * sign) {
                continue;
            }
            view->sizes[c] += sign * step;
            const gishur_axis_sizing *s = axis_sizing_of(&st->decls[c], view->is_x);
            float bound = is_grow ? effective_max(s) : view->min_sizes[c];
            if ((!is_grow || s->max > 0.0f) && view->sizes[c] * sign >= (bound - sign * GISHUR_EPS) * sign) {
                view->sizes[c] = bound;
                view->reasons[c] = clamp_reason;
                sc->work_active[i] = 0U;
                active_count--;
            } else {
                view->reasons[c] = step_reason;
            }
        }
        amount -= step * (float)group_count;
    }

    if (out_remaining != NULL) {
        *out_remaining = f_max(0.0f, amount);
    }
    return GISHUR_OK;
}

static gishur_status proportional_distribute(solve_state *st, dist_view *view, uint32_t count, float amount,
                                             bool is_grow, float *out_remaining) {
    gishur_scratch *sc = &st->ctx->scratch;
    uint32_t active_count = mark_dist_candidates(st, view, count, is_grow);
    float sign = is_grow ? 1.0f : -1.0f;
    uint8_t clamp_reason = (uint8_t)(is_grow ? GISHUR_REASON_CLAMP_MAX : GISHUR_REASON_CLAMP_MIN);
    uint8_t step_reason = (uint8_t)(is_grow ? GISHUR_REASON_GROW_PROPORTIONAL : GISHUR_REASON_SHRINK_PROPORTIONAL);

    while (amount > GISHUR_EPS && active_count > 0U) {
        if (!eval_tick(st)) {
            return GISHUR_ERR_BUDGET_EXCEEDED;
        }
        float total_weight = 0.0f;
        for (uint32_t i = 0U; i < count; i++) {
            if (sc->work_active[i] == 0U) {
                continue;
            }
            const gishur_axis_sizing *s = axis_sizing_of(&st->decls[sc->work_children[i]], view->is_x);
            total_weight += (s->weight > 0.0f) ? s->weight : 1.0f;
        }
        if (total_weight <= 0.0f) {
            break;
        }

        bool clamped_any = false;
        for (uint32_t i = 0U; i < count; i++) {
            if (sc->work_active[i] == 0U) {
                continue;
            }
            uint32_t c = sc->work_children[i];
            const gishur_axis_sizing *s = axis_sizing_of(&st->decls[c], view->is_x);
            float w = (s->weight > 0.0f) ? s->weight : 1.0f;
            float share = amount * (w / total_weight);
            float bound = is_grow ? effective_max(s) : view->min_sizes[c];
            if ((!is_grow || s->max > 0.0f) &&
                (view->sizes[c] + sign * share) * sign >= (bound - sign * GISHUR_EPS) * sign) {
                float used = f_max(0.0f, (bound - view->sizes[c]) * sign);
                view->sizes[c] = bound;
                view->reasons[c] = clamp_reason;
                amount -= used;
                sc->work_active[i] = 0U;
                active_count--;
                clamped_any = true;
            }
        }
        if (!clamped_any) {
            for (uint32_t i = 0U; i < count; i++) {
                if (sc->work_active[i] == 0U) {
                    continue;
                }
                uint32_t c = sc->work_children[i];
                const gishur_axis_sizing *s = axis_sizing_of(&st->decls[c], view->is_x);
                float w = (s->weight > 0.0f) ? s->weight : 1.0f;
                view->sizes[c] += sign * (amount * (w / total_weight));
                view->reasons[c] = step_reason;
            }
            amount = 0.0f;
            break;
        }
    }

    if (out_remaining != NULL) {
        *out_remaining = f_max(0.0f, amount);
    }
    return GISHUR_OK;
}

static gishur_status distribute_tracks_main_axis(solve_state *st, uint32_t parent_idx, dist_view *view, uint32_t count,
                                                 float avail) {
    gishur_scratch *sc = &st->ctx->scratch;
    uint32_t active = 0U;
    for (uint32_t i = 0U; i < count; i++) {
        uint32_t c = sc->work_children[i];
        const gishur_axis_sizing *s = axis_sizing_of(&st->decls[c], view->is_x);
        bool is_grow = (s->kind == GISHUR_SIZE_GROW);
        sc->work_active[i] = is_grow ? (uint8_t)1U : (uint8_t)0U;
        if (is_grow) {
            active++;
        }
    }

    for (uint32_t iter = 0U; iter <= count && active > 0U; iter++) {
        if (!eval_tick(st)) {
            return GISHUR_ERR_BUDGET_EXCEEDED;
        }
        float locked_sum = 0.0f;
        float total_weight = 0.0f;
        for (uint32_t i = 0U; i < count; i++) {
            uint32_t c = sc->work_children[i];
            if (sc->work_active[i] == 0U) {
                locked_sum += view->sizes[c];
            } else {
                const gishur_axis_sizing *s = axis_sizing_of(&st->decls[c], view->is_x);
                total_weight += (s->weight > 0.0f) ? s->weight : 1.0f;
            }
        }
        float rem = avail - locked_sum;
        bool underflow = (rem <= 0.0f || total_weight <= 0.0f);
        bool saturated = false;
        for (uint32_t i = 0U; i < count; i++) {
            if (sc->work_active[i] == 0U) {
                continue;
            }
            uint32_t c = sc->work_children[i];
            const gishur_axis_sizing *s = axis_sizing_of(&st->decls[c], view->is_x);
            float w = (s->weight > 0.0f) ? s->weight : 1.0f;
            float share = underflow ? -1.0f : (rem * (w / total_weight));
            float lo = view->min_sizes[c];
            if (share < lo) {
                view->sizes[c] = lo;
                view->reasons[c] = (uint8_t)GISHUR_REASON_CLAMP_MIN;
                sc->work_active[i] = 0U;
                active--;
                saturated = true;
            } else if (s->max > 0.0f && share > effective_max(s)) {
                view->sizes[c] = effective_max(s);
                view->reasons[c] = (uint8_t)GISHUR_REASON_CLAMP_MAX;
                sc->work_active[i] = 0U;
                active--;
                saturated = true;
            } else {
                view->sizes[c] = share;
                view->reasons[c] = (uint8_t)GISHUR_REASON_GROW_PROPORTIONAL;
            }
        }
        if (!saturated) {
            break;
        }
    }

    float final_sum = 0.0f;
    for (uint32_t i = 0U; i < count; i++) {
        final_sum += view->sizes[sc->work_children[i]];
    }
    if (final_sum > avail + GISHUR_EPS) {
        sc->box_flags[parent_idx] |= view->is_x ? GISHUR_BOX_OVERFLOW_X : GISHUR_BOX_OVERFLOW_Y;
    }
    return GISHUR_OK;
}

static gishur_status distribute_main_axis(solve_state *st, uint32_t parent_idx, dist_view *view) {
    gishur_scratch *sc = &st->ctx->scratch;
    const gishur_decl *p = &st->decls[parent_idx];
    uint32_t count = 0U;
    for (uint32_t c = sc->first_child[parent_idx]; c != GISHUR_INVALID_NODE_VALUE; c = sc->next_sibling[c]) {
        if (!node_is_popover(st, c)) {
            sc->work_children[count++] = c;
        }
    }
    if (count == 0U) {
        return GISHUR_OK;
    }

    float gaps = (count > 1U) ? (p->gap * (float)(count - 1U)) : 0.0f;
    float avail = f_max(0.0f, view->sizes[parent_idx] - axis_pad_of(p, view->is_x) - gaps);
    float sum = 0.0f;

    for (uint32_t i = 0U; i < count; i++) {
        uint32_t c = sc->work_children[i];
        const gishur_axis_sizing *s = axis_sizing_of(&st->decls[c], view->is_x);
        if (s->kind == GISHUR_SIZE_PERCENT) {
            view->sizes[c] = clamp_with_reason(avail * s->value, s, (uint8_t)GISHUR_REASON_PERCENT, &view->reasons[c]);
        }
        sum += view->sizes[c];
    }
    if (p->algo == GISHUR_ALGO_TRACKS) {
        return distribute_tracks_main_axis(st, parent_idx, view, count, avail);
    }

    float remaining = avail - sum;
    bool is_grow = remaining > GISHUR_EPS;
    bool is_shrink = remaining < -GISHUR_EPS;
    if (!is_grow && !is_shrink) {
        return GISHUR_OK;
    }
    if (is_shrink && node_clips_axis(st, parent_idx, view->is_x)) {
        sc->box_flags[parent_idx] |= view->is_x ? GISHUR_BOX_OVERFLOW_X : GISHUR_BOX_OVERFLOW_Y;
        return GISHUR_OK;
    }
    float rem_out = 0.0f;
    float amount = is_grow ? remaining : -remaining;
    gishur_status status = (p->distribute == GISHUR_DISTRIBUTE_PROPORTIONAL)
                               ? proportional_distribute(st, view, count, amount, is_grow, is_shrink ? &rem_out : NULL)
                               : waterfill_distribute(st, view, count, amount, is_grow, is_shrink ? &rem_out : NULL);
    if (status != GISHUR_OK) {
        return status;
    }
    if (is_shrink && rem_out > GISHUR_EPS) {
        sc->box_flags[parent_idx] |= view->is_x ? GISHUR_BOX_OVERFLOW_X : GISHUR_BOX_OVERFLOW_Y;
    }
    return GISHUR_OK;
}

static void resolve_node_axis_sizing(const solve_state *st, uint32_t idx, float pct_ref, float grow_ref,
                                     float fit_limit, bool clamp_grow_min, bool stretch_fit, uint8_t grow_reason,
                                     dist_view *view) {
    const gishur_axis_sizing *s = axis_sizing_of(&st->decls[idx], view->is_x);
    if (s->kind == GISHUR_SIZE_PERCENT) {
        view->sizes[idx] =
            clamp_with_reason(pct_ref * s->value, s, (uint8_t)GISHUR_REASON_PERCENT, &view->reasons[idx]);
    } else if (s->kind == GISHUR_SIZE_GROW) {
        float target = clamp_grow_min ? f_max(grow_ref, view->min_sizes[idx]) : grow_ref;
        uint8_t base_r =
            (clamp_grow_min && target > grow_ref + GISHUR_EPS) ? (uint8_t)GISHUR_REASON_CLAMP_MIN : grow_reason;
        view->sizes[idx] = clamp_with_reason(target, s, base_r, &view->reasons[idx]);
    } else if (s->kind == GISHUR_SIZE_FIT) {
        if (stretch_fit) {
            view->sizes[idx] = clamp_with_reason(fit_limit, s, (uint8_t)GISHUR_REASON_STRETCH, &view->reasons[idx]);
        } else if (view->sizes[idx] > fit_limit + GISHUR_EPS) {
            if (fit_limit <= view->min_sizes[idx] + GISHUR_EPS) {
                view->sizes[idx] = view->min_sizes[idx];
                view->reasons[idx] = (uint8_t)GISHUR_REASON_CLAMP_MIN;
            } else {
                view->sizes[idx] = fit_limit;
                view->reasons[idx] = (uint8_t)GISHUR_REASON_SHRINK_WATERFILL;
            }
        }
    }
}

static void resolve_cross_axis(solve_state *st, uint32_t parent_idx, dist_view *view) {
    gishur_scratch *sc = &st->ctx->scratch;
    const gishur_decl *p = &st->decls[parent_idx];
    float inner = f_max(0.0f, view->sizes[parent_idx] - axis_pad_of(p, view->is_x));
    float effective_inner = inner;
    if (node_clips_axis(st, parent_idx, view->is_x)) {
        for (uint32_t c = sc->first_child[parent_idx]; c != GISHUR_INVALID_NODE_VALUE; c = sc->next_sibling[c]) {
            if (!node_is_popover(st, c) && axis_sizing_of(&st->decls[c], view->is_x)->kind != GISHUR_SIZE_PERCENT) {
                effective_inner = f_max(effective_inner, view->sizes[c]);
            }
        }
    }
    uint8_t grow_reason = (uint8_t)((p->distribute == GISHUR_DISTRIBUTE_PROPORTIONAL) ? GISHUR_REASON_GROW_PROPORTIONAL
                                                                                      : GISHUR_REASON_GROW_WATERFILL);
    bool stretch_fit = (p->cross_align == GISHUR_ALIGN_STRETCH);

    for (uint32_t c = sc->first_child[parent_idx]; c != GISHUR_INVALID_NODE_VALUE; c = sc->next_sibling[c]) {
        if (node_is_popover(st, c)) {
            continue;
        }
        resolve_node_axis_sizing(st, c, inner, effective_inner, effective_inner, true, stretch_fit, grow_reason, view);
        if (view->sizes[c] > inner + GISHUR_EPS) {
            sc->box_flags[parent_idx] |= view->is_x ? GISHUR_BOX_OVERFLOW_X : GISHUR_BOX_OVERFLOW_Y;
        }
    }
}

static gishur_node_idx popover_anchor_node(const solve_state *st, uint32_t idx) {
    const gishur_decl *d = &st->decls[idx];
    const gishur_attach *att = &st->attachments[d->attach.value];
    if ((att->data.popover.placement_flags & GISHUR_POPOVER_ANCHOR_VIEWPORT) != 0U) {
        return gishur_node_idx_invalid();
    }
    gishur_node_idx anchor = att->topology.anchor_target;
    if (!gishur_node_idx_is_valid(anchor)) {
        anchor = d->parent;
    }
    return anchor;
}

static void resolve_standalone_axis(solve_state *st, uint32_t idx, float ref_extent, float fit_limit, dist_view *view) {
    uint8_t grow_reason =
        (uint8_t)((st->decls[idx].distribute == GISHUR_DISTRIBUTE_PROPORTIONAL) ? GISHUR_REASON_GROW_PROPORTIONAL
                                                                                : GISHUR_REASON_GROW_WATERFILL);
    resolve_node_axis_sizing(st, idx, ref_extent, ref_extent, fit_limit, false, false, grow_reason, view);
}

static gishur_status pass_finalize_axis(solve_state *st, bool is_x) {
    gishur_scratch *sc = &st->ctx->scratch;
    dist_view view = {
        .sizes = is_x ? sc->width : sc->height,
        .min_sizes = is_x ? sc->min_width : sc->min_height,
        .reasons = is_x ? sc->reason_x : sc->reason_y,
        .is_x = is_x,
    };
    float viewport_extent = is_x ? st->config->viewport_width : st->config->viewport_height;
    SUHUSH_SYM(zero)(sc->visited, (size_t)st->decl_count);

    uint32_t remaining = st->decl_count;
    while (remaining > 0U) {
        bool progressed = false;
        for (uint32_t pos = 0U; pos < st->decl_count; pos++) {
            uint32_t u = sc->topo_order[pos];
            if (sc->visited[u] != 0U) {
                continue;
            }
            const gishur_decl *d = &st->decls[u];
            bool is_pop = node_is_popover(st, u);
            gishur_node_idx dep = is_pop ? popover_anchor_node(st, u) : d->parent;
            if (gishur_node_idx_is_valid(dep) && sc->visited[dep.value] == 0U) {
                continue;
            }
            if (!eval_tick(st)) {
                return GISHUR_ERR_BUDGET_EXCEEDED;
            }
            if (is_pop || !gishur_node_idx_is_valid(dep)) {
                float ref_extent = (is_pop && gishur_node_idx_is_valid(dep)) ? view.sizes[dep.value] : viewport_extent;
                resolve_standalone_axis(st, u, ref_extent, viewport_extent, &view);
            }
            bool main_is_axis =
                (is_x && d->axis == GISHUR_AXIS_HORIZONTAL) || (!is_x && d->axis == GISHUR_AXIS_VERTICAL);
            if (main_is_axis) {
                gishur_status status = distribute_main_axis(st, u, &view);
                if (status != GISHUR_OK) {
                    return status;
                }
            } else {
                resolve_cross_axis(st, u, &view);
            }
            sc->visited[u] = 1U;
            remaining--;
            progressed = true;
        }
        if (!progressed) {
            return GISHUR_ERR_CYCLE;
        }
    }
    return GISHUR_OK;
}

static float align_offset(gishur_align align, float container_extent, float content_extent) {
    switch (align) {
    case GISHUR_ALIGN_CENTER:
        return (container_extent - content_extent) * 0.5f;
    case GISHUR_ALIGN_END:
        return container_extent - content_extent;
    case GISHUR_ALIGN_START:
    case GISHUR_ALIGN_STRETCH:
        return 0.0f;
    }
    return 0.0f;
}

static bool pos_node_is_popover(const gishur_pos_slot *pos, uint32_t idx) {
    return attach_is_popover(pos->boxes[idx].attach, pos->attachments, pos->attach_count);
}

static bool pos_node_clips_axis(const gishur_pos_slot *pos, uint32_t idx, bool is_x) {
    return attach_clips_axis(pos->boxes[idx].attach, pos->attachments, pos->attach_count, is_x);
}

static bool pos_eval_tick(const gishur_ctx *ctx, uint32_t *eval_count) {
    if (*eval_count >= ctx->limits.max_evals) {
        return false;
    }
    (*eval_count)++;
    return true;
}

static bool try_position_sliver_children(const gishur_topo_slot *topo, gishur_pos_slot *dst, uint32_t u, float inner_x,
                                         float inner_y, float inner_w, float inner_h) {
    gishur_attach_idx ai = dst->boxes[u].attach;
    const gishur_pos_node *pn = &topo->pos_nodes[u];
    if ((gishur_algo)pn->algo != GISHUR_ALGO_SLIVER || !gishur_attach_idx_is_valid(ai) ||
        dst->attachments[ai.value].kind != GISHUR_ATTACH_SLIVER) {
        return false;
    }
    gishur_axis axis = (gishur_axis)pn->axis;
    gishur_align cross_align = (gishur_align)pn->cross_align;
    gishur_sliver_attach *sv = &dst->attachments[ai.value].data.sliver;
    gishur_sliver_spec sspec = {
        .total_items = sv->item_count,
        .item_extent = sv->item_extent,
        .viewport_origin = sv->viewport_origin,
        .viewport_extent = (axis == GISHUR_AXIS_HORIZONTAL) ? inner_w : inner_h,
        .overscan = sv->overscan,
    };
    gishur_sliver_window win = {0};
    if (gishur_sliver_compute_window(&sspec, &win) != GISHUR_OK) {
        return false;
    }
    sv->first_item = win.first_item;
    sv->last_item = win.last_item;
    sv->clamped_origin = win.clamped_origin;
    dst->boxes[u].flags |= GISHUR_BOX_CLIPPED;

    uint64_t ord = 0U;
    bool horiz = (axis == GISHUR_AXIS_HORIZONTAL);
    for (uint32_t c = pn->first_child; c != GISHUR_INVALID_NODE_VALUE; c = topo->pos_nodes[c].next_sibling) {
        if (pos_node_is_popover(dst, c)) {
            continue;
        }
        float off = gishur_sliver_item_offset(win.first_item + ord, sv->item_extent, win.clamped_origin);
        float cross_off =
            align_offset(cross_align, horiz ? inner_h : inner_w, horiz ? dst->boxes[c].height : dst->boxes[c].width);
        dst->boxes[c].x = inner_x + (horiz ? off : cross_off);
        dst->boxes[c].y = inner_y + (horiz ? cross_off : off);
        ord++;
    }
    return true;
}

static void position_container_children(const gishur_topo_slot *topo, gishur_pos_slot *dst, uint32_t u) {
    const gishur_pos_node *pn = &topo->pos_nodes[u];
    const gishur_box *ub = &dst->boxes[u];
    if (pn->first_child == GISHUR_INVALID_NODE_VALUE && !gishur_attach_idx_is_valid(ub->attach)) {
        return;
    }
    float inner_x = ub->x + pn->padding.left;
    float inner_y = ub->y + pn->padding.top;
    float inner_w = f_max(0.0f, ub->width - (pn->padding.left + pn->padding.right));
    float inner_h = f_max(0.0f, ub->height - (pn->padding.top + pn->padding.bottom));
    bool horiz = ((gishur_axis)pn->axis == GISHUR_AXIS_HORIZONTAL);
    gishur_align main_align = (gishur_align)pn->main_align;
    gishur_align cross_align = (gishur_align)pn->cross_align;

    float total_main = 0.0f;
    float max_cross = 0.0f;
    uint32_t flow_count = 0U;
    for (uint32_t c = pn->first_child; c != GISHUR_INVALID_NODE_VALUE; c = topo->pos_nodes[c].next_sibling) {
        if (pos_node_is_popover(dst, c)) {
            continue;
        }
        flow_count++;
        total_main += horiz ? dst->boxes[c].width : dst->boxes[c].height;
        max_cross = f_max(max_cross, horiz ? dst->boxes[c].height : dst->boxes[c].width);
    }
    if (flow_count > 1U) {
        total_main += pn->gap * (float)(flow_count - 1U);
    }

    float scroll_x = 0.0f;
    float scroll_y = 0.0f;
    gishur_attach_idx ai = dst->boxes[u].attach;
    if (gishur_attach_idx_is_valid(ai) && dst->attachments[ai.value].kind == GISHUR_ATTACH_CLIP_SCROLL) {
        gishur_scroll_attach *sa = &dst->attachments[ai.value].data.scroll;
        scroll_x = pos_node_clips_axis(dst, u, true) ? sa->scroll_x : 0.0f;
        scroll_y = pos_node_clips_axis(dst, u, false) ? sa->scroll_y : 0.0f;
        sa->content_width = horiz ? total_main : max_cross;
        sa->content_height = horiz ? max_cross : total_main;
        dst->boxes[u].flags |= GISHUR_BOX_CLIPPED;
    }

    if (try_position_sliver_children(topo, dst, u, inner_x, inner_y, inner_w, inner_h)) {
        return;
    }

    float cursor = align_offset(main_align, horiz ? inner_w : inner_h, total_main);
    for (uint32_t c = pn->first_child; c != GISHUR_INVALID_NODE_VALUE; c = topo->pos_nodes[c].next_sibling) {
        if (pos_node_is_popover(dst, c)) {
            continue;
        }
        float main_sz = horiz ? dst->boxes[c].width : dst->boxes[c].height;
        float cross_sz = horiz ? dst->boxes[c].height : dst->boxes[c].width;
        float cross_off = align_offset(cross_align, horiz ? inner_h : inner_w, cross_sz);
        dst->boxes[c].x = inner_x + (horiz ? cursor : cross_off) - scroll_x;
        dst->boxes[c].y = inner_y + (horiz ? cross_off : cursor) - scroll_y;
        cursor += main_sz + pn->gap;
    }
}

static float anchor_factor_x(gishur_anchor_point pt) {
    uint32_t idx = (uint32_t)pt;
    return (idx < 9U) ? ((float)(idx / 3U) * 0.5f) : 0.0f;
}

static float anchor_factor_y(gishur_anchor_point pt) {
    uint32_t idx = (uint32_t)pt;
    return (idx < 9U) ? ((float)(idx % 3U) * 0.5f) : 0.0f;
}

static bool try_position_popover(gishur_ctx *ctx, const gishur_topo_slot *topo, gishur_pos_slot *dst, uint32_t u) {
    gishur_scratch *sc = &ctx->scratch;
    const gishur_attach *att = &dst->attachments[dst->boxes[u].attach.value];
    const gishur_popover_attach *pa = &att->data.popover;

    float anchor_x = 0.0f;
    float anchor_y = 0.0f;
    float anchor_w = dst->viewport_width;
    float anchor_h = dst->viewport_height;

    if ((pa->placement_flags & GISHUR_POPOVER_ANCHOR_VIEWPORT) == 0U) {
        gishur_node_idx anchor = att->topology.anchor_target;
        if (!gishur_node_idx_is_valid(anchor)) {
            anchor = gishur_node_idx_make(topo->pos_nodes[u].parent);
        }
        if (gishur_node_idx_is_valid(anchor)) {
            if (sc->visited[anchor.value] == 0U) {
                return false;
            }
            const gishur_box *ab = &dst->boxes[anchor.value];
            anchor_x = ab->x;
            anchor_y = ab->y;
            anchor_w = ab->width;
            anchor_h = ab->height;
        }
    }

    float orig_w = topo->pos_nodes[u].solved_width;
    float orig_h = topo->pos_nodes[u].solved_height;
    float px = anchor_x + anchor_w * anchor_factor_x(pa->target_point) - orig_w * anchor_factor_x(pa->element_point) +
               pa->offset_x - pa->expand_x;
    float py = anchor_y + anchor_h * anchor_factor_y(pa->target_point) - orig_h * anchor_factor_y(pa->element_point) +
               pa->offset_y - pa->expand_y;
    float new_w = f_max(0.0f, orig_w + 2.0f * pa->expand_x);
    float new_h = f_max(0.0f, orig_h + 2.0f * pa->expand_y);

    gishur_node_idx bound = att->topology.collision_boundary;
    if (gishur_node_idx_is_valid(bound) && sc->visited[bound.value] != 0U) {
        const gishur_box *bb = &dst->boxes[bound.value];
        float max_x = f_max(bb->x, bb->x + bb->width - new_w);
        float max_y = f_max(bb->y, bb->y + bb->height - new_h);
        px = f_min(f_max(px, bb->x), max_x);
        py = f_min(f_max(py, bb->y), max_y);
    }
    dst->boxes[u].x = px;
    dst->boxes[u].y = py;
    dst->boxes[u].width = new_w;
    dst->boxes[u].height = new_h;
    sc->visited[u] = 1U;
    position_container_children(topo, dst, u);
    return true;
}

static gishur_status resolve_popovers(gishur_ctx *ctx, const gishur_topo_slot *topo, gishur_pos_slot *dst,
                                      uint32_t *eval_count) {
    gishur_scratch *sc = &ctx->scratch;
    uint32_t n = dst->node_count;
    uint32_t pending = 0U;
    for (uint32_t pos = 0U; pos < n; pos++) {
        uint32_t u = topo->pos_nodes[pos].topo_order;
        gishur_node_idx p = gishur_node_idx_make(topo->pos_nodes[u].parent);
        bool parent_pending = gishur_node_idx_is_valid(p) && sc->visited[p.value] == 0U;
        bool deferred = pos_node_is_popover(dst, u) || parent_pending;
        sc->visited[u] = deferred ? (uint8_t)0U : (uint8_t)1U;
        if (deferred) {
            pending++;
        }
    }

    while (pending > 0U) {
        if (!pos_eval_tick(ctx, eval_count)) {
            return GISHUR_ERR_BUDGET_EXCEEDED;
        }
        bool progressed = false;
        for (uint32_t pos = 0U; pos < n; pos++) {
            uint32_t u = topo->pos_nodes[pos].topo_order;
            if (sc->visited[u] != 0U) {
                continue;
            }
            if (!pos_node_is_popover(dst, u)) {
                gishur_node_idx p = gishur_node_idx_make(topo->pos_nodes[u].parent);
                if (gishur_node_idx_is_valid(p) && sc->visited[p.value] == 0U) {
                    continue;
                }
                sc->visited[u] = 1U;
                position_container_children(topo, dst, u);
                pending--;
                progressed = true;
                continue;
            }
            if (try_position_popover(ctx, topo, dst, u)) {
                pending--;
                progressed = true;
            }
        }
        if (!progressed) {
            return GISHUR_ERR_CYCLE;
        }
    }
    return GISHUR_OK;
}

static gishur_status run_position_pass(gishur_ctx *ctx, const gishur_topo_slot *topo, gishur_pos_slot *dst,
                                       uint32_t *eval_count) {
    uint32_t n = dst->node_count;
    for (uint32_t pos = 0U; pos < n; pos++) {
        uint32_t u = topo->pos_nodes[pos].topo_order;
        if (topo->pos_nodes[u].parent == GISHUR_INVALID_NODE_VALUE) {
            dst->boxes[u].x = 0.0f;
            dst->boxes[u].y = 0.0f;
        }
        if (!pos_node_is_popover(dst, u)) {
            position_container_children(topo, dst, u);
        }
    }
    if (!topo->has_popovers) {
        return GISHUR_OK;
    }
    return resolve_popovers(ctx, topo, dst, eval_count);
}

static uint32_t hash_id_u64(uint64_t v) {
    v ^= v >> 33U;
    v *= UINT64_C(0xff51afd7ed558ccd);
    v ^= v >> 33U;
    return (uint32_t)v;
}

static void scroll_table_insert(gishur_topo_slot *topo, uint32_t node_idx, gishur_id id) {
    uint32_t cap = topo->scroll_table_cap;
    if (cap == 0U || topo->scroll_overflow) {
        topo->scroll_overflow = true;
        return;
    }
    if (topo->scroll_count == 0U) {
        SUHUSH_SYM(fill)(topo->scroll_table, 0xFFU, (size_t)cap * sizeof *topo->scroll_table);
    }
    if ((topo->scroll_count + 1U) * 2U > cap) {
        topo->scroll_overflow = true;
        return;
    }
    uint32_t mask = cap - 1U;
    uint32_t slot = hash_id_u64(id.value) & mask;
    for (uint32_t step = 0U; step < cap; step++) {
        uint32_t cur = topo->scroll_table[slot];
        if (cur == GISHUR_INVALID_NODE_VALUE) {
            topo->scroll_table[slot] = node_idx;
            topo->scroll_count++;
            return;
        }
        if (gishur_id_equal(topo->ids[cur], id)) {
            return;
        }
        slot = (slot + 1U) & mask;
    }
    topo->scroll_overflow = true;
}

static uint32_t find_scroll_attach(const gishur_topo_slot *topo, const gishur_pos_slot *src, gishur_id id) {
    if (topo->scroll_count == 0U && !topo->scroll_overflow) {
        return GISHUR_INVALID_ATTACH_VALUE;
    }
    if (!topo->scroll_overflow) {
        uint32_t cap = topo->scroll_table_cap;
        uint32_t mask = cap - 1U;
        uint32_t slot = hash_id_u64(id.value) & mask;
        for (uint32_t step = 0U; step < cap; step++) {
            uint32_t idx = topo->scroll_table[slot];
            if (idx == GISHUR_INVALID_NODE_VALUE) {
                return GISHUR_INVALID_ATTACH_VALUE;
            }
            if (gishur_id_equal(topo->ids[idx], id)) {
                return src->boxes[idx].attach.value;
            }
            slot = (slot + 1U) & mask;
        }
        return GISHUR_INVALID_ATTACH_VALUE;
    }
    for (uint32_t i = 0U; i < src->node_count; i++) {
        if (gishur_id_equal(topo->ids[i], id)) {
            gishur_attach_idx ai = src->boxes[i].attach;
            if (gishur_attach_idx_is_valid(ai) && ai.value < src->attach_count &&
                src->attachments[ai.value].kind == GISHUR_ATTACH_CLIP_SCROLL) {
                return ai.value;
            }
            return GISHUR_INVALID_ATTACH_VALUE;
        }
    }
    return GISHUR_INVALID_ATTACH_VALUE;
}

static gishur_status pass_position_and_emit(solve_state *st) {
    gishur_scratch *sc = &st->ctx->scratch;
    gishur_topo_slot *topo = st->dst_topo;
    gishur_pos_slot *pos = st->dst_pos;
    topo->scroll_count = 0U;
    topo->scroll_overflow = false;
    topo->has_popovers = false;

    for (uint32_t i = 0U; i < st->decl_count; i++) {
        const gishur_decl *d = &st->decls[i];
        uint32_t flags = sc->box_flags[i];
        if (gishur_attach_idx_is_valid(d->attach)) {
            flags |= GISHUR_BOX_HAS_ATTACH;
        }
        if ((d->flags & GISHUR_DECL_CLIP) != 0U) {
            flags |= GISHUR_BOX_CLIPPED;
        }
        topo->pos_nodes[i] = (gishur_pos_node){
            .parent = d->parent.value,
            .first_child = sc->first_child[i],
            .last_child = sc->last_child[i],
            .prev_sibling = GISHUR_INVALID_NODE_VALUE,
            .next_sibling = sc->next_sibling[i],
            .topo_order = sc->topo_order[i],
            .solved_width = sc->width[i],
            .solved_height = sc->height[i],
            .padding = d->padding,
            .gap = d->gap,
            .algo = (uint8_t)d->algo,
            .axis = (uint8_t)d->axis,
            .main_align = (uint8_t)d->main_align,
            .cross_align = (uint8_t)d->cross_align,
        };
        pos->boxes[i] = (gishur_box){
            .x = 0.0f,
            .y = 0.0f,
            .width = sc->width[i],
            .height = sc->height[i],
            .attach = d->attach,
            .flags = flags,
        };
        topo->reasons[i] = (gishur_reasons){
            .x = sc->reason_x[i],
            .y = sc->reason_y[i],
        };
        topo->ids[i] = d->id;
        if (d->algo == GISHUR_ALGO_POPOVER) {
            topo->has_popovers = true;
        }
        if (gishur_attach_idx_is_valid(d->attach)) {
            gishur_attach_kind ak = st->attachments[d->attach.value].kind;
            if (ak == GISHUR_ATTACH_CLIP_SCROLL) {
                scroll_table_insert(topo, i, d->id);
            } else if (ak == GISHUR_ATTACH_POPOVER) {
                topo->has_popovers = true;
            }
        }
    }
    for (uint32_t i = 0U; i < st->decl_count; i++) {
        uint32_t nxt = topo->pos_nodes[i].next_sibling;
        if (nxt != GISHUR_INVALID_NODE_VALUE) {
            topo->pos_nodes[nxt].prev_sibling = i;
        }
    }
    return run_position_pass(st->ctx, topo, pos, &st->eval_count);
}

gishur_status gishur_reposition_scrolls(gishur_ctx *ctx, const gishur_scroll_update *updates, uint32_t update_count,
                                        gishur_frame *out_frame) {
    if (ctx == NULL || (update_count > 0U && updates == NULL)) {
        return GISHUR_ERR_INVALID_ARG;
    }
    const gishur_topo_slot *topo = &ctx->topo_slots[ctx->active_topo];
    const gishur_pos_slot *src = &ctx->pos_slots[ctx->active_pos];
    if (ctx->building_frame || src->sequence == 0U) {
        return GISHUR_ERR_STATE;
    }

    uint32_t dst_idx = 1U - ctx->active_pos;
    gishur_pos_slot *dst = &ctx->pos_slots[dst_idx];
    uint32_t n = src->node_count;
    uint32_t a = src->attach_count;

    if (a > 0U) {
        SUHUSH_SYM(copy)(dst->attachments, src->attachments, (size_t)a * sizeof *dst->attachments);
    }
    for (uint32_t k = 0U; k < update_count; k++) {
        if (!f_is_finite(updates[k].offset_x) || !f_is_finite(updates[k].offset_y)) {
            return GISHUR_ERR_INVALID_ARG;
        }
        uint32_t ai = find_scroll_attach(topo, src, updates[k].id);
        if (ai == GISHUR_INVALID_ATTACH_VALUE) {
            return GISHUR_ERR_INVALID_ARG;
        }
        dst->attachments[ai].data.scroll.scroll_x = updates[k].offset_x;
        dst->attachments[ai].data.scroll.scroll_y = updates[k].offset_y;
    }

    dst->viewport_width = src->viewport_width;
    dst->viewport_height = src->viewport_height;
    dst->mode_flags = src->mode_flags;
    dst->node_count = n;
    dst->attach_count = a;

    if (n > 0U) {
        SUHUSH_SYM(copy)(dst->boxes, src->boxes, (size_t)n * sizeof *dst->boxes);
        uint32_t eval_count = 0U;
        gishur_status status = run_position_pass(ctx, topo, dst, &eval_count);
        if (status != GISHUR_OK) {
            return status;
        }
    }

    ctx->next_sequence++;
    dst->sequence = ctx->next_sequence;
    ctx->active_pos = dst_idx;
    if (out_frame != NULL) {
        *out_frame = gishur_committed_frame(ctx);
    }
    return GISHUR_OK;
}

gishur_status gishur_internal_solve_tree(gishur_ctx *ctx, const gishur_solve_config *config, const gishur_decl *decls,
                                         uint32_t decl_count, const gishur_attach *attachments, uint32_t attach_count,
                                         gishur_topo_slot *dst_topo, gishur_pos_slot *dst_pos) {
    solve_state st = {
        .ctx = ctx,
        .config = config,
        .decls = decls,
        .decl_count = decl_count,
        .attachments = attachments,
        .attach_count = attach_count,
        .dst_topo = dst_topo,
        .dst_pos = dst_pos,
        .eval_count = 0U,
        .text_calls = 0U,
    };

    gishur_status status = validate_inputs(&st);
    if (status != GISHUR_OK) {
        return status;
    }

    dst_pos->viewport_width = config->viewport_width;
    dst_pos->viewport_height = config->viewport_height;
    dst_pos->mode_flags = config->mode_flags;
    dst_pos->node_count = decl_count;
    dst_pos->attach_count = attach_count;
    dst_topo->paragraph_count = 0U;
    dst_topo->scroll_count = 0U;
    dst_topo->scroll_overflow = false;
    dst_topo->has_popovers = false;

    if (attach_count > 0U) {
        SUHUSH_SYM(copy)(dst_pos->attachments, attachments, (size_t)attach_count * sizeof *attachments);
    }
    if (decl_count == 0U) {
        return GISHUR_OK;
    }

    status = validate_attachments(&st);
    if (status == GISHUR_OK) {
        status = build_topology(&st);
    }
    if (status == GISHUR_OK) {
        status = pass_intrinsic_axis(&st, true);
    }
    if (status == GISHUR_OK) {
        status = pass_finalize_axis(&st, true);
    }
    if (status == GISHUR_OK) {
        status = pass_intrinsic_axis(&st, false);
    }
    if (status == GISHUR_OK) {
        status = pass_finalize_axis(&st, false);
    }
    if (status == GISHUR_OK) {
        status = pass_position_and_emit(&st);
    }
    return status;
}
