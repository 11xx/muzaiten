#include "p6_shell.h"
#include "p6_utf8.h"

#include <string.h>

static ush_password shell_password(const p6_password_field *field) {
    return (ush_password){
        .backing_buf = field->backing_buf,
        .backing_cap = field->backing_cap,
        .byte_len = field->byte_len,
        .caret_byte = field->caret_byte,
        .anchor_byte = field->anchor_byte,
        .focused = field->focused,
        .reveal = field->reveal,
    };
}

static void sync_password(p6_password_field *field, const ush_password *control) {
    field->backing_buf = control->backing_buf;
    field->backing_cap = control->backing_cap;
    field->byte_len = control->byte_len;
    field->caret_byte = control->caret_byte;
    field->anchor_byte = control->anchor_byte;
    field->focused = control->focused;
    field->reveal = control->reveal;
}

p6_status p6_password_init(p6_password_field *field, uint64_t id, const char *label, uint32_t label_len,
                           char *backing_buf, size_t backing_cap) {
    if (field == NULL || (label == NULL && label_len > 0U)) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control;
    ush_status status = ush_password_init(&control, backing_buf, backing_cap);
    if (status == USH_OK) {
        *field = (p6_password_field){.id = id, .label = label, .label_len = label_len};
        sync_password(field, &control);
    }
    return p6_shell_status(status);
}

void p6_password_deinit(p6_password_field *field) {
    if (field != NULL) {
        ush_password control = shell_password(field);
        ush_password_deinit(&control);
        ush_secure_zero(field, sizeof *field);
    }
}

void p6_password_clear(p6_password_field *field) {
    if (field != NULL) {
        ush_password control = shell_password(field);
        ush_password_clear(&control);
        sync_password(field, &control);
    }
}

void p6_password_set_focused(p6_password_field *field, bool focused) {
    if (field != NULL) {
        ush_password control = shell_password(field);
        ush_password_set_focused(&control, focused);
        sync_password(field, &control);
    }
}

void p6_password_set_reveal(p6_password_field *field, bool reveal) {
    if (field != NULL) {
        ush_password control = shell_password(field);
        ush_password_set_reveal(&control, reveal);
        sync_password(field, &control);
    }
}

p6_status p6_password_insert_utf8(p6_password_field *field, const char *utf8, size_t len) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_insert_utf8(&control, utf8, len);
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_backspace(p6_password_field *field) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_backspace(&control);
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_delete(p6_password_field *field) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_delete(&control);
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_move_left(p6_password_field *field, bool extend_selection) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_move_left(&control, extend_selection);
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_move_right(p6_password_field *field, bool extend_selection) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_move_right(&control, extend_selection);
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_move_home(p6_password_field *field, bool extend_selection) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_move_home(&control, extend_selection);
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_move_end(p6_password_field *field, bool extend_selection) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_move_end(&control, extend_selection);
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_select_all(p6_password_field *field) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_select_all(&control);
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_cut(p6_password_field *field, char *out_buf, size_t cap, size_t *out_len) {
    (void)out_buf;
    (void)cap;
    (void)out_len;
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_cut(&control);
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_handle_key(p6_password_field *field, p6_key_event event, char *out_clipboard,
                                 size_t clipboard_cap, size_t *out_clipboard_len) {
    (void)out_clipboard;
    (void)clipboard_cap;
    (void)out_clipboard_len;
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_status status = ush_password_handle_key(&control, p6_shell_key(event));
    sync_password(field, &control);
    return p6_shell_status(status);
}

p6_status p6_password_copy(const p6_password_field *field, char *out_buf, size_t cap, size_t *out_len) {
    (void)out_buf;
    (void)cap;
    (void)out_len;
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    return p6_shell_status(ush_password_copy(&control));
}

uint32_t p6_password_grapheme_count(const p6_password_field *field) {
    if (field == NULL) {
        return 0U;
    }
    ush_password control = shell_password(field);
    return ush_password_grapheme_count(&control);
}

p6_status p6_password_format_masked(const p6_password_field *field, char *out_buf, size_t cap, size_t *out_len) {
    if (field == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    return p6_shell_status(ush_password_format_masked(&control, out_buf, cap, out_len));
}

p6_status p6_password_snapshot_read(const p6_password_field *field, p6_password_snapshot *out_snap) {
    if (field == NULL || out_snap == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_password control = shell_password(field);
    ush_password_snapshot snapshot;
    ush_status status = ush_password_snapshot_read(&control, &snapshot);
    if (status != USH_OK) {
        return p6_shell_status(status);
    }

    p6_password_snapshot snap = {
        .id = field->id,
        .role = "password",
        .is_protected = snapshot.is_protected,
        .focused = snapshot.focused,
        .revealed = snapshot.revealed,
        .masked_length = snapshot.masked_length,
        .caret_index = snapshot.caret_index,
        .sel_start = snapshot.sel_start,
        .sel_end = snapshot.sel_end,
    };

    /* The snapshot has room for at most 127 UTF-8 bullets. */
    const size_t max_bullets = (sizeof snap.masked_text - 1U) / (sizeof "•" - 1U);
    if (snapshot.masked_length > max_bullets) {
        size_t end = 0U;
        for (size_t i = 0U; i < max_bullets; i++) {
            end = umber_grapheme_next(control.backing_buf, control.byte_len, end);
        }
        control.byte_len = end;
    }
    size_t masked_len = 0U;
    status = ush_password_format_masked(&control, snap.masked_text, sizeof snap.masked_text, &masked_len);
    if (status != USH_OK) {
        return p6_shell_status(status);
    }
    snap.masked_text_len = (uint32_t)masked_len;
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
