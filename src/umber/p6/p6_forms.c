#include "p6_shell.h"
#include "p6_utf8.h"

#include <string.h>

static ush_toggle shell_toggle(const p6_toggle *toggle) {
    return (ush_toggle){
        .id = toggle->id,
        .label = {toggle->label, toggle->label_len},
        .checked = toggle->checked,
        .focused = toggle->focused,
    };
}

static void sync_toggle(p6_toggle *toggle, const ush_toggle *control) {
    *toggle = (p6_toggle){control->id, control->label.data, (uint32_t)control->label.len,
                          control->checked, control->focused};
}

p6_status p6_toggle_init(p6_toggle *toggle, uint64_t id, const char *label, uint32_t label_len, bool initial_checked) {
    if (toggle == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_toggle control;
    ush_status status = ush_toggle_init(&control, id, (ush_text_view){label, label_len}, initial_checked);
    if (status == USH_OK) {
        sync_toggle(toggle, &control);
    }
    return p6_shell_status(status);
}

void p6_toggle_set_focused(p6_toggle *toggle, bool focused) {
    if (toggle == NULL) {
        return;
    }
    ush_toggle control = shell_toggle(toggle);
    ush_toggle_set_focused(&control, focused);
    sync_toggle(toggle, &control);
}

void p6_toggle_set_checked(p6_toggle *toggle, bool checked) {
    if (toggle == NULL) {
        return;
    }
    ush_toggle control = shell_toggle(toggle);
    ush_toggle_set_checked(&control, checked);
    sync_toggle(toggle, &control);
}

bool p6_toggle_activate(p6_toggle *toggle) {
    if (toggle == NULL) {
        return false;
    }
    ush_toggle control = shell_toggle(toggle);
    bool handled = ush_toggle_activate(&control);
    sync_toggle(toggle, &control);
    return handled;
}

bool p6_toggle_handle_key(p6_toggle *toggle, p6_key_event event) {
    if (toggle == NULL) {
        return false;
    }
    ush_toggle control = shell_toggle(toggle);
    bool handled = ush_toggle_handle_key(&control, p6_shell_key(event));
    sync_toggle(toggle, &control);
    return handled;
}

bool p6_toggle_handle_pointer(p6_toggle *toggle, p6_rect hit_rect, float px, float py, bool pressed) {
    if (toggle == NULL) {
        return false;
    }
    ush_toggle control = shell_toggle(toggle);
    bool handled = ush_toggle_handle_pointer(&control, p6_shell_rect(hit_rect), px, py, pressed);
    sync_toggle(toggle, &control);
    return handled;
}

p6_status p6_toggle_snapshot_read(const p6_toggle *toggle, p6_toggle_snapshot *out_snap) {
    if (toggle == NULL || out_snap == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    *out_snap = (p6_toggle_snapshot){
        .id = toggle->id,
        .role = "switch",
        .label = toggle->label,
        .label_len = toggle->label_len,
        .checked = toggle->checked,
        .focused = toggle->focused,
    };
    return P6_OK;
}

p6_status p6_toggle_snapshot_format(const p6_toggle_snapshot *snap, char *out_buf, size_t cap, size_t *out_len) {
    if (snap == NULL || out_buf == NULL || cap == 0U) {
        return P6_ERR_INVALID_ARG;
    }
    p6_json_writer w;
    p6_json_init(&w, out_buf, cap);
    p6_json_raw(&w, "{\"id\":");
    p6_json_u64(&w, snap->id);
    p6_json_raw(&w, ",\"role\":");
    p6_json_quoted(&w, snap->role != NULL ? snap->role : "switch",
                   snap->role != NULL ? strlen(snap->role) : strlen("switch"));
    p6_json_raw(&w, ",\"checked\":");
    p6_json_bool(&w, snap->checked);
    p6_json_raw(&w, ",\"focused\":");
    p6_json_bool(&w, snap->focused);
    p6_json_raw(&w, ",\"label\":");
    p6_json_quoted(&w, snap->label != NULL ? snap->label : "", snap->label_len);
    p6_json_raw(&w, "}");
    return p6_json_finish(&w, out_len);
}

static ush_select shell_select(const p6_select *select) {
    /* Input operations use option indices. The host owns the option labels. */
    return (ush_select){
        .id = select->id,
        .label = {select->label, select->label_len},
        .option_count = select->option_count,
        .selected_index = select->selected_index,
        .highlighted_index = select->highlighted_index,
        .expanded = select->expanded,
        .focused = select->focused,
        .popover_flipped = select->popover_flipped,
    };
}

static void sync_select(p6_select *select, const ush_select *control) {
    select->selected_index = (uint32_t)control->selected_index;
    select->highlighted_index = (uint32_t)control->highlighted_index;
    select->expanded = control->expanded;
    select->focused = control->focused;
    select->popover_flipped = control->popover_flipped;
}

p6_status p6_select_init(p6_select *select, uint64_t id, const char *label, uint32_t label_len,
                         const p6_select_option *options, uint32_t option_count, uint32_t initial_index) {
    if (select == NULL || options == NULL || option_count > P6_SELECT_MAX_OPTIONS) {
        return P6_ERR_INVALID_ARG;
    }
    ush_text_view labels[P6_SELECT_MAX_OPTIONS];
    for (uint32_t i = 0U; i < option_count; i++) {
        labels[i] = (ush_text_view){options[i].label, options[i].label_len};
    }
    ush_select control;
    ush_status status = ush_select_init(&control, id, (ush_text_view){label, label_len},
                                        labels, option_count, initial_index);
    if (status == USH_OK) {
        *select = (p6_select){.id = id, .label = label, .label_len = label_len,
                              .options = options, .option_count = option_count};
        sync_select(select, &control);
    }
    return p6_shell_status(status);
}

void p6_select_set_focused(p6_select *select, bool focused) {
    if (select == NULL) {
        return;
    }
    ush_select control = shell_select(select);
    ush_select_set_focused(&control, focused);
    sync_select(select, &control);
}

void p6_select_set_expanded(p6_select *select, bool expanded) {
    if (select == NULL) {
        return;
    }
    ush_select control = shell_select(select);
    ush_select_set_expanded(&control, expanded);
    sync_select(select, &control);
}

bool p6_select_handle_key(p6_select *select, p6_key_event event) {
    if (select == NULL) {
        return false;
    }
    ush_select control = shell_select(select);
    bool handled = ush_select_handle_key(&control, p6_shell_key(event));
    sync_select(select, &control);
    return handled;
}

bool p6_select_handle_pointer(p6_select *select, p6_rect trigger_rect, p6_rect popover_rect,
                              const p6_rect *option_rects, uint32_t option_rect_count, float px, float py,
                              bool pressed) {
    if (select == NULL) {
        return false;
    }
    ush_select control = shell_select(select);
    ush_rect rects[P6_SELECT_MAX_OPTIONS];
    uint32_t count = option_rect_count < select->option_count ? option_rect_count : select->option_count;
    if (count > P6_SELECT_MAX_OPTIONS) {
        count = P6_SELECT_MAX_OPTIONS;
    }
    if (option_rects != NULL) {
        for (uint32_t i = 0U; i < count; i++) {
            rects[i] = p6_shell_rect(option_rects[i]);
        }
    }
    bool handled = ush_select_handle_pointer(&control, p6_shell_rect(trigger_rect), p6_shell_rect(popover_rect),
                                             option_rects != NULL ? rects : NULL, count, px, py, pressed);
    sync_select(select, &control);
    return handled;
}

p6_status p6_select_snapshot_read(const p6_select *select, p6_select_snapshot *out_snap) {
    if (select == NULL || out_snap == NULL || select->options == NULL || select->option_count == 0U ||
        select->selected_index >= select->option_count) {
        return P6_ERR_INVALID_ARG;
    }
    const p6_select_option *sel = &select->options[select->selected_index];
    *out_snap = (p6_select_snapshot){
        .id = select->id,
        .role = "combobox",
        .label = select->label,
        .label_len = select->label_len,
        .selected_label = sel->label,
        .selected_label_len = sel->label_len,
        .selected_index = select->selected_index,
        .highlighted_index = select->highlighted_index,
        .option_count = select->option_count,
        .expanded = select->expanded,
        .focused = select->focused,
        .popover_flipped = select->popover_flipped,
    };
    return P6_OK;
}

p6_status p6_select_snapshot_format(const p6_select_snapshot *snap, char *out_buf, size_t cap, size_t *out_len) {
    if (snap == NULL || out_buf == NULL || cap == 0U) {
        return P6_ERR_INVALID_ARG;
    }
    p6_json_writer w;
    p6_json_init(&w, out_buf, cap);
    p6_json_raw(&w, "{\"id\":");
    p6_json_u64(&w, snap->id);
    p6_json_raw(&w, ",\"role\":");
    p6_json_quoted(&w, snap->role != NULL ? snap->role : "combobox",
                   snap->role != NULL ? strlen(snap->role) : strlen("combobox"));
    p6_json_raw(&w, ",\"expanded\":");
    p6_json_bool(&w, snap->expanded);
    p6_json_raw(&w, ",\"focused\":");
    p6_json_bool(&w, snap->focused);
    p6_json_raw(&w, ",\"popover_flipped\":");
    p6_json_bool(&w, snap->popover_flipped);
    p6_json_raw(&w, ",\"selected_index\":");
    p6_json_u32(&w, snap->selected_index);
    p6_json_raw(&w, ",\"highlighted_index\":");
    p6_json_u32(&w, snap->highlighted_index);
    p6_json_raw(&w, ",\"selected_label\":");
    p6_json_quoted(&w, snap->selected_label != NULL ? snap->selected_label : "", snap->selected_label_len);
    p6_json_raw(&w, "}");
    return p6_json_finish(&w, out_len);
}

static ush_numeric shell_numeric(const p6_numeric *numeric) {
    ush_numeric control = {
        .id = numeric->id,
        .label = {numeric->label, numeric->label_len},
        .value = numeric->value,
        .min_value = numeric->min_value,
        .max_value = numeric->max_value,
        .step = numeric->step,
        .fine_step = numeric->fine_step,
        .coarse_step = numeric->coarse_step,
        .precision = numeric->precision,
        .is_integer = numeric->is_integer,
        .focused = numeric->focused,
        .editing = numeric->editing,
        .clamped = numeric->clamped,
        .parse_error = numeric->parse_error,
        .text_len = numeric->text_len,
        .clamp_note_len = numeric->clamp_note_len,
    };
    memcpy(control.text, numeric->text, sizeof control.text);
    memcpy(control.clamp_note, numeric->clamp_note, sizeof control.clamp_note);
    return control;
}

static void sync_numeric(p6_numeric *numeric, const ush_numeric *control) {
    numeric->id = control->id;
    numeric->label = control->label.data;
    numeric->label_len = (uint32_t)control->label.len;
    numeric->value = control->value;
    numeric->min_value = control->min_value;
    numeric->max_value = control->max_value;
    numeric->step = control->step;
    numeric->fine_step = control->fine_step;
    numeric->coarse_step = control->coarse_step;
    numeric->precision = control->precision;
    numeric->is_integer = control->is_integer;
    numeric->focused = control->focused;
    numeric->editing = control->editing;
    numeric->clamped = control->clamped;
    numeric->parse_error = control->parse_error;
    numeric->text_len = control->text_len;
    numeric->clamp_note_len = control->clamp_note_len;
    memcpy(numeric->text, control->text, sizeof numeric->text);
    memcpy(numeric->clamp_note, control->clamp_note, sizeof numeric->clamp_note);
}

p6_status p6_numeric_init(p6_numeric *numeric, const p6_numeric_config *config) {
    if (numeric == NULL || config == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_numeric_config shell_config = {
        .id = config->id,
        .label = {config->label, config->label_len},
        .initial_value = config->initial_value,
        .min_value = config->min_value,
        .max_value = config->max_value,
        .step = config->step,
        .fine_step = config->fine_step,
        .coarse_step = config->coarse_step,
        .precision = config->precision,
        .is_integer = config->is_integer,
    };
    ush_numeric control;
    ush_status status = ush_numeric_init(&control, &shell_config);
    if (status == USH_OK) {
        sync_numeric(numeric, &control);
    }
    return p6_shell_status(status);
}

void p6_numeric_set_focused(p6_numeric *numeric, bool focused) {
    if (numeric == NULL) {
        return;
    }
    ush_numeric control = shell_numeric(numeric);
    ush_numeric_set_focused(&control, focused);
    sync_numeric(numeric, &control);
}

p6_status p6_numeric_set_value(p6_numeric *numeric, double requested) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_numeric control = shell_numeric(numeric);
    ush_status status = ush_numeric_set_value(&control, requested);
    sync_numeric(numeric, &control);
    return p6_shell_status(status);
}

p6_status p6_numeric_step(p6_numeric *numeric, int delta_steps, p6_step_mode mode) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_numeric control = shell_numeric(numeric);
    ush_step_mode shell_mode = USH_STEP_NORMAL;
    if (mode == P6_STEP_FINE) {
        shell_mode = USH_STEP_FINE;
    } else if (mode == P6_STEP_COARSE) {
        shell_mode = USH_STEP_COARSE;
    }
    ush_status status = ush_numeric_step(&control, delta_steps, shell_mode);
    sync_numeric(numeric, &control);
    return status == USH_ERR_OVERFLOW ? P6_ERR_OUT_OF_RANGE : p6_shell_status(status);
}

p6_status p6_numeric_set_text(p6_numeric *numeric, const char *utf8, size_t len) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_numeric control = shell_numeric(numeric);
    ush_status status = ush_numeric_set_text(&control, utf8, len);
    sync_numeric(numeric, &control);
    return p6_shell_status(status);
}

p6_status p6_numeric_insert_utf8(p6_numeric *numeric, const char *utf8, size_t len) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_numeric control = shell_numeric(numeric);
    ush_status status = ush_numeric_insert_utf8(&control, utf8, len);
    sync_numeric(numeric, &control);
    return p6_shell_status(status);
}

p6_status p6_numeric_backspace(p6_numeric *numeric) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_numeric control = shell_numeric(numeric);
    ush_status status = ush_numeric_backspace(&control);
    sync_numeric(numeric, &control);
    return p6_shell_status(status);
}

p6_status p6_numeric_commit(p6_numeric *numeric) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_numeric control = shell_numeric(numeric);
    ush_status status = ush_numeric_commit(&control);
    sync_numeric(numeric, &control);
    return status == USH_ERR_SYNTAX ? P6_ERR_PARSE : p6_shell_status(status);
}

void p6_numeric_cancel_edit(p6_numeric *numeric) {
    if (numeric == NULL) {
        return;
    }
    ush_numeric control = shell_numeric(numeric);
    ush_numeric_cancel_edit(&control);
    sync_numeric(numeric, &control);
}

p6_status p6_numeric_handle_key(p6_numeric *numeric, p6_key_event event) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    ush_numeric control = shell_numeric(numeric);
    ush_status status = ush_numeric_handle_key(&control, p6_shell_key(event));
    sync_numeric(numeric, &control);
    if (status == USH_ERR_SYNTAX) {
        return P6_ERR_PARSE;
    }
    return status == USH_ERR_OVERFLOW ? P6_ERR_OUT_OF_RANGE : p6_shell_status(status);
}

bool p6_numeric_handle_pointer(p6_numeric *numeric, p6_rect field_rect, p6_rect dec_rect, p6_rect inc_rect, float px,
                               float py, bool pressed) {
    if (numeric == NULL) {
        return false;
    }
    ush_numeric control = shell_numeric(numeric);
    bool handled = ush_numeric_handle_pointer(&control, p6_shell_rect(field_rect), p6_shell_rect(dec_rect),
                                              p6_shell_rect(inc_rect), px, py, pressed);
    sync_numeric(numeric, &control);
    return handled;
}

p6_status p6_numeric_snapshot_read(const p6_numeric *numeric, p6_numeric_snapshot *out_snap) {
    if (numeric == NULL || out_snap == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    p6_numeric_snapshot snap = {
        .id = numeric->id,
        .role = "spinbutton",
        .label = numeric->label,
        .label_len = numeric->label_len,
        .value = numeric->value,
        .min_value = numeric->min_value,
        .max_value = numeric->max_value,
        .step = numeric->step,
        .is_integer = numeric->is_integer,
        .focused = numeric->focused,
        .clamped = numeric->clamped,
        .parse_error = numeric->parse_error,
        .display_text_len = numeric->text_len,
        .clamp_note_len = numeric->clamp_note_len,
    };
    memcpy(snap.display_text, numeric->text, numeric->text_len + 1U);
    memcpy(snap.clamp_note, numeric->clamp_note, numeric->clamp_note_len + 1U);
    *out_snap = snap;
    return P6_OK;
}

p6_status p6_numeric_snapshot_format(const p6_numeric_snapshot *snap, char *out_buf, size_t cap, size_t *out_len) {
    if (snap == NULL || out_buf == NULL || cap == 0U) {
        return P6_ERR_INVALID_ARG;
    }
    uint32_t prec = snap->is_integer ? 0U : 2U;
    p6_json_writer w;
    p6_json_init(&w, out_buf, cap);
    p6_json_raw(&w, "{\"id\":");
    p6_json_u64(&w, snap->id);
    p6_json_raw(&w, ",\"role\":");
    p6_json_quoted(&w, snap->role != NULL ? snap->role : "spinbutton",
                   snap->role != NULL ? strlen(snap->role) : strlen("spinbutton"));
    p6_json_raw(&w, ",\"value\":");
    p6_json_double(&w, snap->value, prec);
    p6_json_raw(&w, ",\"min\":");
    p6_json_double(&w, snap->min_value, prec);
    p6_json_raw(&w, ",\"max\":");
    p6_json_double(&w, snap->max_value, prec);
    p6_json_raw(&w, ",\"focused\":");
    p6_json_bool(&w, snap->focused);
    p6_json_raw(&w, ",\"clamped\":");
    p6_json_bool(&w, snap->clamped);
    p6_json_raw(&w, ",\"parse_error\":");
    p6_json_bool(&w, snap->parse_error);
    p6_json_raw(&w, ",\"display_text\":");
    p6_json_quoted(&w, snap->display_text, snap->display_text_len);
    p6_json_raw(&w, ",\"clamp_note\":");
    p6_json_quoted(&w, snap->clamp_note, snap->clamp_note_len);
    p6_json_raw(&w, "}");
    return p6_json_finish(&w, out_len);
}
