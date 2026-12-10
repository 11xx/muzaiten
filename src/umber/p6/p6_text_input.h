#ifndef P6_TEXT_INPUT_H
#define P6_TEXT_INPUT_H

/*
 * Single-line desktop text editing state machine with dynamic UTF-8 storage,
 * UAX #29 grapheme & word navigation, mouse hit-testing/drag/multi-click
 * selection, horizontal viewport scrolling, undo/redo coalescing, clipboard
 * integration, and IME preedit composition.
 */

#include <SDL3/SDL.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <umber.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct p6_text_geom {
    bool (*hit)(void *userdata, const char *text, uint32_t length, float x,
                umber_text_hit_result *out);
    bool (*caret)(void *userdata, const char *text, uint32_t length, uint32_t byte_offset,
                  umber_text_caret_rect *out);
    uint32_t (*sel_rects)(void *userdata, const char *text, uint32_t length,
                          uint32_t start_byte, uint32_t end_byte,
                          umber_text_sel_rect *out_rects, uint32_t capacity);
    void *userdata;
} p6_text_geom;

typedef struct p6_text_undo_entry {
    char *text;
    size_t len;
    size_t caret;
    size_t anchor;
} p6_text_undo_entry;

typedef struct p6_text_input {
    char *text;
    size_t len;
    size_t cap;
    size_t caret;
    size_t anchor;
    float scroll_x;
    bool focused;
    bool dragging;

    uint64_t last_click_ms;
    float last_click_x;
    int click_count;

    char *preedit;
    size_t preedit_len;
    size_t preedit_cap;
    int preedit_cursor;   /* Unicode codepoint index within preedit */
    int preedit_sel_len;  /* Unicode codepoint selection length within preedit */

    uint64_t caret_reset_ms;
    uint64_t last_edit_ms;
    size_t last_edit_caret;
    uint8_t last_edit_kind;

    p6_text_undo_entry *undo_stack;
    size_t undo_count;
    size_t undo_cap;
    p6_text_undo_entry *redo_stack;
    size_t redo_count;
    size_t redo_cap;
} p6_text_input;

void p6_text_input_init(p6_text_input *ti);
void p6_text_input_destroy(p6_text_input *ti);

const char *p6_text_input_text(const p6_text_input *ti);
bool p6_text_input_set_text(p6_text_input *ti, const char *utf8);
bool p6_text_input_clear(p6_text_input *ti);
void p6_text_input_reset(p6_text_input *ti);
void p6_text_input_select_all(p6_text_input *ti);
bool p6_text_input_has_selection(const p6_text_input *ti);
void p6_text_input_selection_range(const p6_text_input *ti, size_t *out_start, size_t *out_end);
void p6_text_input_set_focused(p6_text_input *ti, bool focused, uint64_t now_ms);

void p6_text_input_ensure_caret_visible(p6_text_input *ti, float viewport_w, const p6_text_geom *geom);

/* Inserts UTF-8 text (converting newlines to spaces), replacing any active selection. */
bool p6_text_input_insert_utf8(p6_text_input *ti, const char *utf8, size_t len,
                               uint64_t now_ms, float viewport_w, const p6_text_geom *geom);

/* Updates or clears IME preedit composition state (SDL_EVENT_TEXT_EDITING). */
bool p6_text_input_set_preedit(p6_text_input *ti, const char *preedit,
                               int cursor_cp, int sel_len_cp,
                               float viewport_w, const p6_text_geom *geom);
void p6_text_input_clear_preedit(p6_text_input *ti);
size_t p6_text_input_preedit_cursor_byte(const p6_text_input *ti);

/* Allocates composed display string (text with preedit spliced at caret).
 * Caller must free() the returned buffer if non-NULL. */
char *p6_text_input_compose_alloc(const p6_text_input *ti, size_t *out_len,
                                  size_t *out_preedit_start, size_t *out_preedit_end,
                                  size_t *out_caret_byte);

bool p6_text_input_undo(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom);
bool p6_text_input_redo(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom);
bool p6_text_input_copy(const p6_text_input *ti);
bool p6_text_input_cut(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom);
bool p6_text_input_paste(p6_text_input *ti, uint64_t now_ms, float viewport_w, const p6_text_geom *geom);

/* Handles editing/navigation/clipboard/undo keys. Returns true if consumed.
 * Enter, Escape, Tab, Up, and Down are left unconsumed for host widgets. */
bool p6_text_input_handle_key(p6_text_input *ti, SDL_Keycode key, SDL_Keymod mod,
                              uint64_t now_ms, float viewport_w, const p6_text_geom *geom,
                              bool *out_text_changed);

/* Pointer interaction: local_x is mouse X relative to text viewport left edge. */
bool p6_text_input_mouse_down(p6_text_input *ti, float local_x, float viewport_w,
                              bool shift, uint64_t now_ms, const p6_text_geom *geom);
bool p6_text_input_mouse_move(p6_text_input *ti, float local_x, float viewport_w,
                              const p6_text_geom *geom);
bool p6_text_input_mouse_up(p6_text_input *ti);

#ifdef __cplusplus
}
#endif

#endif
