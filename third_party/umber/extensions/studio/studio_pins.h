/* Spatial node-anchored pin annotations, UAX #29 grapheme-wrapped card editor, edge tabs,
 * orthogonal leaders, reverse hit-testing, and JSON persistence. Zero mutable globals. */
#ifndef UMBER_STUDIO_PINS_H
#define UMBER_STUDIO_PINS_H

#include "studio.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct umber_studio_pins umber_studio_pins;

enum {
    UMBER_STUDIO_MAX_PINS = 128,
    UMBER_STUDIO_PIN_TEXT_MAX = 2048,
    UMBER_STUDIO_PIN_PATH_MAX = 512,
    UMBER_STUDIO_PIN_LABEL_MAX = 128,
    UMBER_STUDIO_PIN_COLUMNS = 46,
};

typedef enum umber_studio_pin_edit_op {
    UMBER_STUDIO_EDIT_LEFT = 0,
    UMBER_STUDIO_EDIT_RIGHT = 1,
    UMBER_STUDIO_EDIT_WORD_LEFT = 2,
    UMBER_STUDIO_EDIT_WORD_RIGHT = 3,
    UMBER_STUDIO_EDIT_UP = 4,
    UMBER_STUDIO_EDIT_DOWN = 5,
    UMBER_STUDIO_EDIT_HOME = 6,
    UMBER_STUDIO_EDIT_END = 7,
    UMBER_STUDIO_EDIT_BACKSPACE = 8,
    UMBER_STUDIO_EDIT_DELETE = 9,
    UMBER_STUDIO_EDIT_NEWLINE = 10,
} umber_studio_pin_edit_op;

typedef enum umber_studio_pin_format {
    UMBER_STUDIO_PINS_FMT_UMBER = 0,
    UMBER_STUDIO_PINS_FMT_COMPAT = 1,
} umber_studio_pin_format;

typedef enum umber_studio_pin_event {
    UMBER_STUDIO_PIN_EV_NONE = 0,
    UMBER_STUDIO_PIN_EV_CONSUMED = 1,
    UMBER_STUDIO_PIN_EV_DROP_REQUEST = 2,
    UMBER_STUDIO_PIN_EV_RETAKE_REQUEST = 3,
    UMBER_STUDIO_PIN_EV_REMOVED = 4,
    UMBER_STUDIO_PIN_EV_SAVED = 5,
    UMBER_STUDIO_PIN_EV_MOVED = 6,
    UMBER_STUDIO_PIN_EV_OPENED = 7,
    UMBER_STUDIO_PIN_EV_CLOSED = 8,
} umber_studio_pin_event;

typedef struct umber_studio_pin {
    int number;
    char view[64];
    char theme[32];
    uint64_t node_id;
    char node_label[UMBER_STUDIO_PIN_LABEL_MAX];
    float u, v;
    int shot_w, shot_h;
    char text[UMBER_STUDIO_PIN_TEXT_MAX];
    char shot_png[UMBER_STUDIO_PIN_PATH_MAX];
    char shot_umbf[UMBER_STUDIO_PIN_PATH_MAX];
    int resolved;
    float resolved_x, resolved_y;
    umber_rect node_box;
    umber_rect view_clip;
} umber_studio_pin;

/* Multi-line draft field keeping caret on grapheme boundaries with soft-wrap trailing state. */
typedef struct umber_studio_pin_field {
    char text[UMBER_STUDIO_PIN_TEXT_MAX];
    size_t len;
    size_t caret;
    int has_goal;
    int goal_col;
    int trailing;
} umber_studio_pin_field;

typedef struct umber_studio_pin_card_view {
    int top;
    int wrapped_count;
    int fits;
    int caret_piece;
    int caret_col;
    int caret_visible;
    umber_rect card_box;
    umber_rect retake_box;
    umber_rect remove_box;
    int hover_retake;
    int hover_remove;
} umber_studio_pin_card_view;

/* UAX #29 extended grapheme cluster boundaries (byte offsets including 0 and LEN). */
size_t umber_studio_grapheme_breaks(const char *utf8, size_t len, size_t *out_breaks, size_t cap);
size_t umber_studio_grapheme_next(const char *utf8, size_t len, size_t byte_off);
size_t umber_studio_grapheme_prev(const char *utf8, size_t len, size_t byte_off);
size_t umber_studio_word_next(const char *utf8, size_t len, size_t byte_off);
size_t umber_studio_word_prev(const char *utf8, size_t len, size_t byte_off);

/* Static metadata/header prefix wrap breaking at last space in latter half (col > cols / 2). */
size_t umber_studio_over_prefix(const char *utf8, int columns, int wrap);

/* Editable multi-line draft field operations preserving trailing soft-wrap spaces. */
void umber_studio_field_open(umber_studio_pin_field *f, const char *utf8);
int umber_studio_field_insert(umber_studio_pin_field *f, const char *utf8, size_t max_bytes);
int umber_studio_field_paste(umber_studio_pin_field *f, const char *utf8, size_t max_bytes);
int umber_studio_field_edit(umber_studio_pin_field *f, int cols, int op);
int umber_studio_field_wrap(const umber_studio_pin_field *f, int cols, size_t *starts, size_t *ends, int max_lines);
void umber_studio_field_caret_pos(const umber_studio_pin_field *f, int cols, int *out_row, int *out_col);
/* Formats a display line mapping unsupported clusters to U+25A1 without mutating raw UTF-8. */
size_t umber_studio_field_display_line(const char *utf8, size_t len, char *out, size_t cap);

/* Pins context lifecycle and state management. */
umber_studio_pins *umber_studio_pins_open(void);
void umber_studio_pins_close(umber_studio_pins *p);
void umber_studio_pins_reset(umber_studio_pins *p);
void umber_studio_pins_set_armed(umber_studio_pins *p, int armed);
int umber_studio_pins_armed(const umber_studio_pins *p);
void umber_studio_pins_set_banner(umber_studio_pins *p, const char *banner);

int umber_studio_pins_count(const umber_studio_pins *p);
const umber_studio_pin *umber_studio_pins_get(const umber_studio_pins *p, int index);
int umber_studio_pins_open_index(const umber_studio_pins *p);
int umber_studio_pins_set_open(umber_studio_pins *p, int index);
int umber_studio_pins_add(umber_studio_pins *p, const umber_studio_pin *desc);
int umber_studio_pins_remove(umber_studio_pins *p, int index);
int umber_studio_pins_set_resolved(umber_studio_pins *p, int index, int resolved, float x, float y, umber_rect node_box,
                                   umber_rect view_clip);
int umber_studio_pins_set_text(umber_studio_pins *p, int index, const char *text);
const umber_studio_pin_field *umber_studio_pins_draft(const umber_studio_pins *p);

/* Pre-overlay clean screenshot and UMBF capture handoff state machine. */
int umber_studio_pins_pending_shot(const umber_studio_pins *p);
int umber_studio_pins_request_retake(umber_studio_pins *p, int index);
void umber_studio_pins_complete_shot(umber_studio_pins *p, int index, const char *png_path, const char *umbf_path,
                                     int shot_w, int shot_h);

/* Layout, reverse-order hit-testing (0px then 4*d slop), pointer, keyboard, and focus handling. */
void umber_studio_pins_layout(umber_studio_pins *p, umber_studio_ctx *st, umber_rect canvas_rect, int frame_w,
                              int frame_h, float density);
int umber_studio_pins_badge_rect(const umber_studio_pins *p, int index, umber_rect *out_rect, int *out_is_edge);
int umber_studio_pins_hit_test(const umber_studio_pins *p, float logical_x, float logical_y);
int umber_studio_pins_pointer(umber_studio_pins *p, umber_studio_ctx *st, int kind, float logical_x, float logical_y,
                              int *out_index);
void umber_studio_pins_focus_lost(umber_studio_pins *p);
int umber_studio_pins_key(umber_studio_pins *p, int key_code, int mods);
int umber_studio_pins_text_input(umber_studio_pins *p, const char *utf8);
int umber_studio_pins_card_view(const umber_studio_pins *p, umber_studio_pin_card_view *out);
int umber_studio_pins_dragging(const umber_studio_pins *p);

/* Two-stage z-order draw: marks under Studio panel, open card (with re-drawn open badge) above. */
void umber_studio_pins_draw_marks(umber_studio_pins *p, umber_studio_ctx *st, const umber_studio_canvas_ops *ops,
                                  umber_rect canvas_rect, int frame_w, int frame_h, float density);
void umber_studio_pins_draw_card(umber_studio_pins *p, umber_studio_ctx *st, const umber_studio_canvas_ops *ops,
                                 umber_rect canvas_rect, int frame_w, int frame_h, float density);

/* JSON persistence supporting both umber-pins/1 and legacy compatible pin files. */
int umber_studio_pins_load_json(umber_studio_pins *p, const char *path, char *err, size_t err_cap);
int umber_studio_pins_save_json(const umber_studio_pins *p, const char *path, int format, char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif
