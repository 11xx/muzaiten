#ifndef P6_CONTROLS_H
#define P6_CONTROLS_H

/*
 * p6_controls public C11/C++26 interface for desktop input and form controls
 * (P6b protected password field and P6c minimal form primitives).
 *
 * Standing defaults:
 * - Ownership: controls perform zero heap allocations and hold no hidden
 *   mutable global or thread-local state. Callers own control structs, password
 *   backing buffers, option tables, layout contexts, and draw scratch buffers.
 * - Borrows: UTF-8 text slices and option arrays passed to mutators or layout
 *   calls are borrowed only for the duration of the call, except label/option
 *   pointers stored on p6_toggle, p6_select, and p6_numeric which must outlive
 *   the control.
 * - Nullability & out-parameters: pointer arguments must be non-null unless
 *   explicitly documented nullable. Out-parameters remain unchanged on failure.
 * - Security: p6_password_field refuses clipboard export (P6_ERR_PROTECTED),
 *   never exposes plaintext in snapshots or diagnostics, renders bullets by
 *   default, and wipes backing storage with p6_secure_zero on shrink, clear,
 *   and deinit.
 * - Units: geometry coordinates and dimensions are IEEE-754 floats in layout
 *   pixels.
 */

#include <SDL3/SDL.h>
#include <assert.h>
#include <gishur.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <umber.h>

#ifdef __cplusplus
extern "C" {
#endif

#define P6_MOD_NONE UINT32_C(0)
#define P6_MOD_SHIFT (UINT32_C(1) << 0)
#define P6_MOD_CTRL (UINT32_C(1) << 1)
#define P6_MOD_ALT (UINT32_C(1) << 2)
#define P6_MOD_SUPER (UINT32_C(1) << 3)

enum {
    P6_PASSWORD_SNAPSHOT_MAX_BYTES = 384,
    P6_NUMERIC_TEXT_CAP = 64,
    P6_NUMERIC_NOTE_CAP = 192,
    P6_SELECT_MAX_OPTIONS = 16,
    P6_SHEET_MAX_COMMANDS = 192,
    P6_SHEET_MAX_CLIPS = 8,
    P6_SHEET_SCRATCH_TEXT_CAP = 512,
};

typedef enum p6_status {
    P6_OK = 0,
    P6_ERR_INVALID_ARG,
    P6_ERR_INVALID_UTF8,
    P6_ERR_NO_CAPACITY,
    P6_ERR_PROTECTED,
    P6_ERR_OUT_OF_RANGE,
    P6_ERR_PARSE,
    P6_ERR_LAYOUT,
    P6_ERR_RENDER,
    P6_ERR_IO,
} p6_status;

enum {
    P6_STATUS_COUNT = P6_ERR_IO + 1,
};

typedef enum p6_key {
    P6_KEY_NONE = 0,
    P6_KEY_BACKSPACE,
    P6_KEY_DELETE,
    P6_KEY_LEFT,
    P6_KEY_RIGHT,
    P6_KEY_UP,
    P6_KEY_DOWN,
    P6_KEY_HOME,
    P6_KEY_END,
    P6_KEY_ENTER,
    P6_KEY_SPACE,
    P6_KEY_ESCAPE,
    P6_KEY_TAB,
    P6_KEY_A,
    P6_KEY_C,
    P6_KEY_X,
    P6_KEY_V,
    P6_KEY_PLUS,
    P6_KEY_MINUS,
} p6_key;

typedef enum p6_step_mode {
    P6_STEP_NORMAL = 0,
    P6_STEP_FINE,
    P6_STEP_COARSE,
} p6_step_mode;

typedef struct p6_rect {
    float x;
    float y;
    float width;
    float height;
} p6_rect;

typedef struct p6_key_event {
    p6_key key;
    uint32_t mods;
} p6_key_event;

/* Caller owns backing_buf for the lifetime of the password field. */
typedef struct p6_password_field {
    uint64_t id;
    const char *label;
    uint32_t label_len;
    char *backing_buf;
    size_t backing_cap;
    size_t byte_len;
    size_t caret_byte;
    size_t anchor_byte;
    bool focused;
    bool reveal;
} p6_password_field;

typedef struct p6_password_snapshot {
    uint64_t id;
    const char *role;
    bool is_protected;
    bool focused;
    bool revealed;
    uint32_t masked_length;
    uint32_t caret_index;
    uint32_t sel_start;
    uint32_t sel_end;
    uint32_t masked_text_len;
    char masked_text[P6_PASSWORD_SNAPSHOT_MAX_BYTES];
} p6_password_snapshot;

typedef struct p6_toggle {
    uint64_t id;
    const char *label;
    uint32_t label_len;
    bool checked;
    bool focused;
} p6_toggle;

typedef struct p6_toggle_snapshot {
    uint64_t id;
    const char *role;
    const char *label;
    uint32_t label_len;
    bool checked;
    bool focused;
} p6_toggle_snapshot;

typedef struct p6_select_option {
    const char *label;
    uint32_t label_len;
} p6_select_option;

typedef struct p6_select {
    uint64_t id;
    const char *label;
    uint32_t label_len;
    const p6_select_option *options;
    uint32_t option_count;
    uint32_t selected_index;
    uint32_t highlighted_index;
    bool expanded;
    bool focused;
    bool popover_flipped;
} p6_select;

typedef struct p6_select_snapshot {
    uint64_t id;
    const char *role;
    const char *label;
    uint32_t label_len;
    const char *selected_label;
    uint32_t selected_label_len;
    uint32_t selected_index;
    uint32_t highlighted_index;
    uint32_t option_count;
    bool expanded;
    bool focused;
    bool popover_flipped;
} p6_select_snapshot;

typedef struct p6_numeric_config {
    uint64_t id;
    const char *label;
    uint32_t label_len;
    double initial_value;
    double min_value;
    double max_value;
    double step;
    double fine_step;
    double coarse_step;
    uint32_t precision;
    bool is_integer;
} p6_numeric_config;

typedef struct p6_numeric {
    uint64_t id;
    const char *label;
    uint32_t label_len;
    double value;
    double min_value;
    double max_value;
    double step;
    double fine_step;
    double coarse_step;
    uint32_t precision;
    bool is_integer;
    bool focused;
    bool editing;
    bool clamped;
    bool parse_error;
    uint32_t text_len;
    char text[P6_NUMERIC_TEXT_CAP];
    uint32_t clamp_note_len;
    char clamp_note[P6_NUMERIC_NOTE_CAP];
} p6_numeric;

typedef struct p6_numeric_snapshot {
    uint64_t id;
    const char *role;
    const char *label;
    uint32_t label_len;
    double value;
    double min_value;
    double max_value;
    double step;
    bool is_integer;
    bool focused;
    bool clamped;
    bool parse_error;
    uint32_t display_text_len;
    char display_text[P6_NUMERIC_TEXT_CAP];
    uint32_t clamp_note_len;
    char clamp_note[P6_NUMERIC_NOTE_CAP];
} p6_numeric_snapshot;

typedef struct p6_sheet {
    const char *title;
    uint32_t title_len;
    const char *subtitle;
    uint32_t subtitle_len;
    p6_password_field password;
    p6_toggle toggle;
    p6_select select;
    p6_numeric numeric;
    bool place_select_last;
} p6_sheet;

typedef struct p6_sheet_geometry {
    p6_rect viewport;
    p6_rect sheet_card;
    p6_rect header_box;
    p6_rect password_label;
    p6_rect password_field;
    p6_rect toggle_row;
    p6_rect toggle_switch;
    p6_rect select_label;
    p6_rect select_trigger;
    p6_rect select_popover;
    p6_rect select_options[P6_SELECT_MAX_OPTIONS];
    uint32_t select_option_count;
    bool popover_visible;
    bool popover_flipped;
    p6_rect numeric_label;
    p6_rect numeric_dec_btn;
    p6_rect numeric_field;
    p6_rect numeric_inc_btn;
    p6_rect numeric_note_box;
    bool numeric_note_visible;
} p6_sheet_geometry;

/* Caller-owned command and text buffer backing an emitted umber_frame. */
typedef struct p6_draw_list {
    umber_command commands[P6_SHEET_MAX_COMMANDS];
    uint32_t command_count;
    int32_t clips[P6_SHEET_MAX_CLIPS * 4];
    uint32_t clip_count;
    char password_text[P6_SHEET_SCRATCH_TEXT_CAP];
    uint32_t password_text_len;
    char aux_text[P6_SHEET_SCRATCH_TEXT_CAP];
    uint32_t aux_text_len;
    umber_frame frame;
} p6_draw_list;

static_assert(sizeof(p6_rect) == 16, "p6_rect must remain 16 bytes");

static inline bool p6_rect_contains(p6_rect rect, float px, float py) {
    return px >= rect.x && px < (rect.x + rect.width) && py >= rect.y && py < (rect.y + rect.height);
}

const char *p6_status_name(p6_status status);

/* Volatile non-elidable wipe safe to call on NULL when len == 0. */
void p6_secure_zero(void *ptr, size_t len);

/* P6b: Protected password field lifecycle, editing, snapshots, and SDL3 hints. */
p6_status p6_password_init(p6_password_field *field, uint64_t id, const char *label, uint32_t label_len,
                           char *backing_buf, size_t backing_cap);
void p6_password_clear(p6_password_field *field);
void p6_password_deinit(p6_password_field *field);
void p6_password_set_focused(p6_password_field *field, bool focused);
void p6_password_set_reveal(p6_password_field *field, bool reveal);

p6_status p6_password_insert_utf8(p6_password_field *field, const char *utf8, size_t len);
p6_status p6_password_backspace(p6_password_field *field);
p6_status p6_password_delete(p6_password_field *field);
p6_status p6_password_move_left(p6_password_field *field, bool extend_selection);
p6_status p6_password_move_right(p6_password_field *field, bool extend_selection);
p6_status p6_password_move_home(p6_password_field *field, bool extend_selection);
p6_status p6_password_move_end(p6_password_field *field, bool extend_selection);
p6_status p6_password_select_all(p6_password_field *field);

/* Copy and cut refuse plaintext export; cut clears active selection first. */
p6_status p6_password_copy(const p6_password_field *field, char *out_buf, size_t cap, size_t *out_len);
p6_status p6_password_cut(p6_password_field *field, char *out_buf, size_t cap, size_t *out_len);
p6_status p6_password_handle_key(p6_password_field *field, p6_key_event event, char *out_clipboard,
                                 size_t clipboard_cap, size_t *out_clipboard_len);

uint32_t p6_password_grapheme_count(const p6_password_field *field);
p6_status p6_password_format_masked(const p6_password_field *field, char *out_buf, size_t cap, size_t *out_len);
p6_status p6_password_snapshot_read(const p6_password_field *field, p6_password_snapshot *out_snap);
p6_status p6_password_snapshot_format(const p6_password_snapshot *snap, char *out_buf, size_t cap, size_t *out_len);

/* SDL3 Wayland text-input properties helpers for hidden password entry. */
p6_status p6_password_configure_sdl3_text_input(SDL_PropertiesID props);
p6_status p6_password_create_sdl3_text_input_props(SDL_PropertiesID *out_props);
p6_status p6_password_start_sdl3_text_input(SDL_Window *window);

/* P6c: Toggle primitive. */
p6_status p6_toggle_init(p6_toggle *toggle, uint64_t id, const char *label, uint32_t label_len, bool initial_checked);
void p6_toggle_set_focused(p6_toggle *toggle, bool focused);
void p6_toggle_set_checked(p6_toggle *toggle, bool checked);
bool p6_toggle_activate(p6_toggle *toggle);
bool p6_toggle_handle_key(p6_toggle *toggle, p6_key_event event);
bool p6_toggle_handle_pointer(p6_toggle *toggle, p6_rect hit_rect, float px, float py, bool pressed);
p6_status p6_toggle_snapshot_read(const p6_toggle *toggle, p6_toggle_snapshot *out_snap);
p6_status p6_toggle_snapshot_format(const p6_toggle_snapshot *snap, char *out_buf, size_t cap, size_t *out_len);

/* P6c: Select primitive with collision-aware gishur popover state. */
p6_status p6_select_init(p6_select *select, uint64_t id, const char *label, uint32_t label_len,
                         const p6_select_option *options, uint32_t option_count, uint32_t initial_index);
void p6_select_set_focused(p6_select *select, bool focused);
void p6_select_set_expanded(p6_select *select, bool expanded);
bool p6_select_handle_key(p6_select *select, p6_key_event event);
bool p6_select_handle_pointer(p6_select *select, p6_rect trigger_rect, p6_rect popover_rect,
                              const p6_rect *option_rects, uint32_t option_rect_count, float px, float py,
                              bool pressed);
p6_status p6_select_snapshot_read(const p6_select *select, p6_select_snapshot *out_snap);
p6_status p6_select_snapshot_format(const p6_select_snapshot *snap, char *out_buf, size_t cap, size_t *out_len);

/* P6c: Bounded numeric stepper and typed entry with explicit non-silent clamp. */
p6_status p6_numeric_init(p6_numeric *numeric, const p6_numeric_config *config);
void p6_numeric_set_focused(p6_numeric *numeric, bool focused);
p6_status p6_numeric_set_value(p6_numeric *numeric, double requested);
p6_status p6_numeric_step(p6_numeric *numeric, int delta_steps, p6_step_mode mode);
p6_status p6_numeric_set_text(p6_numeric *numeric, const char *utf8, size_t len);
p6_status p6_numeric_insert_utf8(p6_numeric *numeric, const char *utf8, size_t len);
p6_status p6_numeric_backspace(p6_numeric *numeric);
p6_status p6_numeric_commit(p6_numeric *numeric);
void p6_numeric_cancel_edit(p6_numeric *numeric);
p6_status p6_numeric_handle_key(p6_numeric *numeric, p6_key_event event);
bool p6_numeric_handle_pointer(p6_numeric *numeric, p6_rect field_rect, p6_rect dec_rect, p6_rect inc_rect, float px,
                               float py, bool pressed);
p6_status p6_numeric_snapshot_read(const p6_numeric *numeric, p6_numeric_snapshot *out_snap);
p6_status p6_numeric_snapshot_format(const p6_numeric_snapshot *snap, char *out_buf, size_t cap, size_t *out_len);

/* Stage 1 auth/settings sheet layout (gishur) and draw bridge (umber). */
p6_status p6_sheet_layout(gishur_ctx *layout_ctx, umber *text_core, p6_sheet *sheet, float viewport_w, float viewport_h,
                          p6_sheet_geometry *out_geom);
p6_status p6_sheet_build_commands(const p6_sheet *sheet, const p6_sheet_geometry *geom, umber *text_core,
                                  p6_draw_list *out_list);
void p6_draw_list_wipe(p6_draw_list *list);
p6_status p6_sheet_layout_and_draw(gishur_ctx *layout_ctx, umber *core, umber_target *target, p6_sheet *sheet,
                                   int width, int height, p6_sheet_geometry *out_geom);

#ifdef __cplusplus
}
#endif

#endif
