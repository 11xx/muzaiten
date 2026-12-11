/* Spatial node-anchored pin annotations, UAX #29 grapheme segmentation, multi-line soft-wrap
 * field editor, edge tabs with spread() de-overlap, orthogonal leaders, and JSON persistence. */
#include "studio_pins.h"
#include "studio_internal.h"

#include <ctype.h>
#include <errno.h>

typedef enum pin_way {
    PIN_WAY_DOWN = 0,
    PIN_WAY_UP = 1,
    PIN_WAY_LEFT = 2,
    PIN_WAY_RIGHT = 3,
} pin_way;

typedef struct pin_laid {
    int shown;
    int edge;
    umber_rect badge;
    umber_rect extent;
    umber_rect view;
    float dot_x, dot_y;
    pin_way way;
    char label[24];
} pin_laid;

struct umber_studio_pins {
    umber_studio_pin items[UMBER_STUDIO_MAX_PINS];
    int count;
    int next_number;
    int open_index;
    int pending_shot_index;
    int armed;
    char banner[256];

    umber_studio_pin_field draft;
    int card_top;
    int card_fits;
    int card_cols;
    int card_wrapped;
    int card_caret_piece;
    int card_caret_col;
    int card_drawn;
    int hover_retake;
    int hover_remove;
    int drop_click_active;
    umber_rect card_box;
    umber_rect retake_box;
    umber_rect remove_box;

    pin_laid laid[UMBER_STUDIO_MAX_PINS];
    int laid_valid;
    float laid_density;
    umber_rect laid_canvas;

    int drag_index;
    int drag_active;
    float drag_start_x, drag_start_y;
    float drag_orig_x, drag_orig_y;
    float drag_orig_u, drag_orig_v;
};

/* UAX #29 extended grapheme cluster and editor word boundaries via public <umber.h> API. */
size_t umber_studio_grapheme_breaks(const char *utf8, size_t len, size_t *out_breaks, size_t cap) {
    if (out_breaks != NULL && cap > 0) {
        out_breaks[0] = 0;
    }
    size_t count = 1;
    if (utf8 == NULL || len == 0) {
        return count;
    }
    size_t pos = 0;
    while (pos < len) {
        size_t next = umber_grapheme_next(utf8, len, pos);
        if (next <= pos) {
            next = pos + 1;
        }
        if (out_breaks != NULL && count < cap) {
            out_breaks[count] = next;
        }
        count++;
        pos = next;
    }
    return count;
}

size_t umber_studio_grapheme_next(const char *utf8, size_t len, size_t byte_off) {
    return umber_grapheme_next(utf8, len, byte_off);
}

size_t umber_studio_grapheme_prev(const char *utf8, size_t len, size_t byte_off) {
    return umber_grapheme_prev(utf8, len, byte_off);
}

size_t umber_studio_word_next(const char *utf8, size_t len, size_t byte_off) {
    return umber_word_next(utf8, len, byte_off);
}

size_t umber_studio_word_prev(const char *utf8, size_t len, size_t byte_off) {
    return umber_word_prev(utf8, len, byte_off);
}

size_t umber_studio_over_prefix(const char *utf8, int columns, int wrap) {
    if (utf8 == NULL || columns <= 0) {
        return 0;
    }
    size_t len = strlen(utf8);
    size_t pos = 0;
    size_t space = (size_t)-1;
    for (int col = 0; col < columns && pos < len && utf8[pos] != '\n'; col++) {
        if (wrap && col > columns / 2 && utf8[pos] == ' ') {
            space = pos;
        }
        size_t step = umber_studio_priv_utf8_decode_one(utf8 + pos, len - pos, NULL);
        pos += step > 0 ? step : 1;
    }
    if (wrap && pos < len && utf8[pos] != '\n' && utf8[pos] != ' ' && space != (size_t)-1) {
        pos = space;
    }
    return pos;
}

/* Editable multi-line draft field with trailing soft-wrap space retention. */
void umber_studio_field_open(umber_studio_pin_field *f, const char *utf8) {
    if (f == NULL) {
        return;
    }
    memset(f, 0, sizeof *f);
    st_strlcpy(f->text, utf8, sizeof f->text);
    f->len = strlen(f->text);
    f->caret = f->len;
}

int umber_studio_field_insert(umber_studio_pin_field *f, const char *utf8, size_t max_bytes) {
    if (f == NULL || utf8 == NULL || utf8[0] == '\0') {
        return 0;
    }
    size_t limit = max_bytes > 0 && max_bytes < sizeof f->text ? max_bytes : sizeof f->text - 1;
    if (f->caret > f->len) {
        f->caret = f->len;
    }
    size_t room = f->len < limit ? limit - f->len : 0;
    if (room == 0) {
        return 0;
    }
    size_t in_len = strlen(utf8);
    size_t keep = in_len <= room ? in_len : umber_grapheme_snap(utf8, in_len, room);
    if (keep == 0) {
        return 0;
    }
    memmove(f->text + f->caret + keep, f->text + f->caret, f->len - f->caret + 1);
    memcpy(f->text + f->caret, utf8, keep);
    f->len += keep;
    size_t after = f->caret + keep;
    size_t snap = umber_grapheme_snap(f->text, f->len, after);
    f->caret = snap < after ? umber_grapheme_next(f->text, f->len, after) : snap;
    f->has_goal = 0;
    f->trailing = 0;
    return 1;
}

int umber_studio_field_paste(umber_studio_pin_field *f, const char *utf8, size_t max_bytes) {
    if (f == NULL || utf8 == NULL) {
        return 0;
    }
    char clean[UMBER_STUDIO_PIN_TEXT_MAX];
    size_t out = 0;
    for (size_t i = 0; utf8[i] != '\0' && out + 1 < sizeof clean; i++) {
        unsigned char c = (unsigned char)utf8[i];
        if (c == '\r') {
            if (utf8[i + 1] == '\n') {
                i++;
            }
            clean[out++] = '\n';
        } else if (c >= 0x20u || c == '\n' || c == '\t') {
            clean[out++] = (char)c;
        }
    }
    clean[out] = '\0';
    return umber_studio_field_insert(f, clean, max_bytes);
}

static int field_wrap_paragraph(const char *text, const size_t *breaks, size_t first_c, size_t end_c, size_t start_off,
                                int cols, size_t *starts, size_t *ends, int count, int max_lines) {
    if (first_c == end_c) {
        if (count < max_lines) {
            if (starts != NULL) {
                starts[count] = start_off;
            }
            if (ends != NULL) {
                ends[count] = start_off;
            }
        }
        return count + 1;
    }
    size_t cur = first_c;
    size_t line_start = start_off;
    while (cur < end_c) {
        size_t rem = end_c - cur;
        if (rem <= (size_t)cols) {
            if (count < max_lines) {
                if (starts != NULL) {
                    starts[count] = line_start;
                }
                if (ends != NULL) {
                    ends[count] = breaks[end_c];
                }
            }
            return count + 1;
        }
        size_t take = (size_t)cols;
        for (size_t k = 1; k <= (size_t)cols; k++) {
            size_t b0 = breaks[cur + k - 1];
            size_t b1 = breaks[cur + k];
            if (b1 - b0 == 1 && text[b0] == ' ') {
                take = k;
            }
        }
        size_t end_off = breaks[cur + take];
        if (count < max_lines) {
            if (starts != NULL) {
                starts[count] = line_start;
            }
            if (ends != NULL) {
                ends[count] = end_off;
            }
        }
        count++;
        cur += take;
        line_start = end_off;
    }
    return count;
}

int umber_studio_field_wrap(const umber_studio_pin_field *f, int cols, size_t *starts, size_t *ends, int max_lines) {
    if (f == NULL) {
        return 0;
    }
    int c = cols > 0 ? cols : 1;
    size_t breaks[UMBER_STUDIO_PIN_TEXT_MAX + 2];
    size_t bn = umber_studio_grapheme_breaks(f->text, f->len, breaks, sizeof breaks / sizeof *breaks);
    if (bn > sizeof breaks / sizeof *breaks) {
        bn = sizeof breaks / sizeof *breaks;
    }
    size_t n_clusters = bn > 0 ? bn - 1 : 0;
    int lines = 0;
    size_t p_start_c = 0;
    size_t p_start_off = 0;
    for (size_t i = 0; i < n_clusters; i++) {
        size_t b0 = breaks[i];
        size_t b1 = breaks[i + 1];
        int is_nl =
            (b1 - b0 == 1 && f->text[b0] == '\n') || (b1 - b0 == 2 && f->text[b0] == '\r' && f->text[b0 + 1] == '\n');
        if (is_nl) {
            lines = field_wrap_paragraph(f->text, breaks, p_start_c, i, p_start_off, c, starts, ends, lines, max_lines);
            p_start_c = i + 1;
            p_start_off = b1;
        }
    }
    lines =
        field_wrap_paragraph(f->text, breaks, p_start_c, n_clusters, p_start_off, c, starts, ends, lines, max_lines);
    return lines;
}

enum { PIN_MAX_WRAP_LINES = UMBER_STUDIO_PIN_TEXT_MAX + 1 };

void umber_studio_field_caret_pos(const umber_studio_pin_field *f, int cols, int *out_row, int *out_col) {
    if (f == NULL) {
        return;
    }
    size_t starts[PIN_MAX_WRAP_LINES];
    size_t ends[PIN_MAX_WRAP_LINES];
    int n = umber_studio_field_wrap(f, cols, starts, ends, PIN_MAX_WRAP_LINES);
    if (n > PIN_MAX_WRAP_LINES) {
        n = PIN_MAX_WRAP_LINES;
    }
    size_t caret = f->caret <= f->len ? f->caret : f->len;
    int at = 0;
    for (int i = 0; i < n; i++) {
        if (starts[i] <= caret) {
            at = i;
        }
    }
    int row = at;
    if (f->trailing && at > 0 && starts[at] == caret && ends[at - 1] == caret) {
        row = at - 1;
    }
    int col = 0;
    if (row >= 0 && row < n && caret > starts[row]) {
        size_t bn = umber_studio_grapheme_breaks(f->text + starts[row], caret - starts[row], NULL, 0);
        col = bn > 0 ? (int)(bn - 1) : 0;
    }
    if (out_row != NULL) {
        *out_row = row;
    }
    if (out_col != NULL) {
        *out_col = col;
    }
}

static void field_remove_range(umber_studio_pin_field *f, size_t a, size_t b) {
    if (a >= b || b > f->len) {
        return;
    }
    memmove(f->text + a, f->text + b, f->len - b + 1);
    f->len -= (b - a);
    size_t snap = umber_grapheme_snap(f->text, f->len, a);
    f->caret = snap < a ? umber_grapheme_next(f->text, f->len, a) : snap;
    f->has_goal = 0;
    f->trailing = 0;
}

static void field_move_vertical(umber_studio_pin_field *f, int cols, int by) {
    size_t starts[PIN_MAX_WRAP_LINES];
    size_t ends[PIN_MAX_WRAP_LINES];
    int n = umber_studio_field_wrap(f, cols, starts, ends, PIN_MAX_WRAP_LINES);
    if (n <= 0) {
        return;
    }
    if (n > PIN_MAX_WRAP_LINES) {
        n = PIN_MAX_WRAP_LINES;
    }
    int row = 0;
    int col = 0;
    umber_studio_field_caret_pos(f, cols, &row, &col);
    int wanted = f->has_goal ? f->goal_col : col;
    if (wanted < 0) {
        wanted = 0;
    }
    if (row + by < 0 || row + by >= n) {
        f->has_goal = 1;
        f->goal_col = wanted;
        return;
    }
    int target = row + by;
    size_t a = starts[target];
    size_t b = ends[target];
    size_t breaks[UMBER_STUDIO_PIN_TEXT_MAX + 2];
    size_t bn = umber_studio_grapheme_breaks(f->text + a, b - a, breaks, sizeof breaks / sizeof *breaks);
    if (bn > sizeof breaks / sizeof *breaks) {
        bn = sizeof breaks / sizeof *breaks;
    }
    size_t pick = (size_t)wanted < bn ? (size_t)wanted : (bn > 0 ? bn - 1 : 0);
    size_t at = a + (bn > 0 ? breaks[pick] : 0);
    f->caret = at;
    f->trailing = (at == b && b > a) ? 1 : 0;
    f->has_goal = 1;
    f->goal_col = wanted;
}

int umber_studio_field_edit(umber_studio_pin_field *f, int cols, int op) {
    if (f == NULL) {
        return 0;
    }
    if (f->caret > f->len) {
        f->caret = f->len;
    }
    switch (op) {
    case UMBER_STUDIO_EDIT_LEFT:
        f->caret = umber_studio_grapheme_prev(f->text, f->len, f->caret);
        f->has_goal = 0;
        f->trailing = 0;
        return 1;
    case UMBER_STUDIO_EDIT_RIGHT:
        f->caret = umber_studio_grapheme_next(f->text, f->len, f->caret);
        f->has_goal = 0;
        f->trailing = 0;
        return 1;
    case UMBER_STUDIO_EDIT_WORD_LEFT:
        f->caret = umber_studio_word_prev(f->text, f->len, f->caret);
        f->has_goal = 0;
        f->trailing = 0;
        return 1;
    case UMBER_STUDIO_EDIT_WORD_RIGHT:
        f->caret = umber_studio_word_next(f->text, f->len, f->caret);
        f->has_goal = 0;
        f->trailing = 0;
        return 1;
    case UMBER_STUDIO_EDIT_HOME:
    case UMBER_STUDIO_EDIT_END: {
        size_t starts[PIN_MAX_WRAP_LINES];
        size_t ends[PIN_MAX_WRAP_LINES];
        int n = umber_studio_field_wrap(f, cols, starts, ends, PIN_MAX_WRAP_LINES);
        int row = 0;
        umber_studio_field_caret_pos(f, cols, &row, NULL);
        if (row >= 0 && row < n && row < PIN_MAX_WRAP_LINES) {
            f->caret = op == UMBER_STUDIO_EDIT_HOME ? starts[row] : ends[row];
        }
        f->has_goal = 0;
        f->trailing = op == UMBER_STUDIO_EDIT_END ? 1 : 0;
        return 1;
    }
    case UMBER_STUDIO_EDIT_UP:
        field_move_vertical(f, cols, -1);
        return 1;
    case UMBER_STUDIO_EDIT_DOWN:
        field_move_vertical(f, cols, 1);
        return 1;
    case UMBER_STUDIO_EDIT_BACKSPACE: {
        size_t prev = umber_studio_grapheme_prev(f->text, f->len, f->caret);
        field_remove_range(f, prev, f->caret);
        return 1;
    }
    case UMBER_STUDIO_EDIT_DELETE: {
        size_t next = umber_studio_grapheme_next(f->text, f->len, f->caret);
        field_remove_range(f, f->caret, next);
        return 1;
    }
    case UMBER_STUDIO_EDIT_NEWLINE:
        return umber_studio_field_insert(f, "\n", 0);
    default:
        return 0;
    }
}

size_t umber_studio_field_display_line(const char *utf8, size_t len, char *out, size_t cap) {
    if (out == NULL || cap == 0) {
        return 0;
    }
    size_t breaks[UMBER_STUDIO_PIN_TEXT_MAX + 2];
    size_t bn = umber_studio_grapheme_breaks(utf8, len, breaks, sizeof breaks / sizeof *breaks);
    if (bn > sizeof breaks / sizeof *breaks) {
        bn = sizeof breaks / sizeof *breaks;
    }
    size_t w = 0;
    for (size_t i = 0; i + 1 < bn; i++) {
        size_t b0 = breaks[i];
        size_t b1 = breaks[i + 1];
        size_t clen = b1 - b0;
        uint32_t cp = 0;
        size_t first_len = umber_studio_priv_utf8_decode_one(utf8 + b0, clen, &cp);
        int supported = first_len == clen &&
                        ((cp >= 0x20u && cp <= 0x7Eu) || (cp >= 0xA0u && cp <= 0x17Fu) || cp == 0x25A1u || cp == '\n');
        const char *src = supported ? (utf8 + b0) : "\xe2\x96\xa1";
        size_t slen = supported ? clen : 3;
        if (w + slen < cap) {
            memcpy(out + w, src, slen);
        }
        w += slen;
    }
    out[w < cap ? w : cap - 1] = '\0';
    return w;
}

/* Pins context lifecycle and state management. */
umber_studio_pins *umber_studio_pins_open(void) {
    umber_studio_pins *p = calloc(1, sizeof *p);
    if (p == NULL) {
        return NULL;
    }
    p->next_number = 1;
    p->open_index = -1;
    p->pending_shot_index = -1;
    p->drag_index = -1;
    p->card_cols = UMBER_STUDIO_PIN_COLUMNS;
    p->laid_density = 1.0f;
    return p;
}

void umber_studio_pins_close(umber_studio_pins *p) {
    free(p);
}

void umber_studio_pins_reset(umber_studio_pins *p) {
    if (p == NULL) {
        return;
    }
    memset(p, 0, sizeof *p);
    p->next_number = 1;
    p->open_index = -1;
    p->pending_shot_index = -1;
    p->drag_index = -1;
    p->card_cols = UMBER_STUDIO_PIN_COLUMNS;
    p->laid_density = 1.0f;
}

void umber_studio_pins_set_armed(umber_studio_pins *p, int armed) {
    if (p != NULL) {
        p->armed = armed != 0;
    }
}

int umber_studio_pins_armed(const umber_studio_pins *p) {
    return p != NULL && p->armed ? 1 : 0;
}

void umber_studio_pins_set_banner(umber_studio_pins *p, const char *banner) {
    if (p != NULL) {
        st_strlcpy(p->banner, banner, sizeof p->banner);
    }
}

int umber_studio_pins_count(const umber_studio_pins *p) {
    return p != NULL ? p->count : 0;
}

const umber_studio_pin *umber_studio_pins_get(const umber_studio_pins *p, int index) {
    if (p == NULL || index < 0 || index >= p->count) {
        return NULL;
    }
    return &p->items[index];
}

int umber_studio_pins_open_index(const umber_studio_pins *p) {
    return p != NULL ? p->open_index : -1;
}

static void pins_clear_card_state(umber_studio_pins *p) {
    p->card_drawn = 0;
    p->hover_retake = 0;
    p->hover_remove = 0;
    p->card_box = (umber_rect){0};
    p->retake_box = (umber_rect){0};
    p->remove_box = (umber_rect){0};
}

int umber_studio_pins_set_open(umber_studio_pins *p, int index) {
    if (p == NULL) {
        return 0;
    }
    if (index < 0 || index >= p->count) {
        p->open_index = -1;
        pins_clear_card_state(p);
        return 1;
    }
    p->open_index = index;
    p->card_top = 0;
    pins_clear_card_state(p);
    umber_studio_field_open(&p->draft, p->items[index].text);
    return 1;
}

int umber_studio_pins_add(umber_studio_pins *p, const umber_studio_pin *desc) {
    if (p == NULL || desc == NULL || p->count >= UMBER_STUDIO_MAX_PINS) {
        return -1;
    }
    int idx = p->count++;
    p->items[idx] = *desc;
    if (p->items[idx].number <= 0) {
        p->items[idx].number = p->next_number++;
    } else if (p->items[idx].number >= p->next_number) {
        p->next_number = p->items[idx].number + 1;
    }
    p->open_index = idx;
    p->pending_shot_index = idx;
    p->card_top = 0;
    pins_clear_card_state(p);
    umber_studio_field_open(&p->draft, p->items[idx].text);
    p->laid_valid = 0;
    return idx;
}

int umber_studio_pins_remove(umber_studio_pins *p, int index) {
    if (p == NULL || index < 0 || index >= p->count) {
        return 0;
    }
    for (int i = index; i + 1 < p->count; i++) {
        p->items[i] = p->items[i + 1];
    }
    p->count--;
    if (p->open_index == index) {
        p->open_index = -1;
        pins_clear_card_state(p);
    } else if (p->open_index > index) {
        p->open_index--;
    }
    if (p->pending_shot_index == index) {
        p->pending_shot_index = -1;
    } else if (p->pending_shot_index > index) {
        p->pending_shot_index--;
    }
    p->laid_valid = 0;
    return 1;
}

int umber_studio_pins_set_resolved(umber_studio_pins *p, int index, int resolved, float x, float y, umber_rect node_box,
                                   umber_rect view_clip) {
    if (p == NULL || index < 0 || index >= p->count) {
        return 0;
    }
    umber_studio_pin *pin = &p->items[index];
    pin->resolved = resolved != 0;
    pin->resolved_x = x;
    pin->resolved_y = y;
    pin->node_box = node_box;
    pin->view_clip = view_clip;
    p->laid_valid = 0;
    return 1;
}

int umber_studio_pins_set_text(umber_studio_pins *p, int index, const char *text) {
    if (p == NULL || index < 0 || index >= p->count) {
        return 0;
    }
    st_strlcpy(p->items[index].text, text, sizeof p->items[index].text);
    if (p->open_index == index) {
        umber_studio_field_open(&p->draft, p->items[index].text);
    }
    return 1;
}

const umber_studio_pin_field *umber_studio_pins_draft(const umber_studio_pins *p) {
    return p != NULL ? &p->draft : NULL;
}

int umber_studio_pins_pending_shot(const umber_studio_pins *p) {
    return p != NULL ? p->pending_shot_index : -1;
}

int umber_studio_pins_request_retake(umber_studio_pins *p, int index) {
    if (p == NULL || index < 0 || index >= p->count) {
        return 0;
    }
    p->pending_shot_index = index;
    return 1;
}

void umber_studio_pins_complete_shot(umber_studio_pins *p, int index, const char *png_path, const char *umbf_path,
                                     int shot_w, int shot_h) {
    if (p == NULL || index < 0 || index >= p->count) {
        return;
    }
    if (png_path != NULL) {
        st_strlcpy(p->items[index].shot_png, png_path, sizeof p->items[index].shot_png);
    }
    if (umbf_path != NULL) {
        st_strlcpy(p->items[index].shot_umbf, umbf_path, sizeof p->items[index].shot_umbf);
    }
    if (shot_w > 0) {
        p->items[index].shot_w = shot_w;
    }
    if (shot_h > 0) {
        p->items[index].shot_h = shot_h;
    }
    if (p->pending_shot_index == index) {
        p->pending_shot_index = -1;
    }
}

/* Badge, edge-tab spread(), and orthogonal leader() geometry. */
static umber_rect shared_rect(umber_rect a, umber_rect b) {
    float x0 = fmaxf(a.x, b.x);
    float y0 = fmaxf(a.y, b.y);
    float x1 = fminf(a.x + a.w, b.x + b.w);
    float y1 = fminf(a.y + a.h, b.y + b.h);
    return (umber_rect){x0, y0, fmaxf(0.0f, x1 - x0), fmaxf(0.0f, y1 - y0)};
}

static int same_rect(umber_rect a, umber_rect b) {
    return fabsf(a.x - b.x) < 0.5f && fabsf(a.y - b.y) < 0.5f && fabsf(a.w - b.w) < 0.5f && fabsf(a.h - b.h) < 0.5f;
}

static void spread_edge_tabs(umber_studio_pins *p, float d) {
    float gap = roundf(4.0f * d);
    float margin = roundf(4.0f * d);
    unsigned char done[UMBER_STUDIO_MAX_PINS] = {0};
    for (int i = 0; i < p->count; i++) {
        pin_laid *first = &p->laid[i];
        if (!first->shown || !first->edge || done[i]) {
            continue;
        }
        int along_x = first->way == PIN_WAY_UP || first->way == PIN_WAY_DOWN;
        int group[UMBER_STUDIO_MAX_PINS];
        int n = 0;
        for (int j = i; j < p->count; j++) {
            pin_laid *q = &p->laid[j];
            if (q->shown && q->edge && q->way == first->way && same_rect(q->view, first->view)) {
                done[j] = 1;
                float at = along_x ? q->badge.x : q->badge.y;
                int k = n++;
                while (k > 0 && (along_x ? p->laid[group[k - 1]].badge.x : p->laid[group[k - 1]].badge.y) > at) {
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
        float start[UMBER_STUDIO_MAX_PINS];
        float size[UMBER_STUDIO_MAX_PINS];
        for (int k = 0; k < n; k++) {
            umber_rect b = p->laid[group[k]].badge;
            start[k] = along_x ? b.x : b.y;
            size[k] = along_x ? b.w : b.h;
            if (k > 0) {
                start[k] = fmaxf(start[k], start[k - 1] + size[k - 1] + gap);
            }
        }
        if (start[n - 1] + size[n - 1] > hi) {
            start[n - 1] = hi - size[n - 1];
            for (int k = n - 2; k >= 0; k--) {
                start[k] = fminf(start[k], start[k + 1] - gap - size[k]);
            }
        }
        if (start[0] < lo) {
            float room = fmaxf(0.0f, hi - lo - size[n - 1]);
            for (int k = 0; k < n; k++) {
                float pos = lo + room * (float)k / (float)(n - 1);
                start[k] = fmaxf(lo, fminf(pos, hi - size[k]));
            }
        }
        for (int k = 0; k < n; k++) {
            pin_laid *q = &p->laid[group[k]];
            if (along_x) {
                q->badge.x = roundf(start[k]);
            } else {
                q->badge.y = roundf(start[k]);
            }
            q->dot_x = q->badge.x + q->badge.w * 0.5f;
            q->dot_y = q->badge.y + q->badge.h * 0.5f;
            q->extent = q->badge;
        }
    }
}

void umber_studio_pins_layout(umber_studio_pins *p, umber_studio_ctx *st, umber_rect canvas_rect, int frame_w,
                              int frame_h, float density) {
    if (p == NULL) {
        return;
    }
    float d = (isfinite(density) && density > 0.0f) ? density : 1.0f;
    int small_sz = (int)lroundf(11.0f * d);
    float adv = umber_studio_mono_advance(st, small_sz, 700);
    float bh = roundf(1.4f * (float)small_sz + 4.0f * d);
    float ox = roundf(canvas_rect.x * d);
    float oy = roundf(canvas_rect.y * d);
    umber_rect frame = {0.0f, 0.0f, (float)frame_w, (float)frame_h};
    float margin = roundf(4.0f * d);
    float edge_in = roundf(2.0f * d);
    float arrow_w = roundf(10.0f * d);
    for (int i = 0; i < p->count; i++) {
        pin_laid *l = &p->laid[i];
        memset(l, 0, sizeof *l);
        const umber_studio_pin *pin = &p->items[i];
        if (!pin->resolved) {
            continue;
        }
        snprintf(l->label, sizeof l->label, "%d", pin->number);
        float bw = ceilf((float)strlen(l->label) * adv) + roundf(10.0f * d);
        float px = roundf(ox + pin->resolved_x * d);
        float py = roundf(oy + pin->resolved_y * d);
        umber_rect view = frame;
        if (pin->view_clip.w > 0.0f && pin->view_clip.h > 0.0f) {
            umber_rect vc = {ox + pin->view_clip.x * d, oy + pin->view_clip.y * d, pin->view_clip.w * d,
                             pin->view_clip.h * d};
            umber_rect clipped = shared_rect(vc, frame);
            if (clipped.w > 0.0f && clipped.h > 0.0f) {
                view = clipped;
            }
        }
        l->view = view;
        l->shown = 1;
        int in_view = px >= view.x && px < view.x + view.w && py >= view.y && py < view.y + view.h;
        if (pin->node_box.w > 0.0f && pin->node_box.h > 0.0f) {
            umber_rect nb = {ox + pin->node_box.x * d, oy + pin->node_box.y * d, pin->node_box.w * d,
                             pin->node_box.h * d};
            umber_rect seen = shared_rect(nb, view);
            in_view = seen.w > 0.0f && seen.h > 0.0f;
            if (in_view) {
                px = st_clampf(seen.x, seen.x + seen.w - 1.0f, px);
                py = st_clampf(seen.y, seen.y + seen.h - 1.0f, py);
            }
        }
        if (in_view) {
            l->dot_x = px;
            l->dot_y = py;
            l->badge = (umber_rect){roundf(px + 3.0f * d), roundf(py - bh - 3.0f * d), bw, bh};
            float x0 = fminf(l->badge.x, px - 3.0f * d);
            float y0 = fminf(l->badge.y, py - 3.0f * d);
            float x1 = fmaxf(l->badge.x + l->badge.w, px + 3.0f * d);
            float y1 = fmaxf(l->badge.y + l->badge.h, py + 3.0f * d);
            l->extent = (umber_rect){x0, y0, x1 - x0, y1 - y0};
        } else {
            l->edge = 1;
            bw += arrow_w;
            if (py < view.y || py >= view.y + view.h) {
                l->way = py < view.y ? PIN_WAY_UP : PIN_WAY_DOWN;
                float bx = roundf(
                    st_clampf(view.x + margin, fmaxf(view.x + margin, view.x + view.w - margin - bw), px - bw * 0.5f));
                float by = l->way == PIN_WAY_UP ? view.y + edge_in : view.y + view.h - edge_in - bh;
                l->badge = (umber_rect){bx, by, bw, bh};
            } else {
                l->way = px < view.x ? PIN_WAY_LEFT : PIN_WAY_RIGHT;
                float by = roundf(
                    st_clampf(view.y + margin, fmaxf(view.y + margin, view.y + view.h - margin - bh), py - bh * 0.5f));
                float bx = l->way == PIN_WAY_LEFT ? view.x + edge_in : view.x + view.w - edge_in - bw;
                l->badge = (umber_rect){bx, by, bw, bh};
            }
            l->dot_x = l->badge.x + l->badge.w * 0.5f;
            l->dot_y = l->badge.y + l->badge.h * 0.5f;
            l->extent = l->badge;
        }
    }
    spread_edge_tabs(p, d);
    p->laid_valid = 1;
    p->laid_density = d;
    p->laid_canvas = canvas_rect;
}

int umber_studio_pins_badge_rect(const umber_studio_pins *p, int index, umber_rect *out_rect, int *out_is_edge) {
    if (p == NULL || !p->laid_valid || index < 0 || index >= p->count || !p->laid[index].shown) {
        return 0;
    }
    float d = p->laid_density > 0.0f ? p->laid_density : 1.0f;
    if (out_rect != NULL) {
        umber_rect b = p->laid[index].badge;
        *out_rect = (umber_rect){b.x / d, b.y / d, b.w / d, b.h / d};
    }
    if (out_is_edge != NULL) {
        *out_is_edge = p->laid[index].edge;
    }
    return 1;
}

int umber_studio_pins_hit_test(const umber_studio_pins *p, float logical_x, float logical_y) {
    if (p == NULL || !p->laid_valid || p->count == 0) {
        return -1;
    }
    float d = p->laid_density > 0.0f ? p->laid_density : 1.0f;
    float px = logical_x * d;
    float py = logical_y * d;
    float slop = roundf(4.0f * d);
    for (int pass = 0; pass < 2; pass++) {
        float grow = pass == 0 ? 0.0f : slop;
        for (int k = -1; k < p->count; k++) {
            int idx = k < 0 ? p->open_index : p->count - 1 - k;
            if (idx < 0 || idx >= p->count || (k >= 0 && idx == p->open_index) || !p->laid[idx].shown) {
                continue;
            }
            umber_rect b = p->laid[idx].extent;
            if (px >= b.x - grow && px < b.x + b.w + grow && py >= b.y - grow && py < b.y + b.h + grow) {
                return idx;
            }
        }
    }
    return -1;
}

/* Drawing: pin dots/badges, orthogonal leader(), open card, retake/remove, banner. */
static void draw_one_mark(const umber_studio_pins *p, const umber_studio_canvas_ops *ops, float d, int idx) {
    const pin_laid *l = &p->laid[idx];
    if (!l->shown) {
        return;
    }
    int is_open = idx == p->open_index;
    uint32_t fill = is_open ? st_rgba(230, 25, 140, 255) : st_rgba(255, 140, 0, 255);
    float hair = fmaxf(1.0f, roundf(d));
    if (!l->edge) {
        float dot = roundf(4.0f * d);
        float ring = dot + 2.0f * hair;
        ops->fill(ops->user, roundf(l->dot_x - ring * 0.5f), roundf(l->dot_y - ring * 0.5f), ring, ring, ring * 0.5f,
                  st_rgba(255, 255, 255, 255));
        ops->fill(ops->user, roundf(l->dot_x - ring * 0.5f) + hair, roundf(l->dot_y - ring * 0.5f) + hair, dot, dot,
                  dot * 0.5f, fill);
    }
    umber_rect b = l->badge;
    if (ops->shadow != NULL) {
        ops->shadow(ops->user, b.x, b.y + hair, b.w, b.h, b.h * 0.5f, 6.0f * d, st_rgba(0, 0, 0, 90));
    }
    ops->fill(ops->user, b.x - hair, b.y - hair, b.w + 2.0f * hair, b.h + 2.0f * hair, b.h * 0.5f + hair,
              st_rgba(255, 255, 255, 255));
    ops->fill(ops->user, b.x, b.y, b.w, b.h, b.h * 0.5f, fill);
    ops->text_mono(ops->user, b.x + roundf(5.0f * d), b.y, b.h, roundf(11.0f * d), 700, st_rgba(16, 18, 22, 255),
                   l->label, (uint32_t)strlen(l->label));
    if (l->edge) {
        float ah = roundf(3.0f * d);
        float cx = b.x + b.w - roundf(6.0f * d);
        float cy = b.y + b.h * 0.5f;
        for (float k = 0.0f; k <= ah; k += 1.0f) {
            float hw = ah - k;
            if (l->way == PIN_WAY_DOWN) {
                ops->fill(ops->user, cx - hw, cy - ah * 0.5f + k, 2.0f * hw + 1.0f, 1.0f, 0.0f,
                          st_rgba(16, 18, 22, 255));
            } else if (l->way == PIN_WAY_UP) {
                ops->fill(ops->user, cx - hw, cy + ah * 0.5f - k, 2.0f * hw + 1.0f, 1.0f, 0.0f,
                          st_rgba(16, 18, 22, 255));
            } else if (l->way == PIN_WAY_RIGHT) {
                ops->fill(ops->user, cx - ah * 0.5f + k, cy - hw, 1.0f, 2.0f * hw + 1.0f, 0.0f,
                          st_rgba(16, 18, 22, 255));
            } else {
                ops->fill(ops->user, cx + ah * 0.5f - k, cy - hw, 1.0f, 2.0f * hw + 1.0f, 0.0f,
                          st_rgba(16, 18, 22, 255));
            }
        }
    }
}

static void draw_leader(const umber_studio_canvas_ops *ops, float d, umber_rect to, umber_rect card, float ax,
                        float ay) {
    float w = fmaxf(2.0f, roundf(2.0f * d));
    float edge = fmaxf(1.0f, roundf(d));
    float inset = roundf(10.0f * d) + w;
    umber_rect runs[2];
    int count = 0;
    int right = to.x + to.w < card.x;
    int left = card.x + card.w < to.x;
    int below = to.y + to.h < card.y;
    int above = card.y + card.h < to.y;
    float lo_y = fmaxf(to.y + w, card.y + inset);
    float hi_y = fminf(to.y + to.h - w, card.y + card.h - inset);
    float lo_x = fmaxf(to.x + w, card.x + inset);
    float hi_x = fminf(to.x + to.w - w, card.x + card.w - inset);
    if ((right || left) && lo_y <= hi_y) {
        float y = roundf(st_clampf(lo_y, hi_y, ay));
        float x0 = right ? to.x + to.w : card.x + card.w;
        float x1 = right ? card.x : to.x;
        runs[count++] = (umber_rect){x0, y - w * 0.5f, x1 - x0, w};
    } else if ((below || above) && lo_x <= hi_x) {
        float x = roundf(st_clampf(lo_x, hi_x, ax));
        float y0 = below ? to.y + to.h : card.y + card.h;
        float y1 = below ? card.y : to.y;
        runs[count++] = (umber_rect){x - w * 0.5f, y0, w, y1 - y0};
    } else if (right || left) {
        float x = roundf(st_clampf(to.x + w, fmaxf(to.x + w, to.x + to.w - w), ax));
        float y = roundf(st_clampf(card.y + inset, fmaxf(card.y + inset, card.y + card.h - inset), ay));
        float y0 = y < to.y ? y - w * 0.5f : to.y + to.h;
        float y1 = y < to.y ? to.y : y + w * 0.5f;
        runs[count++] = (umber_rect){x - w * 0.5f, y0, w, y1 - y0};
        float x0 = right ? x + w * 0.5f : card.x + card.w;
        float x1 = right ? card.x : x - w * 0.5f;
        runs[count++] = (umber_rect){x0, y - w * 0.5f, x1 - x0, w};
    } else {
        return;
    }
    for (int k = 0; k < count; k++) {
        if (runs[k].w <= 0.0f || runs[k].h <= 0.0f) {
            continue;
        }
        int across = fabsf(runs[k].h - w) < 0.5f;
        if (across) {
            ops->fill(ops->user, runs[k].x, runs[k].y - edge, runs[k].w, runs[k].h + 2.0f * edge, 0.0f,
                      st_rgba(20, 20, 28, 255));
        } else {
            ops->fill(ops->user, runs[k].x - edge, runs[k].y, runs[k].w + 2.0f * edge, runs[k].h, 0.0f,
                      st_rgba(20, 20, 28, 255));
        }
    }
    for (int k = 0; k < count; k++) {
        if (runs[k].w > 0.0f && runs[k].h > 0.0f) {
            ops->fill(ops->user, runs[k].x, runs[k].y, runs[k].w, runs[k].h, 0.0f, st_rgba(255, 140, 0, 255));
        }
    }
}

void umber_studio_pins_draw_marks(umber_studio_pins *p, umber_studio_ctx *st, const umber_studio_canvas_ops *ops,
                                  umber_rect canvas_rect, int frame_w, int frame_h, float density) {
    if (p == NULL || ops == NULL || p->count == 0) {
        return;
    }
    umber_studio_pins_layout(p, st, canvas_rect, frame_w, frame_h, density);
    float d = p->laid_density;
    for (int i = 0; i < p->count; i++) {
        if (i != p->open_index) {
            draw_one_mark(p, ops, d, i);
        }
    }
    if (p->open_index >= 0 && p->open_index < p->count) {
        draw_one_mark(p, ops, d, p->open_index);
    }
}

static umber_rect place_open_card(const pin_laid *l, float w, float h, float line, int frame_w, int frame_h, float d) {
    float px = l->dot_x;
    float py = l->dot_y;
    float gap = 12.0f * d;
    float right = fmaxf(gap, l->badge.x + l->badge.w - px + 6.0f * d);
    float left = fmaxf(gap, px - l->badge.x + 6.0f * d);
    float above = fmaxf(gap, py - l->badge.y + 6.0f * d);
    float below = fmaxf(gap, l->badge.y + l->badge.h - py + 6.0f * d);
    float x = 0.0f;
    float y = 0.0f;
    if (px + right + w <= (float)frame_w || px - left - w >= 0.0f) {
        x = px + right + w <= (float)frame_w ? px + right : px - left - w;
        y = fmaxf(0.0f, fminf(py - 2.0f * line, (float)frame_h - h));
    } else {
        x = fmaxf(0.0f, fminf(px - w * 0.5f, (float)frame_w - w));
        y = py + below + h <= (float)frame_h ? py + below
            : py - above - h >= 0.0f         ? py - above - h
                                             : fmaxf(0.0f, (float)frame_h - h);
    }
    return (umber_rect){roundf(x), roundf(y), w, h};
}

static void draw_retake_icon(const umber_studio_canvas_ops *ops, umber_rect b, float d, int hover) {
    float r = roundf(6.0f * d);
    float stroke = fmaxf(1.0f, roundf(1.5f * d));
    ops->fill(ops->user, b.x, b.y, b.w, b.h, r, hover ? st_rgba(72, 76, 86, 255) : st_rgba(40, 44, 52, 255));
    umber_rect body = {roundf(b.x + b.w * 0.2f), roundf(b.y + b.h * 0.34f), roundf(b.w * 0.6f), roundf(b.h * 0.42f)};
    ops->border(ops->user, body.x, body.y, body.w, body.h, stroke, roundf(2.0f * d), st_rgba(240, 240, 240, 255));
    float lens = roundf(b.h * 0.2f);
    ops->fill(ops->user, roundf(b.x + (b.w - lens) * 0.5f), roundf(body.y + (body.h - lens) * 0.5f), lens, lens,
              lens * 0.5f, st_rgba(240, 240, 240, 255));
    float bump_h = roundf(b.h * 0.08f);
    ops->fill(ops->user, roundf(b.x + b.w * 0.3f), body.y - bump_h, roundf(b.w * 0.18f), bump_h + stroke, roundf(d),
              st_rgba(240, 240, 240, 255));
}

static void draw_retake_tooltip(const umber_studio_canvas_ops *ops, umber_rect retake, int frame_w, int frame_h,
                                float d, float hair, int text_sz, float adv, float line, float inset) {
    if (frame_w <= 0 || frame_h <= 0) {
        return;
    }
    const char *tip = "Retake screenshot";
    size_t tlen = strlen(tip);
    float avail_w = (float)frame_w - 2.0f * inset;
    if (adv > 0.0f && avail_w > 0.0f) {
        int max_chars = (int)floorf(avail_w / adv);
        if (max_chars < 1) {
            max_chars = 1;
        }
        tlen = umber_studio_over_prefix(tip, max_chars, 0);
    } else {
        tlen = 0;
    }
    float tw = fminf((float)frame_w, ceilf((float)tlen * adv) + 2.0f * inset);
    float th = fminf((float)frame_h, line + roundf(8.0f * d));
    float max_x = fmaxf(0.0f, (float)frame_w - tw);
    float tx = roundf(st_clampf(0.0f, max_x, retake.x + retake.w - tw));
    float ty = retake.y + retake.h + roundf(4.0f * d);
    if (ty + th > (float)frame_h) {
        float above = retake.y - roundf(4.0f * d) - th;
        ty = above >= 0.0f ? above : roundf(st_clampf(0.0f, fmaxf(0.0f, (float)frame_h - th), ty));
    }
    if (ops->shadow != NULL) {
        ops->shadow(ops->user, tx, ty + hair, tw, th, roundf(6.0f * d), 8.0f * d, st_rgba(0, 0, 0, 100));
    }
    ops->fill(ops->user, tx, ty, tw, th, roundf(6.0f * d), st_rgba(240, 240, 240, 250));
    if (tlen > 0) {
        ops->text_mono(ops->user, tx + inset, ty, th, (float)text_sz, 400, st_rgba(16, 18, 22, 255), tip,
                       (uint32_t)tlen);
    }
}

static void pins_clamp_card_scroll(umber_studio_pins *p, int n, int c_row, int c_col) {
    p->card_wrapped = n;
    p->card_caret_piece = c_row;
    p->card_caret_col = c_col;
    if (p->card_fits <= 0) {
        return;
    }
    if (c_row >= 0) {
        if (c_row < p->card_top) {
            p->card_top = c_row;
        }
        if (c_row >= p->card_top + p->card_fits) {
            p->card_top = c_row - p->card_fits + 1;
        }
    }
    if (p->card_top > n - p->card_fits) {
        p->card_top = n - p->card_fits;
    }
    if (p->card_top < 0) {
        p->card_top = 0;
    }
}

static void pins_sync_card_scroll(umber_studio_pins *p) {
    if (p == NULL || p->open_index < 0 || !p->card_drawn) {
        return;
    }
    int cols = p->card_cols > 0 ? p->card_cols : UMBER_STUDIO_PIN_COLUMNS;
    int n = umber_studio_field_wrap(&p->draft, cols, NULL, NULL, PIN_MAX_WRAP_LINES);
    if (n > PIN_MAX_WRAP_LINES) {
        n = PIN_MAX_WRAP_LINES;
    }
    int c_row = 0;
    int c_col = 0;
    umber_studio_field_caret_pos(&p->draft, cols, &c_row, &c_col);
    pins_clamp_card_scroll(p, n, c_row, c_col);
}

static void draw_card_body(umber_studio_pins *p, umber_studio_ctx *st, const umber_studio_canvas_ops *ops,
                           umber_rect box, float d, int text_sz, float adv, float line, float pad, float head,
                           float gap, int cols) {
    size_t starts[PIN_MAX_WRAP_LINES];
    size_t ends[PIN_MAX_WRAP_LINES];
    int n = umber_studio_field_wrap(&p->draft, cols, starts, ends, PIN_MAX_WRAP_LINES);
    if (n > PIN_MAX_WRAP_LINES) {
        n = PIN_MAX_WRAP_LINES;
    }
    int c_row = 0;
    int c_col = 0;
    umber_studio_field_caret_pos(&p->draft, cols, &c_row, &c_col);
    float top_y = box.y + pad + head + gap;
    float max_body_h = box.y + box.h - top_y;
    if (!(line > 0.0f) || box.w <= 2.0f * pad || max_body_h < line) {
        p->card_fits = 0;
    } else {
        float padded_h = box.h - 2.0f * pad - head - gap;
        p->card_fits = padded_h >= line ? (int)floorf(padded_h / line) : 1;
    }
    pins_clamp_card_scroll(p, n, c_row, c_col);
    int32_t cclip[4] = {(int32_t)floorf(box.x), (int32_t)floorf(box.y), (int32_t)ceilf(box.w), (int32_t)ceilf(box.h)};
    if (ops->clip != NULL) {
        ops->clip(ops->user, cclip);
    }
    for (int i = p->card_top; i < n && i < p->card_top + p->card_fits; i++) {
        float ly = top_y + (float)(i - p->card_top) * line;
        if (ly + line > box.y + box.h) {
            break;
        }
        char disp[256];
        size_t dlen =
            umber_studio_field_display_line(p->draft.text + starts[i], ends[i] - starts[i], disp, sizeof disp);
        if (dlen > 0) {
            ops->text_mono(ops->user, box.x + pad, ly, line, (float)text_sz, 400, st_rgba(240, 240, 240, 255), disp,
                           (uint32_t)(dlen < sizeof disp ? dlen : sizeof disp - 1));
        }
        if (i == c_row) {
            float cx = roundf(box.x + pad + (float)c_col * adv);
            ops->fill(ops->user, cx, ly + roundf(1.0f * d), fmaxf(2.0f, roundf(2.0f * d)), line - roundf(2.0f * d),
                      0.0f, st_rgba(255, 224, 72, 255));
        }
    }
    if (ops->clip != NULL) {
        ops->clip(ops->user, NULL);
    }
    (void)st;
}

static void draw_armed_banner(umber_studio_pins *p, umber_studio_ctx *st, const umber_studio_canvas_ops *ops,
                              int frame_w, float d, int text_sz, float adv, float line) {
    const char *msg = p->banner[0] != '\0' ? p->banner : (p->armed ? "Pin mode active - click to drop pin" : "");
    if (msg[0] == '\0') {
        return;
    }
    float inset = roundf(14.0f * d);
    float margin = roundf(8.0f * d);
    int fits = (int)fmaxf(1.0f, ((float)frame_w - 2.0f * margin - 2.0f * inset) / adv);
    size_t len = umber_studio_over_prefix(msg, fits, 0);
    float bw = ceilf((float)len * adv) + 2.0f * inset;
    float bh = line + roundf(10.0f * d);
    float bx = roundf(((float)frame_w - bw) * 0.5f);
    if (ops->shadow != NULL) {
        ops->shadow(ops->user, bx, margin + 2.0f * d, bw, bh, bh * 0.5f, 12.0f * d, st_rgba(0, 0, 0, 110));
    }
    ops->fill(ops->user, bx, margin, bw, bh, bh * 0.5f, st_rgba(230, 25, 140, 245));
    ops->text_mono(ops->user, bx + inset, margin, bh, (float)text_sz, 700, st_rgba(255, 255, 255, 255), msg,
                   (uint32_t)len);
    (void)st;
}

void umber_studio_pins_draw_card(umber_studio_pins *p, umber_studio_ctx *st, const umber_studio_canvas_ops *ops,
                                 umber_rect canvas_rect, int frame_w, int frame_h, float density) {
    if (p == NULL || ops == NULL) {
        return;
    }
    float d = (isfinite(density) && density > 0.0f) ? density : 1.0f;
    if (!p->laid_valid) {
        umber_studio_pins_layout(p, st, canvas_rect, frame_w, frame_h, d);
    }
    int text_sz = (int)lroundf(13.0f * d);
    float adv = umber_studio_mono_advance(st, text_sz, 400);
    float line = roundf(1.4f * (float)text_sz);
    float pad = roundf(12.0f * d);
    float head = line + roundf(8.0f * d);
    float gap = roundf(6.0f * d);
    float hair = fmaxf(1.0f, roundf(d));
    if (p->open_index >= 0 && p->open_index < p->count && p->laid[p->open_index].shown) {
        int cols = UMBER_STUDIO_PIN_COLUMNS;
        float cw = fminf((float)frame_w, ceilf((float)cols * adv) + 2.0f * pad);
        int eff_cols = (int)fmaxf(8.0f, (cw - 2.0f * pad) / adv);
        p->card_cols = eff_cols;
        int n = umber_studio_field_wrap(&p->draft, eff_cols, NULL, NULL, PIN_MAX_WRAP_LINES);
        float ch = fminf(pad + head + gap + (float)(n > 1 ? n : 1) * line + pad, (float)frame_h);
        umber_rect box = place_open_card(&p->laid[p->open_index], cw, ch, line, frame_w, frame_h, d);
        if (ops->shadow != NULL) {
            ops->shadow(ops->user, box.x, box.y + 4.0f * d, box.w, box.h, roundf(10.0f * d), 18.0f * d,
                        st_rgba(0, 0, 0, 145));
        }
        draw_leader(ops, d, p->laid[p->open_index].extent, box, p->laid[p->open_index].dot_x,
                    p->laid[p->open_index].dot_y);
        /* Re-draw open pin badge OVER card shadow and UNDER card surface. */
        draw_one_mark(p, ops, d, p->open_index);
        ops->fill(ops->user, box.x, box.y, box.w, box.h, roundf(10.0f * d), st_rgba(18, 21, 27, 250));
        ops->border(ops->user, box.x, box.y, box.w, box.h, hair, roundf(10.0f * d), st_rgba(255, 140, 0, 255));
        float side = head;
        umber_rect retake = {box.x + box.w - pad - side, box.y + pad, side, side};
        draw_retake_icon(ops, retake, d, p->hover_retake);
        float inset = roundf(10.0f * d);
        float rem_w = ceilf(6.0f * adv) + 2.0f * inset;
        umber_rect rem = {retake.x - roundf(6.0f * d) - rem_w, box.y + pad, rem_w, side};
        if (p->hover_remove) {
            ops->fill(ops->user, rem.x, rem.y, rem.w, rem.h, roundf(6.0f * d), st_rgba(68, 42, 24, 255));
        }
        ops->border(ops->user, rem.x, rem.y, rem.w, rem.h, hair, roundf(6.0f * d), st_rgba(255, 140, 0, 255));
        ops->text_mono(ops->user, rem.x + inset, rem.y, rem.h, (float)text_sz, 400, st_rgba(240, 240, 240, 255),
                       "Remove", 6);
        char title[160];
        snprintf(title, sizeof title, "#%d %s", p->items[p->open_index].number, p->items[p->open_index].node_label);
        int room = (int)fmaxf(1.0f, (rem.x - roundf(8.0f * d) - box.x - pad) / adv);
        size_t tlen = umber_studio_over_prefix(title, room, 0);
        ops->text_mono(ops->user, box.x + pad, box.y + pad, head, (float)text_sz, 700, st_rgba(255, 140, 0, 255), title,
                       (uint32_t)tlen);
        ops->fill(ops->user, box.x + pad, box.y + pad + head + floorf(gap * 0.5f) - hair, box.w - 2.0f * pad, hair,
                  0.0f, st_rgba(255, 255, 255, 24));
        draw_card_body(p, st, ops, box, d, text_sz, adv, line, pad, head, gap, eff_cols);
        if (p->hover_retake) {
            draw_retake_tooltip(ops, retake, frame_w, frame_h, d, hair, text_sz, adv, line, inset);
        }
        p->card_box = (umber_rect){box.x / d, box.y / d, box.w / d, box.h / d};
        p->retake_box = (umber_rect){retake.x / d, retake.y / d, retake.w / d, retake.h / d};
        p->remove_box = (umber_rect){rem.x / d, rem.y / d, rem.w / d, rem.h / d};
        p->card_drawn = 1;
    } else {
        pins_clear_card_state(p);
    }
    draw_armed_banner(p, st, ops, frame_w, d, text_sz, adv, line);
}

int umber_studio_pins_card_view(const umber_studio_pins *p, umber_studio_pin_card_view *out) {
    if (p == NULL || p->open_index < 0 || !p->card_drawn) {
        return 0;
    }
    if (out != NULL) {
        *out = (umber_studio_pin_card_view){
            .top = p->card_top,
            .wrapped_count = p->card_wrapped,
            .fits = p->card_fits,
            .caret_piece = p->card_caret_piece,
            .caret_col = p->card_caret_col,
            .caret_visible = (p->card_fits > 0 && p->card_caret_piece >= p->card_top &&
                              p->card_caret_piece < p->card_top + p->card_fits)
                                 ? 1
                                 : 0,
            .card_box = p->card_box,
            .retake_box = p->retake_box,
            .remove_box = p->remove_box,
            .hover_retake = p->hover_retake,
            .hover_remove = p->hover_remove,
        };
    }
    return 1;
}

int umber_studio_pins_dragging(const umber_studio_pins *p) {
    return p != NULL && p->drag_active ? 1 : 0;
}

void umber_studio_pins_focus_lost(umber_studio_pins *p) {
    if (p == NULL) {
        return;
    }
    if (p->drag_index >= 0 && p->drag_index < p->count) {
        p->items[p->drag_index].resolved_x = p->drag_orig_x;
        p->items[p->drag_index].resolved_y = p->drag_orig_y;
        p->items[p->drag_index].u = p->drag_orig_u;
        p->items[p->drag_index].v = p->drag_orig_v;
        p->laid_valid = 0;
    }
    p->drag_index = -1;
    p->drag_active = 0;
    p->drop_click_active = 0;
    p->hover_retake = 0;
    p->hover_remove = 0;
}

static int pins_pointer_move(umber_studio_pins *p, float logical_x, float logical_y) {
    int next_retake = p->card_drawn && umber_rect_contains_pixel(p->retake_box, logical_x, logical_y);
    int next_remove = p->card_drawn && umber_rect_contains_pixel(p->remove_box, logical_x, logical_y);
    int hover_changed = next_retake != p->hover_retake || next_remove != p->hover_remove;
    p->hover_retake = next_retake;
    p->hover_remove = next_remove;
    if (p->drop_click_active) {
        return UMBER_STUDIO_PIN_EV_CONSUMED;
    }
    if (p->drag_index >= 0 && p->drag_index < p->count) {
        float dx = logical_x - p->drag_start_x;
        float dy = logical_y - p->drag_start_y;
        if (!p->drag_active && hypotf(dx, dy) > 4.0f) {
            p->drag_active = 1;
        }
        if (p->drag_active) {
            umber_studio_pin *pin = &p->items[p->drag_index];
            pin->resolved_x = p->drag_orig_x + dx;
            pin->resolved_y = p->drag_orig_y + dy;
            if (pin->node_box.w > 0.5f && pin->node_box.h > 0.5f) {
                pin->u = st_clampf(0.0f, 1.0f, (pin->resolved_x - pin->node_box.x) / pin->node_box.w);
                pin->v = st_clampf(0.0f, 1.0f, (pin->resolved_y - pin->node_box.y) / pin->node_box.h);
            }
            p->laid_valid = 0;
        }
        return UMBER_STUDIO_PIN_EV_CONSUMED;
    }
    return hover_changed ? UMBER_STUDIO_PIN_EV_CONSUMED : UMBER_STUDIO_PIN_EV_NONE;
}

static int pins_pointer_up(umber_studio_pins *p, int *out_index) {
    if (p->drop_click_active) {
        p->drop_click_active = 0;
        if (out_index != NULL && p->open_index >= 0) {
            *out_index = p->open_index;
        }
        return UMBER_STUDIO_PIN_EV_CONSUMED;
    }
    if (p->drag_index >= 0) {
        int idx = p->drag_index;
        int moved = p->drag_active;
        p->drag_index = -1;
        p->drag_active = 0;
        if (out_index != NULL) {
            *out_index = idx;
        }
        if (moved) {
            return UMBER_STUDIO_PIN_EV_MOVED;
        }
        umber_studio_pins_set_open(p, p->open_index == idx ? -1 : idx);
        return p->open_index >= 0 ? UMBER_STUDIO_PIN_EV_OPENED : UMBER_STUDIO_PIN_EV_CLOSED;
    }
    return UMBER_STUDIO_PIN_EV_NONE;
}

static int pins_pointer_down(umber_studio_pins *p, float logical_x, float logical_y, int *out_index) {
    p->drop_click_active = 0;
    if (p->open_index >= 0 && p->card_drawn) {
        if (umber_rect_contains_pixel(p->retake_box, logical_x, logical_y)) {
            int idx = p->open_index;
            umber_studio_pins_request_retake(p, idx);
            if (out_index != NULL) {
                *out_index = idx;
            }
            return UMBER_STUDIO_PIN_EV_RETAKE_REQUEST;
        }
        if (umber_rect_contains_pixel(p->remove_box, logical_x, logical_y)) {
            int idx = p->open_index;
            umber_studio_pins_remove(p, idx);
            if (out_index != NULL) {
                *out_index = idx;
            }
            return UMBER_STUDIO_PIN_EV_REMOVED;
        }
        if (umber_rect_contains_pixel(p->card_box, logical_x, logical_y)) {
            return UMBER_STUDIO_PIN_EV_CONSUMED;
        }
    }
    int hit = umber_studio_pins_hit_test(p, logical_x, logical_y);
    if (hit >= 0) {
        p->drag_index = hit;
        p->drag_active = 0;
        p->drag_start_x = logical_x;
        p->drag_start_y = logical_y;
        p->drag_orig_x = p->items[hit].resolved_x;
        p->drag_orig_y = p->items[hit].resolved_y;
        p->drag_orig_u = p->items[hit].u;
        p->drag_orig_v = p->items[hit].v;
        if (out_index != NULL) {
            *out_index = hit;
        }
        return UMBER_STUDIO_PIN_EV_CONSUMED;
    }
    if (p->armed) {
        p->drop_click_active = 1;
        p->drag_index = -1;
        p->drag_active = 0;
        return UMBER_STUDIO_PIN_EV_DROP_REQUEST;
    }
    return UMBER_STUDIO_PIN_EV_NONE;
}

int umber_studio_pins_pointer(umber_studio_pins *p, umber_studio_ctx *st, int kind, float logical_x, float logical_y,
                              int *out_index) {
    if (out_index != NULL) {
        *out_index = -1;
    }
    if (p == NULL) {
        return UMBER_STUDIO_PIN_EV_NONE;
    }
    (void)st;
    if (kind == UMBER_STUDIO_PTR_LEAVE) {
        int had_hover = p->hover_retake || p->hover_remove;
        umber_studio_pins_focus_lost(p);
        return had_hover ? UMBER_STUDIO_PIN_EV_CONSUMED : UMBER_STUDIO_PIN_EV_NONE;
    }
    if (kind == UMBER_STUDIO_PTR_MOVE) {
        return pins_pointer_move(p, logical_x, logical_y);
    }
    if (kind == UMBER_STUDIO_PTR_UP) {
        return pins_pointer_up(p, out_index);
    }
    if (kind == UMBER_STUDIO_PTR_DOWN) {
        return pins_pointer_down(p, logical_x, logical_y, out_index);
    }
    return UMBER_STUDIO_PIN_EV_NONE;
}

int umber_studio_pins_text_input(umber_studio_pins *p, const char *utf8) {
    if (p == NULL || p->open_index < 0 || utf8 == NULL || utf8[0] == '\0') {
        return UMBER_STUDIO_PIN_EV_NONE;
    }
    if (umber_studio_field_insert(&p->draft, utf8, 0)) {
        st_strlcpy(p->items[p->open_index].text, p->draft.text, sizeof p->items[p->open_index].text);
        pins_sync_card_scroll(p);
        return UMBER_STUDIO_PIN_EV_CONSUMED;
    }
    return UMBER_STUDIO_PIN_EV_NONE;
}

int umber_studio_pins_key(umber_studio_pins *p, int key_code, int mods) {
    if (p == NULL) {
        return UMBER_STUDIO_PIN_EV_NONE;
    }
    if (key_code == UMBER_STUDIO_KEY_PINS) {
        p->armed = !p->armed;
        return UMBER_STUDIO_PIN_EV_CONSUMED;
    }
    if (p->open_index < 0) {
        if (key_code == UMBER_STUDIO_KEY_ESCAPE && p->armed) {
            p->armed = 0;
            return UMBER_STUDIO_PIN_EV_CONSUMED;
        }
        return UMBER_STUDIO_PIN_EV_NONE;
    }
    int cols = p->card_cols > 0 ? p->card_cols : UMBER_STUDIO_PIN_COLUMNS;
    if (key_code == UMBER_STUDIO_KEY_ESCAPE) {
        p->open_index = -1;
        pins_clear_card_state(p);
        return UMBER_STUDIO_PIN_EV_CLOSED;
    }
    if (key_code == UMBER_STUDIO_KEY_ENTER) {
        if ((mods & UMBER_STUDIO_MOD_SHIFT) != 0) {
            umber_studio_field_edit(&p->draft, cols, UMBER_STUDIO_EDIT_NEWLINE);
            st_strlcpy(p->items[p->open_index].text, p->draft.text, sizeof p->items[p->open_index].text);
            pins_sync_card_scroll(p);
            return UMBER_STUDIO_PIN_EV_CONSUMED;
        }
        st_strlcpy(p->items[p->open_index].text, p->draft.text, sizeof p->items[p->open_index].text);
        return UMBER_STUDIO_PIN_EV_SAVED;
    }
    int op = -1;
    if (key_code == UMBER_STUDIO_KEY_LEFT) {
        op = (mods & UMBER_STUDIO_MOD_CTRL) != 0 ? UMBER_STUDIO_EDIT_WORD_LEFT : UMBER_STUDIO_EDIT_LEFT;
    } else if (key_code == UMBER_STUDIO_KEY_RIGHT) {
        op = (mods & UMBER_STUDIO_MOD_CTRL) != 0 ? UMBER_STUDIO_EDIT_WORD_RIGHT : UMBER_STUDIO_EDIT_RIGHT;
    } else if (key_code == UMBER_STUDIO_KEY_UP) {
        op = UMBER_STUDIO_EDIT_UP;
    } else if (key_code == UMBER_STUDIO_KEY_DOWN) {
        op = UMBER_STUDIO_EDIT_DOWN;
    } else if (key_code == UMBER_STUDIO_KEY_HOME) {
        op = UMBER_STUDIO_EDIT_HOME;
    } else if (key_code == UMBER_STUDIO_KEY_END) {
        op = UMBER_STUDIO_EDIT_END;
    } else if (key_code == UMBER_STUDIO_KEY_BACKSPACE) {
        op = UMBER_STUDIO_EDIT_BACKSPACE;
    } else if (key_code == UMBER_STUDIO_KEY_DELETE) {
        op = UMBER_STUDIO_EDIT_DELETE;
    }
    if (op >= 0) {
        umber_studio_field_edit(&p->draft, cols, op);
        st_strlcpy(p->items[p->open_index].text, p->draft.text, sizeof p->items[p->open_index].text);
        pins_sync_card_scroll(p);
        return UMBER_STUDIO_PIN_EV_CONSUMED;
    }
    return UMBER_STUDIO_PIN_EV_NONE;
}

/* Self-contained JSON load/save supporting umber-pins/1 and compatible pins/1 files. */
static void json_write_str(FILE *fp, const char *s) {
    fputc('"', fp);
    for (const unsigned char *c = (const unsigned char *)(s != NULL ? s : ""); *c != '\0'; c++) {
        if (*c == '"') {
            fputs("\\\"", fp);
        } else if (*c == '\\') {
            fputs("\\\\", fp);
        } else if (*c == '\n') {
            fputs("\\n", fp);
        } else if (*c == '\r') {
            fputs("\\r", fp);
        } else if (*c == '\t') {
            fputs("\\t", fp);
        } else if (*c < 0x20u) {
            fprintf(fp, "\\u%04x", (unsigned)*c);
        } else {
            fputc((int)*c, fp);
        }
    }
    fputc('"', fp);
}

int umber_studio_pins_save_json(const umber_studio_pins *p, const char *path, int format, char *err, size_t err_cap) {
    if (p == NULL || path == NULL || path[0] == '\0') {
        return 0;
    }
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        if (err != NULL && err_cap > 0) {
            snprintf(err, err_cap, "open %s: %s", path, strerror(errno));
        }
        return 0;
    }
    const char *fmt = format == UMBER_STUDIO_PINS_FMT_COMPAT ? "muzaiten-pins/1" : "umber-pins/1";
    fprintf(fp, "{\n  \"format\": \"%s\",\n  \"pins\": [\n", fmt);
    for (int i = 0; i < p->count; i++) {
        const umber_studio_pin *pin = &p->items[i];
        fprintf(fp, "    {\n      \"number\": %d,\n      \"view\": ", pin->number);
        json_write_str(fp, pin->view);
        fputs(",\n      \"theme\": ", fp);
        json_write_str(fp, pin->theme);
        fprintf(fp, ",\n      \"node_id\": %llu,\n      \"node_label\": ", (unsigned long long)pin->node_id);
        json_write_str(fp, pin->node_label);
        fprintf(fp, ",\n      \"u\": %.4f,\n      \"v\": %.4f,\n      \"shot_w\": %d,\n      \"shot_h\": %d,\n",
                (double)pin->u, (double)pin->v, pin->shot_w, pin->shot_h);
        fputs("      \"text\": ", fp);
        json_write_str(fp, pin->text);
        fputs(",\n      \"shot_png\": ", fp);
        json_write_str(fp, pin->shot_png);
        fputs(",\n      \"shot_umbf\": ", fp);
        json_write_str(fp, pin->shot_umbf);
        fputs("\n    }", fp);
        fputs(i + 1 < p->count ? ",\n" : "\n", fp);
    }
    fputs("  ]\n}\n", fp);
    return fclose(fp) == 0 ? 1 : 0;
}

typedef struct json_cur {
    const char *s;
    size_t pos;
    size_t len;
} json_cur;

static void jskip(json_cur *c) {
    while (c->pos < c->len &&
           (c->s[c->pos] == ' ' || c->s[c->pos] == '\t' || c->s[c->pos] == '\n' || c->s[c->pos] == '\r')) {
        c->pos++;
    }
}

static int jstr(json_cur *c, char *out, size_t cap) {
    jskip(c);
    if (c->pos >= c->len || c->s[c->pos] != '"') {
        return 0;
    }
    c->pos++;
    size_t w = 0;
    while (c->pos < c->len && c->s[c->pos] != '"') {
        unsigned char ch = (unsigned char)c->s[c->pos++];
        if (ch == '\\' && c->pos < c->len) {
            char esc = c->s[c->pos++];
            if (esc == 'n') {
                ch = '\n';
            } else if (esc == 'r') {
                ch = '\r';
            } else if (esc == 't') {
                ch = '\t';
            } else if (esc == 'u' && c->pos + 4 <= c->len) {
                char hex[5] = {c->s[c->pos], c->s[c->pos + 1], c->s[c->pos + 2], c->s[c->pos + 3], '\0'};
                c->pos += 4;
                unsigned cp = (unsigned)strtoul(hex, NULL, 16);
                ch = cp < 0x80u ? (unsigned char)cp : '?';
            } else {
                ch = (unsigned char)esc;
            }
        }
        if (out != NULL && w + 1 < cap) {
            out[w] = (char)ch;
        }
        w++;
    }
    if (out != NULL && cap > 0) {
        out[w < cap ? w : cap - 1] = '\0';
    }
    if (c->pos < c->len && c->s[c->pos] == '"') {
        c->pos++;
        return 1;
    }
    return 0;
}

static void jskip_value(json_cur *c) {
    jskip(c);
    if (c->pos >= c->len) {
        return;
    }
    if (c->s[c->pos] == '"') {
        (void)jstr(c, NULL, 0);
        return;
    }
    if (c->s[c->pos] == '{' || c->s[c->pos] == '[') {
        int depth = 0;
        while (c->pos < c->len) {
            char ch = c->s[c->pos];
            if (ch == '"') {
                (void)jstr(c, NULL, 0);
                continue;
            }
            if (ch == '{' || ch == '[') {
                depth++;
            } else if (ch == '}' || ch == ']') {
                depth--;
                c->pos++;
                if (depth <= 0) {
                    return;
                }
                continue;
            }
            c->pos++;
        }
        return;
    }
    while (c->pos < c->len && c->s[c->pos] != ',' && c->s[c->pos] != '}' && c->s[c->pos] != ']') {
        c->pos++;
    }
}

static double jnum(json_cur *c) {
    jskip(c);
    char *end = NULL;
    double v = strtod(c->s + c->pos, &end);
    if (end != NULL && end > c->s + c->pos) {
        c->pos = (size_t)(end - c->s);
    }
    return v;
}

static int parse_pin_obj(json_cur *c, umber_studio_pin *pin) {
    jskip(c);
    if (c->pos >= c->len || c->s[c->pos] != '{') {
        return 0;
    }
    c->pos++;
    memset(pin, 0, sizeof *pin);
    pin->u = 0.5f;
    pin->v = 0.5f;
    while (c->pos < c->len) {
        jskip(c);
        if (c->pos < c->len && c->s[c->pos] == '}') {
            c->pos++;
            return 1;
        }
        char key[64] = "";
        if (!jstr(c, key, sizeof key)) {
            return 0;
        }
        jskip(c);
        if (c->pos >= c->len || c->s[c->pos] != ':') {
            return 0;
        }
        c->pos++;
        if (strcmp(key, "number") == 0) {
            pin->number = (int)jnum(c);
        } else if (strcmp(key, "node_id") == 0) {
            pin->node_id = (uint64_t)strtoull(c->s + c->pos, NULL, 10);
            jskip_value(c);
        } else if (strcmp(key, "u") == 0) {
            pin->u = (float)jnum(c);
        } else if (strcmp(key, "v") == 0) {
            pin->v = (float)jnum(c);
        } else if (strcmp(key, "shot_w") == 0) {
            pin->shot_w = (int)jnum(c);
        } else if (strcmp(key, "shot_h") == 0) {
            pin->shot_h = (int)jnum(c);
        } else if (strcmp(key, "view") == 0) {
            (void)jstr(c, pin->view, sizeof pin->view);
        } else if (strcmp(key, "theme") == 0) {
            (void)jstr(c, pin->theme, sizeof pin->theme);
        } else if (strcmp(key, "node_label") == 0) {
            (void)jstr(c, pin->node_label, sizeof pin->node_label);
        } else if (strcmp(key, "text") == 0) {
            (void)jstr(c, pin->text, sizeof pin->text);
        } else if (strcmp(key, "shot_png") == 0) {
            (void)jstr(c, pin->shot_png, sizeof pin->shot_png);
        } else if (strcmp(key, "shot_umbf") == 0) {
            (void)jstr(c, pin->shot_umbf, sizeof pin->shot_umbf);
        } else {
            jskip_value(c);
        }
        jskip(c);
        if (c->pos < c->len && c->s[c->pos] == ',') {
            c->pos++;
        }
    }
    return 0;
}

static char *read_pins_file(const char *path, size_t *out_len, char *err, size_t err_cap) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        if (err != NULL && err_cap > 0) {
            snprintf(err, err_cap, "open %s: %s", path, strerror(errno));
        }
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 2 * 1024 * 1024L) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    char *buf = malloc((size_t)sz + 1);
    if (buf == NULL) {
        fclose(fp);
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[rd] = '\0';
    *out_len = rd;
    return buf;
}

static int parse_pins_array(umber_studio_pins *p, json_cur *c) {
    jskip(c);
    if (c->pos >= c->len || c->s[c->pos++] != '[') {
        return 0;
    }
    while (c->pos < c->len) {
        jskip(c);
        if (c->pos < c->len && c->s[c->pos] == ']') {
            c->pos++;
            return 1;
        }
        umber_studio_pin pin;
        if (!parse_pin_obj(c, &pin)) {
            return 0;
        }
        if (p->count < UMBER_STUDIO_MAX_PINS) {
            if (pin.number <= 0) {
                pin.number = p->count + 1;
            }
            if (pin.number >= p->next_number) {
                p->next_number = pin.number + 1;
            }
            p->items[p->count++] = pin;
        }
        jskip(c);
        if (c->pos < c->len && c->s[c->pos] == ',') {
            c->pos++;
        }
    }
    return 0;
}

int umber_studio_pins_load_json(umber_studio_pins *p, const char *path, char *err, size_t err_cap) {
    if (p == NULL || path == NULL || path[0] == '\0') {
        return 0;
    }
    size_t rd = 0;
    char *buf = read_pins_file(path, &rd, err, err_cap);
    if (buf == NULL) {
        return 0;
    }
    json_cur c = {.s = buf, .pos = 0, .len = rd};
    jskip(&c);
    if (c.pos >= c.len || c.s[c.pos++] != '{') {
        free(buf);
        return 0;
    }
    umber_studio_pins_reset(p);
    int fmt_ok = 1;
    while (c.pos < c.len) {
        jskip(&c);
        if (c.pos < c.len && c.s[c.pos] == '}') {
            break;
        }
        char key[64] = "";
        if (!jstr(&c, key, sizeof key)) {
            fmt_ok = 0;
            break;
        }
        jskip(&c);
        if (c.pos >= c.len || c.s[c.pos++] != ':') {
            fmt_ok = 0;
            break;
        }
        if (strcmp(key, "format") == 0) {
            char fmt[64] = "";
            if (!jstr(&c, fmt, sizeof fmt) ||
                (strcmp(fmt, "umber-pins/1") != 0 && strcmp(fmt, "muzaiten-pins/1") != 0)) {
                fmt_ok = 0;
                break;
            }
        } else if (strcmp(key, "pins") == 0) {
            if (!parse_pins_array(p, &c)) {
                fmt_ok = 0;
                break;
            }
        } else {
            jskip_value(&c);
        }
        jskip(&c);
        if (c.pos < c.len && c.s[c.pos] == ',') {
            c.pos++;
        }
    }
    free(buf);
    if (!fmt_ok && err != NULL && err_cap > 0) {
        snprintf(err, err_cap, "invalid or unsupported pins JSON");
    }
    return fmt_ok;
}
