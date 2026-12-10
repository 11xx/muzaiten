#include "p6_text_input.h"

#include <stdlib.h>
#include <string.h>

static ush_text_input *control(const p6_text_input *ti) {
    return ti != NULL ? ti->control : NULL;
}

static ush_text_input *open_control(p6_text_input *ti) {
    if (ti != NULL && ti->control == NULL) {
        (void)ush_text_input_open(&ti->control);
    }
    return control(ti);
}

static void sync_view(p6_text_input *ti) {
    if (ti == NULL) {
        return;
    }
    ti->len = ush_text_input_text(ti->control).len;
    ti->caret = ush_text_input_caret(ti->control);
    ti->anchor = ush_text_input_anchor(ti->control);
    ti->scroll_x = ush_text_input_scroll_x(ti->control);
    ti->focused = ush_text_input_is_focused(ti->control);
    ti->preedit_len = ush_text_input_preedit(ti->control).len;
    ti->caret_reset_ms = ush_text_input_caret_reset_ms(ti->control);
}

static const ush_text_measure_ops *measure_ops(const p6_text_geom *geom, ush_text_measure_ops *ops) {
    if (geom == NULL) {
        return NULL;
    }
    *ops = (ush_text_measure_ops){geom->hit, geom->caret, geom->sel_rects, geom->userdata};
    return ops;
}

static ush_status clipboard_get(void *userdata, char **out_text, size_t *out_len) {
    (void)userdata;
    char *text = SDL_GetClipboardText();
    if (text == NULL) {
        return USH_ERR_IO;
    }
    *out_text = text;
    *out_len = strlen(text);
    return USH_OK;
}

static ush_status clipboard_set(void *userdata, const char *text, size_t len) {
    (void)userdata;
    if (len == SIZE_MAX) {
        return USH_ERR_OVERFLOW;
    }
    char *terminated = malloc(len + 1U);
    if (terminated == NULL) {
        return USH_ERR_NO_MEMORY;
    }
    memcpy(terminated, text, len);
    terminated[len] = '\0';
    bool ok = SDL_SetClipboardText(terminated);
    free(terminated);
    return ok ? USH_OK : USH_ERR_IO;
}

static void clipboard_free(void *userdata, char *text) {
    (void)userdata;
    SDL_free(text);
}

static const ush_clipboard_ops clipboard = {
    .get_text = clipboard_get,
    .set_text = clipboard_set,
    .free_text = clipboard_free,
};

static ush_key sdl_edit_key(SDL_Keycode key) {
    switch (key) {
    case SDLK_BACKSPACE: return USH_KEY_BACKSPACE;
    case SDLK_DELETE: return USH_KEY_DELETE;
    case SDLK_LEFT: return USH_KEY_LEFT;
    case SDLK_RIGHT: return USH_KEY_RIGHT;
    case SDLK_HOME: return USH_KEY_HOME;
    case SDLK_END: return USH_KEY_END;
    case SDLK_A: return USH_KEY_A;
    case SDLK_C: return USH_KEY_C;
    case SDLK_V: return USH_KEY_V;
    case SDLK_X: return USH_KEY_X;
    case SDLK_Y: return USH_KEY_Y;
    case SDLK_Z: return USH_KEY_Z;
    default: return USH_KEY_NONE;
    }
}

void p6_text_input_init(p6_text_input *ti) {
    if (ti != NULL) {
        *ti = (p6_text_input){0};
        (void)open_control(ti);
    }
}

void p6_text_input_destroy(p6_text_input *ti) {
    if (ti != NULL) {
        ush_text_input_close(ti->control);
        *ti = (p6_text_input){0};
    }
}

const char *p6_text_input_text(const p6_text_input *ti) {
    return ush_text_input_text(control(ti)).data;
}

bool p6_text_input_set_text(p6_text_input *ti, const char *utf8) {
    size_t len = utf8 != NULL ? strlen(utf8) : 0U;
    ush_status status = ush_text_input_set_text(open_control(ti), utf8, len);
    sync_view(ti);
    return status == USH_OK;
}

bool p6_text_input_clear(p6_text_input *ti) {
    bool changed = false;
    (void)ush_text_input_clear(control(ti), &changed);
    sync_view(ti);
    return changed;
}

void p6_text_input_reset(p6_text_input *ti) {
    if (control(ti) != NULL && !p6_text_input_set_text(ti, NULL)) {
        p6_text_input_destroy(ti);
    }
}

void p6_text_input_select_all(p6_text_input *ti) {
    ush_text_input_select_all(control(ti));
    sync_view(ti);
}

bool p6_text_input_has_selection(const p6_text_input *ti) {
    return ush_text_input_has_selection(control(ti));
}

void p6_text_input_selection_range(const p6_text_input *ti, size_t *out_start, size_t *out_end) {
    ush_text_input_selection_range(control(ti), out_start, out_end);
}

void p6_text_input_set_focused(p6_text_input *ti, bool focused, uint64_t now_ms) {
    ush_text_input_set_focused(open_control(ti), focused, now_ms);
    sync_view(ti);
}

void p6_text_input_ensure_caret_visible(p6_text_input *ti, float viewport_w, const p6_text_geom *geom) {
    ush_text_measure_ops ops;
    ush_text_input_ensure_caret_visible(control(ti), viewport_w, measure_ops(geom, &ops));
    sync_view(ti);
}

bool p6_text_input_insert_utf8(p6_text_input *ti, const char *utf8, size_t len,
                               uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    ush_text_measure_ops ops;
    bool changed = false;
    (void)ush_text_input_insert_utf8(open_control(ti), utf8, len, now_ms, viewport_w, measure_ops(geom, &ops), &changed);
    sync_view(ti);
    return changed;
}

bool p6_text_input_set_preedit(p6_text_input *ti, const char *preedit, int cursor_cp, int sel_len_cp,
                               float viewport_w, const p6_text_geom *geom) {
    ush_text_measure_ops ops;
    bool changed = false;
    size_t len = preedit != NULL ? strlen(preedit) : 0U;
    (void)ush_text_input_set_preedit(open_control(ti), preedit, len, cursor_cp, sel_len_cp, viewport_w,
                                    measure_ops(geom, &ops), &changed);
    sync_view(ti);
    return changed;
}

void p6_text_input_clear_preedit(p6_text_input *ti) {
    ush_text_input_clear_preedit(control(ti));
    sync_view(ti);
}

size_t p6_text_input_preedit_cursor_byte(const p6_text_input *ti) {
    return ush_text_input_preedit_cursor_byte(control(ti));
}

char *p6_text_input_compose_alloc(const p6_text_input *ti, size_t *out_len,
                                  size_t *out_preedit_start, size_t *out_preedit_end, size_t *out_caret_byte) {
    if (ti == NULL) {
        if (out_len != NULL) *out_len = 0U;
        if (out_preedit_start != NULL) *out_preedit_start = 0U;
        if (out_preedit_end != NULL) *out_preedit_end = 0U;
        if (out_caret_byte != NULL) *out_caret_byte = 0U;
        return NULL;
    }
    char *text = NULL;
    (void)ush_text_input_compose_alloc(control(ti), &text, out_len, out_preedit_start, out_preedit_end, out_caret_byte);
    return text;
}

bool p6_text_input_undo(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    ush_text_measure_ops ops;
    bool changed = false;
    (void)ush_text_input_undo(control(ti), now_ms, viewport_w, measure_ops(geom, &ops), &changed);
    sync_view(ti);
    return changed;
}

bool p6_text_input_redo(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    ush_text_measure_ops ops;
    bool changed = false;
    (void)ush_text_input_redo(control(ti), now_ms, viewport_w, measure_ops(geom, &ops), &changed);
    sync_view(ti);
    return changed;
}

bool p6_text_input_copy(const p6_text_input *ti) {
    return p6_text_input_has_selection(ti) && ush_text_input_copy(control(ti), &clipboard) == USH_OK;
}

bool p6_text_input_cut(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    ush_text_measure_ops ops;
    bool changed = false;
    /* A cut removes the selection even when SDL cannot publish it. */
    (void)p6_text_input_copy(ti);
    (void)ush_text_input_cut(control(ti), NULL, now_ms, viewport_w, measure_ops(geom, &ops), &changed);
    sync_view(ti);
    return changed;
}

bool p6_text_input_paste(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom) {
    ush_text_measure_ops ops;
    bool changed = false;
    (void)ush_text_input_paste(open_control(ti), &clipboard, now_ms, viewport_w, measure_ops(geom, &ops), &changed);
    sync_view(ti);
    return changed;
}

bool p6_text_input_handle_key(p6_text_input *ti, SDL_Keycode key, SDL_Keymod mod,
                              uint64_t now_ms, float viewport_w, const p6_text_geom *geom,
                              bool *out_text_changed) {
    ush_key_event event = {.key = sdl_edit_key(key)};
    if ((mod & SDL_KMOD_SHIFT) != 0) event.mods |= USH_MOD_SHIFT;
    if ((mod & SDL_KMOD_CTRL) != 0) event.mods |= USH_MOD_CTRL;
    if ((mod & SDL_KMOD_ALT) != 0) event.mods |= USH_MOD_ALT;
    if (event.key == USH_KEY_X && (event.mods & (USH_MOD_CTRL | USH_MOD_ALT)) == USH_MOD_CTRL &&
        control(ti) != NULL) {
        bool changed = p6_text_input_cut(ti, now_ms, viewport_w, geom);
        if (out_text_changed != NULL) *out_text_changed = changed;
        return true;
    }
    ush_text_measure_ops ops;
    bool consumed = ush_text_input_handle_key(control(ti), event, &clipboard, now_ms, viewport_w,
                                              measure_ops(geom, &ops), out_text_changed);
    sync_view(ti);
    return consumed;
}

bool p6_text_input_mouse_down(p6_text_input *ti, float local_x, float viewport_w,
                              bool shift, uint64_t now_ms, const p6_text_geom *geom) {
    ush_text_measure_ops ops;
    bool handled = ush_text_input_mouse_down(open_control(ti), local_x, viewport_w, shift, now_ms, measure_ops(geom, &ops));
    sync_view(ti);
    return handled;
}

bool p6_text_input_mouse_move(p6_text_input *ti, float local_x, float viewport_w, const p6_text_geom *geom) {
    ush_text_measure_ops ops;
    if (!ush_text_input_mouse_move(control(ti), local_x, viewport_w, measure_ops(geom, &ops))) {
        return false;
    }
    sync_view(ti);
    return true;
}

bool p6_text_input_mouse_up(p6_text_input *ti) {
    return ush_text_input_mouse_up(control(ti));
}
