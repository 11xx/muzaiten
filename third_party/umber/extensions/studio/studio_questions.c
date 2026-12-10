/* Optional question-pin, edge-tab, orthogonal-leader, and option-card overlay extension.
 * Zero mutable globals; renders purely through umber_studio_canvas_ops. */
#include "studio_questions.h"
#include "studio_pins.h"
#include "studio_internal.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum q_way { Q_DOWN = 0, Q_UP = 1, Q_LEFT = 2, Q_RIGHT = 3 } q_way;

typedef struct q_pin {
    bool shown;
    bool edge;
    umber_rect bubble;
    umber_rect view;
    float tip_x;
    float tip_y;
    q_way points;
} q_pin;

typedef struct q_piece {
    const char *text;
    int length;
    int indent;
    int tone;
    int row;
    int source;
} q_piece;

typedef struct q_measures {
    float d;
    int frame_w;
    int frame_h;
    int text_px;
    int small_px;
    float advance;
    float small_advance;
    float line;
    float head;
    float pad;
    float gap;
    float hair;
    float radius;
} q_measures;

struct umber_studio_questions {
    int count;
    umber_studio_question_mark marks[UMBER_STUDIO_MAX_QUESTIONS];
    int open_index;
    int pointed_index;
    float marks_density;
    umber_rect mark_at[UMBER_STUDIO_MAX_QUESTIONS];
    umber_rect lit_box;

    unsigned given;
    unsigned laid_of;
    bool laid_any;
    float laid_d;
    int laid_w;
    int laid_h;
    q_pin pins[UMBER_STUDIO_MAX_QUESTIONS];
    char labels[UMBER_STUDIO_MAX_QUESTIONS][24];

    bool card_open;
    bool card_placed;
    bool card_drawn;
    float card_x;
    float card_y;
    float card_density;
    int card_frame_w;
    int card_frame_h;
    int line_count;
    int chosen;
    int caret_line;
    int caret_column;
    int caret_piece;
    char **lines;
    int *tones;
    int *rows;
    char answer[32];
    q_piece *pieces;
    int piece_count;
    int piece_room;
    int body;
    int foot;
    int top;
    int fits;
    int pages;
    bool follow;
    bool late;
    unsigned seen;
    umber_rect box;
    umber_rect control;
    umber_rect row_boxes[UMBER_STUDIO_MAX_QUESTION_ROWS];
    int row_count;
    float px, py, pw, ph;
};

static float q_minf(float a, float b) {
    return a < b ? a : b;
}
static float q_maxf(float a, float b) {
    return a > b ? a : b;
}
static int q_mini(int a, int b) {
    return a < b ? a : b;
}
static int q_maxi(int a, int b) {
    return a > b ? a : b;
}
static float q_clamped(float v, float lo, float hi) {
    return hi < lo ? lo : q_maxf(lo, q_minf(v, hi));
}

static uint32_t q_rgba(unsigned r, unsigned g, unsigned b, unsigned a) {
    return (r & 0xffu) | ((g & 0xffu) << 8) | ((b & 0xffu) << 16) | ((a & 0xffu) << 24);
}

static char *q_strdup(const char *s) {
    if (s == NULL) {
        s = "";
    }
    size_t n = strlen(s);
    char *copy = (char *)malloc(n + 1u);
    if (copy != NULL) {
        memcpy(copy, s, n + 1u);
    }
    return copy;
}

static void q_fill(const umber_studio_canvas_ops *ops, umber_rect r, float radius, uint32_t rgba) {
    if (ops != NULL && ops->fill != NULL && r.w > 0.0f && r.h > 0.0f) {
        ops->fill(ops->user, r.x, r.y, r.w, r.h, radius, rgba);
    }
}

static void q_border(const umber_studio_canvas_ops *ops, umber_rect r, float band, float radius, uint32_t rgba) {
    if (ops != NULL && ops->border != NULL && r.w > 0.0f && r.h > 0.0f) {
        ops->border(ops->user, r.x, r.y, r.w, r.h, band, radius, rgba);
    }
}

static void q_shadow(const umber_studio_canvas_ops *ops, umber_rect r, float radius, float blur, uint32_t rgba) {
    if (ops != NULL && ops->shadow != NULL && r.w > 0.0f && r.h > 0.0f) {
        ops->shadow(ops->user, r.x, r.y, r.w, r.h, radius, blur, rgba);
    }
}

static void q_clip(const umber_studio_canvas_ops *ops, const int32_t *rect) {
    if (ops != NULL && ops->clip != NULL) {
        ops->clip(ops->user, rect);
    }
}

static float q_mono_text(const umber_studio_canvas_ops *ops, const q_measures *m, int px, int weight, float x, float y,
                         float h, uint32_t rgba, const char *s, int len) {
    if (s == NULL) {
        return 0.0f;
    }
    uint32_t n = len < 0 ? (uint32_t)strlen(s) : (uint32_t)len;
    if (n == 0u) {
        return 0.0f;
    }
    if (ops != NULL && ops->text_mono != NULL) {
        ops->text_mono(ops->user, x, y, h, (float)px, weight, rgba, s, n);
    }
    float adv = px == m->small_px ? m->small_advance : m->advance;
    return (float)n * adv;
}

static bool q_measure(umber_studio_ctx *st, int frame_w, int frame_h, float density, q_measures *m) {
    if (frame_w <= 0 || frame_h <= 0) {
        return false;
    }
    float d = density > 0.0f ? density : 1.0f;
    bool wide = (float)frame_w / d >= 900.0f;
    m->d = d;
    m->frame_w = frame_w;
    m->frame_h = frame_h;
    m->text_px = q_maxi(1, (int)lroundf((wide ? 15.0f : 13.0f) * d));
    m->small_px = q_maxi(1, (int)lroundf((wide ? 12.0f : 11.0f) * d));
    float adv = st != NULL ? umber_studio_mono_advance(st, m->text_px, 400) : 0.0f;
    float sadv = st != NULL ? umber_studio_mono_advance(st, m->small_px, 700) : 0.0f;
    m->advance = adv > 0.0f ? adv : roundf(0.6f * (float)m->text_px);
    m->small_advance = sadv > 0.0f ? sadv : roundf(0.6f * (float)m->small_px);
    m->line = roundf(1.4f * (float)m->text_px);
    m->head = m->line + roundf(8.0f * d);
    m->pad = roundf(12.0f * d);
    m->gap = roundf(6.0f * d);
    m->hair = q_maxf(1.0f, roundf(d));
    m->radius = roundf(10.0f * d);
    return true;
}

static umber_rect q_device(const q_measures *m, umber_rect b) {
    float x0 = roundf(b.x * m->d);
    float y0 = roundf(b.y * m->d);
    return (umber_rect){x0, y0, roundf((b.x + b.w) * m->d) - x0, roundf((b.y + b.h) * m->d) - y0};
}

static umber_rect q_shared(umber_rect a, umber_rect b) {
    float x0 = q_maxf(a.x, b.x);
    float y0 = q_maxf(a.y, b.y);
    float x1 = q_minf(a.x + a.w, b.x + b.w);
    float y1 = q_minf(a.y + a.h, b.y + b.h);
    return (umber_rect){x0, y0, q_maxf(0.0f, x1 - x0), q_maxf(0.0f, y1 - y0)};
}

static umber_rect q_spanning(umber_rect a, umber_rect b) {
    float x0 = q_minf(a.x, b.x);
    float y0 = q_minf(a.y, b.y);
    float x1 = q_maxf(a.x + a.w, b.x + b.w);
    float y1 = q_maxf(a.y + a.h, b.y + b.h);
    return (umber_rect){x0, y0, x1 - x0, y1 - y0};
}

static bool q_same_rect(umber_rect a, umber_rect b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static float q_arrow_room(const q_measures *m) {
    return roundf(10.0f * m->d);
}
static float q_tail_length(const q_measures *m) {
    return roundf(7.0f * m->d);
}
static float q_tail_half(const q_measures *m) {
    return roundf(5.0f * m->d);
}

static umber_rect q_badge_box(const q_measures *m, float x, float y, const char *label) {
    float h = roundf(1.6f * (float)m->small_px);
    float inset = roundf(5.0f * m->d);
    return (umber_rect){roundf(x), roundf(y), ceilf((float)strlen(label) * m->small_advance) + 2.0f * inset, h};
}

static float q_card_width(const q_measures *m, int cols) {
    return roundf(q_minf((float)cols * m->advance + 2.0f * m->pad, (float)m->frame_w - 8.0f * m->d));
}

static int q_card_columns(const q_measures *m, float w) {
    return q_maxi(8, (int)((w - 2.0f * m->pad) / m->advance));
}

static float q_control_height(const q_measures *m) {
    return m->line + roundf(4.0f * m->d);
}

static float q_control_top(const q_measures *m, float head_y) {
    return head_y + floorf((m->head - q_control_height(m)) * 0.5f);
}

static umber_rect q_pin_extent(const q_pin *p) {
    float x0 = q_minf(p->bubble.x, p->tip_x);
    float y0 = q_minf(p->bubble.y, p->tip_y);
    float x1 = q_maxf(p->bubble.x + p->bubble.w, p->tip_x + 1.0f);
    float y1 = q_maxf(p->bubble.y + p->bubble.h, p->tip_y + 1.0f);
    return (umber_rect){x0, y0, x1 - x0, y1 - y0};
}

static int q_lit_index(const umber_studio_questions *q) {
    int lit = q->open_index >= 0 ? q->open_index : q->pointed_index;
    return lit < q->count ? lit : -1;
}

static bool q_pin_shown(const umber_studio_questions *q, int i) {
    return (q->marks[i].kind & UMBER_STUDIO_QUESTION_WHILE_POINTED) == 0 || i == q_lit_index(q);
}

static q_pin q_lay_one(const umber_studio_questions *q, const q_measures *m, int i, char label[24]) {
    q_pin p = {0};
    int kind = q->marks[i].kind & UMBER_STUDIO_QUESTION_KIND_MASK;
    char number[12] = "";
    if (q->marks[i].number > 0) {
        snprintf(number, sizeof number, "%d", q->marks[i].number);
    }
    snprintf(label, 24, kind == UMBER_STUDIO_QUESTION_ON_SCREEN ? "?%s screen" : "?%s", number);
    umber_rect frame = {0.0f, 0.0f, (float)m->frame_w, (float)m->frame_h};
    umber_rect view = q_shared(q_device(m, q->marks[i].view), frame);
    if (view.w <= 0.0f || view.h <= 0.0f) {
        view = frame;
    }
    umber_rect b = q_badge_box(m, 0.0f, 0.0f, label);
    float t = q_tail_length(m);
    float margin = roundf(4.0f * m->d);
    float half = q_tail_half(m);
    float px = roundf(q->marks[i].x * m->d);
    float py = roundf(q->marks[i].y * m->d);
    p.shown = true;
    p.view = view;
    if (kind == UMBER_STUDIO_QUESTION_ON_SCREEN) {
        b.x = roundf(view.x + (view.w - b.w) * 0.5f);
        b.y = view.y + roundf(10.0f * m->d);
        p.bubble = b;
        p.tip_x = b.x + b.w * 0.5f;
        p.tip_y = b.y;
        p.points = Q_UP;
        return p;
    }
    umber_rect seen = kind == UMBER_STUDIO_QUESTION_ON_ELEMENT ? q_shared(q_device(m, q->marks[i].box), view) : view;
    bool in_view = kind == UMBER_STUDIO_QUESTION_ON_ELEMENT
                       ? (seen.w > 0.0f && seen.h > 0.0f)
                       : (px >= view.x && px < view.x + view.w && py >= view.y && py < view.y + view.h);
    if (in_view) {
        float tx = kind == UMBER_STUDIO_QUESTION_ON_ELEMENT ? q_clamped(px, seen.x, seen.x + seen.w - 1.0f) : px;
        float ty = kind == UMBER_STUDIO_QUESTION_ON_ELEMENT ? q_clamped(py, seen.y, seen.y + seen.h - 1.0f) : py;
        p.tip_x = tx;
        p.tip_y = ty;
        p.points = ty - t - b.h >= view.y ? Q_DOWN : Q_UP;
        b.x = roundf(q_clamped(tx - b.w * 0.5f, view.x + margin, view.x + view.w - margin - b.w));
        b.y = p.points == Q_DOWN ? ty - t - b.h : ty + t;
        float slack = q_maxf(0.0f, b.w * 0.5f - half - b.h * 0.5f);
        b.x = roundf(q_clamped(b.x, tx - b.w * 0.5f - slack, tx - b.w * 0.5f + slack));
        p.bubble = b;
        return p;
    }
    p.edge = true;
    b.w += q_arrow_room(m);
    float edge = roundf(2.0f * m->d);
    if (py < view.y || py >= view.y + view.h) {
        p.points = py < view.y ? Q_UP : Q_DOWN;
        b.x = roundf(q_clamped(px - b.w * 0.5f, view.x + margin, view.x + view.w - margin - b.w));
        b.y = p.points == Q_UP ? view.y + edge : view.y + view.h - edge - b.h;
    } else {
        p.points = px < view.x ? Q_LEFT : Q_RIGHT;
        b.y = roundf(q_clamped(py - b.h * 0.5f, view.y + margin, view.y + view.h - margin - b.h));
        b.x = p.points == Q_LEFT ? view.x + edge : view.x + view.w - edge - b.w;
    }
    p.bubble = b;
    p.tip_x = b.x + b.w * 0.5f;
    p.tip_y = b.y + b.h * 0.5f;
    return p;
}

static void q_spread(umber_studio_questions *q, const q_measures *m) {
    float gap = roundf(4.0f * m->d);
    float margin = roundf(4.0f * m->d);
    bool done[UMBER_STUDIO_MAX_QUESTIONS] = {false};
    for (int i = 0; i < q->count; i++) {
        q_pin *first = &q->pins[i];
        if (!first->shown || !first->edge || done[i]) {
            continue;
        }
        bool along_x = first->points == Q_UP || first->points == Q_DOWN;
        int group[UMBER_STUDIO_MAX_QUESTIONS];
        int n = 0;
        for (int j = i; j < q->count; j++) {
            q_pin *p = &q->pins[j];
            if (p->shown && p->edge && p->points == first->points && q_same_rect(p->view, first->view)) {
                done[j] = true;
                float at = along_x ? p->bubble.x : p->bubble.y;
                int k = n++;
                while (k > 0 && (along_x ? q->pins[group[k - 1]].bubble.x : q->pins[group[k - 1]].bubble.y) > at) {
                    group[k] = group[k - 1];
                    k--;
                }
                group[k] = j;
            }
        }
        if (n < 2) {
            continue;
        }
        float lo = (along_x ? first->view.x : first->view.y) + margin;
        float hi = (along_x ? first->view.x + first->view.w : first->view.y + first->view.h) - margin;
        float start[UMBER_STUDIO_MAX_QUESTIONS];
        float size[UMBER_STUDIO_MAX_QUESTIONS];
        for (int k = 0; k < n; k++) {
            umber_rect b = q->pins[group[k]].bubble;
            start[k] = along_x ? b.x : b.y;
            size[k] = along_x ? b.w : b.h;
            if (k > 0) {
                start[k] = q_maxf(start[k], start[k - 1] + size[k - 1] + gap);
            }
        }
        if (start[n - 1] + size[n - 1] > hi) {
            start[n - 1] = hi - size[n - 1];
            for (int k = n - 2; k >= 0; k--) {
                start[k] = q_minf(start[k], start[k + 1] - gap - size[k]);
            }
        }
        if (start[0] < lo) {
            float room = q_maxf(0.0f, hi - lo - size[n - 1]);
            for (int k = 0; k < n; k++) {
                float pos = lo + (n > 1 ? room * (float)k / (float)(n - 1) : 0.0f);
                start[k] = q_maxf(lo, q_minf(pos, hi - size[k]));
            }
        }
        for (int k = 0; k < n; k++) {
            q_pin *p = &q->pins[group[k]];
            if (along_x) {
                p->bubble.x = roundf(start[k]);
            } else {
                p->bubble.y = roundf(start[k]);
            }
            p->tip_x = p->bubble.x + p->bubble.w * 0.5f;
            p->tip_y = p->bubble.y + p->bubble.h * 0.5f;
        }
    }
}

static void q_lay_pins(umber_studio_questions *q, const q_measures *m) {
    if (q->laid_any && q->laid_of == q->given && q->laid_d == m->d && q->laid_w == m->frame_w &&
        q->laid_h == m->frame_h) {
        return;
    }
    for (int i = 0; i < q->count; i++) {
        q->pins[i] = q_pin_shown(q, i) ? q_lay_one(q, m, i, q->labels[i]) : (q_pin){0};
    }
    q_spread(q, m);
    for (int i = 0; i < q->count; i++) {
        umber_rect at = q_pin_extent(&q->pins[i]);
        q->mark_at[i] = q->pins[i].shown ? (umber_rect){at.x / m->d, at.y / m->d, at.w / m->d, at.h / m->d}
                                         : (umber_rect){0.0f, 0.0f, 0.0f, 0.0f};
    }
    q->laid_any = true;
    q->laid_of = q->given;
    q->laid_d = m->d;
    q->laid_w = m->frame_w;
    q->laid_h = m->frame_h;
}

static q_pin q_lay_pin(umber_studio_questions *q, const q_measures *m, int i, char label[24]) {
    q_lay_pins(q, m);
    memcpy(label, q->labels[i], 24);
    return q->pins[i];
}

static void q_draw_tail(const umber_studio_canvas_ops *ops, const q_pin *p, float length, float half, float into,
                        float grow, uint32_t rgba) {
    for (float k = -into; k <= length; k += 1.0f) {
        float w = roundf(half * (length - q_maxf(0.0f, k)) / length) + grow;
        float along = length - k;
        switch (p->points) {
        case Q_DOWN:
            q_fill(ops, (umber_rect){p->tip_x - w, p->tip_y - along, 2.0f * w + 1.0f, 1.0f}, 0.0f, rgba);
            break;
        case Q_UP:
            q_fill(ops, (umber_rect){p->tip_x - w, p->tip_y + along, 2.0f * w + 1.0f, 1.0f}, 0.0f, rgba);
            break;
        case Q_LEFT:
            q_fill(ops, (umber_rect){p->tip_x + along, p->tip_y - w, 1.0f, 2.0f * w + 1.0f}, 0.0f, rgba);
            break;
        case Q_RIGHT:
            q_fill(ops, (umber_rect){p->tip_x - along, p->tip_y - w, 1.0f, 2.0f * w + 1.0f}, 0.0f, rgba);
            break;
        }
    }
}

static void q_draw_pin(umber_studio_questions *q, const umber_studio_canvas_ops *ops, const q_measures *m, int i) {
    char label[24];
    q_pin p = q_lay_pin(q, m, i, label);
    if (!p.shown) {
        return;
    }
    bool lit = i == q->open_index || i == q->pointed_index;
    bool tailed = (q->marks[i].kind & UMBER_STUDIO_QUESTION_KIND_MASK) != UMBER_STUDIO_QUESTION_ON_SCREEN && !p.edge;
    uint32_t fill = lit ? q_rgba(230, 25, 140, 255) : q_rgba(0, 200, 255, 255);
    umber_rect b = p.bubble;
    float length = q_tail_length(m);
    float half = q_tail_half(m);
    float hair = m->hair;
    float into = roundf(b.h * 0.5f);
    q_shadow(ops, (umber_rect){b.x, b.y + hair, b.w, b.h}, b.h * 0.5f, 6.0f * m->d, q_rgba(0, 0, 0, 90));
    uint32_t white = q_rgba(255, 255, 255, 255);
    q_fill(ops, (umber_rect){b.x - hair, b.y - hair, b.w + 2.0f * hair, b.h + 2.0f * hair}, b.h * 0.5f + hair, white);
    if (tailed) {
        q_draw_tail(ops, &p, length, half, into, hair, white);
    }
    if (tailed) {
        q_draw_tail(ops, &p, length, half, into, 0.0f, fill);
    }
    q_fill(ops, b, b.h * 0.5f, fill);
    uint32_t ink = q_rgba(16, 18, 22, 255);
    float end = q_mono_text(ops, m, m->small_px, 700, b.x + roundf(5.0f * m->d), b.y, b.h, ink, label, -1);
    if (p.edge) {
        float ahalf = roundf(4.0f * m->d);
        float cx = roundf(b.x + roundf(5.0f * m->d) + end + roundf(3.0f * m->d) + ahalf);
        float cy = roundf(b.y + b.h * 0.5f);
        for (float k = 0.0f; k <= ahalf; k += 1.0f) {
            float w = ahalf - k;
            float from = -floorf(ahalf * 0.5f);
            switch (p.points) {
            case Q_DOWN:
                q_fill(ops, (umber_rect){cx - w, cy + from + k, 2.0f * w + 1.0f, 1.0f}, 0.0f, ink);
                break;
            case Q_UP:
                q_fill(ops, (umber_rect){cx - w, cy - from - k, 2.0f * w + 1.0f, 1.0f}, 0.0f, ink);
                break;
            case Q_RIGHT:
                q_fill(ops, (umber_rect){cx + from + k, cy - w, 1.0f, 2.0f * w + 1.0f}, 0.0f, ink);
                break;
            case Q_LEFT:
                q_fill(ops, (umber_rect){cx - from - k, cy - w, 1.0f, 2.0f * w + 1.0f}, 0.0f, ink);
                break;
            }
        }
    }
}

static void q_draw_ring(const umber_studio_canvas_ops *ops, umber_rect b, int thickness, uint32_t rgba) {
    for (int k = 0; k < thickness; k++) {
        q_border(ops,
                 (umber_rect){b.x - (float)k, b.y - (float)k, b.w + 2.0f * (float)k, b.h + 2.0f * (float)k},
                 1.0f, 0.0f, rgba);
    }
}

static void q_draw_pointed(const umber_studio_questions *q, const umber_studio_canvas_ops *ops, const q_measures *m,
                           int i) {
    umber_rect frame = {0.0f, 0.0f, (float)m->frame_w, (float)m->frame_h};
    umber_rect view = q_shared(q_device(m, q->marks[i].view), frame);
    if (view.w <= 0.0f || view.h <= 0.0f) {
        view = frame;
    }
    int kind = q->marks[i].kind & UMBER_STUDIO_QUESTION_KIND_MASK;
    int hair = (int)m->hair;
    int band = 2 * hair;
    umber_rect b;
    if (kind == UMBER_STUDIO_QUESTION_ON_SCREEN) {
        float in = (float)(band + hair);
        b = (umber_rect){view.x + in, view.y + in, view.w - 2.0f * in, view.h - 2.0f * in};
    } else if (kind == UMBER_STUDIO_QUESTION_ON_POINT) {
        float r = roundf(7.0f * m->d);
        b = (umber_rect){roundf(q->marks[i].x * m->d) - r, roundf(q->marks[i].y * m->d) - r, 2.0f * r + 1.0f,
                         2.0f * r + 1.0f};
    } else {
        b = q_device(m, q->marks[i].box);
        umber_rect s = q_shared(b, view);
        if (s.w <= 0.0f || s.h <= 0.0f) {
            return;
        }
    }
    int32_t clip[4] = {(int32_t)view.x, (int32_t)view.y, (int32_t)view.w, (int32_t)view.h};
    q_clip(ops, clip);
    q_draw_ring(ops, b, band + hair, q_rgba(255, 255, 255, 255));
    q_draw_ring(ops, b, band, q_rgba(0, 200, 255, 255));
    q_draw_ring(ops,
                (umber_rect){b.x + (float)hair, b.y + (float)hair, q_maxf(0.0f, b.w - 2.0f * (float)hair),
                             q_maxf(0.0f, b.h - 2.0f * (float)hair)},
                hair, q_rgba(20, 20, 28, 255));
    q_clip(ops, NULL);
}

static umber_rect q_joined_to(const umber_studio_questions *q, const q_measures *m, int i, const q_pin *p,
                              float *reach) {
    umber_rect frame = {0.0f, 0.0f, (float)m->frame_w, (float)m->frame_h};
    umber_rect view = q_shared(q_device(m, q->marks[i].view), frame);
    if (view.w <= 0.0f || view.h <= 0.0f) {
        view = frame;
    }
    umber_rect seen = q_shared(q_device(m, q->marks[i].box), view);
    bool element = (q->marks[i].kind & UMBER_STUDIO_QUESTION_KIND_MASK) == UMBER_STUDIO_QUESTION_ON_ELEMENT &&
                   !p->edge && seen.w > 0.0f && seen.h > 0.0f;
    if (reach != NULL) {
        *reach = element ? 3.0f * m->hair - 1.0f : m->hair;
    }
    return element ? seen : p->bubble;
}

static void q_draw_leader(const umber_studio_canvas_ops *ops, const q_measures *m, umber_rect to, umber_rect card,
                          float ax, float ay) {
    float w = q_maxf(2.0f, roundf(2.0f * m->d));
    float edge = m->hair;
    float inset = m->radius + w;
    umber_rect runs[2];
    int count = 0;
    bool right = to.x + to.w < card.x;
    bool left = card.x + card.w < to.x;
    bool below = to.y + to.h < card.y;
    bool above = card.y + card.h < to.y;
    float lo_y = q_maxf(to.y + w, card.y + inset);
    float hi_y = q_minf(to.y + to.h - w, card.y + card.h - inset);
    float lo_x = q_maxf(to.x + w, card.x + inset);
    float hi_x = q_minf(to.x + to.w - w, card.x + card.w - inset);
    if ((right || left) && lo_y <= hi_y) {
        float y = roundf(q_clamped(ay, lo_y, hi_y));
        float x0 = right ? to.x + to.w : card.x + card.w;
        float x1 = right ? card.x : to.x;
        runs[count++] = (umber_rect){x0, y - w * 0.5f, x1 - x0, w};
    } else if ((below || above) && lo_x <= hi_x) {
        float x = roundf(q_clamped(ax, lo_x, hi_x));
        float y0 = below ? to.y + to.h : card.y + card.h;
        float y1 = below ? card.y : to.y;
        runs[count++] = (umber_rect){x - w * 0.5f, y0, w, y1 - y0};
    } else if (right || left) {
        float x = roundf(q_clamped(ax, to.x + w, to.x + to.w - w));
        float y = roundf(q_clamped(ay, card.y + inset, card.y + card.h - inset));
        float y0 = y < to.y ? y - w * 0.5f : to.y + to.h;
        float y1 = y < to.y ? to.y : y + w * 0.5f;
        runs[count++] = (umber_rect){x - w * 0.5f, y0, w, y1 - y0};
        float x0 = right ? x + w * 0.5f : card.x + card.w;
        float x1 = right ? card.x : x - w * 0.5f;
        runs[count++] = (umber_rect){x0, y - w * 0.5f, x1 - x0, w};
    } else {
        return;
    }
    uint32_t dark = q_rgba(20, 20, 28, 255);
    for (int k = 0; k < count; k++) {
        if (runs[k].w <= 0.0f || runs[k].h <= 0.0f) {
            continue;
        }
        bool across = runs[k].h == w;
        umber_rect bg = across ? (umber_rect){runs[k].x, runs[k].y - edge, runs[k].w, runs[k].h + 2.0f * edge}
                               : (umber_rect){runs[k].x - edge, runs[k].y, runs[k].w + 2.0f * edge, runs[k].h};
        q_fill(ops, bg, 0.0f, dark);
    }
    uint32_t cyan = q_rgba(0, 200, 255, 255);
    for (int k = 0; k < count; k++) {
        if (runs[k].w > 0.0f && runs[k].h > 0.0f) {
            q_fill(ops, runs[k], 0.0f, cyan);
        }
    }
}

static bool q_beside(const q_measures *m, umber_rect keep, float w, float h, float ax, float ay, float *x, float *y) {
    float gap = roundf(12.0f * m->d);
    float frame_w = (float)m->frame_w;
    float frame_h = (float)m->frame_h;
    if (keep.x + keep.w + gap + w <= frame_w || keep.x - gap - w >= 0.0f) {
        *x = keep.x + keep.w + gap + w <= frame_w ? keep.x + keep.w + gap : keep.x - gap - w;
        *y = ay - m->line;
        return true;
    }
    *x = ax - w * 0.5f;
    if (keep.y + keep.h + gap + h <= frame_h) {
        *y = keep.y + keep.h + gap;
        return true;
    }
    *y = keep.y - gap - h;
    return *y >= 0.0f;
}

static bool q_split(umber_studio_questions *q, int cols, bool foot) {
    for (int i = 1; i < q->line_count; i++) {
        if ((q->rows[i] == UMBER_STUDIO_QUESTION_ROW_FOOT) != foot) {
            continue;
        }
        const char *rest = q->lines[i];
        bool first = true;
        do {
            if (q->piece_count == q->piece_room) {
                int room = q_maxi(64, 2 * q->piece_room);
                q_piece *more = (q_piece *)realloc(q->pieces, sizeof *more * (size_t)room);
                if (more == NULL) {
                    return false;
                }
                q->pieces = more;
                q->piece_room = room;
            }
            int indent = first || q->rows[i] < 0 ? 0 : 5;
            size_t take = umber_studio_over_prefix(rest, q_maxi(4, cols - indent), 1);
            bool continued = rest[take] != '\0' && rest[take] != '\n';
            q->pieces[q->piece_count++] = (q_piece){rest, (int)take, indent, q->tones[i], q->rows[i], i};
            rest += take;
            if (*rest == '\n') {
                rest++;
            }
            while (*rest == ' ' && continued) {
                rest++;
            }
            first = false;
        } while (*rest != '\0');
    }
    return true;
}

static void q_lay_out_card(umber_studio_questions *q, const q_measures *m) {
    float frame_w = (float)m->frame_w;
    float frame_h = (float)m->frame_h;
    float d = m->d;
    float pad = m->pad;
    float line = m->line;
    float w = q_card_width(m, UMBER_STUDIO_QUESTION_COLUMNS);
    int cols = q_card_columns(m, w);
    q->piece_count = 0;
    q->body = q_split(q, cols, false) ? q->piece_count : 0;
    q->foot = q_split(q, cols, true) ? q->piece_count - q->body : 0;
    float h = q_minf(pad + m->head + m->gap + (float)(q->body + q->foot) * line + pad, frame_h);
    int room = q_maxi(1, (int)((h - 2.0f * pad - m->head - m->gap) / line));
    q->fits = q_maxi(1, q_mini(q->body, room - q->foot));
    q->top += q->pages * q_maxi(1, q->fits - 1);
    q->pages = 0;
    q->caret_piece = -1;
    for (int i = 0; i < q->body; i++) {
        if (q->pieces[i].source == q->caret_line) {
            q->caret_piece = i;
            break;
        }
    }
    if (q->follow) {
        int first = -1;
        int last = -1;
        for (int i = 0; i < q->body; i++) {
            if (q->pieces[i].row >= 0 && q->pieces[i].row == q->chosen) {
                if (first < 0) {
                    first = i;
                }
                last = i;
            }
        }
        if (first >= 0) {
            q->top = last >= q->top + q->fits ? last - q->fits + 1 : q->top;
            q->top = q_mini(q->top, first);
        }
        if (q->caret_piece >= 0) {
            q->top = q_maxi(q->top, q->caret_piece - q->fits + 1);
            q->top = q_mini(q->top, q->caret_piece);
        }
        q->follow = false;
    }
    q->top = q_maxi(0, q_mini(q->top, q->body - q->fits));
    float x = 0.0f;
    float y = 0.0f;
    if (!q->card_placed) {
        x = (frame_w - w) * 0.5f;
        y = q_maxf(0.0f, (frame_h - h) / 3.0f);
    } else {
        umber_rect pinned;
        umber_rect element;
        float ax;
        float ay;
        if (q->open_index >= 0 && q->open_index < q->count) {
            char label[24];
            q_pin p = q_lay_pin(q, m, q->open_index, label);
            pinned = q_pin_extent(&p);
            element = q_joined_to(q, m, q->open_index, &p, NULL);
            ax = p.tip_x;
            ay = q_minf(p.bubble.y, p.tip_y);
        } else {
            float r = roundf(6.0f * d);
            pinned = element = (umber_rect){roundf(q->card_x * d) - r, roundf(q->card_y * d) - r, 2.0f * r, 2.0f * r};
            ax = q->card_x * d;
            ay = q->card_y * d;
        }
        umber_rect keep = q_spanning(pinned, element);
        if (!q_beside(m, keep, w, h, ax, ay, &x, &y)) {
            float gap = roundf(12.0f * d);
            float right = q_minf(keep.x + keep.w + gap, frame_w - w);
            float left = q_maxf(keep.x - gap - w, 0.0f);
            x = keep.x + keep.w - right <= left + w - keep.x ? right : left;
            y = ay - line;
            umber_rect at = {x, q_maxf(0.0f, q_minf(y, frame_h - h)), w, h};
            umber_rect hit = q_shared(at, pinned);
            if (hit.w > 0.0f && hit.h > 0.0f && !q_beside(m, pinned, w, h, ax, ay, &x, &y)) {
                x = ax - w * 0.5f;
                y = ay - gap - h;
            }
        }
        x = q_maxf(0.0f, q_minf(x, frame_w - w));
        y = q_maxf(0.0f, q_minf(y, frame_h - h));
    }
    x = roundf(x);
    y = roundf(y);
    q->px = x;
    q->py = y;
    q->pw = w;
    q->ph = h;
    float side = q_control_height(m);
    float control_w =
        q->answer[0] != '\0' ? ceilf((float)strlen(q->answer) * m->advance) + 2.0f * roundf(10.0f * d) : 0.0f;
    q->box = (umber_rect){x / d, y / d, w / d, h / d};
    q->control = (umber_rect){(x + w - pad - control_w) / d, q_control_top(m, y + pad) / d, control_w / d,
                              control_w > 0.0f ? side / d : 0.0f};
    q->row_count = 0;
    for (int i = 0; i < UMBER_STUDIO_MAX_QUESTION_ROWS; i++) {
        q->row_boxes[i] = (umber_rect){0.0f, 0.0f, 0.0f, 0.0f};
    }
    float top = y + pad + m->head + m->gap;
    for (int i = q->top; i < q->body && i - q->top < q->fits; i++) {
        int row = q->pieces[i].row;
        if (row < 0 || row >= UMBER_STUDIO_MAX_QUESTION_ROWS) {
            continue;
        }
        umber_rect run = {x / d, (top + (float)(i - q->top) * line) / d, w / d, line / d};
        umber_rect *known = &q->row_boxes[row];
        *known = known->w > 0.0f ? (umber_rect){known->x, known->y, known->w, run.y + run.h - known->y} : run;
        q->row_count = q_maxi(q->row_count, row + 1);
        if (i == 0 || q->pieces[i - 1].row != row) {
            q->seen |= 1u << row;
        }
    }
    q->card_density = d;
    q->card_frame_w = m->frame_w;
    q->card_frame_h = m->frame_h;
    q->late = false;
}

static bool q_ensure_laid_out(umber_studio_questions *q, umber_studio_ctx *st) {
    if (q == NULL || !q->card_open || !q->card_drawn) {
        return false;
    }
    q_measures m;
    if (q->late && q_measure(st, q->card_frame_w, q->card_frame_h, q->card_density, &m)) {
        q_lay_out_card(q, &m);
    }
    return true;
}

umber_studio_questions *umber_studio_questions_open(void) {
    umber_studio_questions *q = (umber_studio_questions *)calloc(1u, sizeof *q);
    if (q != NULL) {
        q->open_index = -1;
        q->pointed_index = -1;
        q->caret_line = -1;
        q->caret_piece = -1;
    }
    return q;
}

void umber_studio_questions_reset(umber_studio_questions *q) {
    if (q == NULL) {
        return;
    }
    for (int i = 0; i < q->line_count; i++) {
        free(q->lines[i]);
    }
    free(q->lines);
    free(q->tones);
    free(q->rows);
    free(q->pieces);
    memset(q, 0, sizeof *q);
    q->open_index = -1;
    q->pointed_index = -1;
    q->caret_line = -1;
    q->caret_piece = -1;
}

void umber_studio_questions_close(umber_studio_questions *q) {
    if (q == NULL) {
        return;
    }
    umber_studio_questions_reset(q);
    free(q);
}

void umber_studio_questions_set_marks(umber_studio_questions *q, int count, const umber_studio_question_mark *marks,
                                      int open_index, int pointed_index) {
    if (q == NULL) {
        return;
    }
    int n = marks != NULL ? q_maxi(0, q_mini(count, UMBER_STUDIO_MAX_QUESTIONS)) : 0;
    q->count = n;
    for (int i = 0; i < n; i++) {
        q->marks[i] = marks[i];
        q->mark_at[i] = (umber_rect){0.0f, 0.0f, 0.0f, 0.0f};
    }
    q->open_index = open_index;
    q->pointed_index = pointed_index;
    q->given++;
}

void umber_studio_questions_set_card(umber_studio_questions *q, const umber_studio_question_card_desc *desc) {
    if (q == NULL || desc == NULL) {
        return;
    }
    for (int i = 0; i < q->line_count; i++) {
        free(q->lines[i]);
    }
    int count = desc->lines != NULL && desc->tones != NULL && desc->rows != NULL ? q_maxi(0, desc->line_count) : 0;
    char **new_lines = (char **)realloc(q->lines, sizeof *q->lines * (size_t)q_maxi(1, count));
    int *new_tones = (int *)realloc(q->tones, sizeof *q->tones * (size_t)q_maxi(1, count));
    int *new_rows = (int *)realloc(q->rows, sizeof *q->rows * (size_t)q_maxi(1, count));
    if (new_lines != NULL) {
        q->lines = new_lines;
    }
    if (new_tones != NULL) {
        q->tones = new_tones;
    }
    if (new_rows != NULL) {
        q->rows = new_rows;
    }
    q->line_count = (new_lines != NULL && new_tones != NULL && new_rows != NULL) ? count : 0;
    for (int i = 0; i < q->line_count; i++) {
        q->lines[i] = q_strdup(desc->lines[i]);
        q->tones[i] = desc->tones[i];
        q->rows[i] = desc->rows[i];
        if (q->lines[i] == NULL) {
            q->line_count = i;
            break;
        }
    }
    q->card_open = desc->open != 0;
    q->card_placed = desc->placed != 0;
    q->card_x = desc->x;
    q->card_y = desc->y;
    q->chosen = desc->chosen;
    int follow = desc->follow;
    if (q->caret_line != desc->caret_line || q->caret_column != desc->caret_column) {
        follow = 1;
    }
    q->caret_line = desc->caret_line;
    q->caret_column = desc->caret_column;
    snprintf(q->answer, sizeof q->answer, "%s", desc->answer_label != NULL ? desc->answer_label : "");
    if (desc->fresh || !q->card_open) {
        q->top = 0;
        q->pages = 0;
        q->follow = false;
        q->seen = 0u;
    }
    if (desc->pages != 0) {
        q->pages += desc->pages;
        q->follow = false;
    }
    if (follow) {
        q->follow = true;
        q->pages = 0;
    }
    q->late = true;
    if (!q->card_open) {
        q->card_drawn = false;
    }
}

int umber_studio_questions_pointed(const umber_studio_questions *q, umber_rect *out_box) {
    if (q == NULL || out_box == NULL || q->count == 0 || q->lit_box.w <= 0.0f || q->lit_box.h <= 0.0f) {
        return 0;
    }
    *out_box = q->lit_box;
    return 1;
}

int umber_studio_questions_pin_at(const umber_studio_questions *q, float x, float y) {
    if (q == NULL || !q->laid_any || q->laid_of != q->given) {
        return -1;
    }
    float px = x * q->laid_d;
    float py = y * q->laid_d;
    float slop = roundf(4.0f * q->laid_d);
    int lit = q_lit_index(q);
    for (float grow = 0.0f; grow <= slop; grow += slop) {
        for (int k = -1; k < q->count; k++) {
            int i = k < 0 ? lit : q->count - 1 - k;
            if (i < 0 || (k >= 0 && i == lit) || !q->pins[i].shown) {
                continue;
            }
            umber_rect b = q_pin_extent(&q->pins[i]);
            if (px >= b.x - grow && px < b.x + b.w + grow && py >= b.y - grow && py < b.y + b.h + grow) {
                return i;
            }
        }
        if (slop <= 0.0f) {
            break;
        }
    }
    return -1;
}

int umber_studio_questions_mark_boxes(const umber_studio_questions *q, umber_rect *out_boxes, int most) {
    if (q == NULL || out_boxes == NULL || most <= 0) {
        return 0;
    }
    int n = q_mini(q->count, most);
    for (int i = 0; i < n; i++) {
        out_boxes[i] = q->mark_at[i];
    }
    return n;
}

int umber_studio_questions_card_boxes(umber_studio_questions *q, umber_studio_ctx *st, umber_rect *out_boxes,
                                      int most) {
    if (out_boxes == NULL || most < 2 || !q_ensure_laid_out(q, st)) {
        return -1;
    }
    int rows = q_maxi(0, q_mini(q->row_count, most - 2));
    out_boxes[0] = q->box;
    out_boxes[1] = q->control;
    for (int i = 0; i < rows; i++) {
        out_boxes[i + 2] = q->row_boxes[i];
    }
    return rows;
}

int umber_studio_questions_card_view(umber_studio_questions *q, umber_studio_ctx *st,
                                     umber_studio_question_card_view *out_view) {
    if (out_view == NULL || !q_ensure_laid_out(q, st)) {
        return -1;
    }
    *out_view = (umber_studio_question_card_view){
        .top = q->top,
        .body = q->body,
        .fits = q->fits,
        .seen_mask = (int)q->seen,
        .caret_piece = q->caret_piece,
        .caret_column = q->caret_column,
    };
    return 0;
}

void umber_studio_questions_draw_marks(umber_studio_questions *q, umber_studio_ctx *st,
                                       const umber_studio_canvas_ops *ops, int frame_w, int frame_h, float density) {
    q_measures m;
    if (q == NULL || ops == NULL || q->count == 0 || !q_measure(st, frame_w, frame_h, density, &m)) {
        return;
    }
    q->marks_density = m.d;
    int lit = q_lit_index(q);
    q->lit_box = (umber_rect){0.0f, 0.0f, 0.0f, 0.0f};
    q_lay_pins(q, &m);
    if (lit >= 0) {
        q_draw_pointed(q, ops, &m, lit);
        char label[24];
        q_pin p = q_lay_pin(q, &m, lit, label);
        umber_rect seen = q_spanning(q_pin_extent(&p), q_joined_to(q, &m, lit, &p, NULL));
        q->lit_box = (umber_rect){seen.x / m.d, seen.y / m.d, seen.w / m.d, seen.h / m.d};
    }
    for (int i = 0; i < q->count; i++) {
        if (i != lit && q_pin_shown(q, i)) {
            q_draw_pin(q, ops, &m, i);
        }
    }
    if (lit >= 0 && lit != q->open_index) {
        q_draw_pin(q, ops, &m, lit);
    }
}

void umber_studio_questions_draw_card(umber_studio_questions *q, umber_studio_ctx *st,
                                      const umber_studio_canvas_ops *ops, int frame_w, int frame_h, float density) {
    q_measures m;
    if (q == NULL || ops == NULL || !q->card_open || !q_measure(st, frame_w, frame_h, density, &m)) {
        return;
    }
    q_lay_out_card(q, &m);
    float d = m.d;
    float pad = m.pad;
    float line = m.line;
    float x = q->px;
    float y = q->py;
    float w = q->pw;
    float h = q->ph;
    umber_rect box = {x, y, w, h};
    q_shadow(ops, (umber_rect){x, y + 3.0f * d, w, h}, m.radius, 14.0f * d, q_rgba(0, 0, 0, 110));
    if (q->open_index >= 0 && q->open_index < q->count) {
        char label[24];
        q_pin p = q_lay_pin(q, &m, q->open_index, label);
        float out = 0.0f;
        umber_rect to = q_joined_to(q, &m, q->open_index, &p, &out);
        q_draw_leader(ops, &m, (umber_rect){to.x - out, to.y - out, to.w + 2.0f * out, to.h + 2.0f * out}, box, p.tip_x,
                      p.bubble.y + p.bubble.h * 0.5f);
        q_draw_pin(q, ops, &m, q->open_index);
    }
    q_fill(ops, box, m.radius, q_rgba(20, 22, 27, 255));
    q_border(ops, box, q_maxf(2.0f, roundf(2.0f * d)), m.radius, q_rgba(0, 200, 255, 255));
    umber_rect control = {q->control.x * d, q->control.y * d, q->control.w * d, q->control.h * d};
    if (control.w > 0.0f) {
        q_fill(ops, control, roundf(6.0f * d), q_rgba(0, 200, 255, 255));
        q_mono_text(ops, &m, m.text_px, 700, control.x + roundf(10.0f * d), control.y, control.h,
                    q_rgba(16, 18, 22, 255), q->answer, -1);
    }
    if (q->line_count > 0 && q->lines[0][0] != '\0') {
        float end = control.w > 0.0f ? control.x - roundf(8.0f * d) : x + w - pad;
        int room = q_maxi(1, (int)((end - x - pad) / m.advance));
        int length = (int)umber_studio_over_prefix(q->lines[0], room, 0);
        q_mono_text(ops, &m, m.text_px, 700, x + pad, y + pad, m.head, q_rgba(0, 200, 255, 255), q->lines[0], length);
    }
    q_fill(ops, (umber_rect){x + pad, y + pad + m.head + floorf(m.gap * 0.5f) - m.hair, w - 2.0f * pad, m.hair}, 0.0f,
           q_rgba(255, 255, 255, 24));
    int32_t cclip[4] = {(int32_t)box.x + 1, (int32_t)box.y + 1, (int32_t)box.w - 2, (int32_t)box.h - 2};
    q_clip(ops, cclip);
    float top = y + pad + m.head + m.gap;
    for (int shown = 0; shown < q->fits + q->foot; shown++) {
        int i = shown < q->fits ? q->top + shown : q->body + shown - q->fits;
        if (i >= q->piece_count || (shown < q->fits && i >= q->body)) {
            continue;
        }
        const q_piece *p = &q->pieces[i];
        float ly = top + (float)shown * line;
        bool lit = p->row >= 0 && p->row == q->chosen;
        if (lit) {
            bool first = shown == 0 || shown == q->fits || i == 0 || q->pieces[i - 1].row != p->row;
            int span = 1;
            while (first && shown + span < q->fits && i + span < q->body && q->pieces[i + span].row == p->row) {
                span++;
            }
            if (first) {
                float half_pad = roundf(pad * 0.5f);
                q_fill(ops, (umber_rect){x + half_pad, ly, w - 2.0f * half_pad, (float)span * line}, roundf(5.0f * d),
                       q_rgba(230, 25, 140, 255));
            }
        }
        uint32_t col = (lit || p->tone == 0) ? q_rgba(240, 240, 240, 255)
                                             : (p->tone == 1 ? q_rgba(168, 174, 184, 255) : q_rgba(0, 200, 255, 255));
        char run[4 * UMBER_STUDIO_QUESTION_COLUMNS + 8];
        int indent = q_mini(p->indent, UMBER_STUDIO_QUESTION_COLUMNS);
        int length = q_mini(p->length, (int)sizeof run - 1 - indent);
        memset(run, ' ', (size_t)indent);
        memcpy(run + indent, p->text, (size_t)length);
        run[indent + length] = '\0';
        q_mono_text(ops, &m, m.text_px, 400, x + pad, ly, line, col, run, indent + length);
        if (i == q->caret_piece && q->caret_column >= 0) {
            float cw = q_maxf(2.0f, roundf(2.0f * d));
            float ch = roundf(1.25f * (float)m.text_px);
            float cx = roundf(x + pad) + floorf((float)q->caret_column * m.advance) - floorf(cw * 0.5f);
            float cy = ly + floorf((line - ch) * 0.5f);
            q_fill(ops, (umber_rect){cx - m.hair, cy - m.hair, cw + 2.0f * m.hair, ch + 2.0f * m.hair}, 0.0f,
                   q_rgba(16, 18, 22, 255));
            q_fill(ops, (umber_rect){cx, cy, cw, ch}, 0.0f, q_rgba(255, 230, 0, 255));
        }
    }
    if (q->body > q->fits) {
        float track = (float)q->fits * line;
        float thumb = q_maxf(2.0f * line / 3.0f, track * (float)q->fits / (float)q->body);
        float at = roundf((track - thumb) * (float)q->top / (float)(q->body - q->fits));
        float across = roundf(3.0f * d);
        float half_pad = roundf(pad * 0.5f);
        q_fill(ops,
               (umber_rect){x + w - half_pad + floorf((half_pad - across) * 0.5f) - across * 0.5f, top + at, across,
                            roundf(thumb)},
               across * 0.5f, q_rgba(0, 200, 255, 255));
    }
    q_clip(ops, NULL);
    q->card_drawn = true;
}
