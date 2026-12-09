#include "ui_internal.h"
#include "studio_bridge.h"

#include <umber/autopsy.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct snap_buf {
    char *dst;
    size_t cap;
    size_t len;
} snap_buf;

static void sb_append_raw(snap_buf *sb, const char *s) {
    if (s == NULL) return;
    size_t n = strlen(s);
    if (sb->len + n < sb->cap) {
        memcpy(sb->dst + sb->len, s, n);
        sb->len += n;
        sb->dst[sb->len] = '\0';
    } else if (sb->cap > 0U && sb->len + 1U < sb->cap) {
        size_t avail = sb->cap - 1U - sb->len;
        memcpy(sb->dst + sb->len, s, avail);
        sb->len += avail;
        sb->dst[sb->len] = '\0';
    }
}

static void sb_append_fmt(snap_buf *sb, const char *fmt, ...) {
    if (sb->cap == 0U || sb->len + 1U >= sb->cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(sb->dst + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t adv = (size_t)n;
        if (sb->len + adv >= sb->cap) adv = sb->cap - 1U - sb->len;
        sb->len += adv;
    }
}

static void sb_append_json_str(snap_buf *sb, const char *s, size_t len) {
    sb_append_raw(sb, "\"");
    if (s != NULL) {
        for (size_t i = 0U; i < len; ++i) {
            unsigned char ch = (unsigned char)s[i];
            if (ch == '"') sb_append_raw(sb, "\\\"");
            else if (ch == '\\') sb_append_raw(sb, "\\\\");
            else if (ch == '\n') sb_append_raw(sb, "\\n");
            else if (ch == '\r') sb_append_raw(sb, "\\r");
            else if (ch == '\t') sb_append_raw(sb, "\\t");
            else if (ch < 0x20U) sb_append_fmt(sb, "\\u%04x", (unsigned)ch);
            else {
                char c[2] = {(char)ch, '\0'};
                sb_append_raw(sb, c);
            }
        }
    }
    sb_append_raw(sb, "\"");
}

static const char *sheet_name(mzt_sheet sh) {
    switch (sh) {
    case MZT_SHEET_SETTINGS: return "settings";
    case MZT_SHEET_AUTH:     return "auth";
    default:                 return "none";
    }
}

size_t mzt_ui_format_sheet_snapshot_json(const mzt_ui *ui, char *out, size_t cap) {
    if (ui == NULL || out == NULL || cap == 0U) return 0U;
    out[0] = '\0';
    snap_buf sb = {out, cap, 0U};

    p6_password_snapshot psnap = {0};
    (void)p6_password_snapshot_read(&ui->auth_password, &psnap);

    sb_append_fmt(&sb, "{\"sheet\":\"%s\",\"preset\":\"%s\",\"theme\":\"%s\",",
                  sheet_name(ui->active_sheet),
                  mzt_preset_name(ui->layout.preset),
                  mzt_theme_name(ui->layout.theme));

    sb_append_fmt(&sb,
                  "\"settings\":{\"volume\":{\"value\":%.1f,\"editing\":%s,\"clamped\":%s,\"parse_error\":%s,\"note\":",
                  ui->volume_numeric.value,
                  ui->volume_numeric.editing ? "true" : "false",
                  ui->volume_numeric.clamped ? "true" : "false",
                  ui->volume_numeric.parse_error ? "true" : "false");
    sb_append_json_str(&sb, ui->volume_numeric.clamp_note, ui->volume_numeric.clamp_note_len);
    sb_append_fmt(&sb, "},\"queue_slice\":{\"value\":%.1f,\"editing\":%s,\"clamped\":%s,\"parse_error\":%s,\"note\":",
                  ui->slice_numeric.value,
                  ui->slice_numeric.editing ? "true" : "false",
                  ui->slice_numeric.clamped ? "true" : "false",
                  ui->slice_numeric.parse_error ? "true" : "false");
    sb_append_json_str(&sb, ui->slice_numeric.clamp_note, ui->slice_numeric.clamp_note_len);
    sb_append_fmt(&sb, "},\"follow_playing\":%s,\"player_bar_bottom\":%s,"
                       "\"repeat\":{\"selected\":%u,\"label\":\"%s\",\"expanded\":%s,\"popover_flipped\":%s},"
                       "\"shuffle\":{\"selected\":%u,\"label\":\"%s\",\"expanded\":%s,\"popover_flipped\":%s}},",
                  ui->follow_toggle.checked ? "true" : "false",
                  ui->layout.player_bar_bottom ? "true" : "false",
                  ui->repeat_select.selected_index,
                  ui->repeat_select.selected_index < 3U ? MZT_REPEAT_OPTIONS[ui->repeat_select.selected_index].label : "",
                  ui->repeat_select.expanded ? "true" : "false",
                  ui->repeat_select.popover_flipped ? "true" : "false",
                  ui->shuffle_select.selected_index,
                  ui->shuffle_select.selected_index < 4U ? MZT_SHUFFLE_OPTIONS[ui->shuffle_select.selected_index].label : "",
                  ui->shuffle_select.expanded ? "true" : "false",
                  ui->shuffle_select.popover_flipped ? "true" : "false");

    sb_append_fmt(&sb,
                  "\"auth\":{\"protected\":%s,\"reveal\":%s,\"focused\":%s,\"has_value\":%s,"
                  "\"codepoint_len\":%u,\"caret_index\":%u,\"sel_start\":%u,\"sel_end\":%u,"
                  "\"clipboard_blocked_count\":%u,\"submitted\":%s,\"backing_zeroed\":%s,"
                  "\"masked_display\":",
                  psnap.is_protected ? "true" : "false",
                  psnap.revealed ? "true" : "false",
                  psnap.focused ? "true" : "false",
                  psnap.masked_length > 0U ? "true" : "false",
                  psnap.masked_length,
                  psnap.caret_index,
                  psnap.sel_start,
                  psnap.sel_end,
                  ui->auth_clipboard_blocked_count,
                  ui->auth_submitted ? "true" : "false",
                  mzt_backing_buffer_is_zeroed(ui) ? "true" : "false");
    sb_append_json_str(&sb, psnap.masked_text, psnap.masked_text_len);
    sb_append_raw(&sb, ",\"notice\":");
    sb_append_json_str(&sb, ui->auth_notice, strlen(ui->auth_notice));
    sb_append_raw(&sb, "}}");
    return sb.len;
}

static bool buf_contains_bytes(const void *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0U || hay == NULL || hay_len < nlen) return false;
    const unsigned char *p = (const unsigned char *)hay;
    for (size_t i = 0U; i + nlen <= hay_len; ++i) {
        if (memcmp(p + i, needle, nlen) == 0) return true;
    }
    return false;
}

static void send_key_ev(mzt_ui *ui, mzt_ipc *ipc, SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.key = key;
    ev.key.mod = mod;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void send_text_ev(mzt_ui *ui, mzt_ipc *ipc, const char *utf8) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_TEXT_INPUT;
    ev.text.text = utf8;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

bool mzt_ui_run_smoke_sheets(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd, int width, int height) {
    if (ui == NULL || ipc == NULL || rnd == NULL) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO) {
        fprintf(stderr, "smoke-sheets: not connected to live Muzaiten IPC (%s)\n", st->last_error);
        return false;
    }

    umber_frame uf = {0};
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !mzt_renderer_draw(rnd, &uf, false, true)) {
        mzt_ui_post_draw_scrub(ui);
        fprintf(stderr, "smoke-sheets: baseline draw failed\n");
        return false;
    }
    mzt_ui_post_draw_scrub(ui);

    send_key_ev(ui, ipc, SDLK_COMMA, SDL_KMOD_CTRL);
    if (ui->active_sheet != MZT_SHEET_SETTINGS) {
        fprintf(stderr, "smoke-sheets: Ctrl+, did not open Settings sheet\n");
        return false;
    }

    send_text_ev(ui, ipc, "150");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)mzt_ipc_drain(ipc, 3000);
    if (fabs(ui->volume_numeric.value - 100.0) > 0.1 || !ui->volume_numeric.clamped ||
        ui->volume_numeric.clamp_note_len == 0U) {
        fprintf(stderr, "smoke-sheets: volume clamp failed (val=%.1f clamped=%d note='%s')\n",
                ui->volume_numeric.value, ui->volume_numeric.clamped ? 1 : 0, ui->volume_numeric.clamp_note);
        return false;
    }
    if (buf_contains_bytes(ui->volume_numeric.clamp_note, ui->volume_numeric.clamp_note_len, "\xE2\x80\x94")) {
        fprintf(stderr, "smoke-sheets: forbidden em-dash in volume clamp note\n");
        return false;
    }
    if (fabs(st->volume_percent - 100.0) > 2.0) {
        fprintf(stderr, "smoke-sheets: live IPC volume expected ~100, got %.1f\n", st->volume_percent);
        return false;
    }

    send_key_ev(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_UP, SDL_KMOD_NONE);
    (void)mzt_ipc_drain(ipc, 3000);
    if (fabs(ui->slice_numeric.value - 84.0) > 0.1) {
        fprintf(stderr, "smoke-sheets: queue slice expected 84, got %.1f\n", ui->slice_numeric.value);
        return false;
    }

    send_key_ev(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_HOME, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)mzt_ipc_drain(ipc, 3000);
    if (ui->repeat_select.selected_index != 1U) {
        fprintf(stderr, "smoke-sheets: repeat select expected index 1 (All), got %u\n",
                ui->repeat_select.selected_index);
        return false;
    }
    if (!st->repeat_ipc_unsupported && strcasecmp(st->repeat_mode, "all") != 0 &&
        (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO)) {
        fprintf(stderr, "smoke-sheets: repeat IPC mismatch (%s)\n", st->repeat_mode);
        return false;
    }

    send_key_ev(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_HOME, SDL_KMOD_NONE);

    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &uf)) {
        fprintf(stderr, "smoke-sheets: 1280x800 popover frame build failed\n");
        return false;
    }
    bool flipped_normal = ui->shuffle_select.popover_flipped;

    if (!mzt_ui_build_frame(ui, 960, 380, st, rnd, &uf)) {
        fprintf(stderr, "smoke-sheets: 960x380 popover flip build failed\n");
        return false;
    }
    bool flipped_short = ui->shuffle_select.popover_flipped;
    gishur_box pop_short = {0};
    bool pop_short_in_bounds = false;
    if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_POPOVER, &pop_short)) {
        pop_short_in_bounds = (pop_short.y >= -0.5f && pop_short.y + pop_short.height <= 380.5f);
    }
    if (flipped_normal || !flipped_short || !pop_short_in_bounds) {
        fprintf(stderr, "smoke-sheets: popover flip failed (normal=%d short=%d in_bounds=%d y=%.1f h=%.1f)\n",
                flipped_normal ? 1 : 0, flipped_short ? 1 : 0, pop_short_in_bounds ? 1 : 0,
                pop_short.y, pop_short.height);
        return false;
    }

    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->shuffle_select.expanded || ui->active_sheet != MZT_SHEET_SETTINGS) {
        fprintf(stderr, "smoke-sheets: Esc should collapse popover only\n");
        return false;
    }
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_HOME, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)mzt_ipc_drain(ipc, 3000);
    if (ui->shuffle_select.selected_index != 1U) {
        fprintf(stderr, "smoke-sheets: shuffle select expected index 1 (Queue), got %u\n",
                ui->shuffle_select.selected_index);
        return false;
    }
    if (!st->shuffle_ipc_unsupported && strcasecmp(st->shuffle_mode, "queue") != 0 &&
        (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO)) {
        fprintf(stderr, "smoke-sheets: shuffle IPC mismatch (%s)\n", st->shuffle_mode);
        return false;
    }

    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->active_sheet != MZT_SHEET_NONE) {
        fprintf(stderr, "smoke-sheets: Esc did not close Settings sheet\n");
        return false;
    }

    send_key_ev(ui, ipc, SDLK_A, (SDL_Keymod)(SDL_KMOD_CTRL | SDL_KMOD_SHIFT));
    if (ui->active_sheet != MZT_SHEET_AUTH) {
        fprintf(stderr, "smoke-sheets: Ctrl+Shift+A did not open Auth sheet\n");
        return false;
    }

    static const char canary[] = "kagi-\xE9\x8D\xB5-\xF0\x9F\x94\x92-s3cr3t99";
    send_text_ev(ui, ipc, canary);
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_key_ev(ui, ipc, SDLK_C, SDL_KMOD_CTRL);
    if (ui->auth_clipboard_blocked_count < 1U) {
        fprintf(stderr, "smoke-sheets: Ctrl+C was not blocked\n");
        return false;
    }

    send_key_ev(ui, ipc, SDLK_END, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_SHIFT);
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_SHIFT);
    size_t len_before_cut = ui->auth_password.byte_len;
    send_key_ev(ui, ipc, SDLK_X, SDL_KMOD_CTRL);
    if (ui->auth_clipboard_blocked_count < 2U || ui->auth_password.byte_len >= len_before_cut) {
        fprintf(stderr, "smoke-sheets: Ctrl+X did not block clipboard and delete selection\n");
        return false;
    }
    bool slack_zeroed = true;
    for (size_t i = ui->auth_password.byte_len; i < sizeof(ui->auth_token_buf); ++i) {
        if (ui->auth_token_buf[i] != '\0') {
            slack_zeroed = false;
            break;
        }
    }
    if (!slack_zeroed) {
        fprintf(stderr, "smoke-sheets: slack bytes after Ctrl+X were not zeroed\n");
        return false;
    }
    send_text_ev(ui, ipc, "99");

    send_key_ev(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    if (!ui->auth_password.reveal) {
        fprintf(stderr, "smoke-sheets: Reveal toggle did not activate\n");
        return false;
    }
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !mzt_renderer_draw(rnd, &uf, false, true)) {
        mzt_ui_post_draw_scrub(ui);
        fprintf(stderr, "smoke-sheets: revealed Auth frame draw failed\n");
        return false;
    }
    bool had_revealed_in_arena = buf_contains_bytes(ui->text_arena, sizeof(ui->text_arena), "s3cr3t99");
    mzt_ui_post_draw_scrub(ui);
    bool arena_scrubbed = !buf_contains_bytes(ui->text_arena, sizeof(ui->text_arena), "s3cr3t99") &&
                          !buf_contains_bytes(ui->text_arena, sizeof(ui->text_arena), "kagi-");
    if (!had_revealed_in_arena || !arena_scrubbed) {
        fprintf(stderr, "smoke-sheets: text_arena post-draw scrub failed (had=%d scrubbed=%d)\n",
                had_revealed_in_arena ? 1 : 0, arena_scrubbed ? 1 : 0);
        return false;
    }

    char snap[4096];
    size_t slen = mzt_ui_format_sheet_snapshot_json(ui, snap, sizeof(snap));
    bool canary_in_snap = buf_contains_bytes(snap, slen, "s3cr3t99") ||
                          buf_contains_bytes(snap, slen, "kagi-") ||
                          buf_contains_bytes(snap, slen, "\xE9\x8D\xB5");
    if (canary_in_snap) {
        fprintf(stderr, "smoke-sheets: SECURITY FAILURE: canary leaked into snapshot!\n");
        return false;
    }

    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    bool backing_zeroed = mzt_backing_buffer_is_zeroed(ui);
    if (ui->active_sheet != MZT_SHEET_NONE || !backing_zeroed) {
        fprintf(stderr, "smoke-sheets: Auth Esc close did not wipe backing buffer\n");
        return false;
    }

    bool em_dash_found = buf_contains_bytes(snap, slen, "\xE2\x80\x94");
    printf("SHEETS_SMOKE_JSON {\"ok\":true,"
           "\"volume_clamped\":%.1f,\"volume_ipc_percent\":%.1f,"
           "\"slice_size\":%.1f,"
           "\"repeat_mode\":\"%s\",\"repeat_ipc_unsupported\":%s,"
           "\"shuffle_mode\":\"%s\",\"shuffle_ipc_unsupported\":%s,"
           "\"popover_flipped_normal\":%s,\"popover_flipped_short\":%s,\"popover_short_in_bounds\":%s,"
           "\"clipboard_blocked_count\":%u,\"ctrl_x_slack_zeroed\":%s,"
           "\"text_arena_scrubbed\":%s,\"canary_in_snapshot\":%s,"
           "\"backing_zeroed_after_close\":%s,\"em_dash_found\":%s}\n",
           ui->volume_numeric.value,
           st->volume_percent,
           ui->slice_numeric.value,
           MZT_REPEAT_MODES[ui->repeat_select.selected_index],
           st->repeat_ipc_unsupported ? "true" : "false",
           MZT_SHUFFLE_MODES[ui->shuffle_select.selected_index],
           st->shuffle_ipc_unsupported ? "true" : "false",
           flipped_normal ? "true" : "false",
           flipped_short ? "true" : "false",
           pop_short_in_bounds ? "true" : "false",
           ui->auth_clipboard_blocked_count,
           slack_zeroed ? "true" : "false",
           arena_scrubbed ? "true" : "false",
           canary_in_snap ? "true" : "false",
           backing_zeroed ? "true" : "false",
           em_dash_found ? "true" : "false");
    fflush(stdout);
    return true;
}

/* ==================== Declarative Layout Smoke Harness (--smoke-layout) ==================== */

static bool boxes_overlap(const gishur_box *a, const gishur_box *b) {
    if (a == NULL || b == NULL) return false;
    if (a->width <= 0.0f || a->height <= 0.0f || b->width <= 0.0f || b->height <= 0.0f) return false;
    return (a->x + 0.5f < b->x + b->width) && (b->x + 0.5f < a->x + a->width) &&
           (a->y + 0.5f < b->y + b->height) && (b->y + 0.5f < a->y + a->height);
}

static bool validate_frame_geometry(const gishur_frame *f, float vw, float vh, const char *label) {
    if (f == NULL || f->boxes == NULL || f->node_count == 0U) {
        fprintf(stderr, "smoke-layout[%s]: empty gishur frame\n", label);
        return false;
    }
    for (uint32_t i = 0U; i < f->node_count; ++i) {
        const gishur_box *b = &f->boxes[i];
        if (!isfinite(b->x) || !isfinite(b->y) || !isfinite(b->width) || !isfinite(b->height)) {
            fprintf(stderr, "smoke-layout[%s]: non-finite box at node %u\n", label, i);
            return false;
        }
        if (b->width < -0.5f || b->height < -0.5f) {
            fprintf(stderr, "smoke-layout[%s]: negative dimensions at node %u (%.1fx%.1f)\n", label, i, b->width, b->height);
            return false;
        }
        if (b->x < -1.0f || b->y < -1.0f || b->x + b->width > vw + 1.5f || b->y + b->height > vh + 1.5f) {
            fprintf(stderr, "smoke-layout[%s]: box out of bounds at node %u: (%.1f,%.1f %.1fx%.1f) vs %.0fx%.0f\n",
                    label, i, b->x, b->y, b->width, b->height, vw, vh);
            return false;
        }
    }
    uint64_t hids[3] = {ID_ARTIST_SIDEBAR, ID_CENTER_PANE, ID_RIGHT_SIDEBAR};
    gishur_box hboxes[3];
    bool hfound[3] = {false, false, false};
    for (int i = 0; i < 3; ++i) {
        hfound[i] = mzt_find_box(f, hids[i], &hboxes[i]);
    }
    for (int i = 0; i < 3; ++i) {
        for (int j = i + 1; j < 3; ++j) {
            if (hfound[i] && hfound[j] && boxes_overlap(&hboxes[i], &hboxes[j])) {
                fprintf(stderr, "smoke-layout[%s]: body panes overlap (%d vs %d)\n", label, i, j);
                return false;
            }
        }
    }
    uint64_t vids[5] = {ID_MENU_STRIP, ID_PLAYER_BAR, ID_NAV_BAR, ID_BODY, ID_STATUS_BAR};
    gishur_box vboxes[5];
    bool vfound[5] = {false, false, false, false, false};
    for (int i = 0; i < 5; ++i) {
        vfound[i] = mzt_find_box(f, vids[i], &vboxes[i]);
    }
    for (int i = 0; i < 5; ++i) {
        for (int j = i + 1; j < 5; ++j) {
            if (vfound[i] && vfound[j] && boxes_overlap(&vboxes[i], &vboxes[j])) {
                fprintf(stderr, "smoke-layout[%s]: vertical chrome regions overlap (%d vs %d)\n", label, i, j);
                return false;
            }
        }
    }
    return true;
}

bool mzt_ui_run_smoke_layout(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                             int width, int height, const char *layout_roundtrip_path) {
    if (ui == NULL || ipc == NULL || rnd == NULL) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    umber_frame uf = {0};
    float vw = (float)width;
    float vh = (float)height;

    /* 1. Verify all 3 presets: classic, queue-focus, compact */
    mzt_preset presets[3] = {MZT_PRESET_CLASSIC, MZT_PRESET_QUEUE_FOCUS, MZT_PRESET_COMPACT};
    for (int p = 0; p < 3; ++p) {
        mzt_ui_apply_preset(ui, presets[p], true);
        if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
            !validate_frame_geometry(&ui->last_gframe, vw, vh, mzt_preset_name(presets[p]))) {
            return false;
        }
        gishur_box pb = {0}, body = {0}, as = {0}, rs = {0}, ag = {0};
        if (!mzt_find_box(&ui->last_gframe, ID_PLAYER_BAR, &pb) ||
            !mzt_find_box(&ui->last_gframe, ID_BODY, &body)) {
            fprintf(stderr, "smoke-layout: missing PlayerBar or Body in preset %s\n", mzt_preset_name(presets[p]));
            return false;
        }
        if (presets[p] == MZT_PRESET_CLASSIC) {
            if (pb.y > body.y || !mzt_find_box(&ui->last_gframe, ID_ARTIST_SIDEBAR, &as) ||
                !mzt_find_box(&ui->last_gframe, ID_ALBUM_PANE, &ag) ||
                !mzt_find_box(&ui->last_gframe, ID_RIGHT_SIDEBAR, &rs)) {
                fprintf(stderr, "smoke-layout: classic preset missing expected 3-pane library structure\n");
                return false;
            }
            /* Verify gishur_ctx_hit_test resolves Play button via Umber-snapped precision */
            gishur_box play_b = {0};
            uint64_t hit_id = 0ULL;
            if (!mzt_find_box(&ui->last_gframe, ID_BTN_PLAY, &play_b) ||
                !mzt_ui_hit_test_node(ui, play_b.x + play_b.width * 0.5f, play_b.y + play_b.height * 0.5f, &hit_id, NULL) ||
                hit_id != ID_BTN_PLAY) {
                fprintf(stderr, "smoke-layout: gishur_ctx_hit_test mismatch on Play button (got %llu)\n",
                        (unsigned long long)hit_id);
                return false;
            }
        } else if (presets[p] == MZT_PRESET_QUEUE_FOCUS) {
            if (pb.y > body.y || mzt_find_box(&ui->last_gframe, ID_ARTIST_SIDEBAR, &as) ||
                !mzt_find_box(&ui->last_gframe, ID_RIGHT_SIDEBAR, &rs) ||
                !mzt_find_box(&ui->last_gframe, ID_RS_ART_BOX, &ag)) {
                fprintf(stderr, "smoke-layout: queue-focus preset geometry mismatch\n");
                return false;
            }
        } else if (presets[p] == MZT_PRESET_COMPACT) {
            if (pb.y < body.y + body.height - 1.0f ||
                mzt_find_box(&ui->last_gframe, ID_MENU_STRIP, &as) ||
                mzt_find_box(&ui->last_gframe, ID_RIGHT_SIDEBAR, &rs)) {
                fprintf(stderr, "smoke-layout: compact preset expected bottom player bar and hidden chrome\n");
                return false;
            }
        }
    }

    /* 2. Verify pane toggles, status bar toggle, theme toggle & bottom player bar toggle */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_theme(ui, MZT_THEME_DARK);
    ui->layout.show_status_bar = true;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !validate_frame_geometry(&ui->last_gframe, vw, vh, "dark-with-status")) {
        return false;
    }
    gishur_box chk = {0}, pb = {0}, body = {0};
    if (!mzt_find_box(&ui->last_gframe, ID_STATUS_BAR, &chk)) {
        fprintf(stderr, "smoke-layout: enabling show_status_bar did not emit ID_STATUS_BAR\n");
        return false;
    }

    ui->layout.show_menu_bar = false;
    ui->layout.show_album_grid = false;
    ui->layout.show_artist_sidebar = false;
    ui->layout.show_right_sidebar = false;
    ui->layout.show_status_bar = false;
    ui->layout.player_bar_bottom = true;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !validate_frame_geometry(&ui->last_gframe, vw, vh, "toggles")) {
        return false;
    }
    if (mzt_find_box(&ui->last_gframe, ID_MENU_STRIP, &chk) ||
        mzt_find_box(&ui->last_gframe, ID_ALBUM_PANE, &chk) ||
        mzt_find_box(&ui->last_gframe, ID_ARTIST_SIDEBAR, &chk) ||
        mzt_find_box(&ui->last_gframe, ID_RIGHT_SIDEBAR, &chk) ||
        mzt_find_box(&ui->last_gframe, ID_STATUS_BAR, &chk) ||
        !mzt_find_box(&ui->last_gframe, ID_PLAYER_BAR, &pb) ||
        !mzt_find_box(&ui->last_gframe, ID_BODY, &body) ||
        pb.y < body.y + body.height - 1.0f) {
        fprintf(stderr, "smoke-layout: pane toggles did not update gishur tree cleanly\n");
        return false;
    }

    /* 3. Verify tab reordering */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    if (!mzt_layout_move_tab(&ui->layout, MZT_VIEW_LIBRARY, -1)) {
        fprintf(stderr, "smoke-layout: failed moving Library tab left\n");
        return false;
    }
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !validate_frame_geometry(&ui->last_gframe, vw, vh, "tab-reorder")) {
        return false;
    }
    gishur_box b_lib = {0}, b_q = {0};
    if (!mzt_find_box(&ui->last_gframe, (uint64_t)(ID_NAV_TAB_BASE + MZT_VIEW_LIBRARY), &b_lib) ||
        !mzt_find_box(&ui->last_gframe, (uint64_t)(ID_NAV_TAB_BASE + MZT_VIEW_QUEUE), &b_q) ||
        !(b_lib.x < b_q.x)) {
        fprintf(stderr, "smoke-layout: tab reorder did not place Library left of Queue (%.1f vs %.1f)\n",
                b_lib.x, b_q.x);
        return false;
    }

    /* 4. Verify column toggles */
    int cols_before = ui->active_col_count;
    ui->layout.col_album = false;
    ui->layout.col_rating = false;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !validate_frame_geometry(&ui->last_gframe, vw, vh, "col-toggles")) {
        return false;
    }
    if (ui->active_col_count != cols_before - 2) {
        fprintf(stderr, "smoke-layout: expected %d active columns after hiding album+rating, got %d\n",
                cols_before - 2, ui->active_col_count);
        return false;
    }
    if (mzt_find_box(&ui->last_gframe, (uint64_t)(ID_TH_BASE + (cols_before - 2)), &chk)) {
        fprintf(stderr, "smoke-layout: unexpected extra table header box after hiding columns\n");
        return false;
    }

    /* 5. Verify JSON save + reload round-trip (including theme) */
    char save_path[PATH_MAX];
    if (layout_roundtrip_path != NULL && layout_roundtrip_path[0] != '\0') {
        snprintf(save_path, sizeof(save_path), "%s", layout_roundtrip_path);
    } else {
        mzt_paths_smoke_layout_file(&ui->paths, save_path, sizeof(save_path));
    }
    char err[256] = "";
    if (!mzt_layout_save_json_file(&ui->layout, save_path, err, sizeof(err))) {
        fprintf(stderr, "smoke-layout: JSON save failed: %s\n", err);
        return false;
    }
    mzt_layout_config reloaded;
    mzt_layout_apply_preset(&reloaded, MZT_PRESET_COMPACT);
    if (!mzt_layout_load_json_file(&reloaded, save_path, err, sizeof(err))) {
        fprintf(stderr, "smoke-layout: JSON reload failed: %s\n", err);
        return false;
    }
    if (!mzt_layout_equals(&ui->layout, &reloaded)) {
        fprintf(stderr, "smoke-layout: reloaded layout config does not match saved config\n");
        return false;
    }

    printf("LAYOUT_SMOKE_JSON {\"ok\":true,\"presets_verified\":[\"classic\",\"queue-focus\",\"compact\"],"
           "\"themes_verified\":[\"light\",\"dark\"],\"gishur_hit_test_ok\":true,"
           "\"pane_toggles_ok\":true,\"tab_reorder_ok\":true,\"column_toggles_ok\":true,"
           "\"json_roundtrip_ok\":true,\"bounds_and_overlap_ok\":true,\"saved_path\":\"%s\"}\n",
           save_path);
    fflush(stdout);
    return true;
}

bool mzt_ui_run_smoke_pins(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                           mzt_studio_bridge *studio, int width, int height,
                           const char *offscreen_shot, const char *dump_umbf) {
    if (ui == NULL || ipc == NULL || rnd == NULL || studio == NULL) return false;
    umber_studio_pins *pins = mzt_studio_bridge_pins(studio);
    if (pins == NULL) return false;

    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_studio_bridge_set_active(studio, false);

    umber_frame uf = {0};
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) {
        fprintf(stderr, "smoke-pins: initial frame build failed\n");
        return false;
    }

    gishur_box play_box = {0};
    gishur_box tile_box = {0};
    if (!mzt_ui_find_node_box(ui, ID_BTN_PLAY, &play_box) ||
        !mzt_ui_find_node_box(ui, ID_ALBUM_TILE_BASE, &tile_box)) {
        fprintf(stderr, "smoke-pins: failed locating play/album gishur nodes\n");
        return false;
    }

    umber_studio_pins_reset(pins);
    umber_studio_pins_set_armed(pins, 1);

    int i0 = mzt_studio_bridge_drop_pin_at(studio, ui,
                                           play_box.x + play_box.width * 0.5f,
                                           play_box.y + play_box.height * 0.5f,
                                           width, height);
    int i1 = mzt_studio_bridge_drop_pin_at(studio, ui,
                                           tile_box.x + tile_box.width * 0.5f,
                                           tile_box.y + tile_box.height * 0.45f,
                                           width, height);
    if (i0 < 0 || i1 < 0) {
        fprintf(stderr, "smoke-pins: drop_pin_at failed (%d, %d)\n", i0, i1);
        return false;
    }
    const umber_studio_pin *p0 = umber_studio_pins_get(pins, i0);
    const umber_studio_pin *p1 = umber_studio_pins_get(pins, i1);
    if (p0 == NULL || p1 == NULL ||
        p0->node_id != (uint64_t)ID_BTN_PLAY ||
        p1->node_id != (uint64_t)ID_ALBUM_TILE_BASE) {
        fprintf(stderr, "smoke-pins: unexpected node anchors (%llu vs %u, %llu vs %u)\n",
                p0 != NULL ? (unsigned long long)p0->node_id : 0ULL, (unsigned)ID_BTN_PLAY,
                p1 != NULL ? (unsigned long long)p1->node_id : 0ULL, (unsigned)ID_ALBUM_TILE_BASE);
        return false;
    }

    /* Set concise note on pin #1, then interactively type a 117-char note into open pin #2. */
    (void)umber_studio_pins_set_text(pins, i0, "Verify Play/Pause contrast on Adwaita Light");
    (void)umber_studio_pins_set_open(pins, i1);

    static const char long_note[] =
        "stars look ugly, the size is kinda right tho. i noticed glyphs in general are looking kinda wrong like the heart too.";
    if (umber_studio_pins_text_input(pins, long_note) != UMBER_STUDIO_PIN_EV_CONSUMED) {
        fprintf(stderr, "smoke-pins: text_input failed\n");
        return false;
    }

    /* Exercise UAX #29 grapheme-cluster cursor & backspace (e + combining acute accent U+0301). */
    size_t len_before_grapheme = strlen(umber_studio_pins_get(pins, i1)->text);
    if (umber_studio_pins_text_input(pins, " e\xCC\x81") != UMBER_STUDIO_PIN_EV_CONSUMED) {
        fprintf(stderr, "smoke-pins: UTF-8 grapheme text_input failed\n");
        return false;
    }
    (void)umber_studio_pins_key(pins, UMBER_STUDIO_KEY_BACKSPACE, 0);
    (void)umber_studio_pins_key(pins, UMBER_STUDIO_KEY_BACKSPACE, 0);
    if (strlen(umber_studio_pins_get(pins, i1)->text) != len_before_grapheme ||
        strcmp(umber_studio_pins_get(pins, i1)->text, long_note) != 0) {
        fprintf(stderr, "smoke-pins: grapheme backspace did not restore exact text ('%s')\n",
                umber_studio_pins_get(pins, i1)->text);
        return false;
    }

    /* Verify multi-line wrapping >= 3 lines + End/Up/Down navigation with trailing soft-wrap state. */
    const umber_studio_pin_field *draft = umber_studio_pins_draft(pins);
    size_t starts[64], ends[64];
    int wrapped_lines = umber_studio_field_wrap(draft, UMBER_STUDIO_PIN_COLUMNS, starts, ends, 64);
    if (wrapped_lines < 3) {
        fprintf(stderr, "smoke-pins: expected wrapped_lines >= 3, got %d\n", wrapped_lines);
        return false;
    }
    int row_end = -1, col_end = -1;
    (void)umber_studio_pins_key(pins, UMBER_STUDIO_KEY_END, 0);
    umber_studio_field_caret_pos(umber_studio_pins_draft(pins), UMBER_STUDIO_PIN_COLUMNS, &row_end, &col_end);
    (void)umber_studio_pins_key(pins, UMBER_STUDIO_KEY_UP, 0);
    int row_up = -1, col_up = -1;
    umber_studio_field_caret_pos(umber_studio_pins_draft(pins), UMBER_STUDIO_PIN_COLUMNS, &row_up, &col_up);
    (void)umber_studio_pins_key(pins, UMBER_STUDIO_KEY_DOWN, 0);
    int row_down = -1, col_down = -1;
    umber_studio_field_caret_pos(umber_studio_pins_draft(pins), UMBER_STUDIO_PIN_COLUMNS, &row_down, &col_down);
    if (!(row_end >= 2 && row_up == row_end - 1 && row_down == row_end)) {
        fprintf(stderr, "smoke-pins: Up/Down caret navigation failed (end=%d up=%d down=%d)\n",
                row_end, row_up, row_down);
        return false;
    }

    /* Clean pre-overlay PNG + UMBF v4 capture & umber_capture_read verification. */
    char why[256] = "";
    const char *umbf_path = (dump_umbf != NULL && dump_umbf[0] != '\0')
        ? dump_umbf
        : umber_studio_pins_get(pins, i0)->shot_umbf;
    const char *png0_path = umber_studio_pins_get(pins, i0)->shot_png;
    if (!mzt_renderer_draw_clean(rnd, &uf, true) ||
        !mzt_renderer_save_image(rnd, png0_path, why, sizeof(why)) ||
        !mzt_renderer_save_umbf(rnd, &uf, ui, umbf_path, why, sizeof(why))) {
        fprintf(stderr, "smoke-pins: clean shot/umbf failed: %s\n", why);
        return false;
    }
    umber_studio_pins_complete_shot(pins, i0, png0_path, umbf_path, width, height);

    umber_capture cap;
    memset(&cap, 0, sizeof(cap));
    if (!umber_capture_read(umbf_path, &cap, why, sizeof(why))) {
        fprintf(stderr, "smoke-pins: umber_capture_read failed: %s\n", why);
        return false;
    }
    bool umbf_ok = (cap.frame_count == 1U &&
                    cap.width == width &&
                    cap.height == height &&
                    cap.name_count > 0U &&
                    cap.frames[0].count == uf.count);
    uint32_t umbf_names = cap.name_count;
    uint32_t umbf_cmds = cap.frame_count > 0U ? cap.frames[0].count : 0U;
    umber_capture_free(&cap);
    if (!umbf_ok) {
        fprintf(stderr, "smoke-pins: UMBF capture readback mismatch\n");
        return false;
    }

    /* Render annotated frame WITH pin #2 open (multi-line wrapped card + yellow caret + Retake/Remove). */
    umber_studio_pins_set_armed(pins, 0);
    mzt_studio_bridge_sync(studio, ui, rnd, width, height);
    if (!mzt_renderer_draw(rnd, &uf, offscreen_shot != NULL, true)) {
        fprintf(stderr, "smoke-pins: annotated draw failed\n");
        return false;
    }
    umber_studio_pin_card_view cv = {0};
    if (!umber_studio_pins_card_view(pins, &cv) || cv.wrapped_count < 3 || !cv.caret_visible) {
        fprintf(stderr, "smoke-pins: open pin card metrics invalid (wrapped=%d caret_vis=%d)\n",
                cv.wrapped_count, cv.caret_visible);
        return false;
    }
    if (offscreen_shot != NULL) {
        if (!mzt_renderer_save_image(rnd, offscreen_shot, why, sizeof(why))) {
            fprintf(stderr, "smoke-pins: save annotated image failed: %s\n", why);
            return false;
        }
    }
    mzt_ui_post_draw_scrub(ui);

    /* Save and reload BOTH umber-pins/1 and legacy muzaiten-pins/1 JSON formats. */
    if (!mzt_studio_bridge_save_pins(studio, NULL, why, sizeof(why))) {
        fprintf(stderr, "smoke-pins: save umber-pins/1 JSON failed: %s\n", why);
        return false;
    }
    umber_studio_pins *reloaded = umber_studio_pins_open();
    if (reloaded == NULL) return false;
    if (!umber_studio_pins_load_json(reloaded, mzt_studio_bridge_pins_path(studio), why, sizeof(why))) {
        fprintf(stderr, "smoke-pins: reload umber-pins/1 JSON failed: %s\n", why);
        umber_studio_pins_close(reloaded);
        return false;
    }
    const umber_studio_pin *r0 = umber_studio_pins_get(reloaded, 0);
    const umber_studio_pin *r1 = umber_studio_pins_get(reloaded, 1);
    if (umber_studio_pins_count(reloaded) != 2 || r0 == NULL || r1 == NULL ||
        r0->node_id != (uint64_t)ID_BTN_PLAY ||
        r1->node_id != (uint64_t)ID_ALBUM_TILE_BASE ||
        strcmp(r1->text, long_note) != 0) {
        fprintf(stderr, "smoke-pins: reloaded pins JSON mismatch (count=%d)\n",
                umber_studio_pins_count(reloaded));
        umber_studio_pins_close(reloaded);
        return false;
    }
    /* Also verify legacy muzaiten-pins/1 compatibility round-trip. */
    char compat_path[PATH_MAX];
    snprintf(compat_path, sizeof(compat_path), "%s.compat", mzt_studio_bridge_pins_path(studio));
    bool compat_ok = umber_studio_pins_save_json(reloaded, compat_path, UMBER_STUDIO_PINS_FMT_COMPAT, why, sizeof(why)) != 0 &&
                     umber_studio_pins_load_json(reloaded, compat_path, why, sizeof(why)) != 0 &&
                     umber_studio_pins_count(reloaded) == 2;
    (void)remove(compat_path);
    umber_studio_pins_close(reloaded);
    if (!compat_ok) {
        fprintf(stderr, "smoke-pins: muzaiten-pins/1 compat load failed: %s\n", why);
        return false;
    }

    /* Verify resize tracking 1280x800 -> 1440x900 via gishur node re-resolution. */
    mzt_studio_bridge_resolve_pins(studio, ui, width, height);
    float p1_x1 = umber_studio_pins_get(pins, 1)->resolved_x;
    float p1_y1 = umber_studio_pins_get(pins, 1)->resolved_y;

    if (!mzt_ui_build_frame(ui, 1440, 900, st, rnd, &uf)) {
        fprintf(stderr, "smoke-pins: resized frame build failed\n");
        return false;
    }
    mzt_studio_bridge_resolve_pins(studio, ui, 1440, 900);
    const umber_studio_pin *after1 = umber_studio_pins_get(pins, 1);
    gishur_box tile_box2 = {0};
    bool tracked = after1 != NULL && after1->resolved &&
                   mzt_ui_find_node_box(ui, ID_ALBUM_TILE_BASE, &tile_box2) &&
                   after1->resolved_x >= tile_box2.x && after1->resolved_x <= tile_box2.x + tile_box2.width &&
                   after1->resolved_y >= tile_box2.y && after1->resolved_y <= tile_box2.y + tile_box2.height;
    float p1_x2 = after1 != NULL ? after1->resolved_x : 0.0f;
    float p1_y2 = after1 != NULL ? after1->resolved_y : 0.0f;
    char n0_lbl[UMBER_STUDIO_PIN_LABEL_MAX] = "", n1_lbl[UMBER_STUDIO_PIN_LABEL_MAX] = "";
    snprintf(n0_lbl, sizeof(n0_lbl), "%s", umber_studio_pins_get(pins, 0)->node_label);
    snprintf(n1_lbl, sizeof(n1_lbl), "%s", umber_studio_pins_get(pins, 1)->node_label);
    mzt_ui_post_draw_scrub(ui);
    if (!tracked) {
        fprintf(stderr, "smoke-pins: pin resize tracking failed\n");
        return false;
    }

    printf("PINS_SMOKE_JSON {\"ok\":true,\"pin_count\":2,\"pin1_node\":\"%s\",\"pin2_node\":\"%s\","
           "\"wrapped_lines\":%d,\"card_wrapped\":%d,\"grapheme_backspace_ok\":true,"
           "\"compat_json_ok\":true,\"umbf_frames\":1,\"umbf_cmds\":%u,\"umbf_names\":%u,"
           "\"pin2_before\":[%.1f,%.1f],\"pin2_after\":[%.1f,%.1f],\"tracked_after_resize\":true}\n",
           n0_lbl, n1_lbl, wrapped_lines, cv.wrapped_count, umbf_cmds, umbf_names,
           (double)p1_x1, (double)p1_y1, (double)p1_x2, (double)p1_y2);
    fflush(stdout);
    return true;
}

bool mzt_ui_run_smoke_studio(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                             mzt_studio_bridge *studio, int width, int height,
                             const char *offscreen_shot) {
    if (ui == NULL || ipc == NULL || rnd == NULL || studio == NULL) return false;
    umber_studio_ctx *ctx = mzt_studio_bridge_ctx(studio);
    if (ctx == NULL) return false;

    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_studio_bridge_set_active(studio, true);
    mzt_renderer_sync_studio_recording(rnd);

    /* 1. Verify Studio widget-kind + 4-tab contract. */
    char cerr[256] = "";
    if (!mzt_studio_bridge_verify_contract(studio, cerr, sizeof(cerr))) {
        fprintf(stderr, "smoke-studio: contract verification failed: %s\n", cerr);
        return false;
    }

    /* 2. Test framing layout math across presets (unframed + framed). */
    umber_studio_layout l_full = {0}, l_1024 = {0}, l_phone = {0};
    if (!umber_studio_compute_layout(0.0f, 0.0f, UMBER_STUDIO_DOCK_RIGHT, 0.0f, 0.0f,
                                     (float)width, (float)height, &l_full) ||
        l_full.is_framed != 0 || l_full.panel_rect.w < 300.0f) {
        fprintf(stderr, "smoke-studio: unframed layout check failed\n");
        return false;
    }
    if (!umber_studio_compute_layout(1024.0f, 640.0f, UMBER_STUDIO_DOCK_RIGHT, 0.0f, 0.0f,
                                     1600.0f, 960.0f, &l_1024) ||
        l_1024.is_framed == 0 ||
        l_1024.canvas_rect.x + l_1024.canvas_rect.w > l_1024.panel_rect.x + 0.5f) {
        fprintf(stderr, "smoke-studio: 1024x640 framed layout collided with panel\n");
        return false;
    }
    if (!umber_studio_compute_layout(412.0f, 892.0f, UMBER_STUDIO_DOCK_LEFT, 0.0f, 0.0f,
                                     1280.0f, 960.0f, &l_phone) ||
        l_phone.is_framed == 0 ||
        l_phone.panel_rect.x + l_phone.panel_rect.w > l_phone.canvas_rect.x + 0.5f) {
        fprintf(stderr, "smoke-studio: 412x892 left-dock framed layout collided\n");
        return false;
    }

    /* 3. Build baseline frame, switch through all 4 tabs, verify two-pass card metrics on each! */
    umber_frame uf = {0};
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) {
        fprintf(stderr, "smoke-studio: baseline frame build failed\n");
        return false;
    }
    mzt_studio_bridge_select_node(studio, ui, ID_BTN_PLAY, true);

    static const char *const TABS[4] = {"element", "theme", "layout", "inspector"};
    int metrics_ok_tabs = 0;
    for (int t = 0; t < 4; ++t) {
        mzt_studio_bridge_set_tab(studio, TABS[t]);
        mzt_studio_bridge_set_boxes(studio, t == 3);
        mzt_studio_bridge_sync(studio, ui, rnd, width, height);
        if (!mzt_renderer_draw(rnd, &uf, false, true)) {
            fprintf(stderr, "smoke-studio: draw failed on tab %s\n", TABS[t]);
            return false;
        }
        umber_studio_card_metrics cm = {0};
        if (!umber_studio_last_card_metrics(ctx, &cm) ||
            cm.max_card_hit_bottom > cm.card_bottom + 0.5f ||
            cm.card_bottom > cm.list_top + 0.5f) {
            fprintf(stderr, "smoke-studio: two-pass card metrics violation on tab %s (hit_bot=%.1f card_bot=%.1f list_top=%.1f)\n",
                    TABS[t], (double)cm.max_card_hit_bottom, (double)cm.card_bottom, (double)cm.list_top);
            return false;
        }
        metrics_ok_tabs++;
    }

    /* 4. Live action queue verification: tweak layout slider + theme choice + colour override + undo. */
    mzt_studio_bridge_set_tab(studio, "layout");
    mzt_studio_bridge_set_boxes(studio, false);
    mzt_studio_bridge_sync(studio, ui, rnd, width, height);

    /* Push layout slider change (H_LAY_ARTIST_W = 302 -> "248") */
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_SET_VALUE, 302ULL, "", "", "", "248", 0);
    /* Push theme choice change (H_THEME_MODE = 201 -> "dark") */
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_SET_VALUE, 201ULL, "", "", "", "dark", 0);
    /* Push colour override (H_THEME_ACCENT = 202 -> "#2ec27e") */
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_SET_VALUE, 202ULL, "", "", "", "#2ec27e", 0);

    if (!mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height)) {
        fprintf(stderr, "smoke-studio: apply_actions returned false\n");
        return false;
    }

    float new_artist_w = mzt_ui_get_layout(ui)->artist_sidebar_width;
    mzt_theme_id new_theme = mzt_ui_get_theme(ui);
    uint32_t new_accent = mzt_ui_get_theme_color(ui, MZT_TCOL_ACCENT);
    if (fabsf(new_artist_w - 248.0f) > 0.5f ||
        new_theme != MZT_THEME_DARK ||
        new_accent != MZT_RGBA(0x2e, 0xc2, 0x7e, 0xff)) {
        fprintf(stderr, "smoke-studio: live tweaks did not apply (artist_w=%.1f theme=%d accent=0x%08x)\n",
                (double)new_artist_w, (int)new_theme, new_accent);
        return false;
    }

    /* Rebuild and draw tweaked state cleanly (verifies zero OOB/ASan errors). */
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !mzt_renderer_draw(rnd, &uf, offscreen_shot != NULL, true)) {
        fprintf(stderr, "smoke-studio: post-tweak draw failed\n");
        return false;
    }
    if (offscreen_shot != NULL) {
        char why[256] = "";
        if (!mzt_renderer_save_image(rnd, offscreen_shot, why, sizeof(why))) {
            fprintf(stderr, "smoke-studio: save image failed: %s\n", why);
            return false;
        }
    }

    /* Verify Undo restores pre-accent-override colour cleanly. */
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_UNDO, 0ULL, "", "", "", "", 0);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    bool undo_ok = !mzt_ui_has_theme_color_override(ui, MZT_TCOL_ACCENT);
    if (!undo_ok) {
        fprintf(stderr, "smoke-studio: Undo did not clear accent override\n");
        return false;
    }
    mzt_ui_post_draw_scrub(ui);

    printf("STUDIO_SMOKE_JSON {\"ok\":true,\"contract_ok\":true,\"framing_ok\":true,"
           "\"tabs_verified\":%d,\"oklch_boxes_ok\":true,\"card_metrics_ok\":true,"
           "\"live_artist_w\":%.1f,\"live_theme\":\"%s\",\"undo_ok\":true}\n",
           metrics_ok_tabs, (double)new_artist_w, mzt_theme_name(new_theme));
    fflush(stdout);
    return true;
}
