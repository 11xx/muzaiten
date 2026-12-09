#include "p6_controls.h"

#include <string.h>

#include "p6_utf8.h"

static void password_selection_bytes(const p6_password_field *field, size_t *out_start, size_t *out_end) {
    if (field->anchor_byte <= field->caret_byte) {
        *out_start = field->anchor_byte;
        *out_end = field->caret_byte;
    } else {
        *out_start = field->caret_byte;
        *out_end = field->anchor_byte;
    }
}

static bool password_delete_range(p6_password_field *field, size_t start, size_t end) {
    if (end <= start || end > field->byte_len) {
        return false;
    }
    size_t old_len = field->byte_len;
    size_t removed = end - start;
    size_t tail = old_len - end;
    if (tail > 0U) {
        memmove(field->backing_buf + start, field->backing_buf + end, tail);
    }
    size_t new_len = old_len - removed;
    p6_secure_zero(field->backing_buf + new_len, removed);
    field->byte_len = new_len;
    field->caret_byte = start;
    field->anchor_byte = start;
    return true;
}

p6_status p6_password_init(p6_password_field *field, uint64_t id, const char *label, uint32_t label_len,
                           char *backing_buf, size_t backing_cap) {
    if (field == NULL || backing_buf == NULL || backing_cap == 0U || (label == NULL && label_len > 0U)) {
        return P6_ERR_INVALID_ARG;
    }
    p6_secure_zero(backing_buf, backing_cap);
    *field = (p6_password_field){
        .id = id,
        .label = label,
        .label_len = label_len,
        .backing_buf = backing_buf,
        .backing_cap = backing_cap,
        .byte_len = 0U,
        .caret_byte = 0U,
        .anchor_byte = 0U,
        .focused = false,
        .reveal = false,
    };
    return P6_OK;
}

void p6_password_clear(p6_password_field *field) {
    if (field == NULL) {
        return;
    }
    p6_secure_zero(field->backing_buf, field->backing_cap);
    field->byte_len = 0U;
    field->caret_byte = 0U;
    field->anchor_byte = 0U;
}

void p6_password_deinit(p6_password_field *field) {
    if (field == NULL) {
        return;
    }
    p6_secure_zero(field->backing_buf, field->backing_cap);
    p6_secure_zero(field, sizeof *field);
}

void p6_password_set_focused(p6_password_field *field, bool focused) {
    if (field != NULL) {
        field->focused = focused;
    }
}

void p6_password_set_reveal(p6_password_field *field, bool reveal) {
    if (field != NULL) {
        field->reveal = reveal;
    }
}

p6_status p6_password_insert_utf8(p6_password_field *field, const char *utf8, size_t len) {
    if (field == NULL || field->backing_buf == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    p6_status valid = p6_utf8_validate_single_line(utf8, len);
    if (valid != P6_OK) {
        return valid;
    }
    size_t sel_start = 0U;
    size_t sel_end = 0U;
    password_selection_bytes(field, &sel_start, &sel_end);
    size_t sel_len = sel_end - sel_start;
    size_t kept = field->byte_len - sel_len;
    if (len > field->backing_cap || kept > field->backing_cap - len) {
        return P6_ERR_NO_CAPACITY;
    }

    size_t old_len = field->byte_len;
    size_t tail = old_len - sel_end;
    size_t new_len = kept + len;
    if (tail > 0U && sel_start + len != sel_end) {
        memmove(field->backing_buf + sel_start + len, field->backing_buf + sel_end, tail);
    }
    if (len > 0U) {
        memcpy(field->backing_buf + sel_start, utf8, len);
    }
    if (new_len < old_len) {
        p6_secure_zero(field->backing_buf + new_len, old_len - new_len);
    }
    field->byte_len = new_len;
    field->caret_byte = sel_start + len;
    field->anchor_byte = field->caret_byte;
    return P6_OK;
}

p6_status p6_password_backspace(p6_password_field *field) {
    if (field == NULL || field->backing_buf == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    size_t sel_start = 0U;
    size_t sel_end = 0U;
    password_selection_bytes(field, &sel_start, &sel_end);
    if (sel_end > sel_start) {
        (void)password_delete_range(field, sel_start, sel_end);
        return P6_OK;
    }
    if (field->caret_byte == 0U) {
        return P6_OK;
    }
    size_t prev = p6_utf8_prev_grapheme(field->backing_buf, field->byte_len, field->caret_byte);
    (void)password_delete_range(field, prev, field->caret_byte);
    return P6_OK;
}

p6_status p6_password_delete(p6_password_field *field) {
    if (field == NULL || field->backing_buf == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    size_t sel_start = 0U;
    size_t sel_end = 0U;
    password_selection_bytes(field, &sel_start, &sel_end);
    if (sel_end > sel_start) {
        (void)password_delete_range(field, sel_start, sel_end);
        return P6_OK;
    }
    if (field->caret_byte >= field->byte_len) {
        return P6_OK;
    }
    size_t next = p6_utf8_next_grapheme(field->backing_buf, field->byte_len, field->caret_byte);
    (void)password_delete_range(field, field->caret_byte, next);
    return P6_OK;
}

p6_status p6_password_move_left(p6_password_field *field, bool extend_selection) {
    if (field == NULL || field->backing_buf == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    size_t sel_start = 0U;
    size_t sel_end = 0U;
    password_selection_bytes(field, &sel_start, &sel_end);
    if (!extend_selection && sel_end > sel_start) {
        field->caret_byte = sel_start;
        field->anchor_byte = sel_start;
        return P6_OK;
    }
    if (field->caret_byte > 0U) {
        field->caret_byte = p6_utf8_prev_grapheme(field->backing_buf, field->byte_len, field->caret_byte);
    }
    if (!extend_selection) {
        field->anchor_byte = field->caret_byte;
    }
    return P6_OK;
}

p6_status p6_password_move_right(p6_password_field *field, bool extend_selection) {
    if (field == NULL || field->backing_buf == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    size_t sel_start = 0U;
    size_t sel_end = 0U;
    password_selection_bytes(field, &sel_start, &sel_end);
    if (!extend_selection && sel_end > sel_start) {
        field->caret_byte = sel_end;
        field->anchor_byte = sel_end;
        return P6_OK;
    }
    if (field->caret_byte < field->byte_len) {
        field->caret_byte = p6_utf8_next_grapheme(field->backing_buf, field->byte_len, field->caret_byte);
    }
    if (!extend_selection) {
        field->anchor_byte = field->caret_byte;
    }
    return P6_OK;
}

p6_status p6_password_move_home(p6_password_field *field, bool extend_selection) {
    if (field == NULL || field->backing_buf == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    field->caret_byte = 0U;
    if (!extend_selection) {
        field->anchor_byte = 0U;
    }
    return P6_OK;
}

p6_status p6_password_move_end(p6_password_field *field, bool extend_selection) {
    if (field == NULL || field->backing_buf == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    field->caret_byte = field->byte_len;
    if (!extend_selection) {
        field->anchor_byte = field->byte_len;
    }
    return P6_OK;
}

p6_status p6_password_select_all(p6_password_field *field) {
    if (field == NULL || field->backing_buf == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    field->anchor_byte = 0U;
    field->caret_byte = field->byte_len;
    return P6_OK;
}

p6_status p6_password_copy(const p6_password_field *field, char *out_buf, size_t cap, size_t *out_len) {
    (void)out_buf;
    (void)cap;
    (void)out_len;
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    return P6_ERR_PROTECTED;
}

p6_status p6_password_cut(p6_password_field *field, char *out_buf, size_t cap, size_t *out_len) {
    (void)out_buf;
    (void)cap;
    (void)out_len;
    if (field == NULL || field->backing_buf == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    size_t sel_start = 0U;
    size_t sel_end = 0U;
    password_selection_bytes(field, &sel_start, &sel_end);
    if (sel_end > sel_start) {
        (void)password_delete_range(field, sel_start, sel_end);
    }
    return P6_ERR_PROTECTED;
}

p6_status p6_password_handle_key(p6_password_field *field, p6_key_event event, char *out_clipboard,
                                 size_t clipboard_cap, size_t *out_clipboard_len) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    bool ctrl = (event.mods & P6_MOD_CTRL) != 0U;
    bool shift = (event.mods & P6_MOD_SHIFT) != 0U;

    if (ctrl) {
        if (event.key == P6_KEY_C) {
            return p6_password_copy(field, out_clipboard, clipboard_cap, out_clipboard_len);
        }
        if (event.key == P6_KEY_X) {
            return p6_password_cut(field, out_clipboard, clipboard_cap, out_clipboard_len);
        }
        if (event.key == P6_KEY_A) {
            return p6_password_select_all(field);
        }
        return P6_OK;
    }

    switch (event.key) {
    case P6_KEY_BACKSPACE:
        return p6_password_backspace(field);
    case P6_KEY_DELETE:
        return p6_password_delete(field);
    case P6_KEY_LEFT:
        return p6_password_move_left(field, shift);
    case P6_KEY_RIGHT:
        return p6_password_move_right(field, shift);
    case P6_KEY_HOME:
        return p6_password_move_home(field, shift);
    case P6_KEY_END:
        return p6_password_move_end(field, shift);
    default:
        return P6_OK;
    }
}

uint32_t p6_password_grapheme_count(const p6_password_field *field) {
    if (field == NULL || field->backing_buf == NULL) {
        return 0U;
    }
    return p6_utf8_count_graphemes(field->backing_buf, field->byte_len);
}

p6_status p6_password_format_masked(const p6_password_field *field, char *out_buf, size_t cap, size_t *out_len) {
    if (field == NULL || out_buf == NULL || cap == 0U) {
        return P6_ERR_INVALID_ARG;
    }
    static const char bullet[3] = {'\xE2', '\x80', '\xA2'};
    uint32_t count = p6_password_grapheme_count(field);
    size_t needed = (size_t)count * sizeof bullet;
    if (needed + 1U > cap) {
        return P6_ERR_NO_CAPACITY;
    }
    for (uint32_t i = 0U; i < count; i++) {
        memcpy(out_buf + (size_t)i * sizeof bullet, bullet, sizeof bullet);
    }
    out_buf[needed] = '\0';
    if (out_len != NULL) {
        *out_len = needed;
    }
    return P6_OK;
}

p6_status p6_password_snapshot_read(const p6_password_field *field, p6_password_snapshot *out_snap) {
    if (field == NULL || out_snap == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    p6_password_snapshot snap = {0};
    snap.id = field->id;
    snap.role = "password";
    snap.is_protected = true;
    snap.focused = field->focused;
    snap.revealed = field->reveal;

    uint32_t count = p6_password_grapheme_count(field);
    size_t sel_start_b = 0U;
    size_t sel_end_b = 0U;
    password_selection_bytes(field, &sel_start_b, &sel_end_b);

    snap.masked_length = count;
    snap.caret_index = p6_utf8_grapheme_index_at(field->backing_buf, field->byte_len, field->caret_byte);
    snap.sel_start = p6_utf8_grapheme_index_at(field->backing_buf, field->byte_len, sel_start_b);
    snap.sel_end = p6_utf8_grapheme_index_at(field->backing_buf, field->byte_len, sel_end_b);

    static const char bullet[3] = {'\xE2', '\x80', '\xA2'};
    uint32_t max_bullets = (uint32_t)((sizeof snap.masked_text - 1U) / sizeof bullet);
    uint32_t emit = count < max_bullets ? count : max_bullets;
    for (uint32_t i = 0U; i < emit; i++) {
        memcpy(snap.masked_text + (size_t)i * sizeof bullet, bullet, sizeof bullet);
    }
    snap.masked_text_len = emit * (uint32_t)sizeof bullet;
    snap.masked_text[snap.masked_text_len] = '\0';

    *out_snap = snap;
    return P6_OK;
}

p6_status p6_password_snapshot_format(const p6_password_snapshot *snap, char *out_buf, size_t cap, size_t *out_len) {
    if (snap == NULL || out_buf == NULL || cap == 0U) {
        return P6_ERR_INVALID_ARG;
    }
    p6_json_writer w;
    p6_json_init(&w, out_buf, cap);
    p6_json_raw(&w, "{\"id\":");
    p6_json_u64(&w, snap->id);
    p6_json_raw(&w, ",\"role\":");
    p6_json_quoted(&w, snap->role != NULL ? snap->role : "password",
                   snap->role != NULL ? strlen(snap->role) : strlen("password"));
    p6_json_raw(&w, ",\"protected\":");
    p6_json_bool(&w, snap->is_protected);
    p6_json_raw(&w, ",\"focused\":");
    p6_json_bool(&w, snap->focused);
    p6_json_raw(&w, ",\"revealed\":");
    p6_json_bool(&w, snap->revealed);
    p6_json_raw(&w, ",\"masked_length\":");
    p6_json_u32(&w, snap->masked_length);
    p6_json_raw(&w, ",\"caret\":");
    p6_json_u32(&w, snap->caret_index);
    p6_json_raw(&w, ",\"sel_start\":");
    p6_json_u32(&w, snap->sel_start);
    p6_json_raw(&w, ",\"sel_end\":");
    p6_json_u32(&w, snap->sel_end);
    p6_json_raw(&w, ",\"masked\":");
    p6_json_quoted(&w, snap->masked_text, snap->masked_text_len);
    p6_json_raw(&w, "}");
    return p6_json_finish(&w, out_len);
}

p6_status p6_password_configure_sdl3_text_input(SDL_PropertiesID props) {
    if (props == 0U) {
        return P6_ERR_INVALID_ARG;
    }
    if (!SDL_SetNumberProperty(props, SDL_PROP_TEXTINPUT_TYPE_NUMBER,
                               (Sint64)SDL_TEXTINPUT_TYPE_TEXT_PASSWORD_HIDDEN)) {
        return P6_ERR_IO;
    }
    if (!SDL_SetBooleanProperty(props, SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN, false)) {
        return P6_ERR_IO;
    }
    if (!SDL_SetNumberProperty(props, SDL_PROP_TEXTINPUT_CAPITALIZATION_NUMBER, (Sint64)SDL_CAPITALIZE_NONE)) {
        return P6_ERR_IO;
    }
    if (!SDL_SetBooleanProperty(props, SDL_PROP_TEXTINPUT_MULTILINE_BOOLEAN, false)) {
        return P6_ERR_IO;
    }
    return P6_OK;
}

p6_status p6_password_create_sdl3_text_input_props(SDL_PropertiesID *out_props) {
    if (out_props == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    SDL_PropertiesID props = SDL_CreateProperties();
    if (props == 0U) {
        return P6_ERR_IO;
    }
    p6_status status = p6_password_configure_sdl3_text_input(props);
    if (status != P6_OK) {
        SDL_DestroyProperties(props);
        return status;
    }
    *out_props = props;
    return P6_OK;
}

p6_status p6_password_start_sdl3_text_input(SDL_Window *window) {
    if (window == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    SDL_PropertiesID props = 0U;
    p6_status status = p6_password_create_sdl3_text_input_props(&props);
    if (status != P6_OK) {
        return status;
    }
    bool started = SDL_StartTextInputWithProperties(window, props);
    SDL_DestroyProperties(props);
    return started ? P6_OK : P6_ERR_IO;
}
