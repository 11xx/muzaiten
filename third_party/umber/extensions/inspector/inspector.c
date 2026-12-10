/* umber inspector overlay extension: draws frame costs, boxes, heat and lenses. */
#include "inspector.h"

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    LABEL = 96,
    LINE_TEXT = 160,
    PANEL_LINES = 96,
    SPANS = 4,
    LEGEND_CELLS = 24,
    TEXT_PX = 11,
    TAB_PX = 9,
};

#define RGBA(r, g, b, a) ((uint32_t)(r) | (uint32_t)(g) << 8 | (uint32_t)(b) << 16 | (uint32_t)(a) << 24)
static const uint32_t INK = RGBA(14, 17, 22, 222);
static const uint32_t TAB_INK = RGBA(14, 17, 22, 255);
static const uint32_t PAPER = RGBA(244, 246, 249, 255);
static const uint32_t HAIRLINE = RGBA(232, 236, 242, 46);
static const uint32_t HALO = RGBA(0, 0, 0, 140);
static const uint32_t TEXT = RGBA(232, 236, 242, 255);
static const uint32_t QUIET = RGBA(139, 149, 165, 255);
static const uint32_t ELEMENT = RGBA(255, 79, 216, 255);
static const uint32_t GLASS = RGBA(63, 208, 224, 255);
static const uint32_t FELL = RGBA(255, 176, 32, 255);
static const uint32_t ALARM = RGBA(255, 90, 95, 255);

typedef struct mark {
    float box[4];
    char *text;
} mark;

typedef struct line {
    char text[SPANS][LINE_TEXT];
    uint32_t colour[SPANS];
    int spans;
    bool legend;
} line;

struct umber_inspector {
    umber *g;
    uint32_t family;
    float scale;
    uint32_t parts;
    umber_inspector_heat heat;
    size_t (*name)(void *data, uint32_t element, char *out, size_t capacity);
    void *name_data;
    mark *marks;
    uint32_t mark_count;
    bool measured;
    float size, advance, line;
    float tab_size, tab_advance, tab_line;
    bool drawn;
    uint64_t frame;
    uint32_t shown;
    umber_inspector_heat shown_heat;
    uint32_t row_count;
    umber_element_cost rows[UMBER_MAX_ELEMENTS];
    char labels[UMBER_MAX_ELEMENTS][LABEL];
    bool labelled[UMBER_MAX_ELEMENTS];
    int64_t gpu_own[UMBER_MAX_ELEMENTS];
    int64_t gpu_share[UMBER_MAX_ELEMENTS];
    double heat_ms[UMBER_MAX_ELEMENTS];
    double heat_max_ms;
    uint32_t lens_count;
    umber_lens_row lens_rows[UMBER_MAX_LENS_ROWS];
    float lens_rim_softness[UMBER_MAX_LENS_ROWS];
    bool has_finished;
    umber_record finished;
    line lines[PANEL_LINES];
    int line_count;
};

static const char *const OUTCOMES[] = {
    "glass", "no-backdrops", "too-many", "past-budget", "backdrop-after", "unnamed", "unseen", "disabled",
};

_Static_assert(sizeof OUTCOMES / sizeof *OUTCOMES == UMBER_LENS_DISABLED + 1, "OUTCOMES must cover umber_lens_outcome");

static const char *outcome_name(uint32_t o) {
    return o < sizeof OUTCOMES / sizeof *OUTCOMES ? OUTCOMES[o] : "unknown";
}

umber_inspector *umber_inspector_open(umber *g, uint32_t family, float scale) {
    umber_inspector *ins = calloc(1, sizeof *ins);
    if (ins == NULL) {
        return NULL;
    }
    ins->g = g;
    ins->parts = UMBER_INSPECT_ALL;
    ins->heat = UMBER_HEAT_CPU;
    umber_inspector_style(ins, family, scale);
    return ins;
}

static void forget_marks(umber_inspector *ins) {
    for (uint32_t m = 0; m < ins->mark_count; m++) {
        free(ins->marks[m].text);
    }
    free(ins->marks);
    ins->marks = NULL;
    ins->mark_count = 0;
}

void umber_inspector_close(umber_inspector *ins) {
    if (ins == NULL) {
        return;
    }
    forget_marks(ins);
    free(ins);
}

void umber_inspector_show(umber_inspector *ins, uint32_t parts, umber_inspector_heat heat) {
    ins->parts = parts & UMBER_INSPECT_ALL;
    ins->heat = heat == UMBER_HEAT_GPU ? UMBER_HEAT_GPU : UMBER_HEAT_CPU;
}

uint32_t umber_inspector_parts(const umber_inspector *ins) {
    return ins->parts;
}

void umber_inspector_style(umber_inspector *ins, uint32_t family, float scale) {
    ins->family = family;
    ins->scale = scale > 0 ? scale : 1.0f;
    ins->measured = false;
}

void umber_inspector_names(umber_inspector *ins,
                           size_t (*name)(void *data, uint32_t element, char *out, size_t capacity), void *data) {
    ins->name = name;
    ins->name_data = data;
}

int umber_inspector_marks(umber_inspector *ins, const umber_inspector_mark *marks, uint32_t count) {
    forget_marks(ins);
    if (count == 0) {
        return 1;
    }
    ins->marks = calloc(count, sizeof *ins->marks);
    if (ins->marks == NULL) {
        return 0;
    }
    for (uint32_t m = 0; m < count; m++) {
        memcpy(ins->marks[m].box, marks[m].box, sizeof marks[m].box);
        const char *t = marks[m].text != NULL ? marks[m].text : "";
        size_t len = strlen(t) + 1;
        ins->marks[m].text = malloc(len);
        if (ins->marks[m].text == NULL) {
            ins->mark_count = m;
            forget_marks(ins);
            return 0;
        }
        memcpy(ins->marks[m].text, t, len);
        ins->mark_count = m + 1;
    }
    return 1;
}

typedef struct pen {
    umber_inspector *ins;
    umber_overlay_sink *sink;
    float unit;
    float pad;
} pen;

static float snap(float v) {
    return floorf(v + 0.5f);
}

static umber_command *shape(pen *p, uint16_t kind, float x, float y, float w, float h, uint32_t colour) {
    umber_command *c = umber_overlay_command(p->sink);
    if (c == NULL) {
        return NULL;
    }
    c->kind = kind;
    c->x = snap(x);
    c->y = snap(y);
    c->w = snap(x + w) - snap(x);
    c->h = snap(y + h) - snap(y);
    c->colour = colour;
    return c;
}

static void fill(pen *p, float x, float y, float w, float h, uint32_t colour, float radius) {
    umber_command *c = shape(p, UMBER_FILL, x, y, w, h, colour);
    if (c != NULL) {
        c->radii[0] = radius;
        c->radii[1] = radius;
        c->radii[2] = radius;
        c->radii[3] = radius;
    }
}

static void stroke(pen *p, float x, float y, float w, float h, float wide, uint32_t colour) {
    float u = p->unit;
    float band = wide * u;
    umber_command *c = shape(p, UMBER_BORDER, x - u, y - u, w + 2 * u, h + 2 * u, HALO);
    if (c != NULL) {
        c->p[0] = band + 2 * u;
    }
    c = shape(p, UMBER_BORDER, x, y, w, h, colour);
    if (c != NULL) {
        c->p[0] = band;
    }
}

static float text_width(const pen *p, const char *s) {
    return (float)strlen(s) * p->ins->advance;
}

static uint32_t ramp(double t, uint8_t alpha);

static void text_at(pen *p, float x, float y, const char *s, uint32_t colour, float size, float advance, float line_h) {
    uint32_t length = (uint32_t)strlen(s);
    if (length == 0) {
        return;
    }
    const char *kept = umber_overlay_text(p->sink, s, length);
    umber_command *c = kept != NULL ? shape(p, UMBER_TEXT, x, y, (float)length * advance + 2, line_h, colour) : NULL;
    if (c == NULL) {
        return;
    }
    c->text = kept;
    c->length = length;
    c->ref = p->ins->family;
    c->p[0] = size;
    c->p[1] = 400;
}

static void text(pen *p, float x, float y, const char *s, uint32_t colour) {
    text_at(p, x, y, s, colour, p->ins->size, p->ins->advance, p->ins->line);
}

static uint32_t heat_tint(double t) {
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return ramp(t, (uint8_t)lround(210 * t * t * t));
}

static uint32_t ramp(double t, uint8_t alpha) {
    static const uint8_t stops[4][3] = {{127, 29, 29}, {220, 38, 38}, {249, 115, 22}, {253, 224, 71}};
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    double at = t * 3;
    int i = at >= 3 ? 2 : (int)at;
    double f = at - i;
    uint8_t c[3];
    for (int k = 0; k < 3; k++) {
        c[k] = (uint8_t)lround(stops[i][k] + (stops[i + 1][k] - stops[i][k]) * f);
    }
    return RGBA(c[0], c[1], c[2], alpha);
}

static void pill(pen *p, float x, float y, const char *s, uint32_t colour) {
    float h = p->ins->line + p->unit * 2;
    float w = text_width(p, s) + p->pad * 2;
    fill(p, x, y, w, h, INK, 2 * p->unit);
    text(p, x + p->pad, y + p->unit, s, colour);
}

static line *add_line(umber_inspector *ins) {
    if (ins->line_count == PANEL_LINES) {
        return NULL;
    }
    line *l = &ins->lines[ins->line_count++];
    memset(l, 0, sizeof *l);
    return l;
}

#if defined(__GNUC__) || defined(__clang__)
static void span(line *l, uint32_t colour, const char *format, ...) __attribute__((format(printf, 3, 4)));
#endif

static void span(line *l, uint32_t colour, const char *format, ...) {
    if (l == NULL || l->spans == SPANS) {
        return;
    }
    va_list a;
    va_start(a, format);
    vsnprintf(l->text[l->spans], LINE_TEXT, format, a);
    va_end(a);
    l->colour[l->spans++] = colour;
}

static double ms(uint64_t ns) {
    return (double)ns / 1e6;
}

static void panel(pen *p, int from, float x1, float y) {
    umber_inspector *ins = p->ins;
    if (from >= ins->line_count) {
        return;
    }
    float step = ins->line + snap(2 * ins->scale);
    float widest = 0;
    for (int i = from; i < ins->line_count; i++) {
        const line *l = &ins->lines[i];
        float w = 0;
        if (l->legend) {
            w = text_width(p, "heat cpu ") + (float)LEGEND_CELLS * ins->advance + text_width(p, " up to 00.000 ms");
        }
        for (int s = 0; s < l->spans; s++) {
            w += text_width(p, l->text[s]);
        }
        if (w > widest) {
            widest = w;
        }
    }
    float w = snap(widest + 2 * p->pad);
    float h = snap((float)(ins->line_count - from) * step + 2 * p->pad - snap(2 * ins->scale));
    float x = x1 - w;
    fill(p, x, y, w, h, INK, 3 * p->unit);
    umber_command *edge = shape(p, UMBER_BORDER, x, y, w, h, HAIRLINE);
    if (edge != NULL) {
        edge->p[0] = p->unit;
        edge->radii[0] = 3 * p->unit;
        edge->radii[1] = 3 * p->unit;
        edge->radii[2] = 3 * p->unit;
        edge->radii[3] = 3 * p->unit;
    }
    float ty = y + p->pad;
    for (int i = from; i < ins->line_count; i++, ty += step) {
        const line *l = &ins->lines[i];
        float tx = x + p->pad;
        if (l->legend) {
            char head[32];
            snprintf(head, sizeof head, "heat %s ", ins->shown_heat == UMBER_HEAT_GPU ? "gpu" : "cpu");
            text(p, tx, ty, head, QUIET);
            tx += text_width(p, head);
            float cell = ins->advance;
            float bar = snap(ins->line * 0.7f);
            float by = ty + snap((ins->line - bar) / 2);
            fill(p, tx, by, (float)LEGEND_CELLS * cell, bar, PAPER, 0);
            for (int k = 0; k < LEGEND_CELLS; k++) {
                fill(p, tx + (float)k * cell, by, cell, bar, heat_tint((k + 0.5) / (double)LEGEND_CELLS), 0);
            }
            tx += (float)LEGEND_CELLS * cell;
            char range[48];
            snprintf(range, sizeof range, " up to %.3f ms", ins->heat_max_ms);
            text(p, tx, ty, range, TEXT);
            continue;
        }
        for (int s = 0; s < l->spans; s++) {
            text(p, tx, ty, l->text[s], l->colour[s]);
            tx += text_width(p, l->text[s]);
        }
    }
}

static void totals(umber_inspector *ins) {
    const umber_record *f = &ins->finished;
    line *l = add_line(ins);
    span(l, ELEMENT, "umber ");
    span(l, TEXT, "frame %llu", (unsigned long long)ins->frame);
    if (!ins->has_finished) {
        span(l, QUIET, "  no frame finished yet");
        return;
    }
    span(l, QUIET, "  costs of frame %llu", (unsigned long long)f->frame);
    uint64_t cpu = 0;
    for (int s = 0; s < UMBER_SPAN_WAIT; s++) {
        cpu += f->cpu_ns[s];
    }
    l = add_line(ins);
    span(l, QUIET, "cpu  ");
    span(l, TEXT, "%.3f ms", ms(cpu));
    span(l, QUIET, "  in %.3f  batch %.3f  up %.3f", ms(f->cpu_ns[UMBER_SPAN_INTAKE]), ms(f->cpu_ns[UMBER_SPAN_BATCH]),
         ms(f->cpu_ns[UMBER_SPAN_UPLOAD]));
    l = add_line(ins);
    span(l, QUIET, "     rec %.3f  submit %.3f  present %.3f", ms(f->cpu_ns[UMBER_SPAN_RECORD]),
         ms(f->cpu_ns[UMBER_SPAN_SUBMIT]), ms(f->cpu_ns[UMBER_SPAN_PRESENT]));
    l = add_line(ins);
    span(l, QUIET, "gpu  ");
    span(l, TEXT, "%.3f ms", ms(f->gpu_ns));
    for (uint32_t k = 0; k < f->pass_count;) {
        if (l == NULL) {
            break;
        }
        char run[LINE_TEXT];
        int n = snprintf(run, sizeof run, "  %s", f->passes[k].name);
        uint32_t j = k;
        for (; j < f->pass_count && strcmp(f->passes[j].name, f->passes[k].name) == 0; j++) {
            if (n < (int)sizeof run) {
                n += snprintf(run + n, sizeof run - (size_t)n, " %.3f", ms(f->passes[j].gpu_ns));
            }
        }
        if (l->spans == SPANS) {
            l = add_line(ins);
            span(l, QUIET, "    ");
        }
        span(l, QUIET, "%s", run);
        k = j;
    }
    l = add_line(ins);
    span(l, QUIET, "draw ");
    span(l, TEXT, "%u cmd  %u inst  %u draws  %u breaks", f->commands, f->instances, f->draws, f->pass_breaks);
    l = add_line(ins);
    span(l, QUIET, "lens ");
    span(l, GLASS, "%u glass  ", f->lenses);
    span(l, f->lens_fallbacks > 0 ? FELL : TEXT, "%u fell back", f->lens_fallbacks);
    l = add_line(ins);
    span(l, QUIET, "up   ");
    span(l, TEXT, "%.1f KB", (double)f->bytes_uploaded / 1e3);
    span(l, QUIET, "  glyphs %u  atlas miss %u evict %u", f->glyphs_drawn, f->atlas_misses, f->atlas_evictions);
    l = add_line(ins);
    span(l, QUIET, "mem  ");
    span(l, TEXT, "%.1f MB", (double)f->memory_allocated / 1e6);
    span(l, QUIET, "  overlay %.3f ms  %u cmd", ms(f->overlay_ns), f->overlay_commands);
}

static void events(umber_inspector *ins) {
    line *l = add_line(ins);
    span(l, ELEMENT, "events");
    if (ins->has_finished) {
        const umber_record *f = &ins->finished;
        bool any = f->recovered_devices + f->recovered_memory + f->recovered_surfaces + f->recovered_cpu > 0;
        l = add_line(ins);
        span(l, QUIET, "recovered ");
        span(l, any ? ALARM : TEXT, "device %u  memory %u  surface %u  cpu %u", f->recovered_devices,
             f->recovered_memory, f->recovered_surfaces, f->recovered_cpu);
    }
    int said = 0;
    for (uint32_t k = 0; k < ins->lens_count; k++) {
        const umber_lens_row *w = &ins->lens_rows[k];
        if (w->outcome == UMBER_LENS_GLASS) {
            continue;
        }
        l = add_line(ins);
        span(l, QUIET, "lens #%u  ", w->element);
        span(l, FELL, "fell back: %s", outcome_name(w->outcome));
        said++;
    }
    for (uint32_t m = 0; m < ins->mark_count; m++) {
        uint32_t first = 0;
        uint32_t same = 0;
        while (strcmp(ins->marks[first].text, ins->marks[m].text) != 0) {
            first++;
        }
        if (first != m) {
            continue;
        }
        for (uint32_t k = m; k < ins->mark_count; k++) {
            same += strcmp(ins->marks[k].text, ins->marks[m].text) == 0;
        }
        l = add_line(ins);
        if (same > 1) {
            span(l, QUIET, "mark x%-3u ", same);
        } else {
            span(l, QUIET, "mark ");
        }
        span(l, FELL, "%.120s", ins->marks[m].text);
        said++;
    }
    if (said == 0) {
        l = add_line(ins);
        span(l, QUIET, "no fallbacks");
    }
}

static float lens_rim_softness_for(const umber_frame *frame, uint32_t command) {
    if (frame == NULL || frame->commands == NULL || command >= frame->count) {
        return 0.0f;
    }
    const umber_command *cmd = &frame->commands[command];
    if (cmd->kind != UMBER_MATERIAL || frame->placements == NULL || cmd->ref >= frame->placement_count ||
        frame->materials == NULL) {
        return 0.0f;
    }
    uint32_t mat = frame->placements[cmd->ref].material;
    if (mat >= frame->material_count) {
        return 0.0f;
    }
    float s = frame->materials[mat].rim_softness;
    return isfinite(s) && s > 0.0f ? s : 0.0f;
}

static void take(umber_inspector *ins, const umber_overlay_view *view) {
    const umber_record *r = view->record;
    ins->frame = r->frame;
    ins->shown = ins->parts;
    ins->shown_heat = ins->heat;
    ins->row_count = r->element_count;
    memcpy(ins->rows, r->elements, r->element_count * sizeof *r->elements);
    ins->lens_count = r->lens_row_count;
    memcpy(ins->lens_rows, r->lens_rows, r->lens_row_count * sizeof *r->lens_rows);
    for (uint32_t k = 0; k < ins->lens_count; k++) {
        ins->lens_rim_softness[k] = lens_rim_softness_for(view->frame, ins->lens_rows[k].command);
    }
    ins->has_finished = view->finished != NULL;
    if (ins->has_finished) {
        memcpy(&ins->finished, view->finished, sizeof ins->finished);
    }
    const umber_record *f = ins->has_finished ? &ins->finished : NULL;
    uint64_t main_ns = 0;
    uint64_t pixels = 0;
    for (uint32_t k = 0; f != NULL && k < f->pass_count; k++) {
        if (strcmp(f->passes[k].name, "main") == 0) {
            main_ns += f->passes[k].gpu_ns;
        }
    }
    for (uint32_t k = 0; f != NULL && k < f->element_count; k++) {
        pixels += f->elements[k].pixels;
    }
    ins->heat_max_ms = 0;
    for (uint32_t e = 0; e < ins->row_count; e++) {
        const umber_element_cost *row = &ins->rows[e];
        ins->gpu_own[e] = -1;
        ins->gpu_share[e] = -1;
        for (uint32_t k = 0; f != NULL && k < f->element_count; k++) {
            if (f->elements[k].element != row->element) {
                continue;
            }
            ins->gpu_own[e] = (int64_t)f->elements[k].gpu_ns;
            ins->gpu_share[e] =
                pixels > 0 ? (int64_t)((double)main_ns * (double)f->elements[k].pixels / (double)pixels) : 0;
            break;
        }
        double heat = ins->heat == UMBER_HEAT_GPU
                          ? (ins->gpu_own[e] >= 0 ? ms((uint64_t)(ins->gpu_own[e] + ins->gpu_share[e])) : 0)
                          : ms(row->cpu_ns);
        ins->heat_ms[e] = row->element != 0 ? heat : 0;
        if (ins->heat_ms[e] > ins->heat_max_ms) {
            ins->heat_max_ms = ins->heat_ms[e];
        }
        char name[LABEL - 16] = "";
        if (ins->name != NULL && row->element != 0) {
            ins->name(ins->name_data, row->element, name, sizeof name);
        }
        name[sizeof name - 1] = '\0';
        snprintf(ins->labels[e], LABEL, name[0] != '\0' ? "#%u %s" : "#%u", row->element, name);
    }
    ins->drawn = true;
}

static void tabs(pen *p, float width, float height) {
    umber_inspector *ins = p->ins;
    uint32_t order[UMBER_MAX_ELEMENTS];
    for (uint32_t e = 0; e < ins->row_count; e++) {
        order[e] = e;
    }
    for (uint32_t a = 1; a < ins->row_count; a++) {
        uint32_t k = order[a];
        uint32_t b = a;
        while (b > 0 && (ins->heat_ms[order[b - 1]] < ins->heat_ms[k] ||
                         (ins->heat_ms[order[b - 1]] == ins->heat_ms[k] &&
                          ins->rows[order[b - 1]].box[2] * ins->rows[order[b - 1]].box[3] <
                              ins->rows[k].box[2] * ins->rows[k].box[3]))) {
            order[b] = order[b - 1];
            b--;
        }
        order[b] = k;
    }
    float placed[UMBER_MAX_ELEMENTS][4];
    uint32_t count = 0;
    float u = p->unit;
    float pad = snap(3 * ins->scale);
    float h = ins->tab_line + 2 * u;
    for (uint32_t i = 0; i < ins->row_count; i++) {
        uint32_t e = order[i];
        const float *b = ins->rows[e].box;
        if (ins->rows[e].element == 0 || b[2] <= 0 || b[3] <= 0) {
            continue;
        }
        char said[LABEL];
        snprintf(said, sizeof said, "%s", ins->labels[e]);
        int fits = (int)((b[2] - 2 * pad) / ins->tab_advance);
        if (fits < (int)strcspn(said, " ")) {
            continue;
        }
        if ((int)strlen(said) > fits) {
            said[fits] = '\0';
        }
        float w = snap((float)strlen(said) * ins->tab_advance + 2 * pad);
        float x = snap(b[0]);
        float tried[2] = {snap(b[1]) - h, snap(b[1])};
        for (int t = 0; t < 2; t++) {
            float y = tried[t];
            if (y < 0 || x < 0 || x + w > width || y + h > height) {
                continue;
            }
            bool clear = true;
            for (uint32_t k = 0; k < count && clear; k++) {
                clear = x + w + u <= placed[k][0] || placed[k][2] + u <= x || y + h + u <= placed[k][1] ||
                        placed[k][3] + u <= y;
            }
            if (!clear) {
                continue;
            }
            umber_command *c = shape(p, UMBER_FILL, x, y, w, h, ELEMENT);
            if (c != NULL) {
                float r = 2 * u;
                c->radii[0] = t == 0 ? r : 0;
                c->radii[1] = t == 0 ? r : 0;
                c->radii[2] = t == 0 ? 0 : r;
                c->radii[3] = t == 0 ? 0 : r;
            }
            text_at(p, x + pad, y + u, said, TAB_INK, ins->tab_size, ins->tab_advance, ins->tab_line);
            placed[count][0] = x;
            placed[count][1] = y;
            placed[count][2] = x + w;
            placed[count][3] = y + h;
            count++;
            ins->labelled[e] = true;
            break;
        }
    }
}

static void ensure_measured(umber_inspector *ins) {
    if (ins->measured) {
        return;
    }
    ins->size = fmaxf(8, roundf((float)TEXT_PX * ins->scale));
    umber_extent e = umber_measure(ins->g, "0000000000", 10, ins->size, 400, ins->family, 0, NULL, 0);
    ins->advance = e.width / 10;
    ins->line = ceilf(e.line);
    ins->tab_size = fmaxf(8, roundf((float)TAB_PX * ins->scale));
    e = umber_measure(ins->g, "0000000000", 10, ins->tab_size, 400, ins->family, 0, NULL, 0);
    ins->tab_advance = e.width / 10;
    ins->tab_line = ceilf(e.line);
    ins->measured = true;
}

static void draw_heat(pen *p) {
    umber_inspector *ins = p->ins;
    uint32_t order[UMBER_MAX_ELEMENTS];
    for (uint32_t e = 0; e < ins->row_count; e++) {
        order[e] = e;
    }
    for (uint32_t a = 1; a < ins->row_count; a++) {
        uint32_t k = order[a];
        uint32_t b = a;
        float area = ins->rows[k].box[2] * ins->rows[k].box[3];
        while (b > 0 && ins->rows[order[b - 1]].box[2] * ins->rows[order[b - 1]].box[3] < area) {
            order[b] = order[b - 1];
            b--;
        }
        order[b] = k;
    }
    for (uint32_t i = 0; i < ins->row_count; i++) {
        uint32_t e = order[i];
        const float *b = ins->rows[e].box;
        if (ins->rows[e].element == 0 || b[2] <= 0) {
            continue;
        }
        uint32_t tint = heat_tint(ins->heat_max_ms > 0 ? ins->heat_ms[e] / ins->heat_max_ms : 0);
        if (tint >> 24 >= 3) {
            fill(p, b[0], b[1], b[2], b[3], tint, 0);
        }
    }
}

static void draw_lenses(pen *p, bool labels_only) {
    umber_inspector *ins = p->ins;
    float label_h = ins->line + 2 * p->unit;
    for (uint32_t k = 0; k < ins->lens_count; k++) {
        const umber_lens_row *w = &ins->lens_rows[k];
        uint32_t colour = w->outcome == UMBER_LENS_GLASS ? GLASS : FELL;
        if (labels_only) {
            char said[80];
            if (ins->lens_rim_softness[k] > 0.0f) {
                snprintf(said, sizeof said, "lens #%u %s soft %.1fpx", w->element, outcome_name(w->outcome),
                         ins->lens_rim_softness[k]);
            } else {
                snprintf(said, sizeof said, "lens #%u %s", w->element, outcome_name(w->outcome));
            }
            float y = w->box[1] + w->box[3] - label_h - 2 * p->unit;
            pill(p, w->box[0] + 2 * p->unit, y > w->box[1] ? y : w->box[1], said, colour);
            continue;
        }
        if (w->region[2] > 0) {
            umber_command *c = shape(p, UMBER_BORDER, (float)w->region[0], (float)w->region[1], (float)w->region[2],
                                     (float)w->region[3], (colour & 0x00ffffffu) | 0x70000000u);
            if (c != NULL) {
                c->p[0] = p->unit;
            }
        }
        stroke(p, w->box[0], w->box[1], w->box[2], w->box[3], 2, colour);
    }
}

void umber_inspector_draw(void *data, const umber_overlay_view *view, umber_overlay_sink *sink) {
    umber_inspector *ins = data;
    ensure_measured(ins);
    take(ins, view);
    pen p = {.ins = ins, .sink = sink, .unit = fmaxf(1, roundf(ins->scale)), .pad = snap(5 * ins->scale)};
    if (ins->shown & UMBER_INSPECT_HEAT) {
        draw_heat(&p);
    }
    if (ins->shown & UMBER_INSPECT_BOXES) {
        for (uint32_t e = 0; e < ins->row_count; e++) {
            const float *b = ins->rows[e].box;
            if (ins->rows[e].element != 0 && b[2] > 0) {
                stroke(&p, b[0], b[1], b[2], b[3], 1, ELEMENT);
            }
        }
    }
    if (ins->shown & UMBER_INSPECT_LENSES) {
        draw_lenses(&p, false);
    }
    if (ins->shown & UMBER_INSPECT_EVENTS) {
        for (uint32_t m = 0; m < ins->mark_count; m++) {
            const float *b = ins->marks[m].box;
            if (b[2] > 0 && b[3] > 0) {
                stroke(&p, b[0], b[1], b[2], b[3], 2, FELL);
            }
        }
    }
    for (uint32_t e = 0; e < ins->row_count; e++) {
        ins->labelled[e] = false;
    }
    if (ins->shown & UMBER_INSPECT_BOXES) {
        tabs(&p, (float)view->width, (float)view->height);
    }
    if (ins->shown & UMBER_INSPECT_LENSES) {
        draw_lenses(&p, true);
    }
    ins->line_count = 0;
    if (ins->shown & UMBER_INSPECT_TOTALS) {
        totals(ins);
    }
    if (ins->shown & UMBER_INSPECT_HEAT) {
        line *l = add_line(ins);
        if (l != NULL) {
            l->legend = true;
        }
    }
    if (ins->shown & UMBER_INSPECT_EVENTS) {
        events(ins);
    }
    float margin = snap(8 * ins->scale);
    panel(&p, 0, (float)view->width - margin, margin);
}

static size_t json_putc(char *out, size_t capacity, size_t n, char ch) {
    if (n < capacity) {
        out[n] = ch;
    }
    return n + 1;
}

#if defined(__GNUC__) || defined(__clang__)
static size_t json_appendf(char *out, size_t capacity, size_t n, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
#endif

static size_t json_appendf(char *out, size_t capacity, size_t n, const char *fmt, ...) {
    char *dst = n < capacity ? out + n : NULL;
    size_t left = n < capacity ? capacity - n : 0;
    va_list args;
    va_start(args, fmt);
    int wrote = vsnprintf(dst, left, fmt, args);
    va_end(args);
    return wrote > 0 ? n + (size_t)wrote : n;
}

static size_t json_string(char *out, size_t capacity, size_t n, const char *s) {
    n = json_putc(out, capacity, n, '"');
    for (const unsigned char *c = (const unsigned char *)s; *c != '\0'; c++) {
        if (*c == '"' || *c == '\\') {
            n = json_putc(out, capacity, n, '\\');
            n = json_putc(out, capacity, n, (char)*c);
        } else if (*c < 0x20) {
            char esc[8];
            snprintf(esc, sizeof esc, "\\u%04x", *c);
            for (int k = 0; esc[k] != '\0'; k++) {
                n = json_putc(out, capacity, n, esc[k]);
            }
        } else {
            n = json_putc(out, capacity, n, (char)*c);
        }
    }
    return json_putc(out, capacity, n, '"');
}

static size_t json_write_elements(const umber_inspector *ins, char *out, size_t capacity, size_t n) {
    for (uint32_t e = 0; e < ins->row_count; e++) {
        const umber_element_cost *r = &ins->rows[e];
        n = json_appendf(out, capacity, n, "%s{\"element\":%u,\"box\":[%g,%g,%g,%g],\"label\":", e ? "," : "",
                         r->element, r->box[0], r->box[1], r->box[2], r->box[3]);
        n = json_string(out, capacity, n, ins->labels[e]);
        n = json_appendf(out, capacity, n,
                         ",\"labelled\":%s,\"cpu_ns\":%llu,\"gpu_own_ns\":", ins->labelled[e] ? "true" : "false",
                         (unsigned long long)r->cpu_ns);
        if (ins->gpu_own[e] >= 0) {
            n = json_appendf(out, capacity, n, "%lld,\"gpu_share_ns\":%lld", (long long)ins->gpu_own[e],
                             (long long)ins->gpu_share[e]);
        } else {
            n = json_appendf(out, capacity, n, "null,\"gpu_share_ns\":null");
        }
        n = json_appendf(out, capacity, n, ",\"heat_ms\":%.6f}", ins->heat_ms[e]);
    }
    return n;
}

static size_t json_write_totals(const umber_inspector *ins, char *out, size_t capacity, size_t n) {
    if (!ins->has_finished) {
        return json_appendf(out, capacity, n, "null}");
    }
    const umber_record *f = &ins->finished;
    n = json_appendf(out, capacity, n, "{\"frame\":%llu,\"cpu_ns\":[", (unsigned long long)f->frame);
    for (int s = 0; s < UMBER_SPANS; s++) {
        n = json_appendf(out, capacity, n, "%s%llu", s ? "," : "", (unsigned long long)f->cpu_ns[s]);
    }
    n = json_appendf(out, capacity, n, "],\"gpu_ns\":%llu,\"passes\":[", (unsigned long long)f->gpu_ns);
    for (uint32_t k = 0; k < f->pass_count; k++) {
        n = json_appendf(out, capacity, n, "%s[\"%s\",%u,%llu]", k ? "," : "", f->passes[k].name, f->passes[k].element,
                         (unsigned long long)f->passes[k].gpu_ns);
    }
    return json_appendf(
        out, capacity, n,
        "],\"commands\":%u,\"instances\":%u,\"draws\":%u,\"pass_breaks\":%u,\"lenses\":%u,\"lens_fallbacks\":%u,"
        "\"bytes_uploaded\":%llu,\"glyphs_drawn\":%u,\"memory_allocated\":%llu,\"overlay_ns\":%llu,"
        "\"recovered\":[%u,%u,%u,%u]}}",
        f->commands, f->instances, f->draws, f->pass_breaks, f->lenses, f->lens_fallbacks,
        (unsigned long long)f->bytes_uploaded, f->glyphs_drawn, (unsigned long long)f->memory_allocated,
        (unsigned long long)f->overlay_ns, f->recovered_devices, f->recovered_memory, f->recovered_surfaces,
        f->recovered_cpu);
}

size_t umber_inspector_json(const umber_inspector *ins, char *out, size_t capacity) {
    if (!ins->drawn) {
        return 0;
    }
    static const char *const parts[] = {"boxes", "heat", "lenses", "totals", "events"};
    size_t n = json_appendf(out, capacity, 0, "{\"frame\":%llu,\"finished\":", (unsigned long long)ins->frame);
    if (ins->has_finished) {
        n = json_appendf(out, capacity, n, "%llu", (unsigned long long)ins->finished.frame);
    } else {
        n = json_appendf(out, capacity, n, "null");
    }
    n = json_appendf(out, capacity, n, ",\"parts\":[");
    for (int k = 0, said = 0; k < 5; k++) {
        if (ins->shown & (1u << k)) {
            n = json_appendf(out, capacity, n, "%s\"%s\"", said++ ? "," : "", parts[k]);
        }
    }
    n = json_appendf(out, capacity, n, "],\"heat\":{\"measure\":\"%s\",\"max_ms\":%.6f},\"elements\":[",
                     ins->shown_heat == UMBER_HEAT_GPU ? "gpu" : "cpu", ins->heat_max_ms);
    n = json_write_elements(ins, out, capacity, n);
    n = json_appendf(out, capacity, n, "],\"lenses\":[");
    for (uint32_t k = 0; k < ins->lens_count; k++) {
        const umber_lens_row *w = &ins->lens_rows[k];
        n = json_appendf(out, capacity, n,
                         "%s{\"element\":%u,\"command\":%u,\"outcome\":\"%s\",\"box\":[%g,%g,%g,%g],"
                         "\"region\":[%d,%d,%d,%d],\"rim_softness\":%g}",
                         k ? "," : "", w->element, w->command, outcome_name(w->outcome), w->box[0], w->box[1],
                         w->box[2], w->box[3], w->region[0], w->region[1], w->region[2], w->region[3],
                         ins->lens_rim_softness[k]);
    }
    n = json_appendf(out, capacity, n, "],\"marks\":[");
    for (uint32_t m = 0; m < ins->mark_count; m++) {
        const float *b = ins->marks[m].box;
        n = json_appendf(out, capacity, n, "%s{\"box\":[%g,%g,%g,%g],\"text\":", m ? "," : "", b[0], b[1], b[2], b[3]);
        n = json_string(out, capacity, n, ins->marks[m].text);
        n = json_appendf(out, capacity, n, "}");
    }
    n = json_appendf(out, capacity, n, "],\"totals\":");
    return json_write_totals(ins, out, capacity, n);
}
