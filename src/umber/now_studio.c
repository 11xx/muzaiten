#include "now_studio.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "now_canvas.h"
#include "now_library.h"
#include "ui_theme.h"
#include <gw_program.h>
#include <umber/studio.h>
#include <ushpar/edit.h>

enum { MAX_ROWS = USP_EDIT_MAX + USP_SITES };
static const float panel_width = 364, margin = 16, header_height = 114, footer_height = 114;
static const float row_height = 56, group_height = 36, tile_height = 70, pad = 24, knob_y = 41;
static const float track_length = panel_width - 2 * pad, button_height = 36;
static const float scrub_height = 44, scrub_start = 174;

typedef enum row_kind {
    SECTION,
    TILE_LINK,
    PARAMETER,
    EXPRESSION,
} row_kind;

typedef struct row {
    row_kind kind;
    int site, index;
    float top, height;
} row;

typedef struct panel {
    float x, y, scale, height, body;
    bool narrow;
} panel;

typedef enum gesture {
    IDLE,
    BUTTON,
    CHOOSE,
    SCROLL,
    SCRUB,
    SLIDE,
    MOVE,
    RESIZE,
    TURN,
    NUDGE,
} gesture;

/* The editor invalidates source views on every preview. A gesture keeps
   indices and its committed values so every sample has the same base. */
typedef struct drag {
    gesture kind;
    SDL_MouseID mouse;
    SDL_TouchID touch;
    SDL_FingerID finger;
    SDL_Keycode key;
    int row, first, second;
    float x, y, cx, cy, pointer_x, pointer_y, scroll;
    double a, b;
    uint64_t revision;
} drag;

typedef struct field {
    bool open, replace, valid;
    char value[USP_EXPR_MAX_SOURCE + 1], original[USP_EXPR_MAX_SOURCE + 1];
    size_t length, cursor;
    usp_span span;
    double expected;
    uint64_t revision;
} field;

typedef struct adjustment {
    int index;
    double authored, live;
} adjustment;

struct mzt_now_studio {
    SDL_Window *window;
    gw_view *view;
    mzt_now_library *library;
    usp_editor *editor, *opening;
    gw_target target;
    drag held;
    field input;
    row rows[MAX_ROWS];
    int count, site, focus, hover;
    float extent, scroll;
    SDL_Keycode hot;
    uint64_t signal_until;
    double frozen_at;
    usp_expr_value signals[USP_SIGNALS];
    adjustment adjustments[USP_PARAMS];
    size_t adjustment_count;
    bool sampled;
    bool left, before, split, tiles, was_frozen;
    char message[256];
};

static const usp_editor *visible(const mzt_now_studio *s) {
    return s->before ? s->opening : s->editor;
}

static panel placement(const mzt_now_studio *s) {
    const gw_layout *layout = gw_controls(s->view);
    float fit = fminf(layout->width / (panel_width + 2 * margin),
                      layout->height / (header_height + footer_height + 3 * row_height + 2 * margin));
    float d = fminf(fit, fmaxf(1, SDL_GetWindowDisplayScale(s->window)));
    if (d <= 0) {
        return (panel){0};
    }
    bool narrow = layout->width < panel_width * 2 * d && layout->width < layout->height;
    if (s->split) {
        float room = narrow ? layout->height / (header_height + footer_height + 3 * row_height + 160)
                            : layout->width / (panel_width + 2 * margin + 256);
        d = fminf(d, room);
    }
    float w = layout->width / d, h = layout->height / d;
    float limit = narrow ? fmaxf(header_height + footer_height + 3 * row_height, h * .54f)
                         : header_height + footer_height + 9 * row_height;
    float scrub = gw_frozen(s->view) && !s->input.open && !s->split ? scrub_height : 0;
    float extent = s->extent + scrub;
    if (s->input.open) {
        extent = s->rows[s->focus].kind == EXPRESSION ? 294 : 168;
    }
    float height = fminf(fminf(h - 2 * margin, limit), header_height + footer_height + fmaxf(3 * row_height, extent));
    return (panel){
        .x = d * (narrow    ? (w - panel_width) / 2
                  : s->left ? margin
                            : w - panel_width - margin),
        .y = d * (narrow && !s->left ? h - height - margin : margin),
        .scale = d,
        .height = height,
        .body = height - header_height - footer_height - scrub,
        .narrow = narrow,
    };
}

static void scroll_to(mzt_now_studio *s, panel p, float position) {
    s->scroll = SDL_clamp(position, 0.f, fmaxf(0, s->extent - p.body));
    s->hover = -1;
}

static void scroll_list(mzt_now_studio *s, panel p, float position) {
    scroll_to(s, p, position);
    if (s->focus < 0) {
        return;
    }
    row focused = s->rows[s->focus];
    if (focused.top + focused.height > s->scroll && focused.top < s->scroll + p.body) {
        return;
    }
    int step = focused.top < s->scroll ? 1 : -1;
    for (int i = s->focus + step; i >= 0 && i < s->count; i += step) {
        row r = s->rows[i];
        if (r.kind != SECTION && r.top >= s->scroll && r.top + r.height <= s->scroll + p.body) {
            s->focus = i;
            break;
        }
    }
}

static void focus(mzt_now_studio *s, int index) {
    if (index < 0 || index >= s->count) {
        return;
    }
    s->focus = index;
    panel p = placement(s);
    row r = s->rows[index];
    float top = r.top;
    if (index && s->rows[index - 1].kind == SECTION) {
        top -= group_height;
    }
    scroll_to(s, p, SDL_clamp(s->scroll, r.top + r.height - p.body, top));
}

static void add_row(mzt_now_studio *s, row_kind kind, int site, int index) {
    float height = kind == SECTION ? group_height : kind == TILE_LINK ? tile_height : row_height;
    float y = kind == TILE_LINK ? (float)(s->count / 2) * tile_height : s->extent;
    s->rows[s->count++] = (row){.kind = kind, .site = site, .index = index, .top = y, .height = height};
    s->extent = y + height;
}

static void select_site(mzt_now_studio *s, int site, bool tiles, const gw_target *target) {
    const usp_program *p = usp_editor_program(visible(s));
    s->target = (gw_target){0};
    if (target) {
        s->target = *target;
    } else if (site >= 0) {
        gw_site_target(s->view, p->sites[site].name, &s->target);
    }
    s->tiles = tiles;
    s->site = site;
    s->count = 0;
    s->extent = 0;
    s->scroll = 0;
    s->focus = -1;
    s->hover = -1;
    s->message[0] = 0;
    for (int i = 0; i < p->site_count; ++i) {
        if (tiles) {
            add_row(s, TILE_LINK, i, i);
            continue;
        }
        if (site >= 0 && site != i) {
            continue;
        }
        if (site < 0) {
            add_row(s, SECTION, i, i);
        }
        for (int j = 0; j < p->param_count; ++j) {
            if (p->params[j].site == i) {
                add_row(s, PARAMETER, i, j);
            }
        }
        for (int j = 0; j < p->binding_count; ++j) {
            if (p->bindings[j].site == i) {
                add_row(s, EXPRESSION, i, j);
            }
        }
    }
    for (int i = 0; i < s->count; ++i) {
        if (s->rows[i].kind != SECTION) {
            focus(s, i);
            break;
        }
    }
}

static void report(mzt_now_studio *s, usp_error error) {
    if (error.where.line) {
        snprintf(s->message, sizeof s->message, "L%u.%u  %s", error.where.line, error.where.column, error.message);
    } else {
        SDL_strlcpy(s->message, error.message[0] ? error.message : "Edit rejected", sizeof s->message);
    }
}

static bool publish(mzt_now_studio *s, bool save) {
    bool ok = mzt_now_library_publish(s->library, save);
    const usp_program *p = usp_editor_program(s->editor);
    for (size_t i = s->adjustment_count; i-- > 0;) {
        adjustment a = s->adjustments[i];
        const usp_param *v = &p->params[a.index];
        if (v->value == a.authored) {
            gw_adjust(s->view, p->sites[v->site].name, a.live);
        } else if (save) {
            s->adjustments[i] = s->adjustments[--s->adjustment_count];
        }
    }
    if (!ok) {
        SDL_utf8strlcpy(s->message, mzt_now_library_error(s->library), sizeof s->message);
        return false;
    }
    return true;
}

static void discard_preview(mzt_now_studio *s) {
    if (usp_editor_pending(s->editor)) {
        usp_editor_cancel(s->editor);
        publish(s, false);
    }
}

static bool preview(mzt_now_studio *s, uint64_t revision, const usp_edit *edits, size_t count) {
    usp_error error = {0};
    s->message[0] = 0;
    if (!count) {
        discard_preview(s);
        return true;
    }
    if (!usp_editor_preview(s->editor, revision, edits, count, NULL, &error)) {
        report(s, error);
    } else if (publish(s, false)) {
        return true;
    }
    discard_preview(s);
    return false;
}

static void sample_signals(mzt_now_studio *s) {
    const usp_values *v = gw_evaluated(s->view);
    if (v) {
        size_t n = usp_editor_program(s->editor)->signal_count;
        memcpy(s->signals, v->inputs, n * sizeof *s->signals);
        s->sampled = true;
    }
}

/* Text input and Return can arrive together before a decorating frame
   evaluates the preview. Check that draft against the last scene inputs. */
static bool can_commit(mzt_now_studio *s, usp_error *error) {
    const usp_error *fault = gw_fault(s->view);
    if (fault) {
        *error = *fault;
        return false;
    }
    if (gw_evaluated(s->view)) {
        return true;
    }
    const usp_program *p = usp_editor_program(s->editor);
    if (!s->sampled) {
        return gw_preflight(s->view, p, error);
    }
    double params[USP_PARAMS];
    for (int i = 0; i < p->param_count; ++i) {
        params[i] = p->params[i].value;
    }
    for (size_t i = 0; i < s->adjustment_count; ++i) {
        adjustment a = s->adjustments[i];
        if (params[a.index] == a.authored) {
            params[a.index] = a.live;
        }
    }
    usp_values result;
    return usp_evaluate(p, params, s->signals, &result, error);
}

static bool commit(mzt_now_studio *s) {
    if (!usp_editor_pending(s->editor)) {
        return true;
    }
    usp_error error = {0};
    if (!can_commit(s, &error) || !usp_editor_commit(s->editor, &error)) {
        report(s, error);
        discard_preview(s);
        return false;
    }
    publish(s, true);
    return true;
}

static usp_edit literal(const usp_program *p, int index, double expected, double value) {
    const usp_param *param = &p->params[index];
    return (usp_edit){
        .site = p->sites[param->site].name,
        .name = param->name,
        .kind = USP_EDIT_PARAM,
        .param = {.expected = expected, .value = value},
    };
}

static usp_edit expression(const usp_program *p, int index, const char *old, size_t old_size, const char *text,
                           size_t n) {
    const usp_binding *binding = &p->bindings[index];
    return (usp_edit){
        .site = p->sites[binding->site].name,
        .name = binding->name,
        .kind = USP_EDIT_BINDING,
        .binding = {.expected = old, .value = text, .expected_length = old_size, .length = n},
    };
}

static void reset(mzt_now_studio *s) {
    const usp_editor *defaults = mzt_now_library_defaults_editor(s->library);
    if (!defaults) {
        SDL_strlcpy(s->message, "Original design unavailable", sizeof s->message);
        return;
    }
    const usp_program *p = usp_editor_program(s->editor), *base = usp_editor_program(defaults);
    usp_edit edits[USP_EDIT_MAX];
    size_t count = 0;
    for (int i = 0; i < p->param_count; ++i) {
        const usp_param *v = &p->params[i];
        int site = usp_find_site(base, p->sites[v->site].name);
        int j = usp_find_param(base, site, v->name);
        if (j >= 0 && v->value != base->params[j].value) {
            edits[count++] = literal(p, i, v->value, base->params[j].value);
        }
    }
    for (int i = 0; i < p->binding_count; ++i) {
        const usp_binding *b = &p->bindings[i];
        int site = usp_find_site(base, p->sites[b->site].name);
        int j = usp_find_binding(base, site, b->name);
        if (j < 0) {
            continue;
        }
        usp_span a = usp_editor_map(s->editor)->bindings[i], d = usp_editor_map(defaults)->bindings[j];
        const char *old = usp_editor_source(s->editor, NULL) + a.offset;
        const char *text = usp_editor_source(defaults, NULL) + d.offset;
        if (a.length != d.length || memcmp(old, text, d.length)) {
            edits[count++] = expression(p, i, old, a.length, text, d.length);
        }
    }
    if (count && preview(s, usp_editor_revision(s->editor), edits, count)) {
        commit(s);
    }
}

static void stop_input(mzt_now_studio *s) {
    if (s->held.kind == SCRUB) {
        gw_set_time(s->view, s->held.a);
    }
    if (s->input.open) {
        SDL_StopTextInput(s->window);
        s->input.open = false;
    }
    s->held = (drag){0};
    s->hot = SDLK_UNKNOWN;
    s->hover = -1;
}

static void cancel_gesture(mzt_now_studio *s) {
    stop_input(s);
    s->message[0] = 0;
    discard_preview(s);
}

void mzt_now_studio_signal(mzt_now_studio *s, bool available) {
    if (s && available) {
        s->signal_until = SDL_GetTicks() + 500;
    }
}

mzt_now_studio *mzt_now_studio_create(SDL_Window *win, gw_view *v, mzt_now_library *library) {
    if (!win || !v || !library) {
        return NULL;
    }
    mzt_now_studio *s = calloc(1, sizeof *s);
    if (s) {
        s->window = win;
        s->view = v;
        s->library = library;
    }
    return s;
}

bool mzt_now_studio_active(const mzt_now_studio *s) {
    return s && s->editor;
}

void mzt_now_studio_cancel(mzt_now_studio *s) {
    if (!mzt_now_studio_active(s)) {
        return;
    }
    stop_input(s);
    if (s->split) {
        gw_compare(s->view, NULL);
        s->split = false;
    }
    if (s->editor == mzt_now_library_editor(s->library)) {
        discard_preview(s);
        if (s->before) {
            publish(s, false);
        }
    }
    gw_freeze(s->view, s->was_frozen);
    usp_editor_close(s->opening);
    s->opening = NULL;
    s->editor = NULL;
    s->before = false;
}

void mzt_now_studio_destroy(mzt_now_studio *s) {
    mzt_now_studio_cancel(s);
    free(s);
}

void mzt_now_studio_sync(mzt_now_studio *s) {
    if (!mzt_now_studio_active(s)) {
        return;
    }
    if (s->editor != mzt_now_library_editor(s->library)) {
        mzt_now_studio_cancel(s);
    } else if (s->split && !gw_comparing(s->view)) {
        s->split = false;
        cancel_gesture(s);
        SDL_strlcpy(s->message, "Split preview unavailable. Returned to one scene.", sizeof s->message);
    } else if (!s->target.id && (s->held.kind == MOVE || s->held.kind == RESIZE || s->held.kind == TURN)) {
        cancel_gesture(s);
    }
}

/* A player knob can be turned without changing its source literal. Preserve
   its opening position for comparison and for canceling a preview. */
static void remember_adjustments(mzt_now_studio *s) {
    s->adjustment_count = 0;
    if (!s->opening) {
        return;
    }
    const usp_program *p = usp_editor_program(s->editor);
    double values[USP_PARAMS];
    gw_preserve_parameters(s->view,p,values);
    usp_edit edits[USP_PARAMS];
    for (int i = 0; i < p->param_count; ++i) {
        const usp_param *v = &p->params[i];
        double live = values[i];
        if (live == v->value || strcmp(v->name, "angle") || strcmp(p->sites[v->site].kind, "knob")) {
            continue;
        }
        size_t at = s->adjustment_count++;
        s->adjustments[at] = (adjustment){.index = i, .authored = v->value, .live = live};
        edits[at] = literal(p, i, v->value, live);
    }
    if (s->adjustment_count &&
        !usp_editor_apply(s->opening, usp_editor_revision(s->opening), edits, s->adjustment_count, NULL, NULL)) {
        usp_editor_close(s->opening);
        s->opening = NULL;
    }
}

static void open_studio(mzt_now_studio *s) {
    s->editor = mzt_now_library_editor(s->library);
    if (!s->editor) {
        return;
    }
    gw_cancel_input(s->view);
    s->sampled = false;
    sample_signals(s);
    s->was_frozen = gw_frozen(s->view);
    s->frozen_at = gw_time(s->view);
    size_t length = 0;
    const char *source = usp_editor_source(s->editor, &length);
    const usp_program *p = usp_editor_program(s->editor);
    s->opening = usp_editor_open(source, length, p->signal_specs, p->signal_count, NULL, NULL, NULL);
    remember_adjustments(s);
    select_site(s, -1, false, NULL);
}

static void begin_field(mzt_now_studio *s) {
    row r = s->rows[s->focus];
    const usp_map *map = usp_editor_map(s->editor);
    usp_span span = r.kind == PARAMETER ? map->params[r.index] : map->bindings[r.index];
    if (span.length > USP_EXPR_MAX_SOURCE || !SDL_StartTextInput(s->window)) {
        SDL_strlcpy(s->message, "Text input unavailable", sizeof s->message);
        return;
    }
    field *f = &s->input;
    *f = (field){
        .open = true,
        .replace = true,
        .valid = true,
        .length = span.length,
        .cursor = span.length,
        .span = span,
        .revision = usp_editor_revision(s->editor),
    };
    if (r.kind == PARAMETER) {
        f->expected = usp_editor_program(s->editor)->params[r.index].value;
    }
    memcpy(f->original, usp_editor_source(s->editor, NULL) + span.offset, span.length);
    memcpy(f->value, f->original, span.length);
    s->message[0] = 0;
}

static int choices(const usp_program *p, int index) {
    const usp_param *v = &p->params[index];
    if (v->minimum != 0 || v->maximum < 1 || v->maximum > 3 || v->maximum != floor(v->maximum) ||
        !gw_choice(p, index, (int)v->maximum)) {
        return 0;
    }
    return (int)v->maximum + 1;
}

static bool test_field(mzt_now_studio *s) {
    field *f = &s->input;
    row r = s->rows[s->focus];
    const usp_program *p = usp_editor_program(s->editor);
    if (!strcmp(f->original, f->value)) {
        return preview(s, f->revision, NULL, 0);
    }
    usp_edit edit;
    if (r.kind == EXPRESSION) {
        edit = expression(p, r.index, f->original, f->span.length, f->value, f->length);
    } else {
        usp_expr formula;
        usp_expr_value result;
        usp_expr_error error = {0};
        const usp_param *param = &p->params[r.index];
        if (!usp_expr_compile(f->value, f->length, NULL, NULL, &formula, &error) ||
            !usp_expr_eval(&formula, NULL, 0, &result, &error) || result.type != USP_EXPR_SCALAR) {
            SDL_strlcpy(s->message, error.message ? error.message : "Enter a number", sizeof s->message);
            discard_preview(s);
            return false;
        }
        if (choices(p, r.index) && floor(result.scalar) != result.scalar) {
            SDL_strlcpy(s->message, "Choose a whole number", sizeof s->message);
            discard_preview(s);
            return false;
        }
        if (result.scalar < param->minimum || result.scalar > param->maximum) {
            snprintf(s->message, sizeof s->message, "Use a value from %.6g to %.6g", param->minimum, param->maximum);
            discard_preview(s);
            return false;
        }
        edit = literal(p, r.index, f->expected, result.scalar);
    }
    return preview(s, f->revision, &edit, 1);
}

static void type_text(mzt_now_studio *s, const char *text) {
    field *f = &s->input;
    if (!f->open || !text || !*text) {
        return;
    }
    size_t n = strlen(text);
    if (n > USP_EXPR_MAX_SOURCE - (f->replace ? 0 : f->length)) {
        f->valid = false;
        discard_preview(s);
        SDL_strlcpy(s->message, "Expression too long", sizeof s->message);
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        if (text[i] < ' ' || text[i] > '~') {
            f->valid = false;
            discard_preview(s);
            SDL_strlcpy(s->message, "Use a single line of ASCII", sizeof s->message);
            return;
        }
    }
    if (f->replace) {
        f->length = f->cursor = 0;
        f->value[0] = 0;
        f->replace = false;
    }
    memmove(f->value + f->cursor + n, f->value + f->cursor, f->length - f->cursor + 1);
    memcpy(f->value + f->cursor, text, n);
    f->cursor += n;
    f->length += n;
    f->valid = test_field(s);
}

static void edit_key(mzt_now_studio *s, SDL_Keycode key, bool ctrl) {
    field *f = &s->input;
    if (ctrl) {
        if (key == SDLK_A) {
            f->replace = true;
            f->cursor = f->length;
        } else if (key == SDLK_V) {
            char *text = SDL_GetClipboardText();
            type_text(s, text);
            SDL_free(text);
        } else if (key == SDLK_C && f->replace) {
            SDL_SetClipboardText(f->value);
        }
        return;
    }
    switch (key) {
    case SDLK_ESCAPE:
        cancel_gesture(s);
        return;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
        if (f->valid && !gw_fault(s->view)) {
            f->valid = commit(s);
            if (f->valid) {
                stop_input(s);
            }
        }
        return;
    case SDLK_LEFT:
        f->cursor = f->replace ? 0 : f->cursor ? f->cursor - 1 : 0;
        break;
    case SDLK_RIGHT:
        f->cursor = !f->replace && f->cursor < f->length ? f->cursor + 1 : f->length;
        break;
    case SDLK_HOME:
        f->cursor = 0;
        break;
    case SDLK_END:
        f->cursor = f->length;
        break;
    case SDLK_BACKSPACE:
    case SDLK_DELETE:
        if (f->replace) {
            f->cursor = f->length = 0;
            f->value[0] = 0;
        } else {
            if (key == SDLK_BACKSPACE) {
                if (!f->cursor) {
                    return;
                }
                --f->cursor;
            }
            if (f->cursor == f->length) {
                return;
            }
            memmove(f->value + f->cursor, f->value + f->cursor + 1, f->length - f->cursor);
            --f->length;
        }
        f->valid = test_field(s);
        break;
    default:
        return;
    }
    f->replace = false;
}

typedef struct button {
    SDL_Keycode key;
    float x, y, width;
    const char *name;
} button;

static const button actions[] = {
    {SDLK_BACKSLASH, 157, 12, 55, "Split"}, {SDLK_D, 218, 12, 61, "Dock"},        {SDLK_ESCAPE, 285, 12, 63, "Done"},
    {SDLK_A, 218, 54, 55, "All"},           {SDLK_S, 279, 54, 69, "Sites"},       {SDLK_Z, 16, -102, 52, "Undo"},
    {SDLK_Y, 73, -102, 52, "Redo"},         {SDLK_R, 130, -102, 72, "Reset all"}, {SDLK_F, 207, -102, 68, "Freeze"},
    {SDLK_B, 280, -102, 68, "Before"},
};

static const button editing[] = {
    {SDLK_ESCAPE, 16, -102, 163, "Cancel"},
    {SDLK_RETURN, 185, -102, 163, "Apply"},
};

static bool split_view(mzt_now_studio *s, bool show) {
    if (show && s->before) {
        if (!publish(s, false)) {
            return false;
        }
        s->before = false;
    }
    if (!s->opening || !gw_compare(s->view, show ? usp_editor_program(s->opening) : NULL)) {
        SDL_strlcpy(s->message, "Comparison unavailable", sizeof s->message);
        return false;
    }
    s->split = show;
    focus(s, s->focus);
    return true;
}

static bool valid_history(const usp_program *candidate, void *context, usp_error *error) {
    return gw_preflight(context, candidate, error);
}

static void activate(mzt_now_studio *s, SDL_Keycode key) {
    usp_error error = {0};
    if (s->input.open) {
        edit_key(s, key, false);
        return;
    }
    s->message[0] = 0;
    switch (key) {
    case SDLK_ESCAPE:
        mzt_now_studio_cancel(s);
        break;
    case SDLK_D:
        s->left = !s->left;
        s->hot = SDLK_UNKNOWN;
        s->hover = -1;
        break;
    case SDLK_A:
    case SDLK_S:
        select_site(s, -1, key == SDLK_S, NULL);
        break;
    case SDLK_F:
        if (s->split) {
            break;
        }
        gw_freeze(s->view, !gw_frozen(s->view));
        s->frozen_at = gw_time(s->view);
        focus(s, s->focus);
        break;
    case SDLK_BACKSLASH:
        split_view(s, !s->split);
        break;
    case SDLK_B:
        if (s->split && !split_view(s, false)) {
            break;
        }
        if (!s->opening) {
            SDL_strlcpy(s->message, "Comparison unavailable", sizeof s->message);
        } else if (s->before) {
            s->before = !publish(s, false);
        } else if (gw_activate(s->view, usp_editor_program(s->opening), &error)) {
            s->before = true;
        } else {
            report(s, error);
        }
        break;
    case SDLK_R:
        if (!s->before) {
            reset(s);
        }
        break;
    case SDLK_Z:
    case SDLK_Y:
        if (s->before) {
            break;
        }
        if (usp_editor_restore(s->editor, key == SDLK_Z ? USP_HISTORY_UNDO : USP_HISTORY_REDO, valid_history,
                               s->view, &error)) {
            publish(s, true);
        } else {
            report(s, error);
        }
        break;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
        if (s->focus >= 0 && s->focus < s->count) {
            row r = s->rows[s->focus];
            if (r.kind == TILE_LINK || r.kind == SECTION) {
                select_site(s, r.site, false, NULL);
            } else if (!s->before) {
                begin_field(s);
            }
        }
        break;
    }
}

static void move_focus(mzt_now_studio *s, int step) {
    if (s->count <= 0) {
        s->focus = -1;
        return;
    }
    int index = (s->focus >= 0 && s->focus < s->count) ? s->focus : (step < 0 ? 0 : s->count - 1);
    for (int i = 0; i < s->count; ++i) {
        index = ((index + step) % s->count + s->count) % s->count;
        if (s->rows[index].kind != SECTION) {
            focus(s, index);
            return;
        }
    }
}

static void nudge(mzt_now_studio *s, SDL_Keycode key, bool fine) {
    if (s->focus < 0 || s->focus >= s->count) {
        return;
    }
    row r = s->rows[s->focus];
    if (r.kind != PARAMETER || s->before) {
        return;
    }
    const usp_program *p = usp_editor_program(s->editor);
    const usp_param *v = &p->params[r.index];
    if (s->held.kind == IDLE) {
        s->held = (drag){
            .kind = NUDGE,
            .key = key,
            .a = v->value,
            .revision = usp_editor_revision(s->editor),
        };
    }
    bool discrete = choices(p, r.index) > 0;
    double step = discrete ? 1 : (v->maximum - v->minimum) / (fine ? 200 : 40);
    double current = discrete ? round(v->value) : v->value;
    double value = SDL_clamp(current + (key == SDLK_RIGHT ? step : -step), v->minimum, v->maximum);
    if (value != v->value) {
        usp_edit edit = literal(p, r.index, s->held.a, value);
        preview(s, s->held.revision, &edit, 1);
    }
    focus(s, s->focus);
}

static void keyboard(mzt_now_studio *s, const SDL_KeyboardEvent *e) {
    SDL_Keycode key = e->key;
    bool shift = (e->mod & SDL_KMOD_SHIFT) != 0;
    bool ctrl = (e->mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    if (s->held.kind != IDLE) {
        if (key == SDLK_ESCAPE) {
            cancel_gesture(s);
        } else if (s->held.kind == NUDGE && key == s->held.key) {
            nudge(s, key, shift);
        }
        return;
    }
    if (s->input.open) {
        if (!e->repeat || (key != SDLK_RETURN && key != SDLK_KP_ENTER)) {
            edit_key(s, key, ctrl);
        }
    } else if (ctrl) {
        if (key == SDLK_Z || key == SDLK_Y) {
            activate(s, key == SDLK_Z && shift ? SDLK_Y : key);
        }
    } else if (!s->split && gw_frozen(s->view) && (key == SDLK_LEFTBRACKET || key == SDLK_RIGHTBRACKET)) {
        double delta = shift ? .01 : .1;
        gw_set_time(s->view, gw_time(s->view) + (key == SDLK_RIGHTBRACKET ? delta : -delta));
        if (fabs(gw_time(s->view) - s->frozen_at) > 10) {
            s->frozen_at = gw_time(s->view);
        }
    } else if (key == SDLK_TAB || key == SDLK_UP || key == SDLK_DOWN) {
        int amount = s->tiles && key != SDLK_TAB && s->count > 1 ? 2 : 1;
        move_focus(s, key == SDLK_UP || (key == SDLK_TAB && shift) ? -amount : amount);
    } else if (s->focus >= 0 && (key == SDLK_LEFT || key == SDLK_RIGHT)) {
        if (s->tiles) {
            move_focus(s, key == SDLK_RIGHT ? 1 : -1);
        } else if (!e->repeat) {
            /* A repeat can extend a held nudge above. Only a fresh press
             * can start an edit after cancellation or a change of owner. */
            nudge(s, key, shift);
        }
    } else if (key == SDLK_HOME || key == SDLK_END) {
        if (s->count > 0) {
            s->focus = key == SDLK_HOME ? s->count - 1 : 0;
            move_focus(s, key == SDLK_HOME ? 1 : -1);
        }
    } else if (!e->repeat && key != SDLK_Z && key != SDLK_Y) {
        activate(s, shift && key == SDLK_B ? SDLK_BACKSLASH : key);
    }
}

typedef struct handles {
    int x, y, scale, turn;
    float corner_x, corner_y, dial_x, dial_y, stem_x, stem_y, angle;
} handles;

static handles controls(const mzt_now_studio *s, float d) {
    const usp_program *p = usp_editor_program(visible(s));
    gw_box b = s->target.box;
    handles t = {
        .x = usp_find_param(p, s->site, "x"),
        .y = usp_find_param(p, s->site, "y"),
        .scale = usp_find_param(p, s->site, "scale"),
        .turn = usp_find_param(p, s->site, "turn"),
    };
    if (t.x < 0) {
        t.x = usp_find_param(p, s->site, "cx");
    }
    if (t.y < 0) {
        t.y = usp_find_param(p, s->site, "cy");
    }
    if (t.scale < 0) {
        t.scale = usp_find_param(p, s->site, "size");
    }
    const gw_layout *l = gw_controls(s->view);
    if (t.turn >= 0 || usp_find_binding(p, s->site, "turn") >= 0) {
        t.angle = l->cover_turn * (float)(SDL_PI_D / 180.);
    }
    float co = cosf(t.angle), si = sinf(t.angle);
    float cx = b.x + b.w / 2, cy = b.y + b.h / 2;
    t.corner_x = cx + (b.w * co - b.h * si) / 2;
    t.corner_y = cy + (b.w * si + b.h * co) / 2;
    t.stem_x = cx + b.h * si / 2;
    t.stem_y = cy - b.h * co / 2;
    t.dial_x = t.stem_x + 22 * d * si;
    t.dial_y = t.stem_y - 22 * d * co;
    if (t.dial_x < 14 * d || t.dial_y < 14 * d || t.dial_x > l->width - 14 * d || t.dial_y > l->height - 14 * d) {
        t.dial_x = t.stem_x - 16 * d * si;
        t.dial_y = t.stem_y + 16 * d * co;
    }
    return t;
}

static void select_parameter(mzt_now_studio *s, int index) {
    for (int i = 0; i < s->count; ++i) {
        if (s->rows[i].kind == PARAMETER && s->rows[i].index == index) {
            focus(s, i);
            return;
        }
    }
}

static void pick(mzt_now_studio *s, panel p, float x, float y) {
    drag *h = &s->held;
    const usp_program *doc = usp_editor_program(visible(s));
    handles t = controls(s, p.scale);
    if (!s->before && s->target.id && t.scale >= 0 && hypotf(x - t.corner_x, y - t.corner_y) <= 18 * p.scale) {
        h->kind = RESIZE;
        h->first = t.scale;
    } else if (!s->before && s->target.id && t.turn >= 0 && hypotf(x - t.dial_x, y - t.dial_y) <= 18 * p.scale) {
        h->kind = TURN;
        h->first = t.turn;
    } else {
        gw_target target;
        const char *name = gw_pick(s->view, x, y, &target) ? gw_target_site(&target) : NULL;
        int site = name ? usp_find_site(doc, name) : -1;
        select_site(s, site, false, site >= 0 ? &target : NULL);
        if (site < 0 || s->before) {
            return;
        }
        t = controls(s, p.scale);
        if (t.x < 0 || t.y < 0) {
            return;
        }
        h->kind = MOVE;
        h->first = t.x;
        h->second = t.y;
        h->b = doc->params[t.y].value;
    }
    gw_box box = s->target.box;
    h->cx = box.x + box.w / 2;
    h->cy = box.y + box.h / 2;
    h->a = doc->params[h->first].value;
    if (h->kind != MOVE) {
        select_parameter(s, h->first);
    }
}

static double bounded(const usp_param *v, double value) {
    return SDL_clamp(value, v->minimum, v->maximum);
}

static void manipulate(mzt_now_studio *s, panel p, float x, float y) {
    drag *h = &s->held;
    h->pointer_x = x;
    h->pointer_y = y;
    const usp_program *doc = usp_editor_program(s->editor);
    const usp_param *v = &doc->params[h->first];
    double dx = x - h->x, dy = y - h->y;
    double a = h->a, b = h->b;
    bool moved = hypot(dx, dy) >= 2 * p.scale;
    if (h->kind == SLIDE) {
        double t = ((x - p.x) / p.scale - pad) / track_length;
        t = round(SDL_clamp(t, 0., 1.) * 1000.) / 1000.;
        int count = choices(doc, h->first);
        a = count ? floor(t * count) : (1 - t) * v->minimum + t * v->maximum;
    } else if (moved && h->kind == MOVE) {
        double d = fmax(.001, gw_controls(s->view)->scale);
        a += round(!strcmp(v->name, "cx") ? dx : dx / d);
        b += round(!strcmp(doc->params[h->second].name, "cy") ? dy : dy / d);
        select_parameter(s, fabs(dx) >= fabs(dy) ? h->first : h->second);
    } else if (moved && h->kind == RESIZE) {
        double radius = fmax(1, hypot(h->x - h->cx, h->y - h->cy));
        a = round(1000 * h->a * hypot(x - h->cx, y - h->cy) / radius) / 1000;
    } else if (moved && h->kind == TURN) {
        double delta = atan2(y - h->cy, x - h->cx) - atan2(h->y - h->cy, h->x - h->cx);
        a += round(remainder(delta * (180. / SDL_PI_D), 360.) * 10.) / 10.;
        if (v->maximum - v->minimum >= 360.) {
            a += a > v->maximum ? -360. : a < v->minimum ? 360. : 0.;
        }
    }
    a = bounded(v, a);
    if (h->kind == MOVE) {
        b = bounded(&doc->params[h->second], b);
    }
    if (a == v->value && (h->kind != MOVE || b == doc->params[h->second].value)) {
        return;
    }
    usp_edit edits[2];
    size_t count = 0;
    if (a != h->a) {
        edits[count++] = literal(doc, h->first, h->a, a);
    }
    if (b != h->b) {
        edits[count++] = literal(doc, h->second, h->b, b);
    }
    preview(s, h->revision, edits, count);
}

static float button_y(panel p, button b) {
    return b.y < 0 ? p.height + b.y : b.y;
}

static SDL_Keycode button_at(const mzt_now_studio *s, panel p, float x, float y) {
    const button *buttons = s->input.open ? editing : actions;
    size_t n = s->input.open ? SDL_arraysize(editing) : SDL_arraysize(actions);
    for (size_t i = 0; i < n; ++i) {
        button b = buttons[i];
        float top = button_y(p, b);
        if (x >= b.x && x < b.x + b.width && y >= top && y < top + button_height) {
            return b.key;
        }
    }
    return SDLK_UNKNOWN;
}

static int row_at(const mzt_now_studio *s, panel p, float x, float y) {
    if (s->input.open || y < header_height || y >= header_height + p.body || x < 10 || x >= panel_width - 14) {
        return -1;
    }
    float offset = y - header_height + s->scroll;
    for (int i = 0; i < s->count; ++i) {
        row r = s->rows[i];
        if (offset >= r.top && offset < r.top + r.height && (!s->tiles || (i % 2 == (x >= panel_width / 2)))) {
            return i;
        }
    }
    return -1;
}

/* Scrubbing restores the presentation and its sampled wave. Playback remains host-owned. */
static void scrub_time(mzt_now_studio *s, float x) {
    double lo = fmax(0., s->frozen_at - 10.), hi = fmin(1e9, s->frozen_at + 10.);
    double t = (x - scrub_start) / (panel_width - pad - scrub_start);
    gw_set_time(s->view, lo + (hi - lo) * SDL_clamp(t, 0., 1.));
}

static void press(mzt_now_studio *s, panel p, float x, float y) {
    drag *h = &s->held;
    if (s->hot) {
        h->kind = BUTTON;
        h->key = s->hot;
    } else if (s->input.open) {
        return;
    } else if (x < 0 || x >= panel_width || y < 0 || y >= p.height) {
        if (!s->split) {
            pick(s, p, h->x, h->y);
        }
    } else if (!s->split && gw_frozen(s->view) && y >= header_height + p.body && y < p.height - footer_height &&
               x >= scrub_start - 10) {
        h->kind = SCRUB;
        h->a = gw_time(s->view);
        scrub_time(s, x);
    } else if (x >= panel_width - 14 && y >= header_height && y < header_height + p.body && s->extent > p.body) {
        h->kind = SCROLL;
        scroll_list(s, p, ((y - header_height) / p.body) * s->extent - p.body / 2);
        h->scroll = s->scroll;
    } else if (s->hover >= 0) {
        row r = s->rows[s->hover];
        h->row = s->hover;
        float offset = y - header_height + s->scroll - r.top;
        bool choice = r.kind == PARAMETER && choices(usp_editor_program(s->editor), r.index);
        if (!s->before && r.kind == PARAMETER && (choice ? offset >= 20 : fabsf(offset - knob_y) <= 14)) {
            s->focus = s->hover;
            h->kind = SLIDE;
            h->first = r.index;
            h->a = usp_editor_program(s->editor)->params[r.index].value;
            manipulate(s, p, h->x, h->y);
        } else {
            h->kind = CHOOSE;
        }
    }
}

static void pointer(mzt_now_studio *s, float px, float py, bool down, bool up, drag id) {
    panel p = placement(s);
    drag *h = &s->held;
    if (!isfinite(px) || !isfinite(py) || p.scale <= 0 || h->kind == NUDGE ||
        (h->kind != IDLE && (down || id.touch != h->touch || id.finger != h->finger || id.mouse != h->mouse))) {
        return;
    }
    float x = (px - p.x) / p.scale, y = (py - p.y) / p.scale;
    s->hot = button_at(s, p, x, y);
    s->hover = row_at(s, p, x, y);
    if (down) {
        *h = id;
        h->x = px;
        h->y = py;
        h->scroll = s->scroll;
        h->revision = usp_editor_revision(s->editor);
        press(s, p, x, y);
        return;
    }
    float dy = (py - h->y) / p.scale;
    switch (h->kind) {
    case BUTTON:
        if (up && h->key == s->hot) {
            activate(s, h->key);
        }
        break;
    case CHOOSE:
        if (fabsf(dy) > 6) {
            scroll_list(s, p, h->scroll - dy);
            h->row = -1;
        } else if (up && s->hover >= 0 && s->hover == h->row) {
            row r = s->rows[s->hover];
            focus(s, s->hover);
            if (r.kind != PARAMETER || x > panel_width - 113) {
                activate(s, SDLK_RETURN);
            }
        }
        break;
    case SCROLL:
        scroll_list(s, p, h->scroll + dy * s->extent / p.body);
        break;
    case SCRUB:
        scrub_time(s, x);
        break;
    case MOVE:
    case TURN:
    case RESIZE:
    case SLIDE:
        manipulate(s, p, px, py);
        if (up) {
            commit(s);
        }
        break;
    case IDLE:
    case NUDGE:
        break;
    }
    if (up) {
        *h = (drag){0};
    }
}

static void mouse(mzt_now_studio *s, const SDL_Event *e) {
    bool move = e->type == SDL_EVENT_MOUSE_MOTION;
    SDL_MouseID id = move ? e->motion.which : e->button.which;
    int w, h;
    if (id == SDL_TOUCH_MOUSEID || (!move && e->button.button != SDL_BUTTON_LEFT) ||
        !SDL_GetWindowSize(s->window, &w, &h) || w <= 0 || h <= 0) {
        return;
    }
    const gw_layout *l = gw_controls(s->view);
    float x = (move ? e->motion.x : e->button.x) * l->width / (float)w;
    float y = (move ? e->motion.y : e->button.y) * l->height / (float)h;
    pointer(s, x, y, e->type == SDL_EVENT_MOUSE_BUTTON_DOWN, e->type == SDL_EVENT_MOUSE_BUTTON_UP, (drag){.mouse = id});
}

static void finger(mzt_now_studio *s, const SDL_TouchFingerEvent *e) {
    if (e->touchID == SDL_MOUSE_TOUCHID) {
        return;
    }
    if (e->type == SDL_EVENT_FINGER_CANCELED) {
        if (s->held.touch == e->touchID && s->held.finger == e->fingerID) {
            cancel_gesture(s);
        }
        return;
    }
    const gw_layout *l = gw_controls(s->view);
    drag id = {.touch = e->touchID, .finger = e->fingerID};
    pointer(s, e->x * l->width, e->y * l->height, e->type == SDL_EVENT_FINGER_DOWN, e->type == SDL_EVENT_FINGER_UP, id);
}

bool mzt_now_studio_event(mzt_now_studio *s, const SDL_Event *e) {
    if (!s || !e) {
        return false;
    }
    mzt_now_studio_sync(s);
    if ((e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP) && e->key.key == SDLK_F12 &&
        !(e->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT | SDL_KMOD_SHIFT))) {
        if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {
            if (s->editor) {
                mzt_now_studio_cancel(s);
            } else {
                open_studio(s);
            }
        }
        return true;
    }
    if (!s->editor) {
        return false;
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        keyboard(s, &e->key);
        return true;
    case SDL_EVENT_KEY_UP:
        if (s->held.kind == NUDGE && e->key.key == s->held.key) {
            commit(s);
            s->held = (drag){0};
        }
        return true;
    case SDL_EVENT_TEXT_INPUT:
        type_text(s, e->text.text);
        return true;
    case SDL_EVENT_TEXT_EDITING:
        return true;
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        mouse(s, e);
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (s->held.kind == IDLE && !s->input.open && isfinite(e->wheel.y)) {
            float delta = e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? e->wheel.y : -e->wheel.y;
            scroll_list(s, placement(s), s->scroll + delta * row_height);
        }
        return true;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
        finger(s, &e->tfinger);
        return true;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        s->hot = SDLK_UNKNOWN;
        s->hover = -1;
        break;
    case SDL_EVENT_MOUSE_REMOVED:
        if (s->held.kind == IDLE || s->held.touch || e->mdevice.which != s->held.mouse) {
            break;
        }
        cancel_gesture(s);
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        cancel_gesture(s);
        break;
    }
    return false;
}

typedef struct canvas {
    panel p;
    const umber_studio_canvas_ops *ops;
    float top, bottom;
} canvas;

static const uint32_t ink = MZT_RGBA(250, 246, 240, 255);
static const uint32_t muted = MZT_RGBA(191, 188, 185, 255);
static const uint32_t accent = MZT_RGBA(255, 187, 116, 255);
static const uint32_t mint = MZT_RGBA(143, 226, 198, 255);
static const uint32_t alert = MZT_RGBA(255, 149, 135, 255);
static const uint32_t base = MZT_RGBA(28, 27, 30, 254);
static const uint32_t layer = MZT_RGBA(53, 51, 54, 255);
static const uint32_t warm = MZT_RGBA(69, 52, 42, 255);
static const uint32_t hover_color = MZT_RGBA(72, 68, 68, 255);

static void fill(canvas c, float x, float y, float w, float h, float radius, uint32_t color) {
    float d = c.p.scale;
    c.ops->fill(c.ops->user, c.p.x + x * d, c.p.y + y * d, w * d, h * d, radius * d, color);
}

static void clip(canvas c, float x, float width) {
    if (!c.ops->clip) {
        return;
    }
    float d = c.p.scale;
    const int32_t rect[] = {
        (int32_t)roundf(c.p.x + x * d),
        (int32_t)roundf(c.p.y + c.top * d),
        (int32_t)roundf(width * d),
        (int32_t)roundf((c.bottom - c.top) * d),
    };
    c.ops->clip(c.ops->user, rect);
}

static void label(canvas c, float x, float y, float w, float h, float size, int weight, uint32_t color,
                  const char *text, bool mono) {
    float d = c.p.scale;
    clip(c, x, w);
    (mono && c.ops->text_mono ? c.ops->text_mono : c.ops->text_ui)(
        c.ops->user, c.p.x + x * d, c.p.y + y * d, h * d, size * d, weight, color, text, (uint32_t)strlen(text));
    clip(c, 0, panel_width);
}

static void humanize(char name[USP_NAME], const char *key) {
    SDL_strlcpy(name, key, USP_NAME);
    name[0] = (char)SDL_toupper(name[0]);
    for (size_t i = 0; name[i]; ++i) {
        if (name[i] == '_') {
            name[i] = ' ';
        }
    }
}

static void draw_buttons(canvas c, const mzt_now_studio *s) {
    bool valid = s->input.valid && !gw_fault(s->view);
    const button *buttons = s->input.open ? editing : actions;
    size_t count = s->input.open ? SDL_arraysize(editing) : SDL_arraysize(actions);
    for (size_t i = 0; i < count; ++i) {
        button b = buttons[i];
        bool frozen = b.key == SDLK_F && !s->split && gw_frozen(s->view);
        bool split = b.key == SDLK_BACKSLASH && s->split;
        bool before = b.key == SDLK_B && s->before;
        bool lit = split || frozen || before || (b.key == SDLK_S && s->tiles) ||
                   (b.key == SDLK_A && !s->tiles && s->site < 0) || (b.key == SDLK_RETURN && valid);
        bool disabled = (s->before && (b.key == SDLK_Z || b.key == SDLK_Y || b.key == SDLK_R)) ||
                        (b.key == SDLK_RETURN && !valid) || (s->split && b.key == SDLK_F);
        bool hover = !disabled && b.key == s->hot;
        bool down = hover && s->held.kind == BUTTON && s->held.key == b.key;
        const char *name = split ? "Single" : frozen ? "Resume" : before ? "After" : b.name;
        uint32_t bg = down ? ink : lit ? accent : hover ? hover_color : layer;
        uint32_t color = down || lit ? base : disabled ? MZT_RGBA(145, 140, 141, 255) : ink;
        float y = button_y(c.p, b);
        fill(c, b.x, y, b.width, button_height, 9, bg);
        float text_width = mzt_now_canvas_measure(c.ops, name, 12.5f * c.p.scale, 600) / c.p.scale;
        float offset = fmaxf(2, (b.width - text_width) / 2);
        label(c, b.x + offset, y, b.width - offset, button_height, 12.5f, 600, color, name, false);
    }
}

static void draw_header(canvas c, const mzt_now_studio *s) {
    const usp_program *p = usp_editor_program(visible(s));
    bool reduced = gw_reduced(s->view);
    bool live = !reduced && SDL_GetTicks() < s->signal_until;
    uint32_t status = live ? mint : muted;
    fill(c, 19, 25, 3, 10, 2, accent);
    fill(c, 25, 21, 3, 18, 2, accent);
    fill(c, 31, 24, 3, 12, 2, accent);
    label(c, 42, 13, 67, 34, 12, 700, accent, "STUDIO", false);
    fill(c, 104, 27, 6, 6, 3, status);
    label(c, 115, 13, 40, 34, 11.5f, 500, status, reduced ? "Still" : live ? "Live" : "Idle", false);

    const char *title = s->tiles ? "Sites" : s->target.id ? s->target.label : p->manifest.title;
    char name[USP_NAME];
    if (s->site >= 0 && !s->target.id) {
        humanize(name, p->sites[s->site].name);
        title = name;
    }
    const char *hint = "Pick a surface or click a value to edit";
    if (s->tiles) {
        hint = p->manifest.title;
    } else if (s->site >= 0) {
        handles t = controls(s, c.p.scale);
        hint = p->manifest.title;
        bool move = t.x >= 0 && t.y >= 0;
        if (s->target.id && t.scale >= 0) {
            if (move) {
                hint = t.turn >= 0 ? "Drag to move   /   Square resizes   /   Ring rotates"
                                   : "Drag to move   /   Square resizes";
            } else {
                hint = t.turn >= 0 ? "Square resizes   /   Ring rotates" : "Drag the square to resize";
            }
        } else if (s->target.id && move) {
            hint = t.turn >= 0 ? "Drag to move   /   Ring rotates" : "Drag to move";
        }
    }
    if (s->split) {
        hint = "Edit the live scene here. Shift+B to return.";
    } else if (s->before) {
        hint = "Viewing the opening design. Press B to resume.";
    }
    label(c, 18, 50, 192, 37, strlen(title) > 15 ? 16 : 21, 650, ink, title, false);
    label(c, 19, 90, 325, 23, 12, 450, s->before ? accent : muted, hint, false);
}

static float fraction(const usp_param *p) {
    return p->minimum == p->maximum ? 0 : (float)((p->value - p->minimum) / (p->maximum - p->minimum));
}

static void draw_choices(canvas c, const usp_program *p, int index, float y, bool selected) {
    const usp_param *v = &p->params[index];
    int count = choices(p, index);
    char name[USP_NAME];
    humanize(name, v->name);
    label(c, pad, y, track_length, 22, 13, 550, selected ? accent : ink, name, false);
    float step = track_length / (float)count;
    for (int i = 0; i < count; ++i) {
        const char *text = gw_choice(p, index, i);
        float x = pad + (float)i * step;
        bool on = v->value == i;
        fill(c, x + 1, y + 22, step - 2, 29, 7, on ? accent : layer);
        float width = mzt_now_canvas_measure(c.ops, text, 12 * c.p.scale, 550) / c.p.scale;
        float offset = fmaxf(2, (step - width) / 2);
        label(c, x + offset, y + 22, step - offset, 29, 12, 550, on ? base : ink, text, false);
    }
}

static void draw_slider(canvas c, const usp_param *v, float y, bool selected, double live) {
    char name[USP_NAME], value[48];
    humanize(name, v->name);
    snprintf(value, sizeof value, "%.6g", v->value);
    uint32_t color = selected ? accent : ink;
    label(c, pad, y + 2, selected ? 116 : 220, 26, 13.5f, 550, color, name, false);
    if (selected) {
        char bounds[48];
        if (live != v->value) {
            snprintf(bounds, sizeof bounds, "Live  %.5g", live);
        } else {
            snprintf(bounds, sizeof bounds, "%.4g to %.4g", v->minimum, v->maximum);
        }
        label(c, 146, y + 2, 101, 26, 11.5f, 450, muted, bounds, false);
    }
    fill(c, panel_width - 112, y + 4, 92, 24, 7, selected ? MZT_RGBA(45, 34, 29, 255) : layer);
    label(c, panel_width - 102, y + 4, 80, 24, 12.5f, 550, color, value, true);
    float width = fraction(v) * track_length;
    float x = pad + width, track = y + knob_y;
    fill(c, pad, track - 2, track_length, 4, 2, MZT_RGBA(84, 81, 82, 255));
    if (width > 0) {
        fill(c, pad, track - 2, width, 4, 2, selected ? accent : MZT_RGBA(211, 171, 137, 255));
    }
    if (v->minimum < 0 && v->maximum > 0) {
        float zero = (float)(-v->minimum / (v->maximum - v->minimum));
        fill(c, pad + zero * track_length - 1, track - 4, 2, 8, 1, muted);
    }
    fill(c, x - 8, track - 8, 16, 16, 8, base);
    fill(c, x - 6, track - 6, 12, 12, 6, color);
}

static unsigned channel(double v) {
    return (unsigned)round(255. * SDL_clamp(v, 0., 1.));
}

static void draw_value(canvas c, usp_expr_value value, float y) {
    char result[48] = {0};
    if (value.type == USP_EXPR_RGB) {
        unsigned r = channel(value.rgb.r), g = channel(value.rgb.g), b = channel(value.rgb.b);
        fill(c, panel_width - 118, y + 5, 16, 16, 4, MZT_RGBA(r, g, b, 255));
        snprintf(result, sizeof result, "#%02x%02x%02x", r, g, b);
    } else if (value.type == USP_EXPR_BOOL) {
        SDL_strlcpy(result, value.boolean ? "true" : "false", sizeof result);
    } else {
        snprintf(result, sizeof result, "%.5g", value.scalar);
    }
    label(c, panel_width - 96, y, 82, 26, 12.5f, 500, mint, result, true);
}

static void draw_output(canvas c, const mzt_now_studio *s, int index, float y) {
    const usp_values *values = gw_evaluated(s->view);
    const usp_program *p = gw_active(s->view);
    if (values && p && index < p->binding_count) {
        draw_value(c, values->outputs[index], y);
    }
}

static void draw_binding(canvas c, const mzt_now_studio *s, int index, float y) {
    const usp_editor *doc = visible(s);
    const usp_binding *b = &usp_editor_program(doc)->bindings[index];
    usp_span span = usp_editor_map(doc)->bindings[index];
    char code[64] = {0};
    memcpy(code, usp_editor_source(doc, NULL) + span.offset, SDL_min(sizeof code - 1, span.length));
    label(c, pad, y + 1, 22, 26, 13, 600, mint, "fx", true);
    label(c, pad + 25, y + 1, 187, 26, 13.5f, 550, ink, b->name, false);
    draw_output(c, s, index, y + 1);
    label(c, pad, y + 26, track_length, 22, 12, 450, muted, code, true);
}

static void draw_tile(canvas c, const usp_program *p, int site, float y, bool selected, bool hovered) {
    float x = site % 2 ? panel_width / 2 + 2 : 14;
    char name[USP_NAME];
    humanize(name, p->sites[site].name);
    fill(c, x, y + 3, 162, tile_height - 6, 10, selected ? warm : hovered ? hover_color : layer);
    label(c, x + 12, y + 7, 137, 23, 14, 600, selected ? accent : ink, name, false);
    label(c, x + 12, y + 30, 137, 19, 11, 450, muted, p->sites[site].kind, true);
    int count = 0;
    for (int i = 0; i < p->param_count; ++i) {
        count += p->params[i].site == site;
    }
    float step = 140.f / (float)SDL_max(1, count);
    float start = x + 12;
    for (int i = 0; i < p->param_count; ++i) {
        const usp_param *v = &p->params[i];
        if (v->site == site) {
            float w = fmaxf(1, step - 3);
            fill(c, start, y + 54, w, 3, 1, hover_color);
            fill(c, start, y + 54, w * fraction(v), 3, 1, selected ? accent : muted);
            start += step;
        }
    }
}

static void draw_body(canvas c, const mzt_now_studio *s) {
    c.top = header_height;
    c.bottom = header_height + c.p.body;
    clip(c, 0, panel_width);
    const usp_program *p = usp_editor_program(visible(s));
    for (int i = 0; i < s->count; ++i) {
        row r = s->rows[i];
        float y = header_height + r.top - s->scroll;
        if (y + r.height <= c.top || y >= c.bottom) {
            continue;
        }
        bool selected = i == s->focus, hover = i == s->hover;
        if (r.kind == TILE_LINK) {
            draw_tile(c, p, r.site, y, selected, hover);
            continue;
        }
        if (selected || hover) {
            fill(c, 11, y + 1, panel_width - 24, r.height - 2, 10, selected ? warm : layer);
        }
        if (r.kind == SECTION) {
            char name[USP_NAME];
            humanize(name, p->sites[r.site].name);
            label(c, 20, y, 170, group_height, 15, 650, accent, name, false);
            label(c, 195, y, 130, group_height, 11.5f, 450, muted, p->sites[r.site].kind, true);
            label(c, panel_width - 34, y, 16, group_height, 14, 600, muted, ">", false);
        } else if (r.kind == PARAMETER && choices(p, r.index)) {
            draw_choices(c, p, r.index, y, selected);
        } else if (r.kind == PARAMETER) {
            const usp_values *values = gw_evaluated(s->view);
            const usp_param *v = &p->params[r.index];
            draw_slider(c, v, y, selected, values ? values->inputs[p->signal_count + r.index].scalar : v->value);
        } else {
            draw_binding(c, s, r.index, y);
        }
    }
    if (!s->count) {
        label(c, pad, header_height + 42, track_length, 36, 14, 500, muted, "No controls here. Select another site.",
              false);
    }
    if (s->extent > c.p.body) {
        float height = fmaxf(20, c.p.body * c.p.body / s->extent);
        float y = header_height + (c.p.body - height) * s->scroll / (s->extent - c.p.body);
        fill(c, panel_width - 8, header_height, 3, c.p.body, 2, layer);
        fill(c, panel_width - 8, y, 3, height, 2, muted);
    }
}

static void draw_field(canvas c, const mzt_now_studio *s) {
    const field *f = &s->input;
    const usp_program *p = usp_editor_program(s->editor);
    row r = s->rows[s->focus];
    bool binding = r.kind == EXPRESSION;
    const usp_param *param = binding ? NULL : &p->params[r.index];
    const char *key = binding ? p->bindings[r.index].name : param->name;
    char info[128];
    snprintf(info, sizeof info, "%s.%s", p->sites[r.site].name, key);
    label(c, pad, header_height, track_length, 35, 16, 600, ink, info, true);
    if (binding) {
        snprintf(info, sizeof info, "Expression    /    Line %u", f->span.line);
    } else {
        snprintf(info, sizeof info, "Number    /    Line %u    /    %.6g to %.6g", f->span.line, param->minimum,
                 param->maximum);
    }
    label(c, pad, header_height + 34, track_length, 22, 12.5f, 500, muted, info, false);
    bool valid = f->valid && !gw_fault(s->view);
    uint32_t color = valid ? accent : alert;
    fill(c, 16, header_height + 67, panel_width - 32, 48, 9, color);
    fill(c, 17, header_height + 68, panel_width - 34, 46, 8, f->replace ? warm : base);
    size_t start = f->cursor > 32 ? f->cursor - 32 : 0;
    char text[48] = {0};
    size_t n = f->cursor - start;
    memcpy(text, f->value + start, n);
    if (!f->replace) {
        text[n++] = '|';
    }
    memcpy(text + n, f->value + f->cursor, SDL_min(sizeof text - n - 1, f->length - f->cursor));
    label(c, pad, header_height + 67, track_length, 48, 14, 500, f->replace ? accent : ink, text, true);
    if (valid && binding) {
        label(c, pad, header_height + 123, 164, 26, 13, 500, muted, "Evaluated value", false);
        draw_output(c, s, r.index, header_height + 123);
    } else if (valid) {
        snprintf(info, sizeof info, "Value    %.12g", param->value);
        label(c, pad, header_height + 123, track_length, 26, 13, 500, mint, info, true);
    }
    if (binding && valid && c.p.body > 215) {
        const usp_values *values = gw_evaluated(s->view);
        const usp_expr *expr = &p->bindings[r.index].expr;
        snprintf(info, sizeof info, "INPUTS  /  %u", (unsigned)expr->dep_count);
        label(c, pad, header_height + 160, track_length, 26, 12, 600, muted, info, false);
        for (int i = 0; i < expr->dep_count && 210 + (float)i * 22 < c.p.body; ++i) {
            int input = expr->deps[i];
            if (input < p->signal_count) {
                snprintf(info, sizeof info, "signal   %s", p->signal_specs[input].name);
            } else {
                const usp_param *v = &p->params[input - p->signal_count];
                snprintf(info, sizeof info, "number   %s.%s", p->sites[v->site].name, v->name);
            }
            float y = header_height + 185 + (float)i * 22;
            label(c, pad, y, 215, 26, 12, 500, ink, info, true);
            if (values) {
                draw_value(c, values->inputs[input], y);
            }
        }
    }
}

static void draw_scrub(canvas c, const mzt_now_studio *s) {
    float y = header_height + c.p.body;
    float width = panel_width - pad - scrub_start;
    double now = gw_time(s->view);
    double lo = fmax(0., s->frozen_at - 10.), hi = fmin(1e9, s->frozen_at + 10.);
    float t = (float)SDL_clamp((now - lo) / (hi - lo), 0., 1.);
    char time[48];
    snprintf(time, sizeof time, "%.2f s", now);
    fill(c, 16, y + 1, panel_width - 32, 1, 0, layer);
    label(c, 19, y + 1, 150, 22, 11, 550, muted, "Scene time    [   ]", false);
    label(c, 19, y + 21, 150, 20, 12, 500, mint, time, true);
    float cy = y + scrub_height / 2;
    fill(c, scrub_start, cy - 2, width, 4, 2, hover_color);
    fill(c, scrub_start, cy - 2, width * t, 4, 2, mint);
    fill(c, scrub_start + width * t - 6, cy - 6, 12, 12, 6, mint);
}

static void draw_footer(canvas c, const mzt_now_studio *s) {
    float y = c.p.height - 61;
    const usp_editor *doc = visible(s);
    const usp_program *p = usp_editor_program(doc);
    const usp_map *map = usp_editor_map(doc);
    const char *status = s->before ? "Before" : mzt_now_library_status(s->library);
    char info[128] = {0};
    const char *help = "Tab  Select      Arrows  Adjust      Enter  Edit";
    if (s->input.open) {
        help = "Enter  Apply      Ctrl+A  Select all      Esc  Cancel";
        SDL_strlcpy(info, s->input.replace ? "Type to replace" : "Arrows  Move cursor", sizeof info);
    } else if (s->tiles) {
        help = "Arrows  Select      Enter  Open      A  All controls";
        snprintf(info, sizeof info, "%u sites", (unsigned)p->site_count);
    } else if (s->focus >= 0 && s->focus < s->count) {
        row r = s->rows[s->focus];
        bool number = r.kind == PARAMETER;
        if ((number && r.index >= 0 && (size_t)r.index < p->param_count) ||
            (!number && r.kind == EXPRESSION && r.index >= 0 && (size_t)r.index < p->binding_count)) {
            const char *key = number ? p->params[r.index].name : p->bindings[r.index].name;
            usp_span span = number ? map->params[r.index] : map->bindings[r.index];
            snprintf(info, sizeof info, "L%u  %s.%s", span.line, p->sites[r.site].name, key);
            if (!number) {
                help = "Enter  Edit expression      S  Sites      D  Dock";
            }
        }
    }
    if (s->before) {
        help = "B  Resume editing      D  Dock      Esc  Close";
    }
    const usp_error *fault = gw_fault(s->view);
    const char *message = s->message[0] || !fault ? s->message : fault->message;
    if (message[0]) {
        char line[sizeof s->message];
        SDL_strlcpy(line, message, sizeof line);
        while (mzt_now_canvas_measure(c.ops, line, 12 * c.p.scale, 500) > (panel_width - 36) * c.p.scale) {
            char *space = strrchr(line, ' ');
            if (!space) {
                break;
            }
            *space = 0;
        }
        label(c, 18, y, panel_width - 36, 24, 12, 500, alert, line, false);
        size_t first = strlen(line);
        if (message[first]) {
            label(c, 18, y + 24, panel_width - 36, 24, 12, 500, alert, message + first + 1, false);
            return;
        }
    } else {
        label(c, 18, y, 186, 24, 12, 500, muted, info, true);
        label(c, 210, y, 138, 24, 12, 500, usp_editor_dirty(s->editor) ? alert : mint, status, false);
    }
    label(c, 18, y + 24, panel_width - 36, 24, 12, 450, muted, help, false);
}

static void draw_transform(canvas c, const mzt_now_studio *s) {
    const drag *h = &s->held;
    if ((h->kind != MOVE && h->kind != TURN && h->kind != RESIZE) || !usp_editor_pending(s->editor)) {
        return;
    }
    const usp_program *p = usp_editor_program(s->editor);
    const usp_param *v = &p->params[h->first];
    char text[80];
    if (h->kind == MOVE) {
        snprintf(text, sizeof text, "X  %.5g   Y  %.5g", v->value, p->params[h->second].value);
    } else if (h->kind == RESIZE) {
        snprintf(text, sizeof text, "%s  %.5g", !strcmp(v->name, "size") ? "Size" : "Scale", v->value);
    } else {
        snprintf(text, sizeof text, "Turn  %.5g deg", v->value);
    }
    const gw_layout *l = gw_controls(s->view);
    float d = c.p.scale, w = (24 + (float)strlen(text) * 8) * d;
    float x = SDL_clamp(h->pointer_x + 18 * d, 4 * d, l->width - w - 4 * d);
    float y = SDL_clamp(h->pointer_y - 48 * d, 4 * d, l->height - 36 * d);
    c.ops->fill(c.ops->user, x, y, w, 32 * d, 9 * d, base);
    c.ops->border(c.ops->user, x, y, w, 32 * d, d, 9 * d, accent);
    (c.ops->text_mono ? c.ops->text_mono : c.ops->text_ui)(c.ops->user, x + 12 * d, y, 32 * d, 12 * d, 550, ink, text,
                                                           (uint32_t)strlen(text));
}

static void draw_edge(canvas c, float x, float y, float dx, float dy, float pitch) {
    float r = 1.5f * c.p.scale;
    int count = (int)SDL_clamp(ceilf(hypotf(dx, dy) / (pitch * c.p.scale)), 1.f, 160.f);
    for (int i = 0; i < count; ++i) {
        float t = (float)i / (float)count;
        c.ops->fill(c.ops->user, x + dx * t - r, y + dy * t - r, 2 * r, 2 * r, r, accent);
    }
}

static void draw_target(canvas c, const mzt_now_studio *s) {
    gw_box box = s->target.box;
    float d = c.p.scale;
    const umber_studio_canvas_ops *ops = c.ops;
    handles t = controls(s, d);
    if (fabsf(sinf(2 * t.angle)) < .001f) {
        ops->border(ops->user, box.x, box.y, box.w, box.h, 2 * d, 8 * d, accent);
    } else {
        float x = t.corner_x, y = t.corner_y;
        float dx = -box.w * cosf(t.angle), dy = -box.w * sinf(t.angle);
        for (int i = 0; i < 4; ++i) {
            draw_edge(c, x, y, dx, dy, 7);
            x += dx;
            y += dy;
            float old_x = dx;
            dx = -dy;
            dy = old_x;
        }
    }
    if (s->before) {
        return;
    }
    if (t.scale >= 0) {
        ops->fill(ops->user, t.corner_x - 10 * d, t.corner_y - 10 * d, 20 * d, 20 * d, 5 * d, base);
        ops->fill(ops->user, t.corner_x - 7 * d, t.corner_y - 7 * d, 14 * d, 14 * d, 3 * d, accent);
    }
    if (t.turn >= 0) {
        draw_edge(c, t.stem_x, t.stem_y, t.dial_x - t.stem_x, t.dial_y - t.stem_y, 1);
        ops->fill(ops->user, t.dial_x - 11 * d, t.dial_y - 11 * d, 22 * d, 22 * d, 11 * d, base);
        ops->border(ops->user, t.dial_x - 8 * d, t.dial_y - 8 * d, 16 * d, 16 * d, 2 * d, 8 * d, accent);
    }
}

static void draw_comparison(canvas c, const mzt_now_studio *s) {
    const gw_layout *l = gw_controls(s->view);
    float d = c.p.scale;
    gw_box area = {.w = l->width, .h = l->height};
    if (c.p.narrow) {
        area.y = s->left ? c.p.y + c.p.height * d : 0;
        area.h = s->left ? l->height - area.y : c.p.y;
    } else {
        area.x = s->left ? c.p.x + panel_width * d : 0;
        area.w = s->left ? l->width - area.x : c.p.x;
    }
    float caption = 32 * d;
    float scenes = ceilf(.5f * area.w * l->height / l->width);
    float strip = fminf(area.h, scenes + caption + 8 * d);
    area.y += (area.h - strip) / 2;
    area.h = strip;
    c.ops->fill(c.ops->user, area.x, area.y, area.w, caption, 0, base);
    for (int i = 0; i < 2; ++i) {
        const char *name = i ? "Live" : "Before";
        float mid = area.x + (i ? .75f : .25f) * area.w;
        float width = mzt_now_canvas_measure(c.ops, name, 13 * d, 600);
        c.ops->text_ui(c.ops->user, mid - width / 2, area.y, caption, 13 * d, 600, i ? mint : ink, name,
                       (uint32_t)strlen(name));
    }
    c.ops->fill(c.ops->user, area.x + area.w / 2, area.y, d, area.h, 0, layer);
    area.y += caption;
    area.h -= caption;
    gw_compare_area(s->view, area);
}

void mzt_now_studio_draw(mzt_now_studio *s, const umber_studio_canvas_ops *ops) {
    if (!mzt_now_studio_active(s) || !ops) {
        return;
    }
    sample_signals(s);
    panel p = placement(s);
    float d = p.scale;
    if (d <= 0) {
        return;
    }
    if (!s->input.open && s->scroll > s->extent - p.body) {
        scroll_to(s, p, s->scroll);
    }
    canvas c = {.p = p, .ops = ops, .bottom = p.height};
    if (s->split) {
        draw_comparison(c, s);
    } else if (s->target.id && gw_resolve(s->view, s->target.id, &s->target)) {
        draw_target(c, s);
        draw_transform(c, s);
    } else {
        s->target = (gw_target){0};
    }
    if (ops->shadow) {
        ops->shadow(ops->user, p.x, p.y + 6 * d, panel_width * d, p.height * d, 18 * d, 22 * d, MZT_RGBA(0, 0, 0, 164));
    }
    fill(c, 0, 0, panel_width, p.height, 18, base);
    ops->border(ops->user, p.x, p.y, panel_width * d, p.height * d, d, 18 * d, MZT_RGBA(255, 234, 212, 58));
    fill(c, 16, p.height - footer_height + 1, panel_width - 32, 1, 0, layer);
    if (s->input.open) {
        label(c, 20, 14, 310, 32, 12, 700, accent, "STUDIO   /   EDIT VALUE", false);
        label(c, 20, 47, 320, 38, 21, 650, ink, usp_editor_program(s->editor)->manifest.title, false);
        draw_field(c, s);
    } else {
        draw_header(c, s);
        draw_body(c, s);
    }
    clip(c, 0, panel_width);
    if (!s->input.open && !s->split && gw_frozen(s->view)) {
        draw_scrub(c, s);
    }
    draw_buttons(c, s);
    draw_footer(c, s);
    if (ops->clip) {
        ops->clip(ops->user, NULL);
    }
}
