#include <ushpar/surface.h>

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "text.h"

typedef struct layer {
    double x, y, scale;
    usp_rect clip;
} layer;

typedef struct placement {
    usp_rect rect, clip;
} placement;

typedef struct frame {
    usp_node *nodes;
    uint16_t *index;
    size_t count;
    usp_rect viewport;
} frame;

struct usp_surface {
    frame live, next;
    size_t capacity;
    size_t depth;
    layer layers[USP_SURFACE_DEPTH + 1];
    const usp_program *program;
    const usp_values *values;
    uint64_t serial;
    size_t focus, capture;
    uint64_t pointer;
    double down_x, down_y;
    usp_rect dirty;
};

static_assert(USP_SURFACE_CAPACITY <= UINT16_MAX, "one-based node index");
static_assert(_Alignof(usp_surface) >= _Alignof(usp_node), "node array alignment");
static_assert(_Alignof(usp_node) >= _Alignof(uint16_t), "index alignment");

usp_surface *usp_surface_open(size_t capacity) {
    size_t stride = sizeof(usp_node) + 2 * sizeof(uint16_t);
    if (!capacity || capacity > USP_SURFACE_CAPACITY || capacity > (SIZE_MAX - sizeof(usp_surface)) / (2 * stride)) {
        return NULL;
    }
    /* Both node arrays precede the two half-full hash tables in one allocation. */
    unsigned char *storage = calloc(1, sizeof(usp_surface) + 2 * capacity * stride);
    usp_surface *s = (void *)storage;
    if (s) {
        s->capacity = capacity;
        s->live.nodes = (void *)(storage + sizeof *s);
        s->next.nodes = s->live.nodes + capacity;
        s->live.index = (void *)(storage + sizeof *s + 2 * capacity * sizeof(usp_node));
        s->next.index = s->live.index + 2 * capacity;
        s->focus = SIZE_MAX;
        s->capture = SIZE_MAX;
    }
    return s;
}

void usp_surface_close(usp_surface *s) {
    free(s);
}

static bool valid_clip(usp_rect r) {
    return fabs(r.x) <= 1e6 && fabs(r.y) <= 1e6 && r.width >= 0 && r.height >= 0 && r.width <= 1e6 && r.height <= 1e6;
}

static bool valid_box(usp_rect r) {
    return valid_clip(r) && r.width >= 1e-6 && r.height >= 1e-6;
}

static bool equal(usp_rect a, usp_rect b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static usp_rect intersect(usp_rect a, usp_rect b) {
    double x = fmax(a.x, b.x);
    double y = fmax(a.y, b.y);
    double w = fmin(a.x + a.width, b.x + b.width) - x;
    double h = fmin(a.y + a.height, b.y + b.height) - y;
    if (w <= 0 || h <= 0) {
        return (usp_rect){0};
    }
    return (usp_rect){.x = x, .y = y, .width = w, .height = h};
}

static void invalidate(usp_surface *s, usp_rect r) {
    if (r.width == 0) {
        return;
    }
    usp_rect a = s->dirty;
    if (a.width > 0) {
        double x = fmin(a.x, r.x);
        double y = fmin(a.y, r.y);
        r = (usp_rect){
            .x = x,
            .y = y,
            .width = fmax(a.x + a.width, r.x + r.width) - x,
            .height = fmax(a.y + a.height, r.y + r.height) - y,
        };
    }
    s->dirty = r;
}

usp_rect usp_surface_dirty(const usp_surface *s) {
    return s->dirty;
}

void usp_surface_presented(usp_surface *s) {
    s->dirty = (usp_rect){0};
}

static bool reject(usp_surface *s) {
    s->program = NULL;
    s->values = NULL;
    return false;
}

bool usp_surface_begin(usp_surface *s, const usp_program *p, const usp_values *values, double width, double height) {
    usp_rect viewport = {.width = width, .height = height};
    if (!p || !values || p->site_count > USP_SITES || p->binding_count > USP_BINDINGS || !valid_box(viewport)) {
        return reject(s);
    }
    memset(s->next.index, 0, 2 * s->capacity * sizeof *s->next.index);
    s->next.count = 0;
    s->next.viewport = viewport;
    s->depth = 0;
    s->layers[0] = (layer){.scale = 1, .clip = viewport};
    s->program = p;
    s->values = values;
    return true;
}

static usp_rect transform(layer parent, usp_rect box) {
    return (usp_rect){
        .x = parent.x + box.x * parent.scale,
        .y = parent.y + box.y * parent.scale,
        .width = box.width * parent.scale,
        .height = box.height * parent.scale,
    };
}

bool usp_surface_push(usp_surface *s, usp_rect box, double scale) {
    if (!s->program || s->depth == USP_SURFACE_DEPTH || !valid_box(box) || !(scale > 0 && scale <= 1e12)) {
        return reject(s);
    }
    layer parent = s->layers[s->depth];
    usp_rect r = transform(parent, box);
    scale *= parent.scale;
    if (!valid_box(r) || !(scale >= 1e-6 && scale <= 1e6)) {
        return reject(s);
    }
    s->layers[++s->depth] = (layer){
        .x = r.x,
        .y = r.y,
        .scale = scale,
        .clip = intersect(parent.clip, r),
    };
    return true;
}

bool usp_surface_pop(usp_surface *s) {
    if (!s->program || !s->depth) {
        return reject(s);
    }
    --s->depth;
    return true;
}

static bool valid_tint(usp_expr_rgb tint) {
    return tint.r >= 0 && tint.r <= 1 && tint.g >= 0 && tint.g <= 1 && tint.b >= 0 && tint.b <= 1;
}

static bool layout(const usp_surface *s, int site, uint32_t ordinal, const placement *placed, usp_node *node) {
    double step_x = 0, step_y = 0;
    usp_rect box = {.x = NAN, .y = NAN};
    node->tint = (usp_expr_rgb){.r = 1, .g = 1, .b = 1};
    for (size_t i = 0; i < s->program->binding_count; ++i) {
        const usp_binding *b = &s->program->bindings[i];
        if (b->site != site) {
            continue;
        }
        const usp_expr_value *v = &s->values->outputs[i];
        if (v->type != b->expr.type) {
            return false;
        }
        if (v->type == USP_EXPR_BOOL && !strncmp(b->name, "enabled", USP_NAME)) {
            node->disabled |= !v->boolean;
        } else if (v->type == USP_EXPR_RGB && !strncmp(b->name, "tint", USP_NAME)) {
            node->tint = v->rgb;
        } else if (v->type != USP_EXPR_SCALAR) {
            return false;
        } else if (!strncmp(b->name, "x", USP_NAME)) {
            box.x = v->scalar;
        } else if (!strncmp(b->name, "y", USP_NAME)) {
            box.y = v->scalar;
        } else if (!strncmp(b->name, "width", USP_NAME)) {
            box.width = v->scalar;
        } else if (!strncmp(b->name, "height", USP_NAME)) {
            box.height = v->scalar;
        } else if (!strncmp(b->name, "step_x", USP_NAME)) {
            step_x = v->scalar;
        } else if (!strncmp(b->name, "step_y", USP_NAME)) {
            step_y = v->scalar;
        } else {
            return false;
        }
    }
    if (placed) {
        box = placed->rect;
    } else {
        if (!valid_box(box) || !(fabs(step_x) <= 1e6 && fabs(step_y) <= 1e6)) {
            return false;
        }
        box.x += step_x * ordinal;
        box.y += step_y * ordinal;
    }
    if (!valid_box(box) || !valid_tint(node->tint)) {
        return false;
    }
    layer parent = s->layers[s->depth];
    node->rect = transform(parent, box);
    if (!valid_box(node->rect)) {
        return false;
    }
    node->clip = intersect(parent.clip, node->rect);
    if (placed) {
        usp_rect clip = transform(parent, placed->clip);
        if (!valid_clip(placed->clip) || !valid_clip(clip)) {
            return false;
        }
        node->clip = intersect(node->clip, clip);
    }
    return true;
}

static size_t bucket(const frame *f, const usp_node *node, size_t capacity) {
    uint64_t hash = usp_hash(node->site, strlen(node->site)) ^ usp_hash(&node->occurrence, sizeof node->occurrence);
    size_t pos = (size_t)(hash % (2 * capacity));
    while (f->index[pos]) {
        const usp_node *n = &f->nodes[f->index[pos] - 1];
        if (n->occurrence == node->occurrence && !strcmp(n->site, node->site)) {
            break;
        }
        pos = (pos + 1) % (2 * capacity);
    }
    return pos;
}

static bool supported(usp_control c, const char *kind) {
    static const char *const names[] = {
        [USP_LABEL] = "label",   [USP_BUTTON] = "button", [USP_SWITCH] = "switch",
        [USP_OPTION] = "option", [USP_SLIDER] = "slider",
    };
    static_assert(sizeof names / sizeof *names == USP_SLIDER + 1, "role names");
    if ((unsigned)c.role > USP_SLIDER || strncmp(kind, names[c.role], USP_NAME) ||
        (c.role == USP_LABEL) != (c.action == 0) || (c.selected && c.role != USP_SWITCH && c.role != USP_OPTION)) {
        return false;
    }
    if (c.role == USP_SLIDER) {
        return c.maximum > 0 && c.value >= 0 && c.value <= c.maximum;
    }
    return !c.maximum && !c.value;
}

static bool append(usp_surface *s, usp_control c, const placement *placed) {
    int site = usp_find_site(s->program, c.site);
    if (site < 0 || !supported(c, s->program->sites[site].kind) || s->next.count == s->capacity || !c.label ||
        !c.length || c.length >= USP_SURFACE_LABEL || usp_text_valid_prefix(c.label, c.length, false) != c.length) {
        return reject(s);
    }
    usp_node node = {
        .occurrence = c.occurrence,
        .owner = c.owner,
        .action = c.action,
        .role = c.role,
        .disabled = c.disabled,
        .selected = c.selected,
        .value = c.value,
        .preview = c.value,
        .maximum = c.maximum,
    };
    memcpy(node.site, s->program->sites[site].name, sizeof node.site);
    memcpy(node.label, c.label, c.length);
    if (node.site[USP_NAME - 1] || !layout(s, site, c.ordinal, placed, &node)) {
        return reject(s);
    }
    size_t pos = bucket(&s->next, &node, s->capacity);
    if (s->next.index[pos]) {
        return reject(s);
    }
    s->next.nodes[s->next.count++] = node;
    s->next.index[pos] = (uint16_t)s->next.count;
    return true;
}

bool usp_surface_add(usp_surface *s, usp_control c) {
    return append(s, c, NULL);
}

bool usp_surface_place(usp_surface *s, usp_control c, usp_rect rect, usp_rect clip) {
    return append(s, c, &(placement){.rect = rect, .clip = clip});
}

bool usp_surface_group(usp_surface *s, usp_control label) {
    if (s->depth == USP_SURFACE_DEPTH || label.role != USP_LABEL || !usp_surface_add(s, label)) {
        return reject(s);
    }
    const usp_node *n = &s->next.nodes[s->next.count - 1];
    double scale = s->layers[s->depth].scale;
    s->layers[++s->depth] = (layer){
        .x = n->rect.x,
        .y = n->rect.y,
        .scale = scale,
        .clip = n->clip,
    };
    return true;
}

static bool eligible(const usp_node *n) {
    return n->role != USP_LABEL && !n->disabled && n->clip.width > 0;
}

static size_t pick(const frame *f, double x, double y) {
    for (size_t i = f->count; i-- > 0;) {
        const usp_node *n = &f->nodes[i];
        usp_rect r = n->clip;
        if (n->role != USP_LABEL && x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) {
            return i;
        }
    }
    return SIZE_MAX;
}

static bool same_box(const usp_node *a, const usp_node *b) {
    return equal(a->rect, b->rect) && equal(a->clip, b->clip);
}

static bool unchanged(const usp_node *a, const usp_node *b) {
    return a->token == b->token && same_box(a, b) && a->tint.r == b->tint.r && a->tint.g == b->tint.g &&
           a->tint.b == b->tint.b && a->focused == b->focused && a->pressed == b->pressed && a->preview == b->preview;
}

static void compare(usp_surface *s) {
    if (!equal(s->next.viewport, s->live.viewport)) {
        s->dirty = s->next.viewport;
        return;
    }
    for (size_t i = 0; i < s->next.count || i < s->live.count; ++i) {
        const usp_node *a = i < s->live.count ? &s->live.nodes[i] : NULL;
        const usp_node *b = i < s->next.count ? &s->next.nodes[i] : NULL;
        if (a && b && unchanged(a, b)) {
            continue;
        }
        if (a) {
            invalidate(s, a->clip);
        }
        if (b) {
            invalidate(s, b->clip);
        }
    }
}

bool usp_surface_commit(usp_surface *s) {
    if (!s->program || s->depth || UINT64_MAX - s->serial < s->next.count) {
        return reject(s);
    }
    s->program = NULL;
    s->values = NULL;
    size_t focus = SIZE_MAX;
    size_t capture = SIZE_MAX;
    for (size_t i = 0; i < s->next.count; ++i) {
        usp_node *n = &s->next.nodes[i];
        size_t entry = s->live.index[bucket(&s->live, n, s->capacity)];
        size_t prior = entry ? entry - 1 : SIZE_MAX;
        const usp_node *old = entry ? &s->live.nodes[prior] : NULL;
        bool compatible = old && old->action == n->action && old->owner == n->owner && old->role == n->role &&
                          old->disabled == n->disabled && eligible(old) == eligible(n);
        if (compatible && prior == s->focus) {
            focus = i;
            n->focused = true;
        }
        if (!compatible || old->maximum != n->maximum || old->value != n->value || old->selected != n->selected ||
            strcmp(old->label, n->label)) {
            n->token = ++s->serial;
            continue;
        }
        n->token = old->token;
        if (prior == s->capture && same_box(old, n) && pick(&s->next, s->down_x, s->down_y) == i) {
            capture = i;
            n->pressed = old->pressed;
            n->preview = old->preview;
        }
    }
    s->focus = focus;
    s->capture = capture;
    compare(s);
    frame old = s->live;
    s->live = s->next;
    s->next = old;
    return true;
}

size_t usp_surface_count(const usp_surface *s) {
    return s->live.count;
}

const usp_node *usp_surface_at(const usp_surface *s, size_t index) {
    return index < s->live.count ? &s->live.nodes[index] : NULL;
}

const usp_node *usp_surface_pick(const usp_surface *s, double x, double y) {
    return usp_surface_at(s, pick(&s->live, x, y));
}

const usp_node *usp_surface_focused(const usp_surface *s) {
    return usp_surface_at(s, s->focus);
}

static void focus_at(usp_surface *s, size_t index) {
    if (s->focus == index) {
        return;
    }
    if (s->focus != SIZE_MAX) {
        s->live.nodes[s->focus].focused = false;
        invalidate(s, s->live.nodes[s->focus].clip);
    }
    s->focus = index;
    s->live.nodes[index].focused = true;
    invalidate(s, s->live.nodes[index].clip);
}

void usp_surface_cancel(usp_surface *s) {
    if (s->capture != SIZE_MAX) {
        usp_node *n = &s->live.nodes[s->capture];
        n->pressed = false;
        n->preview = n->value;
        invalidate(s, n->clip);
        s->capture = SIZE_MAX;
    }
}

const usp_node *usp_surface_tab(usp_surface *s, bool backward) {
    usp_surface_cancel(s);
    size_t count = s->live.count;
    size_t i = s->focus == SIZE_MAX ? (backward ? 0 : count) : s->focus;
    for (size_t j = 0; j < count; ++j) {
        if (backward) {
            i = i ? i - 1 : count - 1;
        } else {
            i = i + 1 >= count ? 0 : i + 1;
        }
        if (eligible(&s->live.nodes[i])) {
            focus_at(s, i);
            return &s->live.nodes[i];
        }
    }
    return NULL;
}

static usp_command command(const usp_node *n, int value) {
    usp_command result = {.action = n->action, .owner = n->owner, .occurrence = n->occurrence};
    switch (n->role) {
    case USP_LABEL:
        break;
    case USP_BUTTON:
        result.effect = USP_ACTIVATED;
        break;
    case USP_SWITCH:
        result.effect = USP_TOGGLED;
        result.selected = !n->selected;
        break;
    case USP_OPTION:
        result.effect = USP_SELECTED;
        result.selected = true;
        break;
    case USP_SLIDER:
        result.effect = USP_VALUE_SET;
        result.value = value;
        break;
    }
    return result;
}

usp_command usp_surface_invoke(usp_surface *s, uint64_t token, usp_request request) {
    for (size_t i = 0; i < s->live.count; ++i) {
        const usp_node *n = &s->live.nodes[i];
        if (n->token != token || !eligible(n)) {
            continue;
        }
        bool slider_request = request != USP_ACTIVATE;
        if (slider_request != (n->role == USP_SLIDER) || (unsigned)request > USP_MAXIMUM) {
            break;
        }
        usp_surface_cancel(s);
        focus_at(s, i);
        int value = n->value;
        switch (request) {
        case USP_ACTIVATE:
            break;
        case USP_DECREASE:
            value -= value > 0;
            break;
        case USP_INCREASE:
            value += value < n->maximum;
            break;
        case USP_MINIMUM:
            value = 0;
            break;
        case USP_MAXIMUM:
            value = n->maximum;
            break;
        }
        return command(n, value);
    }
    return (usp_command){0};
}

usp_command usp_surface_pointer(usp_surface *s, usp_pointer_phase phase, uint64_t pointer, double x, double y) {
    usp_command out = {0};
    if (s->capture != SIZE_MAX && pointer != s->pointer) {
        return out;
    }
    if ((unsigned)phase >= USP_CANCEL || !isfinite(x) || !isfinite(y)) {
        usp_surface_cancel(s);
        return out;
    }
    size_t hit = pick(&s->live, x, y);
    if (phase == USP_DOWN) {
        usp_surface_cancel(s);
        if (hit == SIZE_MAX || !eligible(&s->live.nodes[hit])) {
            return out;
        }
        focus_at(s, hit);
        s->capture = hit;
        s->pointer = pointer;
        s->down_x = x;
        s->down_y = y;
    }
    if (s->capture == SIZE_MAX) {
        return out;
    }
    usp_node *n = &s->live.nodes[s->capture];
    bool pressed = hit == s->capture;
    int preview = n->value;
    if (pressed && n->role == USP_SLIDER) {
        double fraction = (x - n->rect.x) / n->rect.width;
        preview = (int)round(fmin(1, fmax(0, fraction)) * n->maximum);
    }
    if (phase == USP_UP) {
        if (pressed) {
            out = command(n, preview);
        }
        usp_surface_cancel(s);
    } else if (pressed != n->pressed || preview != n->preview) {
        n->pressed = pressed;
        n->preview = preview;
        invalidate(s, n->clip);
    }
    return out;
}
