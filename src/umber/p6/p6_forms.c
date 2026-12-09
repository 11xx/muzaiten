#include "p6_controls.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p6_utf8.h"

p6_status p6_toggle_init(p6_toggle *toggle, uint64_t id, const char *label, uint32_t label_len, bool initial_checked) {
    if (toggle == NULL || (label == NULL && label_len > 0U)) {
        return P6_ERR_INVALID_ARG;
    }
    *toggle = (p6_toggle){
        .id = id,
        .label = label,
        .label_len = label_len,
        .checked = initial_checked,
        .focused = false,
    };
    return P6_OK;
}

void p6_toggle_set_focused(p6_toggle *toggle, bool focused) {
    if (toggle != NULL) {
        toggle->focused = focused;
    }
}

void p6_toggle_set_checked(p6_toggle *toggle, bool checked) {
    if (toggle != NULL) {
        toggle->checked = checked;
    }
}

bool p6_toggle_activate(p6_toggle *toggle) {
    if (toggle == NULL) {
        return false;
    }
    toggle->checked = !toggle->checked;
    return true;
}

bool p6_toggle_handle_key(p6_toggle *toggle, p6_key_event event) {
    if (toggle == NULL || !toggle->focused) {
        return false;
    }
    if ((event.mods & (P6_MOD_CTRL | P6_MOD_ALT | P6_MOD_SUPER)) != 0U) {
        return false;
    }
    if (event.key == P6_KEY_SPACE || event.key == P6_KEY_ENTER) {
        return p6_toggle_activate(toggle);
    }
    return false;
}

bool p6_toggle_handle_pointer(p6_toggle *toggle, p6_rect hit_rect, float px, float py, bool pressed) {
    if (toggle == NULL || !pressed) {
        return false;
    }
    if (!p6_rect_contains(hit_rect, px, py)) {
        return false;
    }
    toggle->focused = true;
    return p6_toggle_activate(toggle);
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

p6_status p6_select_init(p6_select *select, uint64_t id, const char *label, uint32_t label_len,
                         const p6_select_option *options, uint32_t option_count, uint32_t initial_index) {
    if (select == NULL || options == NULL || option_count == 0U || option_count > P6_SELECT_MAX_OPTIONS ||
        initial_index >= option_count || (label == NULL && label_len > 0U)) {
        return P6_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0U; i < option_count; i++) {
        if (options[i].label == NULL && options[i].label_len > 0U) {
            return P6_ERR_INVALID_ARG;
        }
    }
    *select = (p6_select){
        .id = id,
        .label = label,
        .label_len = label_len,
        .options = options,
        .option_count = option_count,
        .selected_index = initial_index,
        .highlighted_index = initial_index,
        .expanded = false,
        .focused = false,
        .popover_flipped = false,
    };
    return P6_OK;
}

void p6_select_set_focused(p6_select *select, bool focused) {
    if (select != NULL) {
        select->focused = focused;
    }
}

void p6_select_set_expanded(p6_select *select, bool expanded) {
    if (select == NULL) {
        return;
    }
    select->expanded = expanded;
    if (expanded) {
        select->highlighted_index = select->selected_index;
    }
}

bool p6_select_handle_key(p6_select *select, p6_key_event event) {
    if (select == NULL || select->option_count == 0U) {
        return false;
    }
    if ((event.mods & (P6_MOD_CTRL | P6_MOD_ALT | P6_MOD_SUPER)) != 0U) {
        return false;
    }
    if (!select->expanded) {
        if (!select->focused) {
            return false;
        }
        if (event.key == P6_KEY_ENTER || event.key == P6_KEY_SPACE || event.key == P6_KEY_DOWN ||
            event.key == P6_KEY_UP) {
            select->expanded = true;
            select->highlighted_index = select->selected_index;
            return true;
        }
        return false;
    }

    switch (event.key) {
    case P6_KEY_DOWN:
        if (select->highlighted_index + 1U < select->option_count) {
            select->highlighted_index++;
        }
        return true;
    case P6_KEY_UP:
        if (select->highlighted_index > 0U) {
            select->highlighted_index--;
        }
        return true;
    case P6_KEY_HOME:
        select->highlighted_index = 0U;
        return true;
    case P6_KEY_END:
        select->highlighted_index = select->option_count - 1U;
        return true;
    case P6_KEY_ENTER:
    case P6_KEY_SPACE:
        select->selected_index = select->highlighted_index;
        select->expanded = false;
        return true;
    case P6_KEY_ESCAPE:
        select->highlighted_index = select->selected_index;
        select->expanded = false;
        return true;
    default:
        return false;
    }
}

bool p6_select_handle_pointer(p6_select *select, p6_rect trigger_rect, p6_rect popover_rect,
                              const p6_rect *option_rects, uint32_t option_rect_count, float px, float py,
                              bool pressed) {
    if (select == NULL || !pressed || select->option_count == 0U) {
        return false;
    }
    if (!select->expanded) {
        if (p6_rect_contains(trigger_rect, px, py)) {
            select->focused = true;
            select->expanded = true;
            select->highlighted_index = select->selected_index;
            return true;
        }
        return false;
    }

    uint32_t check_count = option_rect_count < select->option_count ? option_rect_count : select->option_count;
    if (option_rects != NULL) {
        for (uint32_t i = 0U; i < check_count; i++) {
            if (p6_rect_contains(option_rects[i], px, py)) {
                select->selected_index = i;
                select->highlighted_index = i;
                select->expanded = false;
                return true;
            }
        }
    }
    if (p6_rect_contains(trigger_rect, px, py)) {
        select->expanded = false;
        return true;
    }
    if (!p6_rect_contains(popover_rect, px, py)) {
        select->highlighted_index = select->selected_index;
        select->expanded = false;
        return true;
    }
    return false;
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

static double numeric_canonicalize(const p6_numeric *num, double v) {
    if (num->is_integer) {
        v = floor(v + 0.5);
    }
    if (fabs(v) < 1e-12) {
        v = 0.0;
    }
    return v;
}

static void numeric_format_scalar(const p6_numeric *num, double v, char *buf, size_t cap) {
    v = numeric_canonicalize(num, v);
    if (num->is_integer) {
        (void)snprintf(buf, cap, "%.0f", v);
    } else {
        int prec = num->precision > 6U ? 6 : (int)num->precision;
        (void)snprintf(buf, cap, "%.*f", prec, v);
    }
}

static void numeric_sync_text(p6_numeric *num) {
    numeric_format_scalar(num, num->value, num->text, sizeof num->text);
    num->text_len = (uint32_t)strlen(num->text);
    num->editing = false;
}

static void numeric_set_note(p6_numeric *num, const char *note) {
    int n = snprintf(num->clamp_note, sizeof num->clamp_note, "%s", note);
    if (n < 0) {
        num->clamp_note[0] = '\0';
        num->clamp_note_len = 0U;
        return;
    }
    size_t len = (size_t)n;
    if (len >= sizeof num->clamp_note) {
        len = sizeof num->clamp_note - 1U;
    }
    num->clamp_note_len = (uint32_t)len;
}

static void numeric_clear_note(p6_numeric *num) {
    num->clamped = false;
    num->parse_error = false;
    num->clamp_note[0] = '\0';
    num->clamp_note_len = 0U;
}

static void numeric_apply_clamped(p6_numeric *num, double requested) {
    char req_s[32];
    char min_s[32];
    char max_s[32];
    char note[P6_NUMERIC_NOTE_CAP];

    double clean = numeric_canonicalize(num, requested);
    if (clean < num->min_value) {
        numeric_format_scalar(num, clean, req_s, sizeof req_s);
        numeric_format_scalar(num, num->min_value, min_s, sizeof min_s);
        numeric_format_scalar(num, num->max_value, max_s, sizeof max_s);
        num->value = numeric_canonicalize(num, num->min_value);
        num->clamped = true;
        num->parse_error = false;
        int n = snprintf(note, sizeof note, "Clamped %s to minimum %s (range %s to %s)", req_s, min_s, min_s, max_s);
        if (n > 0) {
            numeric_set_note(num, note);
        }
        numeric_sync_text(num);
        return;
    }
    if (clean > num->max_value) {
        numeric_format_scalar(num, clean, req_s, sizeof req_s);
        numeric_format_scalar(num, num->min_value, min_s, sizeof min_s);
        numeric_format_scalar(num, num->max_value, max_s, sizeof max_s);
        num->value = numeric_canonicalize(num, num->max_value);
        num->clamped = true;
        num->parse_error = false;
        int n = snprintf(note, sizeof note, "Clamped %s to maximum %s (range %s to %s)", req_s, max_s, min_s, max_s);
        if (n > 0) {
            numeric_set_note(num, note);
        }
        numeric_sync_text(num);
        return;
    }

    num->value = clean;
    numeric_clear_note(num);
    numeric_sync_text(num);
}

p6_status p6_numeric_init(p6_numeric *numeric, const p6_numeric_config *config) {
    if (numeric == NULL || config == NULL || (config->label == NULL && config->label_len > 0U)) {
        return P6_ERR_INVALID_ARG;
    }
    if (!isfinite(config->min_value) || !isfinite(config->max_value) || !isfinite(config->initial_value) ||
        !isfinite(config->step) || config->min_value > config->max_value || config->step <= 0.0) {
        return P6_ERR_INVALID_ARG;
    }
    double fine = config->fine_step > 0.0 && isfinite(config->fine_step) ? config->fine_step : config->step * 0.1;
    double coarse =
        config->coarse_step > 0.0 && isfinite(config->coarse_step) ? config->coarse_step : config->step * 10.0;
    if (config->is_integer && fine < 1.0) {
        fine = 1.0;
    }

    *numeric = (p6_numeric){
        .id = config->id,
        .label = config->label,
        .label_len = config->label_len,
        .value = config->min_value,
        .min_value = config->min_value,
        .max_value = config->max_value,
        .step = config->step,
        .fine_step = fine,
        .coarse_step = coarse,
        .precision = config->is_integer ? 0U : (config->precision > 6U ? 6U : config->precision),
        .is_integer = config->is_integer,
        .focused = false,
        .editing = false,
        .clamped = false,
        .parse_error = false,
    };
    numeric_apply_clamped(numeric, config->initial_value);
    return P6_OK;
}

void p6_numeric_set_focused(p6_numeric *numeric, bool focused) {
    if (numeric != NULL) {
        numeric->focused = focused;
    }
}

p6_status p6_numeric_set_value(p6_numeric *numeric, double requested) {
    if (numeric == NULL || !isfinite(requested)) {
        return P6_ERR_INVALID_ARG;
    }
    numeric_apply_clamped(numeric, requested);
    return P6_OK;
}

p6_status p6_numeric_step(p6_numeric *numeric, int delta_steps, p6_step_mode mode) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    if (numeric->editing) {
        (void)p6_numeric_commit(numeric);
    }
    double delta = numeric->step;
    if (mode == P6_STEP_FINE) {
        delta = numeric->fine_step;
    } else if (mode == P6_STEP_COARSE) {
        delta = numeric->coarse_step;
    }
    double target = numeric->value + (double)delta_steps * delta;
    if (!isfinite(target)) {
        return P6_ERR_OUT_OF_RANGE;
    }
    numeric_apply_clamped(numeric, target);
    return P6_OK;
}

p6_status p6_numeric_set_text(p6_numeric *numeric, const char *utf8, size_t len) {
    if (numeric == NULL || (utf8 == NULL && len > 0U)) {
        return P6_ERR_INVALID_ARG;
    }
    p6_status valid = p6_utf8_validate_single_line(utf8, len);
    if (valid != P6_OK) {
        return valid;
    }
    if (len >= sizeof numeric->text) {
        return P6_ERR_NO_CAPACITY;
    }
    if (len > 0U) {
        memcpy(numeric->text, utf8, len);
    }
    numeric->text[len] = '\0';
    numeric->text_len = (uint32_t)len;
    numeric->editing = true;
    return P6_OK;
}

p6_status p6_numeric_insert_utf8(p6_numeric *numeric, const char *utf8, size_t len) {
    if (numeric == NULL || (utf8 == NULL && len > 0U)) {
        return P6_ERR_INVALID_ARG;
    }
    p6_status valid = p6_utf8_validate_single_line(utf8, len);
    if (valid != P6_OK) {
        return valid;
    }
    if (len >= sizeof numeric->text || (size_t)numeric->text_len >= sizeof numeric->text - len) {
        return P6_ERR_NO_CAPACITY;
    }
    if (len > 0U) {
        memcpy(numeric->text + numeric->text_len, utf8, len);
    }
    numeric->text_len += (uint32_t)len;
    numeric->text[numeric->text_len] = '\0';
    numeric->editing = true;
    return P6_OK;
}

p6_status p6_numeric_backspace(p6_numeric *numeric) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    if (numeric->text_len == 0U) {
        numeric->editing = true;
        return P6_OK;
    }
    size_t prev = p6_utf8_prev_grapheme(numeric->text, numeric->text_len, numeric->text_len);
    numeric->text_len = (uint32_t)prev;
    numeric->text[numeric->text_len] = '\0';
    numeric->editing = true;
    return P6_OK;
}

static bool parse_numeric_text(const p6_numeric *num, double *out_val) {
    const char *start = num->text;
    const char *end = num->text + num->text_len;
    while (start < end && (*start == ' ' || *start == '\t')) {
        start++;
    }
    while (end > start && (end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    size_t trimmed_len = (size_t)(end - start);
    if (trimmed_len == 0U || trimmed_len >= P6_NUMERIC_TEXT_CAP) {
        return false;
    }

    char copy[P6_NUMERIC_TEXT_CAP];
    memcpy(copy, start, trimmed_len);
    copy[trimmed_len] = '\0';

    errno = 0;
    char *parse_end = NULL;
    if (num->is_integer) {
        long long parsed = strtoll(copy, &parse_end, 10);
        if (parse_end != copy + trimmed_len || errno == ERANGE) {
            return false;
        }
        *out_val = (double)parsed;
        return true;
    }

    double parsed = strtod(copy, &parse_end);
    if (parse_end != copy + trimmed_len || errno == ERANGE || !isfinite(parsed)) {
        return false;
    }
    *out_val = parsed;
    return true;
}

p6_status p6_numeric_commit(p6_numeric *numeric) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    double parsed = 0.0;
    if (!parse_numeric_text(numeric, &parsed)) {
        char val_s[32];
        char note[P6_NUMERIC_NOTE_CAP];
        numeric_format_scalar(numeric, numeric->value, val_s, sizeof val_s);
        numeric->clamped = false;
        numeric->parse_error = true;
        (void)snprintf(note, sizeof note, "Invalid %s input; restored %s", numeric->is_integer ? "integer" : "number",
                       val_s);
        numeric_set_note(numeric, note);
        numeric_sync_text(numeric);
        return P6_ERR_PARSE;
    }
    numeric_apply_clamped(numeric, parsed);
    return P6_OK;
}

void p6_numeric_cancel_edit(p6_numeric *numeric) {
    if (numeric == NULL) {
        return;
    }
    numeric_sync_text(numeric);
}

p6_status p6_numeric_handle_key(p6_numeric *numeric, p6_key_event event) {
    if (numeric == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    p6_step_mode mode = P6_STEP_NORMAL;
    if ((event.mods & P6_MOD_SHIFT) != 0U) {
        mode = P6_STEP_COARSE;
    } else if ((event.mods & P6_MOD_ALT) != 0U) {
        mode = P6_STEP_FINE;
    }

    switch (event.key) {
    case P6_KEY_UP:
    case P6_KEY_PLUS:
        return p6_numeric_step(numeric, 1, mode);
    case P6_KEY_DOWN:
    case P6_KEY_MINUS:
        return p6_numeric_step(numeric, -1, mode);
    case P6_KEY_ENTER:
        return p6_numeric_commit(numeric);
    case P6_KEY_ESCAPE:
        p6_numeric_cancel_edit(numeric);
        return P6_OK;
    case P6_KEY_BACKSPACE:
        return p6_numeric_backspace(numeric);
    default:
        return P6_OK;
    }
}

bool p6_numeric_handle_pointer(p6_numeric *numeric, p6_rect field_rect, p6_rect dec_rect, p6_rect inc_rect, float px,
                               float py, bool pressed) {
    if (numeric == NULL || !pressed) {
        return false;
    }
    if (p6_rect_contains(dec_rect, px, py)) {
        numeric->focused = true;
        (void)p6_numeric_step(numeric, -1, P6_STEP_NORMAL);
        return true;
    }
    if (p6_rect_contains(inc_rect, px, py)) {
        numeric->focused = true;
        (void)p6_numeric_step(numeric, 1, P6_STEP_NORMAL);
        return true;
    }
    if (p6_rect_contains(field_rect, px, py)) {
        numeric->focused = true;
        numeric->editing = true;
        return true;
    }
    return false;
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
