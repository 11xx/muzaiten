#include <ushpar/gishur.h>

#include <assert.h>

#include "text.h"

bool usp_gishur_text(const usp_gishur_item *item, gishur_node_idx parent, gishur_rev revision, uint32_t style_id,
                     gishur_decl *out) {
    if (!item || !out) {
        return false;
    }
    const usp_control *c = &item->control;
    if (!c->label || !c->length || c->length >= USP_SURFACE_LABEL ||
        usp_text_valid_prefix(c->label, c->length, false) != c->length) {
        return false;
    }
    gishur_decl d = gishur_decl_default(item->id, parent);
    d.rev = revision;
    d.flags |= GISHUR_DECL_HAS_TEXT;
    d.text = (gishur_text_spec){
        .utf8 = c->label,
        .len = (uint32_t)c->length,
        .style_id = style_id,
    };
    *out = d;
    return true;
}

enum { INDEX_SIZE = 2 * USP_SURFACE_CAPACITY };
static_assert(USP_SURFACE_CAPACITY <= UINT16_MAX, "one-based item index");

/* At most half the entries are occupied. Zero marks an empty bucket. */
static size_t bucket(const uint16_t *index, const usp_gishur_item *items, gishur_id id) {
    size_t pos = usp_hash(&id.value, sizeof id.value) % INDEX_SIZE;
    while (index[pos] && !gishur_id_equal(items[index[pos] - 1].id, id)) {
        pos = (pos + 1) % INDEX_SIZE;
    }
    return pos;
}

static bool resolve(const gishur_frame *frame, const usp_gishur_item *items, size_t count, gishur_node_idx *indices) {
    uint16_t index[INDEX_SIZE] = {0};
    for (size_t i = 0; i < count; ++i) {
        size_t pos = bucket(index, items, items[i].id);
        if (index[pos]) {
            return false;
        }
        index[pos] = (uint16_t)(i + 1);
        indices[i] = gishur_node_idx_invalid();
    }
    size_t matched = 0;
    for (uint32_t i = 0; i < frame->node_count; ++i) {
        uint16_t entry = index[bucket(index, items, frame->ids[i])];
        if (!entry) {
            continue;
        }
        if (gishur_node_idx_is_valid(indices[entry - 1])) {
            return false;
        }
        indices[entry - 1] = gishur_node_idx_make(i);
        ++matched;
    }
    return matched == count;
}

bool usp_gishur_publish(usp_surface *surface, const usp_program *program, const usp_values *values,
                        const gishur_ctx *ctx, const usp_gishur_item *items, size_t count) {
    if (!surface || !ctx || (count && !items) || count > USP_SURFACE_CAPACITY) {
        return false;
    }
    gishur_frame frame = gishur_committed_frame(ctx);
    gishur_node_idx indices[USP_SURFACE_CAPACITY];
    if (count > frame.node_count || (count && !resolve(&frame, items, count, indices)) ||
        !usp_surface_begin(surface, program, values, frame.viewport_width, frame.viewport_height)) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        gishur_box box = frame.boxes[indices[i].value];
        usp_rect rect = {.x = box.x, .y = box.y, .width = box.width, .height = box.height};
        gishur_rect visible;
        usp_rect clip = {0};
        if (gishur_ctx_node_visible_rect(ctx, indices[i], NULL, &visible)) {
            clip = (usp_rect){.x = visible.x, .y = visible.y, .width = visible.width, .height = visible.height};
        }
        if (!usp_surface_place(surface, items[i].control, rect, clip)) {
            return false;
        }
    }
    return usp_surface_commit(surface);
}
