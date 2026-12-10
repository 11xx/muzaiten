#include "p6_text_input.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
    EDIT_KIND_OTHER = 0,
    EDIT_KIND_TYPING = 1,
    EDIT_KIND_BACKSPACE = 2,
    EDIT_KIND_DELETE = 3,
};

static const uint64_t P6_UNDO_COALESCE_MS = 600ULL;
static const uint64_t P6_MULTICLICK_MS = 450ULL;
static const float P6_MULTICLICK_SLOP_PX = 6.0f;
static const float P6_CARET_RIGHT_MARGIN_PX = 4.0f;

static bool reserve_buf(char **buf, size_t *cap, size_t need_bytes) {
    size_t req = need_bytes + 1U;
    if (*buf != NULL && req <= *cap) return true;
    size_t ncap = (*cap == 0U) ? 64U : *cap;
    while (ncap < req) {
        if (ncap > (SIZE_MAX / 2U)) return false;
        ncap *= 2U;
    }
    char *nb = (char *)realloc(*buf, ncap);
    if (nb == NULL) return false;
    *buf = nb;
    *cap = ncap;
    return true;
}

static void free_undo_stack(p6_text_undo_entry **stack, size_t *count, size_t *cap) {
    if (*stack != NULL) {
        for (size_t i = 0U; i < *count; ++i) {
            free((*stack)[i].text);
        }
        free(*stack);
    }
    *stack = NULL;
    *count = 0U;
    *cap = 0U;
}

static bool push_undo_entry(p6_text_undo_entry **stack, size_t *count, size_t *cap,
                            const char *text, size_t len, size_t caret, size_t anchor) {
    if (*count >= *cap) {
        size_t ncap = (*cap == 0U) ? 16U : (*cap * 2U);
        p6_text_undo_entry *ns = (p6_text_undo_entry *)realloc(*stack, ncap * sizeof(*ns));
        if (ns == NULL) return false;
        *stack = ns;
        *cap = ncap;
    }
    char *copy = (char *)malloc(len + 1U);
    if (copy == NULL) return false;
    if (len > 0U && text != NULL) memcpy(copy, text, len);
    copy[len] = '\0';
    (*stack)[*count] = (p6_text_undo_entry){
        .text = copy,
        .len = len,
        .caret = caret,
        .anchor = anchor,
    };
    (*count)++;
    return true;
}

static void record_undo_checkpoint(p6_text_input *ti, uint8_t kind, uint64_t now_ms, bool allow_coalesce) {
    bool coalesce = false;
    if (allow_coalesce && kind != EDIT_KIND_OTHER && ti->undo_count > 0U &&
        ti->last_edit_kind == kind && ti->caret == ti->anchor &&
        ti->caret == ti->last_edit_caret &&
        now_ms >= ti->last_edit_ms && (now_ms - ti->last_edit_ms) <= P6_UNDO_COALESCE_MS) {
        coalesce = true;
    }
    if (!coalesce) {
        (void)push_undo_entry(&ti->undo_stack, &ti->undo_count, &ti->undo_cap,
                              p6_text_input_text(ti), ti->len, ti->caret, ti->anchor);
    }
    free_undo_stack(&ti->redo_stack, &ti->redo_count, &ti->redo_cap);
    ti->last_edit_kind = kind;
    ti->last_edit_ms = now_ms;
}

static size_t utf8_cp_index_to_byte(const char *s, size_t len, int cp_idx) {
    if (s == NULL || len == 0U || cp_idx <= 0) return 0U;
    size_t pos = 0U;
    int count = 0;
    while (pos < len && count < cp_idx) {
        unsigned char b = (unsigned char)s[pos];
        size_t adv = 1U;
        if ((b & 0xE0U) == 0xC0U) adv = 2U;
        else if ((b & 0xF0U) == 0xE0U) adv = 3U;
        else if ((b & 0xF8U) == 0xF0U) adv = 4U;
        if (pos + adv > len) adv = len - pos;
        pos += adv;
        count++;
    }
    return pos;
}

static bool geom_hit(const p6_text_geom *geom, const char *text, size_t len, float x,
                     umber_text_hit_result *out) {
    memset(out, 0, sizeof(*out));
    if (text == NULL || len == 0U) return true;
    if (geom != NULL && geom->hit != NULL && len <= (size_t)UINT32_MAX) {
        return geom->hit(geom->userdata, text, (uint32_t)len, x, out);
    }
    /* Approximate fallback when no renderer geometry callback is provided. */
    const float approx_w = 7.5f;
    if (x <= 0.0f) {
        out->byte_offset = 0U;
        out->caret_x = 0.0f;
        return true;
    }
    size_t pos = 0U;
    float cx = 0.0f;
    while (pos < len) {
        size_t next = umber_grapheme_next(text, len, pos);
        if (next <= pos) break;
        if (x < cx + approx_w * 0.5f) {
            out->byte_offset = (uint32_t)pos;
            out->caret_x = cx;
            out->trailing = false;
            return true;
        }
        cx += approx_w;
        if (x < cx) {
            out->byte_offset = (uint32_t)next;
            out->caret_x = cx;
            out->trailing = true;
            return true;
        }
        pos = next;
    }
    out->byte_offset = (uint32_t)len;
    out->caret_x = cx;
    out->trailing = true;
    return true;
}

static bool geom_caret(const p6_text_geom *geom, const char *text, size_t len, size_t byte_off,
                       umber_text_caret_rect *out) {
    memset(out, 0, sizeof(*out));
    if (byte_off > len) byte_off = len;
    if (geom != NULL && geom->caret != NULL && len <= (size_t)UINT32_MAX) {
        return geom->caret(geom->userdata, text != NULL ? text : "", (uint32_t)len,
                           (uint32_t)byte_off, out);
    }
    const float approx_w = 7.5f;
    size_t pos = 0U;
    float cx = 0.0f;
    while (pos < byte_off && pos < len) {
        size_t next = umber_grapheme_next(text, len, pos);
        if (next <= pos) break;
        cx += approx_w;
        pos = next;
    }
    out->x = cx;
    out->y = 0.0f;
    out->height = 16.0f;
    return true;
}

static char *sanitize_single_line_alloc(const char *src, size_t src_len, size_t *out_len) {
    char *dst = (char *)malloc(src_len + 1U);
    if (dst == NULL) {
        *out_len = 0U;
        return NULL;
    }
    size_t w = 0U;
    for (size_t i = 0U; i < src_len; ++i) {
        char ch = src[i];
        if (ch == '\0') continue;
        if (ch == '\r') {
            if (i + 1U < src_len && src[i + 1U] == '\n') i++;
            dst[w++] = ' ';
        } else if (ch == '\n' || ch == '\t') {
            dst[w++] = ' ';
        } else {
            dst[w++] = ch;
        }
    }
    dst[w] = '\0';
    *out_len = w;
    return dst;
}

static bool delete_range_raw(p6_text_input *ti, size_t start, size_t end) {
    if (end <= start || end > ti->len || ti->text == NULL) return false;
    size_t tail = ti->len - end;
    if (tail > 0U) {
        memmove(ti->text + start, ti->text + end, tail);
    }
    ti->len -= (end - start);
    ti->text[ti->len] = '\0';
    ti->caret = start;
    ti->anchor = start;
    return true;
}

void p6_text_input_init(p6_text_input *ti) {
    if (ti == NULL) return;
    memset(ti, 0, sizeof(*ti));
    if (reserve_buf(&ti->text, &ti->cap, 0U)) {
        ti->text[0] = '\0';
    }
}

void p6_text_input_destroy(p6_text_input *ti) {
    if (ti == NULL) return;
    free(ti->text);
    free(ti->preedit);
    free_undo_stack(&ti->undo_stack, &ti->undo_count, &ti->undo_cap);
    free_undo_stack(&ti->redo_stack, &ti->redo_count, &ti->redo_cap);
    memset(ti, 0, sizeof(*ti));
}

const char *p6_text_input_text(const p6_text_input *ti) {
    if (ti == NULL || ti->text == NULL) return "";
    return ti->text;
}

bool p6_text_input_set_text(p6_text_input *ti, const char *utf8) {
    if (ti == NULL) return false;
    const char *src = utf8 != NULL ? utf8 : "";
    size_t slen = strlen(src);
    size_t clean_len = 0U;
    char *clean = sanitize_single_line_alloc(src, slen, &clean_len);
    if (clean == NULL) return false;
    if (!reserve_buf(&ti->text, &ti->cap, clean_len)) {
        free(clean);
        return false;
    }
    if (clean_len > 0U) memcpy(ti->text, clean, clean_len);
    ti->text[clean_len] = '\0';
    ti->len = clean_len;
    ti->caret = clean_len;
    ti->anchor = clean_len;
    ti->scroll_x = 0.0f;
    ti->dragging = false;
    ti->last_edit_kind = EDIT_KIND_OTHER;
    ti->last_edit_caret = clean_len;
    p6_text_input_clear_preedit(ti);
    free_undo_stack(&ti->undo_stack, &ti->undo_count, &ti->undo_cap);
    free_undo_stack(&ti->redo_stack, &ti->redo_count, &ti->redo_cap);
    free(clean);
    return true;
}

bool p6_text_input_clear(p6_text_input *ti) {
    if (ti == NULL) return false;
    p6_text_input_clear_preedit(ti);
    if (ti->len == 0U) {
        ti->caret = 0U;
        ti->anchor = 0U;
        ti->scroll_x = 0.0f;
        return false;
    }
    record_undo_checkpoint(ti, EDIT_KIND_OTHER, 0ULL, false);
    if (ti->text != NULL) ti->text[0] = '\0';
    ti->len = 0U;
    ti->caret = 0U;
    ti->anchor = 0U;
    ti->scroll_x = 0.0f;
    ti->last_edit_caret = 0U;
    return true;
}

void p6_text_input_reset(p6_text_input *ti) {
    if (ti == NULL) return;
    p6_text_input_clear_preedit(ti);
    if (ti->text != NULL) ti->text[0] = '\0';
    ti->len = 0U;
    ti->caret = 0U;
    ti->anchor = 0U;
    ti->scroll_x = 0.0f;
    ti->dragging = false;
    ti->last_edit_kind = EDIT_KIND_OTHER;
    ti->last_edit_caret = 0U;
    free_undo_stack(&ti->undo_stack, &ti->undo_count, &ti->undo_cap);
    free_undo_stack(&ti->redo_stack, &ti->redo_count, &ti->redo_cap);
}

void p6_text_input_select_all(p6_text_input *ti) {
    if (ti == NULL) return;
    ti->anchor = 0U;
    ti->caret = ti->len;
    ti->last_edit_kind = EDIT_KIND_OTHER;
}

bool p6_text_input_has_selection(const p6_text_input *ti) {
    return ti != NULL && ti->caret != ti->anchor;
}

void p6_text_input_selection_range(const p6_text_input *ti, size_t *out_start, size_t *out_end) {
    if (ti == NULL) {
        if (out_start != NULL) *out_start = 0U;
        if (out_end != NULL) *out_end = 0U;
        return;
    }
    size_t a = ti->anchor <= ti->len ? ti->anchor : ti->len;
    size_t b = ti->caret <= ti->len ? ti->caret : ti->len;
    if (a <= b) {
        if (out_start != NULL) *out_start = a;
        if (out_end != NULL) *out_end = b;
    } else {
        if (out_start != NULL) *out_start = b;
        if (out_end != NULL) *out_end = a;
    }
}

void p6_text_input_set_focused(p6_text_input *ti, bool focused, uint64_t now_ms) {
    if (ti == NULL) return;
    if (ti->focused == focused) return;
    ti->focused = focused;
    if (focused) {
        ti->caret_reset_ms = now_ms;
    } else {
        ti->dragging = false;
        p6_text_input_clear_preedit(ti);
    }
}

void p6_text_input_clear_preedit(p6_text_input *ti) {
    if (ti == NULL) return;
    ti->preedit_len = 0U;
    ti->preedit_cursor = 0;
    ti->preedit_sel_len = 0;
    if (ti->preedit != NULL) ti->preedit[0] = '\0';
}

size_t p6_text_input_preedit_cursor_byte(const p6_text_input *ti) {
    if (ti == NULL || ti->preedit == NULL || ti->preedit_len == 0U) return 0U;
    if (ti->preedit_cursor < 0) return ti->preedit_len;
    return utf8_cp_index_to_byte(ti->preedit, ti->preedit_len, ti->preedit_cursor);
}

char *p6_text_input_compose_alloc(const p6_text_input *ti, size_t *out_len,
                                  size_t *out_preedit_start, size_t *out_preedit_end,
                                  size_t *out_caret_byte) {
    if (ti == NULL) {
        if (out_len != NULL) *out_len = 0U;
        if (out_preedit_start != NULL) *out_preedit_start = 0U;
        if (out_preedit_end != NULL) *out_preedit_end = 0U;
        if (out_caret_byte != NULL) *out_caret_byte = 0U;
        return NULL;
    }
    size_t caret = ti->caret <= ti->len ? ti->caret : ti->len;
    size_t plen = (ti->preedit != NULL) ? ti->preedit_len : 0U;
    size_t total = ti->len + plen;
    char *buf = (char *)malloc(total + 1U);
    if (buf == NULL) return NULL;
    if (caret > 0U && ti->text != NULL) memcpy(buf, ti->text, caret);
    if (plen > 0U) memcpy(buf + caret, ti->preedit, plen);
    size_t tail = ti->len - caret;
    if (tail > 0U && ti->text != NULL) memcpy(buf + caret + plen, ti->text + caret, tail);
    buf[total] = '\0';
    if (out_len != NULL) *out_len = total;
    if (out_preedit_start != NULL) *out_preedit_start = caret;
    if (out_preedit_end != NULL) *out_preedit_end = caret + plen;
    if (out_caret_byte != NULL) {
        *out_caret_byte = (plen > 0U) ? (caret + p6_text_input_preedit_cursor_byte(ti)) : caret;
    }
    return buf;
}

void p6_text_input_ensure_caret_visible(p6_text_input *ti, float viewport_w, const p6_text_geom *geom) {
    if (ti == NULL || viewport_w <= 1.0f) return;

    const char *disp = p6_text_input_text(ti);
    size_t disp_len = ti->len;
    size_t caret_byte = ti->caret <= ti->len ? ti->caret : ti->len;
    char *composed = NULL;
    if (ti->preedit_len > 0U && ti->preedit != NULL) {
        composed = p6_text_input_compose_alloc(ti, &disp_len, NULL, NULL, &caret_byte);
        if (composed != NULL) disp = composed;
    }

    umber_text_caret_rect cr;
    umber_text_caret_rect end_cr;
    (void)geom_caret(geom, disp, disp_len, caret_byte, &cr);
    (void)geom_caret(geom, disp, disp_len, disp_len, &end_cr);
    free(composed);

    float usable_w = viewport_w - P6_CARET_RIGHT_MARGIN_PX;
    if (usable_w < 8.0f) usable_w = viewport_w;

    if (end_cr.x <= usable_w) {
        ti->scroll_x = 0.0f;
        return;
    }
    if (cr.x < ti->scroll_x) {
        ti->scroll_x = cr.x;
    } else if (cr.x > ti->scroll_x + usable_w) {
        ti->scroll_x = cr.x - usable_w;
    }
    float max_scroll = end_cr.x - usable_w;
    if (max_scroll < 0.0f) max_scroll = 0.0f;
    if (ti->scroll_x < 0.0f) ti->scroll_x = 0.0f;
    if (ti->scroll_x > max_scroll) ti->scroll_x = max_scroll;
}

bool p6_text_input_set_preedit(p6_text_input *ti, const char *preedit,
                               int cursor_cp, int sel_len_cp,
                               float viewport_w, const p6_text_geom *geom) {
    if (ti == NULL) return false;
    if (preedit == NULL || preedit[0] == '\0') {
        bool had = (ti->preedit_len > 0U);
        p6_text_input_clear_preedit(ti);
        if (had) p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
        return had;
    }
    size_t plen = strlen(preedit);
    size_t clean_len = 0U;
    char *clean = sanitize_single_line_alloc(preedit, plen, &clean_len);
    if (clean == NULL) return false;
    if (!reserve_buf(&ti->preedit, &ti->preedit_cap, clean_len)) {
        free(clean);
        return false;
    }
    if (clean_len > 0U) memcpy(ti->preedit, clean, clean_len);
    ti->preedit[clean_len] = '\0';
    ti->preedit_len = clean_len;
    ti->preedit_cursor = cursor_cp;
    ti->preedit_sel_len = sel_len_cp;
    free(clean);
    p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
    return true;
}

static bool insert_utf8_internal(p6_text_input *ti, const char *utf8, size_t len,
                                 uint64_t now_ms, float viewport_w, const p6_text_geom *geom,
                                 bool is_paste) {
    if (ti == NULL || utf8 == NULL || len == 0U) return false;
    size_t clean_len = 0U;
    char *clean = sanitize_single_line_alloc(utf8, len, &clean_len);
    if (clean == NULL) return false;
    if (clean_len == 0U) {
        free(clean);
        return false;
    }

    p6_text_input_clear_preedit(ti);

    size_t sel_s = 0U, sel_e = 0U;
    p6_text_input_selection_range(ti, &sel_s, &sel_e);
    bool had_sel = (sel_e > sel_s);

    /* Coalesce single-grapheme interactive typing bursts without selection. */
    bool single_grapheme = (umber_grapheme_next(clean, clean_len, 0U) == clean_len);
    bool is_ws = (clean_len == 1U && clean[0] == ' ');
    uint8_t kind = (!is_paste && !had_sel && single_grapheme && !is_ws)
        ? EDIT_KIND_TYPING : EDIT_KIND_OTHER;
    record_undo_checkpoint(ti, kind, now_ms, kind == EDIT_KIND_TYPING);

    size_t kept = ti->len - (sel_e - sel_s);
    if (!reserve_buf(&ti->text, &ti->cap, kept + clean_len)) {
        free(clean);
        return false;
    }

    size_t tail = ti->len - sel_e;
    if (tail > 0U && sel_s + clean_len != sel_e) {
        memmove(ti->text + sel_s + clean_len, ti->text + sel_e, tail);
    }
    memcpy(ti->text + sel_s, clean, clean_len);
    ti->len = kept + clean_len;
    ti->text[ti->len] = '\0';
    ti->caret = sel_s + clean_len;
    ti->anchor = ti->caret;
    ti->last_edit_caret = ti->caret;
    ti->caret_reset_ms = now_ms;
    free(clean);

    p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
    return true;
}

bool p6_text_input_insert_utf8(p6_text_input *ti, const char *utf8, size_t len,
                               uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    return insert_utf8_internal(ti, utf8, len, now_ms, viewport_w, geom, false);
}

bool p6_text_input_undo(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    if (ti == NULL || ti->undo_count == 0U) return false;
    p6_text_input_clear_preedit(ti);
    if (!push_undo_entry(&ti->redo_stack, &ti->redo_count, &ti->redo_cap,
                         p6_text_input_text(ti), ti->len, ti->caret, ti->anchor)) {
        return false;
    }
    p6_text_undo_entry e = ti->undo_stack[ti->undo_count - 1U];
    ti->undo_count--;
    if (!reserve_buf(&ti->text, &ti->cap, e.len)) {
        free(e.text);
        return false;
    }
    if (e.len > 0U && e.text != NULL) memcpy(ti->text, e.text, e.len);
    ti->text[e.len] = '\0';
    ti->len = e.len;
    ti->caret = e.caret <= ti->len ? e.caret : ti->len;
    ti->anchor = e.anchor <= ti->len ? e.anchor : ti->len;
    ti->last_edit_kind = EDIT_KIND_OTHER;
    ti->last_edit_caret = ti->caret;
    ti->caret_reset_ms = now_ms;
    free(e.text);
    p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
    return true;
}

bool p6_text_input_redo(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    if (ti == NULL || ti->redo_count == 0U) return false;
    p6_text_input_clear_preedit(ti);
    if (!push_undo_entry(&ti->undo_stack, &ti->undo_count, &ti->undo_cap,
                         p6_text_input_text(ti), ti->len, ti->caret, ti->anchor)) {
        return false;
    }
    p6_text_undo_entry e = ti->redo_stack[ti->redo_count - 1U];
    ti->redo_count--;
    if (!reserve_buf(&ti->text, &ti->cap, e.len)) {
        free(e.text);
        return false;
    }
    if (e.len > 0U && e.text != NULL) memcpy(ti->text, e.text, e.len);
    ti->text[e.len] = '\0';
    ti->len = e.len;
    ti->caret = e.caret <= ti->len ? e.caret : ti->len;
    ti->anchor = e.anchor <= ti->len ? e.anchor : ti->len;
    ti->last_edit_kind = EDIT_KIND_OTHER;
    ti->last_edit_caret = ti->caret;
    ti->caret_reset_ms = now_ms;
    free(e.text);
    p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
    return true;
}

bool p6_text_input_copy(const p6_text_input *ti) {
    if (ti == NULL || !p6_text_input_has_selection(ti) || ti->text == NULL) return false;
    size_t s = 0U, e = 0U;
    p6_text_input_selection_range(ti, &s, &e);
    if (e <= s) return false;
    char *tmp = (char *)malloc((e - s) + 1U);
    if (tmp == NULL) return false;
    memcpy(tmp, ti->text + s, e - s);
    tmp[e - s] = '\0';
    bool ok = SDL_SetClipboardText(tmp);
    free(tmp);
    return ok;
}

bool p6_text_input_cut(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    if (ti == NULL || !p6_text_input_has_selection(ti)) return false;
    (void)p6_text_input_copy(ti);
    size_t s = 0U, e = 0U;
    p6_text_input_selection_range(ti, &s, &e);
    record_undo_checkpoint(ti, EDIT_KIND_OTHER, now_ms, false);
    bool deleted = delete_range_raw(ti, s, e);
    ti->last_edit_caret = ti->caret;
    ti->caret_reset_ms = now_ms;
    p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
    return deleted;
}

bool p6_text_input_paste(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    if (ti == NULL) return false;
    char *clip = SDL_GetClipboardText();
    if (clip == NULL) return false;
    size_t clen = strlen(clip);
    bool changed = false;
    if (clen > 0U) {
        changed = insert_utf8_internal(ti, clip, clen, now_ms, viewport_w, geom, true);
    }
    SDL_free(clip);
    return changed;
}

bool p6_text_input_handle_key(p6_text_input *ti, SDL_Keycode key, SDL_Keymod mod,
                              uint64_t now_ms, float viewport_w, const p6_text_geom *geom,
                              bool *out_text_changed) {
    if (out_text_changed != NULL) *out_text_changed = false;
    if (ti == NULL) return false;

    bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
    bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    bool alt = (mod & SDL_KMOD_ALT) != 0;
    if (alt) return false;

    const char *txt = p6_text_input_text(ti);

    if (ctrl) {
        if (key == SDLK_A) {
            p6_text_input_select_all(ti);
            ti->caret_reset_ms = now_ms;
            p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
            return true;
        }
        if (key == SDLK_C) {
            (void)p6_text_input_copy(ti);
            return true;
        }
        if (key == SDLK_X) {
            bool ch = p6_text_input_cut(ti, now_ms, viewport_w, geom);
            if (out_text_changed != NULL) *out_text_changed = ch;
            return true;
        }
        if (key == SDLK_V) {
            bool ch = p6_text_input_paste(ti, now_ms, viewport_w, geom);
            if (out_text_changed != NULL) *out_text_changed = ch;
            return true;
        }
        if (key == SDLK_Z) {
            bool ch = shift ? p6_text_input_redo(ti, now_ms, viewport_w, geom)
                            : p6_text_input_undo(ti, now_ms, viewport_w, geom);
            if (out_text_changed != NULL) *out_text_changed = ch;
            return true;
        }
        if (key == SDLK_Y) {
            bool ch = p6_text_input_redo(ti, now_ms, viewport_w, geom);
            if (out_text_changed != NULL) *out_text_changed = ch;
            return true;
        }
        if (key == SDLK_LEFT) {
            ti->caret = umber_word_prev(txt, ti->len, ti->caret);
            if (!shift) ti->anchor = ti->caret;
            ti->last_edit_kind = EDIT_KIND_OTHER;
            ti->caret_reset_ms = now_ms;
            p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
            return true;
        }
        if (key == SDLK_RIGHT) {
            ti->caret = umber_word_next(txt, ti->len, ti->caret);
            if (!shift) ti->anchor = ti->caret;
            ti->last_edit_kind = EDIT_KIND_OTHER;
            ti->caret_reset_ms = now_ms;
            p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
            return true;
        }
        if (key == SDLK_BACKSPACE) {
            p6_text_input_clear_preedit(ti);
            size_t s = 0U, e = 0U;
            p6_text_input_selection_range(ti, &s, &e);
            if (e > s) {
                record_undo_checkpoint(ti, EDIT_KIND_OTHER, now_ms, false);
                bool ch = delete_range_raw(ti, s, e);
                ti->last_edit_caret = ti->caret;
                ti->caret_reset_ms = now_ms;
                p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
                if (out_text_changed != NULL) *out_text_changed = ch;
            } else if (ti->caret > 0U) {
                size_t prev = umber_word_prev(txt, ti->len, ti->caret);
                if (prev < ti->caret) {
                    record_undo_checkpoint(ti, EDIT_KIND_OTHER, now_ms, false);
                    bool ch = delete_range_raw(ti, prev, ti->caret);
                    ti->last_edit_caret = ti->caret;
                    ti->caret_reset_ms = now_ms;
                    p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
                    if (out_text_changed != NULL) *out_text_changed = ch;
                }
            }
            return true;
        }
        if (key == SDLK_DELETE) {
            p6_text_input_clear_preedit(ti);
            size_t s = 0U, e = 0U;
            p6_text_input_selection_range(ti, &s, &e);
            if (e > s) {
                record_undo_checkpoint(ti, EDIT_KIND_OTHER, now_ms, false);
                bool ch = delete_range_raw(ti, s, e);
                ti->last_edit_caret = ti->caret;
                ti->caret_reset_ms = now_ms;
                p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
                if (out_text_changed != NULL) *out_text_changed = ch;
            } else if (ti->caret < ti->len) {
                size_t next = umber_word_next(txt, ti->len, ti->caret);
                if (next > ti->caret) {
                    record_undo_checkpoint(ti, EDIT_KIND_OTHER, now_ms, false);
                    bool ch = delete_range_raw(ti, ti->caret, next);
                    ti->last_edit_caret = ti->caret;
                    ti->caret_reset_ms = now_ms;
                    p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
                    if (out_text_changed != NULL) *out_text_changed = ch;
                }
            }
            return true;
        }
        return false;
    }

    switch (key) {
    case SDLK_LEFT: {
        size_t s = 0U, e = 0U;
        p6_text_input_selection_range(ti, &s, &e);
        if (!shift && e > s) {
            ti->caret = s;
            ti->anchor = s;
        } else if (ti->caret > 0U) {
            ti->caret = umber_grapheme_prev(txt, ti->len, ti->caret);
            if (!shift) ti->anchor = ti->caret;
        }
        ti->last_edit_kind = EDIT_KIND_OTHER;
        ti->caret_reset_ms = now_ms;
        p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
        return true;
    }
    case SDLK_RIGHT: {
        size_t s = 0U, e = 0U;
        p6_text_input_selection_range(ti, &s, &e);
        if (!shift && e > s) {
            ti->caret = e;
            ti->anchor = e;
        } else if (ti->caret < ti->len) {
            ti->caret = umber_grapheme_next(txt, ti->len, ti->caret);
            if (!shift) ti->anchor = ti->caret;
        }
        ti->last_edit_kind = EDIT_KIND_OTHER;
        ti->caret_reset_ms = now_ms;
        p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
        return true;
    }
    case SDLK_HOME:
        ti->caret = 0U;
        if (!shift) ti->anchor = 0U;
        ti->last_edit_kind = EDIT_KIND_OTHER;
        ti->caret_reset_ms = now_ms;
        p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
        return true;
    case SDLK_END:
        ti->caret = ti->len;
        if (!shift) ti->anchor = ti->len;
        ti->last_edit_kind = EDIT_KIND_OTHER;
        ti->caret_reset_ms = now_ms;
        p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
        return true;
    case SDLK_BACKSPACE: {
        p6_text_input_clear_preedit(ti);
        size_t s = 0U, e = 0U;
        p6_text_input_selection_range(ti, &s, &e);
        if (e > s) {
            record_undo_checkpoint(ti, EDIT_KIND_OTHER, now_ms, false);
            bool ch = delete_range_raw(ti, s, e);
            ti->last_edit_caret = ti->caret;
            ti->caret_reset_ms = now_ms;
            p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
            if (out_text_changed != NULL) *out_text_changed = ch;
        } else if (ti->caret > 0U) {
            size_t prev = umber_grapheme_prev(txt, ti->len, ti->caret);
            if (prev < ti->caret) {
                record_undo_checkpoint(ti, EDIT_KIND_BACKSPACE, now_ms, true);
                bool ch = delete_range_raw(ti, prev, ti->caret);
                ti->last_edit_caret = ti->caret;
                ti->caret_reset_ms = now_ms;
                p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
                if (out_text_changed != NULL) *out_text_changed = ch;
            }
        }
        return true;
    }
    case SDLK_DELETE: {
        p6_text_input_clear_preedit(ti);
        size_t s = 0U, e = 0U;
        p6_text_input_selection_range(ti, &s, &e);
        if (e > s) {
            record_undo_checkpoint(ti, EDIT_KIND_OTHER, now_ms, false);
            bool ch = delete_range_raw(ti, s, e);
            ti->last_edit_caret = ti->caret;
            ti->caret_reset_ms = now_ms;
            p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
            if (out_text_changed != NULL) *out_text_changed = ch;
        } else if (ti->caret < ti->len) {
            size_t next = umber_grapheme_next(txt, ti->len, ti->caret);
            if (next > ti->caret) {
                record_undo_checkpoint(ti, EDIT_KIND_DELETE, now_ms, true);
                bool ch = delete_range_raw(ti, ti->caret, next);
                ti->last_edit_caret = ti->caret;
                ti->caret_reset_ms = now_ms;
                p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
                if (out_text_changed != NULL) *out_text_changed = ch;
            }
        }
        return true;
    }
    default:
        return false;
    }
}

bool p6_text_input_mouse_down(p6_text_input *ti, float local_x, float viewport_w,
                              bool shift, uint64_t now_ms, const p6_text_geom *geom) {
    if (ti == NULL) return false;
    p6_text_input_clear_preedit(ti);
    ti->focused = true;
    ti->caret_reset_ms = now_ms;
    ti->last_edit_kind = EDIT_KIND_OTHER;

    if (!shift && now_ms >= ti->last_click_ms &&
        (now_ms - ti->last_click_ms) <= P6_MULTICLICK_MS &&
        fabsf(local_x - ti->last_click_x) <= P6_MULTICLICK_SLOP_PX) {
        ti->click_count = (ti->click_count % 3) + 1;
    } else {
        ti->click_count = 1;
    }
    ti->last_click_ms = now_ms;
    ti->last_click_x = local_x;

    const char *txt = p6_text_input_text(ti);
    umber_text_hit_result hit;
    (void)geom_hit(geom, txt, ti->len, local_x + ti->scroll_x, &hit);
    size_t snapped = umber_grapheme_snap(txt, ti->len, (size_t)hit.byte_offset);

    if (ti->click_count == 1) {
        ti->caret = snapped;
        if (!shift) ti->anchor = snapped;
        ti->dragging = true;
    } else if (ti->click_count == 2) {
        size_t ws = snapped, we = snapped;
        umber_word_bounds(txt, ti->len, snapped, &ws, &we);
        ti->anchor = ws;
        ti->caret = we;
        ti->dragging = false;
    } else {
        ti->anchor = 0U;
        ti->caret = ti->len;
        ti->dragging = false;
    }

    p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
    return true;
}

bool p6_text_input_mouse_move(p6_text_input *ti, float local_x, float viewport_w,
                              const p6_text_geom *geom) {
    if (ti == NULL || !ti->dragging) return false;
    if (local_x < 0.0f) {
        ti->scroll_x += local_x * 0.45f;
        if (ti->scroll_x < 0.0f) ti->scroll_x = 0.0f;
    } else if (viewport_w > 1.0f && local_x > viewport_w) {
        ti->scroll_x += (local_x - viewport_w) * 0.45f;
    }
    const char *txt = p6_text_input_text(ti);
    umber_text_hit_result hit;
    (void)geom_hit(geom, txt, ti->len, local_x + ti->scroll_x, &hit);
    ti->caret = umber_grapheme_snap(txt, ti->len, (size_t)hit.byte_offset);
    p6_text_input_ensure_caret_visible(ti, viewport_w, geom);
    return true;
}

bool p6_text_input_mouse_up(p6_text_input *ti) {
    if (ti == NULL || !ti->dragging) return false;
    ti->dragging = false;
    return true;
}
