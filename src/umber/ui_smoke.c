#include "ui_internal.h"
#include "ui_access.h"
#include "ui_access_actions.h"
#include "json.h"
#include "sha256.h"
#include "studio_bridge.h"

#include <umber-shell/host_testing.h>

#if MUZAITEN_UMBER_DEV_TOOLS
#include <umber/autopsy.h>
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <png.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct smoke_wake_state {
    _Atomic uint32_t flags;
    _Atomic uint64_t last_gen;
} smoke_wake_state;

static void smoke_wake_cb(void *user_data, uint32_t flags, uint64_t geometry_gen) {
    smoke_wake_state *st = (smoke_wake_state *)user_data;
    if (st == NULL) return;
    atomic_store_explicit(&st->last_gen, geometry_gen, memory_order_release);
    atomic_fetch_or_explicit(&st->flags, flags, memory_order_acq_rel);
}

static bool smoke_coalesced_wait(void) {
    Uint32 marker = SDL_RegisterEvents(1);
    if (marker == 0U) return false;
    SDL_Event ev = {.user = {.type = marker, .code = 42}};
    if (!SDL_PushEvent(&ev)) return false;
    uint64_t deadline = SDL_GetTicks() + 250U;
    while (SDL_GetTicks() < deadline && ush_event_wait_coalesced(&ev, 10)) {
        if (ev.type == marker) return ev.user.code == 42;
    }
    return false;
}

static bool smoke_host_resume(ush_host *host, mzt_ui *ui, const umber_frame *frame) {
    const uint64_t timeout_ns = UINT64_C(1000000000);
    ush_geometry_snapshot geom;
    bool redraw = false;
    SDL_Event ev = {.window = {.type = SDL_EVENT_WINDOW_OCCLUDED, .windowID = 0U}};
    if (!ush_host_observe_window_event(host, &ev, &redraw) || redraw || ush_host_begin_frame(host, &geom) ||
        !ush_host_take_cancel_interaction(host) || ush_host_take_cancel_interaction(host)) {
        fprintf(stderr, "smoke-layout: occluded host did not suspend and cancel interaction\n");
        return false;
    }

    ev.type = SDL_EVENT_WINDOW_FOCUS_LOST;
    ui->seek_dragging = true;
    ui->row_drag_active = true;
    ui->row_drag_armed = true;
    ui->list_sb.dragging = true;
    ui->dlg.sb.dragging = true;
    ui->drag_splitter = MZT_SPLIT_LIB_LEFT;
    ui->drag_col_handle = 0;
    ui->drag_col_reorder_vis = 0;
    ui->drag_tab_view = MZT_VIEW_QUEUE;
    ui->drag_tab_active = true;
    if (!ush_host_observe_window_event(host, &ev, NULL) || !ush_event_cancels_interaction(&ev, 0U) ||
        !ush_host_take_cancel_interaction(host) || ush_host_is_focused(host)) {
        fprintf(stderr, "smoke-layout: focus loss did not signal cancellation\n");
        return false;
    }
    mzt_ui_cancel_interaction(ui, NULL);
    if (ui->seek_dragging || ui->row_drag_armed || ui->row_drag_active || ui->list_sb.dragging ||
        ui->dlg.sb.dragging || ui->drag_splitter != MZT_SPLIT_NONE || ui->drag_col_handle >= 0 ||
        ui->drag_col_reorder_vis >= 0 || ui->drag_tab_view >= 0 || ui->drag_tab_active) {
        fprintf(stderr, "smoke-layout: focus loss left an active UI gesture\n");
        return false;
    }

    ev.type = SDL_EVENT_WINDOW_EXPOSED;
    if (!ush_host_observe_window_event(host, &ev, &redraw) || !redraw || !ush_host_begin_frame(host, &geom)) {
        fprintf(stderr, "smoke-layout: same-size expose did not resume the host\n");
        return false;
    }
    ush_host_test_skip_next_frame(host);
    bool retry = ush_host_submit_frame_for_geometry(host, frame, &geom) == USH_OK &&
                 ush_host_wait_idle_timeout(host, timeout_ns) == USH_OK &&
                 ush_host_take_redraw_needed(host) && !ush_host_take_redraw_needed(host) &&
                 (ush_host_take_wake_flags(host) & USH_WAKE_REDRAW) != 0U;
    if (!retry) {
        fprintf(stderr, "smoke-layout: transient resume skips did not request redraw\n");
        return false;
    }
    if (ush_host_submit_frame_for_geometry(host, frame, &geom) != USH_OK ||
        ush_host_wait_idle_timeout(host, timeout_ns) != USH_OK || ush_host_take_redraw_needed(host)) {
        fprintf(stderr, "smoke-layout: resumed host could not settle a frame\n");
        return false;
    }
    ush_host_stats stats;
    ush_host_stats_get(host, &stats);
    return stats.presented_frames > 0U && !stats.worker_failed;
}

static bool smoke_poll_vulkan_record(mzt_renderer *rnd) {
    umber *core = mzt_renderer_vk_core(rnd);
    if (core == NULL) return true;
    umber_backend_info info;
    if (!umber_query_backend_info(core, &info) || info.lost || info.device_generation == 0U) return false;
    char why[128];
    umber_target *target = umber_offscreen_target(mzt_renderer_vk_backend(rnd), 32, 32, why, sizeof(why));
    if (target == NULL) return false;
    umber_record rec = {0};
    umber_frame frame = {.clear = 0xff221100U};
    bool ok = umber_draw(core, target, &frame, &rec) != 0;
    if (ok) {
        uint64_t deadline = SDL_GetTicks() + 1000U;
        umber_poll_status status = umber_poll_record(core, &rec);
        while (status == UMBER_POLL_PENDING && SDL_GetTicks() < deadline) {
            SDL_Delay(1);
            status = umber_poll_record(core, &rec);
        }
        ok = status == UMBER_POLL_COMPLETE && umber_poll_record(core, &rec) == UMBER_POLL_EXPIRED;
    }
    umber_forget_record(core, &rec);
    umber_target_close(target);
    return ok;
}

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
    sb_append_fmt(&sb, "},\"player_bar_bottom\":%s,"
                       "\"repeat\":{\"selected\":%u,\"label\":\"%s\",\"expanded\":%s,\"popover_flipped\":%s},"
                       "\"shuffle\":{\"selected\":%u,\"label\":\"%s\",\"expanded\":%s,\"popover_flipped\":%s}},",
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

static void send_mouse_btn_ev(mzt_ui *ui, mzt_ipc *ipc, bool down, uint8_t button,
                              float x, float y, uint8_t clicks) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    ev.button.button = button;
    ev.button.down = down;
    ev.button.clicks = clicks;
    ev.button.x = x;
    ev.button.y = y;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void send_mouse_move_ev(mzt_ui *ui, mzt_ipc *ipc, float x, float y, SDL_MouseButtonFlags state) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_MOUSE_MOTION;
    ev.motion.x = x;
    ev.motion.y = y;
    ev.motion.state = state;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void send_wheel_ev(mzt_ui *ui, mzt_ipc *ipc, float x, float y, float wx, float wy) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_MOUSE_WHEEL;
    ev.wheel.mouse_x = x;
    ev.wheel.mouse_y = y;
    ev.wheel.x = wx;
    ev.wheel.y = wy;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static size_t smoke_peer_drain(int fd, mzt_ipc *ipc, char *out, size_t cap) {
    size_t len = 0U;
    if (out != NULL && cap > 0U) out[0] = '\0';
    for (int iter = 0; iter < 8; ++iter) {
        if (ipc != NULL) (void)mzt_ipc_poll(ipc, 0);
        char tmp[4096];
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            if (out != NULL && cap > 1U && len + 1U < cap) {
                size_t avail = cap - 1U - len;
                size_t cp = (size_t)n < avail ? (size_t)n : avail;
                memcpy(out + len, tmp, cp);
                len += cp;
                out[len] = '\0';
            }
        } else {
            if (len > 0U || iter >= 1) break;
            if (ipc != NULL) (void)mzt_ipc_poll(ipc, 0);
        }
    }
    return len;
}

static size_t smoke_peer_drain_and_ack(int fd, mzt_ipc *ipc, char *out, size_t cap) {
    size_t total_len = 0U;
    if (out != NULL && cap > 0U) out[0] = '\0';
    for (int round = 0; round < 16; ++round) {
        int lines = 0;
        size_t round_bytes = 0U;
        for (int iter = 0; iter < 16; ++iter) {
            if (ipc != NULL) (void)mzt_ipc_poll(ipc, 0);
            char tmp[4096];
            ssize_t n = read(fd, tmp, sizeof(tmp));
            if (n > 0) {
                round_bytes += (size_t)n;
                for (ssize_t i = 0; i < n; ++i) {
                    if (tmp[i] == '\n') lines++;
                }
                if (out != NULL && cap > 1U && total_len + 1U < cap) {
                    size_t avail = cap - 1U - total_len;
                    size_t cp = (size_t)n < avail ? (size_t)n : avail;
                    memcpy(out + total_len, tmp, cp);
                    total_len += cp;
                    out[total_len] = '\0';
                }
            } else {
                if (round_bytes > 0U || iter >= 1) break;
                if (ipc != NULL) (void)mzt_ipc_poll(ipc, 0);
            }
        }
        if (round_bytes == 0U) break;
        for (int i = 0; i < lines; ++i) {
            static const char ack[] = "{\"ok\":true}\n";
            (void)write(fd, ack, sizeof(ack) - 1U);
        }
        if (ipc != NULL && lines > 0) {
            for (int i = 0; i < 6; ++i) {
                if (!mzt_ipc_poll(ipc, 0)) break;
            }
        }
    }
    return total_len;
}

static bool smoke_peer_send_and_poll(int fd, mzt_ipc *ipc, const char *json_line) {
    if (fd < 0 || json_line == NULL) return false;
    size_t n = strlen(json_line);
    size_t off = 0U;
    while (off < n) {
        ssize_t w = write(fd, json_line + off, n - off);
        if (w <= 0) return false;
        off += (size_t)w;
    }
    if (n == 0U || json_line[n - 1U] != '\n') {
        if (write(fd, "\n", 1U) != 1) return false;
    }
    if (ipc != NULL) {
        for (int i = 0; i < 6; ++i) {
            if (!mzt_ipc_poll(ipc, i == 0 ? 1 : 0)) break;
        }
    }
    return true;
}

static bool smoke_frame_has_text(const umber_frame *uf,
                                 uint32_t elem_filter, const char *needle) {
    if (uf == NULL || needle == NULL) return false;
    size_t nlen = strlen(needle);
    for (uint32_t k = 0U; k < uf->count; ++k) {
        const umber_command *c = &uf->commands[k];
        if (c->kind != UMBER_TEXT || c->text == NULL || c->length < nlen) continue;
        if (elem_filter != 0U && c->element != elem_filter) continue;
        const char *s = c->text;
        for (size_t i = 0U; i + nlen <= (size_t)c->length; ++i) {
            if (memcmp(s + i, needle, nlen) == 0) return true;
        }
    }
    return false;
}

static int smoke_frame_count_text(const umber_frame *uf,
                                  uint32_t elem_filter, const char *needle) {
    int count = 0;
    if (uf == NULL || needle == NULL) return 0;
    size_t nlen = strlen(needle);
    for (uint32_t k = 0U; k < uf->count; ++k) {
        const umber_command *c = &uf->commands[k];
        if (c->kind != UMBER_TEXT || c->text == NULL || c->length < nlen) continue;
        if (elem_filter != 0U && c->element != elem_filter) continue;
        const char *s = c->text;
        for (size_t i = 0U; i + nlen <= (size_t)c->length; ++i) {
            if (memcmp(s + i, needle, nlen) == 0) {
                count++;
                break;
            }
        }
    }
    return count;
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

    if (ui->hub.page != MZT_SETTINGS_APPEARANCE) return false;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
    mzt_theme_id saved = ui->layout.theme;
    bool found_scheme = false;
    for (int i = 0; i < ui->hub.count; ++i) {
        const mzt_settings_hit *hit = &ui->hub.hits[i];
        if (!strcmp(hit->label, "Apply") || !strcmp(hit->label, "Playback")) return false;
        if (strcmp(hit->label, saved == MZT_THEME_DARK ? "Light" : "Dark")) continue;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, hit->box.x + 12, hit->box.y + 12, 1);
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, hit->box.x + 12, hit->box.y + 12, 1);
        found_scheme = true;
    }
    if (!found_scheme || ui->layout.theme == saved || !mzt_settings_hosted(ui)) return false;
    send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "queue");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (ui->hub.page != MZT_SETTINGS_QUEUE || ui->layout.theme == saved) return false;
    send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "layout");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (ui->hub.page != MZT_SETTINGS_APPEARANCE || !ui->hub.layout_tab) return false;
    if (!mzt_ui_build_frame(ui, 500, 380, st, rnd, &uf)) return false;
    bool bars = ui->layout.show_status_bar;
    for (int i = 0; i < ui->hub.count; ++i) {
        const mzt_settings_hit *hit = &ui->hub.hits[i];
        if (hit->box.x < 0 || hit->box.y < 0 || hit->box.x + hit->box.width > 500 ||
            hit->box.y + hit->box.height > 380) return false;
        if (!strcmp(hit->label, "Status bar"))
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, hit->box.x + 12, hit->box.y + 12, 1);
    }
    if (ui->layout.show_status_bar == bars || !mzt_settings_hosted(ui)) return false;
    ui->layout.show_status_bar = bars;
    mzt_ui_set_theme(ui, saved);
    if (!mzt_ui_persist_workspace_runtime(ui)) return false;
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
           "\"live_appearance\":true,\"volume_percent\":%.1f,\"volume_ipc_percent\":%.1f,"
           "\"repeat_mode\":\"%s\",\"repeat_ipc_unsupported\":%s,"
           "\"shuffle_mode\":\"%s\",\"shuffle_ipc_unsupported\":%s,"
           "\"clipboard_blocked_count\":%u,\"ctrl_x_slack_zeroed\":%s,"
           "\"text_arena_scrubbed\":%s,\"canary_in_snapshot\":%s,"
           "\"backing_zeroed_after_close\":%s,\"em_dash_found\":%s}\n",
           ui->volume_numeric.value,
           st->volume_percent,
           MZT_REPEAT_MODES[ui->repeat_select.selected_index],
           st->repeat_ipc_unsupported ? "true" : "false",
           MZT_SHUFFLE_MODES[ui->shuffle_select.selected_index],
           st->shuffle_ipc_unsupported ? "true" : "false",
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

static bool find_visible_rect(const mzt_ui *ui, const gishur_frame *f, uint64_t id, gishur_rect *out) {
    if (ui == NULL || ui->gctx == NULL || f == NULL || f->ids == NULL || out == NULL) return false;
    gishur_hit_config hcfg = mzt_ui_hit_config();
    for (uint32_t i = 0U; i < f->node_count; ++i) {
        if (f->ids[i].value == id) {
            return gishur_ctx_node_visible_rect(ui->gctx, gishur_node_idx_make(i), &hcfg, out);
        }
    }
    return false;
}

static bool validate_frame_geometry(const mzt_ui *ui, const gishur_frame *f,
                                    float vw, float vh, const char *label) {
    if (ui == NULL || f == NULL || f->boxes == NULL || f->node_count == 0U) {
        fprintf(stderr, "smoke-layout[%s]: empty gishur frame\n", label);
        return false;
    }
    gishur_hit_config hcfg = mzt_ui_hit_config();
    for (uint32_t i = 0U; i < f->node_count; ++i) {
        const gishur_box *b = &f->boxes[i];
        if (!isfinite(b->x) || !isfinite(b->y) || !isfinite(b->width) || !isfinite(b->height)) {
            fprintf(stderr, "smoke-layout[%s]: non-finite box at node %u\n", label, i);
            return false;
        }
        if (b->width < -0.5f || b->height < -0.5f) {
            fprintf(stderr, "smoke-layout[%s]: negative dimensions at node %u (%.1fx%.1f)\n",
                    label, i, (double)b->width, (double)b->height);
            return false;
        }
        gishur_rect vr = {0};
        if (ui->gctx != NULL &&
            gishur_ctx_node_visible_rect(ui->gctx, gishur_node_idx_make(i), &hcfg, &vr)) {
            if (vr.x < -1.0f || vr.y < -1.0f ||
                vr.x + vr.width > vw + 1.5f || vr.y + vr.height > vh + 1.5f) {
                fprintf(stderr,
                        "smoke-layout[%s]: visible rect out of bounds at node %u: (%.1f,%.1f %.1fx%.1f) vs %.0fx%.0f\n",
                        label, i, (double)vr.x, (double)vr.y, (double)vr.width, (double)vr.height,
                        (double)vw, (double)vh);
                return false;
            }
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
    uint64_t rsids[3] = {ID_RS_QUEUE_PANE, ID_RS_INFO_PANE, ID_RS_ART_PANE};
    gishur_box rsboxes[3];
    bool rsfound[3] = {false, false, false};
    for (int i = 0; i < 3; ++i) {
        rsfound[i] = mzt_find_box(f, rsids[i], &rsboxes[i]);
    }
    for (int i = 0; i < 3; ++i) {
        for (int j = i + 1; j < 3; ++j) {
            if (rsfound[i] && rsfound[j] && boxes_overlap(&rsboxes[i], &rsboxes[j])) {
                fprintf(stderr, "smoke-layout[%s]: right sidebar panes overlap (%d vs %d)\n", label, i, j);
                return false;
            }
        }
    }
    gishur_box alb_b = {0}, tbl_b = {0};
    if (mzt_find_box(f, ID_ALBUM_PANE, &alb_b) && mzt_find_box(f, ID_TABLE_PANE, &tbl_b) &&
        boxes_overlap(&alb_b, &tbl_b)) {
        fprintf(stderr, "smoke-layout[%s]: center album and track panes overlap\n", label);
        return false;
    }
    return true;
}

static mzt_json *smoke_find_command(const char *wire, const char *command) {
    for (const char *line = wire; *line != '\0';) {
        const char *end = strchr(line, '\n');
        if (end == NULL) break;
        mzt_json *msg = mzt_json_parse(line, (size_t)(end - line));
        if (strcmp(mzt_json_str(mzt_json_get(msg, "command"), ""), command) == 0) return msg;
        mzt_json_free(msg);
        line = end + 1;
    }
    return NULL;
}

static uint64_t smoke_command_id(const char *wire, const char *command) {
    mzt_json *msg = smoke_find_command(wire, command);
    uint64_t id = mzt_json_u64(mzt_json_get(msg, "request_id"), 0);
    mzt_json_free(msg);
    return id;
}

static bool smoke_reply(int peer, mzt_ipc *ipc, uint64_t id, const char *fields) {
    char reply[8192];
    int len = snprintf(reply, sizeof(reply), "{\"request_id\":%llu,%s}",
                       (unsigned long long)id, fields);
    return id > 0U && len > 0 && (size_t)len < sizeof(reply) && smoke_peer_send_and_poll(peer, ipc, reply);
}

static bool smoke_click_history(mzt_ui *ui, mzt_ipc *ipc, mzt_hist_hit_kind kind, int row) {
    for (int i = 0; i < ui->hist_hit_count; ++i) {
        const mzt_hist_hit *hit = &ui->hist_hits[i];
        if (hit->kind != kind || (row >= 0 && hit->index != row)) continue;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, hit->rect.x + hit->rect.width * 0.5f,
                          hit->rect.y + hit->rect.height * 0.5f, 1);
        return true;
    }
    return false;
}

static uint64_t smoke_history_query(const char *wire, int offset, const char *first, const char *second) {
    mzt_json *msg = smoke_find_command(wire, "history-list");
    const mzt_json *args = mzt_json_get(msg, "args");
    const mzt_json *dests = mzt_json_get(args, "destination_ids");
    bool match = mzt_json_i64(mzt_json_get(args, "offset"), -1) == offset &&
                 mzt_json_i64(mzt_json_get(args, "limit"), -1) == 200;
    if (second != NULL) {
        match = match && mzt_json_len(dests) == 2U &&
            strcmp(mzt_json_str(mzt_json_at(dests, 0), ""), first) == 0 &&
            strcmp(mzt_json_str(mzt_json_at(dests, 1), ""), second) == 0;
    } else {
        match = match && dests == NULL &&
            strcmp(mzt_json_str(mzt_json_get(args, "destination_id"), ""), first) == 0;
    }
    uint64_t id = match ? mzt_json_u64(mzt_json_get(msg, "request_id"), 0) : 0;
    mzt_json_free(msg);
    return id;
}

static bool smoke_history_hydration(mzt_renderer *rnd, int width, int height) {
    static const char empty[] = "\"ok\":true,\"offset\":0,\"total_listens\":0,\"rows\":[]";
    static const char rows[] = "\"ok\":true,\"offset\":0,\"has_more\":true,\"total_listens\":43,\"rows\":["
        "{\"id\":501,\"track\":{\"title\":\"Socket Listen A\",\"path\":\"/history/a.flac\"}},"
        "{\"id\":0,\"track\":{\"title\":\"Missing ID\",\"path\":\"/history/missing.flac\"}},"
        "{\"id\":905,\"track\":{\"title\":\"Socket Listen B\",\"path\":\"/history/b.flac\"}}]";
    static const char stats[] = "\"ok\":true,\"total_listens\":123";
    static const char destinations[] = "\"ok\":true,\"destinations\":["
        "{\"id\":\"alpha\",\"name\":\"Alpha\",\"enabled\":true},"
        "{\"id\":\"beta\",\"name\":\"Beta\",\"enabled\":true}]";
    int fds[2] = {-1, -1};
    mzt_ipc *ipc = mzt_ipc_create();
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const char *step = "socket handshake";
    bool ok = false;
    char wire[8192], library[8192];
    umber_frame frame;
    if (ui == NULL || ipc == NULL || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) != 0) goto done;
    if (!mzt_ipc_attach_smoke_socket(ipc, fds[0])) goto done;
    fds[0] = -1;
    int peer = fds[1];
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"tracks\":[]}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}")) goto done;

    step = "scrollable Library baseline";
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_ui_set_demo_mode(ui, true);
    if (!mzt_ipc_fetch_library_tracks(ipc, "album_artist", "", "", "", "album_track", "asc", 0, 80)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    snap_buf fixture = {.dst = library, .cap = sizeof(library), .len = 0U};
    sb_append_raw(&fixture, "\"ok\":true,\"total_count\":80,\"tracks\":[");
    for (int i = 0; i < 80; ++i) {
        sb_append_fmt(&fixture, "%s{\"title\":\"Library fixture %d\",\"path\":\"/library/%d.flac\"}",
                      i > 0 ? "," : "", i, i);
    }
    sb_append_raw(&fixture, "]");
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "library-tracks"), library)) goto done;
    ui->library_scroll_y = 37.0;
    mzt_sel_set_single(ui, 0);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        ui->library_scroll_y != 37.0 || ui->list_sb.last_max_scroll <= 0.0) goto done;
    mzt_sb_rect library_viewport = ui->list_sb.last_vp;
    double library_max = ui->last_list_max_scroll;

    step = "modal opening and unloaded write refusal";
    (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_LOG, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t list_id = smoke_history_query(wire, 0, "", NULL);
    uint64_t stats_id = smoke_command_id(wire, "history-stats");
    uint64_t scrob_id = smoke_command_id(wire, "scrobblers-status");
    if (list_id == 0 || stats_id == 0 || scrob_id == 0 ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Loading listening history") ||
        smoke_frame_has_text(&frame, 0U, "No listening history recorded yet") ||
        ui->library_scroll_y != 37.0 || ui->last_list_max_scroll != library_max ||
        ui->list_sb.last_vp.y != library_viewport.y || ui->list_sb.last_vp.h != library_viewport.h ||
        smoke_click_history(ui, ipc, MZT_HHIT_BTN_SCROBBLE_SEL, -1) ||
        smoke_click_history(ui, ipc, MZT_HHIT_BTN_FORGET, -1) ||
        ui->active_modal != MZT_MODAL_SCROBBLING ||
        smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) goto done;

    step = "tab transitions and out-of-order replies";
    if (!smoke_click_history(ui, ipc, MZT_HHIT_TAB_SCROB, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (smoke_history_query(wire, 0, "", NULL) <= list_id ||
        smoke_command_id(wire, "history-stats") <= stats_id ||
        smoke_command_id(wire, "scrobblers-status") <= scrob_id ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_history(ui, ipc, MZT_HHIT_TAB_LOG, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t new_list = smoke_history_query(wire, 0, "", NULL);
    uint64_t new_stats = smoke_command_id(wire, "history-stats");
    uint64_t new_scrob = smoke_command_id(wire, "scrobblers-status");
    if (new_list <= list_id || new_stats <= stats_id || new_scrob <= scrob_id ||
        !smoke_reply(peer, ipc, list_id, empty) || st->history_read != MZT_READ_LOADING ||
        !smoke_reply(peer, ipc, new_stats, stats) ||
        !smoke_reply(peer, ipc, new_scrob, destinations) ||
        !smoke_reply(peer, ipc, new_list, rows) || st->history_count != 3U ||
        st->history_total_listens != 43 ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Socket Listen A") || ui->library_scroll_y != 37.0) goto done;

    step = "checked destinations reset selection and apply to every page";
    if (!smoke_click_history(ui, ipc, MZT_HHIT_ROW, 0) ||
        !smoke_click_history(ui, ipc, MZT_HHIT_DEST_BTN, -1) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    mzt_popup_rect dest_box = ui->popup_hist_dest_rect;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, dest_box.x + 10.0f, dest_box.y + 44.0f, 1);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t single = smoke_history_query(wire, 0, "alpha", NULL);
    if (single == 0U || st->history_loaded || ush_selection_count(ui->history_modal.selection) != 0U ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), destinations) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, dest_box.x + 10.0f, dest_box.y + 68.0f, 1);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    new_list = smoke_history_query(wire, 0, "alpha", "beta");
    if (new_list <= single ||
        !smoke_reply(peer, ipc, new_list, rows) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "history-stats"), stats) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), destinations) ||
        !smoke_reply(peer, ipc, single, empty) || st->history_count != 3U ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, dest_box.x - 2.0f, dest_box.y, 1);
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t page = smoke_history_query(wire, 3, "alpha", "beta");
    fixture.len = 0U;
    sb_append_raw(&fixture, "\"ok\":true,\"offset\":3,\"total_listens\":43,\"rows\":[");
    for (int i = 0; i < 40; ++i) {
        sb_append_fmt(&fixture, "%s{\"id\":%d,\"track\":{\"title\":\"Paged Listen\"}}",
                      i > 0 ? "," : "", 1207 + i);
    }
    sb_append_raw(&fixture, "]");
    if (!smoke_reply(peer, ipc, page, library) || st->history_count != 43U ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    mzt_history_scroll *modal_scroll = &ui->history_modal.tabs[0];
    if (!mzt_ui_handle_wheel(ui, modal_scroll->viewport.x + 20.0f, modal_scroll->viewport.y + 20.0f,
                            -1.0f, false, true, ipc) ||
        modal_scroll->y <= 0.0 || ui->history_view.tabs[0].y != 0.0 || ui->library_scroll_y != 37.0 ||
        ui->last_list_max_scroll != library_max) goto done;
    modal_scroll->y = 0.0;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;

    step = "only loaded listen IDs reach mutation commands";
    if (!smoke_click_history(ui, ipc, MZT_HHIT_ROW, 0)) goto done;
    send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_SHIFT);
    send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_SHIFT);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    if (!smoke_click_history(ui, ipc, MZT_HHIT_BTN_SCROBBLE_SEL, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t queue_id = smoke_command_id(wire, "history-scrobble-selected");
    mzt_json *req = smoke_find_command(wire, "history-scrobble-selected");
    const mzt_json *args = mzt_json_get(req, "args");
    const mzt_json *ids = mzt_json_get(args, "ids");
    bool ids_ok = mzt_json_len(ids) == 2U && mzt_json_i64(mzt_json_at(ids, 0), 0) == 501 &&
                  mzt_json_i64(mzt_json_at(ids, 1), 0) == 905 &&
                  mzt_json_len(mzt_json_get(args, "destination_ids")) == 2U;
    mzt_json_free(req);
    if (!ids_ok || !smoke_click_history(ui, ipc, MZT_HHIT_BTN_FORGET, -1) ||
        ui->active_modal != MZT_MODAL_SCROBBLING ||
        !smoke_click_history(ui, ipc, MZT_HHIT_ROW, 2) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_history(ui, ipc, MZT_HHIT_BTN_FORGET, -1) ||
        ui->active_modal != MZT_MODAL_CONFIRM_FORGET) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Also remove imported listens matched to this song")) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, ui->forget_imported_rect.x + 10.0f,
                      ui->forget_imported_rect.y + 10.0f, 1);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    req = smoke_find_command(wire, "history-forget-behavior");
    args = mzt_json_get(req, "args");
    ids_ok = mzt_json_bool(mzt_json_get(args, "include_imported"), false) &&
             mzt_json_i64(mzt_json_get(args, "id"), 0) == 905 &&
             strcmp(mzt_json_str(mzt_json_get(args, "path"), ""), "/history/b.flac") == 0;
    mzt_json_free(req);
    if (!ids_ok || ui->selected_row != 0 || ui->active_modal != MZT_MODAL_SCROBBLING) goto done;

    if (!smoke_reply(peer, ipc, queue_id, "\"ok\":true,\"marked\":4,\"destinations\":[\"alpha\",\"beta\"]") ||
        st->backlog_pending || strcmp(st->backlog_notice, "Queued 4 new scrobbles.")) goto done;

    step = "explicit error, retry and empty row safety";
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_click_history(ui, ipc, MZT_HHIT_BTN_REFRESH, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    new_list = smoke_history_query(wire, 0, "alpha", "beta");
    if (!smoke_reply(peer, ipc, new_list, "\"ok\":false,\"error\":\"Fixture read failed\"") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Could not load listening history") ||
        !smoke_click_history(ui, ipc, MZT_HHIT_BTN_REFRESH, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    new_list = smoke_history_query(wire, 0, "alpha", "beta");
    if (!smoke_reply(peer, ipc, new_list, empty) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        smoke_click_history(ui, ipc, MZT_HHIT_BTN_SCROBBLE_SEL, -1) ||
        smoke_click_history(ui, ipc, MZT_HHIT_BTN_FORGET, -1) ||
        ui->active_modal != MZT_MODAL_SCROBBLING || smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) goto done;

    step = "workspace entry retains its own filter and initial reads";
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (ui->history_modal.destination_count != 2 || ui->history_view.destination_count != 0 ||
        smoke_history_query(wire, 0, "", NULL) == 0U ||
        smoke_command_id(wire, "history-stats") == 0U ||
        smoke_command_id(wire, "scrobblers-status") == 0U) goto done;

    for (int modal = 0; modal < 2; ++modal) {
        step = modal ? "modal backfill setup" : "workspace backfill setup";
        if (modal) {
            (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL);
        } else if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
                   !smoke_click_history(ui, ipc, MZT_HHIT_TAB_SCROB, -1)) {
            goto done;
        }
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (mzt_ui_active_history_pane(ui) != (modal ? &ui->history_modal : &ui->history_view) ||
            !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"),
                         "\"ok\":true,\"destinations\":[],\"backfill\":{\"running\":true}") ||
            !st->scrobbler_backfill.running) goto done;

        step = modal ? "modal backfill poll" : "workspace backfill poll";
        ui->live_ext_signin_poll_ms = 1000.0;
        mzt_ui_sync_live_ipc(ui, ipc, 2199.0);
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (smoke_command_id(wire, "scrobblers-status") != 0U) goto done;
        mzt_ui_sync_live_ipc(ui, ipc, 2200.0);
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (smoke_command_id(wire, "scrobblers-status") == 0U ||
            ui->live_ext_signin_poll_ms != 2200.0) goto done;
    }
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);

    step = "vault refresh after extension revision advances";
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (smoke_command_id(wire, "extension-vault-status") == 0U ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"type\":\"delta\",\"domain\":\"extensions\"}")) goto done;
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    ok = ui->live_seen_ext_rev == st->extensions_push_rev && st->extensions_push_rev > 0U &&
        smoke_command_id(wire, "extensions-status") > 0U &&
        smoke_command_id(wire, "extension-vault-status") > 0U;

done:
    if (!ok) fprintf(stderr, "smoke-layout: History and vault socketpair failed (%s)\n", step);
    if (fds[0] >= 0) close(fds[0]);
    if (fds[1] >= 0) close(fds[1]);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    return ok;
}

static uint64_t smoke_detail_request(int peer, mzt_ipc *ipc, const char *path, const char *conn) {
    char wire[4096];
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    for (char *line = wire; *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end == NULL) break;
        mzt_json *msg = mzt_json_parse(line, (size_t)(end - line));
        const mzt_json *args = mzt_json_get(msg, "args");
        bool match = strcmp(mzt_json_str(mzt_json_get(msg, "command"), ""), "library-track-details") == 0 &&
                     strcmp(mzt_json_str(mzt_json_get(args, "path"), ""), path) == 0 &&
                     strcmp(mzt_json_str(mzt_json_get(args, "extension_connection_id"), ""), conn) == 0;
        uint64_t id = mzt_json_u64(mzt_json_get(msg, "request_id"), 0);
        mzt_json_free(msg);
        if (match) return id;
        line = end + 1;
    }
    return 0;
}

static bool smoke_detail_reply(int peer, mzt_ipc *ipc, uint64_t id,
                               const char *title, const char *path, const char *conn) {
    char reply[1024];
    snprintf(reply, sizeof(reply),
             "{\"ok\":true,\"request_id\":%llu,\"track\":{\"title\":\"%s\",\"artist\":\"Active Artist\","
             "\"album\":\"Active Album\",\"path\":\"%s\",\"extension_connection_id\":\"%s\"},"
             "\"rating\":{\"effective_rating\":60},\"flags\":{\"never_radio\":true}}",
             (unsigned long long)id, title, path, conn);
    return id != 0 && smoke_peer_send_and_poll(peer, ipc, reply);
}

static bool smoke_properties_edit_hits(const mzt_ui *ui) {
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        if (ui->dlg.hits[i].kind == MZT_DHIT_STARS || ui->dlg.hits[i].kind == MZT_DHIT_TOGGLE) return true;
    }
    return false;
}

static bool smoke_sidebar_has_art(const umber_frame *frame) {
    for (uint32_t i = 0; i < frame->count; ++i) {
        if (frame->commands[i].kind == UMBER_IMAGE && frame->commands[i].element == ID_RS_ART_BOX) return true;
    }
    return false;
}

static bool smoke_sidebar_empty(const mzt_ui *ui, const umber_frame *frame) {
    for (size_t i = 0; i < sizeof(ui->rs_info_link_valid) / sizeof(ui->rs_info_link_valid[0]); ++i) {
        if (ui->rs_info_link_valid[i] || ui->rs_info_link_boxes[i].width > 0.0f) return false;
    }
    return smoke_frame_has_text(frame, ID_RS_INFO_ROW_BASE, "No track playing") &&
           !smoke_frame_has_text(frame, ID_RS_INFO_ROW_BASE + 1U, "Active Artist") &&
           !smoke_frame_has_text(frame, ID_RS_INFO_ROW_BASE + 2U, "Active Album") &&
           !smoke_frame_has_text(frame, ID_RS_INFO_ROW_BASE + 5U, "muzaiten-ext:") &&
           !smoke_sidebar_has_art(frame);
}

static bool smoke_track_detail_owners(mzt_ui *ui, mzt_renderer *rnd, int width, int height) {
    static const char active_path[] = "muzaiten-ext:fixture/playing";
    static const char selected_path[] = "muzaiten-ext:fixture/selected";
    static const char playing[] = "{\"type\":\"delta\",\"domain\":\"playback\","
        "\"status\":{\"playback\":{\"state\":\"Playing\"},"
        "\"track\":{\"path\":\"muzaiten-ext:fixture/playing\",\"extension_connection_id\":\"play-account\"}}}";
    static const char paused[] = "{\"type\":\"delta\",\"domain\":\"playback\","
        "\"status\":{\"playback\":{\"state\":\"Paused\"}}}";
    static const char stopped[] = "{\"type\":\"delta\",\"domain\":\"playback\","
        "\"status\":{\"playback\":{\"state\":\"Stopped\"}}}";
    static const char idle[] = "{\"type\":\"delta\",\"domain\":\"playback\","
        "\"status\":{\"playback\":{\"state\":\"Idle\"}}}";
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    const char *dir = getenv("XDG_RUNTIME_DIR");
    int path_len = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/mzt-s23-%ld.sock",
                            dir != NULL && dir[0] ? dir : "/tmp", (long)getpid());
    if (path_len <= 0 || (size_t)path_len >= sizeof(addr.sun_path)) return false;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    int peer = -1;
    bool bound = listener >= 0 && bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0;
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const char *step = "loopback";
    bool ok = false;
    umber_frame frame;
    if (!bound || listen(listener, 1) != 0 || !mzt_ipc_connect(ipc, addr.sun_path)) goto done;
    peer = accept(listener, NULL, NULL);
    if (peer < 0 || fcntl(peer, F_SETFL, O_NONBLOCK) < 0) goto done;
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"offset\":0,\"total\":1,\"tracks\":["
            "{\"title\":\"Selected Recording\",\"path\":\"muzaiten-ext:fixture/selected\","
            "\"extension_connection_id\":\"selection-account\"}]}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, playing)) goto done;
    mzt_ui_apply_preset(ui, MZT_PRESET_QUEUE_FOCUS, true);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    mzt_ipc_ensure_active_details(ipc);
    uint64_t active = smoke_detail_request(peer, ipc, active_path, "play-account");
    step = "opening the selected queue track";
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    mzt_sel_set_single(ui, 0);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
    uint64_t closed = smoke_detail_request(peer, ipc, selected_path, "selection-account");
    if (active == 0 || closed == 0 || ui->dlg.active != MZT_DLG_TRACK_PROPERTIES) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
    uint64_t pending = smoke_detail_request(peer, ipc, selected_path, "selection-account");
    step = "stale reply and active reply during Properties loading";
    if (pending == 0 || !smoke_detail_reply(peer, ipc, closed, "Closed Dialog", selected_path, "selection-account") ||
        !smoke_detail_reply(peer, ipc, active, "Playback Recording", active_path, "play-account") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        st->properties_details.loaded || smoke_properties_edit_hits(ui) ||
        !smoke_frame_has_text(&frame, 0, "Loading track details") ||
        !smoke_frame_has_text(&frame, ID_RS_INFO_ROW_BASE, "Playback Recording")) goto done;

    step = "mismatched account and matching Properties reply";
    if (!smoke_detail_reply(peer, ipc, pending, "Wrong Account", selected_path, "other-account") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        st->properties_details.loaded || smoke_properties_edit_hits(ui)) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
    pending = smoke_detail_request(peer, ipc, selected_path, "selection-account");
    if (!smoke_detail_reply(peer, ipc, pending, "Selected Recording", selected_path, "selection-account") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !st->properties_details.loaded || !st->properties_details.never_radio ||
        st->properties_details.effective_rating != 60 ||
        !smoke_frame_has_text(&frame, ID_RS_INFO_ROW_BASE, "Playback Recording")) goto done;
    ui->dlg.scroll_y = ui->dlg.max_scroll;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_properties_edit_hits(ui)) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);

    step = "paused playback and sidebar Copy";
    gishur_box info;
    if (!smoke_peer_send_and_poll(peer, ipc, paused) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_RS_INFO_ROW_BASE, "Playback Recording") ||
        !smoke_sidebar_has_art(&frame) || ui->rs_info_link_valid[1] ||
        !mzt_find_box(&ui->last_gframe, ID_RS_INFO_PANE, &info)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_RIGHT, info.x + 10.0f, info.y + 10.0f, 1);
    if (!ui->ctx_menu.open || strcmp(ui->ctx_menu.items[0].label, "Copy") != 0) goto done;

    step = "stop clears the sidebar and disables the open Copy action";
    if (!smoke_peer_send_and_poll(peer, ipc, stopped)) goto done;
    ui->status_notice[0] = '\0';
    if (!mzt_ui_invoke_ctx_action(ui, 0, ipc, NULL) || ui->status_notice[0] != '\0' ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        st->active_details.loaded || !smoke_sidebar_empty(ui, &frame)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_RIGHT, info.x + 10.0f, info.y + 10.0f, 1);
    if (!ui->ctx_menu.open || strcmp(ui->ctx_menu.items[0].label, "Configure track information...") != 0) goto done;
    mzt_ctx_menu_close(ui);

    step = "idle invalidates an outstanding active request";
    if (!smoke_peer_send_and_poll(peer, ipc, playing)) goto done;
    mzt_ipc_ensure_active_details(ipc);
    active = smoke_detail_request(peer, ipc, active_path, "play-account");
    if (!smoke_peer_send_and_poll(peer, ipc, idle) ||
        !smoke_detail_reply(peer, ipc, active, "Late Playback", active_path, "play-account") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        st->active_details.loaded || !smoke_sidebar_empty(ui, &frame)) goto done;

    step = "active account change invalidates the old request for the same track";
    if (!smoke_peer_send_and_poll(peer, ipc, playing)) goto done;
    mzt_ipc_ensure_active_details(ipc);
    active = smoke_detail_request(peer, ipc, active_path, "play-account");
    if (!smoke_peer_send_and_poll(peer, ipc,
            "{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{\"track\":{"
            "\"path\":\"muzaiten-ext:fixture/playing\",\"extension_connection_id\":\"new-account\"}}}")) goto done;
    mzt_ipc_ensure_active_details(ipc);
    uint64_t next_active = smoke_detail_request(peer, ipc, active_path, "new-account");
    if (!smoke_detail_reply(peer, ipc, active, "Old Account", active_path, "play-account") ||
        st->active_details.loaded ||
        !smoke_detail_reply(peer, ipc, next_active, "Playback Recording", active_path, "new-account") ||
        !st->active_details.loaded) goto done;

    step = "disconnect clears an active sidebar";
    close(peer);
    peer = -1;
    (void)mzt_ipc_poll(ipc, 10);
    ok = mzt_ui_build_frame(ui, width, height, st, rnd, &frame) &&
         st->conn == MZT_CONN_DISCONNECTED && !st->active_details.loaded && smoke_sidebar_empty(ui, &frame);

done:
    if (!ok) fprintf(stderr, "smoke-layout: track detail ownership failed at %s\n", step);
    mzt_close_all_popups(ui);
    if (peer >= 0) close(peer);
    if (listener >= 0) close(listener);
    if (bound) (void)unlink(addr.sun_path);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_rs_click(mzt_ui *ui, mzt_ipc *ipc, int slot, SDL_Keymod mod,
                           uint8_t button, bool release) {
    gishur_box box = {0};
    if (!mzt_ui_find_node_box(ui, ID_RS_QUEUE_ROW_BASE + (uint64_t)slot, &box)) return false;
    SDL_Event ev = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = button, .clicks = 1U,
                              .x = box.x + 36.0f, .y = box.y + box.height / 2.0f}};
    SDL_SetModState(mod);
    bool handled = mzt_ui_handle_event(ui, &ev, ipc, NULL);
    SDL_SetModState(SDL_KMOD_NONE);
    if (release) {
        ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
        (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
    }
    return handled;
}

static bool smoke_rs_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event ev = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = key, .mod = mod}};
    return mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static bool smoke_rs_window(int fd, mzt_ipc *ipc, int offset, int limit, int revision) {
    char body[100000];
    snap_buf buf = {body, sizeof(body), 0U};
    sb_append_fmt(&buf, "{\"ok\":true,\"revision\":%d,\"index\":2,\"offset\":%d,\"total\":620,\"tracks\":[",
                  revision, offset);
    for (int i = offset; i < offset + limit && i < 620; ++i) {
        /* Rows zero and two are separate occurrences of the same recording. */
        sb_append_fmt(&buf, "%s{\"index\":%d,\"occurrence_id\":\"rs-occ-%03d\","
                      "\"path\":\"/fixture/queue-%03d.flac\",\"title\":\"Track %03d\"",
                      i == offset ? "" : ",", i, i, i == 2 ? 0 : i, i == 2 ? 0 : i);
        if (i == 0 || i == 2) {
            sb_append_raw(&buf, ",\"extension_id\":\"fixture\",\"artist\":\"Artist\",\"album\":\"Album\"");
        }
        if (i == 0) {
            const char *owner = "\"extension_id\":\"fixture\",\"connection_id\":\"conn\","
                                "\"connection_generation\":3,\"process_generation\":7";
            sb_append_fmt(&buf, ",\"entity_links\":{"
                          "\"artist\":{%s,\"type\":\"catalogue-detail\",\"destination\":\"home\","
                          "\"service\":\"test-service\",\"item\":\"performer\",\"key\":\"performer-42\",\"kind\":\"artist\"},"
                          "\"album\":{%s,\"type\":\"catalogue-detail\",\"destination\":\"home\","
                          "\"service\":\"test-service\",\"item\":\"edition\",\"key\":\"edition-13\",\"kind\":\"release\"}},"
                          "\"extension_radio\":{%s}", owner, owner, owner);
        } else if (i == 2) {
            sb_append_raw(&buf, ",\"local_library\":true,\"extension_album_key\":\"legacy-key\"");
        }
        sb_append_raw(&buf, "}");
    }
    sb_append_raw(&buf, "]}");
    return smoke_peer_send_and_poll(fd, ipc, body);
}

static bool smoke_rs_ctx(mzt_ui *ui, mzt_ipc *ipc, const char *label) {
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (strcmp(ui->ctx_menu.items[i].label, label) == 0) {
            return mzt_ui_invoke_ctx_action(ui, i, ipc, NULL);
        }
    }
    return false;
}

static bool smoke_sidebar_queue(mzt_renderer *rnd, int width, int height) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    const char *dir = getenv("XDG_RUNTIME_DIR");
    int len = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/mzt-rsq-%ld.sock",
                       dir != NULL && dir[0] != '\0' ? dir : "/tmp", (long)getpid());
    if (len < 0 || (size_t)len >= sizeof(addr.sun_path)) return false;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    int fd = -1;
    bool bound = false;
    bool ok = false;
    const char *stage = "socket";
    mzt_ipc *ipc = mzt_ipc_create();
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    if (listener < 0 || ipc == NULL || ui == NULL ||
        bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0) goto done;
    bound = true;
    if (listen(listener, 1) != 0 || !mzt_ipc_connect(ipc, addr.sun_path)) goto done;
    fd = accept(listener, NULL, NULL);
    if (fd < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) != 0) goto done;

    char wire[32768];
    stage = "initial queue window";
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (!smoke_peer_send_and_poll(fd, ipc, "{\"ok\":true,\"protocol_version\":2,\"incarnation\":1}") ||
        !smoke_peer_send_and_poll(fd, ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(fd, ipc, "{\"ok\":true,\"state\":\"Playing\"}") ||
        !smoke_rs_window(fd, ipc, 0, 512, 1) ||
        !smoke_peer_send_and_poll(fd, ipc, "{\"ok\":true}")) goto done;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st->queue_count != 512U || st->queue_slice_revision != 1U) goto done;

    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_submode(ui, "panels");
    mzt_close_all_popups(ui);
    mzt_sel_set_range(ui, 4, 6);
    umber_frame frame = {0};
    const char *labels[] = {"Go to artist", "Go to album", "Start Extension Radio"};
    const char *commands[] = {"extension-catalogue-detail", "extension-catalogue-detail", "extension-radio-start"};
    const char *targets[] = {"\"key\":\"performer-42\"", "\"key\":\"edition-13\"", "\"extension_id\":\"fixture\""};
    stage = "authorized sidebar queue navigation";
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); ++i) {
        if (!smoke_rs_click(ui, ipc, 0, SDL_KMOD_NONE, SDL_BUTTON_RIGHT, false) ||
            !ui->ctx_menu.rs_queue || !smoke_rs_ctx(ui, ipc, labels[i])) goto done;
        (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
        if (!strstr(wire, commands[i]) || !strstr(wire, "\"occurrence_id\":\"rs-occ-000\"") ||
            !strstr(wire, "\"connection_id\":\"conn\"") || !strstr(wire, "\"connection_generation\":3") ||
            !strstr(wire, "\"process_generation\":7") || !strstr(wire, targets[i]) ||
            !smoke_peer_send_and_poll(fd, ipc, "{\"ok\":false,\"code\":\"stale_navigation\"}")) goto done;
    }

    stage = "extension duplicate without authorized navigation";
    if (!smoke_rs_click(ui, ipc, 2, SDL_KMOD_NONE, SDL_BUTTON_RIGHT, false) || !ui->ctx_menu.rs_queue) goto done;
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        for (size_t j = 0; j < sizeof(labels) / sizeof(labels[0]); ++j) {
            if (strcmp(ui->ctx_menu.items[i].label, labels[j]) == 0) goto done;
        }
    }
    mzt_ctx_menu_close(ui);

    stage = "single, range, toggle and context selection";
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_rs_click(ui, ipc, 0, SDL_KMOD_NONE, SDL_BUTTON_LEFT, true) ||
        !mzt_rs_queue_focused(ui) || ush_selection_count(ui->rs_queue_sel) != 1U ||
        !ush_selection_contains(ui->rs_queue_sel, 0U) ||
        !smoke_rs_click(ui, ipc, 3, SDL_KMOD_SHIFT, SDL_BUTTON_LEFT, true) ||
        ush_selection_count(ui->rs_queue_sel) != 4U ||
        !smoke_rs_click(ui, ipc, 1, SDL_KMOD_CTRL, SDL_BUTTON_LEFT, true) ||
        ush_selection_count(ui->rs_queue_sel) != 3U || ush_selection_contains(ui->rs_queue_sel, 1U) ||
        !smoke_rs_click(ui, ipc, 3, SDL_KMOD_NONE, SDL_BUTTON_RIGHT, false) ||
        !ui->ctx_menu.rs_queue || ush_selection_count(ui->rs_queue_sel) != 3U) goto done;

    const char *properties_path = "/fixture/queue-003.flac";
    const char *properties_reply =
        "{\"ok\":true,\"track\":{\"path\":\"/fixture/queue-003.flac\",\"title\":\"Track 003\"}}";
    stage = "context menu Properties ownership";
    if (!smoke_rs_ctx(ui, ipc, "Properties...") || ui->dlg.active != MZT_DLG_TRACK_PROPERTIES ||
        !smoke_peer_send_and_poll(fd, ipc, properties_reply) ||
        !st->properties_details.loaded || strcmp(st->properties_details.path, properties_path) != 0) goto done;
    mzt_dialogs_close(ui, NULL);

    stage = "group drag press";
    if (!smoke_rs_click(ui, ipc, 0, SDL_KMOD_NONE, SDL_BUTTON_LEFT, false)) goto done;
    const gishur_box vp = ui->rs_queue_vp;
    SDL_Event motion = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .state = SDL_BUTTON_LMASK,
                                  .x = vp.x + 36.0f, .y = vp.y + vp.height - 2.0f}};
    (void)mzt_ui_handle_event(ui, &motion, ipc, NULL);
    stage = "held group drag and edge autoscroll";
    if (!ui->rs_queue_drag_active || !mzt_ui_tick(ui, ui->rs_queue_drag_ms + 40.0) ||
        ui->rs_queue_scroll_y <= 0.0 || ui->rs_queue_drop_row <= 3 ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    bool indicator = false;
    for (uint32_t i = 0U; i < frame.count; ++i) {
        const umber_command *cmd = &frame.commands[i];
        if (cmd->element == ID_RS_QUEUE_LIST && cmd->kind == UMBER_FILL &&
            cmd->clip > 0U && cmd->colour == ui->theme->accent) indicator = true;
    }
    SDL_Event up = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_UP, .button = SDL_BUTTON_LEFT,
                              .x = motion.motion.x, .y = motion.motion.y}};
    (void)mzt_ui_handle_event(ui, &up, ipc, NULL);
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    stage = "group move dispatch";
    if (!indicator || ui->rs_queue_drag_active || strstr(wire, "\"command\":\"queue-move\"") == NULL ||
        strstr(wire, "\"occurrences\":[\"rs-occ-000\",\"rs-occ-002\",\"rs-occ-003\"]") == NULL) {
        fprintf(stderr, "smoke-layout: indicator=%d drag=%d queue-move wire=%s\n",
                indicator, ui->rs_queue_drag_active, wire);
        goto done;
    }
    stage = "group move refresh";
    if (!smoke_peer_send_and_poll(fd, ipc, "{\"ok\":true}")) goto done;
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (!smoke_rs_window(fd, ipc, 0, 512, 2)) goto done;

    stage = "non-member right-click and mid-drag mutation";
    ui->rs_queue_scroll_y = 0.0;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_rs_click(ui, ipc, 0, SDL_KMOD_NONE, SDL_BUTTON_LEFT, true) ||
        !smoke_rs_click(ui, ipc, 2, SDL_KMOD_SHIFT, SDL_BUTTON_LEFT, true) ||
        !smoke_rs_click(ui, ipc, 4, SDL_KMOD_NONE, SDL_BUTTON_RIGHT, false) ||
        ush_selection_count(ui->rs_queue_sel) != 1U || !ush_selection_contains(ui->rs_queue_sel, 4U)) goto done;
    mzt_ctx_menu_close(ui);
    if (!smoke_rs_click(ui, ipc, 4, SDL_KMOD_NONE, SDL_BUTTON_LEFT, false)) goto done;
    (void)mzt_ui_handle_event(ui, &motion, ipc, NULL);
    if (!ui->rs_queue_drag_active ||
        !smoke_peer_send_and_poll(fd, ipc, "{\"type\":\"delta\",\"domain\":\"queue\",\"queue_revision\":3,\"queue_size\":620}")) goto done;
    (void)mzt_ui_handle_event(ui, &up, ipc, NULL);
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (ui->rs_queue_drag_active || ush_selection_count(ui->rs_queue_sel) != 0U ||
        strstr(wire, "\"command\":\"queue-move\"") != NULL) goto done;
    stage = "stale queue reply during mutation";
    if (!smoke_rs_window(fd, ipc, 0, 512, 2) || st->queue_revision != 3U ||
        st->queue_slice_revision != 2U) goto done;
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (!smoke_rs_window(fd, ipc, 0, 512, 3) || st->queue_slice_revision != 3U) goto done;

    stage = "Alt+Enter Properties ownership";
    if (!smoke_rs_key(ui, ipc, SDLK_HOME, SDL_KMOD_NONE) ||
        !smoke_rs_key(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT) || ui->dlg.active != MZT_DLG_TRACK_PROPERTIES ||
        st->properties_details.loaded || !smoke_peer_send_and_poll(fd, ipc,
            "{\"ok\":true,\"track\":{\"path\":\"/fixture/queue-000.flac\",\"title\":\"Track 000\"}}") ||
        !st->properties_details.loaded || strcmp(st->properties_details.path, "/fixture/queue-000.flac") != 0) goto done;
    mzt_dialogs_close(ui, NULL);
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));

    stage = "keyboard navigation and Backspace";
    if (!smoke_rs_key(ui, ipc, SDLK_HOME, SDL_KMOD_NONE) ||
        !smoke_rs_key(ui, ipc, SDLK_PAGEDOWN, SDL_KMOD_NONE) ||
        !smoke_rs_key(ui, ipc, SDLK_UP, SDL_KMOD_NONE) ||
        !smoke_rs_key(ui, ipc, SDLK_PAGEUP, SDL_KMOD_NONE) ||
        !smoke_rs_key(ui, ipc, SDLK_DOWN, SDL_KMOD_SHIFT) ||
        ush_selection_count(ui->rs_queue_sel) != 2U ||
        !smoke_rs_key(ui, ipc, SDLK_BACKSPACE, SDL_KMOD_NONE)) goto done;
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"command\":\"queue-remove\"") == NULL ||
        strstr(wire, "\"occurrences\":[\"rs-occ-000\",\"rs-occ-001\"]") == NULL ||
        !smoke_peer_send_and_poll(fd, ipc, "{\"ok\":true}")) goto done;
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (!smoke_rs_window(fd, ipc, 0, 512, 4)) goto done;

    stage = "End, ensure-visible and deferred Enter";
    size_t focus;
    if (!smoke_rs_key(ui, ipc, SDLK_END, SDL_KMOD_NONE) || ui->rs_queue_scroll_y <= 512.0 * mzt_rs_queue_row_height(ui) ||
        !ush_selection_focus(ui->rs_queue_sel, &focus) || focus != 619U ||
        !smoke_rs_key(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE)) goto done;
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"offset\":364,\"limit\":256") == NULL ||
        strstr(wire, "\"command\":\"queue-jump\"") != NULL ||
        !smoke_rs_window(fd, ipc, 364, 256, 4)) goto done;
    mzt_rs_queue_step_action(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"command\":\"queue-jump\"") == NULL || strstr(wire, "\"occurrence\":\"rs-occ-619\"") == NULL ||
        !smoke_peer_send_and_poll(fd, ipc, "{\"ok\":true}") ||
        !mzt_ipc_fetch_queue(ipc, 0, 512, false)) goto done;
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (!smoke_rs_window(fd, ipc, 0, 512, 4)) goto done;

    stage = "select all and Delete across the 512-row window";
    if (!smoke_rs_key(ui, ipc, SDLK_A, SDL_KMOD_CTRL) ||
        ush_selection_count(ui->rs_queue_sel) != 620U ||
        !smoke_rs_key(ui, ipc, SDLK_DELETE, SDL_KMOD_NONE)) goto done;
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"offset\":364,\"limit\":256") == NULL ||
        strstr(wire, "\"command\":\"queue-remove\"") != NULL ||
        !smoke_rs_window(fd, ipc, 364, 256, 4)) goto done;
    mzt_rs_queue_step_action(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"command\":\"queue-remove\"") == NULL ||
        strstr(wire, "\"rs-occ-000\",\"rs-occ-001\"") == NULL ||
        strstr(wire, "\"rs-occ-511\",\"rs-occ-512\"") == NULL ||
        strstr(wire, "\"rs-occ-618\",\"rs-occ-619\"]") == NULL ||
        ui->selected_row_count != 3 || ui->focused_row != 6 || !mzt_sel_contains(ui, 4) ||
        !mzt_sel_contains(ui, 5) || !mzt_sel_contains(ui, 6)) goto done;
    stage = "refill the first Queue window";
    if (!smoke_peer_send_and_poll(fd, ipc, "{\"ok\":true}")) goto done;
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (!smoke_rs_window(fd, ipc, 0, 512, 5)) goto done;
    ui->rs_queue_scroll_y = 0;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    stage = "Queue edits belong to the focused pane";
    const mzt_lib_panel_id panels[] = {MZT_LP_TRACKS, MZT_LP_ARTISTS, MZT_LP_ALBUMS};
    mzt_key_seq custom;
    if (!mzt_kb_parse_seq("Ctrl+J", &custom)) goto done;
    for (int remap = 0; remap < 2; ++remap) {
        if (remap) mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_LIBRARY, "move_item_down", &custom, 1);
        for (int i = 0; i < 3; ++i) {
            ui->lib_focus_panel = panels[i];
            send_key_ev(ui, ipc, remap ? SDLK_J : SDLK_N, remap ? SDL_KMOD_CTRL : SDL_KMOD_SHIFT);
            if (ui->focused_row != 6) goto done;
            send_key_ev(ui, ipc, SDLK_P, SDL_KMOD_SHIFT);
            if (ui->selected_row_count != 3 || ui->focused_row != 6) goto done;
        }
    }
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "queue-move")) goto done;
    stage = "retired sidebar delete";
    ui->lib_focus_panel = MZT_LP_QUEUE;
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_QUEUE, "remove_selected");
    if (!smoke_rs_click(ui, ipc, 2, SDL_KMOD_NONE, SDL_BUTTON_LEFT, true)) goto done;
    send_key_ev(ui, ipc, SDLK_DELETE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_BACKSPACE, SDL_KMOD_NONE);
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "queue-remove") || !ush_selection_contains(ui->rs_queue_sel, 2U)) goto done;
    stage = "sidebar moves";
    for (int i = 0; i < 2; ++i) {
        if (!smoke_rs_click(ui, ipc, 2, SDL_KMOD_NONE, SDL_BUTTON_LEFT, true)) goto done;
        send_key_ev(ui, ipc, i ? SDLK_P : SDLK_J, i ? SDL_KMOD_SHIFT : SDL_KMOD_CTRL);
        (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
        if (!strstr(wire, "queue-move") || !strstr(wire, "\"occurrences\":[\"rs-occ-002\"]") ||
            !strstr(wire, i ? "\"destination\":1" : "\"destination\":4")) goto done;
    }
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    stage = "retired Queue undo, redo and slash aliases";
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_QUEUE, "undo_edit");
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_QUEUE, "redo_edit");
    send_key_ev(ui, ipc, SDLK_Z, SDL_KMOD_CTRL);
    send_key_ev(ui, ipc, SDLK_Z, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
    send_key_ev(ui, ipc, SDLK_SLASH, SDL_KMOD_CTRL);
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "queue-undo") || strstr(wire, "queue-redo") || ui->psb_open) goto done;
    stage = "full Queue edits and incomplete Cut";
    mzt_sel_set_range(ui, 511, 512);
    const char *seed[] = {"/keep.wav"};
    mzt_clipboard_set_paths(ui, seed, 1);
    send_key_ev(ui, ipc, SDLK_W, SDL_KMOD_CTRL);
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "queue-remove") || ui->track_clipboard_count != 1 || strcmp(ui->track_clipboard[0], seed[0])) goto done;
    for (int i = 0; i < 2; ++i) {
        mzt_sel_set_single(ui, 2);
        send_key_ev(ui, ipc, i ? SDLK_P : SDLK_N, SDL_KMOD_SHIFT);
        (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
        if (!strstr(wire, "queue-move") || !strstr(wire, "\"occurrences\":[\"rs-occ-002\"]") ||
            !strstr(wire, i ? "\"destination\":1" : "\"destination\":4")) goto done;
    }
    stage = "full Queue group move and anchored paste";
    mzt_sel_set_single(ui, 2);
    mzt_sel_toggle(ui, 0);
    send_key_ev(ui, ipc, SDLK_N, SDL_KMOD_SHIFT);
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"occurrences\":[\"rs-occ-000\",\"rs-occ-002\"]") ||
        !strstr(wire, "\"after_occurrence\":\"rs-occ-003\"") ||
        !strstr(wire, "\"expected_queue_revision\":5")) goto done;
    send_key_ev(ui, ipc, SDLK_Y, SDL_KMOD_NONE);
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (!strstr(wire, "queue-insert") || !strstr(wire, "\"after_occurrence\":\"rs-occ-000\"") ||
        !strstr(wire, "\"expected_queue_revision\":5")) goto done;
    mzt_sel_set_range(ui, 511, 512);
    send_key_ev(ui, ipc, SDLK_P, SDL_KMOD_SHIFT);
    send_key_ev(ui, ipc, SDLK_Y, SDL_KMOD_NONE);
    (void)smoke_peer_drain(fd, ipc, wire, sizeof(wire));
    if (strstr(wire, "queue-move") || strstr(wire, "queue-insert")) goto done;
    ok = true;

done:
    if (!ok) fprintf(stderr, "smoke-layout: right sidebar queue failed at %s\n", stage);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    if (fd >= 0) close(fd);
    if (listener >= 0) close(listener);
    if (bound) (void)unlink(addr.sun_path);
    return ok;
}

static bool smoke_track_source(bool service, bool playing) {
    static const char local_a[] =
        "\"path\":\"/fixture/a.flac\",\"album\":\"Same title\",\"source_file\":\"file-a\","
        "\"source_version\":\"5\",\"source_album\":\"edition\",\"source_track\":\"slot-a\"";
    static const char local_b[] =
        "\"path\":\"/fixture/b.flac\",\"album\":\"Same title\",\"source_file\":\"file-b\","
        "\"source_version\":\"5\",\"source_album\":\"edition\",\"source_track\":\"slot-b\"";
    static const char link[] =
        "\"extension_id\":\"fixture\",\"extension_connection_id\":\"one\","
        "\"path\":\"muzaiten-ext:fixture/shared\",\"entity_links\":{\"album\":{"
        "\"extension_id\":\"fixture\",\"connection_id\":\"one\",\"connection_generation\":3,"
        "\"process_generation\":7,\"type\":\"catalogue-detail\",\"destination\":\"home\","
        "\"service\":\"test\",\"item\":\"edition\",\"key\":\"%s\",\"kind\":\"release\"}}";
    char service_a[512], service_b[512];
    snprintf(service_a, sizeof(service_a), link, "release-a");
    snprintf(service_b, sizeof(service_b), link, "release-b");
    const char *a = service ? service_a : local_a;
    const char *b = service ? service_b : local_b;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) != 0) return false;
    mzt_ui *ui = mzt_ui_create(NULL);
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "setup";
    char wire[16384], reply[4096];
    if (!ui || !ipc || !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_keybinds_init_defaults(&ui->kb);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    (void)smoke_peer_drain(pair[1], ipc, NULL, 0);
    snprintf(reply, sizeof(reply), "{\"ok\":true,\"revision\":1,\"index\":1,\"total\":3,\"tracks\":["
        "{\"index\":0,\"occurrence_id\":\"pick\",%s},"
        "{\"index\":1,\"occurrence_id\":\"play\",%s},"
        "{\"index\":2,\"occurrence_id\":\"absent\",\"extension_id\":\"fixture\","
        "\"path\":\"muzaiten-ext:fixture/shared\"}]}", b, a);
    if (!smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true,\"protocol_version\":2}") ||
        !smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true}") ||
        !smoke_peer_send_and_poll(pair[1], ipc, reply) ||
        !smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true}") || st->queue_count != 3) goto done;
    ui->last_table_total_rows = 4;
    mzt_sel_set_single(ui, 0);
    step = "no current playback";
    send_key_ev(ui, ipc, SDLK_O, SDL_KMOD_NONE);
    if (strcmp(ui->status_notice, "No playing track") || ui->selected_row != 0 ||
        ui->locate_serial || st->ext_track_link_pending) goto done;
    snprintf(reply, sizeof(reply), "{\"type\":\"delta\",\"domain\":\"playback\","
        "\"status\":{\"playback\":{\"state\":\"Playing\"},\"track\":{\"occurrence_id\":\"play\",%s}}}", a);
    if (!smoke_peer_send_and_poll(pair[1], ipc, reply) || !mzt_ipc_has_active_track(st)) goto done;
    step = "editor and composition priority";
    send_key_ev(ui, ipc, SDLK_SLASH, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_O, SDL_KMOD_NONE);
    send_text_ev(ui, ipc, "o");
    const SDL_Event edit = {.edit = {.type = SDL_EVENT_TEXT_EDITING, .text = "字", .length = 1}};
    (void)mzt_ui_handle_event(ui, &edit, ipc, NULL);
    send_key_ev(ui, ipc, SDLK_O, SDL_KMOD_CTRL);
    if (!ui->psb_open || !ui->psb_input.preedit_len || strcmp(p6_text_input_text(&ui->psb_input), "o") ||
        ui->locate_serial || st->ext_track_link_pending) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->psb_open) goto done;
    mzt_sel_set_single(ui, 0);
    step = "custom Queue O";
    mzt_key_seq key = {.count = 1, .key = {SDLK_O}};
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_QUEUE, "jump_playing", &key, 1);
    send_key_ev(ui, ipc, SDLK_O, SDL_KMOD_NONE);
    if (ui->selected_row != 1) goto done;
    step = "unbound shortcuts";
    mzt_sel_set_single(ui, 0);
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_QUEUE, "jump_playing", NULL, 0);
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "locate_selected", NULL, 0);
    send_key_ev(ui, ipc, SDLK_O, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_O, SDL_KMOD_CTRL);
    if (ui->selected_row != 0 || ui->locate_serial || st->ext_track_link_pending) goto done;
    mzt_keybinds_init_defaults(&ui->kb);
    step = "empty, unavailable and unloaded highlights";
    for (int i = 1; i <= 3; ++i) {
        if (i == 1) mzt_sel_clear(ui);
        else mzt_sel_set_single(ui, i);
        ui->status_notice[0] = '\0';
        send_key_ev(ui, ipc, SDLK_O, SDL_KMOD_CTRL);
        if (ui->view != MZT_VIEW_QUEUE || ui->selected_row != (i == 1 ? -1 : i) ||
            st->ext_track_link_pending || ui->locate_serial || !ui->status_notice[0]) goto done;
    }
    mzt_sel_set_single(ui, 0);
    if (service) {
        step = "wrong account reply";
        send_key_ev(ui, ipc, SDLK_L, SDL_KMOD_NONE);
        (void)smoke_peer_drain(pair[1], ipc, wire, sizeof(wire));
        if (!strstr(wire, "\"occurrence_id\":\"pick\"") || !strstr(wire, "\"key\":\"release-b\"") ||
            !smoke_peer_send_and_poll(pair[1], ipc,
            "{\"ok\":true,\"route_id\":\"stale\",\"extension_id\":\"fixture\",\"destination\":\"home\","
            "\"session\":{\"extension_id\":\"fixture\",\"connection_id\":\"two\","
            "\"connection_generation\":3,\"process_generation\":7},\"serial\":1,"
            "\"item\":{\"kind\":\"release\",\"source\":{\"service\":\"test\",\"item\":\"edition\","
            "\"key\":\"release-b\"}}}") || st->ext_in_detail || st->ext_track_link_seq) goto done;
        (void)smoke_peer_drain_and_ack(pair[1], ipc, NULL, 0);
    }
    if (!playing) {
        step = "earlier playback lookup";
        send_key_ev(ui, ipc, SDLK_O, SDL_KMOD_NONE);
        (void)smoke_peer_drain(pair[1], ipc, wire, sizeof(wire));
        if (!strstr(wire, service ? "\"key\":\"release-a\"" : "\"source_file\":\"file-a\"")) goto done;
    }
    step = "source request";
    send_key_ev(ui, ipc, SDLK_O, playing ? SDL_KMOD_NONE : SDL_KMOD_LCTRL);
    (void)smoke_peer_drain(pair[1], ipc, wire, sizeof(wire));
    if (ui->selected_row != 0 || ui->view != MZT_VIEW_QUEUE) goto done;
    if (service) {
        const char *release = playing ? "release-a" : "release-b";
        if (!strstr(wire, "\"command\":\"extension-catalogue-detail\"") ||
            !strstr(wire, playing ? "\"occurrence_id\":\"play\"" : "\"occurrence_id\":\"pick\"") ||
            !strstr(wire, "\"connection_id\":\"one\"") || !strstr(wire, release)) goto done;
        if (!playing) {
            step = "superseded extension reply";
            if (!smoke_peer_send_and_poll(pair[1], ipc,
                "{\"ok\":true,\"route_id\":\"old\",\"extension_id\":\"fixture\",\"destination\":\"home\","
                "\"session\":{\"extension_id\":\"fixture\",\"connection_id\":\"one\","
                "\"connection_generation\":3,\"process_generation\":7},\"serial\":1,"
                "\"item\":{\"kind\":\"release\",\"source\":{\"service\":\"test\",\"item\":\"edition\","
                "\"key\":\"release-a\"}}}") || st->ext_in_detail || st->ext_track_link_seq ||
                !st->ext_track_link_pending) goto done;
            (void)smoke_peer_drain(pair[1], ipc, wire, sizeof(wire));
            if (!strstr(wire, "\"command\":\"extension-catalogue-close\"") ||
                !strstr(wire, "\"route_id\":\"old\"")) goto done;
        }
        step = "verified extension release";
        snprintf(reply, sizeof(reply),
            "{\"ok\":true,\"route_id\":\"verified\",\"extension_id\":\"fixture\",\"destination\":\"home\","
            "\"session\":{\"extension_id\":\"fixture\",\"connection_id\":\"one\","
            "\"connection_generation\":3,\"process_generation\":7},\"serial\":1,\"items\":[],"
            "\"item\":{\"kind\":\"release\",\"title\":\"Same title\",\"source\":{\"service\":\"test\","
            "\"item\":\"edition\",\"key\":\"%s\"}}}", release);
        if (!smoke_peer_send_and_poll(pair[1], ipc, reply) || !st->ext_in_detail || !st->ext_has_detail_root) goto done;
        mzt_ui_sync_live_ipc(ui, ipc, 1.0);
        if (ui->view != MZT_VIEW_EXTENSIONS || ui->ext_nav_count != 1 ||
            strcmp(ui->ext_nav_stack[0].key, release)) goto done;
    } else {
        if (!strstr(wire, playing ? "\"source_file\":\"file-a\"" : "\"source_file\":\"file-b\"") ||
            !strstr(wire, "\"command\":\"library-tracks\"")) goto done;
        if (!playing) {
            step = "superseded library reply";
            snprintf(reply, sizeof(reply), "{\"ok\":true,\"total_count\":1,\"tracks\":[{%s}]}", a);
            if (!smoke_peer_send_and_poll(pair[1], ipc, reply) ||
                !st->workflows[MZT_WORKFLOW_TRACK_SOURCE].pending || ui->view != MZT_VIEW_QUEUE) goto done;
        }
        snprintf(reply, sizeof(reply), "{\"ok\":true,\"total_count\":1,\"tracks\":[{%s}]}", playing ? a : b);
        if (!smoke_peer_send_and_poll(pair[1], ipc, reply)) goto done;
        mzt_ui_sync_live_ipc(ui, ipc, 1.0);
        (void)smoke_peer_drain(pair[1], ipc, wire, sizeof(wire));
        step = "release request";
        if (ui->view != MZT_VIEW_LIBRARY || !strstr(wire, "\"albums\":[\"edition\"]") ||
            strcmp(ui->selected_album_key, "edition") || ui->selected_row >= 0) goto done;
        snprintf(reply, sizeof(reply), "{\"ok\":true,\"total_count\":2,\"tracks\":[{%s},{%s}]}", a, b);
        if (!smoke_peer_send_and_poll(pair[1], ipc, reply)) goto done;
        mzt_ui_sync_live_ipc(ui, ipc, 2.0);
        step = "exact library track";
        if (ui->view != MZT_VIEW_LIBRARY || ui->selected_row != (playing ? 0 : 1) ||
            ui->lib_focus_panel != MZT_LP_TRACKS) goto done;
    }
    step = "untouched playback";
    ok = st->current_index == 1 && st->queue_count == 3 && !strcmp(st->current_occurrence_id, "play");
done:
    if (!ok) fprintf(stderr, "smoke-layout: %s %s failed at %s\n",
                     service ? "extension" : "local", playing ? "O" : "Ctrl+O", step);
    close(pair[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_track_entity_links(mzt_ui *ui, mzt_renderer *rnd, int width, int height) {
    static const char prefix[] = "{\"type\":\"delta\",\"domain\":\"playback\","
        "\"status\":{\"playback\":{\"state\":\"Playing\"},\"track\":";
    static const char owner[] = "\"extension_id\":\"fixture\",\"connection_id\":\"conn\","
        "\"connection_generation\":3,\"process_generation\":7";
    char authorized[1792], plain[640], local[640];
    snprintf(authorized, sizeof(authorized),
        "%s{\"path\":\"muzaiten-ext:fixture/playing\",\"occurrence_id\":\"occ-test\",\"extension_id\":\"fixture\","
        "\"artist\":\"Artist\",\"album\":\"Album\",\"entity_links\":{"
        "\"artist\":{%s,\"type\":\"catalogue-detail\",\"destination\":\"home\","
        "\"service\":\"test-service\",\"item\":\"performer\",\"key\":\"performer-42\",\"kind\":\"artist\"},"
        "\"album\":{%s,\"type\":\"catalogue-detail\",\"destination\":\"home\","
        "\"service\":\"test-service\",\"item\":\"edition\",\"key\":\"edition-13\",\"kind\":\"release\"}}}}}",
        prefix, owner, owner);
    snprintf(plain, sizeof(plain),
        "%s{\"path\":\"muzaiten-ext:fixture/playing\",\"occurrence_id\":\"occ-test\",\"extension_id\":\"fixture\","
        "\"artist\":\"Artist\",\"album\":\"Album\",\"extension_album_key\":\"legacy-key\"}}}", prefix);
    snprintf(local, sizeof(local),
        "%s{\"path\":\"/music/local.flac\",\"occurrence_id\":\"occ-local\","
        "\"artist\":\"Artist\",\"album\":\"Album\",\"local_library\":true}}}", prefix);

    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) return false;
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    bool ok = false;
    const char *step = "socketpair handshake";
    umber_frame frame;
    char wire[8192];
    if (!mzt_ipc_attach_socket(ipc, pair[0]) || fcntl(pair[1], F_SETFL, O_NONBLOCK) < 0) goto done;
    (void)smoke_peer_drain(pair[1], ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true,\"protocol_version\":2}") ||
        !smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true}") ||
        !smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true,\"tracks\":[]}") ||
        !smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true}")) goto done;

    mzt_ui_apply_preset(ui, MZT_PRESET_QUEUE_FOCUS, true);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    step = "authorized entity hit boxes and dispatch";
    if (!smoke_peer_send_and_poll(pair[1], ipc, authorized) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !ui->rs_info_link_valid[1] || !ui->rs_info_link_valid[2]) goto done;
    gishur_box boxes[2] = {ui->rs_info_link_boxes[1], ui->rs_info_link_boxes[2]};
    const char *fields[] = {"\"field\":\"artist\"", "\"field\":\"album\""};
    const char *keys[] = {"\"key\":\"performer-42\"", "\"key\":\"edition-13\""};
    const char *items[] = {"\"item\":\"performer\"", "\"item\":\"edition\""};
    for (int i = 0; i < 2; ++i) {
        const float x = boxes[i].x + boxes[i].width / 2.0f;
        const float y = boxes[i].y + boxes[i].height / 2.0f;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, x, y, 1);
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, x, y, 1);
        (void)smoke_peer_drain(pair[1], ipc, wire, sizeof(wire));
        if (!strstr(wire, "\"command\":\"extension-catalogue-detail\"") ||
            !strstr(wire, "\"occurrence_id\":\"occ-test\"") ||
            !strstr(wire, "\"service\":\"test-service\"") || !strstr(wire, fields[i]) ||
            !strstr(wire, keys[i]) || !strstr(wire, items[i])) goto done;
        if (i == 0) {
            if (!smoke_peer_send_and_poll(pair[1], ipc,
                    "{\"ok\":false,\"code\":\"stale_navigation\",\"error\":\"Link changed\"}") ||
                ui->view != MZT_VIEW_QUEUE || st->ext_in_detail) goto done;
        } else if (!smoke_peer_send_and_poll(pair[1], ipc,
                     "{\"ok\":true,\"route_id\":\"test-detail\",\"extension_id\":\"fixture\",\"destination\":\"home\","
                     "\"session\":{\"extension_id\":\"fixture\",\"connection_id\":\"conn\","
                     "\"connection_generation\":3,\"process_generation\":7},"
                     "\"serial\":1,\"items\":[],\"item\":{\"title\":\"Album\",\"kind\":\"release\","
                     "\"source\":{\"service\":\"test-service\",\"item\":\"edition\",\"key\":\"edition-13\"}}}") ||
                   !st->ext_in_detail || !st->ext_has_detail_root) goto done;
    }
    mzt_ui_sync_live_ipc(ui, ipc, 0.0);
    if (ui->view != MZT_VIEW_EXTENSIONS || ui->ext_nav_count != 1 ||
        strcmp(ui->ext_nav_stack[0].key, "edition-13") != 0) goto done;
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    (void)smoke_peer_drain(pair[1], ipc, NULL, 0);

    step = "missing target remains plain text";
    if (!smoke_peer_send_and_poll(pair[1], ipc, plain) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_RS_INFO_ROW_BASE + 1U, "Artist") ||
        !smoke_frame_has_text(&frame, ID_RS_INFO_ROW_BASE + 2U, "Album")) goto done;
    for (int i = 0; i < 2; ++i) {
        if (ui->rs_info_link_valid[i + 1] || ui->rs_info_link_boxes[i + 1].width != 0.0f) goto done;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, boxes[i].x + 8.0f, boxes[i].y + 6.0f, 1);
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, boxes[i].x + 8.0f, boxes[i].y + 6.0f, 1);
    }
    if (ui->view != MZT_VIEW_QUEUE || smoke_peer_drain(pair[1], ipc, wire, sizeof(wire)) != 0U) goto done;

    step = "locally owned artist and album navigation";
    if (!smoke_peer_send_and_poll(pair[1], ipc, local)) goto done;
    for (int field = 1; field <= 2; ++field) {
        mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
        if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !ui->rs_info_link_valid[field]) goto done;
        const gishur_box hit = ui->rs_info_link_boxes[field];
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, hit.x + 8.0f, hit.y + 6.0f, 1);
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, hit.x + 8.0f, hit.y + 6.0f, 1);
        if (ui->view != MZT_VIEW_LIBRARY) goto done;
    }
    ok = true;
done:
    if (!ok) fprintf(stderr, "smoke-layout: track entity links failed at %s\n", step);
    mzt_close_all_popups(ui);
    close(pair[1]);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_ipc_identity_attach(mzt_ipc *ipc, int *peer, char client_id[64], char actor_id[64]) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) return false;
    *peer = pair[1];
    if (!mzt_ipc_attach_socket(ipc, pair[0]) || fcntl(*peer, F_SETFL, O_NONBLOCK) < 0) return false;
    char wire[4096];
    (void)smoke_peer_drain(*peer, ipc, wire, sizeof(wire));
    const char *end = strchr(wire, '\n');
    if (end == NULL) return false;
    mzt_json *hello = mzt_json_parse(wire, (size_t)(end - wire));
    const mzt_json *args = mzt_json_get(hello, "args");
    snprintf(client_id, 64U, "%s", mzt_json_str(mzt_json_get(args, "client_id"), ""));
    snprintf(actor_id, 64U, "%s", mzt_json_str(mzt_json_get(args, "actor_id"), ""));
    bool ok = strcmp(mzt_json_str(mzt_json_get(hello, "command"), ""), "hello") == 0 &&
              strncmp(client_id, "muzaiten-umber-", 15U) == 0 && actor_id[0] != '\0';
    mzt_json_free(hello);
    return ok && smoke_peer_send_and_poll(*peer, ipc,
        "{\"ok\":true,\"protocol_version\":2}\n{\"ok\":true}\n{\"ok\":true}\n{\"ok\":true}\n{\"ok\":true}");
}

static uint64_t smoke_ipc_command_id(mzt_ipc *ipc, int peer, const char *actor, const char *expected) {
    char wire[4096];
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    const char *end = strchr(wire, '\n');
    if (end == NULL) return 0;
    mzt_json *msg = mzt_json_parse(wire, (size_t)(end - wire));
    uint64_t id = 0;
    if (strcmp(mzt_json_str(mzt_json_get(msg, "actor_id"), ""), actor) == 0 &&
        strcmp(mzt_json_str(mzt_json_get(msg, "command"), ""), expected) == 0) {
        id = mzt_json_u64(mzt_json_get(msg, "command_id"), 0);
    }
    mzt_json_free(msg);
    return id;
}

static bool smoke_ipc_instance_ids(void) {
    mzt_ipc *a = mzt_ipc_create();
    mzt_ipc *b = mzt_ipc_create();
    int fd_a = -1, fd_b = -1, fd_reconnect = -1;
    char client_a[64], actor_a[64], client_b[64], actor_b[64], client_reconnect[64], actor_reconnect[64];
    bool ok = false;
    if (!smoke_ipc_identity_attach(a, &fd_a, client_a, actor_a) ||
        !smoke_ipc_identity_attach(b, &fd_b, client_b, actor_b) ||
        strcmp(client_a, client_b) == 0 || strcmp(actor_a, actor_b) == 0) goto done;

    if (!mzt_ipc_play_pause(a) || !mzt_ipc_next(b)) goto done;
    const uint64_t first = smoke_ipc_command_id(a, fd_a, actor_a, "play-pause");
    const uint64_t other = smoke_ipc_command_id(b, fd_b, actor_b, "next");
    if (first == 0 || other == 0) goto done;

    if (!smoke_ipc_identity_attach(a, &fd_reconnect, client_reconnect, actor_reconnect) ||
        strcmp(client_a, client_reconnect) != 0 || strcmp(actor_a, actor_reconnect) != 0) goto done;
    SDL_Delay(3);
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || !mzt_ipc_queue_jump(a, "occ-2", 1)) goto done;
    const uint64_t now = (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
    const uint64_t resumed = smoke_ipc_command_id(a, fd_reconnect, actor_a, "queue-jump");
    if (resumed < now || resumed <= first ||
        !smoke_peer_send_and_poll(fd_reconnect, a, "{\"ok\":false,\"code\":\"expired\"}") ||
        strcmp(mzt_ipc_get_state(a)->notice_code, "expired") != 0 ||
        !strstr(mzt_ipc_get_state(a)->notice_text, "Try the action again") ||
        !mzt_ipc_rate_track(a, "/fixture/sample.wav", 80, false)) goto done;
    ok = smoke_ipc_command_id(a, fd_reconnect, actor_a, "rate") > resumed;
done:
    if (fd_a >= 0) close(fd_a);
    if (fd_b >= 0) close(fd_b);
    if (fd_reconnect >= 0) close(fd_reconnect);
    mzt_ipc_destroy(a);
    mzt_ipc_destroy(b);
    return ok;
}

static bool smoke_ipc_current_artwork(const char *path) {
    mzt_ipc *ipc = mzt_ipc_create();
    int peer = -1;
    char client[64], actor[64], data[PATH_MAX * 2U], quoted[PATH_MAX * 2U], wire[2048];
    bool ok = false;
    if (!smoke_ipc_identity_attach(ipc, &peer, client, actor) ||
        mzt_json_quote(path, quoted, sizeof(quoted)) == 0U) goto done;
    int n = snprintf(data, sizeof(data),
        "{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{\"playback\":{\"state\":\"Paused\"},"
        "\"artwork_key\":\"current-key\",\"artwork_path\":%s,"
        "\"track\":{\"path\":\"/fixture/sample.wav\",\"occurrence_id\":\"occ-1\"}}}", quoted);
    if (n < 0 || (size_t)n >= sizeof(data) ||
        !smoke_peer_send_and_poll(peer, ipc, data)) goto done;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (*st->current_artwork_path || !mzt_ipc_artwork_resolve_current(ipc, 256)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    n = snprintf(data, sizeof(data),
        "{\"ok\":true,\"status\":\"ready\",\"path\":%s,\"key\":\"current-key\",\"hit\":true}", quoted);
    if (n < 0 || (size_t)n >= sizeof(data) || !smoke_peer_send_and_poll(peer, ipc, data) ||
        strcmp(st->current_artwork_path, path) != 0 ||
        !mzt_ipc_artwork_handle_update(ipc, "", "", true) ||
        !st->current_artwork_needs_recheck ||
        !mzt_ipc_artwork_resolve_current_ex(ipc, 256, true) ||
        strcmp(st->current_artwork_path, path) != 0) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"force_check\":true")) goto done;
    n = snprintf(data, sizeof(data),
        "{\"ok\":true,\"status\":\"ready\",\"path\":%s,\"key\":\"current-key\",\"hit\":true}", quoted);
    if (n < 0 || (size_t)n >= sizeof(data) || !smoke_peer_send_and_poll(peer, ipc, data) ||
        strcmp(st->current_artwork_path, path) != 0 || st->current_artwork_needs_recheck) goto done;
    if (!mzt_ipc_artwork_resolve_current_ex(ipc, 256, true) ||
        !mzt_ipc_artwork_handle_update(ipc, "current-key", "", true) ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"status\":\"definitive_missing\"}") ||
        strcmp(st->current_artwork_path, path) != 0 || !st->current_artwork_needs_recheck) goto done;
    if (!mzt_ipc_artwork_resolve_current_ex(ipc, 256, true) ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"status\":\"definitive_missing\"}")) goto done;
    ok = st->current_artwork_path[0] == '\0' && !st->current_artwork_needs_recheck;
done:
    if (peer >= 0) close(peer);
    mzt_ipc_destroy(ipc);
    return ok;
}

/* Echo the client generation for fixture batches of fresh requests. */
static bool smoke_artwork_event(int peer, mzt_ipc *ipc, const char *json) {
    char buf[8192];
    size_t used = 0;
    const char *marker = "\"key\":\"";
    const char *next;
    while ((next = strstr(json, marker))) {
        size_t len = (size_t)(next - json) + strlen(marker);
        if (used + len + 32 >= sizeof(buf)) return false;
        memcpy(buf + used, json, len);
        used += len;
        json += len;
        used += (size_t)snprintf(buf + used, sizeof(buf) - used, "%llu:",
                                  (unsigned long long)mzt_ipc_get_state(ipc)->art_sync_epoch);
    }
    if (used + strlen(json) >= sizeof(buf)) return false;
    strcpy(buf + used, json);
    return smoke_peer_send_and_poll(peer, ipc, buf);
}

static bool smoke_artwork_placeholder_and_search(mzt_renderer *rnd) {
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    char wire[16384];
    if (ui == NULL || ipc == NULL ||
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) {
        goto done;
    }
    pair[0] = -1;
    int peer = pair[1];
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc,
            "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}")) {
        goto done;
    }
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_attach_renderer(ui, rnd);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);

    /* PlayerBar (ID_PB_MINI_ART) renders placeholder/1 from __current__ when no full cover exists,
     * and shares one pooled slot across surfaces using identical ThumbHash bytes. */
    if (!smoke_peer_send_and_poll(peer, ipc,
            "{\"type\":\"delta\",\"domain\":\"playback\","
            "\"status\":{\"playback\":{\"state\":\"Playing\"},"
            "\"track\":{\"title\":\"Thumb Track\",\"artist\":\"Artist\","
            "\"album\":\"Album\",\"path\":\"/music/thumb.flac\"}}}")) goto done;
    mzt_art_sync_item pending[] = {
        {.key = "__current__", .source = MZT_ART_SRC_CURRENT},
        {.key = "core:rec_search_core", .source = MZT_ART_SRC_LOCAL, .recording_id = "rec_search_core"}
    };
    if (!mzt_ipc_artwork_sync(ipc, 120, pending, 2) ||
        !smoke_artwork_event(peer, ipc,
            "{\"type\":\"artwork-ready\",\"domain\":\"artwork\",\"items\":["
            "{\"key\":\"__current__\",\"status\":\"pending\","
            "\"placeholder\":\"29f801070049645643603677054825473965852af30c9604ff\"},"
            "{\"key\":\"core:rec_search_core\",\"status\":\"pending\","
            "\"placeholder\":\"29f801070049645643603677054825473965852af30c9604ff\"}]}")) {
        goto done;
    }
    const mzt_art_entry *cur_ae = mzt_ipc_artwork_entry(st, "__current__");
    if (st->current_artwork_path[0] != '\0' || cur_ae == NULL || cur_ae->placeholder_len != 25U) {
        goto done;
    }

    /* Populate Search v2 results (1 local + 1 Core-only recording_id) */
    if (!mzt_ipc_search_v2(ipc, "kind", false, 0, 50)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t search_req_id = smoke_command_id(wire, "search-query");
    if (!smoke_reply(peer, ipc, search_req_id,
            "\"ok\":true,\"query_id\":1,\"index_state\":\"ready\",\"indexed_tracks\":2,\"total_matches\":2,"
            "\"results\":["
            "{\"score\":1.0,\"track\":{\"title\":\"So What\",\"artist\":\"Miles Davis\","
            "\"album\":\"Kind of Blue\",\"date\":\"1959\",\"path\":\"/music/kind_of_blue.flac\","
            "\"recording_id\":\"rec_search_local\",\"duration_sec\":562.0}},"
            "{\"score\":0.9,\"track\":{\"title\":\"Core Only\",\"artist\":\"Core Artist\","
            "\"album\":\"Core Album\",\"date\":\"2020\",\"path\":\"\","
            "\"recording_id\":\"rec_search_core\",\"duration_sec\":210.0}}"
            "]")) {
        goto done;
    }
    if (st->search_hit_count != 2U) goto done;
    mzt_ui_set_search_query(ui, "kind");
    cat_copy(ui->live_search_sent, sizeof(ui->live_search_sent), "kind");
    ui->live_search_dirty = false;

    umber_frame uf;
    memset(&uf, 0, sizeof(uf));
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &uf)) goto done;

    /* Verify PlayerBar mini artwork, RS hero (if visible), and Search row 1 share one pooled slot */
    uint32_t pb_ph_slot = 0U;
    uint32_t rs_ph_slot = 0U;
    uint32_t sr1_ph_slot = 0U;
    for (uint32_t k = 0U; k < uf.count; ++k) {
        const umber_command *cmd = &uf.commands[k];
        if (cmd->kind != UMBER_IMAGE) continue;
        if (cmd->ref < (uint32_t)MZT_IMG_PLACEHOLDER_BASE ||
            cmd->ref >= (uint32_t)(MZT_IMG_PLACEHOLDER_BASE + MZT_PLACEHOLDER_POOL_SLOTS)) {
            continue;
        }
        if (cmd->element == (uint32_t)ID_PB_MINI_ART) {
            pb_ph_slot = cmd->ref;
        } else if (cmd->element == (uint32_t)ID_RS_ART_BOX) {
            rs_ph_slot = cmd->ref;
        } else if (cmd->element == (uint32_t)ID_ROW_BASE + 16U + 1U) {
            sr1_ph_slot = cmd->ref;
        }
    }
    if (pb_ph_slot == 0U || sr1_ph_slot != pb_ph_slot ||
        (rs_ph_slot != 0U && rs_ph_slot != pb_ph_slot)) {
        fprintf(stderr, "smoke-placeholder: slots mismatch pb=%u rs=%u sr1=%u\n",
                pb_ph_slot, rs_ph_slot, sr1_ph_slot);
        goto done;
    }

    char local_key[384];
    mzt_format_track_art_key("", "", "", "", "", "/music/kind_of_blue.flac", "",
                             "rec_search_local", "", local_key);
    if (ui->vis_row_count < 2 || !ui->vis_rows[0].renders_artwork || !ui->vis_rows[1].renders_artwork ||
        strcmp(ui->vis_rows[0].artwork_key, local_key) != 0 ||
        strcmp(ui->vis_rows[1].artwork_key, "core:rec_search_core") != 0) {
        fprintf(stderr, "smoke-placeholder: vis_rows mismatch count=%d k0=%s k1=%s\n",
                ui->vis_row_count,
                ui->vis_row_count > 0 ? ui->vis_rows[0].artwork_key : "",
                ui->vis_row_count > 1 ? ui->vis_rows[1].artwork_key : "");
        goto done;
    }

    /* Verify artwork-sync dispatches both Search row keys */
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    mzt_ui_sync_live_ipc(ui, ipc, 2000.0);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"command\":\"artwork-sync\"") == NULL ||
        strstr(wire, "/music/kind_of_blue.flac") == NULL ||
        strstr(wire, "core:rec_search_core") == NULL) {
        fprintf(stderr, "smoke-placeholder: artwork-sync missing keys wire=%.240s\n", wire);
        goto done;
    }

    /* Verify zero bounds/overlap issues on Search row 0: leading artwork, 4 icons, and 4+ text lines */
    gishur_box row_b = {0};
    if (!mzt_find_box(&ui->last_gframe, ID_ROW_BASE, &row_b)) {
        fprintf(stderr, "smoke-placeholder: row_b missing\n");
        goto done;
    }
    float sx = 1.0f, sy = 1.0f;
    mzt_renderer_scale(rnd, &sx, &sy);
    float row_x0 = row_b.x * sx;
    float row_y0 = row_b.y * sy;
    float row_x1 = (row_b.x + row_b.width) * sx;
    float row_y1 = (row_b.y + row_b.height) * sy;

    bool found_art = false;
    float art_x0 = 0.0f, art_y0 = 0.0f, art_x1 = 0.0f, art_y1 = 0.0f;
    int icon_count = 0;
    float icon_min_x = 1e9f;
    float icon_max_x1 = 0.0f;
    int text_count = 0;
    for (uint32_t k = 0U; k < uf.count; ++k) {
        const umber_command *cmd = &uf.commands[k];
        if (cmd->kind == UMBER_IMAGE && cmd->element == (uint32_t)ID_ROW_BASE + 1U) {
            if (!found_art) {
                found_art = true;
                art_x0 = cmd->x;
                art_y0 = cmd->y;
                art_x1 = cmd->x + cmd->w;
                art_y1 = cmd->y + cmd->h;
                if (fabsf(cmd->w - cmd->h) > 1.5f ||
                    cmd->w < 48.0f * sx - 1.5f || cmd->w > 64.0f * sx + 1.5f ||
                    art_x0 < row_x0 - 1.0f || art_y0 < row_y0 - 1.0f ||
                    art_x1 > row_x1 + 1.0f || art_y1 > row_y1 + 1.0f) {
                    fprintf(stderr, "smoke-placeholder: art bounds fail w=%.1f h=%.1f\n", cmd->w, cmd->h);
                    goto done;
                }
            }
        } else if (cmd->kind == UMBER_IMAGE && cmd->element == (uint32_t)ID_ROW_BASE &&
                   (cmd->ref == (uint32_t)MZT_IMG_MUSIC_NOTE ||
                    cmd->ref == (uint32_t)MZT_IMG_PERSON ||
                    cmd->ref == (uint32_t)MZT_IMG_DISC ||
                    cmd->ref == (uint32_t)MZT_IMG_FOLDER_OUTLINE)) {
            icon_count++;
            if (cmd->x < icon_min_x) icon_min_x = cmd->x;
            if (cmd->x + cmd->w > icon_max_x1) icon_max_x1 = cmd->x + cmd->w;
            if (cmd->y < row_y0 - 1.0f || cmd->y + cmd->h > row_y1 + 1.0f ||
                cmd->x + cmd->w > row_x1 + 1.0f) {
                fprintf(stderr, "smoke-placeholder: icon bounds fail\n");
                goto done;
            }
        }
    }
    if (!found_art || icon_count != 4 || icon_min_x < art_x1 + 1.0f) {
        fprintf(stderr, "smoke-placeholder: icon/art overlap found=%d icons=%d min_x=%.1f art_x1=%.1f\n",
                found_art ? 1 : 0, icon_count, icon_min_x, art_x1);
        goto done;
    }

    for (uint32_t k = 0U; k < uf.count; ++k) {
        const umber_command *cmd = &uf.commands[k];
        if (cmd->kind == UMBER_TEXT && cmd->element == (uint32_t)ID_ROW_BASE) {
            text_count++;
            if (cmd->x < icon_max_x1 + 1.0f ||
                cmd->y < row_y0 - 1.0f || cmd->y + cmd->h > row_y1 + 1.0f ||
                cmd->x + cmd->w > row_x1 + 1.0f) {
                fprintf(stderr, "smoke-placeholder: text bounds fail x=%.1f icon_max=%.1f\n",
                        cmd->x, icon_max_x1);
                goto done;
            }
        }
    }
    if (text_count < 4) {
        fprintf(stderr, "smoke-placeholder: text_count=%d\n", text_count);
        goto done;
    }

    ok = true;
done:
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_attach_renderer(ui, NULL);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_artwork_retry_pending_refless_fallback(mzt_renderer *rnd, const char *save_path) {
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    char wire[16384];
    char png_tmp[PATH_MAX + 32] = "";
    char tel_root[PATH_MAX + 32] = "";
    char tel_dir[PATH_MAX + 48] = "";
    char tel_file[PATH_MAX] = "";
    if (ui == NULL || ipc == NULL ||
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) {
        goto done;
    }
    pair[0] = -1;
    int peer = pair[1];
    (void)smoke_peer_drain(peer, ipc, NULL, 0);

    if (save_path != NULL && save_path[0] != '\0') {
        snprintf(tel_root, sizeof(tel_root), "%s.tel_state", save_path);
        snprintf(tel_dir, sizeof(tel_dir), "%s/telemetry", tel_root);
        mzt_ipc_set_telemetry_state_dir(ipc, tel_root);
    }

    if (!smoke_peer_send_and_poll(peer, ipc,
            "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,"
            "\"telemetry_session_id\":\"smoke_art_1\",\"debug_telemetry\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"subscribed\":true}")) {
        goto done;
    }
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!st->debug_telemetry_enabled || strcmp(st->telemetry_session_id, "smoke_art_1") != 0) {
        fprintf(stderr, "smoke-art-v2: telemetry hello parse failed\n");
        goto done;
    }

    /* 1. Cause 1: TRANSIENT_MISS exponential backoff (5s -> 15s -> 30s), never freezes, resets on ext_ready_gen */
    if (!mzt_ipc_artwork_apply_result_ex(ipc, "ext:tmiss_chain", "ext:tmiss_chain", "transient_missing",
                                         false, "", 0, 0, "", 0, false, -1, 1000.0)) {
        goto done;
    }
    const mzt_art_entry *tm = mzt_ipc_artwork_entry(st, "ext:tmiss_chain");
    if (tm == NULL || tm->status != MZT_ART_TRANSIENT_MISS || tm->transient_retries != 1U ||
        tm->damage_checked ||
        mzt_ipc_artwork_needs_recheck(tm, 5999.0, false) ||
        !mzt_ipc_artwork_needs_recheck(tm, 6000.0, false) ||
        !mzt_ipc_artwork_needs_recheck(tm, 1500.0, true)) {
        fprintf(stderr, "smoke-art-v2: transient backoff #1 failed\n");
        goto done;
    }
    mzt_ipc_artwork_mark_damage_checked(ipc, "ext:tmiss_chain", 6000.0);
    tm = mzt_ipc_artwork_entry(st, "ext:tmiss_chain");
    if (tm == NULL || tm->damage_checked) {
        fprintf(stderr, "smoke-art-v2: damage_checked leaked onto TRANSIENT_MISS\n");
        goto done;
    }
    if (!mzt_ipc_artwork_apply_result_ex(ipc, "ext:tmiss_chain", "ext:tmiss_chain", "transient_missing",
                                         false, "", 0, 0, "", 0, false, -1, 6100.0)) {
        goto done;
    }
    tm = mzt_ipc_artwork_entry(st, "ext:tmiss_chain");
    if (tm == NULL || tm->transient_retries != 2U || tm->damage_checked ||
        mzt_ipc_artwork_needs_recheck(tm, 21099.0, false) ||
        !mzt_ipc_artwork_needs_recheck(tm, 21100.0, false)) {
        fprintf(stderr, "smoke-art-v2: transient backoff #2 (15s) failed\n");
        goto done;
    }
    if (!mzt_ipc_artwork_apply_result_ex(ipc, "ext:tmiss_chain", "ext:tmiss_chain", "transient_missing",
                                         false, "", 0, 0, "", 0, false, -1, 21200.0)) {
        goto done;
    }
    tm = mzt_ipc_artwork_entry(st, "ext:tmiss_chain");
    if (tm == NULL || tm->transient_retries != 3U || tm->damage_checked ||
        mzt_ipc_artwork_needs_recheck(tm, 51199.0, false) ||
        !mzt_ipc_artwork_needs_recheck(tm, 51200.0, false) ||
        !mzt_ipc_artwork_needs_recheck(tm, 22000.0, true)) {
        fprintf(stderr, "smoke-art-v2: transient backoff #3 (30s) failed\n");
        goto done;
    }
    if (!smoke_peer_send_and_poll(peer, ipc,
            "{\"type\":\"delta\",\"domain\":\"extensions\",\"fields\":[\"extensions\"]}")) {
        goto done;
    }
    tm = mzt_ipc_artwork_entry(st, "ext:tmiss_chain");
    if (tm == NULL || tm->transient_retries != 0U || tm->next_retry_ms != 0.0) {
        fprintf(stderr, "smoke-art-v2: extensions delta did not reset transient backoff\n");
        goto done;
    }

    /* 2. Gap 5: PENDING deadline recovery after 15s */
    if (!mzt_ipc_artwork_apply_result_ex(ipc, "ext:pend_stuck", "ext:pend_stuck", "pending",
                                         false, "", 0, 0, "", 0, false, -1, 1000.0)) {
        goto done;
    }
    const mzt_art_entry *pe = mzt_ipc_artwork_entry(st, "ext:pend_stuck");
    if (pe == NULL || pe->status != MZT_ART_PENDING || pe->pending_since_ms != 1000.0 ||
        mzt_ipc_artwork_needs_recheck(pe, 15999.0, false) ||
        !mzt_ipc_artwork_needs_recheck(pe, 16000.0, false)) {
        fprintf(stderr, "smoke-art-v2: PENDING 15s deadline check failed\n");
        goto done;
    }
    {
        mzt_art_sync_set pset;
        memset(&pset, 0, sizeof(pset));
        mzt_art_sync_item pit;
        memset(&pit, 0, sizeof(pit));
        snprintf(pit.key, sizeof(pit.key), "ext:pend_stuck");
        pit.source = MZT_ART_SRC_LOCAL;
        pit.priority = MZT_ART_PRIO_VIEWPORT;
        pit.tier = 256;
        pit.directory = "/music/pend";
        mzt_art_sync_add(&pset, st, &pit, 16500.0, false);
        if (pset.count != 1U || !pset.items[0].force_check) {
            fprintf(stderr, "smoke-art-v2: timed-out PENDING did not promote to force_check\n");
            goto done;
        }
        if (!mzt_ipc_artwork_sync(ipc, 120, pset.items, pset.count)) goto done;
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        pe = mzt_ipc_artwork_entry(st, "ext:pend_stuck");
        if (pe == NULL || pe->pending_since_ms == 1000.0 || pe->damage_checked) {
            fprintf(stderr, "smoke-art-v2: PENDING re-send did not reset pending_since_ms\n");
            goto done;
        }
    }

    /* 3. Ref-less muzaiten-ext: queue row with listing_id is NOT skipped and serializes extension/media_uri/listing_id */
    {
        mzt_visible_row_meta rm;
        memset(&rm, 0, sizeof(rm));
        rm.renders_artwork = true;
        snprintf(rm.path, sizeof(rm.path), "muzaiten-ext:org.example.music/vid123");
        snprintf(rm.listing_id, sizeof(rm.listing_id), "list_example_123");

        mzt_art_sync_set rset;
        memset(&rset, 0, sizeof(rset));
        mzt_art_sync_add_row(&rset, st, &rm, 64, MZT_ART_PRIO_VIEWPORT, 1000.0, false);
        if (rset.count != 1U || rset.items[0].source != MZT_ART_SRC_EXTENSION ||
            strncmp(rset.items[0].key, "art:", 4) != 0 ||
            rset.items[0].extension_id == NULL ||
            strcmp(rset.items[0].extension_id, "org.example.music") != 0 ||
            rset.items[0].media_uri == NULL ||
            strcmp(rset.items[0].media_uri, "muzaiten-ext:org.example.music/vid123") != 0 ||
            rset.items[0].listing_id == NULL ||
            strcmp(rset.items[0].listing_id, "list_example_123") != 0) {
            fprintf(stderr, "smoke-art-v2: ref-less ext row skipped or malformed count=%zu\n", rset.count);
            goto done;
        }
        if (!mzt_ipc_artwork_sync(ipc, 120, rset.items, rset.count)) goto done;
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (strstr(wire, "\"source\":\"extension\"") == NULL ||
            strstr(wire, "\"extension_id\":\"org.example.music\"") == NULL ||
            strstr(wire, "\"media_uri\":\"muzaiten-ext:org.example.music/vid123\"") == NULL ||
            strstr(wire, "\"listing_id\":\"list_example_123\"") == NULL) {
            fprintf(stderr, "smoke-art-v2: ref-less ext wire serialization failed: %.300s\n", wire);
            goto done;
        }
    }

    /* 4. Live Queue frame build: fallback_kind (REAL / THUMBHASH / VINYL) + Tier A JSONL telemetry */
    mzt_ui_attach_renderer(ui, rnd);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    ui->layout.tracks_art_mode = MZT_ART_INLINE;
    mzt_icon_bank_set_sync_decode(&ui->icon_bank, true);

    umber_frame uf;
    memset(&uf, 0, sizeof(uf));
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &uf)) goto done;
    if (save_path != NULL && save_path[0] != '\0') {
        char serr[128] = "";
        snprintf(png_tmp, sizeof(png_tmp), "%s.fb_real.png", save_path);
        if (!mzt_renderer_draw(rnd, &uf, true, false) ||
            !mzt_renderer_save_png(rnd, png_tmp, serr, sizeof(serr))) {
            fprintf(stderr, "smoke-art-v2: failed to save temp PNG: %s\n", serr);
            goto done;
        }
        mzt_ui_post_draw_scrub(ui);
    }

    /* Inject 3 queue tracks: row 0 = ready real PNG, row 1 = ThumbHash placeholder, row 2 = ref-less ext vinyl */
    if (!smoke_peer_send_and_poll(peer, ipc,
            "{\"ok\":true,\"playback\":{\"state\":\"Stopped\"},\"track\":{}}") ||
        !smoke_peer_send_and_poll(peer, ipc,
            "{\"ok\":true,\"revision\":1,\"index\":0,\"total\":3,\"offset\":0,\"sliced\":false,\"tracks\":["
            "{\"index\":0,\"title\":\"Real Cover\",\"artist\":\"A\",\"album\":\"Alb1\","
            "\"path\":\"/music/fb_real.flac\",\"duration_sec\":180.0},"
            "{\"index\":1,\"title\":\"Thumb Cover\",\"artist\":\"B\",\"album\":\"Alb2\","
            "\"path\":\"/music/fb_thumb.flac\",\"duration_sec\":190.0},"
            "{\"index\":2,\"title\":\"Refless Ext\",\"artist\":\"C\",\"album\":\"Alb3\","
            "\"path\":\"muzaiten-ext:org.example.music/vid999\",\"listing_id\":\"list_999\",\"duration_sec\":200.0}"
            "]}")) {
        goto done;
    }
    if (png_tmp[0] != '\0') {
        mzt_art_sync_item pending[] = {
            {.key = "/music/fb_real.flac", .source = MZT_ART_SRC_LOCAL, .tier = 64},
            {.key = "/music/fb_thumb.flac", .source = MZT_ART_SRC_LOCAL, .tier = 64}
        };
        if (!mzt_ipc_artwork_sync(ipc, 120, pending, 2)) goto done;
        char ready_msg[PATH_MAX + 512];
        snprintf(ready_msg, sizeof(ready_msg),
                 "{\"type\":\"artwork-ready\",\"domain\":\"artwork\",\"items\":["
                 "{\"key\":\"/music/fb_real.flac\",\"status\":\"ready\",\"path\":\"%s\",\"width\":64,\"height\":64,\"tier\":64},"
                 "{\"key\":\"/music/fb_thumb.flac\",\"status\":\"pending\","
                 "\"placeholder\":\"29f801070049645643603677054825473965852af30c9604ff\"}"
                 "]}",
                 png_tmp);
        if (!smoke_artwork_event(peer, ipc, ready_msg)) goto done;
    }

    memset(&uf, 0, sizeof(uf));
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &uf)) goto done;
    if (ui->vis_row_count < 3 ||
        ui->vis_rows[0].fallback_kind != (uint8_t)MZT_FALLBACK_REAL ||
        ui->vis_rows[1].fallback_kind != (uint8_t)MZT_FALLBACK_THUMBHASH ||
        ui->vis_rows[2].fallback_kind != (uint8_t)MZT_FALLBACK_VINYL ||
        strcmp(ui->vis_rows[2].listing_id, "list_999") != 0 ||
        strcmp(ui->vis_rows[2].ext_id, "org.example.music") != 0) {
        fprintf(stderr, "smoke-art-v2: fallback_kind mismatch count=%d fk=(%u,%u,%u) lid=%s eid=%s\n",
                ui->vis_row_count,
                ui->vis_row_count > 0 ? (unsigned)ui->vis_rows[0].fallback_kind : 0U,
                ui->vis_row_count > 1 ? (unsigned)ui->vis_rows[1].fallback_kind : 0U,
                ui->vis_row_count > 2 ? (unsigned)ui->vis_rows[2].fallback_kind : 0U,
                ui->vis_row_count > 2 ? ui->vis_rows[2].listing_id : "",
                ui->vis_row_count > 2 ? ui->vis_rows[2].ext_id : "");
        goto done;
    }

    /* Verify live sync dispatches row 2 with extension/media_uri/listing_id and emits Tier A JSONL events */
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    mzt_ui_sync_live_ipc(ui, ipc, 3000.0);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"listing_id\":\"list_999\"") == NULL ||
        strstr(wire, "\"media_uri\":\"muzaiten-ext:org.example.music/vid999\"") == NULL) {
        fprintf(stderr, "smoke-art-v2: live queue sync missing refless ext fields wire=%.300s\n", wire);
        goto done;
    }
    mzt_ipc_telemetry_flush(ipc);
    if (tel_root[0] != '\0') {
        snprintf(tel_file, sizeof(tel_file), "%s", mzt_ipc_telemetry_path(ipc));
        FILE *tf = tel_file[0] != '\0' ? fopen(tel_file, "rb") : NULL;
        if (tf == NULL) {
            fprintf(stderr, "smoke-art-v2: telemetry file missing (%s)\n", tel_file);
            goto done;
        }
        char tbuf[16384];
        size_t tn = fread(tbuf, 1U, sizeof(tbuf) - 1U, tf);
        fclose(tf);
        tbuf[tn] = '\0';
        if (strstr(tbuf, "\"proc\":\"muzaiten-umber\"") == NULL ||
            strstr(tbuf, "\"umber.ipc.sync_emit\"") == NULL ||
            strstr(tbuf, "\"umber.ipc.artwork_ready\"") == NULL ||
            strstr(tbuf, "\"umber.ui.fallback_change\"") == NULL) {
            fprintf(stderr, "smoke-art-v2: telemetry JSONL missing expected events: %.320s\n", tbuf);
            goto done;
        }
    }

    /* Verify live telemetry delta toggle OFF */
    if (!smoke_peer_send_and_poll(peer, ipc,
            "{\"type\":\"delta\",\"domain\":\"telemetry\",\"debug_telemetry\":false}")) {
        goto done;
    }
    if (st->debug_telemetry_enabled) {
        fprintf(stderr, "smoke-art-v2: telemetry delta toggle off failed\n");
        goto done;
    }

    ok = true;
done:
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_attach_renderer(ui, NULL);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    if (png_tmp[0] != '\0') (void)remove(png_tmp);
    if (tel_file[0] != '\0') (void)remove(tel_file);
    if (tel_dir[0] != '\0') (void)rmdir(tel_dir);
    if (tel_root[0] != '\0') (void)rmdir(tel_root);
    return ok;
}

static bool smoke_artwork_core_evidence(mzt_renderer *rnd, const char *save_path) {
    /* 1. palette/1 dominant OKLab -> sRGB decoding & validation */
    static const uint8_t pal_white[9] = {0x01, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00};
    static const uint8_t pal_black[9] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00};
    static const uint8_t pal_bad_sum[9] = {0x01, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x03, 0xFF};
    uint8_t r = 0U, g = 0U, b = 0U;
    if (!mzt_palette1_dominant_rgb(pal_white, sizeof(pal_white), &r, &g, &b) ||
        r != 255U || g != 255U || b != 255U) return false;
    if (!mzt_palette1_dominant_rgb(pal_black, sizeof(pal_black), &r, &g, &b) ||
        r != 0U || g != 0U || b != 0U) return false;
    if (mzt_palette1_dominant_rgb(pal_bad_sum, sizeof(pal_bad_sum), &r, &g, &b)) return false;

    /* 2. placeholder/1 ThumbHash RGBA8888 decoding & malformed rejection */
    static const uint8_t ph_sq[25] = {
        0x29, 0xf8, 0x01, 0x07, 0x00, 0x49, 0x64, 0x56, 0x43, 0x60, 0x36, 0x77, 0x05,
        0x48, 0x25, 0x47, 0x39, 0x65, 0x85, 0x2a, 0xf3, 0x0c, 0x96, 0x04, 0xff
    };
    static const uint8_t ph_land[18] = {
        0x20, 0x08, 0x12, 0x02, 0x80, 0x88, 0x88, 0x88, 0x80,
        0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x55
    };
    uint8_t ph_bad_bit23[25];
    memcpy(ph_bad_bit23, ph_sq, sizeof(ph_sq));
    ph_bad_bit23[2] |= 0x80U;

    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    if (!mzt_placeholder1_decode_rgba(ph_sq, sizeof(ph_sq), &rgba, &w, &h) ||
        rgba == NULL || w != 32 || h != 32 || rgba[3] != 255U) {
        free(rgba);
        return false;
    }
    free(rgba);
    rgba = NULL;
    if (!mzt_placeholder1_decode_rgba(ph_land, sizeof(ph_land), &rgba, &w, &h) ||
        rgba == NULL || w != 32 || h != 11 || rgba[3] != 255U) {
        free(rgba);
        return false;
    }
    free(rgba);
    rgba = NULL;
    if (mzt_placeholder1_decode_rgba(ph_bad_bit23, sizeof(ph_bad_bit23), &rgba, &w, &h) ||
        mzt_placeholder1_decode_rgba(ph_sq, sizeof(ph_sq) - 1U, &rgba, &w, &h)) {
        free(rgba);
        return false;
    }

    /* 3. Content-addressed placeholder/1 ThumbHash LRU pool (1476..1599, outside cover LRU) */
    mzt_icon_bank bank;
    mzt_icon_bank_init(&bank);
    uint32_t s_bad_len = mzt_icon_bank_resolve_placeholder(&bank, rnd, ph_sq, 4U);
    uint32_t s_bad_hdr = mzt_icon_bank_resolve_placeholder(&bank, rnd, ph_bad_bit23, sizeof(ph_bad_bit23));
    uint32_t s1 = mzt_icon_bank_resolve_placeholder(&bank, rnd, ph_sq, sizeof(ph_sq));
    uint32_t s1_dup = mzt_icon_bank_resolve_placeholder(&bank, rnd, ph_sq, sizeof(ph_sq));
    uint32_t s2 = mzt_icon_bank_resolve_placeholder(&bank, rnd, ph_land, sizeof(ph_land));
    bool slots_ok =
        s_bad_len == 0U && s_bad_hdr == 0U &&
        s1 >= (uint32_t)MZT_IMG_PLACEHOLDER_BASE &&
        s1 < (uint32_t)(MZT_IMG_PLACEHOLDER_BASE + MZT_PLACEHOLDER_POOL_SLOTS) &&
        s1_dup == s1 &&
        s2 >= (uint32_t)MZT_IMG_PLACEHOLDER_BASE &&
        s2 < (uint32_t)(MZT_IMG_PLACEHOLDER_BASE + MZT_PLACEHOLDER_POOL_SLOTS) &&
        s2 != s1;
    int img_w = 0, img_h = 0;
    slots_ok = slots_ok &&
        mzt_renderer_get_image(rnd, s1, &img_w, &img_h, NULL) &&
        img_w == 32 && img_h == 32 &&
        mzt_renderer_get_image(rnd, s2, &img_w, &img_h, NULL) &&
        img_w == 32 && img_h == 11;
    mzt_icon_bank_destroy(&bank);
    if (!slots_ok) return false;

    /* 4. Wire contract: artwork-sync hints + palette/1 & placeholder/1 on pending & missing replies/pushes */
    mzt_ipc *ipc = mzt_ipc_create();
    int peer = -1;
    char client[64], actor[64], wire[4096];
    bool ok = false;
    if (!smoke_ipc_identity_attach(ipc, &peer, client, actor)) goto done;

    mzt_art_sync_item items[2];
    memset(items, 0, sizeof(items));
    snprintf(items[0].key, sizeof(items[0].key), "alb_core_1");
    items[0].source = MZT_ART_SRC_LOCAL;
    items[0].priority = MZT_ART_PRIO_VIEWPORT;
    items[0].tier = 256;
    items[0].release_id = "rel_01TEST";
    items[0].prefer_release = true;

    snprintf(items[1].key, sizeof(items[1].key), "trk_core_1");
    items[1].source = MZT_ART_SRC_LOCAL;
    items[1].priority = MZT_ART_PRIO_VIEWPORT;
    items[1].tier = 64;
    items[1].recording_id = "rec_01TEST";
    items[1].prefer_release = false;

    if (!mzt_ipc_artwork_sync(ipc, 120, items, 2U)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"release_id\":\"rel_01TEST\"") == NULL ||
        strstr(wire, "\"prefer_release\":true") == NULL ||
        strstr(wire, "\"recording_id\":\"rec_01TEST\"") == NULL ||
        strstr(wire, "\"prefer_release\":false") == NULL) {
        goto done;
    }

    const char *sync_reply =
        "{\"ok\":true,\"results\":["
        "{\"key\":\"alb_core_1\",\"status\":\"pending\","
        "\"palette\":\"01ffff000000000400\","
        "\"placeholder\":\"29f801070049645643603677054825473965852af30c9604ff\"}"
        "]}";
    if (!smoke_artwork_event(peer, ipc, sync_reply)) goto done;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const mzt_art_entry *e0 = mzt_ipc_artwork_entry(st, "alb_core_1");
    if (e0 == NULL || e0->status != MZT_ART_PENDING ||
        e0->palette_rgb != 0xFFFFFF || e0->placeholder_len != 25U) {
        goto done;
    }

    const char *ready_push =
        "{\"type\":\"artwork-ready\",\"domain\":\"artwork\",\"items\":["
        "{\"key\":\"trk_core_1\",\"status\":\"missing\","
        "\"palette\":\"0587bd2f4017c7034df25a01c001fd005d6dd225c0127c002f2a4704620157001dbb3f1478081f000a\","
        "\"placeholder\":\"200812028088888880888888888888888855\"}"
        "]}";
    if (!smoke_artwork_event(peer, ipc, ready_push)) goto done;
    const mzt_art_entry *e1 = mzt_ipc_artwork_entry(st, "trk_core_1");
    if (e1 == NULL || e1->status != MZT_ART_DEFINITIVE_MISS ||
        e1->avg_rgb != -1 || e1->palette_rgb < 0 || e1->placeholder_len != 18U) {
        goto done;
    }

    /* 4b. avg_rgb sentinel (-1 vs pure black 0), palette/placeholder preservation, and PENDING global invalidation */
    {
        mzt_art_sync_item chk_items[4];
        memset(chk_items, 0, sizeof(chk_items));
        snprintf(chk_items[0].key, sizeof(chk_items[0].key), "art_tmiss_no_rgb");
        chk_items[0].source = MZT_ART_SRC_LOCAL;
        chk_items[0].priority = MZT_ART_PRIO_VIEWPORT;
        chk_items[0].tier = 256;
        chk_items[0].directory = "/music/tm";

        snprintf(chk_items[1].key, sizeof(chk_items[1].key), "art_ready_black");
        chk_items[1].source = MZT_ART_SRC_LOCAL;
        chk_items[1].priority = MZT_ART_PRIO_VIEWPORT;
        chk_items[1].tier = 256;
        chk_items[1].directory = "/music/blk";

        snprintf(chk_items[2].key, sizeof(chk_items[2].key), "art_ready_no_rgb");
        chk_items[2].source = MZT_ART_SRC_LOCAL;
        chk_items[2].priority = MZT_ART_PRIO_VIEWPORT;
        chk_items[2].tier = 256;
        chk_items[2].directory = "/music/nrgb";

        snprintf(chk_items[3].key, sizeof(chk_items[3].key), "art_pend_inv");
        chk_items[3].source = MZT_ART_SRC_LOCAL;
        chk_items[3].priority = MZT_ART_PRIO_VIEWPORT;
        chk_items[3].tier = 256;
        chk_items[3].directory = "/music/pinv";

        if (!mzt_ipc_artwork_sync(ipc, 120, chk_items, 4U)) goto done;
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        const char *chk_reply =
            "{\"ok\":true,\"results\":["
            "{\"key\":\"art_tmiss_no_rgb\",\"status\":\"transient_missing\","
            "\"palette\":\"01ffff000000000400\"},"
            "{\"key\":\"art_ready_black\",\"status\":\"ready\","
            "\"path\":\"/cache/black.jpg\",\"width\":256,\"height\":256,\"tier\":256,"
            "\"opaque\":true,\"avg_rgb\":0},"
            "{\"key\":\"art_ready_no_rgb\",\"status\":\"pending\","
            "\"palette\":\"01ffff000000000400\","
            "\"placeholder\":\"29f801070049645643603677054825473965852af30c9604ff\"},"
            "{\"key\":\"art_pend_inv\",\"status\":\"pending\",\"tier\":256}"
            "]}";
        if (!smoke_artwork_event(peer, ipc, chk_reply)) goto done;

        const mzt_art_entry *e_tm = mzt_ipc_artwork_entry(st, "art_tmiss_no_rgb");
        const mzt_art_entry *e_blk = mzt_ipc_artwork_entry(st, "art_ready_black");
        const mzt_art_entry *e_nrgb = mzt_ipc_artwork_entry(st, "art_ready_no_rgb");
        const mzt_art_entry *e_pi = mzt_ipc_artwork_entry(st, "art_pend_inv");
        if (e_tm == NULL || e_tm->status != MZT_ART_TRANSIENT_MISS ||
            e_tm->avg_rgb != -1 || e_tm->palette_rgb != 0xFFFFFF ||
            e_blk == NULL || e_blk->status != MZT_ART_READY || e_blk->avg_rgb != 0 ||
            e_nrgb == NULL || e_nrgb->status != MZT_ART_PENDING ||
            e_nrgb->avg_rgb != -1 || e_nrgb->palette_rgb != 0xFFFFFF ||
            e_nrgb->placeholder_len != 25U ||
            e_pi == NULL || e_pi->status != MZT_ART_PENDING || e_pi->avg_rgb != -1 ||
            e_pi->requested_tier != 256 || e_pi->pending_since_ms <= 0.0) {
            goto done;
        }

        /* Ready reply with omitted avg_rgb sets avg_rgb=-1 and preserves palette/placeholder. */
        chk_items[2].force_check = true;
        if (!mzt_ipc_artwork_sync(ipc, 120, &chk_items[2], 1U)) goto done;
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        const char *ready_nrgb_reply =
            "{\"ok\":true,\"results\":["
            "{\"key\":\"art_ready_no_rgb\",\"status\":\"ready\","
            "\"path\":\"/cache/norgb.jpg\",\"width\":256,\"height\":256,\"tier\":256,"
            "\"opaque\":true}"
            "]}";
        if (!smoke_artwork_event(peer, ipc, ready_nrgb_reply)) goto done;
        e_nrgb = mzt_ipc_artwork_entry(st, "art_ready_no_rgb");
        if (e_nrgb == NULL || e_nrgb->status != MZT_ART_READY ||
            e_nrgb->avg_rgb != -1 || e_nrgb->palette_rgb != 0xFFFFFF ||
            e_nrgb->placeholder_len != 25U) {
            goto done;
        }

        /* Global cache invalidation resets PENDING entries immediately instead of waiting 15s. */
        e_pi = mzt_ipc_artwork_entry(st, "art_pend_inv");
        if (e_pi == NULL || e_pi->status != MZT_ART_PENDING) goto done;
        double pi_ts = e_pi->pending_since_ms;
        if (mzt_ipc_artwork_needs_recheck(e_pi, pi_ts + 100.0, false)) goto done;
        if (!mzt_ipc_artwork_handle_update(ipc, "", "", true)) goto done;
        e_pi = mzt_ipc_artwork_entry(st, "art_pend_inv");
        if (e_pi == NULL || e_pi->status != MZT_ART_NONE ||
            e_pi->pending_since_ms != 0.0 || e_pi->requested_tier != 0 ||
            !e_pi->needs_recheck ||
            !mzt_ipc_artwork_needs_recheck(e_pi, pi_ts + 100.0, false)) {
            goto done;
        }
    }

    /* 5. artwork-sync dedupe by key, hash stability across PENDING->READY, resident content_id, transient-miss backoff */
    {
        mzt_art_sync_set aset;
        memset(&aset, 0, sizeof(aset));
        mzt_art_sync_item trk_it;
        memset(&trk_it, 0, sizeof(trk_it));
        snprintf(trk_it.key, sizeof(trk_it.key), "local:dirhash1");
        trk_it.source = MZT_ART_SRC_LOCAL;
        trk_it.priority = MZT_ART_PRIO_VIEWPORT;
        trk_it.tier = 64;
        trk_it.file_path = "/music/a/01.flac";
        trk_it.recording_id = "rec_dup";
        trk_it.prefer_release = false;

        mzt_art_sync_item alb_it;
        memset(&alb_it, 0, sizeof(alb_it));
        snprintf(alb_it.key, sizeof(alb_it.key), "local:dirhash1");
        alb_it.source = MZT_ART_SRC_LOCAL;
        alb_it.priority = MZT_ART_PRIO_PREFETCH;
        alb_it.tier = 256;
        alb_it.directory = "/music/a";
        alb_it.release_id = "rel_dup";
        alb_it.prefer_release = true;

        mzt_art_sync_item pref_it;
        memset(&pref_it, 0, sizeof(pref_it));
        snprintf(pref_it.key, sizeof(pref_it.key), "local:prefetch1");
        pref_it.source = MZT_ART_SRC_LOCAL;
        pref_it.priority = MZT_ART_PRIO_PREFETCH;
        pref_it.tier = 256;
        pref_it.directory = "/music/b";

        mzt_art_sync_add(&aset, st, &trk_it, 1000.0, false);
        mzt_art_sync_add(&aset, st, &alb_it, 1000.0, false);
        if (aset.count != 1U || aset.items[0].tier != 256 ||
            aset.items[0].priority != MZT_ART_PRIO_VIEWPORT ||
            !aset.items[0].prefer_release || aset.items[0].resident ||
            aset.items[0].recording_id == NULL || strcmp(aset.items[0].recording_id, "rec_dup") != 0 ||
            aset.items[0].release_id == NULL || strcmp(aset.items[0].release_id, "rel_dup") != 0 ||
            aset.items[0].directory == NULL || strcmp(aset.items[0].directory, "/music/a") != 0) {
            goto done;
        }
        mzt_art_sync_add(&aset, st, &pref_it, 1000.0, false);
        if (aset.count != 2U) goto done;
        uint64_t h_before = mzt_art_sync_hash(&aset, 120);

        if (!mzt_ipc_artwork_apply_result_ex(ipc, "local:dirhash1", "local:dirhash1", "ready", true,
                                             "/tmp/mzt_smoke_art_a.png", 256, 256, "cid_dirhash1",
                                             256, true, 0x112233, 1010.0) ||
            !mzt_ipc_artwork_apply_result_ex(ipc, "local:prefetch1", "local:prefetch1", "ready", true,
                                             "/tmp/mzt_smoke_art_b.png", 256, 256, "cid_prefetch1",
                                             256, true, 0x445566, 1010.0)) {
            goto done;
        }
        mzt_art_sync_set aset2;
        memset(&aset2, 0, sizeof(aset2));
        mzt_art_sync_add(&aset2, st, &trk_it, 1020.0, false);
        mzt_art_sync_add(&aset2, st, &alb_it, 1020.0, false);
        mzt_art_sync_add(&aset2, st, &pref_it, 1020.0, false);
        if (aset2.count != 2U || !aset2.items[0].resident || !aset2.items[1].resident ||
            mzt_art_sync_hash(&aset2, 120) != h_before) {
            goto done;
        }
        if (!mzt_ipc_artwork_sync(ipc, 120, &aset2.items[0], 1U)) goto done;
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (strstr(wire, "\"resident\":true") == NULL ||
            strstr(wire, "\"content_id\":\"cid_dirhash1\"") == NULL) {
            goto done;
        }

        if (!mzt_ipc_artwork_apply_result_ex(ipc, "local:tmiss1", "local:tmiss1", "transient_missing", false,
                                             "", 0, 0, "", 0, false, -1, 1000.0)) {
            goto done;
        }
        mzt_art_sync_item tm_it;
        memset(&tm_it, 0, sizeof(tm_it));
        snprintf(tm_it.key, sizeof(tm_it.key), "local:tmiss1");
        tm_it.source = MZT_ART_SRC_LOCAL;
        tm_it.priority = MZT_ART_PRIO_VIEWPORT;
        tm_it.tier = 256;
        tm_it.directory = "/music/c";

        mzt_art_sync_set aset_tm;
        memset(&aset_tm, 0, sizeof(aset_tm));
        mzt_art_sync_add(&aset_tm, st, &tm_it, 1100.0, false);
        if (aset_tm.count != 0U) goto done;
        mzt_art_sync_add(&aset_tm, st, &tm_it, 6100.0, false);
        if (aset_tm.count != 1U || !aset_tm.items[0].force_check) goto done;
    }

    /* 6. Universal placeholder/1 PlayerBar rendering & Search results leading artwork */
    if (!smoke_artwork_placeholder_and_search(rnd)) goto done;

    /* 7. Cause 1 retry split, Gap 5 PENDING 15s recovery, ref-less extension listing_id, fallback_kind & Tier A telemetry */
    if (!smoke_artwork_retry_pending_refless_fallback(rnd, save_path)) goto done;

    ok = true;
done:
    if (peer >= 0) close(peer);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_wait_decoded(mzt_icon_bank *bank, size_t count) {
    double deadline = mzt_now_ms() + 5000.0;
    do {
        pthread_mutex_lock(&bank->mu);
        bool ready = bank->completed_count >= count;
        pthread_mutex_unlock(&bank->mu);
        if (ready) return true;
        SDL_Delay(1);
    } while (mzt_now_ms() < deadline);
    return false;
}

/* Redundant directory separators give distinct cache keys for one fixture. */
static void smoke_queue_cover(mzt_icon_bank *bank, mzt_renderer *rnd, const char *path,
                              int index, bool critical) {
    char alias[384];
    memset(alias, '/', (size_t)index);
    memcpy(alias + index, path, strlen(path) + 1U);
    (void)mzt_icon_bank_resolve_png_presented_ex(bank, rnd, NULL, alias, alias, "alpha",
                                                 critical, 512, NULL, NULL, NULL);
}

static bool smoke_decode_pressure(mzt_renderer *rnd, const char *base) {
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s.alpha.png", base);
    const int focus = MZT_DECODE_PENDING_LIMIT + 32;
    if (n <= 0 || n + focus + 12 >= 384 || path[0] != '/') return false;
    uint8_t *pixels = malloc(512U * 512U * 4U);
    if (!pixels) return false;
    memset(pixels, 128, 512U * 512U * 4U);
    png_image png = {.version = PNG_IMAGE_VERSION, .width = 512, .height = 512, .format = PNG_FORMAT_RGBA};
    bool wrote = png_image_write_to_file(&png, path, 0, pixels, 0, NULL) != 0;
    png_image_free(&png);
    free(pixels);
    if (!wrote) return false;

    mzt_icon_bank bank;
    mzt_icon_bank_init(&bank);
    mzt_icon_bank_set_sync_decode(&bank, false);
    bool ok = false;
    const size_t ordinary = MZT_DECODE_RESULT_BYTES / (512U * 512U * 4U) - MZT_DECODE_CRITICAL_RESERVE;
    for (int i = 0; i < focus; ++i) smoke_queue_cover(&bank, rnd, path, i, false);
    if (!smoke_wait_decoded(&bank, ordinary)) goto done;
    smoke_queue_cover(&bank, rnd, path, focus, true);
    if (!smoke_wait_decoded(&bank, ordinary + 1U)) goto done;
    pthread_mutex_lock(&bank.mu);
    bool bounded = bank.pending_count <= MZT_DECODE_PENDING_LIMIT &&
                   bank.reserved_count == ordinary + 1U && bank.completed_count == bank.reserved_count &&
                   bank.reserved_bytes == bank.reserved_count * 512U * 512U * 4U &&
                   bank.reserved_bytes <= MZT_DECODE_RESULT_BYTES;
    pthread_mutex_unlock(&bank.mu);
    if (!bounded || !mzt_icon_bank_pump_decoded(&bank, rnd, 1) ||
        bank.covers[0].critical_frame != bank.frame_epoch || bank.cover_hash_live != 1) goto done;

    /* Retain one ordinary decode across reversal, promote its duplicate and
     * withdraw all other consumers, including the previous critical request. */
    mzt_icon_bank_begin_frame(&bank);
    smoke_queue_cover(&bank, rnd, path, 0, false);
    smoke_queue_cover(&bank, rnd, path, 0, true);
    mzt_icon_bank_end_frame(&bank);
    if (!smoke_wait_decoded(&bank, 1) || !mzt_icon_bank_pump_decoded(&bank, rnd, 1) ||
        bank.covers[1].critical_frame != bank.frame_epoch) goto done;
    int w, h;
    uint8_t *replay = mzt_icon_bank_rehydrate_cover_rgba(&bank, bank.covers[1].slot, &w, &h);
    bool alpha = replay && w == 512 && h == 512 && replay[3] == 128;
    free(replay);
    if (!alpha) goto done;

    smoke_queue_cover(&bank, rnd, path, focus + 1, true);
    if (!smoke_wait_decoded(&bank, 1)) goto done;
    mzt_icon_bank_begin_frame(&bank);
    mzt_icon_bank_end_frame(&bank);
    double deadline = mzt_now_ms() + 5000.0;
    while (mzt_icon_bank_has_pending(&bank) && mzt_now_ms() < deadline) SDL_Delay(1);
    if (mzt_icon_bank_has_pending(&bank) || bank.reserved_bytes || bank.reserved_count ||
        mzt_icon_bank_pump_decoded(&bank, rnd, 1)) goto done;

    /* Rebuilding the hash must link each tier exactly once. */
    mzt_icon_bank_set_sync_decode(&bank, true);
    bank.cover_hash_tombstones = MZT_COVER_HASH_CAP / 4 + 1;
    uint32_t small = mzt_icon_bank_resolve_png_presented_ex(&bank, rnd, NULL, path, path, "alpha",
                                                            false, 24, NULL, NULL, NULL);
    if (small != MZT_IMG_COVER_BASE + 2U || bank.cover_cid_next[2] == 2) goto done;
    uint32_t adequate = mzt_icon_bank_find_resident_fallback(&bank, "alpha", NULL, 96, NULL, NULL, NULL);
    if ((adequate != bank.covers[0].slot && adequate != bank.covers[1].slot) ||
        mzt_icon_bank_find_resident_fallback(&bank, "alpha", NULL, 24, NULL, NULL, NULL) != small) goto done;
    const uint8_t other[4] = {255, 0, 0, 255};
    png = (png_image){.version = PNG_IMAGE_VERSION, .width = 1, .height = 1, .format = PNG_FORMAT_RGBA};
    wrote = png_image_write_to_file(&png, path, 0, other, 0, NULL) != 0;
    png_image_free(&png);
    replay = mzt_icon_bank_rehydrate_cover_rgba(&bank, small, &w, &h);
    ok = wrote && !replay && !w && !h;
    free(replay);
done:
    for (int i = 0; i < 3; ++i) {
        if (bank.covers && bank.covers[i].slot) mzt_renderer_drop_image(rnd, bank.covers[i].slot);
    }
    mzt_icon_bank_destroy(&bank);
    (void)remove(path);
    if (!ok) fprintf(stderr, "smoke-layout: cover decode pressure, reversal or alpha replay failed\n");
    return ok;
}

static bool smoke_umber_phase_b_volatile_images(mzt_renderer *rnd, const mzt_theme *th, const char *png_path) {
    if (rnd == NULL || th == NULL || png_path == NULL || png_path[0] == '\0') return false;

    const uint32_t slot_opaque = (uint32_t)MZT_IMG_COVER_MAX - 1U;
    const uint32_t slot_trans = (uint32_t)MZT_IMG_COVER_MAX;
    uint8_t red_px[16 * 16 * 4];
    uint8_t green_px[16 * 16 * 4];
    uint8_t semi_px[16 * 16 * 4];
    for (int i = 0; i < 16 * 16; ++i) {
        red_px[i * 4 + 0] = 220U;
        red_px[i * 4 + 1] = 30U;
        red_px[i * 4 + 2] = 20U;
        red_px[i * 4 + 3] = 255U;

        green_px[i * 4 + 0] = 20U;
        green_px[i * 4 + 1] = 210U;
        green_px[i * 4 + 2] = 40U;
        green_px[i * 4 + 3] = 255U;

        semi_px[i * 4 + 0] = 30U;
        semi_px[i * 4 + 1] = 80U;
        semi_px[i * 4 + 2] = 220U;
        semi_px[i * 4 + 3] = 180U;
    }

    /* 1. Unknown flag bits are rejected cleanly without corrupting slots. */
    if (mzt_renderer_set_image_ex(rnd, slot_opaque, 16, 16, red_px, 1U << 10) ||
        mzt_renderer_set_cover_image_ex(rnd, slot_opaque, 16, 16, red_px, 1ULL, 1U << 10)) {
        fprintf(stderr, "smoke-layout: phase-b failed to reject invalid image flags\n");
        return false;
    }

    /* 2. Volatile cover uploads omit CPU mirrors and honor OPAQUE / TRANSPARENT hints. */
    bool ok = false;
    const uint8_t *mirror = NULL;
    int iw = 0, ih = 0;
    if (!mzt_renderer_set_cover_image_ex(rnd, slot_opaque, 16, 16, red_px, 101ULL,
                                         (uint32_t)UMBER_IMAGE_VOLATILE | (uint32_t)UMBER_IMAGE_OPAQUE) ||
        !mzt_renderer_set_cover_image_ex(rnd, slot_trans, 16, 16, semi_px, 102ULL,
                                         (uint32_t)UMBER_IMAGE_VOLATILE | (uint32_t)UMBER_IMAGE_TRANSPARENT)) {
        fprintf(stderr, "smoke-layout: phase-b volatile cover upload failed\n");
        goto cleanup;
    }
    if (!mzt_renderer_get_image(rnd, slot_opaque, &iw, &ih, NULL) || iw != 16 || ih != 16 ||
        mzt_renderer_get_image(rnd, slot_opaque, &iw, &ih, &mirror) ||
        mzt_renderer_image_was_lost(rnd, slot_opaque) ||
        !mzt_renderer_get_image(rnd, slot_trans, &iw, &ih, NULL) || iw != 16 || ih != 16 ||
        mzt_renderer_get_image(rnd, slot_trans, &iw, &ih, &mirror) ||
        mzt_renderer_image_was_lost(rnd, slot_trans)) {
        fprintf(stderr, "smoke-layout: phase-b volatile cover metadata/mirror check failed\n");
        goto cleanup;
    }

    /* 3. Same-size volatile in-place re-upload updates rendered pixels cleanly on CPU and Vulkan. */
    if (!mzt_renderer_set_cover_image_ex(rnd, slot_opaque, 16, 16, green_px, 103ULL,
                                         (uint32_t)UMBER_IMAGE_VOLATILE | (uint32_t)UMBER_IMAGE_OPAQUE)) {
        fprintf(stderr, "smoke-layout: phase-b volatile in-place re-upload failed\n");
        goto cleanup;
    }
    {
        umber_command cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.kind = UMBER_IMAGE;
        cmd.element = 9001U;
        cmd.x = 0.0f;
        cmd.y = 0.0f;
        cmd.w = 32.0f;
        cmd.h = 32.0f;
        cmd.colour = MZT_RGBA(255, 255, 255, 255);
        cmd.ref = slot_opaque;
        umber_frame fr;
        memset(&fr, 0, sizeof(fr));
        fr.commands = &cmd;
        fr.count = 1U;
        fr.clear = MZT_RGBA(0, 0, 0, 255);
        const uint8_t *fb = NULL;
        int fbw = 0, fbh = 0;
        if (!mzt_renderer_draw_clean(rnd, &fr, true) ||
            !mzt_renderer_captured_rgba(rnd, &fb, &fbw, &fbh) ||
            fb == NULL || fbw < 32 || fbh < 32) {
            fprintf(stderr, "smoke-layout: phase-b volatile draw/capture failed\n");
            goto cleanup;
        }
        const uint8_t *p = fb + ((size_t)16 * (size_t)fbw + 16U) * 4U;
        if (p[0] > 40U || p[1] < 180U || p[2] > 60U) {
            fprintf(stderr, "smoke-layout: phase-b volatile re-upload pixel mismatch (%u,%u,%u,%u)\n",
                    p[0], p[1], p[2], p[3]);
            goto cleanup;
        }
    }

    /* 4. On Vulkan, verify OPAQUE hint culls occluded fills while TRANSPARENT hint keeps them. */
    if (mzt_renderer_is_vulkan_active(rnd) && mzt_renderer_host(rnd) == NULL) {
        umber *vk = mzt_renderer_vk_core(rnd);
        umber_backend *vkb = mzt_renderer_vk_backend(rnd);
        if (vk == NULL || vkb == NULL ||
            !umber_has_image(vk, slot_opaque) || umber_image_was_lost(vk, slot_opaque) ||
            !umber_has_image(vk, slot_trans) || umber_image_was_lost(vk, slot_trans)) {
            fprintf(stderr, "smoke-layout: phase-b vulkan image state check failed\n");
            goto cleanup;
        }
        char vk_why[128] = "";
        umber_target *ot = umber_offscreen_target(vkb, 128, 64, vk_why, sizeof(vk_why));
        if (ot == NULL) {
            fprintf(stderr, "smoke-layout: phase-b offscreen target failed (%s)\n", vk_why);
            goto cleanup;
        }
        umber_command cmds[4];
        memset(cmds, 0, sizeof(cmds));
        cmds[0].kind = UMBER_FILL;
        cmds[0].element = 1U;
        cmds[0].x = 0.0f; cmds[0].y = 0.0f; cmds[0].w = 32.0f; cmds[0].h = 32.0f;
        cmds[0].colour = MZT_RGBA(200, 10, 10, 255);
        cmds[1].kind = UMBER_IMAGE;
        cmds[1].element = 2U;
        cmds[1].x = 0.0f; cmds[1].y = 0.0f; cmds[1].w = 32.0f; cmds[1].h = 32.0f;
        cmds[1].colour = MZT_RGBA(255, 255, 255, 255);
        cmds[1].ref = slot_opaque;
        cmds[2].kind = UMBER_FILL;
        cmds[2].element = 3U;
        cmds[2].x = 48.0f; cmds[2].y = 0.0f; cmds[2].w = 32.0f; cmds[2].h = 32.0f;
        cmds[2].colour = MZT_RGBA(200, 10, 10, 255);
        cmds[3].kind = UMBER_IMAGE;
        cmds[3].element = 4U;
        cmds[3].x = 48.0f; cmds[3].y = 0.0f; cmds[3].w = 32.0f; cmds[3].h = 32.0f;
        cmds[3].colour = MZT_RGBA(255, 255, 255, 255);
        cmds[3].ref = slot_trans;

        umber_frame fr;
        memset(&fr, 0, sizeof(fr));
        fr.commands = cmds;
        fr.count = 4U;
        fr.clear = MZT_RGBA(0, 0, 0, 255);
        umber_record rec;
        memset(&rec, 0, sizeof(rec));
        umber_recording(vk, UMBER_RECORD_KINDS);
        bool drew = umber_draw(vk, ot, &fr, &rec) != 0 && umber_finish(vk, &rec) != 0;
        umber_forget_record(vk, &rec);
        umber_target_close(ot);
        mzt_renderer_sync_studio_recording(rnd);
        if (!drew || rec.kind_instances[UMBER_STAT_FILL] != 1U) {
            fprintf(stderr, "smoke-layout: phase-b vulkan opaque/transparent culling check failed "
                    "(drew=%d fills=%u)\n", drew ? 1 : 0, rec.kind_instances[UMBER_STAT_FILL]);
            goto cleanup;
        }
    }

    /* 5. Static UI icons remain non-volatile with a retained CPU mirror. */
    mirror = NULL;
    if (!mzt_renderer_get_image(rnd, MZT_IMG_NAV_QUEUE, &iw, &ih, &mirror) ||
        mirror == NULL || iw <= 0 || ih <= 0 ||
        mzt_renderer_image_was_lost(rnd, MZT_IMG_NAV_QUEUE)) {
        fprintf(stderr, "smoke-layout: phase-b static icon non-volatile mirror check failed\n");
        goto cleanup;
    }

    /* 6. Cover LRU & placeholder pool detect lost/dropped volatile slots and re-upload cleanly. */
    {
        static const uint8_t ph_sq[25] = {
            0x29U, 0xF8U, 0x01U, 0x07U, 0x00U, 0x49U, 0x64U, 0x56U, 0x43U, 0x60U, 0x36U, 0x77U, 0x05U,
            0x48U, 0x25U, 0x47U, 0x39U, 0x65U, 0x85U, 0x2AU, 0xF3U, 0x0CU, 0x96U, 0x04U, 0xFFU,
        };
        mzt_icon_bank bank;
        mzt_icon_bank_init(&bank);
        mzt_icon_bank_set_sync_decode(&bank, true);

        uint32_t cslot1 = mzt_icon_bank_resolve_png_file_sized(&bank, rnd, th, png_path, 64, NULL, NULL, NULL);
        bool cover_ok = cslot1 >= (uint32_t)MZT_IMG_COVER_BASE && cslot1 <= (uint32_t)MZT_IMG_COVER_MAX &&
                        mzt_renderer_get_image(rnd, cslot1, &iw, &ih, NULL) &&
                        !mzt_renderer_get_image(rnd, cslot1, &iw, &ih, &mirror) &&
                        !mzt_renderer_image_was_lost(rnd, cslot1);
        if (cover_ok) {
            mzt_renderer_drop_image(rnd, cslot1);
            bool dropped = !mzt_renderer_get_image(rnd, cslot1, NULL, NULL, NULL);
            uint32_t cslot2 = mzt_icon_bank_resolve_png_file_sized(&bank, rnd, th, png_path, 64, NULL, NULL, NULL);
            cover_ok = dropped &&
                       cslot2 >= (uint32_t)MZT_IMG_COVER_BASE && cslot2 <= (uint32_t)MZT_IMG_COVER_MAX &&
                       mzt_renderer_get_image(rnd, cslot2, &iw, &ih, NULL) &&
                       !mzt_renderer_get_image(rnd, cslot2, &iw, &ih, &mirror);
            if (cslot2 >= (uint32_t)MZT_IMG_COVER_BASE && cslot2 <= (uint32_t)MZT_IMG_COVER_MAX) {
                mzt_renderer_drop_image(rnd, cslot2);
            }
        }

        uint32_t pslot1 = mzt_icon_bank_resolve_placeholder(&bank, rnd, ph_sq, sizeof(ph_sq));
        int rw = 0, rh = 0;
        uint8_t *rehyd = mzt_icon_bank_rehydrate_cover_rgba(&bank, pslot1, &rw, &rh);
        bool ph_ok = pslot1 >= (uint32_t)MZT_IMG_PLACEHOLDER_BASE && pslot1 <= (uint32_t)MZT_IMG_PLACEHOLDER_MAX &&
                     mzt_renderer_get_image(rnd, pslot1, &iw, &ih, NULL) && iw == 32 && ih == 32 &&
                     !mzt_renderer_get_image(rnd, pslot1, &iw, &ih, &mirror) &&
                     !mzt_renderer_image_was_lost(rnd, pslot1) &&
                     rehyd != NULL && rw == 32 && rh == 32;
        free(rehyd);
        if (ph_ok) {
            mzt_renderer_drop_image(rnd, pslot1);
            bool dropped = !mzt_renderer_get_image(rnd, pslot1, NULL, NULL, NULL);
            uint32_t pslot2 = mzt_icon_bank_resolve_placeholder(&bank, rnd, ph_sq, sizeof(ph_sq));
            ph_ok = dropped && pslot2 == pslot1 &&
                    mzt_renderer_get_image(rnd, pslot2, &iw, &ih, NULL) && iw == 32 && ih == 32 &&
                    !mzt_renderer_get_image(rnd, pslot2, &iw, &ih, &mirror);
            mzt_renderer_drop_image(rnd, pslot2);
        }

        mzt_icon_bank_destroy(&bank);
        if (!cover_ok || !ph_ok) {
            fprintf(stderr, "smoke-layout: phase-b volatile cover/placeholder recovery failed "
                    "(cover_ok=%d ph_ok=%d)\n", cover_ok ? 1 : 0, ph_ok ? 1 : 0);
            goto cleanup;
        }
    }

    ok = smoke_decode_pressure(rnd, png_path);
cleanup:
    mzt_renderer_drop_image(rnd, slot_opaque);
    mzt_renderer_drop_image(rnd, slot_trans);
    return ok;
}

static void smoke_drain_scroll(mzt_ui *ui, double now_ms) {
    for (int i = 1; i <= 30; ++i) (void)mzt_ui_tick(ui, now_ms + (double)i * 16.0);
}

static bool smoke_scroll_curve(mzt_ui *ui, const double *position, double now_ms, double target) {
    double nudge = *position;
    if (!mzt_ui_is_animating(ui) || !(nudge > 0.0 && nudge < target)) return false;
    (void)mzt_ui_tick(ui, now_ms + 20.0);
    double first = *position;
    (void)mzt_ui_tick(ui, now_ms + 40.0);
    double second = *position;
    smoke_drain_scroll(ui, now_ms + 40.0);
    return first > nudge && second > first && second < target &&
           first - nudge > second - first && *position == target && !mzt_ui_is_animating(ui);
}

static bool smoke_wheel_surfaces(mzt_renderer *rnd, mzt_ipc *ipc) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    if (ui == NULL) return false;
    const gishur_box box = {10.0f, 10.0f, 220.0f, 200.0f, gishur_attach_idx_invalid(), 0U};
    const mzt_popup_rect rect = {10.0f, 10.0f, 220.0f, 200.0f, true};
    const char *const names[] = {"Properties", "Add to Playlist", "Queue Diff", "dialog combo", "carousel"};
    SDL_Keymod previous_mod = SDL_GetModState();
    SDL_SetModState(SDL_KMOD_NONE);
    bool ok = true;
    for (size_t i = 0U; i < sizeof(names) / sizeof(names[0]); ++i) {
        mzt_close_all_popups(ui);
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        double *position;
        double *limit;
        if (i == 0U || i == 3U) {
            mzt_dialogs_open(ui, MZT_DLG_TRACK_PROPERTIES, NULL, NULL);
            ui->dlg.card_rect = box;
            if (i == 3U) {
                ui->dlg.combo.open = true;
                ui->dlg.combo.rect = box;
                position = &ui->dlg.combo.scroll_y;
                limit = &ui->dlg.combo.max_scroll;
            } else {
                position = &ui->dlg.scroll_y;
                limit = &ui->dlg.max_scroll;
            }
        } else if (i == 1U) {
            ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
            ui->popup_add_pl_list_rect = rect;
            position = &ui->add_pl_scroll_y;
            limit = &ui->add_pl_max_scroll;
        } else if (i == 2U) {
            ui->active_modal = MZT_MODAL_QUEUE_DIFF;
            ui->popup_diff_list_rect = rect;
            position = &ui->diff_modal_scroll_y;
            limit = &ui->diff_modal_max_scroll;
        } else {
            mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
            mzt_ext_sec_set_scroll_x(ui, 0, 0.0, 600.0);
            if (ui->ext_sec_scroll == NULL || !mzt_ext_carousels_push(ui, 0, &box)) {
                ok = false;
                break;
            }
            position = &ui->ext_sec_scroll[0].x;
            limit = &ui->ext_sec_scroll[0].max;
        }
        *position = 0.0;
        *limit = 600.0;
        bool horizontal = i == 4U;
        send_wheel_ev(ui, ipc, 30.0f, 30.0f, horizontal ? 1.0f : 0.0f, horizontal ? 0.0f : -1.0f);
        bool one_notch = smoke_scroll_curve(ui, position, mzt_now_ms(), 144.0);
        *position = 0.0;
        *limit = 73.0;
        send_wheel_ev(ui, ipc, 30.0f, 30.0f, horizontal ? 1.0f : 0.0f, horizontal ? 0.0f : -1.0f);
        bool upper_bound = smoke_scroll_curve(ui, position, mzt_now_ms(), 73.0);
        send_wheel_ev(ui, ipc, 30.0f, 30.0f, horizontal ? -1.0f : 0.0f, horizontal ? 0.0f : 1.0f);
        smoke_drain_scroll(ui, mzt_now_ms());
        bool lower_bound = *position == 0.0 && !mzt_ui_is_animating(ui);

        *limit = 600.0;
        send_wheel_ev(ui, ipc, 30.0f, 30.0f, horizontal ? 1.0f : 0.0f, horizontal ? 0.0f : -1.0f);
        double before_precise = *position;
        send_wheel_ev(ui, ipc, 30.0f, 30.0f, horizontal ? 0.5f : 0.0f, horizontal ? 0.0f : -0.5f);
        bool precise = fabs(*position - before_precise - 16.0) < 1e-6 && !mzt_ui_is_animating(ui);

        send_wheel_ev(ui, ipc, 30.0f, 30.0f, horizontal ? 1.0f : 0.0f, horizontal ? 0.0f : -1.0f);
        ush_portal_appearance appearance = {
            .initial_read_done = true, .has_reduced_motion = true, .reduced_motion = true,
        };
        mzt_ui_set_portal_appearance(ui, &appearance);
        bool stopped = !mzt_ui_is_animating(ui);
        *position = 0.0;
        send_wheel_ev(ui, ipc, 30.0f, 30.0f, horizontal ? 1.0f : 0.0f, horizontal ? 0.0f : -1.0f);
        bool reduced = *position == 144.0 && !mzt_ui_is_animating(ui);
        appearance.reduced_motion = false;
        mzt_ui_set_portal_appearance(ui, &appearance);
        send_wheel_ev(ui, ipc, 30.0f, 30.0f, horizontal ? 1.0f : 0.0f, horizontal ? 0.0f : -1.0f);
        bool active_before_close = mzt_ui_is_animating(ui);
        if (horizontal) mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        else mzt_close_all_popups(ui);
        bool cancelled = active_before_close && !mzt_ui_is_animating(ui);
        if (!one_notch || !upper_bound || !lower_bound || !precise || !stopped || !reduced || !cancelled) {
            fprintf(stderr, "smoke-layout: wheel %s failed (144=%d upper=%d lower=%d precise=%d stop=%d reduced=%d close=%d)\n",
                    names[i], one_notch, upper_bound, lower_bound, precise, stopped, reduced, cancelled);
            ok = false;
        }
    }
    mzt_ctx_menu_begin(ui, 100.0f, 150.0f);
    for (int i = 0; i < 32; ++i) mzt_ctx_menu_add_item(ui, "Menu action", NULL, 0, i, NULL);
    umber_frame frame = {0};
    if (mzt_ui_build_frame(ui, 640, 360, mzt_ipc_get_state(ipc), rnd, &frame)) {
        const mzt_popup_rect *menu_rect = &ui->ctx_menu.rect;
        const mzt_popup_scroll *scroll = &ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT];
        send_wheel_ev(ui, ipc, menu_rect->x + 10.0f, menu_rect->y + 30.0f, 0.0f, -1.0f);
        bool scrolls = smoke_scroll_curve(ui, &scroll->y, mzt_now_ms(), 144.0);
        bool hits_scrolled_row = ui->ctx_menu.hover_idx == 7;
        ui->ctx_menu.hover_idx = -1;
        send_key_ev(ui, ipc, SDLK_UP, SDL_KMOD_NONE);
        bool keyboard_visible = ui->ctx_menu.hover_idx == 31 && scroll->y >= scroll->max - 4.0;
        if (!scrolls || !hits_scrolled_row || !keyboard_visible) {
            fprintf(stderr, "smoke-layout: overflowing context menu failed (glide=%d hit=%d key=%d)\n",
                    scrolls, hits_scrolled_row, keyboard_visible);
            ok = false;
        }
    } else {
        ok = false;
    }
    mzt_close_all_popups(ui);
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    mzt_ctx_menu_begin(ui, 100.0f, 100.0f);
    ui->files_root_dropdown_open = true;
    ui->popup_files_root_rect = rect;
    ui->files_root_scroll_y = 0.0;
    ui->files_root_max_scroll = 600.0;
    ui->last_list_max_scroll = 600.0;
    ui->files_scroll_y = 37.0;
    ui->ctx_menu.rect = (mzt_popup_rect){100.0f, 100.0f, 120.0f, 100.0f, true};
    mzt_popup_scroll *front = &ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT];
    front->max = 600.0;
    send_wheel_ev(ui, ipc, 30.0f, 30.0f, 0.0f, -1.0f);
    bool blocks_backdrop = front->y == 0.0 && ui->files_root_scroll_y == 0.0 && !mzt_ui_is_animating(ui);
    send_wheel_ev(ui, ipc, 120.0f, 120.0f, 0.0f, -1.0f);
    bool front_scrolls = smoke_scroll_curve(ui, &front->y, mzt_now_ms(), 144.0) && ui->files_root_scroll_y == 0.0;
    mzt_ctx_menu_close(ui);
    send_wheel_ev(ui, ipc, 30.0f, 30.0f, 0.0f, -1.0f);
    bool root_scrolls = smoke_scroll_curve(ui, &ui->files_root_scroll_y, mzt_now_ms(), 144.0);
    if (!blocks_backdrop || !front_scrolls || !root_scrolls || ui->files_scroll_y != 37.0) {
        fprintf(stderr, "smoke-layout: stacked wheel routing failed (backdrop=%d top=%d root=%d)\n",
                blocks_backdrop, front_scrolls, root_scrolls);
        ok = false;
    }
    SDL_SetModState(previous_mod);
    mzt_ui_destroy(ui);
    if (ok) printf("smoke-layout: wheel surfaces 7/7, 144 px glide, clamps, precision, reduced motion and stacked routing OK\n");
    return ok;
}

static bool smoke_player_keyboard(mzt_renderer *rnd) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    umber_frame frame;
    if (!ui || !ipc) goto done;
    mzt_ipc_load_demo_fixture(ipc);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) goto done;
    mzt_sel_set_range(ui, 3, 5);
    int row = ui->focused_row;
    int current = st->current_index;
    bool playing = st->is_playing;
    double elapsed = st->elapsed_sec;
    if (!smoke_rs_key(ui, ipc, SDLK_TAB, 0) || ui->player_focus != ID_BTN_PREV ||
        !smoke_rs_key(ui, ipc, SDLK_TAB, 0) || ui->player_focus != ID_BTN_PLAY ||
        !smoke_rs_key(ui, ipc, SDLK_SPACE, 0) || st->is_playing == playing ||
        !smoke_rs_key(ui, ipc, SDLK_TAB, 0) || ui->player_focus != ID_BTN_NEXT ||
        !smoke_rs_key(ui, ipc, SDLK_TAB, 0) || ui->player_focus != ID_SEEK_TRACK ||
        !smoke_rs_key(ui, ipc, SDLK_RIGHT, 0) || fabs(st->elapsed_sec - elapsed - 5.0) > 0.001 ||
        !smoke_rs_key(ui, ipc, SDLK_TAB, SDL_KMOD_SHIFT) || ui->player_focus != ID_BTN_NEXT ||
        !smoke_rs_key(ui, ipc, SDLK_ESCAPE, 0) || ui->player_focus ||
        st->current_index != current || ui->focused_row != row || ui->selected_row_count != 3) goto done;
    ok = true;
done:
    if (!ok) fprintf(stderr, "smoke-layout: player keyboard traversal failed\n");
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_overlay_containment(mzt_renderer *rnd, int width, int height) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "fixture";
    umber_frame frame;
    if (ui == NULL || ipc == NULL) goto done;
    mzt_ipc_load_demo_fixture(ipc);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    mzt_sel_set_range(ui, 1, 3);
    (void)ush_selection_click(ui->rs_queue_sel, 2U, (size_t)st->queue_total, USH_MOD_NONE);
    ui->queue_scroll_y = 21.0;
    ui->library_scroll_y = 37.0;
    ui->rs_queue_scroll_y = 11.0;
    int current = st->current_index;
    int total = st->queue_total;
    bool playing = st->is_playing;
    uint32_t repeat = ui->repeat_select.selected_index;

    const mzt_modal_kind modals[] = {MZT_MODAL_ABOUT, MZT_MODAL_ART_RES, MZT_MODAL_ADD_TO_PLAYLIST,
        MZT_MODAL_QUEUE_DIFF, MZT_MODAL_HISTORY_STATS, MZT_MODAL_CUSTOMIZE_TABS, MZT_MODAL_EXT_CUSTOMIZE_TABS,
        MZT_MODAL_EXT_CUSTOMIZE_SHELVES, MZT_MODAL_SCROBBLING, MZT_MODAL_TEXT_PROMPT, MZT_MODAL_SKIN_PICKER};
    for (size_t i = 0; i < sizeof(modals) / sizeof(modals[0]) + 5U; ++i) {
        step = "overlay keyboard, pointer, scroll and hover";
        mzt_close_all_popups(ui);
        if (i < sizeof(modals) / sizeof(modals[0])) ui->active_modal = modals[i];
        else switch (i - sizeof(modals) / sizeof(modals[0])) {
        case 0: mzt_dialogs_open(ui, MZT_DLG_COLUMN_OPTIONS, ipc, NULL); break;
        case 1: mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, NULL); break;
        case 2: mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, NULL); break;
        case 3: ui->group_by_dropdown_open = true; break;
        case 4: mzt_ctx_menu_begin(ui, 12.0f, 40.0f); break;
        default: break;
        }
        if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
        float x = ui->last_list_viewport_h > 0.0f ? ui->list_sb.last_vp.x + ui->list_sb.last_vp.w - 3.0f : 5.0f;
        float y = ui->list_sb.last_vp.y + 10.0f;
        send_mouse_move_ev(ui, ipc, x, y, SDL_BUTTON_LMASK);
        send_wheel_ev(ui, ipc, x, y, 0.0f, -1.0f);
        (void)mzt_ui_handle_wheel(ui, x, y, -1.0f, true, true, ipc);
        send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
        send_key_ev(ui, ipc, SDLK_DELETE, SDL_KMOD_NONE);
        send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_NONE);
        send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
        send_key_ev(ui, ipc, SDLK_R, SDL_KMOD_NONE);
        send_key_ev(ui, ipc, SDLK_2, SDL_KMOD_NONE);
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_RIGHT, x, y, 1U);
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_RIGHT, x, y, 1U);
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, 2.0f, y, 1U);
        send_mouse_move_ev(ui, ipc, x, y + 100.0f, SDL_BUTTON_LMASK);
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, x, y + 100.0f, 1U);
        if (ui->view != MZT_VIEW_QUEUE || ui->selected_row != 3 || ui->focused_row != 3 ||
            ui->selected_row_count != 3 || ui->queue_scroll_y != 21.0 || ui->library_scroll_y != 37.0 ||
            ui->rs_queue_scroll_y != 11.0 || !ush_selection_contains(ui->rs_queue_sel, 2U) ||
            ui->list_sb.dragging || ui->list_sb.hovered || ui->row_drag_armed ||
            st->queue_total != total || st->current_index != current || st->is_playing != playing ||
            ui->repeat_select.selected_index != repeat) {
            fprintf(stderr, "overlay %zu: view=%d selected=%d focus=%d count=%d scroll=%.1f/%.1f/%.1f "
                            "sidebar=%zu drag=%d hover=%d armed=%d track=%d total=%d playing=%d repeat=%u\n",
                    i, ui->view, ui->selected_row, ui->focused_row, ui->selected_row_count,
                    ui->queue_scroll_y, ui->library_scroll_y, ui->rs_queue_scroll_y,
                    ush_selection_count(ui->rs_queue_sel), ui->list_sb.dragging, ui->list_sb.hovered,
                    ui->row_drag_armed, st->current_index, st->queue_total, st->is_playing,
                    ui->repeat_select.selected_index);
            goto done;
        }
        mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
        mzt_close_all_popups(ui);
        (void)mzt_sync_overlays(ui, NULL);
    }

    step = "focus restoration through nested Escape";
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    (void)p6_text_input_set_text(&ui->search_input, "retained query");
    p6_text_input_set_focused(&ui->search_input, true, 1U);
    send_key_ev(ui, ipc, SDLK_COMMA, SDL_KMOD_CTRL);
    if (ui->active_sheet != MZT_SHEET_SETTINGS || mzt_active_text_input(ui, NULL, NULL) != NULL) goto done;
    send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_CTRL);
    if (!ui->hub.searching) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->active_sheet != MZT_SHEET_SETTINGS || ui->hub.searching) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (mzt_active_text_input(ui, NULL, NULL) != &ui->search_input ||
        strcmp(p6_text_input_text(&ui->search_input), "retained query") != 0 ||
        ush_overlay_stack_count(ui->overlays) != 0U) goto done;
    mzt_dialogs_open(ui, MZT_DLG_COLUMN_OPTIONS, ipc, NULL);
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->dlg.active != MZT_DLG_NONE ||
        mzt_active_text_input(ui, NULL, NULL) != &ui->search_input) goto done;
    ok = true;
done:
    if (!ok) fprintf(stderr, "smoke-layout: overlay containment failed (%s)\n", step);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_search_selection(void) {
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(NULL);
    mzt_ipc *ipc = mzt_ipc_create();
    char wire[8192];
    bool ok = false;
    const char *step = "fixture";
    if (!ui || !ipc || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    pair[0] = -1;
    int peer = pair[1];
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "hello"), "\"ok\":true,\"protocol_version\":2")) goto done;
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    mzt_ui_set_search_query(ui, "track");
    if (!mzt_ipc_search_v2(ipc, "track", false, 0, 200)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "search-query"),
                     "\"ok\":true,\"query_id\":17,\"results\":[{\"path\":\"/b\"},{\"path\":\"/a\"},{\"path\":\"/b\"}]")) goto done;
    const char *added = "\"ok\":true,\"added\":3,\"occurrence_ids\":[\"new-z\",\"new-a\",\"new-b\"]";
    for (int focus = 0; focus < 2; ++focus) {
        step = "ordered selection and delayed reply";
        p6_text_input_set_focused(&ui->search_input, focus != 0, SDL_GetTicks());
        send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
        send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        uint64_t append = smoke_command_id(wire, "queue-append");
        if (!append || !strstr(wire, "\"paths\":[\"/b\",\"/a\",\"/b\"]") || ui->selected_row_count != 3 ||
            ui->dlg.active || smoke_command_id(wire, "queue-jump") || smoke_command_id(wire, "play-file")) goto done;
        send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
        if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) || !smoke_reply(peer, ipc, append, added)) goto done;
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        uint64_t jump = smoke_command_id(wire, "queue-jump");
        if (!jump || !strstr(wire, "\"args\":{\"occurrence\":\"new-z\"}")) goto done;
        send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
        if (!smoke_reply(peer, ipc, append, added) || !smoke_reply(peer, ipc, jump, "\"ok\":true")) goto done;
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (smoke_command_id(wire, "queue-append") || smoke_command_id(wire, "queue-jump")) goto done;

        step = "append only, rejected and incomplete acknowledgements";
        const char *replies[] = {added, "\"ok\":false,\"error\":\"Rejected selection\"",
                                 "\"ok\":true,\"added\":2,\"occurrence_ids\":[\"a\",\"b\"]",
                                 "\"ok\":true,\"added\":3,\"occurrence_ids\":[\"a\",\"a\",\"b\"]"};
        for (size_t i = 0; i < sizeof(replies) / sizeof(replies[0]); ++i) {
            send_key_ev(ui, ipc, SDLK_KP_ENTER, i ? SDL_KMOD_ALT : SDL_KMOD_NONE);
            (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
            if (!strstr(wire, "\"paths\":[\"/b\",\"/a\",\"/b\"]") ||
                !smoke_reply(peer, ipc, smoke_command_id(wire, "queue-append"), replies[i])) goto done;
            (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
            if (smoke_command_id(wire, "queue-jump")) goto done;
        }
    }
    step = "stale and rejected replacement queries";
    if (!mzt_ipc_search_v2(ipc, "older", false, 0, 200)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t older = smoke_command_id(wire, "search-query");
    if (!mzt_ipc_search_v2(ipc, "track", false, 0, 200)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t current = smoke_command_id(wire, "search-query");
    if (!smoke_reply(peer, ipc, older, "\"ok\":true,\"results\":[{\"path\":\"/late\"}]") ||
        !mzt_ipc_get_state(ipc)->search_pending) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
    if (!smoke_reply(peer, ipc, current, "\"ok\":false,\"error\":\"Search failed\"")) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;

    step = "composition, pending query and cancellation";
    SDL_Event edit = {.edit = {.type = SDL_EVENT_TEXT_EDITING, .text = "x", .length = 1}};
    (void)mzt_ui_handle_event(ui, &edit, ipc, NULL);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
    if (!ui->search_input.preedit_len || smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_text_ev(ui, ipc, "x");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t query = smoke_command_id(wire, "search-query");
    if (!query || smoke_command_id(wire, "queue-append")) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_ALT);
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (!smoke_reply(peer, ipc, query, "\"ok\":true,\"results\":[{\"path\":\"/late\"}]")) goto done;
    ok = !mzt_ipc_get_state(ipc)->search_hit_count && !smoke_peer_drain(peer, ipc, wire, sizeof(wire));
done:
    if (!ok) fprintf(stderr, "smoke-layout: Search selection failed (%s)\n", step);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_menu_bindings_and_playlist_sort(mzt_renderer *rnd) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    umber_frame frame;
    bool ok = false;
    if (!ui || !ipc) goto done;
    mzt_ui_set_demo_mode(ui, true);
    mzt_keybinds_init_defaults(&ui->kb);
    mzt_ipc_load_demo_fixture(ipc);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    mzt_key_seq key;
    if (!mzt_kb_parse_seq("Ctrl+9", &key)) goto done;
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_playlists", &key, 1);
    for (int compact = 0; compact < 2; ++compact) {
        ui->menu_compact_menu = ui->compact_menu_open = compact != 0;
        ui->open_menu_idx = 3;
        if (!mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
            !smoke_frame_has_text(&frame, ID_MENU_STRIP, "Ctrl+9") ||
            smoke_frame_has_text(&frame, ID_MENU_STRIP, "Ctrl+N")) goto done;
        mzt_close_all_popups(ui);
    }
    send_key_ev(ui, ipc, SDLK_9, SDL_KMOD_CTRL);
    if (ui->view != MZT_VIEW_PLAYLISTS) goto done;
    mzt_ui_select_playlist(ui, st, 0, NULL);
    ui->playlist_items_focused = true;
    if (!mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) || ui->last_table_total_rows < 3) goto done;
    mzt_sel_set_range(ui, 0, 1);
    const uint32_t shuffle = ui->shuffle_select.selected_index;
    send_key_ev(ui, ipc, SDLK_S, SDL_KMOD_NONE);
    if (ui->playlist_sort != MZT_PL_NEWEST || ui->focused_row != ui->last_table_total_rows - 2 ||
        !mzt_sel_contains(ui, ui->last_table_total_rows - 1) || ui->selected_row_count != 2) goto done;
    send_key_ev(ui, ipc, SDLK_S, SDL_KMOD_NONE);
    if (ui->playlist_sort != MZT_PL_OLDEST || ui->focused_row != 1) goto done;
    send_key_ev(ui, ipc, SDLK_S, SDL_KMOD_NONE);
    if (ui->playlist_sort != MZT_PL_SAVED || ui->shuffle_select.selected_index != shuffle) goto done;
    send_key_ev(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_S, SDL_KMOD_NONE);
    ok = ui->shuffle_select.selected_index != shuffle;

done:
    if (!ok) fprintf(stderr, "smoke-layout: menu bindings or playlist sort ownership failed\n");
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_page_navigation(mzt_renderer *rnd) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    if (!ui || !ipc) goto done;
    mzt_ui_set_demo_mode(ui, true);
    mzt_keybinds_init_defaults(&ui->kb);
    mzt_ipc_load_demo_fixture(ipc);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    for (int pitch = 32; pitch <= 44; pitch += 12) {
        ui->layout.queue_row_height = pitch;
        umber_frame frame;
        gishur_box vp;
        if (!mzt_ui_build_frame(ui, 1280, 480, st, rnd, &frame) ||
            !mzt_ui_find_node_box(ui, ID_LIST_VIEWPORT, &vp)) goto done;
        int step = (int)vp.height / pitch - 1;
        if (step < 1 || step >= ui->last_table_total_rows) goto done;
        mzt_sel_set_single(ui, 0);
        send_key_ev(ui, ipc, SDLK_PAGEDOWN, SDL_KMOD_NONE);
        if (ui->focused_row != step || ui->selected_row_count != 1) goto done;
        send_key_ev(ui, ipc, SDLK_PAGEUP, SDL_KMOD_LSHIFT);
        if (ui->focused_row != 0 || ui->selection_anchor_row != step ||
            ui->selected_row_count != step + 1) goto done;
        send_key_ev(ui, ipc, SDLK_END, SDL_KMOD_NONE);
        send_key_ev(ui, ipc, SDLK_PAGEDOWN, SDL_KMOD_NONE);
        if (ui->focused_row != ui->last_table_total_rows - 1 ||
            fabs(ui->queue_scroll_y - (ui->last_table_total_rows * pitch - (double)vp.height)) > 0.01) goto done;
    }
    ok = true;
done:
    if (!ok) fprintf(stderr, "smoke-layout: measured queue paging failed\n");
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_command_dispatch(mzt_renderer *rnd, int width, int height) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    umber_frame frame;
    bool ok = false;
    const char *step = "demo fixture";
    if (!ui || !ipc) goto done;
    mzt_ui_set_demo_mode(ui, true);
    mzt_keybinds_init_defaults(&ui->kb);
    mzt_ipc_load_demo_fixture(ipc);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || st->queue_count < 5) goto done;
    size_t initial = st->queue_count;
    bool playing = st->is_playing;
    int current = st->current_index;
    mzt_sel_set_single(ui, 4);
    step = "retired queue presets and aliases";
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_QUEUE, "remove_selected");
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_QUEUE, "play_selected");
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_down");
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_QUEUE, "page_down");
    const SDL_Keycode retired[] = {SDLK_D, SDLK_DELETE, SDLK_BACKSPACE, SDLK_RETURN, SDLK_KP_ENTER,
                                   SDLK_SPACE, SDLK_DOWN, SDLK_PAGEDOWN, SDLK_J};
    for (size_t i = 0; i < sizeof(retired) / sizeof(retired[0]); ++i)
        send_key_ev(ui, ipc, retired[i], SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_DELETE, SDL_KMOD_SHIFT);
    if (st->queue_count != initial || st->current_index != current || st->is_playing != playing ||
        ui->focused_row != 4) goto done;
    step = "reassigned Delete, custom removal";
    mzt_key_seq seq;
    if (!mzt_kb_parse_seq("Del", &seq)) goto done;
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_down", &seq, 1);
    send_key_ev(ui, ipc, SDLK_DELETE, SDL_KMOD_NONE);
    if (st->queue_count != initial || ui->focused_row != 5) goto done;
    if (!mzt_kb_parse_seq("Ctrl+X", &seq)) goto done;
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_QUEUE, "remove_selected", &seq, 1);
    send_key_ev(ui, ipc, SDLK_X, SDL_KMOD_LCTRL);
    if (st->queue_count != initial - 1) goto done;

    step = "panel command priority, text and composition";
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_QUEUE, "escape", &seq, 1);
    if (!mzt_kb_parse_seq("Ctrl+J", &seq)) goto done;
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_QUEUE, "search_next", &seq, 1);
    if (!mzt_kb_parse_seq("Return", &seq)) goto done;
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_QUEUE, "search_previous", &seq, 1);
    send_key_ev(ui, ipc, SDLK_SLASH, SDL_KMOD_NONE);
    send_text_ev(ui, ipc, "a");
    int before = ui->psb_match_cursor;
    if (!ui->psb_input.focused || ui->psb_match_count < 3) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_G, SDL_KMOD_CTRL);
    send_key_ev(ui, ipc, SDLK_N, SDL_KMOD_ALT);
    if (!ui->psb_open || ui->psb_match_cursor != before) goto done;
    send_key_ev(ui, ipc, SDLK_J, SDL_KMOD_CTRL);
    if (ui->psb_match_cursor == before) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (ui->psb_match_cursor != before) goto done;
    if (!mzt_kb_parse_seq("X", &seq)) goto done;
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_QUEUE, "search_next", &seq, 1);
    send_key_ev(ui, ipc, SDLK_X, SDL_KMOD_NONE);
    if (ui->psb_match_cursor != before) goto done;
    send_text_ev(ui, ipc, "x");
    if (strcmp(p6_text_input_text(&ui->psb_input), "ax")) goto done;
    const SDL_Event edit = {.edit = {.type = SDL_EVENT_TEXT_EDITING, .text = "字", .length = 1}};
    (void)mzt_ui_handle_event(ui, &edit, ipc, NULL);
    send_key_ev(ui, ipc, SDLK_X, SDL_KMOD_CTRL);
    if (!ui->psb_open || !ui->psb_input.preedit_len) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_X, SDL_KMOD_CTRL);
    if (ui->psb_open || st->queue_count != initial - 1) goto done;

    step = "sibling scope fallback";
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_history");
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_QUEUE, "search");
    send_key_ev(ui, ipc, SDLK_6, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_SLASH, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_CTRL);
    if (ui->psb_open || ui->view != MZT_VIEW_QUEUE) goto done;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_LIBRARY, "add_to_queue");
    playing = st->is_playing;
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    if (playing != st->is_playing) goto done;
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    mzt_kb_set_profile(&ui->kb, MZT_KB_SCOPE_EXPLORER, "dired");
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_EXPLORER, "add_to_queue");
    uint32_t shuffle = ui->shuffle_select.selected_index;
    send_key_ev(ui, ipc, SDLK_S, SDL_KMOD_NONE);
    if (ui->shuffle_select.selected_index != shuffle) goto done;

    step = "focused Search commands and editor";
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    mzt_ui_set_search_query(ui, "a");
    p6_text_input_set_focused(&ui->search_input, true, SDL_GetTicks());
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || ui->last_table_total_rows < 2) goto done;
    size_t caret = ui->search_input.caret;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    if (ui->selected_row_count != ui->last_table_total_rows || p6_text_input_has_selection(&ui->search_input)) goto done;
    send_key_ev(ui, ipc, SDLK_HOME, SDL_KMOD_NONE);
    if (ui->focused_row != 0 || ui->search_input.caret != caret) goto done;
    send_key_ev(ui, ipc, SDLK_END, SDL_KMOD_NONE);
    if (ui->focused_row != ui->last_table_total_rows - 1 || ui->search_input.caret != caret) goto done;
    (void)mzt_ui_handle_event(ui, &edit, ipc, NULL);
    send_key_ev(ui, ipc, SDLK_HOME, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    if (ui->focused_row != ui->last_table_total_rows - 1 || ui->selected_row_count != 1 ||
        !ui->search_input.preedit_len) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    send_text_ev(ui, ipc, "a");
    send_key_ev(ui, ipc, SDLK_BACKSPACE, SDL_KMOD_NONE);
    ok = !strcmp(p6_text_input_text(&ui->search_input), "a") && ui->search_input.focused;
done:
    if (!ok) fprintf(stderr, "smoke-layout: keyboard dispatch failed (%s)\n", step);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_files_pages(void) {
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(NULL);
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    char wire[8192];
    const char *step = "connection";
    if (!ui || !ipc || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    pair[0] = -1;
    int peer = pair[1];
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}")) goto done;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    mzt_keybinds_init_defaults(&ui->kb);
    mzt_kb_set_profile(&ui->kb, MZT_KB_SCOPE_EXPLORER, "vim");
    ui->files_freeroam = true;
    cat_copy(ui->files_current_path, sizeof(ui->files_current_path), "/test");
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_UNSUPPORTED_FILES, ipc, NULL)) goto done;
    step = "short first page";
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"show_unsupported\":true") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "files-list"),
            "\"ok\":true,\"mode\":\"system\",\"directory\":\"/test\",\"page_entries\":true,\"listing_key\":\"a\","
            "\"offset\":0,\"total_count\":3,\"has_more\":true,\"directories\":[{\"path\":\"/test/folder\"}],"
            "\"tracks\":[],\"unsupported_files\":[{\"path\":\"/test/b.txt\",\"size\":8}]") || st->files_loaded) goto done;
    step = "failure and retry";
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"offset\":2") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "files-list"), "\"ok\":false,\"error\":\"try again\"") ||
        !mzt_ipc_retry_read(ipc, MZT_READ_SCOPE_FILES) || mzt_ipc_retry_read(ipc, MZT_READ_SCOPE_FILES)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"offset\":2") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "files-list"),
            "\"ok\":true,\"mode\":\"system\",\"directory\":\"/test\",\"page_entries\":true,\"listing_key\":\"a\","
            "\"offset\":2,\"total_count\":3,\"has_more\":false,\"directories\":[],\"unsupported_files\":[],"
            "\"tracks\":[{\"path\":\"/test/a.flac\"}]")) goto done;
    step = "global sort and audio-only selection";
    mzt_refresh_files_entries_live(ui, st);
    if (!st->files_loaded || ui->files_entry_count != 3 || !ui->files_entries[0].is_dir ||
        !ui->files_entries[1].is_audio || strcmp(ui->files_entries[2].name, "b.txt") ||
        ui->files_entries[2].is_audio || ui->files_entries[2].size_bytes != 8) goto done;
    mzt_sel_set_single(ui, 2);
    send_key_ev(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_Q, SDL_KMOD_NONE);
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    mzt_sel_set_range(ui, 0, 2);
    send_key_ev(ui, ipc, SDLK_Q, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    ok = strstr(wire, "\"paths\":[\"/test/a.flac\"]") && !strstr(wire, "b.txt");
done:
    if (!ok) fprintf(stderr, "smoke-layout: Files paging failed (%s)\n", step);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_file_commands(const mzt_paths *paths) {
    char dir[384], file[512];
    int n = snprintf(dir, sizeof(dir), "%s/umber/locate-XXXXXX", paths->cache_dir);
    if (n < 0 || (size_t)n >= sizeof(dir) || !mkdtemp(dir)) return false;
    snprintf(file, sizeof(file), "%s/local #1.flac", dir);
    int fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0600);
    mzt_ui *ui = mzt_ui_create(NULL);
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "fixture";
    if (fd < 0 || !ui || !ipc) goto done;
    mzt_ui_set_demo_mode(ui, true);
    mzt_ipc_load_demo_fixture(ipc);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!st->queue_count) goto done;
    mzt_track *tr = &st->queue_items[0];
    *tr = (mzt_track){.index = 0, .occurrence_id = "local-test"};
    cat_copy(tr->path, sizeof(tr->path), file);

    step = "unbound file commands and panel search";
    mzt_keybinds_init_defaults(&ui->kb);
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    const char *profiles[] = {"vim", "dired", "dired_hjkl"};
    for (size_t i = 0; i < sizeof(profiles) / sizeof(profiles[0]); ++i) {
        mzt_kb_set_profile(&ui->kb, MZT_KB_SCOPE_EXPLORER, profiles[i]);
        send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_NONE);
        if (ui->psb_open) goto done;
        const SDL_Keycode search[] = {SDLK_SLASH, SDLK_F, SDLK_S};
        for (size_t k = 0; k < sizeof(search) / sizeof(search[0]); ++k) {
            send_key_ev(ui, ipc, search[k], k ? SDL_KMOD_CTRL : SDL_KMOD_NONE);
            if (!ui->psb_open || ui->psb_target != MZT_PSB_FILES) goto done;
            mzt_psb_close(ui, NULL);
        }
    }
    mzt_key_seq seq;
    if (!mzt_kb_parse_seq("F", &seq)) goto done;
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_EXPLORER, "find_file", &seq, 1);
    send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_NONE);
    if (!ui->psb_open) goto done;
    mzt_psb_close(ui, NULL);
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_EXPLORER, "show_in_file_manager", &seq, 1);
    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_EXPLORER, "find_file");
    mzt_kb_match_result match = mzt_kb_match(&ui->kb, MZT_KB_SCOPE_EXPLORER, SDLK_F, SDL_KMOD_NONE, 1.0);
    if (!match.action_id || strcmp(match.action_id, "show_in_file_manager")) goto done;

    step = "explicit Queue binding selects only an available local file";
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    mzt_sel_set_single(ui, 0);
    if (mzt_kb_match(&ui->kb, MZT_KB_SCOPE_QUEUE, SDLK_F, SDL_KMOD_NONE, 1.0).consumed) goto done;
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_QUEUE, "find_file", &seq, 1);
    cat_copy(tr->ext_id, sizeof(tr->ext_id), "service");
    send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_NONE);
    if (ui->view != MZT_VIEW_QUEUE) goto done;
    tr->ext_id[0] = '\0';
    send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_NONE);
    if (ui->view != MZT_VIEW_FILES || ui->selected_row != 0 || ui->files_entry_count != 1 ||
        strcmp(ui->files_entries[0].full_path, file)) goto done;
    if (unlink(file) != 0) goto done;
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    mzt_sel_set_single(ui, 0);
    send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_NONE);
    ok = ui->view == MZT_VIEW_QUEUE;
done:
    if (!ok) fprintf(stderr, "smoke-layout: file commands failed (%s)\n", step);
    if (fd >= 0) {
        close(fd);
        (void)unlink(file);
    }
    (void)rmdir(dir);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_browse_history(mzt_renderer *rnd, int width, int height) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "extension fixture";
    umber_frame frame;
    if (ui == NULL || ipc == NULL) goto done;
    mzt_ipc_load_demo_fixture(ipc);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ext_visit_destination(ui, ipc, st, "extension-a", 2, "explore", false);
    ui->ext_scroll_y = 48.0;
    mzt_ext_visit_search(ui, ipc, st, "acoustic jazz");
    ui->ext_scroll_y = 95.0;
    mzt_ext_item detail = {.key = "album-a", .service = "fixture", .item_type = "album", .kind = "release"};
    mzt_ext_visit_detail(ui, ipc, st, &detail);
    ui->ext_scroll_y = 123.0;

    step = "Escape consumes one catalogue layer and preserves Forward";
    ui->ext_acct_popover_open = true;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->ext_acct_popover_open || ui->ext_nav_count != 1) goto done;
    p6_text_input_set_focused(&ui->ext_search_input, true, 1U);
    const SDL_Event edit = {.edit = {.type = SDL_EVENT_TEXT_EDITING, .text = "字", .length = 1}};
    (void)mzt_ui_handle_event(ui, &edit, ipc, NULL);
    if (!ui->ext_search_input.preedit_len) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (!ui->ext_search_input.focused || ui->ext_search_input.preedit_len || ui->ext_nav_count != 1) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->ext_search_input.focused || ui->ext_nav_count != 1) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    const SDL_Event repeat = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_ESCAPE, .repeat = true}};
    (void)mzt_ui_handle_event(ui, &repeat, ipc, NULL);
    if (ui->ext_scroll_y != 95.0 || ui->ext_nav_count != 0) goto done;
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_LALT);
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->view != MZT_VIEW_EXTENSIONS || ui->ext_scroll_y != 48.0) goto done;
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_RALT);
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_LALT);
    if (ui->ext_scroll_y != 123.0 || ui->ext_nav_count != 1) goto done;

    step = "return to each extension and navigate a single visit";
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    mzt_ext_visit_destination(ui, ipc, st, "extension-b", 0, "home", true);
    ui->ext_scroll_y = 66.0;
    mzt_ext_visit_destination(ui, ipc, st, "extension-a", 0, "home", true);
    if (ui->ext_scroll_y != 123.0 || ui->ext_subtab != 2 || ui->ext_nav_count != 1 ||
        strcmp(ui->ext_nav_stack[0].key, "album-a") != 0) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_X1, 0.0f, 0.0f, 1U);
    send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_X1, 0.0f, 0.0f, 1U);
    if (ui->ext_scroll_y != 95.0 || ui->ext_nav_count != 0 ||
        strcmp(ui->ext_active_dest, "explore") != 0 ||
        strcmp(p6_text_input_text(&ui->ext_search_input), "acoustic jazz") != 0) goto done;
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_ALT);
    if (ui->ext_scroll_y != 48.0 || p6_text_input_text(&ui->ext_search_input)[0] != '\0') goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_X2, 0.0f, 0.0f, 1U);
    send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_X2, 0.0f, 0.0f, 1U);
    if (ui->ext_scroll_y != 95.0 || ui->ext_nav_count != 0) goto done;
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_ALT);
    if (ui->ext_scroll_y != 123.0 || ui->ext_nav_count != 1) goto done;
    mzt_ext_visit_destination(ui, ipc, st, "extension-b", 0, "home", true);
    if (ui->ext_scroll_y != 66.0 || p6_text_input_text(&ui->ext_search_input)[0] != '\0') goto done;

    step = "Files directory and selected paths restored";
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    mzt_keybinds_init_defaults(&ui->kb);
    cat_copy(ui->files_current_path, sizeof(ui->files_current_path), "Library/music");
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || ui->files_entry_count < 2) goto done;
    char directory[PATH_MAX];
    cat_copy(directory, sizeof(directory), ui->files_entries[1].full_path);
    mzt_sel_set_range(ui, 0, 1);
    ui->files_scroll_y = 27.0;
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_NONE);
    if (strcmp(ui->files_current_path, directory) != 0 || ui->files_entry_count == 0) goto done;
    mzt_sel_set_single(ui, 0);
    ui->files_scroll_y = 9.0;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_X1, 0.0f, 0.0f, 1U);
    send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_X1, 0.0f, 0.0f, 1U);
    if (strcmp(ui->files_current_path, "Library/music") != 0 ||
        ui->files_scroll_y != 27.0 || ui->focused_row != 1 ||
        !mzt_sel_contains(ui, 0) || !mzt_sel_contains(ui, 1)) goto done;
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_ALT);
    if (strcmp(ui->files_current_path, directory) != 0 ||
        ui->files_scroll_y != 9.0 || ui->selected_row != 0) goto done;

    step = "Files Up records a visit instead of stepping Back";
    send_key_ev(ui, ipc, SDLK_BACKSPACE, SDL_KMOD_NONE);
    if (strcmp(ui->files_current_path, "Library/music") != 0 || ui->files_history_count != 3U ||
        ui->files_history_cursor != 2U) goto done;
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_ALT);
    if (strcmp(ui->files_current_path, directory) != 0 || ui->files_scroll_y != 9.0) goto done;
    ok = true;
done:
    if (!ok) fprintf(stderr, "smoke-layout: browse history failed (%s)\n", step);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_live_browse_history(mzt_renderer *rnd) {
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "handshake";
    char wire[8192];
    if (ui == NULL || ipc == NULL || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    pair[0] = -1;
    int peer = pair[1];
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"tracks\":[]}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}")) goto done;

    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const char *open = "extension-catalogue-open";
    const char *browse = "extension-catalogue-browse";
    const char *search = "extension-catalogue-search";
    const char *detail_cmd = "extension-catalogue-detail";
    const char *page = "\"ok\":true,\"serial\":1,\"items\":[]";
    const char *detail = "\"ok\":true,\"serial\":2,\"items\":[],\"item\":{\"key\":\"recording\",\"title\":\"Recording\"}";
    const char *opened_a = "\"ok\":true,\"route_id\":\"a-first\",\"extension_id\":\"a\",\"destination\":\"liked\"";
    const char *opened_b = "\"ok\":true,\"route_id\":\"b\",\"extension_id\":\"b\",\"destination\":\"home\"";
    const char *reopened_a = "\"ok\":true,\"route_id\":\"a-restored\",\"extension_id\":\"a\",\"destination\":\"liked\"";
    mzt_ext_item item = {.key = "recording", .title = "Recording", .item_type = "album", .kind = "release"};

    step = "hydrate browse, search, and detail on one route";
    mzt_ext_visit_destination(ui, ipc, st, "a", 1, "liked", false);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, open), opened_a)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, browse), page)) goto done;
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    mzt_ext_visit_search(ui, ipc, st, "needle");
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, search), page)) goto done;
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    ui->ext_scroll_y = 71.0;
    mzt_ext_visit_detail(ui, ipc, st, &item);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, detail_cmd), detail)) goto done;
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    ui->ext_scroll_y = 109.0;

    step = "resume detail after switching routes";
    mzt_ext_visit_destination(ui, ipc, st, "b", 0, "home", true);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, open), opened_b)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, browse), page)) goto done;
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    mzt_ext_visit_destination(ui, ipc, st, "a", 0, "home", true);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, open), reopened_a)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, browse), page)) goto done;
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    mzt_json *request = smoke_find_command(wire, detail_cmd);
    const mzt_json *args = mzt_json_get(request, "args");
    bool matched_detail = strcmp(mzt_json_str(mzt_json_get(args, "route_id"), ""), "a-restored") == 0 &&
                          strcmp(mzt_json_str(mzt_json_get(args, "key"), ""), "recording") == 0;
    mzt_json_free(request);
    if (!matched_detail || !smoke_reply(peer, ipc, smoke_command_id(wire, detail_cmd), detail)) goto done;
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    if (ui->ext_scroll_y != 109.0 || !st->ext_in_detail || strcmp(ui->ext_active_dest, "liked") != 0) goto done;

    step = "Back replays the underlying search";
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_ALT);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, search), page)) goto done;
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    if (st->ext_in_detail || ui->ext_scroll_y != 71.0 || strcmp(st->ext_search_active_query, "needle") != 0) goto done;

    step = "Files ignores a reply for an older directory";
    if (!mzt_ipc_fetch_files_list(ipc, "library", "/older", 0, 500)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t older = smoke_command_id(wire, "files-list");
    if (!mzt_ipc_fetch_files_list(ipc, "library", "/current", 0, 500)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t current = smoke_command_id(wire, "files-list");
    ok = smoke_reply(peer, ipc, current, "\"ok\":true,\"directory\":\"/current\",\"mode\":\"library\",\"offset\":0,\"total_count\":0,\"has_more\":false,\"directories\":[],\"tracks\":[]") &&
         smoke_reply(peer, ipc, older, "\"ok\":true,\"directory\":\"/older\",\"mode\":\"library\",\"offset\":0,\"total_count\":0,\"has_more\":false,\"directories\":[],\"tracks\":[]") &&
         st->files_loaded && strcmp(st->files_directory, "/current") == 0;
done:
    if (!ok) fprintf(stderr, "smoke-layout: live browse replay failed (%s)\n", step);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_drawer_track_identity(mzt_renderer *rnd, int width, int height) {
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    mzt_ipc_state *snapshot = calloc(1U, sizeof(*snapshot));
    bool ok = false;
    const char *step = "fixture";
    if (ui == NULL || ipc == NULL || snapshot == NULL ||
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    pair[0] = -1;
    (void)smoke_peer_drain(pair[1], ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(pair[1], ipc, "{\"ok\":true,\"protocol_version\":2}")) goto done;

    mzt_lib_album album = {.title = "Kind of Blue", .album_artist = "Artist", .track_count = 2};
    mzt_track tracks[] = {
        {.title = "Same title", .artist = "Artist", .album = "Kind of Blue", .path = "/music/active.flac"},
        {.title = "Same title", .artist = "Artist", .album = "Kind of Blue", .path = "/music/other.flac"},
    };
    mzt_track unrelated = {.index = 0, .occurrence_id = "wrong-row", .path = "/music/unrelated.flac"};
    snapshot->conn = MZT_CONN_CONNECTED;
    snapshot->protocol_version = 2;
    snapshot->is_playing = true;
    snapshot->current_index = 0;
    cat_copy(snapshot->current_title, sizeof(snapshot->current_title), tracks[0].title);
    cat_copy(snapshot->current_path, sizeof(snapshot->current_path), tracks[0].path);
    snapshot->queue_items = &unrelated;
    snapshot->queue_count = 1U;
    snapshot->queue_total = 1;
    snapshot->lib_albums = &album;
    snapshot->lib_album_count = 1U;
    snapshot->lib_tracks = tracks;
    snapshot->lib_track_count = sizeof(tracks) / sizeof(tracks[0]);
    mzt_ui_set_submode(ui, "explorer");

    step = "only the matching path highlights";
    umber_frame frame;
    if (!mzt_ui_build_frame(ui, width, height, snapshot, rnd, &frame) || ui->vis_drawer_row_count != 2) goto done;
    int other = strcmp(ui->vis_drawer_rows[0].path, tracks[1].path) == 0 ? 0 : 1;
    uint32_t highlighted = 0U;
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *cmd = &frame.commands[i];
        if (cmd->element >= ID_EXPLORER_ROW_BASE && cmd->element < ID_EXPLORER_ROW_BASE + 2U &&
            cmd->kind == UMBER_FILL && cmd->colour == ui->theme->row_playing) {
            if (highlighted != 0U) goto done;
            highlighted = cmd->element;
        }
    }
    if (highlighted != ID_EXPLORER_ROW_BASE + (uint32_t)(1 - other)) goto done;

    step = "double-click sends the clicked path";
    gishur_rect box = ui->vis_drawer_rows[other].hit_rect;
    ui->vis_drawer_rows[other].global_index = 0;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, box.x + 10.0f, box.y + box.height * 0.5f, 2U);
    char wire[8192];
    (void)smoke_peer_drain(pair[1], ipc, wire, sizeof(wire));
    mzt_json *request = smoke_find_command(wire, "play-file");
    ok = strcmp(mzt_json_str(mzt_json_get(mzt_json_get(request, "args"), "path"), ""), tracks[1].path) == 0 &&
         smoke_command_id(wire, "queue-jump") == 0U;
    mzt_json_free(request);
done:
    if (!ok) fprintf(stderr, "smoke-layout: Explorer drawer identity failed (%s)\n", step);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    free(snapshot);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_playlist_metadata(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd, mzt_ipc_state *st) {
    bool ok = false;
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    ui->saved_queue_group_open[0] = true;
    st->playlists[0].created_at = 1018828800;
    st->playlists[0].updated_at = 1492214400;
    if (!mzt_comment_assign(&st->playlists[0].comment, &st->playlists[0].comment_truncated,
                            "音楽 · Amélie", strlen("音楽 · Amélie"))) goto cleanup;
    strcpy(st->snapshots[0].kind, "saved");
    st->snapshots[0].saved_at = 1649980800;
    umber_frame frame;
    if (ui->layout.playlist_subtitle != MZT_PL_CLASSIC ||
        !mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_PLAYLIST_METADATA, ipc, NULL) ||
        !mzt_ui_build_frame(ui, 1024, 720, st, rnd, &frame)) goto cleanup;
    send_key_ev(ui, ipc, SDLK_SPACE, 0);
    send_key_ev(ui, ipc, SDLK_DOWN, 0);
    send_key_ev(ui, ipc, SDLK_DOWN, 0);
    send_key_ev(ui, ipc, SDLK_RETURN, 0);
    if (ui->layout.playlist_subtitle != MZT_PL_CREATED) goto cleanup;
    send_key_ev(ui, ipc, SDLK_TAB, 0);
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "yyyy '");
    send_key_ev(ui, ipc, SDLK_RETURN, 0);
    if (ui->dlg.active != MZT_DLG_PLAYLIST_METADATA || ui->layout.playlist_subtitle != MZT_PL_CREATED ||
        !ui->dlg.notice[0]) goto cleanup;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "yyyy '年 #'");
    send_key_ev(ui, ipc, SDLK_RETURN, 0);
    if (ui->dlg.active != MZT_DLG_PLAYLIST_METADATA || strcmp(ui->layout.playlist_date_format, "yyyy '年 #'"))
        goto cleanup;
    send_key_ev(ui, ipc, SDLK_TAB, 0);
    send_text_ev(ui, ipc, "MM");
    send_key_ev(ui, ipc, SDLK_ESCAPE, 0);
    if (ui->dlg.active != MZT_DLG_PLAYLIST_METADATA || strcmp(ui->layout.playlist_date_format, "yyyy '年 #'"))
        goto cleanup;
    send_key_ev(ui, ipc, SDLK_ESCAPE, 0);
    if (ui->dlg.active != MZT_DLG_NONE) goto cleanup;
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    if (ui->layout.playlist_subtitle != MZT_PL_CREATED ||
        strcmp(ui->layout.skin_name, "fixture-skin") ||
        strcmp(ui->layout.playlist_date_format, "yyyy '年 #'")) goto cleanup;
    static const struct {
        mzt_playlist_subtitle mode;
        const char *playlist;
        const char *snapshot;
    } cases[] = {
        {MZT_PL_CREATED, "2002 年 #", "2022 年 #"},
        {MZT_PL_MODIFIED, "2017 年 #", "2022 年 #"},
        {MZT_PL_COMMENT, "音楽 · Amélie", ""},
        {MZT_PL_NONE, "", ""},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        ui->layout.playlist_subtitle = cases[i].mode;
        if (!mzt_ui_build_frame(ui, 1024, 720, st, rnd, &frame) || ui->pl_sb_count < 4 ||
            strcmp(ui->pl_sb_entries[0].subtitle, cases[i].playlist) ||
            ui->pl_sb_entries[1].subtitle[0]) goto cleanup;
        int s = 2;
        while (s < ui->pl_sb_count && ui->pl_sb_entries[s].kind != MZT_PL_SB_SNAPSHOT) ++s;
        if (s == ui->pl_sb_count || strcmp(ui->pl_sb_entries[s].subtitle, cases[i].snapshot)) goto cleanup;
    }
    ok = true;
cleanup:
    free(st->playlists[0].comment);
    st->playlists[0].comment = NULL;
    st->playlists[0].comment_truncated = false;
    return ok;
}

static bool smoke_s3a_persistence(const mzt_paths *paths, mzt_ipc *ipc, mzt_renderer *rnd) {
    char scratch[PATH_MAX];
    int n = snprintf(scratch, sizeof(scratch), "%s/umber/s3a-XXXXXX", paths->cache_dir);
    if (n < 0 || (size_t)n >= sizeof(scratch) || mkdtemp(scratch) == NULL) return false;
    mzt_paths private_paths = {0};
    cat_copy(private_paths.state_dir, sizeof(private_paths.state_dir), scratch);
    cat_copy(private_paths.config_dir, sizeof(private_paths.config_dir), scratch);
    char layout_path[PATH_MAX], session_path[PATH_MAX], workspace_path[PATH_MAX], umber_dir[PATH_MAX];
    mzt_paths_layout_file(&private_paths, layout_path, sizeof(layout_path));
    mzt_paths_session_state_file(&private_paths, session_path, sizeof(session_path));
    mzt_paths_workspace_state_file(&private_paths, workspace_path, sizeof(workspace_path));
    mzt_paths_state_dir_umber(&private_paths, umber_dir, sizeof(umber_dir));
    char layouts_dir[PATH_MAX];
    cat_copy(layouts_dir, sizeof(layouts_dir), layout_path);
    char *slash = strrchr(layouts_dir, '/');
    if (slash != NULL) *slash = '\0';
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc_state *test_state = calloc(1U, sizeof(*test_state));
    bool ok = false;
    const char *step = "fixture setup";
    if (ui == NULL || test_state == NULL) goto done;
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &private_paths);
    mzt_ui_load_workspace_and_skin(ui, layout_path, false, MZT_PRESET_CLASSIC, false, NULL);

    const mzt_view views[] = {MZT_VIEW_LIBRARY, MZT_VIEW_QUEUE, MZT_VIEW_PLAYLISTS,
                             MZT_VIEW_FILES, MZT_VIEW_HISTORY, MZT_VIEW_EXTENSIONS};
    for (size_t i = 0U; i < sizeof(views) / sizeof(views[0]); ++i) {
        mzt_col_table *table = mzt_ui_col_table_for_view(ui, views[i]);
        (void)mzt_col_table_swap(table, 0, 1);
        for (int j = 0; j < table->count; ++j) {
            mzt_col_spec *col = &table->cols[j];
            col->visible = col->kind == MZT_CK_TITLE || j % 2 == 1;
            col->baseline_width += 51.125f + (float)i;
            col->min_width += 7.25f + (float)i;
            col->priority = (mzt_col_priority)((j + (int)i) % 3);
        }
        char first[sizeof(table->drop_order[0])];
        cat_copy(first, sizeof(first), table->drop_order[0]);
        int last = table->drop_order_count - 1;
        cat_copy(table->drop_order[0], sizeof(table->drop_order[0]), table->drop_order[last]);
        cat_copy(table->drop_order[last], sizeof(table->drop_order[last]), first);
    }
    ui->library_music_explorer = true;
    ui->files_freeroam = true;
    cat_copy(ui->layout.files_start_dir, sizeof(ui->layout.files_start_dir), "/music/Jazz #1 (Live) 50%");
    char err[256] = "";
    mzt_layout_config from_file;
    step = "all six .layout tables and start directory";
    if (!mzt_ui_save_layout_to_config(ui, err, sizeof(err)) ||
        !mzt_layout_dsl_load_file(&from_file, layout_path, err, sizeof(err))) {
        fprintf(stderr, "smoke-layout: Series 3A layout I/O failed: %s\n", err);
        goto done;
    }
    char original[MZT_LAYOUT_DSL_CAP], roundtrip[MZT_LAYOUT_DSL_CAP];
    if (mzt_layout_dsl_format(&ui->layout, original, sizeof(original)) == 0U ||
        mzt_layout_dsl_format(&from_file, roundtrip, sizeof(roundtrip)) == 0U ||
        strcmp(original, roundtrip) != 0 ||
        strcmp(from_file.files_start_dir, ui->layout.files_start_dir) != 0) goto done;

    step = "all six column tabs and minimum width hit targets";
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_dialogs_open(ui, MZT_DLG_COLUMN_OPTIONS, ipc, NULL);
    for (size_t i = 0U; i < sizeof(views) / sizeof(views[0]); ++i) {
        umber_frame frame = {0};
        const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
        if (!mzt_ui_build_frame(ui, 1024, 720, state, rnd, &frame)) goto done;
        const mzt_dlg_hit *tab = NULL;
        for (int j = 0; j < ui->dlg.hit_count; ++j) {
            const mzt_dlg_hit *hit = &ui->dlg.hits[j];
            if (hit->kind == MZT_DHIT_TAB && hit->index == (int)i) tab = hit;
        }
        if (tab == NULL || !mzt_dialogs_handle_pointer_down(ui, tab->rect.x + tab->rect.width * 0.5f,
            tab->rect.y + tab->rect.height * 0.5f, ipc, NULL) || ui->dlg.col_table_view != views[i] ||
            !mzt_ui_build_frame(ui, 1024, 720, state, rnd, &frame)) goto done;
        int plus_count = 0;
        bool pressed = false;
        mzt_col_spec *col = &mzt_ui_col_table_for_view(ui, views[i])->cols[0];
        float before_min = col->min_width;
        float before_width = col->baseline_width;
        for (int j = 0; j < ui->dlg.hit_count; ++j) {
            const mzt_dlg_hit *hit = &ui->dlg.hits[j];
            if (hit->kind != MZT_DHIT_BTN || hit->aux != 1) continue;
            if (++plus_count == 2) {
                pressed = mzt_dialogs_handle_pointer_down(ui, hit->rect.x + hit->rect.width * 0.5f,
                            hit->rect.y + hit->rect.height * 0.5f, ipc, NULL);
                break;
            }
        }
        if (!pressed || col->min_width != before_min + 10.0f || col->baseline_width != before_width) goto done;
    }
    mzt_dialogs_close(ui, NULL);
    step = "all six workspace runtime tables";
    mzt_workspace_load_result wres;
    if (!mzt_workspace_load(&private_paths, layout_path, MZT_PRESET_CLASSIC, &from_file, &wres, err, sizeof(err)) ||
        !wres.applied_workspace_state ||
        mzt_layout_dsl_format(&ui->layout, original, sizeof(original)) == 0U ||
        mzt_layout_dsl_format(&from_file, roundtrip, sizeof(roundtrip)) == 0U ||
        strcmp(original, roundtrip) != 0) goto done;

    step = "legacy session leaves workspace modes intact";
    static const char legacy_session[] = "window_w=810\nwindow_h=610\nfiles_current_path=/music/legacy\n";
    mzt_session_state ss;
    if (!mzt_atomic_write_file(session_path, legacy_session, sizeof(legacy_session) - 1U, err, sizeof(err)) ||
        !mzt_session_load(&private_paths, &ss) || ss.has_library_explorer || ss.has_files_freeroam) goto done;
    mzt_ui_load_workspace_and_skin(ui, layout_path, false, MZT_PRESET_CLASSIC, true, &ss);
    if (!ui->library_music_explorer || !ui->files_freeroam ||
        strcmp(ui->files_current_path, "/music/legacy") != 0 || ss.window.w != 810 || ss.window.h != 610) goto done;

    if (ui->files_show_unsupported ||
        !mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_UNSUPPORTED_FILES, ipc, NULL)) goto done;
    step = "debounced session writes the latest changes";
    const mzt_window_state window = {.w = 1137, .h = 827, .has_pos = true, .x = -340, .y = 70,
                                     .maximized = true, .fullscreen = true};
    const mzt_snapshot_info snapshots[] = {{.key = "other"}, {.key = "snapshot-genuine"}};
    mzt_ui_select_playlist(ui, NULL, 0, snapshots[1].key);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    cat_copy(ui->files_lib_path, sizeof(ui->files_lib_path), "Library/Été");
    cat_copy(ui->files_current_path, sizeof(ui->files_current_path), "/music/R&B\nLive\\Recorded");
    cat_copy(ui->selected_album, sizeof(ui->selected_album), "Same title");
    cat_copy(ui->selected_album_key, sizeof(ui->selected_album_key), "album-two");
    cat_copy(ui->explorer_expanded_album, sizeof(ui->explorer_expanded_album), "Same title");
    cat_copy(ui->explorer_expanded_album_key, sizeof(ui->explorer_expanded_album_key), "album-three");
    ui->track_sort_col = MZT_CK_ARTIST;
    ui->track_sort_desc = true;
    ui->lib_focus_panel = MZT_LP_ALBUMS;
    ui->saved_queue_group_open[0] = true;
    ui->saved_queue_group_open[2] = true;
    mzt_ext_sec_toggle_collapsed(ui, 23);
    ui->queue_scroll_y = 11.25;
    ui->library_scroll_y = 12.25;
    ui->search_scroll_y = 13.25;
    ui->facet_scroll_y = 14.25;
    ui->album_scroll_y = 15.25;
    ui->rs_queue_scroll_y = 16.25;
    ui->playlist_sidebar_scroll_y = 17.25;
    ui->files_scroll_y = 18.25;
    ui->ext_scroll_y = 19.25;
    ui->history_view.tabs[0].y = 20.25;
    ui->history_view.tabs[1].y = 21.25;
    mzt_ui_update_session(ui, &window, 10.0, false);
    ui->files_scroll_y += 3.0;
    mzt_ui_update_session(ui, &window, 1000.0, false);
    mzt_ui_update_session(ui, &window, 2500.0, false);
    if (!mzt_session_load(&private_paths, &ss) || ss.window.w != 810) goto done;
    mzt_ui_update_session(ui, &window, 3000.0, false);
    if (!mzt_session_load(&private_paths, &ss) || ss.window.w != 1137 || ss.window.h != 827 ||
        !ss.window.has_pos || ss.window.x != -340 || ss.window.y != 70 ||
        !ss.window.maximized || !ss.window.fullscreen) goto done;

    step = "restart restores UI state and reconciles selection identities";
    mzt_ui_destroy(ui);
    ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    if (ui == NULL) goto done;
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &private_paths);
    mzt_ui_load_workspace_and_skin(ui, layout_path, false, MZT_PRESET_CLASSIC, true, &ss);
    if (!ui->library_music_explorer || !ui->files_freeroam || !ui->files_show_unsupported || ui->view != MZT_VIEW_PLAYLISTS ||
        strcmp(ui->layout.files_start_dir, "/music/Jazz #1 (Live) 50%") != 0 ||
        strcmp(ui->files_lib_path, "Library/Été") != 0 ||
        strcmp(ui->files_freeroam_path, "/music/R&B\nLive\\Recorded") != 0 ||
        strcmp(ui->files_current_path, ui->files_freeroam_path) != 0 ||
        strcmp(ui->selected_album_key, "album-two") != 0 ||
        strcmp(ui->explorer_expanded_album_key, "album-three") != 0 ||
        ui->track_sort_col != MZT_CK_ARTIST || !ui->track_sort_desc || ui->lib_focus_panel != MZT_LP_ALBUMS ||
        !ui->saved_queue_group_open[0] || ui->saved_queue_group_open[1] || !ui->saved_queue_group_open[2] ||
        !mzt_ext_sec_is_collapsed(ui, 23) || mzt_ext_sec_is_collapsed(ui, 22) ||
        ui->queue_scroll_y != 11.25 || ui->library_scroll_y != 12.25 || ui->search_scroll_y != 13.25 ||
        ui->facet_scroll_y != 14.25 || ui->album_scroll_y != 15.25 || ui->rs_queue_scroll_y != 16.25 ||
        ui->playlist_sidebar_scroll_y != 17.25 || ui->files_scroll_y != 21.25 || ui->ext_scroll_y != 19.25 ||
        ui->history_view.tabs[0].y != 20.25 || ui->history_view.tabs[1].y != 21.25) goto done;
    step = "first queue sync preserves scroll, later runtime changes reset it";
    test_state->conn = MZT_CONN_CONNECTED;
    mzt_rs_queue_sync(ui, test_state);
    test_state->incarnation = 1;
    test_state->initial_queue_done = true;
    test_state->queue_total = 100;
    mzt_rs_queue_sync(ui, test_state);
    if (ui->rs_queue_scroll_y != ss.rs_queue_scroll_y) goto done;
    test_state->incarnation++;
    mzt_rs_queue_sync(ui, test_state);
    if (ui->rs_queue_scroll_y != 0.0) goto done;
    *test_state = (mzt_ipc_state){0};

    step = "snapshot selection after reorder";
    mzt_snapshot_info reordered[] = {snapshots[0], snapshots[1]};
    test_state->snapshots_loaded = true;
    test_state->snapshot_count = 2U;
    test_state->snapshots = reordered;
    mzt_ui_resolve_playlist_selection(ui, test_state);
    if (!ui->selected_is_snapshot || strcmp(ui->selected_snapshot_key, snapshots[1].key) != 0 ||
        ui->selected_playlist != 1) goto done;

    mzt_playlist_info playlists[] = {{.id = 4, .name = "Other"}, {.id = 5, .name = "Selected"}};
    test_state->playlists_loaded = true;
    test_state->playlist_count = 2U;
    test_state->playlists = playlists;
    mzt_ui_select_playlist(ui, test_state, 1, NULL);
    mzt_ui_update_session(ui, &window, 3100.0, true);
    if (!mzt_session_load(&private_paths, &ss) || ss.selected_playlist_id != 5 ||
        strcmp(ss.selected_playlist_name, "Selected") != 0) goto done;
    mzt_ui_load_workspace_and_skin(ui, layout_path, false, MZT_PRESET_CLASSIC, true, &ss);
    mzt_playlist_info swap = playlists[0];
    playlists[0] = playlists[1];
    playlists[1] = swap;
    mzt_ui_resolve_playlist_selection(ui, test_state);
    if (ui->selected_playlist != 0 || ui->selected_is_snapshot) goto done;
    step = "Files mode toggle revisits each saved directory";
    test_state->conn = MZT_CONN_DEMO;
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    for (int i = 0; i < 2; ++i) {
        umber_frame frame = {0};
        gishur_box button;
        if (!mzt_ui_build_frame(ui, 1024, 720, test_state, rnd, &frame) ||
            !mzt_find_box(&ui->last_gframe, ID_FILES_MODE_LIB, &button)) goto done;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, button.x + button.width * 0.5f,
                          button.y + button.height * 0.5f, 1U);
        const char *expected = i == 0 ? ss.files_lib_path : ss.files_freeroam_path;
        if (ui->files_freeroam != (i == 1) || strcmp(ui->files_current_path, expected) != 0) goto done;
    }
    step = "Playlist metadata dialog, timestamps and workspace restore";
    strcpy(ui->layout.skin_name, "fixture-skin");
    ok = smoke_playlist_metadata(ui, ipc, rnd, test_state);

done:
    if (!ok) fprintf(stderr, "smoke-layout: Series 3A persistence failed (%s)\n", step);
    mzt_ui_destroy(ui);
    free(test_state);
    (void)unlink(layout_path);
    (void)unlink(workspace_path);
    (void)unlink(session_path);
    if (slash != NULL) (void)rmdir(layouts_dir);
    (void)rmdir(umber_dir);
    (void)rmdir(scratch);
    return ok;
}

static bool smoke_click_label(mzt_ui *ui, mzt_ipc *ipc, const umber_frame *frame, const char *label) {
    size_t length = strlen(label);
    for (uint32_t i = 0; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->length != length || memcmp(cmd->text, label, length) != 0) continue;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT,
                          (cmd->x + 1.0f) / ui->scale_x,
                          (cmd->y + cmd->h * 0.5f) / ui->scale_y, 1U);
        return true;
    }
    return false;
}

static bool smoke_invoke_context_label(mzt_ui *ui, mzt_ipc *ipc, const char *label) {
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (strcmp(ui->ctx_menu.items[i].label, label) == 0) return mzt_ui_invoke_ctx_action(ui, i, ipc, NULL);
    }
    return false;
}

#include "../../tests/test_umber_playlist_edit.inc"

static bool smoke_s3b_fixes_dialogs_ipc(mzt_renderer *rnd, int width, int height) {
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "handshake";
    char wire[16384];
    umber_frame frame;
    if (ui == NULL || ipc == NULL || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    pair[0] = -1;
    int peer = pair[1];
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_demo_mode(ui, true);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, NULL, 0);

    step = "live Extensions top menu";
    if (!mzt_ipc_fetch_extensions_list(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "extensions-status"),
        "\"ok\":true,\"extensions\":[{\"id\":\"radio.fixture\",\"name\":\"Fixture Radio\",\"state\":\"running\","
        "\"enabled\":true,\"can_invoke_actions\":true,\"granted\":[\"catalogue\",\"actions\"],\"destinations\":"
        "[{\"id\":\"stations\",\"label\":\"Stations\"}],\"actions\":[{\"id\":\"refresh\",\"label\":\"Refresh stations\","
        "\"placement\":\"extensions-menu\",\"input\":\"none\"}]}]")) goto done;
    ui->open_menu_idx = 7;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Fixture Radio: Stations") ||
        !smoke_frame_has_text(&frame, 0, "Fixture Radio: Refresh stations") ||
        smoke_frame_has_text(&frame, 0, "Example Service: Library") ||
        !smoke_click_label(ui, ipc, &frame, "Fixture Radio: Refresh stations")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"extensions-invoke\"") || !strstr(wire, "\"action\":\"refresh\"")) goto done;
    mzt_close_all_popups(ui);

    step = "Search Ranking edits without Radio weights";
    mzt_dialogs_open(ui, MZT_DLG_RANKING, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "ranking-config-get"),
        "\"ok\":true,\"weights\":[{\"key\":\"rating\",\"value\":3.0}],"
        "\"rules\":[{\"kind\":\"preferredDirectory\",\"param\":\"/music/preferred\",\"enabled\":true,\"dir\":\"desc\"},"
        "{\"kind\":\"relevance\",\"enabled\":true,\"dir\":\"desc\"}],"
        "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Preferred directory: /music/preferred") ||
        !smoke_frame_has_text(&frame, 0, "Path: */draft/*") ||
        !smoke_click_label(ui, ipc, &frame, "Down")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        strcmp(ui->dlg.ranking_draft.rules[1].kind, "preferredDirectory") != 0 ||
        !smoke_click_label(ui, ipc, &frame, "Glob pattern")) goto done;
    send_text_ev(ui, ipc, "*bootleg*");
    if (!smoke_click_label(ui, ipc, &frame, "Path") ||
        !smoke_click_label(ui, ipc, &frame, "Add exclusion")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"weights\"") || !smoke_reply(peer, ipc, smoke_command_id(wire, "ranking-config-set"),
        "\"ok\":true,\"rules\":[{\"kind\":\"relevance\",\"enabled\":true,\"dir\":\"desc\"},"
        "{\"kind\":\"preferredDirectory\",\"param\":\"/music/preferred\",\"enabled\":true,\"dir\":\"desc\"}],"
        "\"excludes\":[{\"glob\":\"*/draft/*\",\"scope\":\"path\"}]")) goto done;
    (void)mzt_dialogs_tick(ui, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"ranking-config-set\"") || strstr(wire, "\"weights\"") ||
        !strstr(wire, "\"param\":\"/music/preferred\"") ||
        !strstr(wire, "\"glob\":\"*bootleg*\",\"scope\":\"any\"")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "imported taste seed and active status";
    mzt_dialogs_open(ui, MZT_DLG_TASTE_PROFILE, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "taste-profile-status"),
        "\"ok\":true,\"taste_seeds\":[\"Evening Jazz\",\"Saturday\"] ,\"active_taste_seed\":\"Evening Jazz\","
        "\"top_artists\":[{\"name\":\"Analytics Artist\",\"plays\":20}]")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Evening Jazz") ||
        !smoke_frame_has_text(&frame, 0, "Analytics Artist") ||
        !smoke_click_label(ui, ipc, &frame, "Imported seeds (2)") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Evening Jazz (active)") ||
        !smoke_frame_has_text(&frame, 0, "Saturday") || ui->dlg.combo.count != 2) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "Last.fm and vault use separate fields";
    mzt_scrobbler_dest lastfm = {.id = "lastfm", .name = "Last.fm", .username = "listener"};
    mzt_dialogs_open_scrobble_creds(ui, &lastfm, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    {
        uint64_t vs_id = smoke_command_id(wire, "extension-vault-status");
        if (vs_id != 0U && !smoke_reply(peer, ipc, vs_id, "\"ok\":true,\"vault_exists\":true,\"vault_unlocked\":false")) goto done;
    }
    (void)smoke_peer_drain_and_ack(peer, ipc, NULL, 0);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    if (!smoke_frame_has_text(&frame, 0, "listener") || !smoke_frame_has_text(&frame, 0, "Last.fm API key")) {
        fprintf(stderr, "Last.fm render active=%d username=%s username_drawn=%d key_drawn=%d hits=%d\n",
                ui->dlg.active, p6_text_input_text(&ui->dlg.inputs[2]),
                smoke_frame_has_text(&frame, 0, "listener"),
                smoke_frame_has_text(&frame, 0, "Last.fm API key"), ui->dlg.hit_count);
        goto done;
    }
    step = "Last.fm protects API secret and vault passphrase independently";
    (void)p6_text_input_set_text(&ui->dlg.inputs[1], "fixture-key");
    if (!smoke_click_label(ui, ipc, &frame, "Last.fm API secret")) goto done;
    send_text_ev(ui, ipc, "fixture-api-secret");
    if (ui->dlg.scrob_api_secret_pw.byte_len == 0U ||
        !smoke_click_label(ui, ipc, &frame, "Vault passphrase")) goto done;
    send_text_ev(ui, ipc, "fixture-passphrase");
    if (ui->dlg.scrob_vault_pass_pw.byte_len == 0U ||
        !smoke_click_label(ui, ipc, &frame, "Unlock vault...")) goto done;
    step = "vault IPC contains only the passphrase";
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "fixture-passphrase") || strstr(wire, "fixture-api-secret") ||
        !smoke_click_label(ui, ipc, &frame, "Save credentials")) goto done;
    step = "credentials IPC carries Last.fm username, API key and API secret";
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"username\":\"listener\"") || !strstr(wire, "\"api_key\":\"fixture-key\"") ||
        !strstr(wire, "\"api_secret\":\"fixture-api-secret\"") || strstr(wire, "fixture-passphrase") ||
        !mzt_dialogs_secret_is_zeroed(ui)) goto done;

    step = "genre vocabulary filter and report columns";
    mzt_dialogs_open(ui, MZT_DLG_GENRE_CURATION, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "genre-curation-status"),
        "\"ok\":true,\"genres\":[{\"name\":\"Bop\",\"canonical\":\"Bebop\",\"status\":\"alias\",\"idf\":1.125,"
        "\"sample_artists\":[\"Dizzy\"],\"flags\":[\"rare\"]},{\"name\":\"Drone\",\"canonical\":\"Drone\"}]")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_label(ui, ipc, &frame, "Vocabulary") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Sample artists") || !smoke_frame_has_text(&frame, 0, "Flags") ||
        !smoke_frame_has_text(&frame, 0, "Dizzy") || !smoke_frame_has_text(&frame, 0, "Drone") ||
        !smoke_click_label(ui, ipc, &frame, "Filter vocabulary...")) goto done;
    send_text_ev(ui, ipc, "Dizzy");
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Bebop") || smoke_frame_has_text(&frame, 0, "Drone")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "analysis model, phase and power";
    mzt_dialogs_open(ui, MZT_DLG_AUDIO_ANALYSIS, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "analysis-status"),
        "\"ok\":true,\"available\":true,\"phase\":\"Embedding\",\"elapsed_secs\":23,\"embedded_groups\":4,"
        "\"embedding_model\":\"test-model\",\"dsp_version\":\"dsp-a\",\"expected_dsp_version\":\"dsp-b\","
        "\"index_maintenance_running\":true")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Embedding") || !smoke_frame_has_text(&frame, 0, "test-model") ||
        !smoke_click_label(ui, ipc, &frame, "Background") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_label(ui, ipc, &frame, "Balanced") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_label(ui, ipc, &frame, "Start Analysis")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"analysis-start\"") || !strstr(wire, "\"power\":1")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "Radio profile undo and redo";
    mzt_dialogs_open(ui, MZT_DLG_RADIO_CUSTOM, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "radio-profiles-list"),
        "\"ok\":true,\"profiles\":[],\"can_undo\":true,\"can_redo\":true")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_label(ui, ipc, &frame, "Undo") ||
        !smoke_click_label(ui, ipc, &frame, "Redo")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"radio-profile-undo\"") || !strstr(wire, "\"command\":\"radio-profile-redo\"")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "Queue diff detour toggle and Playlist undo scope";
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    ui->active_modal = MZT_MODAL_QUEUE_DIFF;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_label(ui, ipc, &frame, "Include temporary detours")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!ui->diff_include_ephemeral || !strstr(wire, "\"include_ephemeral\":true")) goto done;
    mzt_close_all_popups(ui);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    send_key_ev(ui, ipc, SDLK_Z, SDL_KMOD_CTRL);
    send_key_ev(ui, ipc, SDLK_Z, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"command\":\"queue-undo\"") || strstr(wire, "\"command\":\"queue-redo\"") ||
        strcmp(ui->status_notice, "Playlist redo is unavailable") != 0) goto done;

    step = "Playlist Enter and double-click send the item ordinal";
    if (!mzt_ipc_fetch_playlists(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlists-list"),
        "\"ok\":true,\"playlists\":[{\"id\":79,\"name\":\"Activation fixture\",\"item_count\":3},"
        "{\"id\":80,\"core_id\":\"other\",\"name\":\"Other\"}]") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "queue-snapshots-list"),
        "\"ok\":true,\"snapshots\":[{\"key\":\"snap\",\"kind\":\"saved\",\"name\":\"Snapshot\",\"track_count\":2}]")) goto done;
    ui->saved_queue_group_open[0] = true;
    step = "Playlist activation fixture loads";
    ui->selected_playlist = 0;
    ui->selected_is_snapshot = false;
    if (!mzt_ipc_fetch_playlist_tracks(ipc, 79, NULL, 0, 0)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlist-tracks"),
        "\"ok\":true,\"items\":[{\"item_id\":81,\"ordinal\":0,\"status\":\"pending\",\"track\":{\"title\":\"Pending\"}},"
        "{\"item_id\":82,\"ordinal\":1,\"status\":\"matched\",\"track\":{\"path\":\"/one.wav\",\"title\":\"One\"}},"
        "{\"item_id\":83,\"ordinal\":2,\"status\":\"matched\",\"track\":{\"path\":\"/two.wav\",\"title\":\"Two\"}}]")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || ui->vis_row_count < 3) {
        fprintf(stderr, "Playlist fixture count=%zu, loaded id=%lld, track count=%zu, visible=%d\n",
                st->playlist_count, (long long)st->loaded_playlist_id, st->playlist_track_count, ui->vis_row_count);
        goto done;
    }
    step = "Playlist Enter refuses a pending row";
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_NONE);
    mzt_sel_set_single(ui, 0);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, "\"command\":\"playlist-play\"") || !strstr(ui->status_notice, "missing or unresolved")) goto done;
    step = "Playlist Enter sends the first playable ordinal";
    mzt_sel_set_single(ui, 1);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"playlist-play\"") || !strstr(wire, "\"index\":1")) goto done;
    step = "Playlist double-click sends the second playable ordinal";
    gishur_rect row;
    if (!find_visible_rect(ui, &ui->last_gframe, ID_ROW_BASE + UINT64_C(32), &row)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, row.x + 20.0f, row.y + row.height * 0.5f, 2U);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"playlist-play\"") || !strstr(wire, "\"index\":2")) goto done;

    step = "item Delete removes only the selected item";
    send_key_ev(ui, ipc, SDLK_DELETE, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "playlist-remove-items") || !strstr(wire, "\"item_ids\":[83]") ||
        strstr(wire, "playlist-delete") || ui->dlg.active != MZT_DLG_NONE) goto done;
    step = "playlist Cut is all or nothing";
    const char *seed[] = {"/keep.wav"};
    mzt_clipboard_set_paths(ui, seed, 1);
    for (int end = 0; end <= 1; ++end) {
        mzt_sel_set_range(ui, 0, end);
        send_key_ev(ui, ipc, SDLK_W, SDL_KMOD_CTRL);
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (strstr(wire, "playlist-remove-items") || ui->selected_row_count != end + 1 ||
            ui->track_clipboard_count != 1 || strcmp(ui->track_clipboard[0], seed[0])) goto done;
    }
    step = "playlist item navigation, enqueue and exact cut identities";
    send_key_ev(ui, ipc, SDLK_J, SDL_KMOD_NONE);
    if (ui->focused_row != 2 || ui->selected_playlist != 0) goto done;
    send_key_ev(ui, ipc, SDLK_K, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_SHIFT);
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"queue-append\"") || !strstr(wire, "\"paths\":[\"/one.wav\",\"/two.wav\"]") ||
        strstr(wire, "playlist-enqueue")) goto done;
    send_key_ev(ui, ipc, SDLK_W, SDL_KMOD_CTRL);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"playlist-remove-items\"") || !strstr(wire, "\"item_ids\":[82,83]") ||
        ui->track_clipboard_count != 2 || strcmp(ui->track_clipboard[0], "/one.wav") ||
        strcmp(ui->track_clipboard[1], "/two.wav")) goto done;

    step = "sidebar uses playlist identity, never the old item selection";
    send_key_ev(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_J, SDL_KMOD_NONE);
    if (ui->playlist_items_focused || ui->selected_playlist != 1 || ui->selected_row_count) goto done;
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_KP_ENTER, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"playlist-enqueue\"") || !strstr(wire, "\"command\":\"playlist-play\"") ||
        !strstr(wire, "\"core_id\":\"other\"") || strstr(wire, "\"index\":") || strstr(wire, "queue-append")) goto done;
    step = "stale playlist tracks cannot be edited, played or queued";
    send_key_ev(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_key_ev(ui, ipc, SDLK_DELETE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (!ui->playlist_items_focused || smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_K, SDL_KMOD_NONE);
    if (ui->selected_playlist != 0) goto done;
    send_key_ev(ui, ipc, SDLK_N, SDL_KMOD_SHIFT);
    send_key_ev(ui, ipc, SDLK_J, SDL_KMOD_SHIFT);
    step = "sidebar extends across the spacer and group header";
    if (ui->pl_sb_sel_count != 3 || !ui->selected_is_snapshot || strcmp(ui->selected_snapshot_key, "snap")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "queue-snapshot-tracks"),
        "\"ok\":true,\"tracks\":[{\"path\":\"/snap1.wav\"},{\"path\":\"/snap2.wav\"}]")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    send_key_ev(ui, ipc, SDLK_D, SDL_KMOD_CTRL);
    if (ui->dlg.active != MZT_DLG_CONFIRM_ACTION || ui->dlg.confirm_count != 3 ||
        ui->dlg.confirm_items[0].id != 79 || strcmp(ui->dlg.confirm_items[1].key, "other") ||
        !ui->dlg.confirm_items[2].snapshot || strcmp(ui->dlg.confirm_items[2].key, "snap")) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->dlg.active != MZT_DLG_NONE || smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    step = "snapshot merge and restore";
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "queue-snapshot-merge") || !strstr(wire, "queue-snapshot-restore") ||
        !strstr(wire, "\"key\":\"snap\"") || !strstr(wire, "\"play_index\":0") || strstr(wire, "playlist-play")) goto done;
    step = "snapshot item targets and read-only edit protection";
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_N, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_SPACE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_DELETE, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_W, SDL_KMOD_CTRL);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"paths\":[\"/snap2.wav\"]") || !strstr(wire, "\"play_index\":1") ||
        strstr(wire, "remove") || ui->dlg.active != MZT_DLG_NONE || ui->track_clipboard_count != 2) goto done;
    step = "clicking the sidebar transfers keyboard focus";
    gishur_box first;
    if (!mzt_ui_find_node_box(ui, ID_PL_SB_ROW_BASE, &first)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, first.x + 8, first.y + 8, 1);
    send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, first.x + 8, first.y + 8, 1);
    if (ui->playlist_items_focused || ui->selected_is_snapshot || ui->pl_sb_sel_count != 1) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    if (ui->pl_sb_sel_count != 3 || ui->selected_row_count) goto done;
    send_key_ev(ui, ipc, SDLK_DELETE, SDL_KMOD_NONE);
    if (ui->dlg.active != MZT_DLG_CONFIRM_ACTION || ui->dlg.confirm_count != 3 ||
        smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "playlist-delete") || !strstr(wire, "\"id\":79") ||
        !strstr(wire, "\"core_id\":\"other\"") || !strstr(wire, "queue-snapshots-remove") ||
        !strstr(wire, "\"keys\":[\"snap\"]") || strstr(wire, "playlist-remove-items")) goto done;

    step = "Album Play requests the whole album";
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    if (!mzt_ipc_fetch_library_albums(ipc, "album_artist", "", "", "", "", 0, 16)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "library-albums"),
        "\"ok\":true,\"albums\":[{\"title\":\"Whole Album\",\"selection_key\":\"album-fixture\","
        "\"album_artist\":\"Fixture Artist\",\"track_count\":2,\"representative_path\":\"/music/one.flac\"}]")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    gishur_box album;
    if (!mzt_find_box(&ui->last_gframe, ID_ALBUM_TILE_BASE, &album) ||
        !mzt_ui_open_context_menu_at(ui, album.x + 8.0f, album.y + 8.0f, st) ||
        !smoke_invoke_context_label(ui, ipc, "Play Album")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"albums\":[\"album-fixture\"]") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "library-tracks"),
                     "\"ok\":true,\"revision\":1,\"tracks\":[{\"path\":\"/music/one.flac\"},{\"path\":\"/music/two.flac\"}]")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"enqueue\"") || !strstr(wire, "\"play\":true") ||
        !strstr(wire, "\"paths\":[\"/music/one.flac\",\"/music/two.flac\"]")) goto done;

    step = "Files context import uses a one-time directory scan";
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    cat_copy(ui->files_current_path, sizeof(ui->files_current_path), "/music/import");
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    gishur_box table;
    if (!mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &table) ||
        !mzt_ui_open_context_menu_at(ui, table.x + 20.0f, table.y + table.height - 10.0f, st) ||
        !smoke_invoke_context_label(ui, ipc, "Import directory into library")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    ok = strstr(wire, "\"command\":\"files-import-directory\"") != NULL &&
         strstr(wire, "\"directory\":\"/music/import\"") != NULL &&
         strstr(wire, "library-roots-add") == NULL && strstr(wire, "library-scan-start") == NULL;
    if (!ok) goto done;
    ok = false;
    step = "Files I imports only a selected child directory";
    ui->files_freeroam = true;
    if (!mzt_ipc_fetch_files_list(ipc, "system", "/music/import", 0, 500)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "files-list"),
        "\"ok\":true,\"mode\":\"system\",\"directory\":\"/music/import\",\"offset\":0,\"total_count\":1,\"has_more\":false,"
        "\"directories\":[{\"name\":\"child\",\"path\":\"/music/import/child\"}],"
        "\"tracks\":[{\"path\":\"/music/import/track.wav\"}]")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || ui->files_entry_count != 2) goto done;
    int child = ui->files_entries[0].is_dir ? 0 : 1;
    mzt_sel_clear(ui);
    send_key_ev(ui, ipc, SDLK_I, SDL_KMOD_NONE);
    mzt_sel_set_single(ui, 1 - child);
    send_key_ev(ui, ipc, SDLK_I, SDL_KMOD_NONE);
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    mzt_sel_set_single(ui, child);
    send_key_ev(ui, ipc, SDLK_I, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    ok = strstr(wire, "\"command\":\"files-import-directory\"") &&
         strstr(wire, "\"directory\":\"/music/import/child\"") && !strstr(wire, "\"directory\":\"/music/import\"");
done:
    if (!ok) fprintf(stderr, "smoke-layout: s3b_fixes_dialogs_ipc_ok failed (%s)\n", step);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_track_indicator(const umber_frame *frame, uint32_t first, uint32_t last, uint32_t icon) {
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind == UMBER_IMAGE && cmd->element >= first && cmd->element <= last && cmd->ref == icon) return true;
    }
    return false;
}

static bool smoke_s3d_indicators_pickers_tooltips(mzt_renderer *rnd) {
    const int width = 1280, height = 800;
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "handshake";
    char wire[8192], push[384];
    umber_frame frame;
    if (ui == NULL || ipc == NULL || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    pair[0] = -1;
    int peer = pair[1];
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    mzt_json *hello = smoke_find_command(wire, "hello");
    bool interactive = mzt_json_bool(mzt_json_get(mzt_json_get(hello, "args"), "interactive"), false);
    mzt_json_free(hello);
    if (!interactive ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc,
            "{\"ok\":true,\"queue_index\":0,\"stalled_occurrence_id\":\"stall\",\"stall_message\":\"Buffer starved\","
            "\"output\":{\"route\":\"waiting\",\"preferred_label\":\"USB DAC\"}}") ||
        !smoke_peer_send_and_poll(peer, ipc,
            "{\"ok\":true,\"index\":0,\"total_count\":4,\"tracks\":["
            "{\"title\":\"Current\",\"path\":\"/tests/current.flac\",\"occurrence_id\":\"stall\"},"
            "{\"title\":\"Priority\",\"path\":\"/tests/priority.flac\",\"play_next_ordinal\":1},"
            "{\"title\":\"Missing\",\"path\":\"/tests/missing.flac\",\"missing\":true},"
            "{\"title\":\"Blocked\",\"path\":\"/tests/radio.flac\",\"is_radio_pick\":true,"
                "\"route_issue\":{\"kind\":\"sign-in-required\",\"message\":\"Sign in to play\"}}]}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}")) goto done;

    step = "queue and compact sidebar indicators";
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    ui->layout.show_right_sidebar = true;
    ui->layout.show_right_queue = true;
    if (!mzt_ipc_fetch_radio_reasons(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "radio-reasons"),
                    "\"ok\":true,\"picks\":[{\"path\":\"/tests/radio.flac\",\"sentence\":\"Matches the seed rhythm\"}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_S3D_STALL, "Buffer starved") ||
        !smoke_frame_has_text(&frame, ID_S3D_OUTPUT, "Waiting for USB DAC") ||
        !smoke_frame_has_text(&frame, 0, "Current (Buffer starved)") ||
        !smoke_frame_has_text(&frame, 0, "⊘ Blocked") ||
        !smoke_track_indicator(&frame, ID_ROW_BASE, ID_ROW_BASE + 79U, MZT_IMG_TRI_RIGHT) ||
        !smoke_track_indicator(&frame, ID_ROW_BASE, ID_ROW_BASE + 79U, MZT_IMG_CLOSE_X) ||
        !smoke_track_indicator(&frame, ID_ROW_BASE, ID_ROW_BASE + 79U, MZT_IMG_RADIO) ||
        !smoke_frame_has_text(&frame, ID_ROW_BASE + 48U, "Autoplay")) goto done;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_track_indicator(&frame, ID_RS_QUEUE_ROW_BASE, ID_RS_QUEUE_ROW_BASE + 4U, MZT_IMG_TRI_RIGHT) ||
        !smoke_track_indicator(&frame, ID_RS_QUEUE_ROW_BASE, ID_RS_QUEUE_ROW_BASE + 4U, MZT_IMG_CLOSE_X) ||
        !smoke_track_indicator(&frame, ID_RS_QUEUE_ROW_BASE, ID_RS_QUEUE_ROW_BASE + 4U, MZT_IMG_RADIO)) goto done;
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;

    step = "radio tooltip and dwell";
    gishur_box row;
    if (!mzt_find_box_ui(ui, &ui->last_gframe, ID_ROW_BASE + 64U, &row)) goto done;
    send_mouse_move_ev(ui, ipc, row.x + 100.0f, row.y + row.height * 0.5f, 0U);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || ui->hover_visible ||
        ui->hover_deadline_ms <= mzt_now_ms()) goto done;
    ui->hover_deadline_ms = mzt_now_ms() - 1.0;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_S3D_TOOLTIP, "Matches the seed rhythm") ||
        !smoke_frame_has_text(&frame, ID_S3D_TOOLTIP, "Sign in to play")) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->hover_visible || ui->hover_deadline_ms != 0.0) goto done;

    step = "clamped output tooltip and click dismissal";
    gishur_box output = ui->output_warning_box;
    send_mouse_move_ev(ui, ipc, output.x + output.width - 1.0f, output.y + 8.0f, 0U);
    ui->hover_deadline_ms = mzt_now_ms() - 1.0;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !ui->hover_visible ||
        ui->hover_box.x <= 0.0f || ui->hover_box.y <= 0.0f ||
        ui->hover_box.x + ui->hover_box.width >= (float)width ||
        ui->hover_box.y + ui->hover_box.height >= (float)height) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, output.x + 20.0f, output.y + 8.0f, 1U);
    if (ui->hover_visible || ui->dlg.active != MZT_DLG_PLAYBACK_PROFILE) goto done;
    mzt_dialogs_close(ui, NULL);
    (void)smoke_peer_drain_and_ack(peer, ipc, NULL, 0U);

    step = "DSD prompt countdown and both decisions";
    for (int i = 0; i < 2; ++i) {
        int request = 42 + i;
        snprintf(push, sizeof(push), "{\"type\":\"prompt-opened\",\"domain\":\"prompts\",\"prompt\":{"
                 "\"kind\":\"dsd-takeover\",\"request_id\":%d,\"device_label\":\"Direct DAC\","
                 "\"deadline_monotonic_ms\":%lld}}", request, (long long)mzt_now_ms() + 8000LL);
        if (!smoke_peer_send_and_poll(peer, ipc, push) || !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
            !smoke_frame_has_text(&frame, ID_S3D_DSD, "Take over Direct DAC (8s)")) goto done;
        gishur_box button = i == 0 ? ui->dsd_accept_box : ui->dsd_decline_box;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, button.x + 10.0f, button.y + 8.0f, 1U);
        (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
        mzt_json *cmd = smoke_find_command(wire, "prompt-resolve");
        const mzt_json *args = mzt_json_get(cmd, "args");
        bool sent = mzt_json_i64(mzt_json_get(args, "request_id"), 0) == request &&
                    mzt_json_bool(mzt_json_get(args, "accepted"), i != 0) == (i == 0);
        mzt_json_free(cmd);
        snprintf(push, sizeof(push), "{\"type\":\"prompt-closed\",\"domain\":\"prompts\",\"request_id\":%d}", request);
        if (!sent || !smoke_peer_send_and_poll(peer, ipc, push) || st->dsd_prompt_id != 0ULL) goto done;
    }

    step = "search read failure and scoped retry";
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    (void)p6_text_input_set_text(&ui->search_input, "needle");
    if (!mzt_ipc_search_v2(ipc, "needle", true, 0, 200)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t query = smoke_command_id(wire, "search-query");
    if (!smoke_reply(peer, ipc, query, "\"ok\":false,\"error\":\"Reader offline\"") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_S3D_READ_BASE + MZT_READ_SCOPE_SEARCH, "Could not load search results") ||
        !smoke_click_label(ui, ipc, &frame, "Retry")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t retry = smoke_command_id(wire, "search-query");
    if (retry <= query || strstr(wire, "\"query\":\"needle\"") == NULL ||
        !smoke_reply(peer, ipc, retry, "\"ok\":true,\"index_state\":\"ready\",\"results\":[],\"hidden_matches\":3") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_TOOLBAR_SUMMARY, "3 hidden by exclusions")) goto done;

    step = "semantic runtime reason";
    mzt_dialogs_open(ui, MZT_DLG_SEMANTIC_SEARCH, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "semantic-search-status"),
                    "\"ok\":true,\"message\":\"Embedding model is missing\"") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Embedding model is missing")) goto done;

    step = "offline adoption and active bridge reconciliation";
    mzt_dialogs_open(ui, MZT_DLG_LEGACY_ADOPTION, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "legacy-adoption-status"),
                     "\"ok\":true,\"legacy_detected\":true,\"adopted\":false,\"legacy_bridge\":false") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        smoke_frame_has_text(&frame, 0, "Reconcile") || smoke_frame_has_text(&frame, 0, "Run Adoption")) goto done;
    mzt_dialogs_open(ui, MZT_DLG_LEGACY_ADOPTION, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "legacy-adoption-status"),
                     "\"ok\":true,\"adopted\":true,\"legacy_bridge\":true,\"reconciliation_idle\":true") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_label(ui, ipc, &frame, "Reconcile")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!smoke_command_id(wire, "legacy-adoption-run")) goto done;

    step = "checkpoint status and callback to destination input";
    mzt_dialogs_open(ui, MZT_DLG_CHECKPOINT_RESTORE, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "checkpoints-list"),
        "\"ok\":true,\"recovery_folder\":\"/tests/recovery\",\"recovery_status\":{\"newer\":true,\"cancelled\":true},"
        "\"checkpoints\":[{\"id\":\"test-checkpoint\",\"label\":\"Retained point\",\"path\":\"/tests/recovery\","
                            "\"kind\":\"retained\",\"lineage\":{\"installation\":\"fixture-lineage\"}}]") ||
        !mzt_native_picker_inject(ui, 1, "/tests/restored") || !mzt_native_picker_apply(ui, ipc, NULL) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Newer work is unprotected") ||
        !smoke_frame_has_text(&frame, 0, "fixture-lineage") ||
        !smoke_frame_has_text(&frame, 0, "Destination directory") ||
        !smoke_click_label(ui, ipc, &frame, "Restore selected")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (smoke_command_id(wire, "checkpoint-restore") == 0 || strstr(wire, "\"destination\":\"/tests/restored/muzaiten-restored\"") == NULL) goto done;

    step = "source overlap and stale picker target";
    if (!mzt_native_picker_inject(ui, 1, "/tests/wrong")) goto done;
    mzt_dialogs_open(ui, MZT_DLG_SOURCE_DIRS, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (mzt_native_picker_apply(ui, ipc, NULL) || !smoke_reply(peer, ipc, smoke_command_id(wire, "library-roots-list"),
        "\"ok\":true,\"roots\":[{\"id\":1,\"path\":\"/music\",\"scan_enabled\":true},"
        "{\"id\":2,\"path\":\"/music/live\",\"scan_enabled\":true}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Covered on rescan")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "scan folder callback, refusal and stale selection";
    SDL_Window *scan_win = SDL_CreateWindow("Library scan", 16, 16, SDL_WINDOW_HIDDEN);
    if (scan_win == NULL) goto done;
    const mzt_view before = ui->view;
    bool scan_ok = mzt_ui_execute_menu_action(ui, MZT_ACT_LIB_OPEN_DIR, ipc, NULL) && before == ui->view &&
        mzt_native_scan_picker_inject(ui, scan_win, st, NULL) && !mzt_native_picker_apply(ui, ipc, scan_win) &&
        mzt_native_scan_picker_inject(ui, scan_win, st, "/stale");
    ui->picker_epoch++;
    scan_ok = scan_ok && !mzt_native_picker_apply(ui, ipc, scan_win) &&
        mzt_native_scan_picker_inject(ui, scan_win, st, "") && mzt_native_picker_apply(ui, ipc, scan_win) &&
        smoke_peer_drain(peer, ipc, wire, sizeof(wire)) == 0U &&
        mzt_native_scan_picker_inject(ui, scan_win, st, "/tests/music") &&
        mzt_native_picker_apply(ui, ipc, scan_win) && !mzt_native_picker_apply(ui, ipc, scan_win);
    SDL_DestroyWindow(scan_win);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!scan_ok || strstr(wire, "\"root\":\"/tests/music\"") == NULL ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "library-scan-start"),
                     "\"ok\":true,\"started\":false,\"message\":\"Scan unavailable\"") ||
        !st->notice_is_error || strstr(st->notice_text, "Scan unavailable") == NULL) goto done;

    step = "extension storage readiness";
    if (!mzt_ipc_fetch_extensions_list(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "extensions-status"),
        "\"ok\":true,\"storage_ready\":false,\"extensions\":[{\"id\":\"fixture\",\"name\":\"Fixture\",\"enabled\":false}]") ||
        !mzt_ext_storage_waiting(st) || mzt_ipc_ext_set_enabled(ipc, "fixture", true, false)) goto done;
    mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, NULL);
    ui->ext_mgr_manage_open = true;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_POPUP, "Waiting for storage...")) goto done;
    ui->ext_mgr_manage_open = false;

    step = "extension activity and delivery backlog";
    if (!mzt_ipc_fetch_extensions_list(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "extensions-status"),
        "\"ok\":true,\"storage_ready\":true,\"extensions\":[{\"id\":\"fixture\",\"name\":\"Fixture\",\"enabled\":true,\"outbox_backlog\":4,"
        "\"connections\":[{\"connection\":\"test\",\"connected\":true,\"account_label\":\"Account\","
        "\"work\":{\"active\":1,\"pending\":2,\"unknown\":3}}],"
        "\"readiness\":[{\"capability\":\"catalogue\",\"state\":\"blocked\",\"reason\":\"Reconnect the account\"}]}]")) goto done;
    mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, NULL);
    if (mzt_ext_storage_waiting(st) || !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "1 active · 2 pending · 3 unknown") ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "4 undelivered reports") ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "Reconnect the account")) goto done;
    step = "delivery warning, default cancellation and confirmed scope";
    mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    if (!mzt_ipc_fetch_extensions_list(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "extensions-status"),
        "\"ok\":true,\"storage_ready\":true,\"extensions\":[{\"id\":\"other\"},"
        "{\"id\":\"fixture\",\"name\":\"Fixture\",\"state\":\"ready\",\"enabled\":true,\"has_catalogue\":true,\"outbox_backlog\":1,"
        "\"report_groups\":[{\"target\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
        "\"reason\":\"unbound\",\"count\":1,\"visible\":1,\"can_retry\":false}]}]") ||
        !mzt_ipc_ext_catalogue_open(ipc, "fixture", "home")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "extension-catalogue-open"),
        "\"ok\":true,\"route_id\":\"reports\",\"extension_id\":\"fixture\",\"destination\":\"home\"") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        smoke_frame_has_text(&frame, ID_S3D_CATALOGUE, "Manage reports") ||
        !ui->catalogue_notice_pending) goto done;
    ui->catalogue_notice_since_ms -= 100.0;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        smoke_frame_has_text(&frame, ID_S3D_CATALOGUE, "Manage reports") ||
        !ui->catalogue_notice_pending) goto done;
    ui->catalogue_notice_since_ms -= 2000.0;
    if (!mzt_ui_tick(ui, mzt_now_ms()) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        ui->catalogue_notice_pending ||
        !smoke_frame_has_text(&frame, ID_S3D_CATALOGUE, "Manage reports") ||
        !smoke_click_label(ui, ipc, &frame, "Manage reports") || ui->active_sheet != MZT_SHEET_AUTH ||
        ui->ext_mgr_selected != 1 || !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "original account unknown") ||
        smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "Retry") ||
        !smoke_click_label(ui, ipc, &frame, "Discard...") || !ui->report_confirm[0] ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_rs_key(ui, ipc, SDLK_RETURN, 0) || ui->report_confirm[0]) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (smoke_command_id(wire, "extensions-reports") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_label(ui, ipc, &frame, "Discard...") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_label(ui, ipc, &frame, "Discard")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_command_id(wire, "extensions-reports") || !strstr(wire, "\"id\":\"fixture\"") ||
        !strstr(wire, "\"target\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"") ||
        !strstr(wire, "\"action\":\"discard\",\"confirmed\":true")) goto done;
    step = "stale discard rejection and hiding retained reports";
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "extensions-reports"),
                     "\"ok\":false,\"error\":\"Reports changed\"") ||
        !st->ext_manager_notice_is_error || st->extensions[1].outbox_backlog != 1 ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_label(ui, ipc, &frame, "Hide warning")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"action\":\"hide\"") || strstr(wire, "\"confirmed\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "extensions-reports"),
        "\"ok\":true,\"extensions\":[{\"id\":\"other\"},{\"id\":\"fixture\",\"name\":\"Fixture\","
        "\"state\":\"ready\",\"enabled\":true,\"has_catalogue\":true,\"outbox_backlog\":1,"
        "\"report_groups\":[{\"target\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
        "\"reason\":\"unbound\",\"count\":1,\"visible\":0,\"can_retry\":false}]}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "Warning hidden") ||
        st->extensions[1].outbox_backlog != 1 || ui->report_warning_box.width > 0.0f) goto done;
    ok = !smoke_frame_has_text(&frame, 0U, "\xE2\x80\x94");

done:
    if (!ok) fprintf(stderr, "smoke-layout: s3d_indicators_pickers_tooltips_ok failed (%s)\n", step);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_click_mgr_hit(mzt_ui *ui, mzt_ipc *ipc, mzt_ext_mgr_hit_kind kind, int ext_idx, int aux_idx) {
    for (int i = ui->ext_mgr_hit_count - 1; i >= 0; --i) {
        const mzt_ext_mgr_hit *h = &ui->ext_mgr_hits[i];
        if (h->kind != kind) continue;
        if (ext_idx >= 0 && h->ext_index != ext_idx) continue;
        if (aux_idx >= 0 && h->aux_index != aux_idx) continue;
        float cx = h->rect.x + h->rect.width * 0.5f;
        float cy = h->rect.y + h->rect.height * 0.5f;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, cx, cy, 1U);
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, cx, cy, 1U);
        return true;
    }
    return false;
}

static bool smoke_has_mgr_hit(const mzt_ui *ui, mzt_ext_mgr_hit_kind kind, int aux_idx) {
    for (int i = 0; i < ui->ext_mgr_hit_count; ++i) {
        if (ui->ext_mgr_hits[i].kind != kind) continue;
        if (aux_idx >= 0 && ui->ext_mgr_hits[i].aux_index != aux_idx) continue;
        return true;
    }
    return false;
}

static const char *smoke_ext_cfg_reply(char *buf, size_t cap, bool enable_cache, const char *quality,
                                       int max_items, const char *region, bool restart_req) {
    int n = snprintf(buf, cap,
        "\"ok\":true,\"extension_id\":\"ext.cfg\",\"restart_required\":%s,"
        "\"settings\":["
        "{\"key\":\"enable_cache\",\"type\":\"bool\",\"label\":\"Enable local cache\","
         "\"description\":\"Store responses for faster browsing.\",\"default\":true},"
        "{\"key\":\"stream_quality\",\"type\":\"choice\",\"label\":\"Preferred quality\","
         "\"description\":\"Upstream stream preference.\",\"default\":\"std\","
         "\"options\":[{\"id\":\"std\",\"label\":\"Standard\"},{\"id\":\"hi\",\"label\":\"High Fidelity\"}]},"
        "{\"key\":\"max_items\",\"type\":\"int\",\"label\":\"Page size\","
         "\"description\":\"Items requested per page.\",\"default\":20,\"min\":10,\"max\":100,\"step\":10},"
        "{\"key\":\"region_tag\",\"type\":\"text\",\"label\":\"Region tag\","
         "\"description\":\"Short region code.\",\"default\":\"en-US\",\"max_length\":8},"
        "{\"key\":\"extra_1\",\"type\":\"bool\",\"label\":\"Extra toggle 1\",\"default\":false},"
        "{\"key\":\"extra_2\",\"type\":\"bool\",\"label\":\"Extra toggle 2\",\"default\":false},"
        "{\"key\":\"extra_3\",\"type\":\"bool\",\"label\":\"Extra toggle 3\",\"default\":false},"
        "{\"key\":\"extra_4\",\"type\":\"bool\",\"label\":\"Extra toggle 4\",\"default\":false},"
        "{\"key\":\"extra_5\",\"type\":\"bool\",\"label\":\"Extra toggle 5\",\"default\":false},"
        "{\"key\":\"extra_6\",\"type\":\"bool\",\"label\":\"Extra toggle 6\",\"default\":false},"
        "{\"key\":\"extra_7\",\"type\":\"bool\",\"label\":\"Extra toggle 7\",\"default\":false},"
        "{\"key\":\"extra_8\",\"type\":\"bool\",\"label\":\"Extra toggle 8\",\"default\":false}"
        "],"
        "\"values\":{\"enable_cache\":%s,\"stream_quality\":\"%s\",\"max_items\":%d,\"region_tag\":\"%s\","
        "\"extra_1\":false,\"extra_2\":false,\"extra_3\":false,\"extra_4\":false,"
        "\"extra_5\":false,\"extra_6\":false,\"extra_7\":false,\"extra_8\":false}",
        restart_req ? "true" : "false", enable_cache ? "true" : "false", quality, max_items, region);
    return (n > 0 && (size_t)n < cap) ? buf : "";
}

static bool smoke_focus_region(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                               umber_frame *frame, int width, int height) {
    /* Restart and validation notices can shorten the scrollable viewport. */
    for (int i = 0; i < 6; ++i) {
        if (smoke_has_mgr_hit(ui, MZT_MGR_HIT_PREF_TEXT, 3))
            return smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_TEXT, -1, 3);
        if (ui->ext_mgr_prefs_scroll_y >= ui->ext_mgr_prefs_max_scroll) return false;
        ui->ext_mgr_prefs_scroll_y += 44;
        if (!mzt_ui_build_frame(ui, width, height, mzt_ipc_get_state(ipc), rnd, frame)) return false;
    }
    return false;
}

static bool smoke_ext_manager_preferences(mzt_renderer *rnd) {
    const int width = 1280, height = 800;
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "handshake";
    char wire[16384];
    char reply_buf[8192];
    char big_reply[16384];
    umber_frame frame;
    if (ui == NULL || ipc == NULL || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    pair[0] = -1;
    int peer = pair[1];
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"index\":0,\"total_count\":0,\"tracks\":[]}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}")) goto done;

    static const char ext_status_reply[] =
        "\"ok\":true,\"storage_ready\":true,\"extensions\":["
        "{\"id\":\"ext.plain\",\"name\":\"Plain Helper\",\"version\":\"1.0.0\",\"state\":\"ready\",\"enabled\":true},"
        "{\"id\":\"ext.cfg\",\"name\":\"Configurable Helper\",\"version\":\"2.1.0\",\"state\":\"ready\",\"enabled\":true}]";

    step = "extensions status and empty preferences";
    mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, NULL);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t ext_status_id = smoke_command_id(wire, "extensions-status");
    uint64_t vault_id = smoke_command_id(wire, "extension-vault-status");
    if (!ext_status_id || !smoke_reply(peer, ipc, ext_status_id, ext_status_reply)) goto done;
    if (vault_id && !smoke_reply(peer, ipc, vault_id, "\"ok\":true,\"backend\":\"keyring\",\"state\":\"ready\"")) {
        goto done;
    }

    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t plain_get_id = smoke_command_id(wire, "extension-settings-get");
    if (!plain_get_id || strstr(wire, "\"extension_id\":\"ext.plain\"") == NULL ||
        !smoke_reply(peer, ipc, plain_get_id,
            "\"ok\":true,\"extension_id\":\"ext.plain\",\"settings\":[],\"values\":{},\"restart_required\":false") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        smoke_has_mgr_hit(ui, MZT_MGR_HIT_EXT_PREFS_OPEN, -1) ||
        ui->ext_mgr_prefs_open) goto done;

    step = "stale extension reply rejection";
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_EXT_ROW, 1, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t cfg_get_1 = smoke_command_id(wire, "extension-settings-get");
    if (!cfg_get_1 || strstr(wire, "\"extension_id\":\"ext.cfg\"") == NULL) goto done;
    /* Switch back to ext.plain before ext.cfg replies, then switch back to ext.cfg */
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_EXT_ROW, 0, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t plain_get_2 = smoke_command_id(wire, "extension-settings-get");
    if (!plain_get_2) goto done;
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_EXT_ROW, 1, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t cfg_get_2 = smoke_command_id(wire, "extension-settings-get");
    if (!cfg_get_2) goto done;
    /* Late reply for ext.plain must be ignored while ext.cfg is active */
    if (!smoke_reply(peer, ipc, plain_get_2,
            "\"ok\":true,\"extension_id\":\"ext.plain\","
            "\"settings\":[{\"key\":\"stale\",\"type\":\"bool\",\"label\":\"Stale\",\"default\":true}],"
            "\"values\":{\"stale\":true},\"restart_required\":false") ||
        strcmp(st->ext_settings.extension_id, "ext.cfg") != 0 ||
        st->ext_settings.loaded) goto done;

    step = "mismatched extension_id reply rejected";
    if (!smoke_reply(peer, ipc, cfg_get_2,
            "\"ok\":true,\"extension_id\":\"ext.other\","
            "\"settings\":[{\"key\":\"wrong\",\"type\":\"bool\",\"label\":\"Wrong\",\"default\":true}],"
            "\"values\":{\"wrong\":true},\"restart_required\":false") ||
        !st->ext_settings.has_error || st->ext_settings.loaded) goto done;

    step = "load valid multi-type scrollable schema without Save button";
    if (!mzt_ipc_ext_settings_get(ipc, "ext.cfg")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t cfg_get_3 = smoke_command_id(wire, "extension-settings-get");
    if (!cfg_get_3 ||
        !smoke_reply(peer, ipc, cfg_get_3,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "std", 20, "en-US", false)) ||
        !st->ext_settings.loaded || st->ext_settings.field_count != 12 ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_has_mgr_hit(ui, MZT_MGR_HIT_EXT_PREFS_OPEN, -1)) goto done;

    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_EXT_PREFS_OPEN, -1, -1) ||
        !ui->ext_mgr_prefs_open ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        ui->ext_mgr_prefs_max_scroll <= 1.0 ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "Extension-global") ||
        smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "Save") ||
        smoke_frame_has_text(&frame, 0U, "\xE2\x80\x94")) goto done;

    gishur_box det_box = {0};
    if (!mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_DETAIL_VP, &det_box)) goto done;
    (void)mzt_ui_handle_wheel(ui, det_box.x + 80.0f, det_box.y + 120.0f, -1.0f, false, true, ipc);
    if (ui->ext_mgr_prefs_scroll_y <= 0.0) goto done;
    ui->ext_mgr_prefs_scroll_y = 0.0;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;

    step = "bool toggle saves immediately, drops stale get, and surfaces restart_required";
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_BOOL, -1, 0) ||
        ui->ext_mgr_prefs_draft[0].b != false || !st->ext_settings.saving) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t bool_set_id = smoke_command_id(wire, "extension-settings-set");
    mzt_json *bool_cmd = smoke_find_command(wire, "extension-settings-set");
    const mzt_json *bool_args = mzt_json_get(bool_cmd, "args");
    const mzt_json *bool_vals = mzt_json_get(bool_args, "values");
    bool bool_wire_ok = bool_set_id != 0ULL &&
        strcmp(mzt_json_str(mzt_json_get(bool_args, "extension_id"), ""), "ext.cfg") == 0 &&
        mzt_json_bool(mzt_json_get(bool_vals, "enable_cache"), true) == false &&
        mzt_json_get(bool_vals, "stream_quality") == NULL &&
        smoke_command_id(wire, "extension-connect") == 0ULL &&
        smoke_command_id(wire, "extension-set-enabled") == 0ULL;
    mzt_json_free(bool_cmd);
    if (!bool_wire_ok) goto done;

    /* Older in-flight get reply arriving while a write is in flight must be dropped */
    if (!smoke_reply(peer, ipc, cfg_get_1,
            "\"ok\":true,\"extension_id\":\"ext.cfg\",\"restart_required\":false,"
            "\"settings\":[{\"key\":\"enable_cache\",\"type\":\"bool\",\"label\":\"Enable local cache\",\"default\":true}],"
            "\"values\":{\"enable_cache\":true}") ||
        !st->ext_settings.saving) goto done;

    if (!smoke_reply(peer, ipc, bool_set_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), false, "std", 20, "en-US", true)) ||
        !st->ext_settings.restart_required ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !ui->ext_mgr_prefs_open || ui->ext_mgr_prefs_dirty ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "Restart required") ||
        smoke_frame_has_text(&frame, 0U, "\xE2\x80\x94")) goto done;

    step = "choice saves immediately and skips unchanged selection";
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_CHOICE, -1, 1) ||
        ui->ext_mgr_prefs_choice_open != 1 ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->ext_mgr_prefs_choice_open >= 0 || !ui->ext_mgr_prefs_open) goto done;
    /* Selecting the current option must not send a write */
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_CHOICE, -1, 1) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_CHOICE_ITEM, 1, 0) ||
        smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) goto done;
    /* Selecting a new option writes immediately */
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_CHOICE, -1, 1) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_CHOICE_ITEM, 1, 1) ||
        ui->ext_mgr_prefs_draft[1].choice_idx != 1 ||
        ui->ext_mgr_prefs_choice_open >= 0) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t ch_set_id = smoke_command_id(wire, "extension-settings-set");
    mzt_json *ch_cmd = smoke_find_command(wire, "extension-settings-set");
    bool ch_wire_ok = ch_set_id != 0ULL &&
        strcmp(mzt_json_str(mzt_json_get(mzt_json_get(mzt_json_get(ch_cmd, "args"), "values"), "stream_quality"), ""),
               "hi") == 0;
    mzt_json_free(ch_cmd);
    if (!ch_wire_ok ||
        !smoke_reply(peer, ipc, ch_set_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), false, "hi", 20, "en-US", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        ui->ext_mgr_prefs_dirty) goto done;

    step = "stepper saves immediately and rejected bool update reverts visibly";
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_INT_INC, -1, 2) ||
        strcmp(ui->ext_mgr_prefs_draft[2].text, "30") != 0) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t step_set_id = smoke_command_id(wire, "extension-settings-set");
    mzt_json *step_cmd = smoke_find_command(wire, "extension-settings-set");
    bool step_wire_ok = step_set_id != 0ULL &&
        mzt_json_i64(mzt_json_get(mzt_json_get(mzt_json_get(step_cmd, "args"), "values"), "max_items"), 0) == 30;
    mzt_json_free(step_cmd);
    if (!step_wire_ok ||
        !smoke_reply(peer, ipc, step_set_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), false, "hi", 30, "en-US", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        ui->ext_mgr_prefs_dirty) goto done;

    /* Rejected toggle reverts to authoritative value and surfaces error notice */
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_BOOL, -1, 0)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t rej_bool_id = smoke_command_id(wire, "extension-settings-set");
    if (!rej_bool_id ||
        !smoke_reply(peer, ipc, rej_bool_id, "\"ok\":false,\"error\":\"Storage is read-only\"") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !ui->ext_mgr_prefs_open || !ui->ext_mgr_prefs_notice_is_error ||
        strstr(ui->ext_mgr_prefs_notice, "Storage is read-only") == NULL ||
        ui->ext_mgr_prefs_draft[0].b != false) goto done;

    step = "typed int validation, Escape revert, Enter commit, and unchanged Enter no-op";
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_TEXT, -1, 2) ||
        ui->ext_mgr_prefs_focus_field != 2) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "999");
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U ||
        ui->ext_mgr_prefs_draft[2].err[0] == '\0') goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U ||
        !ui->ext_mgr_prefs_notice_is_error || ui->ext_mgr_prefs_draft[2].err[0] == '\0' ||
        ui->ext_mgr_prefs_focus_field != 2) goto done;
    /* Escape reverts in-progress text and stays inside Preferences */
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U ||
        !ui->ext_mgr_prefs_open || ui->ext_mgr_prefs_focus_field >= 0 ||
        strcmp(ui->ext_mgr_prefs_draft[2].text, "30") != 0 ||
        ui->ext_mgr_prefs_draft[2].err[0] != '\0') goto done;

    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_TEXT, -1, 2) ||
        ui->ext_mgr_prefs_focus_field != 2) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "50");
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t int_set_id = smoke_command_id(wire, "extension-settings-set");
    mzt_json *int_cmd = smoke_find_command(wire, "extension-settings-set");
    bool int_wire_ok = int_set_id != 0ULL && ui->ext_mgr_prefs_focus_field < 0 &&
        mzt_json_i64(mzt_json_get(mzt_json_get(mzt_json_get(int_cmd, "args"), "values"), "max_items"), 0) == 50;
    mzt_json_free(int_cmd);
    if (!int_wire_ok ||
        !smoke_reply(peer, ipc, int_set_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), false, "hi", 50, "en-US", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        strcmp(ui->ext_mgr_prefs_draft[2].text, "50") != 0 || ui->ext_mgr_prefs_dirty) goto done;
    /* Focusing and pressing Enter with an unchanged value must not write */
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_TEXT, -1, 2)) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U ||
        ui->ext_mgr_prefs_focus_field >= 0) goto done;

    step = "edit the region tag";
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_focus_region(ui, ipc, rnd, &frame, width, height) ||
        ui->ext_mgr_prefs_focus_field != 3) goto done;
    step = "UTF-8 field byte limit";
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9");
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U ||
        ui->ext_mgr_prefs_draft[3].err[0] == '\0') goto done;
    step = "click independent toggle";
    ui->ext_mgr_prefs_scroll_y = 0;
    /* Toggling bool 0 saves bool 0 without sending invalid text 3, and preserves text 3 cue */
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_BOOL, -1, 0)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t bool2_id = smoke_command_id(wire, "extension-settings-set");
    mzt_json *bool2_cmd = smoke_find_command(wire, "extension-settings-set");
    const mzt_json *bool2_vals = mzt_json_get(mzt_json_get(bool2_cmd, "args"), "values");
    bool bool2_ok = bool2_id != 0ULL &&
        mzt_json_bool(mzt_json_get(bool2_vals, "enable_cache"), false) == true &&
        mzt_json_get(bool2_vals, "region_tag") == NULL;
    mzt_json_free(bool2_cmd);
    step = "confirm independent toggle";
    if (!bool2_ok ||
        !smoke_reply(peer, ipc, bool2_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "hi", 50, "en-US", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        ui->ext_mgr_prefs_draft[0].b != true ||
        ui->ext_mgr_prefs_draft[3].err[0] == '\0') goto done;

    step = "rejected text cue";
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    /* Rejected text commit must preserve typed value and show error, allowing retry */
    if (!smoke_focus_region(ui, ipc, rnd, &frame, width, height) ||
        ui->ext_mgr_prefs_focus_field != 3) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "pt-BR");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t rej_txt_id = smoke_command_id(wire, "extension-settings-set");
    step = "text rejection reply";
    if (!rej_txt_id ||
        !smoke_reply(peer, ipc, rej_txt_id, "\"ok\":false,\"error\":\"Disk full\"") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        strcmp(ui->ext_mgr_prefs_draft[3].text, "pt-BR") != 0 ||
        !ui->ext_mgr_prefs_notice_is_error || ui->ext_mgr_prefs_draft[3].err[0] == '\0') goto done;
    if (!smoke_focus_region(ui, ipc, rnd, &frame, width, height)) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    step = "retry rejected text";
    uint64_t retry_txt_id = smoke_command_id(wire, "extension-settings-set");
    if (!retry_txt_id ||
        !smoke_reply(peer, ipc, retry_txt_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "hi", 50, "pt-BR", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        strcmp(ui->ext_mgr_prefs_draft[3].text, "pt-BR") != 0 ||
        ui->ext_mgr_prefs_draft[3].err[0] != '\0' || ui->ext_mgr_prefs_dirty) goto done;

    step = "blur commits on Back, sheet close/reopen, and helper switch";
    if (!smoke_focus_region(ui, ipc, rnd, &frame, width, height)) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "de-DE");
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) goto done;
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_BACK, -1, -1) ||
        ui->ext_mgr_prefs_open) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t back_set_id = smoke_command_id(wire, "extension-settings-set");
    mzt_json *back_cmd = smoke_find_command(wire, "extension-settings-set");
    bool back_ok = back_set_id != 0ULL &&
        strcmp(mzt_json_str(mzt_json_get(mzt_json_get(mzt_json_get(back_cmd, "args"), "values"), "region_tag"), ""),
               "de-DE") == 0;
    mzt_json_free(back_cmd);
    if (!back_ok ||
        !smoke_reply(peer, ipc, back_set_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "hi", 50, "de-DE", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "Restart required") ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_EXT_PREFS_OPEN, -1, -1) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        strcmp(ui->ext_mgr_prefs_draft[3].text, "de-DE") != 0) goto done;

    /* Commit valid text on sheet close, then reopen and verify persisted state */
    if (!smoke_focus_region(ui, ipc, rnd, &frame, width, height)) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "ja-JP");
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) goto done;
    gishur_box close_box = {0};
    if (!mzt_find_box(&ui->last_sheet_gframe, ID_SH_CLOSE, &close_box)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT,
                      close_box.x + close_box.width * 0.5f,
                      close_box.y + close_box.height * 0.5f, 1U);
    send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT,
                      close_box.x + close_box.width * 0.5f,
                      close_box.y + close_box.height * 0.5f, 1U);
    if (ui->active_sheet != MZT_SHEET_NONE) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t close_set_id = smoke_command_id(wire, "extension-settings-set");
    mzt_json *close_cmd = smoke_find_command(wire, "extension-settings-set");
    bool close_ok = close_set_id != 0ULL &&
        strcmp(mzt_json_str(mzt_json_get(mzt_json_get(mzt_json_get(close_cmd, "args"), "values"), "region_tag"), ""),
               "ja-JP") == 0;
    mzt_json_free(close_cmd);
    if (!close_ok ||
        !smoke_reply(peer, ipc, close_set_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "hi", 50, "ja-JP", true))) goto done;

    mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, NULL);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t reopen_status_id = smoke_command_id(wire, "extensions-status");
    uint64_t reopen_vault_id = smoke_command_id(wire, "extension-vault-status");
    uint64_t reopen_get_id = smoke_command_id(wire, "extension-settings-get");
    mzt_json *reopen_get_cmd = smoke_find_command(wire, "extension-settings-get");
    bool reopen_get_ext_ok = reopen_get_id != 0ULL &&
        strcmp(mzt_json_str(mzt_json_get(mzt_json_get(reopen_get_cmd, "args"), "extension_id"), ""), "ext.cfg") == 0;
    mzt_json_free(reopen_get_cmd);
    if (!reopen_status_id || !smoke_reply(peer, ipc, reopen_status_id, ext_status_reply)) goto done;
    if (reopen_vault_id &&
        !smoke_reply(peer, ipc, reopen_vault_id, "\"ok\":true,\"backend\":\"keyring\",\"state\":\"ready\"")) goto done;
    if (!reopen_get_id) {
        mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        reopen_get_id = smoke_command_id(wire, "extension-settings-get");
        reopen_get_cmd = smoke_find_command(wire, "extension-settings-get");
        reopen_get_ext_ok = reopen_get_id != 0ULL &&
            strcmp(mzt_json_str(mzt_json_get(mzt_json_get(reopen_get_cmd, "args"), "extension_id"), ""), "ext.cfg") == 0;
        mzt_json_free(reopen_get_cmd);
    }
    if (!reopen_get_ext_ok ||
        !smoke_reply(peer, ipc, reopen_get_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "hi", 50, "ja-JP", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_EXT_PREFS_OPEN, -1, -1) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        strcmp(ui->ext_mgr_prefs_draft[3].text, "ja-JP") != 0 ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "Restart required")) goto done;

    /* Helper switch commits active valid text for ext.cfg and drops its late reply */
    if (!smoke_focus_region(ui, ipc, rnd, &frame, width, height)) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "fr-FR");
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_EXT_ROW, 0, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t sw_set_id = smoke_command_id(wire, "extension-settings-set");
    uint64_t sw_get_id = smoke_command_id(wire, "extension-settings-get");
    mzt_json *sw_cmd = smoke_find_command(wire, "extension-settings-set");
    bool sw_ok = sw_set_id != 0ULL && sw_get_id != 0ULL &&
        strcmp(mzt_json_str(mzt_json_get(mzt_json_get(sw_cmd, "args"), "extension_id"), ""), "ext.cfg") == 0 &&
        strcmp(mzt_json_str(mzt_json_get(mzt_json_get(mzt_json_get(sw_cmd, "args"), "values"), "region_tag"), ""),
               "fr-FR") == 0;
    mzt_json_free(sw_cmd);
    if (!sw_ok ||
        !smoke_reply(peer, ipc, sw_set_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "hi", 50, "fr-FR", true)) ||
        strcmp(st->ext_settings.extension_id, "ext.plain") != 0 || st->ext_settings.loaded ||
        !smoke_reply(peer, ipc, sw_get_id,
            "\"ok\":true,\"extension_id\":\"ext.plain\",\"settings\":[],\"values\":{},\"restart_required\":false") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_EXT_ROW, 1, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t back_cfg_get_id = smoke_command_id(wire, "extension-settings-get");
    if (!back_cfg_get_id ||
        !smoke_reply(peer, ipc, back_cfg_get_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "hi", 50, "fr-FR", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_EXT_PREFS_OPEN, -1, -1) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        strcmp(ui->ext_mgr_prefs_draft[3].text, "fr-FR") != 0) goto done;

    step = "IPC direct duplicate and type/bounds rejection";
    {
        const char *dup_keys[2] = {"enable_cache", "enable_cache"};
        mzt_ext_setting_value dup_vals[2] = {
            {.type = MZT_EXT_SETTING_BOOL, .b = true},
            {.type = MZT_EXT_SETTING_BOOL, .b = false},
        };
        const char *bad_key[1] = {"max_items"};
        mzt_ext_setting_value bad_val[1] = {{.type = MZT_EXT_SETTING_INT, .i = 500}};
        mzt_ext_setting_value wrong_type[1] = {{.type = MZT_EXT_SETTING_BOOL, .b = true}};
        if (mzt_ipc_ext_settings_set(ipc, "ext.cfg", dup_keys, dup_vals, 2) ||
            mzt_ipc_ext_settings_set(ipc, "ext.cfg", bad_key, bad_val, 1) ||
            mzt_ipc_ext_settings_set(ipc, "ext.cfg", bad_key, wrong_type, 1) ||
            smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) goto done;
    }

    step = "reset sends reset:true, restores defaults, and clamped stepper avoids no-op write";
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_RESET, -1, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t reset_id = smoke_command_id(wire, "extension-settings-set");
    mzt_json *rst_cmd = smoke_find_command(wire, "extension-settings-set");
    const mzt_json *rst_args = mzt_json_get(rst_cmd, "args");
    bool rst_wire_ok = reset_id != 0ULL &&
        strcmp(mzt_json_str(mzt_json_get(rst_args, "extension_id"), ""), "ext.cfg") == 0 &&
        mzt_json_bool(mzt_json_get(rst_args, "reset"), false) == true &&
        mzt_json_get(rst_args, "values") == NULL &&
        smoke_command_id(wire, "extension-connect") == 0ULL &&
        smoke_command_id(wire, "extension-set-enabled") == 0ULL;
    mzt_json_free(rst_cmd);
    if (!rst_wire_ok ||
        !smoke_reply(peer, ipc, reset_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "std", 20, "en-US", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        ui->ext_mgr_prefs_draft[0].b != true ||
        ui->ext_mgr_prefs_draft[1].choice_idx != 0 ||
        strcmp(ui->ext_mgr_prefs_draft[2].text, "20") != 0 ||
        strcmp(ui->ext_mgr_prefs_draft[3].text, "en-US") != 0 ||
        !smoke_frame_has_text(&frame, ID_SH_EXT_DETAIL_VP, "Restart required")) goto done;

    /* Decrement to min=10, then decrement again at min must not send a redundant write */
    if (!smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_INT_DEC, -1, 2)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t dec_id = smoke_command_id(wire, "extension-settings-set");
    if (!dec_id ||
        !smoke_reply(peer, ipc, dec_id,
            smoke_ext_cfg_reply(reply_buf, sizeof(reply_buf), true, "std", 10, "en-US", true)) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        strcmp(ui->ext_mgr_prefs_draft[2].text, "10") != 0 ||
        !smoke_click_mgr_hit(ui, ipc, MZT_MGR_HIT_PREF_INT_DEC, -1, 2) ||
        smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) goto done;

    step = "reject malformed schemas (duplicates, invalid key, >24 fields, unknown type, out of bounds)";
    {
        static const char *const bad_replies[] = {
            /* Duplicate key */
            "\"ok\":true,\"extension_id\":\"ext.cfg\",\"restart_required\":false,"
            "\"settings\":[{\"key\":\"dup\",\"type\":\"bool\",\"label\":\"A\",\"default\":true},"
            "{\"key\":\"dup\",\"type\":\"bool\",\"label\":\"B\",\"default\":false}],\"values\":{\"dup\":true}",
            /* Invalid key character */
            "\"ok\":true,\"extension_id\":\"ext.cfg\",\"restart_required\":false,"
            "\"settings\":[{\"key\":\"bad key!\",\"type\":\"bool\",\"label\":\"A\",\"default\":true}],\"values\":{\"bad key!\":true}",
            /* Unknown type */
            "\"ok\":true,\"extension_id\":\"ext.cfg\",\"restart_required\":false,"
            "\"settings\":[{\"key\":\"tok\",\"type\":\"secret\",\"label\":\"A\",\"default\":\"x\"}],\"values\":{\"tok\":\"x\"}",
            /* Out-of-bounds effective int */
            "\"ok\":true,\"extension_id\":\"ext.cfg\",\"restart_required\":false,"
            "\"settings\":[{\"key\":\"n\",\"type\":\"int\",\"label\":\"N\",\"default\":5,\"min\":1,\"max\":10}],\"values\":{\"n\":99}",
        };
        for (size_t bi = 0U; bi < sizeof(bad_replies) / sizeof(bad_replies[0]); ++bi) {
            if (!mzt_ipc_ext_settings_get(ipc, "ext.cfg")) goto done;
            (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
            uint64_t bid = smoke_command_id(wire, "extension-settings-get");
            if (!bid || !smoke_reply(peer, ipc, bid, bad_replies[bi]) ||
                !st->ext_settings.has_error || st->ext_settings.loaded) goto done;
        }
        /* >24 fields (25 fields) */
        size_t pos = (size_t)snprintf(big_reply, sizeof(big_reply),
            "\"ok\":true,\"extension_id\":\"ext.cfg\",\"restart_required\":false,\"settings\":[");
        for (int fi = 0; fi < 25; ++fi) {
            pos += (size_t)snprintf(big_reply + pos, sizeof(big_reply) - pos,
                "%s{\"key\":\"k%d\",\"type\":\"bool\",\"label\":\"L%d\",\"default\":false}",
                fi > 0 ? "," : "", fi, fi);
        }
        pos += (size_t)snprintf(big_reply + pos, sizeof(big_reply) - pos, "],\"values\":{");
        for (int fi = 0; fi < 25; ++fi) {
            pos += (size_t)snprintf(big_reply + pos, sizeof(big_reply) - pos,
                "%s\"k%d\":false", fi > 0 ? "," : "", fi);
        }
        (void)snprintf(big_reply + pos, sizeof(big_reply) - pos, "}");
        if (!mzt_ipc_ext_settings_get(ipc, "ext.cfg")) goto done;
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        uint64_t b25 = smoke_command_id(wire, "extension-settings-get");
        if (!b25 || !smoke_reply(peer, ipc, b25, big_reply) ||
            !st->ext_settings.has_error || st->ext_settings.loaded) goto done;
    }

    ok = true;

done:
    if (!ok) fprintf(stderr, "smoke-layout: ext_manager_preferences_ok failed (%s)\n", step);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_click_dialog_text(mzt_ui *ui, mzt_ipc *ipc, const umber_frame *frame, const char *label) {
    const size_t length = strlen(label);
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *text = &frame->commands[i];
        if (text->kind != UMBER_TEXT || text->text == NULL || text->length < length ||
            memcmp(text->text, label, length) != 0) continue;
        for (int j = ui->dlg.hit_count - 1; j >= 0; --j) {
            const gishur_box *hit = &ui->dlg.hits[j].rect;
            if (text->x < hit->x || text->x > hit->x + hit->width ||
                text->y < hit->y || text->y >= hit->y + hit->height) continue;
            return mzt_dialogs_handle_pointer_down(ui, hit->x + hit->width * 0.5f,
                                                    hit->y + hit->height * 0.5f, ipc, NULL);
        }
    }
    return false;
}

static bool smoke_kb_click(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd, const char *label) {
    umber_frame frame;
    return mzt_ui_build_frame(ui, 1080, 780, mzt_ipc_get_state(ipc), rnd, &frame) &&
           smoke_click_dialog_text(ui, ipc, &frame, label);
}

static bool smoke_kb_edits(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd) {
    mzt_keybinds before = ui->kb;
    bool demo = ui->demo_mode;
    mzt_ui_set_demo_mode(ui, true);
    bool ok = false;
    char text[128];
    if (!smoke_kb_click(ui, ipc, rnd, "Queue") ||
        !smoke_kb_click(ui, ipc, rnd, "J  x") ||
        !smoke_kb_click(ui, ipc, rnd, "Add chord")) goto done;
    send_key_ev(ui, ipc, SDLK_G, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_H, SDL_KMOD_LCTRL);
    if (!smoke_kb_click(ui, ipc, rnd, "Add key")) goto done;
    send_key_ev(ui, ipc, SDLK_K, SDL_KMOD_NONE);
    if (!smoke_kb_click(ui, ipc, rnd, "Keep") ||
        !smoke_kb_click(ui, ipc, rnd, "Add key")) goto done;
    send_key_ev(ui, ipc, SDLK_K, SDL_KMOD_NONE);
    if (!smoke_kb_click(ui, ipc, rnd, "Reassign") ||
        !mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_up") ||
        !smoke_kb_click(ui, ipc, rnd, "Close") || ui->dlg.active != MZT_DLG_NONE ||
        !mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue")) goto done;
    mzt_kb_format_action_keys(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue", text, sizeof(text));
    if (strcmp(text, "1, Alt+9") != 0) goto done;
    mzt_kb_format_action_keys(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_down", text, sizeof(text));
    if (strcmp(text, "N, Down, Ctrl+N, G, Ctrl+H, K") != 0) goto done;
    mzt_kb_format_action_keys(&ui->kb, MZT_KB_SCOPE_QUEUE, "move_up", text, sizeof(text));
    ok = strcmp(text, "P, Up, Ctrl+P") == 0;
done:
    ui->kb = before;
    mzt_ui_set_demo_mode(ui, demo);
    mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, NULL);
    return ok;
}

static bool smoke_scrobbler_peer(mzt_ipc *ipc, int *peer) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0) return false;
    *peer = pair[1];
    if (!mzt_ipc_attach_socket(ipc, pair[0])) return false;
    (void)smoke_peer_drain(*peer, ipc, NULL, 0);
    return smoke_peer_send_and_poll(*peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}") &&
           smoke_peer_send_and_poll(*peer, ipc, "{\"ok\":true,\"subscribed\":true}") &&
           smoke_peer_send_and_poll(*peer, ipc, "{\"ok\":true}") &&
           smoke_peer_send_and_poll(*peer, ipc, "{\"ok\":true,\"tracks\":[]}") &&
           smoke_peer_send_and_poll(*peer, ipc, "{\"ok\":true}");
}

static bool smoke_scrobbler_status(int peer, mzt_ipc *ipc, const char *first, const char *second) {
    char wire[4096], reply[1024];
    if (!mzt_ipc_fetch_scrobblers(ipc)) return false;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    snprintf(reply, sizeof(reply), "\"ok\":true,\"destinations\":[%s,%s]", first, second);
    return !strstr(wire, "scrobbler-remove") && smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), reply);
}

static const char scrob_id_a[] = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
static const char scrob_a[] = "{\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"name\":\"A\","
    "\"endpoint\":\"https://a.invalid\",\"username\":\"listener\",\"enabled\":true,\"pending\":3}";
static const char scrob_b[] = "{\"id\":\"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb\",\"name\":\"B\","
    "\"enabled\":true,\"pending\":7}";

static bool smoke_scrobbler_edits(mzt_renderer *rnd, bool modal) {
    static const char concurrent[] = "{\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"name\":\"A\","
        "\"endpoint\":\"https://other.invalid\",\"username\":\"other\",\"pending\":3}";
    static const char builtin[] = "{\"id\":\"lastfm\",\"reserved\":true,\"name\":\"Last.fm\",\"pending\":0}";
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = -1;
    bool ok = false;
    char wire[8192];
    umber_frame frame;
    const char *step = "open";
    if (!ui || !ipc || !smoke_scrobbler_peer(ipc, &peer)) goto done;
    mzt_ui_set_view(ui, modal ? MZT_VIEW_LIBRARY : MZT_VIEW_HISTORY);
    if (modal) (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL);
    else ui->history_subtab = 1;
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!pane || !smoke_scrobbler_status(peer, ipc, scrob_a, builtin) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        smoke_click_history(ui, ipc, MZT_HHIT_SCROB_NAME, 1) ||
        !smoke_scrobbler_status(peer, ipc, scrob_b, scrob_a)) goto done;

    step = "stale hits";
    for (int kind = MZT_HHIT_SCROB_TOGGLE; kind <= MZT_HHIT_SCROB_CREDS; ++kind) {
        if (!smoke_click_history(ui, ipc, (mzt_hist_hit_kind)kind, 0) ||
            pane->inline_row >= 0 || ui->dlg.active || smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    }

    enum { NAME, URL, CANCEL, BLANK, UNCHANGED, CHANGED, MISSING, DUPLICATE, REUSED, RECONNECT, SEND_FAILURE };
    int scenario = 0;
    for (; scenario <= SEND_FAILURE; ++scenario) {
        step = "edit";
        bool url = scenario == URL || scenario == CHANGED;
        const char *value = url ? "https://new.invalid" : scenario == BLANK ? " \t" : "Renamed";
        mzt_ui_set_notice(ui, "");
        if (!smoke_scrobbler_status(peer, ipc, scrob_a, scrob_b) ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
            !smoke_click_history(ui, ipc, url ? MZT_HHIT_SCROB_URL : MZT_HHIT_SCROB_NAME, 0) ||
            pane->inline_row != 0 || !pane->inline_input.focused) goto done;
        if (scenario != UNCHANGED) (void)p6_text_input_set_text(&pane->inline_input, value);
        if (scenario == NAME || scenario == URL) {
            step = "reorder and commit";
            if (!smoke_scrobbler_status(peer, ipc, scrob_b, url ? scrob_a : concurrent) ||
                !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) || pane->inline_row != 1 ||
                strcmp(p6_text_input_text(&pane->inline_input), value)) goto done;
            if (url) {
                if (!smoke_click_history(ui, ipc, MZT_HHIT_SCROB_CREDS, 1) ||
                    ui->dlg.active != MZT_DLG_SCROBBLE_CREDS || strcmp(ui->dlg.scrob_edit_id, scrob_id_a)) goto done;
                mzt_dialogs_close(ui, NULL);
            } else {
                send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
            }
            mzt_ui_commit_scrob_inline(ui, ipc, NULL);
            if (pane->inline_row >= 0 || !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
                strchr(wire, '\n') != wire + strlen(wire) - 1 || strstr(ui->status_notice, "Updated")) goto done;
            mzt_json *req = smoke_find_command(wire, "scrobbler-credentials-set");
            const mzt_json *args = mzt_json_get(req, "args");
            bool exact = mzt_json_len(args) == 2 && !strcmp(mzt_json_str(mzt_json_get(args, "id"), ""), scrob_id_a) &&
                         !strcmp(mzt_json_str(mzt_json_get(args, url ? "endpoint" : "name"), ""), value);
            mzt_json_free(req);
            if (!exact || !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobbler-credentials-set"),
                                        "\"ok\":false,\"error\":\"Edit refused\"") || !st->scrobbler_notice_is_error) goto done;
            continue;
        }
        step = "cancel or reject";
        if (scenario == CHANGED && !smoke_scrobbler_status(peer, ipc, concurrent, scrob_b)) goto done;
        if ((scenario == MISSING || scenario == REUSED) && !smoke_scrobbler_status(peer, ipc, scrob_b, builtin)) goto done;
        if (scenario == REUSED && !smoke_scrobbler_status(peer, ipc, scrob_a, scrob_b)) goto done;
        if (scenario == DUPLICATE && !smoke_scrobbler_status(peer, ipc, scrob_a, scrob_a)) goto done;
        if (scenario == RECONNECT || scenario == SEND_FAILURE) {
            close(peer);
            peer = -1;
            if (scenario == RECONNECT && (!smoke_scrobbler_peer(ipc, &peer) ||
                !smoke_scrobbler_status(peer, ipc, scrob_a, scrob_b))) goto done;
        }
        send_key_ev(ui, ipc, scenario == CANCEL ? SDLK_ESCAPE : SDLK_KP_ENTER, SDL_KMOD_NONE);
        mzt_ui_commit_scrob_inline(ui, ipc, NULL);
        if (pane->inline_row >= 0 || (scenario != CANCEL && scenario != UNCHANGED && !ui->status_notice_is_error) ||
            (peer >= 0 && smoke_peer_drain(peer, ipc, wire, sizeof(wire)))) goto done;
    }
    step = "demo tab switch";
    mzt_ipc_load_demo_fixture(ipc);
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_click_history(ui, ipc, MZT_HHIT_SCROB_NAME, 1) || pane->inline_row != 1) goto done;
    (void)p6_text_input_set_text(&pane->inline_input, "Demo name");
    if (!smoke_click_history(ui, ipc, MZT_HHIT_TAB_LOG, -1) || pane->inline_row >= 0 ||
        strcmp(st->scrobblers[1].name, "Demo name") || strcmp(st->scrobblers[0].name, "ListenBrainz")) goto done;
    ok = true;
done:
    if (!ok) fprintf(stderr, "scrobbler edits (%s) failed at %s\n", modal ? "modal" : "view", step);
    if (peer >= 0) close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_selected_listens(mzt_renderer *rnd, bool modal) {
    const char *command = "history-scrobble-selected";
    const char *generation = "localgen_01jf64mth3e8096hxsw7fp9j3r";
    const char *rows = "\"ok\":true,\"total_listens\":3,\"rows\":["
        "{\"id\":0,\"listen_id\":\"listen_0123456789abcdef0123456789\",\"locally_recorded\":true,"
        "\"listened_at_secs\":1710100140,\"time_known\":true,\"track\":{\"title\":\"Repeat\"}},"
        "{\"id\":0,\"listen_id\":\"listen_0123456789abcdef0123456790\",\"locally_recorded\":true,"
        "\"listened_at_secs\":1710100040,\"time_known\":true,\"track\":{\"title\":\"Repeat\"}},"
        "{\"id\":0,\"listen_id\":\"listen_0123456789abcdef0123456791\",\"locally_recorded\":false}]";
    const char *responses[] = {
        "\"ok\":false,\"error\":\"Selection refused\"",
        "\"ok\":true,\"marked\":1,\"destinations\":[\"b\"]",
        "\"ok\":true,\"marked\":3,\"destinations\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]",
        "\"ok\":true,\"marked\":1,\"destinations\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]",
        "\"ok\":true,\"marked\":0,\"destinations\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]"
    };
    const char *messages[] = {"Selection refused", "Could not confirm", "Could not confirm",
                              "Queued 1 new scrobble.", "No new scrobbles queued."};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    int peer = -1;
    bool ok = false;
    char wire[8192];
    umber_frame frame;
    const char *step = "open";
    if (!ui || !ipc || !smoke_scrobbler_peer(ipc, &peer)) goto done;
    snprintf(st->store_generation, sizeof(st->store_generation), "%s", generation);
    mzt_ui_set_view(ui, modal ? MZT_VIEW_LIBRARY : MZT_VIEW_HISTORY);
    if (modal) (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_LOG, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    mzt_hist_dest_toggle(ui, scrob_id_a);
    for (size_t i = 0; i < sizeof(responses) / sizeof(*responses); ++i) {
        step = "refresh cannot transfer a selection by row number";
        mzt_ui_sync_history(ui, ipc, mzt_now_ms());
        if (i && (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
                  !mzt_ui_handle_history_selection_key(ui, ipc, SDLK_A, SDL_KMOD_CTRL) ||
                  ush_selection_count(mzt_ui_active_history_pane(ui)->selection))) goto done;
        step = "scope includes local listens";
        if (!smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
            !strstr(wire, "\"delivery_scope_only\":true") ||
            !smoke_reply(peer, ipc, smoke_history_query(wire, 0, scrob_id_a, NULL), rows) ||
            !smoke_scrobbler_status(peer, ipc, scrob_b, scrob_a) ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) goto done;
        step = "imported selection disabled";
        if (!mzt_ui_handle_history_selection_key(ui, ipc, SDLK_A, SDL_KMOD_CTRL) ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
            smoke_click_history(ui, ipc, MZT_HHIT_BTN_SCROBBLE_SEL, -1) ||
            !smoke_click_history(ui, ipc, MZT_HHIT_ROW, 0) ||
            !mzt_ui_handle_history_selection_key(ui, ipc, SDLK_DOWN, SDL_KMOD_SHIFT) ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) goto done;
        step = "older runtime, stale generation and mixed identity refusal";
        st->history_requires_upgrade = true;
        if (!smoke_click_history(ui, ipc, MZT_HHIT_BTN_SCROBBLE_SEL, -1)) goto done;
        st->history_requires_upgrade = false;
        st->store_generation[9] = '2';
        if (!smoke_click_history(ui, ipc, MZT_HHIT_BTN_SCROBBLE_SEL, -1)) goto done;
        st->store_generation[9] = generation[9];
        st->history_rows[1].id = 52;
        if (!smoke_click_history(ui, ipc, MZT_HHIT_BTN_SCROBBLE_SEL, -1) ||
            smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
        st->history_rows[1].id = 0;
        step = "two plays, one request";
        if (!smoke_click_history(ui, ipc, MZT_HHIT_BTN_SCROBBLE_SEL, -1) ||
            !smoke_click_history(ui, ipc, MZT_HHIT_BTN_SCROBBLE_SEL, -1) ||
            !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) || strchr(wire, '\n') != wire + strlen(wire) - 1 ||
            !strstr(wire, "\"listen_ids\":[\"listen_0123456789abcdef0123456789\",\"listen_0123456789abcdef0123456790\"]") ||
            !strstr(wire, "\"destination_ids\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]") ||
            !strstr(wire, "\"store_generation\":\"localgen_01jf64mth3e8096hxsw7fp9j3r\"") ||
            strstr(wire, "\"ids\":") || strstr(wire, "Repeat")) goto done;
        step = "confirmation";
        uint64_t id = smoke_command_id(wire, command);
        if (!smoke_reply(peer, ipc, id + 999, responses[i]) || !st->backlog_pending ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
            !smoke_frame_has_text(&frame, ID_TOOLBAR_SUMMARY, "Waiting for backlog") ||
            !smoke_reply(peer, ipc, id, responses[i]) || st->backlog_pending ||
            st->backlog_notice_is_error != (i < 3) ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
            !smoke_frame_has_text(&frame, ID_TOOLBAR_SUMMARY, messages[i])) goto done;
    }
    ok = true;
done:
    if (!ok) fprintf(stderr, "selected listens (%s) failed at %s\n", modal ? "modal" : "view", step);
    if (peer >= 0) close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_history_backlog(mzt_renderer *rnd, bool modal) {
    const char *disabled = "{\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"name\":\"A\","
                           "\"enabled\":false,\"pending\":3}";
    const char *command = "scrobbler-clear-backlog";
    const mzt_hist_hit_kind action = MZT_HHIT_BTN_CLEAR_BACKLOG;
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = -1;
    bool ok = false;
    char wire[8192];
    umber_frame frame;
    const char *step = "open";
    if (!ui || !ipc || !smoke_scrobbler_peer(ipc, &peer)) goto done;
    mzt_ui_set_view(ui, modal ? MZT_VIEW_LIBRARY : MZT_VIEW_HISTORY);
    if (modal) (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_LOG, ipc, NULL);
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!pane || !smoke_scrobbler_status(peer, ipc, scrob_b, disabled) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_click_history(ui, ipc, MZT_HHIT_DEST_BTN, -1) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) goto done;

    step = "stale filter hit";
    mzt_popup_rect box = ui->popup_hist_dest_rect;
    if (!smoke_scrobbler_status(peer, ipc, disabled, scrob_b)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, box.x + 10, box.y + 44, 1);
    if (pane->destination_count || smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, box.x + 10, box.y + 44, 1);
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, box.x - 2, box.y, 1);
    if (pane->destination_count != 1 || strcmp(pane->destinations[0], scrob_id_a) ||
        !smoke_click_history(ui, ipc, action, -1) || !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        smoke_command_id(wire, command) || !smoke_scrobbler_status(peer, ipc, disabled, scrob_b) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) goto done;

    step = "one scoped request while awaiting confirmation";
    if (!smoke_click_history(ui, ipc, action, -1) || !smoke_click_history(ui, ipc, action, -1) ||
        !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) || strchr(wire, '\n') != wire + strlen(wire) - 1) goto done;
    mzt_json *request = smoke_find_command(wire, command);
    const mzt_json *args = mzt_json_get(request, "args");
    const mzt_json *targets = mzt_json_get(args, "destination_ids");
    bool scoped = mzt_json_bool(mzt_json_get(args, "require_configured"), false) &&
        mzt_json_len(targets) == 1 && !strcmp(mzt_json_str(mzt_json_at(targets, 0), ""), scrob_id_a);
    mzt_json_free(request);
    uint64_t id = smoke_command_id(wire, command);
    if (!scoped || !id || !smoke_reply(peer, ipc, id + 900, "\"ok\":true,\"cleared\":99") ||
        !st->backlog_pending || st->scrobbler_notice[0] || st->scrobblers[0].pending != 3 ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) || smoke_click_history(ui, ipc, action, -1) ||
        !smoke_frame_has_text(&frame, ID_TOOLBAR_SUMMARY, "Waiting for backlog")) goto done;

    step = "delayed count and reordered status";
    if (!smoke_scrobbler_status(peer, ipc, scrob_b, disabled) ||
        !smoke_reply(peer, ipc, id, "\"ok\":true,\"cleared\":2,\"destinations\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]") ||
        st->backlog_pending || st->scrobblers[1].pending != 3 || !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"),
            "\"ok\":true,\"destinations\":[{\"id\":\"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb\",\"name\":\"B\",\"pending\":7},"
            "{\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"name\":\"A\",\"pending\":1}]") ||
        st->scrobblers[0].pending != 7 || st->scrobblers[1].pending != 1 ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_TOOLBAR_SUMMARY, "Cleared 2 pending")) goto done;

    step = "invalid scopes and refusal";
    const char *invalid[] = {scrob_id_a, "missing"};
    const char *duplicates[] = {scrob_id_a, scrob_id_a};
    if (mzt_ipc_scrobbler_clear_backlog(ipc, invalid, 0) || mzt_ipc_scrobbler_clear_backlog(ipc, invalid, 2) ||
        !mzt_ipc_scrobbler_clear_backlog(ipc, duplicates, 2) || !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !strstr(wire, "\"destination_ids\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, command), "\"ok\":false,\"error\":\"Clear refused\"") ||
        !st->backlog_notice_is_error || !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_TOOLBAR_SUMMARY, "Clear refused")) goto done;
    step = "wrong scope";
    char status[1024];
    snprintf(status, sizeof(status), "\"ok\":true,\"destinations\":[%s,%s]", scrob_a, scrob_b);
    if (!smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), status) ||
        !mzt_ipc_scrobbler_clear_backlog(ipc, duplicates, 1) || !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, command), "\"ok\":true,\"cleared\":3,\"destinations\":[\"b\"]") ||
        !st->backlog_notice_is_error || st->scrobblers[0].pending != 3) goto done;

    step = "retry the displayed destination";
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    if (!smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), status) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_click_history(ui, ipc, MZT_HHIT_BTN_RETRY, -1) || !smoke_click_history(ui, ipc, action, -1) ||
        !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) || strchr(wire, '\n') != wire + strlen(wire) - 1 ||
        !strstr(wire, "\"destination_ids\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobbler-retry-pending"),
                     "\"ok\":true,\"retried\":true,\"destinations\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]") ||
        st->backlog_notice_is_error || st->scrobblers[0].pending != 3 || st->scrobblers[1].pending != 7 ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_TOOLBAR_SUMMARY, "Retry requested")) goto done;

    step = "disconnected request";
    if (!smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), status) ||
        !mzt_ipc_scrobbler_retry_pending(ipc, duplicates, 1)) goto done;
    close(peer);
    peer = -1;
    (void)mzt_ipc_poll(ipc, 1);
    if (st->backlog_pending || !st->backlog_notice_is_error || !strstr(st->backlog_notice, "Connection lost")) goto done;

    step = "demo clear preserves unselected queues and sent counts";
    mzt_ipc_load_demo_fixture(ipc);
    const char *demo[] = {st->scrobblers[1].id, st->scrobblers[2].id};
    if (!mzt_ipc_scrobbler_clear_backlog(ipc, demo + 1, 1) || st->scrobblers[1].pending != 2 ||
        !mzt_ipc_scrobbler_clear_backlog(ipc, demo, 1) || st->scrobblers[1].pending ||
        st->scrobblers[1].queued_count || st->scrobblers[1].sent != 88) goto done;
    step = "offline and disabled demo";
    mzt_ipc_load_demo_fixture(ipc);
    if (!mzt_ipc_scrobblers_set_offline(ipc, true) || !mzt_ipc_scrobbler_retry_pending(ipc, demo, 2) ||
        !st->backlog_notice_is_error || st->scrobblers[1].pending != 2 ||
        !mzt_ipc_scrobblers_set_offline(ipc, false) || !mzt_ipc_scrobbler_retry_pending(ipc, demo + 1, 1) ||
        !st->backlog_notice_is_error || !mzt_ipc_scrobbler_retry_pending(ipc, demo, 2) ||
        st->backlog_notice_is_error || st->scrobblers[1].pending || st->scrobblers[1].queued_count ||
        st->scrobblers[1].sent != 90) goto done;
    ok = true;
done:
    if (!ok) fprintf(stderr, "History backlog (%s) failed at %s\n", modal ? "modal" : "view", step);
    if (peer >= 0) close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_scrobbler_replies(mzt_renderer *rnd, bool modal) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = -1;
    bool ok = false;
    char wire[8192], snapshot[1024];
    umber_frame frame;
    const char *step = "status";
    if (!ui || !ipc || !smoke_scrobbler_peer(ipc, &peer)) goto done;
    mzt_ui_set_view(ui, modal ? MZT_VIEW_LIBRARY : MZT_VIEW_HISTORY);
    if (modal) (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL);
    else ui->history_subtab = 1;
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_scrobbler_status(peer, ipc, scrob_a, scrob_b)) goto done;
    uint64_t revision = st->scrobblers_revision;
    step = "ID array and empty acknowledgement";
    const char *ids[] = {scrob_id_a};
    if (!mzt_ipc_scrobbler_clear_backlog(ipc, ids, 1) || !mzt_ipc_scrobbler_retry_pending(ipc, ids, 1) ||
        !smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    uint64_t clear = smoke_command_id(wire, "scrobbler-clear-backlog");
    uint64_t retry = smoke_command_id(wire, "scrobbler-retry-pending");
    if (!smoke_reply(peer, ipc, clear, "\"ok\":true,\"cleared\":3,\"destinations\":[\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"]") ||
        !smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    uint64_t first = smoke_command_id(wire, "scrobblers-status");
    if (!first || !smoke_reply(peer, ipc, retry, "\"ok\":true,\"retried\":true,\"destinations\":[]") ||
        !st->backlog_notice_is_error || st->scrobbler_count != 2 || strcmp(st->scrobblers[0].id, scrob_id_a) ||
        st->scrobblers_revision != revision || st->scrobblers_read != MZT_READ_LOADING ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SCROB_ROW_BASE + 2U, "A") ||
        !smoke_frame_has_text(&frame, ID_SCROB_ROW_BASE + 12U, "B")) goto done;
    step = "one coalesced follow-up";
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (smoke_command_id(wire, "scrobblers-status") ||
        !smoke_reply(peer, ipc, first, "\"ok\":true,\"destinations\":[]") || st->scrobbler_count != 2 ||
        !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) || strchr(wire, '\n') != wire + strlen(wire) - 1) goto done;
    uint64_t follow = smoke_command_id(wire, "scrobblers-status");
    step = "newest full list wins";
    if (!follow || !mzt_ipc_fetch_scrobblers(ipc) || !smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    snprintf(snapshot, sizeof(snapshot), "\"ok\":true,\"destinations\":[%s,%s]", scrob_b, scrob_a);
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), snapshot) ||
        !smoke_reply(peer, ipc, follow, "\"ok\":true,\"offline\":true,\"destinations\":[]") ||
        st->scrobblers_offline || st->scrobbler_count != 2 || strcmp(st->scrobblers[0].name, "B")) goto done;
    step = "invalid full list and retained refusal";
    if (!mzt_ipc_scrobbler_retry_pending(ipc, ids, 1) || !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobbler-retry-pending"),
                     "\"ok\":false,\"error\":\"Retry refused\"") ||
        !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_command_id(wire, "scrobblers-status") ||
        !smoke_scrobbler_status(peer, ipc, scrob_a, "\"id\"") || st->scrobblers_read != MZT_READ_ERROR ||
        st->scrobbler_count != 2 || strcmp(st->scrobblers[0].name, "B") ||
        !mzt_ipc_retry_read(ipc, MZT_READ_SCOPE_SCROBBLERS) || !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), "\"ok\":true,\"destinations\":[]") ||
        st->scrobblers_read != MZT_READ_READY || st->scrobbler_count || !st->scrobbler_notice_is_error ||
        strcmp(st->scrobbler_notice, "Retry refused")) goto done;
    ok = true;
done:
    if (!ok) fprintf(stderr, "scrobbler replies (%s) failed at %s\n", modal ? "modal" : "view", step);
    if (peer >= 0) close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static uint64_t smoke_switch_request(int peer, mzt_ipc *ipc, bool offline, bool value) {
    char wire[2048];
    if (!smoke_peer_drain(peer, ipc, wire, sizeof(wire)) || strchr(wire, '\n') != wire + strlen(wire) - 1) return 0;
    mzt_json *req = smoke_find_command(wire, offline ? "scrobblers-set-offline" : "scrobbler-set-enabled");
    const mzt_json *args = mzt_json_get(req, "args");
    bool exact = mzt_json_len(args) == (offline ? 1U : 2U) &&
        mzt_json_bool(mzt_json_get(args, offline ? "offline" : "enabled"), !value) == value &&
        (offline || !strcmp(mzt_json_str(mzt_json_get(args, "id"), ""), scrob_id_a));
    uint64_t rid = mzt_json_u64(mzt_json_get(req, "request_id"), 0);
    mzt_json_free(req);
    return exact ? rid : 0;
}

static bool smoke_scrobbler_switches(mzt_renderer *rnd, bool modal, bool offline) {
    const char *refusal = "\"ok\":false,\"error\":\"Switch refused\"";
    const char *accept = offline ? "\"ok\":true,\"offline\":true" :
        "\"ok\":true,\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"enabled\":false";
    const char *reverse = offline ? "\"ok\":true,\"offline\":false" :
        "\"ok\":true,\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"enabled\":true";
    mzt_hist_hit_kind hit = offline ? MZT_HHIT_SCROB_OFFLINE : MZT_HHIT_SCROB_TOGGLE;
    int row = offline ? -1 : 0;
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = -1;
    bool ok = false;
    char wire[4096];
    umber_frame frame;
    const char *step = "status";
    if (!ui || !ipc || !smoke_scrobbler_peer(ipc, &peer)) goto done;
    mzt_ui_set_view(ui, modal ? MZT_VIEW_LIBRARY : MZT_VIEW_HISTORY);
    if (modal) (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL);
    else ui->history_subtab = 1;
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, NULL, 0);

    enum { REFUSE, REVERSE, LATE_SUCCESS, SUCCESS, MISMATCH, NEW_STATUS, DISCONNECT, CLOSED };
    for (int scenario = REFUSE; scenario <= CLOSED; ++scenario) {
        if (!smoke_scrobbler_status(peer, ipc, scrob_a, scrob_b) ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) goto done;
        step = "click";
        if (scenario == CLOSED) {
            close(peer);
            peer = -1;
        }
        if (!smoke_click_history(ui, ipc, hit, row) || !st->scrobblers[0].enabled || st->scrobblers_offline) goto done;
        if (scenario == CLOSED) {
            if (!st->scrobbler_notice_is_error || !strstr(st->scrobbler_notice, "Could not send") ||
                st->scrobbler_toggles_pending) goto done;
            break;
        }
        uint64_t first = smoke_switch_request(peer, ipc, offline, offline);
        if (!first || st->scrobbler_toggles_pending != 1 ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
            !smoke_frame_has_text(&frame, 0, "Waiting for scrobbler settings") || ui->scrobbler_offline_mode) goto done;
        if (scenario == REFUSE) {
            step = "refusal";
            if (!smoke_reply(peer, ipc, first, refusal) || !st->scrobbler_notice_is_error) goto done;
        } else if (scenario == REVERSE || scenario == LATE_SUCCESS) {
            step = "two clicks and late first reply";
            if (offline) (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_OFFLINE, ipc, NULL);
            else if (!smoke_click_history(ui, ipc, hit, row)) goto done;
            uint64_t second = smoke_switch_request(peer, ipc, offline, !offline);
            if (!second || second == first || !smoke_reply(peer, ipc, second, reverse) ||
                !smoke_reply(peer, ipc, first, scenario == REVERSE ? refusal : accept) ||
                st->scrobbler_notice_is_error) goto done;
        } else if (scenario == SUCCESS) {
            step = "acknowledged switch";
            if (!smoke_reply(peer, ipc, first, accept) || st->scrobbler_notice_is_error ||
                st->scrobblers_offline != offline || st->scrobblers[0].enabled != offline ||
                !st->scrobblers[1].enabled || !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
                ui->scrobbler_offline_mode != offline) goto done;
        } else if (scenario == MISMATCH) {
            step = "wrong acknowledgement";
            const char *wrong = offline ? reverse :
                "\"ok\":true,\"id\":\"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb\",\"enabled\":false";
            if (!smoke_reply(peer, ipc, first, wrong) || !st->scrobbler_notice_is_error) goto done;
        } else if (scenario == NEW_STATUS) {
            step = "push or reordered full status before late acknowledgement";
            if (offline) {
                if (!smoke_peer_send_and_poll(peer, ipc, "{\"type\":\"delta\",\"domain\":\"scrobble\",\"offline\":false}"))
                    goto done;
            } else if (!smoke_scrobbler_status(peer, ipc, scrob_b, scrob_a)) goto done;
            if (!smoke_reply(peer, ipc, first, accept)) goto done;
        } else if (scenario == DISCONNECT) {
            step = "disconnect and reconnect";
            close(peer);
            peer = -1;
            (void)mzt_ipc_poll(ipc, 0);
            if (!st->scrobbler_notice_is_error || st->scrobbler_toggles_pending || st->scrobblers_offline ||
                !st->scrobblers[0].enabled || !smoke_scrobbler_peer(ipc, &peer)) goto done;
            mzt_ui_sync_history(ui, ipc, mzt_now_ms());
            (void)smoke_peer_drain(peer, ipc, NULL, 0);
            continue;
        }
        if (st->scrobbler_toggles_pending || !st->scrobblers[1].enabled ||
            (scenario != SUCCESS && (!st->scrobblers[0].enabled || st->scrobblers_offline))) goto done;
        step = "authoritative refresh";
        if (!smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
        uint64_t refresh = smoke_command_id(wire, "scrobblers-status");
        char status[1024];
        snprintf(status, sizeof(status), "\"ok\":true,\"offline\":false,\"destinations\":[%s,%s]", scrob_a, scrob_b);
        if (!smoke_reply(peer, ipc, refresh, status) || !st->scrobblers[0].enabled || st->scrobblers_offline ||
            (scenario == REFUSE && !st->scrobbler_notice_is_error)) goto done;
        mzt_ui_sync_history(ui, ipc, mzt_now_ms());
        (void)smoke_peer_drain(peer, ipc, NULL, 0);
    }
    step = "demo switch";
    mzt_ipc_load_demo_fixture(ipc);
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_click_history(ui, ipc, hit, row) || st->scrobblers_offline != offline ||
        st->scrobblers[0].enabled != offline || st->scrobbler_toggles_pending) goto done;
    ok = true;
done:
    if (!ok) fprintf(stderr, "scrobbler switch (%s, %s) failed at %s\n",
                     modal ? "modal" : "view", offline ? "Offline" : "enabled", step);
    if (peer >= 0) close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_boxes_overlap(const gishur_box *a, const gishur_box *b) {
    return a->x + a->width > b->x + 0.5f && b->x + b->width > a->x + 0.5f &&
           a->y + a->height > b->y + 0.5f && b->y + b->height > a->y + 0.5f;
}

static bool smoke_hist_find_hit(const mzt_ui *ui, mzt_hist_hit_kind kind, int row, gishur_box *out_rect) {
    for (int i = 0; i < ui->hist_hit_count; ++i) {
        const mzt_hist_hit *h = &ui->hist_hits[i];
        if (h->kind != kind || (row >= 0 && h->index != row)) continue;
        if (out_rect != NULL) *out_rect = h->rect;
        return true;
    }
    return false;
}

static bool smoke_scrobbler_geometry_ok(mzt_ui *ui, const mzt_ipc_state *st, mzt_renderer *rnd) {
    static const int sizes[][2] = {{1280, 800}, {720, 620}, {500, 600}, {440, 600}};
    umber_frame frame;
    for (size_t si = 0U; si < sizeof(sizes) / sizeof(sizes[0]); ++si) {
        if (!mzt_ui_build_frame(ui, sizes[si][0], sizes[si][1], st, rnd, &frame)) return false;
        if (!smoke_frame_has_text(&frame, ID_SCROB_ROW_BASE + 2U, "ListenBrainz") ||
            !smoke_frame_has_text(&frame, ID_SCROB_ROW_BASE + 12U, "Koito") ||
            !smoke_frame_has_text(&frame, ID_SCROB_ROW_BASE + 13U, "https://koito.invalid/apis/listenbrainz/1") ||
            !smoke_frame_has_text(&frame, ID_SCROB_ROW_BASE + 22U, "Last.fm") ||
            smoke_frame_has_text(&frame, 0U, "api.listenbrainz.org") ||
            smoke_frame_has_text(&frame, 0U, "ws.audioscrobbler.com") ||
            smoke_frame_has_text(&frame, 0U, "\xE2\x80\x94")) return false;
        if (smoke_hist_find_hit(ui, MZT_HHIT_SCROB_NAME, 0, NULL) ||
            smoke_hist_find_hit(ui, MZT_HHIT_SCROB_URL, 0, NULL) ||
            smoke_hist_find_hit(ui, MZT_HHIT_SCROB_REMOVE, 0, NULL) ||
            smoke_hist_find_hit(ui, MZT_HHIT_SCROB_NAME, 2, NULL) ||
            smoke_hist_find_hit(ui, MZT_HHIT_SCROB_URL, 2, NULL) ||
            smoke_hist_find_hit(ui, MZT_HHIT_SCROB_REMOVE, 2, NULL)) return false;
        gishur_box b_name = {0}, b_url = {0};
        if (!smoke_hist_find_hit(ui, MZT_HHIT_SCROB_TOGGLE, 0, NULL) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_CREDS, 0, NULL) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_TEST, 0, NULL) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_TOGGLE, 2, NULL) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_CREDS, 2, NULL) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_TEST, 2, NULL) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_NAME, 1, &b_name) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_URL, 1, &b_url) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_REMOVE, 1, NULL) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_ADD, -1, NULL) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_OFFLINE, -1, NULL) ||
            !smoke_hist_find_hit(ui, MZT_HHIT_SCROB_LASTFM_API, -1, NULL) ||
            smoke_boxes_overlap(&b_name, &b_url)) return false;
        for (int a = 0; a < ui->hist_hit_count; ++a) {
            const mzt_hist_hit *ha = &ui->hist_hits[a];
            if (ha->kind == MZT_HHIT_NONE || ha->kind >= MZT_HHIT_BF_SVC) continue;
            if (ha->rect.width <= 0.0f || ha->rect.height <= 0.0f) return false;
            for (int b = a + 1; b < ui->hist_hit_count; ++b) {
                const mzt_hist_hit *hb = &ui->hist_hits[b];
                if (hb->kind == MZT_HHIT_NONE || hb->kind >= MZT_HHIT_BF_SVC) continue;
                if (smoke_boxes_overlap(&ha->rect, &hb->rect)) return false;
            }
        }
    }
    return true;
}

static bool smoke_history_footer_geometry_ok(mzt_ui *ui, const mzt_ipc_state *st, mzt_renderer *rnd) {
    static const int sizes[][2] = {{1280, 800}, {720, 620}, {500, 600}, {440, 600}};
    umber_frame frame;
    for (size_t si = 0U; si < sizeof(sizes) / sizeof(sizes[0]); ++si) {
        if (!mzt_ui_build_frame(ui, sizes[si][0], sizes[si][1], st, rnd, &frame)) return false;
        for (int a = 0; a < ui->hist_hit_count; ++a) {
            const mzt_hist_hit *ha = &ui->hist_hits[a];
            if (ha->control < MZT_HHIT_BTN_SCROBBLE_SEL || ha->control > MZT_HHIT_BTN_REFRESH) continue;
            for (int b = a + 1; b < ui->hist_hit_count; ++b) {
                const mzt_hist_hit *hb = &ui->hist_hits[b];
                if (hb->control < MZT_HHIT_BTN_SCROBBLE_SEL || hb->control > MZT_HHIT_BTN_REFRESH) continue;
                if (smoke_boxes_overlap(&ha->rect, &hb->rect)) return false;
            }
        }
    }
    return true;
}

static bool smoke_scrobbler_panel_layout(mzt_renderer *rnd, bool modal) {
    static const char lb[] = "{\"id\":\"listenbrainz\",\"reserved\":true,\"name\":\"ListenBrainz\","
        "\"endpoint\":\"https://api.listenbrainz.org/1\",\"username\":\"listener\",\"health\":\"good\","
        "\"enabled\":true,\"authenticated\":true,\"pending\":0}";
    static const char custom[] = "{\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"name\":\"Koito\","
        "\"endpoint\":\"https://koito.invalid/apis/listenbrainz/1\",\"health\":\"good\","
        "\"enabled\":true,\"authenticated\":true,\"pending\":2}";
    static const char busy_custom[] = "{\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"name\":\"Koito\","
        "\"endpoint\":\"https://koito.invalid/apis/listenbrainz/1\",\"health\":\"busy\","
        "\"enabled\":true,\"authenticated\":true,\"pending\":2}";
    static const char lfm[] = "{\"id\":\"lastfm\",\"reserved\":true,\"name\":\"Last.fm\","
        "\"endpoint\":\"https://ws.audioscrobbler.com/2.0/\",\"enabled\":false,\"authenticated\":false,\"pending\":0}";
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = -1;
    bool ok = false;
    char wire[8192], reply[2048];
    umber_frame frame;
    const char *step = "open";
    if (!ui || !ipc || !smoke_scrobbler_peer(ipc, &peer)) goto done;
    mzt_ui_set_view(ui, modal ? MZT_VIEW_LIBRARY : MZT_VIEW_HISTORY);
    if (modal) (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL);
    else ui->history_subtab = 1;
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!pane || !mzt_ipc_fetch_scrobblers(ipc) || !smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    snprintf(reply, sizeof(reply), "\"ok\":true,\"destinations\":[%s,%s,%s]", lb, custom, lfm);
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), reply)) goto done;

    step = "normal and compact scrobblers geometry";
    if (!smoke_scrobbler_geometry_ok(ui, st, rnd)) goto done;

    step = "compact history footer geometry";
    if (!smoke_click_history(ui, ipc, MZT_HHIT_TAB_LOG, -1)) goto done;
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_history_footer_geometry_ok(ui, st, rnd)) goto done;
    if (!smoke_click_history(ui, ipc, MZT_HHIT_TAB_SCROB, -1) ||
        !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), reply) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) goto done;

    step = "utf8 blur commit name only";
    gishur_box tlog = {0};
    if (!smoke_hist_find_hit(ui, MZT_HHIT_TAB_LOG, -1, &tlog) ||
        !smoke_click_history(ui, ipc, MZT_HHIT_SCROB_NAME, 1) ||
        pane->inline_row != 1 || pane->inline_field != 0 || !pane->inline_input.focused) goto done;
    (void)p6_text_input_set_text(&pane->inline_input, "  Koito");
    send_text_ev(ui, ipc, " \xC2\xB7 \xE6\x9D\xB1\xE4\xBA\xAC  ");
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, tlog.x + 12.0f, tlog.y + tlog.height + 16.0f, 1);
    if (pane->inline_row >= 0 || !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        strchr(wire, '\n') != wire + strlen(wire) - 1) goto done;
    mzt_json *req = smoke_find_command(wire, "scrobbler-credentials-set");
    const mzt_json *args = mzt_json_get(req, "args");
    bool exact = mzt_json_len(args) == 2U &&
                 strcmp(mzt_json_str(mzt_json_get(args, "id"), ""), scrob_id_a) == 0 &&
                 strcmp(mzt_json_str(mzt_json_get(args, "name"), ""), "Koito \xC2\xB7 \xE6\x9D\xB1\xE4\xBA\xAC") == 0;
    mzt_json_free(req);
    if (!exact || !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobbler-credentials-set"),
                               "\"ok\":false,\"error\":\"Deferred\"")) goto done;

    step = "esc cancels url and switching commits url only";
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_click_history(ui, ipc, MZT_HHIT_SCROB_URL, 1) ||
        pane->inline_row != 1 || pane->inline_field != 1 || !pane->inline_input.focused) goto done;
    (void)p6_text_input_set_text(&pane->inline_input, "https://cancelled.invalid/1");
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (pane->inline_row >= 0 || smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    if (!smoke_click_history(ui, ipc, MZT_HHIT_SCROB_URL, 1) || pane->inline_field != 1) goto done;
    (void)p6_text_input_set_text(&pane->inline_input, "  https://koito-new.invalid/1  ");
    if (!smoke_click_history(ui, ipc, MZT_HHIT_SCROB_NAME, 1) ||
        pane->inline_row != 1 || pane->inline_field != 0 || !pane->inline_input.focused ||
        !smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        strchr(wire, '\n') != wire + strlen(wire) - 1) goto done;
    req = smoke_find_command(wire, "scrobbler-credentials-set");
    args = mzt_json_get(req, "args");
    exact = mzt_json_len(args) == 2U &&
            strcmp(mzt_json_str(mzt_json_get(args, "id"), ""), scrob_id_a) == 0 &&
            strcmp(mzt_json_str(mzt_json_get(args, "endpoint"), ""), "https://koito-new.invalid/1") == 0;
    mzt_json_free(req);
    if (!exact || !smoke_reply(peer, ipc, smoke_command_id(wire, "scrobbler-credentials-set"),
                               "\"ok\":false,\"error\":\"Deferred\"")) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);

    step = "busy custom server not editable";
    if (!smoke_scrobbler_status(peer, ipc, lb, busy_custom) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        smoke_hist_find_hit(ui, MZT_HHIT_SCROB_NAME, 1, NULL) ||
        smoke_hist_find_hit(ui, MZT_HHIT_SCROB_URL, 1, NULL)) goto done;
    ok = true;
done:
    if (!ok) fprintf(stderr, "scrobbler panel layout (%s) failed at %s\n", modal ? "modal" : "view", step);
    if (peer >= 0) close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_find_hist_hit(const mzt_ui *ui, mzt_hist_hit_kind kind, gishur_box *out) {
    for (int i = 0; i < ui->hist_hit_count; ++i) {
        const mzt_hist_hit *hit = &ui->hist_hits[i];
        if (hit->kind == kind) {
            if (out != NULL) {
                *out = hit->rect;
            }
            return true;
        }
    }
    return false;
}


static bool smoke_click_threshold(mzt_ui *ui, mzt_ipc *ipc, mzt_hist_hit_kind kind) {
    gishur_box box = {0};
    if (!smoke_find_hist_hit(ui, kind, &box)) {
        return false;
    }
    float cx = box.x + box.width * 0.5f;
    float cy = box.y + box.height * 0.5f;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, cx, cy, 1U);
    send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, cx, cy, 1U);
    return true;
}

static bool smoke_scrobbler_status_threshold(int peer, mzt_ipc *ipc, int percent, int seconds,
                                             const char *first, const char *second) {
    char wire[4096];
    char reply[1024];
    if (!mzt_ipc_fetch_scrobblers(ipc)) {
        return false;
    }
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    snprintf(reply, sizeof(reply),
             "\"ok\":true,\"scrobble_percent\":%d,\"scrobble_min_secs\":%d,\"destinations\":[%s,%s]",
             percent, seconds, first, second);
    return smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), reply);
}

static uint64_t smoke_threshold_request(int peer, mzt_ipc *ipc, int want_pct, int want_secs) {
    char wire[4096];
    size_t n = smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (n == 0U) {
        return 0U;
    }
    const char *nl = strchr(wire, '\n');
    if (nl == NULL || nl != wire + n - 1U) {
        return 0U;
    }
    mzt_json *msg = mzt_json_parse(wire, n);
    if (msg == NULL) {
        return 0U;
    }
    uint64_t rid = mzt_json_u64(mzt_json_get(msg, "request_id"), 0U);
    const mzt_json *args = mzt_json_get(msg, "args");
    bool matches = !strcmp(mzt_json_str(mzt_json_get(msg, "command"), ""), "scrobblers-set-threshold") &&
                   args && args->type == MZT_JSON_OBJECT && args->u.obj.len == 2U &&
                   mzt_json_i64(mzt_json_get(args, "scrobble_percent"), -1) == want_pct &&
                   mzt_json_i64(mzt_json_get(args, "scrobble_min_secs"), -1) == want_secs;
    mzt_json_free(msg);
    return matches ? rid : 0U;
}

static bool smoke_threshold_ack(int peer, mzt_ipc *ipc, uint64_t rid, int pct, int secs) {
    char reply[512];
    char wire[4096];
    snprintf(reply, sizeof(reply), "\"ok\":true,\"scrobble_percent\":%d,\"scrobble_min_secs\":%d", pct, secs);
    if (!smoke_reply(peer, ipc, rid, reply)) {
        return false;
    }
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) > 0U) {
        uint64_t status_id = smoke_command_id(wire, "scrobblers-status");
        if (status_id == 0U) {
            return false;
        }
        char status_reply[1024];
        snprintf(status_reply, sizeof(status_reply),
                 "\"ok\":true,\"scrobble_percent\":%d,\"scrobble_min_secs\":%d,"
                 "\"destinations\":[%s,%s]",
                 pct, secs, scrob_a, scrob_b);
        if (!smoke_reply(peer, ipc, status_id, status_reply)) {
            return false;
        }
    }
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st->scrobble_percent != pct || st->scrobble_min_secs != secs) {
        if (!smoke_scrobbler_status_threshold(peer, ipc, pct, secs, scrob_a, scrob_b)) {
            return false;
        }
    }
    return st->scrobble_percent == pct && st->scrobble_min_secs == secs;
}

static bool smoke_threshold_compact_layout(mzt_ui *ui, const mzt_ipc_state *st,
                                           mzt_renderer *rnd, bool modal) {
    int win_w = modal ? 548 : 500;
    umber_frame frame;
    if (!mzt_ui_build_frame(ui, win_w, 600, st, rnd, &frame)) {
        return false;
    }
    const mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    if (pane == NULL) {
        return false;
    }
    gishur_box panel = {0};
    if (modal) {
        panel = (gishur_box){ui->popup_modal_rect.x, ui->popup_modal_rect.y,
                             ui->popup_modal_rect.w, ui->popup_modal_rect.h,
                             gishur_attach_idx_invalid(), 0U};
    } else if (!mzt_ui_find_node_box(ui, ID_CENTER_PANE, &panel)) {
        return false;
    }
    const mzt_hist_hit_kind kinds[5] = {
        MZT_HHIT_BF_SVC, MZT_HHIT_BF_START, MZT_HHIT_BF_RESET,
        MZT_HHIT_SCROB_THRESH_PCT, MZT_HHIT_SCROB_THRESH_SECS,
    };
    gishur_box boxes[5] = {0};
    const gishur_box vp = pane->tabs[1].viewport;
    float content_bottom = panel.y + panel.height - 40.0f;
    for (int i = 0; i < 5; ++i) {
        if (!smoke_find_hist_hit(ui, kinds[i], &boxes[i])) {
            return false;
        }
        if (boxes[i].width <= 4.0f || boxes[i].height <= 4.0f) {
            return false;
        }
        if (boxes[i].x < panel.x - 0.5f || boxes[i].x + boxes[i].width > panel.x + panel.width + 0.5f) {
            return false;
        }
        if (boxes[i].y < vp.y + vp.height - 0.5f || boxes[i].y + boxes[i].height > content_bottom + 0.5f) {
            return false;
        }
    }
    for (int i = 0; i < 5; ++i) {
        for (int j = i + 1; j < 5; ++j) {
            if (smoke_boxes_overlap(&boxes[i], &boxes[j])) {
                return false;
            }
        }
    }
    /* At 500px width threshold wraps below backfill buttons on row 2. */
    return boxes[3].y >= boxes[0].y + boxes[0].height && boxes[4].y >= boxes[0].y + boxes[0].height;
}

static bool smoke_threshold_typing_and_validation(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                                                  int peer, bool modal) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    umber_frame frame;
    char wire[4096];
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SCROB_THRESH_LBL, "Threshold") ||
        !smoke_frame_has_text(&frame, ID_SCROB_THRESH_PCT, "50%") ||
        !smoke_frame_has_text(&frame, ID_SCROB_THRESH_OR, "or") ||
        !smoke_frame_has_text(&frame, ID_SCROB_THRESH_SECS, "240 s")) {
        return false;
    }

    /* Click pct, type, arrow keys (no transient writes), Enter commits once. */
    if (!smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_PCT) ||
        pane->thresh_field != MZT_THRESH_PERCENT || !pane->thresh_input.focused ||
        !p6_text_input_has_selection(&pane->thresh_input)) {
        return false;
    }
    send_text_ev(ui, ipc, "75");
    send_key_ev(ui, ipc, SDLK_UP, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_NONE);
    if (strcmp(p6_text_input_text(&pane->thresh_input), "75") != 0 ||
        smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    uint64_t rid = smoke_threshold_request(peer, ipc, 75, 240);
    if (rid == 0U || pane->thresh_field != MZT_THRESH_NONE ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SCROB_THRESH_PCT, "50%")) {
        return false;
    }
    if (!smoke_threshold_ack(peer, ipc, rid, 75, 240) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SCROB_THRESH_PCT, "75%")) {
        return false;
    }

    /* Escape reverts without writing. */
    if (!smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_SECS) ||
        pane->thresh_field != MZT_THRESH_SECONDS) {
        return false;
    }
    send_text_ev(ui, ipc, "180");
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (pane->thresh_field != MZT_THRESH_NONE ||
        smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }

    /* Blur submits seconds once. */
    if (!smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_SECS) ||
        pane->thresh_field != MZT_THRESH_SECONDS) {
        return false;
    }
    send_text_ev(ui, ipc, "300");
    float blur_x = modal ? (ui->popup_modal_rect.x + 12.0f) : 12.0f;
    float blur_y = pane->tabs[1].viewport.y + 4.0f;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, blur_x, blur_y, 1U);
    send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, blur_x, blur_y, 1U);
    rid = smoke_threshold_request(peer, ipc, 75, 300);
    if (rid == 0U || pane->thresh_field != MZT_THRESH_NONE ||
        !smoke_threshold_ack(peer, ipc, rid, 75, 300) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SCROB_THRESH_SECS, "300 s")) {
        return false;
    }

    /* Unchanged submit does not write and sets no error. */
    mzt_ui_set_notice(ui, "");
    if (!smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_PCT)) {
        return false;
    }
    send_key_ev(ui, ipc, SDLK_KP_ENTER, SDL_KMOD_NONE);
    return pane->thresh_field == MZT_THRESH_NONE && !ui->status_notice_is_error &&
           smoke_peer_drain(peer, ipc, wire, sizeof(wire)) == 0U;
}

static bool smoke_threshold_invalid_inputs(mzt_ui *ui, mzt_ipc *ipc, int peer) {
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    char wire[4096];
    static const char *const bad_pct[] = {"0", "101", "-5", "12.5", "abc", "", "9999999999"};
    for (size_t i = 0U; i < sizeof(bad_pct) / sizeof(bad_pct[0]); ++i) {
        mzt_ui_set_notice(ui, "");
        if (!smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_PCT)) {
            return false;
        }
        (void)p6_text_input_set_text(&pane->thresh_input, bad_pct[i]);
        send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
        if (pane->thresh_field != MZT_THRESH_NONE || !ui->status_notice_is_error ||
            smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
            return false;
        }
    }
    static const char *const bad_secs[] = {"0", "3601", "-1", "240s", ""};
    for (size_t i = 0U; i < sizeof(bad_secs) / sizeof(bad_secs[0]); ++i) {
        mzt_ui_set_notice(ui, "");
        if (!smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_SECS)) {
            return false;
        }
        (void)p6_text_input_set_text(&pane->thresh_input, bad_secs[i]);
        send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
        if (pane->thresh_field != MZT_THRESH_NONE || !ui->status_notice_is_error ||
            smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
            return false;
        }
    }
    return true;
}

static bool smoke_threshold_drag_and_wheel(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd, int peer) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    umber_frame frame;
    char wire[4096];
    gishur_box pct_b = {0};
    gishur_box secs_b = {0};
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_find_hist_hit(ui, MZT_HHIT_SCROB_THRESH_PCT, &pct_b) ||
        !smoke_find_hist_hit(ui, MZT_HHIT_SCROB_THRESH_SECS, &secs_b)) {
        return false;
    }

    /* Horizontal drag on percentage previews with clamping and commits once on release. */
    float px0 = pct_b.x + pct_b.width * 0.5f;
    float py0 = pct_b.y + pct_b.height * 0.5f;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, px0, py0, 1U);
    send_mouse_move_ev(ui, ipc, px0 + 300.0f, py0, SDL_BUTTON_LMASK);
    if (!pane->thresh_drag_active || pane->thresh_drag_preview != 100 ||
        smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }
    send_mouse_move_ev(ui, ipc, px0 - 300.0f, py0, SDL_BUTTON_LMASK);
    if (pane->thresh_drag_preview != 1 || smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }
    send_mouse_move_ev(ui, ipc, px0 + 10.0f, py0, SDL_BUTTON_LMASK);
    if (pane->thresh_drag_preview != 80 || smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }
    send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, px0 + 10.0f, py0, 1U);
    uint64_t rid = smoke_threshold_request(peer, ipc, 80, 300);
    if (rid == 0U || pane->thresh_drag_armed || !smoke_threshold_ack(peer, ipc, rid, 80, 300) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) {
        return false;
    }

    /* Escape cancels drag with zero writes. */
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, px0, py0, 1U);
    send_mouse_move_ev(ui, ipc, px0 + 20.0f, py0, SDL_BUTTON_LMASK);
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, px0 + 20.0f, py0, 1U);
    if (pane->thresh_drag_armed || smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }

    /* Wheel on seconds: 1s per detent, trackpad fractional accumulation, consumed locally. */
    float sx0 = secs_b.x + secs_b.width * 0.5f;
    float sy0 = secs_b.y + secs_b.height * 0.5f;
    pane->tabs[1].y = 0.0;
    send_wheel_ev(ui, ipc, sx0, sy0, 0.0f, 1.0f);
    rid = smoke_threshold_request(peer, ipc, 80, 301);
    if (rid == 0U || pane->tabs[1].y != 0.0 || st->scrobble_min_secs != 300) return false;
    /* Two detents may land before the first reply arrives. */
    for (int i = 0; i < 3; ++i) {
        send_wheel_ev(ui, ipc, sx0, sy0, 0.0f, 0.3f);
        if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
            return false;
        }
    }
    send_wheel_ev(ui, ipc, sx0, sy0, 0.0f, 0.3f);
    uint64_t second = smoke_threshold_request(peer, ipc, 80, 302);
    if (!second || !smoke_reply(peer, ipc, rid, "\"ok\":true,\"scrobble_percent\":80,\"scrobble_min_secs\":301") ||
        st->scrobble_min_secs != 300 || !smoke_threshold_ack(peer, ipc, second, 80, 302) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) {
        return false;
    }

    /* Bounds clamping on wheel (3600 upper and 1 lower) writes nothing. */
    if (!smoke_scrobbler_status_threshold(peer, ipc, 80, 3600, scrob_a, scrob_b) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) {
        return false;
    }
    send_wheel_ev(ui, ipc, sx0, sy0, 0.0f, 1.0f);
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }
    if (!smoke_scrobbler_status_threshold(peer, ipc, 80, 1, scrob_a, scrob_b) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame)) {
        return false;
    }
    send_wheel_ev(ui, ipc, sx0, sy0, 0.0f, -1.0f);
    if (smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }

    /* Wheel on percentage steps 1% and consumes locally. */
    send_wheel_ev(ui, ipc, px0, py0, 0.0f, -1.0f);
    rid = smoke_threshold_request(peer, ipc, 79, 1);
    return rid != 0U && smoke_threshold_ack(peer, ipc, rid, 79, 1);
}

static bool smoke_threshold_stale_and_reconnect(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                                                int *peer_ptr) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    umber_frame frame;
    char wire[4096];

    /* Stale click before repaint is refused. */
    if (!smoke_scrobbler_status_threshold(*peer_ptr, ipc, 50, 240, scrob_a, scrob_b) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_scrobbler_status_threshold(*peer_ptr, ipc, 55, 240, scrob_a, scrob_b)) {
        return false;
    }
    mzt_ui_set_notice(ui, "");
    if (!smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_PCT) ||
        pane->thresh_field != MZT_THRESH_NONE || !ui->status_notice_is_error ||
        smoke_peer_drain(*peer_ptr, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }

    /* Non-threshold status refresh preserves active edit. */
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_PCT) ||
        pane->thresh_field != MZT_THRESH_PERCENT) {
        return false;
    }
    send_text_ev(ui, ipc, "62");
    if (!smoke_scrobbler_status_threshold(*peer_ptr, ipc, 55, 240, scrob_b, scrob_a) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        pane->thresh_field != MZT_THRESH_PERCENT ||
        strcmp(p6_text_input_text(&pane->thresh_input), "62") != 0) {
        return false;
    }

    /* External threshold change cancels edit without overwriting server state. */
    mzt_ui_set_notice(ui, "");
    if (!smoke_scrobbler_status_threshold(*peer_ptr, ipc, 55, 180, scrob_b, scrob_a)) {
        return false;
    }
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (pane->thresh_field != MZT_THRESH_NONE || !ui->status_notice_is_error ||
        smoke_peer_drain(*peer_ptr, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }

    /* Reconnect cancels active edit even if values match. */
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_SECS) ||
        pane->thresh_field != MZT_THRESH_SECONDS) {
        return false;
    }
    send_text_ev(ui, ipc, "200");
    close(*peer_ptr);
    *peer_ptr = -1;
    if (!smoke_scrobbler_peer(ipc, peer_ptr) ||
        !smoke_scrobbler_status_threshold(*peer_ptr, ipc, 55, 180, scrob_a, scrob_b)) {
        return false;
    }
    mzt_ui_set_notice(ui, "");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (pane->thresh_field != MZT_THRESH_NONE || !ui->status_notice_is_error ||
        smoke_peer_drain(*peer_ptr, ipc, wire, sizeof(wire)) != 0U) {
        return false;
    }

    /* Demo mode click+type and wheel update confirmed state directly. */
    mzt_ipc_load_demo_fixture(ipc);
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_click_threshold(ui, ipc, MZT_HHIT_SCROB_THRESH_PCT)) {
        return false;
    }
    send_text_ev(ui, ipc, "65");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (st->scrobble_percent != 65) {
        return false;
    }
    int secs_before = mzt_scrob_threshold_seconds(st);
    gishur_box secs_b = {0};
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_SCROB_THRESH_PCT, "65%") ||
        !smoke_find_hist_hit(ui, MZT_HHIT_SCROB_THRESH_SECS, &secs_b)) {
        return false;
    }
    send_wheel_ev(ui, ipc, secs_b.x + secs_b.width * 0.5f, secs_b.y + secs_b.height * 0.5f, 0.0f, 1.0f);
    return st->scrobble_min_secs == (secs_before < 3600 ? secs_before + 1 : 3600);
}

static bool smoke_scrobbler_threshold(mzt_renderer *rnd, bool modal) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = -1;
    bool ok = false;
    const char *step = "setup";
    if (!ui || !ipc || !smoke_scrobbler_peer(ipc, &peer)) {
        goto done;
    }
    mzt_ui_set_view(ui, modal ? MZT_VIEW_LIBRARY : MZT_VIEW_HISTORY);
    if (modal) {
        (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL);
    } else {
        ui->history_subtab = 1;
    }
    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_scrobbler_status_threshold(peer, ipc, 50, 240, scrob_a, scrob_b)) {
        goto done;
    }

    step = "compact 500px layout";
    if (!smoke_threshold_compact_layout(ui, st, rnd, modal)) {
        goto done;
    }
    step = "typing and commit";
    if (!smoke_threshold_typing_and_validation(ui, ipc, rnd, peer, modal)) {
        goto done;
    }
    step = "invalid input rejection";
    if (!smoke_threshold_invalid_inputs(ui, ipc, peer)) {
        goto done;
    }
    step = "drag and wheel";
    if (!smoke_threshold_drag_and_wheel(ui, ipc, rnd, peer)) {
        goto done;
    }
    step = "stale, reconnect, and demo";
    if (!smoke_threshold_stale_and_reconnect(ui, ipc, rnd, &peer)) {
        goto done;
    }
    ok = true;
done:
    if (!ok) {
        fprintf(stderr, "scrobbler threshold (%s) failed at %s\n", modal ? "modal" : "view", step);
    }
    if (peer >= 0) {
        close(peer);
    }
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

bool mzt_ui_run_smoke_scrobblers(mzt_renderer *rnd) {
    for (int modal = 0; modal < 2; ++modal) {
        if (!smoke_selected_listens(rnd, modal) || !smoke_history_backlog(rnd, modal) ||
            !smoke_scrobbler_edits(rnd, modal) || !smoke_scrobbler_panel_layout(rnd, modal) ||
            !smoke_scrobbler_threshold(rnd, modal) ||
            !smoke_scrobbler_replies(rnd, modal) ||
            !smoke_scrobbler_switches(rnd, modal, false) || !smoke_scrobbler_switches(rnd, modal, true)) return false;
    }
    return true;
}

static bool smoke_scrobbler_removal(mzt_renderer *rnd, bool modal) {
    static const char id[] = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    static const char server[] = "{\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"name\":\"Alpha\","
                                 "\"endpoint\":\"https://alpha.invalid\",\"pending\":3}";
    static const char changed[] = "{\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\",\"name\":\"Alpha\","
                                  "\"endpoint\":\"https://alpha.invalid\",\"pending\":4}";
    static const char other[] = "{\"id\":\"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb\",\"name\":\"Beta\",\"pending\":7}";
    static const char builtin[] = "{\"id\":\"lastfm\",\"reserved\":true,\"name\":\"Last.fm\",\"pending\":0}";
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = -1;
    bool ok = false;
    char wire[8192];
    umber_frame frame;
    const char *step = "initial status";
    if (!ui || !ipc || !smoke_scrobbler_peer(ipc, &peer)) goto done;
    mzt_ui_set_view(ui, modal ? MZT_VIEW_LIBRARY : MZT_VIEW_HISTORY);
    if (modal) (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL);
    else {
        ui->history_subtab = 1;
        mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    }
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_scrobbler_status(peer, ipc, server, builtin) ||
        !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        smoke_click_history(ui, ipc, MZT_HHIT_SCROB_REMOVE, 1)) goto done;

    step = "stale trash hit before repaint";
    if (!smoke_scrobbler_status(peer, ipc, other, server) ||
        !smoke_click_history(ui, ipc, MZT_HHIT_SCROB_REMOVE, 0) || ui->dlg.active != MZT_DLG_NONE ||
        smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;

    enum { ESCAPE, ENTER, KEYPAD, CANCEL, CHANGED, MISSING, AMBIGUOUS, RECONNECT,
           REFUSED, MISMATCH, ACCEPT, DISCONNECT, SEND_FAILURE };
    for (int scenario = ESCAPE; scenario <= SEND_FAILURE; ++scenario) {
        step = "open without sending";
        if (!smoke_scrobbler_status(peer, ipc, server, other) ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
            !smoke_click_history(ui, ipc, MZT_HHIT_SCROB_REMOVE, 0) ||
            ui->dlg.active != MZT_DLG_CONFIRM_ACTION ||
            !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
            !smoke_frame_has_text(&frame, 0, "Remove scrobbler") ||
            !smoke_frame_has_text(&frame, 0, "Remove Alpha?") ||
            !smoke_frame_has_text(&frame, 0, "3 pending listens") ||
            !smoke_frame_has_text(&frame, 0, "local listening history") ||
            smoke_peer_drain(peer, ipc, wire, sizeof(wire)) != 0) goto done;

        mzt_ui_set_notice(ui, "");
        if (scenario == CANCEL) {
            step = "cancel";
            if (!smoke_click_dialog_text(ui, ipc, &frame, "Cancel")) goto done;
        } else if (scenario == ESCAPE || scenario == ENTER || scenario == KEYPAD) {
            step = "default keys";
            send_key_ev(ui, ipc, scenario == ESCAPE ? SDLK_ESCAPE :
                        scenario == ENTER ? SDLK_RETURN : SDLK_KP_ENTER, SDL_KMOD_NONE);
        } else if (scenario == CHANGED || scenario == MISSING || scenario == AMBIGUOUS) {
            step = "changed, missing or ambiguous ID";
            const char *first = scenario == CHANGED ? changed : scenario == MISSING ? other : server;
            if (!smoke_scrobbler_status(peer, ipc, first, scenario == AMBIGUOUS ? server : builtin) ||
                !smoke_click_dialog_text(ui, ipc, &frame, "Remove") || !ui->status_notice_is_error) goto done;
        } else if (scenario == RECONNECT) {
            step = "same ID after reconnect";
            close(peer);
            peer = -1;
            if (!smoke_scrobbler_peer(ipc, &peer) || !smoke_scrobbler_status(peer, ipc, server, other) ||
                !smoke_click_dialog_text(ui, ipc, &frame, "Remove") || !ui->status_notice_is_error) goto done;
        } else if (scenario == DISCONNECT) {
            step = "disconnected before confirmation";
            close(peer);
            peer = -1;
            (void)mzt_ipc_poll(ipc, 0);
            if (st->conn != MZT_CONN_DISCONNECTED || !smoke_click_dialog_text(ui, ipc, &frame, "Remove") ||
                !ui->status_notice_is_error || !smoke_scrobbler_peer(ipc, &peer)) goto done;
        } else if (scenario == SEND_FAILURE) {
            step = "peer closed before send";
            close(peer);
            peer = -1;
            if (!smoke_click_dialog_text(ui, ipc, &frame, "Remove") ||
                !strstr(ui->status_notice, "Could not send") || st->scrobbler_removal_pending) goto done;
        } else {
            step = "one removal after reorder";
            if (!smoke_scrobbler_status(peer, ipc, other, server)) goto done;
            if (scenario == MISMATCH) {
                send_key_ev(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
                send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
            } else {
                if (ui->dlg.hit_count < 2) goto done;
                const gishur_box yes = ui->dlg.hits[ui->dlg.hit_count - 1].rect;
                float x = yes.x + yes.width / 2, y = yes.y + yes.height / 2;
                send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, x, y, 2);
                if (ui->dlg.active == MZT_DLG_NONE || smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
                send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, x, y, 1);
                send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, x, y, 1);
            }
            if (!st->scrobbler_removal_pending || st->scrobbler_count != 2 ||
                mzt_ipc_scrobbler_remove(ipc, id) ||
                !mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
                smoke_click_history(ui, ipc, MZT_HHIT_SCROB_REMOVE, 1)) goto done;
            (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
            mzt_json *req = smoke_find_command(wire, "scrobbler-remove");
            const mzt_json *args = mzt_json_get(req, "args");
            bool correct = strcmp(mzt_json_str(mzt_json_get(args, "id"), ""), id) == 0;
            uint64_t rid = mzt_json_u64(mzt_json_get(req, "request_id"), 0);
            mzt_json_free(req);
            if (!correct || strchr(wire, '\n') != wire + strlen(wire) - 1) goto done;
            if (scenario != ACCEPT) {
                step = "runtime refusal or mismatched acknowledgement";
                const char *reply = scenario == REFUSED ? "\"ok\":false,\"error\":\"Removal refused\""
                    : "\"ok\":true,\"removed\":true,\"id\":\"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb\"";
                if (!smoke_reply(peer, ipc, rid, reply) || !st->scrobbler_notice_is_error ||
                    !st->notice_is_error || st->scrobbler_count != 2) goto done;
                (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
                if (!smoke_command_id(wire, "scrobblers-status") || strstr(wire, "scrobbler-remove")) goto done;
            } else {
                step = "acknowledgement and delayed refresh";
                if (!smoke_reply(peer, ipc, rid, "\"ok\":true,\"removed\":true,\"id\":\"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa\"") ||
                    st->scrobbler_notice_is_error || st->scrobblers_read != MZT_READ_LOADING) goto done;
                (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
                char remaining[512];
                snprintf(remaining, sizeof(remaining), "\"ok\":true,\"destinations\":[%s]", other);
                if (!smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), remaining) ||
                    st->scrobbler_count != 1 || strcmp(st->scrobblers[0].name, "Beta") ||
                    st->scrobblers[0].pending != 7) goto done;
            }
        }
        if (ui->dlg.active != MZT_DLG_NONE || st->scrobbler_removal_pending ||
            mzt_ui_active_history_pane(ui) != (modal ? &ui->history_modal : &ui->history_view) ||
            mzt_ui_active_history_subtab(ui) != 1 || (peer >= 0 && smoke_peer_drain(peer, ipc, wire, sizeof(wire)))) goto done;
    }
    ok = true;
done:
    if (!ok) fprintf(stderr, "smoke-layout: scrobbler removal (%s) failed at %s\n", modal ? "modal" : "view", step);
    if (peer >= 0) close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_annotation_field(const umber_frame *frame, const char *key, const char *value) {
    for (uint32_t i = 1; i < frame->count; ++i) {
        const umber_command *k = &frame->commands[i - 1], *v = &frame->commands[i];
        if (k->kind == UMBER_TEXT && v->kind == UMBER_TEXT && k->element == v->element &&
            k->length == strlen(key) && memcmp(k->text, key, k->length) == 0 &&
            v->length == strlen(value) && memcmp(v->text, value, v->length) == 0) return true;
    }
    return false;
}

static bool smoke_player_menu(mzt_ui *ui, mzt_ipc *ipc, const char *label) {
    gishur_box box;
    if (!mzt_ui_find_node_box(ui, ID_PB_TITLE_GRP, &box)) return false;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_RIGHT, box.x + box.width * 0.5f,
                      box.y + box.height * 0.5f, 1U);
    return ui->ctx_menu.open && smoke_invoke_context_label(ui, ipc, label);
}

static bool smoke_player_annotations(mzt_renderer *rnd) {
    const char *inspect = "personal-annotation-inspect";
    const char *facts = "\"ok\":true,\"recording\":\"recording_fixture\","
        "\"rating\":{\"heads\":[\"one\",\"two\"],\"conflict\":true,\"values\":["
        "{\"id\":\"one\",\"origin\":\"first source\",\"value\":0},"
        "{\"id\":\"two\",\"origin\":\"second source\",\"state\":\"cleared\",\"value\":null}]},"
        "\"preference\":{\"heads\":[],\"values\":[],\"conflict\":false}";
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = -1;
    bool ok = false;
    char wire[16384];
    umber_frame frame;
    const char *step = "handshake";
    if (!ui || !ipc || !smoke_scrobbler_peer(ipc, &peer)) goto done;
    {
        step = "title menu";
        const char *playback = "{\"type\":\"delta\",\"domain\":\"playback\","
            "\"status\":{\"playback\":{\"state\":\"Playing\"},\"track\":{\"path\":\"muzaiten-ext:fixture/song\","
            "\"title\":\"Fixture song\",\"occurrence_id\":\"queue-0\",\"extension_connection_id\":\"account-a\","
            "\"personal\":true,\"preference\":\"neutral\",\"effective_rating\":80}}}";
        gishur_box det_b = {0};
        if (!smoke_peer_send_and_poll(peer, ipc, playback) ||
            !mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
            mzt_find_box(&ui->last_gframe, ID_PB_DETAILS_BTN, &det_b) ||
            !smoke_player_menu(ui, ipc, "Rating and preference") ||
            ui->dlg.active != MZT_DLG_ANNOTATION_DETAILS) goto done;
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        mzt_json *msg = smoke_find_command(wire, inspect);
        const mzt_json *args = mzt_json_get(msg, "args");
        bool exact = strcmp(mzt_json_str(mzt_json_get(args, "path"), ""), "muzaiten-ext:fixture/song") == 0 &&
            strcmp(mzt_json_str(mzt_json_get(args, "extension_connection_id"), ""), "account-a") == 0 &&
            !mzt_json_get(args, "recording") && !mzt_json_get(args, "occurrence_id");
        mzt_json_free(msg);
        step = "pending and exact account";
        if (!exact || !mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
            !smoke_frame_has_text(&frame, 0, "Inspecting personal") ||
            smoke_frame_has_text(&frame, 0, "recording_")) goto done;
        step = "recording, revisions and explicit zero";
        if (!smoke_reply(peer, ipc, smoke_command_id(wire, inspect), facts) ||
            !mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
            !smoke_frame_has_text(&frame, 0, "recording_fixture") ||
            !smoke_frame_has_text(&frame, 0, "Rating · Conflict") ||
            !smoke_frame_has_text(&frame, 0, "first source") ||
            !smoke_frame_has_text(&frame, 0, "second source") ||
            !smoke_frame_has_text(&frame, 0, "Neutral") ||
            !smoke_frame_has_text(&frame, 0, "Cleared") ||
            !smoke_frame_has_text(&frame, 0, "Preference · Never set") ||
            !smoke_annotation_field(&frame, "0 / 100", "first source") ||
            smoke_frame_has_text(&frame, 0, "Keep ")) goto done;
        send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
        if (ui->dlg.active != MZT_DLG_NONE) goto done;
    }
    step = "late reply after account change";
    mzt_dialogs_open(ui, MZT_DLG_ANNOTATION_DETAILS, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"type\":\"delta\",\"domain\":\"playback\","
        "\"status\":{\"track\":{\"path\":\"muzaiten-ext:fixture/song\",\"extension_connection_id\":\"account-b\"}}}") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, inspect), facts) ||
        !mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Playback changed") || smoke_frame_has_text(&frame, 0, "recording_fixture")) goto done;
    step = "rejected lookup";
    mzt_dialogs_open(ui, MZT_DLG_ANNOTATION_DETAILS, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, inspect), "\"ok\":false,\"error\":\"Rejected\"") ||
        !mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Personal annotations unavailable") ||
        smoke_frame_has_text(&frame, 0, "Never set")) goto done;
    step = "incomplete revision list";
    mzt_dialogs_open(ui, MZT_DLG_ANNOTATION_DETAILS, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, inspect),
            "\"ok\":true,\"recording\":\"recording_other\",\"rating\":{\"heads\":[\"missing\"]}") ||
        !mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Rating · Unknown") ||
        smoke_frame_has_text(&frame, 0, "Never set")) goto done;
    step = "conflict editor";
    mzt_dialogs_open_annotation(ui, st->current_path, st->current_ext_connection_id, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, inspect), facts) ||
        !mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0, "Keep 0")) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    step = "separate Properties";
    for (int i = 0; i < 3; ++i) {
        if (!mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
            !smoke_player_menu(ui, ipc, "Properties") || ui->dlg.active != MZT_DLG_TRACK_PROPERTIES) goto done;
        uint64_t id = smoke_detail_request(peer, ipc, "muzaiten-ext:fixture/song", "account-b");
        char detail[512];
        snprintf(detail, sizeof(detail), "\"ok\":true,\"track\":{\"path\":\"muzaiten-ext:fixture/song\","
            "\"extension_connection_id\":\"account-b\",\"disc_number\":%d},\"audio\":{\"channels\":%d}", i == 1 ? 3 : i, i);
        if (!smoke_reply(peer, ipc, id, detail) || !mzt_ui_build_frame(ui, 1440, 960, st, rnd, &frame) ||
            !smoke_annotation_field(&frame, "Channels", i == 1 ? "1 (Mono)" : i == 2 ? "2 (Stereo)" : "-") ||
            !smoke_annotation_field(&frame, "Disc", i == 1 ? "3" : i == 2 ? "2" : "-")) goto done;
        send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    }
    ok = true;
done:
    if (!ok) fprintf(stderr, "smoke-layout: player annotations failed at %s\n", step);
    if (peer >= 0) close(peer);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_s3e_secondary_workflows(mzt_renderer *rnd) {
    const int width = 1280, height = 800;
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    bool ok = false;
    const char *step = "handshake";
    char wire[16384];
    umber_frame frame = {0};
    if (ui == NULL || ipc == NULL || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) goto done;
    pair[0] = -1;
    const int peer = pair[1];
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"queue_index\":0,\"queue_size\":2}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"tracks\":[],\"total\":2}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}")) goto done;

    step = "queue confirmation cancel and accept";
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_QUEUE_CLEAR, ipc, NULL) ||
        ui->dlg.active != MZT_DLG_CONFIRM_ACTION ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Clear all tracks from the current queue?")) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (ui->dlg.active != MZT_DLG_NONE || smoke_command_id(wire, "queue-clear") != 0U ||
        !mzt_ui_execute_menu_action(ui, MZT_ACT_QUEUE_CLEAR, ipc, NULL)) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (ui->dlg.active != MZT_DLG_NONE || !smoke_reply(peer, ipc, smoke_command_id(wire, "queue-clear"), "\"ok\":true")) goto done;

    step = "saved queue chooser selects the named snapshot";
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_QUEUE_RESTORE, ipc, NULL)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "queue-snapshots-list"),
        "\"ok\":true,\"snapshots\":[{\"key\":\"first\",\"name\":\"First snapshot\",\"kind\":\"saved\",\"track_count\":1},"
        "{\"key\":\"second\",\"name\":\"Second snapshot\",\"kind\":\"saved\",\"track_count\":2,\"source_name\":\"Local\"}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_dialog_text(ui, ipc, &frame, "Second snapshot") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_dialog_text(ui, ipc, &frame, "Merge (play next)")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    mzt_json *request = smoke_find_command(wire, "queue-snapshot-merge");
    bool selected = strcmp(mzt_json_str(mzt_json_get(mzt_json_get(request, "args"), "key"), ""), "second") == 0;
    mzt_json_free(request);
    if (!selected || !smoke_reply(peer, ipc, smoke_command_id(wire, "queue-snapshot-merge"), "\"ok\":true,\"added\":2")) goto done;

    step = "rating review selects a row and sends its token";
    mzt_dialogs_open_rating_review(ui, NULL, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "rating-review-list"), "\"ok\":true,\"items\":["
        "{\"title\":\"Review song\",\"path\":\"/fixtures/song.flac\",\"token\":\"checked-basis\","
        "\"can_apply\":true,\"can_keep_file\":true,\"intended_rating\":80,\"observed_rating\":40}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_dialog_text(ui, ipc, &frame, "Review song") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Keep file") || !smoke_click_dialog_text(ui, ipc, &frame, "Apply")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    request = smoke_find_command(wire, "rating-review-resolve");
    const mzt_json *args = mzt_json_get(request, "args");
    selected = strcmp(mzt_json_str(mzt_json_get(args, "token"), ""), "checked-basis") == 0 &&
        strcmp(mzt_json_str(mzt_json_get(args, "action"), ""), "apply") == 0;
    mzt_json_free(request);
    if (!selected || !smoke_reply(peer, ipc, smoke_command_id(wire, "rating-review-resolve"), "\"ok\":true,\"resolved\":true")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "duplicate pin uses the selected copy";
    mzt_dialogs_open(ui, MZT_DLG_DUPLICATE_COPIES, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "duplicate-copies-list"), "\"ok\":true,\"groups\":["
        "{\"id\":81,\"copies\":[{\"title\":\"Two copies\",\"path\":\"/fixtures/a.flac\",\"quality\":\"FLAC 16-bit\"},"
        "{\"title\":\"Two copies\",\"path\":\"/fixtures/b.flac\",\"quality\":\"FLAC 24-bit\",\"size_bytes\":4032}]}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_click_dialog_text(ui, ipc, &frame, "Two copies") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_click_dialog_text(ui, ipc, &frame, "/fixtures/b.flac") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_click_dialog_text(ui, ipc, &frame, "Pin selected copy")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    request = smoke_find_command(wire, "duplicate-copy-pin");
    args = mzt_json_get(request, "args");
    selected = mzt_json_i64(mzt_json_get(args, "group_id"), 0) == 81 &&
        strcmp(mzt_json_str(mzt_json_get(args, "path"), ""), "/fixtures/b.flac") == 0;
    mzt_json_free(request);
    if (!selected || !smoke_reply(peer, ipc, smoke_command_id(wire, "duplicate-copy-pin"), "\"ok\":true,\"updated\":true")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "Track Info metadata order and separator round trip";
    mzt_dialogs_open(ui, MZT_DLG_TRACK_INFO_CFG, ipc, NULL);
    ui->dlg.scroll_y = 420.0;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    (void)p6_text_input_set_text(&ui->dlg.inputs[0], " / # ");
    ui->layout.ti_meta_visible[MZT_TI_SAMPLE_RATE] = true;
    ui->layout.ti_meta_visible[MZT_TI_BIT_DEPTH] = true;
    ui->layout.ti_meta_visible[MZT_TI_CHANNELS] = true;
    ui->layout.ti_meta_visible[MZT_TI_CODEC] = true;
    ui->layout.ti_meta_order[MZT_TI_FORMAT] = MZT_TI_CODEC;
    ui->layout.ti_meta_order[MZT_TI_CODEC] = MZT_TI_FORMAT;
    ui->layout.ti_line_justify = true;
    p6_text_input_set_focused(&ui->dlg.inputs[0], true, 0);
    send_key_ev(ui, ipc, SDLK_RETURN, 0);
    if (ui->dlg.active != MZT_DLG_TRACK_INFO_CFG || strcmp(ui->layout.ti_separator, " / # ")) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, 0);
    char layout[16384], error[256];
    mzt_layout_config restored;
    const size_t len = mzt_layout_dsl_format(&ui->layout, layout, sizeof(layout));
    if (!len || !mzt_layout_dsl_parse(&restored, layout, len, "track-info", error, sizeof(error)) ||
        !mzt_layout_equals(&restored, &ui->layout) || !restored.ti_line_justify ||
        restored.ti_meta_order[0] != MZT_TI_CODEC || strcmp(restored.ti_separator, " / # ") != 0 ||
        !restored.ti_meta_visible[MZT_TI_SAMPLE_RATE] || !restored.ti_meta_visible[MZT_TI_CHANNELS]) goto done;

    step = "radio profile CRUD and session decay controls";
    mzt_dialogs_open(ui, MZT_DLG_RADIO_CUSTOM, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "radio-profiles-list"), "\"ok\":true,"
        "\"active_profile\":\"Default\",\"profiles\":[{\"name\":\"Default\",\"active\":true,"
        "\"weights\":{\"novelty\":2.3},\"session_decay\":{\"start_after\":6,\"curve\":\"linear\"}}],"
        "\"weight_specs\":[{\"key\":\"novelty\",\"label\":\"Novelty\",\"minimum\":0,\"maximum\":8}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_frame_has_text(&frame, 0U, "Track scoring weights") ||
        !smoke_frame_has_text(&frame, 0U, "Session decay") || !smoke_frame_has_text(&frame, 0U, "Browse import...")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "Scrobbler health and private storage action";
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "scrobblers-status"), "\"ok\":true,\"destinations\":["
        "{\"id\":\"legacy\",\"name\":\"Legacy destination\",\"health\":\"good\",\"can_adopt\":true,\"enabled\":true}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Move to private storage")) goto done;
    bool health_dot = false;
    for (uint32_t i = 0U; i < frame.count; ++i) {
        const umber_command *cmd = &frame.commands[i];
        if (cmd->element == ID_SCROB_ROW_BASE + 5U && cmd->colour == ui->theme->ok_green &&
            cmd->w == 7.0f && cmd->h == 7.0f) health_dot = true;
    }
    if (!health_dot || !smoke_click_history(ui, ipc, MZT_HHIT_SCROB_CREDENTIAL_ACTION, 0)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    request = smoke_find_command(wire, "scrobbler-credential-action");
    args = mzt_json_get(request, "args");
    selected = strcmp(mzt_json_str(mzt_json_get(args, "id"), ""), "legacy") == 0 &&
        strcmp(mzt_json_str(mzt_json_get(args, "action"), ""), "adopt") == 0;
    mzt_json_free(request);
    ok = selected && !smoke_frame_has_text(&frame, 0U, "\xE2\x80\x94");

done:
    if (!ok) fprintf(stderr, "smoke-layout: s3e_secondary_workflows_ok failed (%s)\n", step);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_classic_rating_hits_ok(const mzt_ui *ui, const umber_frame *frame) {
    if (smoke_frame_has_text(frame, 0U, "\xE2\x80\x94") || ui->dlg.hit_count <= 0) {
        return false;
    }
    const gishur_box cr = ui->dlg.card_rect;
    for (int i = 0; i < ui->dlg.hit_count; ++i) {
        const gishur_box hr = ui->dlg.hits[i].rect;
        if (hr.x < cr.x - 1.0f || hr.y < cr.y - 1.0f ||
            (hr.x + hr.width) > (cr.x + cr.width) + 1.0f ||
            (hr.y + hr.height) > (cr.y + cr.height) + 1.0f) {
            return false;
        }
    }
    return true;
}

static bool smoke_classic_rating_flow(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                      mzt_renderer *rnd, int peer, const char **out_step) {
    const int width = 1280;
    const int height = 800;
    char wire[16384];
    umber_frame frame = {0};

    *out_step = "rating review light and dark comparison cards";
    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    mzt_dialogs_open_rating_review(ui, NULL, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t list_id = smoke_command_id(wire, "rating-review-list");
    if (list_id == 0U || !smoke_reply(peer, ipc, list_id,
            "\"ok\":true,\"items\":[{\"title\":\"Blue in Green\","
            "\"path\":\"/music/Miles Davis/Kind of Blue/03 Blue in Green.flac\","
            "\"recording\":\"recording_blue\",\"token\":\"tok-blue\","
            "\"observed_rating\":60,\"intended_rating\":100,"
            "\"can_apply\":true,\"can_keep_file\":true}],"
            "\"splits\":[{\"link\":\"split-link-1\",\"left\":\"Take A\",\"right\":\"Take B\",\"split\":false}]")) {
        return false;
    }
    for (int theme_idx = 0; theme_idx < 2; ++theme_idx) {
        mzt_ui_set_theme(ui, theme_idx == 0 ? MZT_THEME_LIGHT : MZT_THEME_DARK);
        if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
            !smoke_classic_rating_hits_ok(ui, &frame) ||
            !smoke_frame_has_text(&frame, 0U, "Review rating change") ||
            !smoke_frame_has_text(&frame, 0U, "File rating") ||
            !smoke_frame_has_text(&frame, 0U, "Library rating") ||
            !smoke_frame_has_text(&frame, 0U, "60 / 100") ||
            !smoke_frame_has_text(&frame, 0U, "100 / 100") ||
            !smoke_frame_has_text(&frame, 0U, "Write the library rating (5 stars, 100 / 100)") ||
            !smoke_frame_has_text(&frame, 0U, "Apply to file") ||
            !smoke_frame_has_text(&frame, 0U, "Split recording (Take A / Take B)")) {
            return false;
        }
    }

    *out_step = "card selection previews consequence without writing";
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_click_dialog_text(ui, ipc, &frame, "File rating") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "\"03 Blue in Green.flac\" will stay unchanged.")) {
        return false;
    }
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (smoke_command_id(wire, "rating-review-resolve") != 0U) {
        return false;
    }
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_NONE);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Write the library rating (5 stars, 100 / 100)")) {
        return false;
    }
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_NONE);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_dialog_text(ui, ipc, &frame, "Keep file")) {
        return false;
    }

    *out_step = "keep_file command and failure surface";
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    mzt_json *req = smoke_find_command(wire, "rating-review-resolve");
    const mzt_json *args = mzt_json_get(req, "args");
    bool keep_ok = strcmp(mzt_json_str(mzt_json_get(args, "action"), ""), "keep_file") == 0 &&
                   strcmp(mzt_json_str(mzt_json_get(args, "token"), ""), "tok-blue") == 0;
    mzt_json_free(req);
    uint64_t resolve_id = smoke_command_id(wire, "rating-review-resolve");
    if (!keep_ok || resolve_id == 0U ||
        !smoke_reply(peer, ipc, resolve_id, "\"ok\":false,\"error\":\"The rating review item changed\"")) {
        return false;
    }
    (void)mzt_dialogs_tick(ui, 100.0);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "The rating review item changed")) {
        return false;
    }

    *out_step = "split recording and correction label";
    ui->dlg.scroll_y = ui->dlg.max_scroll;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_dialog_text(ui, ipc, &frame, "Split recording")) {
        return false;
    }
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    req = smoke_find_command(wire, "rating-review-resolve");
    args = mzt_json_get(req, "args");
    bool split_ok = strcmp(mzt_json_str(mzt_json_get(args, "action"), ""), "split_recording") == 0 &&
                    strcmp(mzt_json_str(mzt_json_get(args, "link"), ""), "split-link-1") == 0;
    mzt_json_free(req);
    uint64_t split_id = smoke_command_id(wire, "rating-review-resolve");
    if (!split_ok || split_id == 0U ||
        !smoke_reply(peer, ipc, split_id, "\"ok\":true,\"split\":\"split-after-1\"")) {
        return false;
    }
    (void)mzt_dialogs_tick(ui, 120.0);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    list_id = smoke_command_id(wire, "rating-review-list");
    if (list_id == 0U || !smoke_reply(peer, ipc, list_id,
            "\"ok\":true,\"items\":[{\"title\":\"Blue in Green\",\"path\":\"/music/03 Blue in Green.flac\","
            "\"token\":\"tok-corr\",\"observed_missing\":true,\"intended_rating\":null,"
            "\"can_apply\":true,\"can_keep_file\":false}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_classic_rating_hits_ok(ui, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Apply correction") ||
        !smoke_frame_has_text(&frame, 0U, "No rating tags") ||
        !smoke_frame_has_text(&frame, 0U, "Clear rating")) {
        return false;
    }
    mzt_dialogs_close(ui, NULL);
    return true;
}

static bool smoke_classic_dup_and_conflict(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                           mzt_renderer *rnd, int peer, const char **out_step) {
    const int width = 1280;
    const int height = 800;
    char wire[16384];
    umber_frame frame = {0};

    *out_step = "duplicate copies metadata, badges, and unpin";
    mzt_dialogs_open(ui, MZT_DLG_DUPLICATE_COPIES, ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t dup_id = smoke_command_id(wire, "duplicate-copies-list");
    if (dup_id == 0U || !smoke_reply(peer, ipc, dup_id,
            "\"ok\":true,\"groups\":[{\"id\":92,\"copies\":["
            "{\"title\":\"So What\",\"artist\":\"Miles Davis\",\"album\":\"Kind of Blue\","
            "\"path\":\"/music/so-what-16.flac\",\"quality\":\"FLAC 16-bit\",\"size_bytes\":28416000,"
            "\"pinned\":true,\"best\":false},"
            "{\"title\":\"So What\",\"artist\":\"Miles Davis\",\"album\":\"Kind of Blue\","
            "\"path\":\"/music/so-what-24.flac\",\"quality\":\"FLAC 24-bit\",\"size_bytes\":56832000,"
            "\"pinned\":false,\"best\":true}]}]") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_click_dialog_text(ui, ipc, &frame, "So What") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_classic_rating_hits_ok(ui, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Best quality") ||
        !smoke_frame_has_text(&frame, 0U, "Pinned") ||
        !smoke_frame_has_text(&frame, 0U, "MB") ||
        !smoke_click_dialog_text(ui, ipc, &frame, "Unpin group")) {
        return false;
    }
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    mzt_json *req = smoke_find_command(wire, "duplicate-copy-pin");
    const mzt_json *args = mzt_json_get(req, "args");
    bool unpin_ok = mzt_json_i64(mzt_json_get(args, "group_id"), 0) == 92 &&
                    strcmp(mzt_json_str(mzt_json_get(args, "path"), "x"), "") == 0;
    mzt_json_free(req);
    uint64_t pin_id = smoke_command_id(wire, "duplicate-copy-pin");
    if (!unpin_ok || pin_id == 0U || !smoke_reply(peer, ipc, pin_id, "\"ok\":true,\"updated\":true")) {
        return false;
    }
    mzt_dialogs_close(ui, NULL);

    *out_step = "annotation conflict side-by-side cards and resolve";
    mzt_dialogs_open_annotation(ui, "/music/so-what-24.flac", "", ipc, NULL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t ann_id = smoke_command_id(wire, "personal-annotation-inspect");
    if (ann_id == 0U || !smoke_reply(peer, ipc, ann_id,
            "\"ok\":true,\"recording\":\"recording_sowhat\","
            "\"rating\":{\"heads\":[\"r1\",\"r2\"],\"conflict\":true,\"values\":["
            "{\"id\":\"r1\",\"origin\":\"desktop\",\"value\":0},"
            "{\"id\":\"r2\",\"origin\":\"laptop\",\"state\":\"cleared\",\"value\":null}]},"
            "\"preference\":{\"heads\":[\"p1\",\"p2\"],\"conflict\":true,\"values\":["
            "{\"id\":\"p1\",\"origin\":\"desktop\",\"value\":\"like\"},"
            "{\"id\":\"p2\",\"origin\":\"laptop\",\"state\":\"erased\",\"value\":null}]}") ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_classic_rating_hits_ok(ui, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Keep 0 / 100") ||
        !smoke_frame_has_text(&frame, 0U, "Keep Cleared") ||
        !smoke_frame_has_text(&frame, 0U, "Keep Liked") ||
        !smoke_frame_has_text(&frame, 0U, "Cannot select") ||
        !smoke_click_dialog_text(ui, ipc, &frame, "Keep Liked")) {
        return false;
    }
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    req = smoke_find_command(wire, "personal-annotation-resolve");
    args = mzt_json_get(req, "args");
    bool res_ok = strcmp(mzt_json_str(mzt_json_get(args, "recording"), ""), "recording_sowhat") == 0 &&
                  strcmp(mzt_json_str(mzt_json_get(args, "kind"), ""), "preference") == 0 &&
                  strcmp(mzt_json_str(mzt_json_get(args, "value"), ""), "like") == 0;
    mzt_json_free(req);
    mzt_dialogs_close(ui, NULL);
    return res_ok;
}

static bool smoke_classic_rating_review_dialogs(mzt_renderer *rnd) {
    int pair[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    bool ok = false;
    const char *step = "handshake";
    char wire[16384];
    if (ui == NULL || ipc == NULL || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, pair[0])) {
        goto done;
    }
    pair[0] = -1;
    const int peer = pair[1];
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"subscribed\":true}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"queue_index\":0,\"queue_size\":0}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true,\"tracks\":[],\"total\":0}") ||
        !smoke_peer_send_and_poll(peer, ipc, "{\"ok\":true}")) {
        goto done;
    }
    ok = smoke_classic_rating_flow(ui, ipc, st, rnd, peer, &step) &&
         smoke_classic_dup_and_conflict(ui, ipc, st, rnd, peer, &step);
done:
    if (!ok) {
        fprintf(stderr, "smoke-layout: classic_rating_review_dialogs failed (%s)\n", step);
    }
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_drop(mzt_ui *ui, mzt_ipc *ipc, SDL_EventType type, const char *path) {
    SDL_Event ev = {.drop = {.type = type, .windowID = 7U, .data = path}};
    return mzt_dialogs_handle_drop(ui, &ev, ipc, NULL, true);
}

static bool smoke_s3c_playlist_resolution_portable(mzt_renderer *rnd, int width, int height) {
    int sockets[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    umber_frame frame;
    char wire[16384];
    char mock_preview[8192];
    char stage_root[] = "/tmp/umber-transfer.XXXXXX";
    char source_path[PATH_MAX] = "";
    char playlist_path[PATH_MAX] = "";
    char stage_path[PATH_MAX] = "";
    char staged_file[PATH_MAX] = "";
    const char *step = "handshake";
    bool ok = false;
    if (ui == NULL || ipc == NULL || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets) != 0 ||
        !mzt_ipc_attach_smoke_socket(ipc, sockets[0])) goto done;
    sockets[0] = -1;
    const int peer = sockets[1];
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_demo_mode(ui, true);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc,
        "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,\"generation\":\"fixture-gen\"}")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, NULL, 0);

    step = "tray visibility preference";
    if (!mzt_ipc_fetch_ui_legacy_settings(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "ui-legacy-settings-export"),
                     "\"ok\":true,\"settings\":{\"tray.alwaysVisible\":\"true\"}") || !st->tray_always_visible) goto done;

    step = "drop hover, cancellation and window isolation";
    if (mkdtemp(stage_root) == NULL) goto done;
    snprintf(playlist_path, sizeof(playlist_path), "%s/import.m3u8", stage_root);
    FILE *playlist = fopen(playlist_path, "w");
    if (!playlist || fclose(playlist)) goto done;
    ui->drop.window_id = 7U;
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    const SDL_Event other = {.drop = {.type = SDL_EVENT_DROP_COMPLETE, .windowID = 8U}};
    if (!smoke_drop(ui, ipc, SDL_EVENT_DROP_BEGIN, NULL) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, ID_TOAST_BUBBLE, "Drop one playlist or portable file here.") ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_FILE, playlist_path) ||
        mzt_dialogs_handle_drop(ui, &other, ipc, NULL, true) || !ui->drop.collecting ||
        ui->dlg.active != MZT_DLG_NONE) goto done;
    mzt_ui_cancel_interaction(ui, NULL);
    if (ui->drop.count || ui->drop.collecting || smoke_drop(ui, ipc, SDL_EVENT_DROP_COMPLETE, NULL) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        smoke_frame_has_text(&frame, ID_TOAST_BUBBLE, "Drop one playlist or portable file here.")) goto done;

    step = "empty completion, invalid target and mixed text";
    const SDL_Event blocked = {.drop = {.type = SDL_EVENT_DROP_POSITION, .windowID = 7U}};
    if (!smoke_drop(ui, ipc, SDL_EVENT_DROP_BEGIN, NULL) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_COMPLETE, NULL) || ui->drop.collecting || ui->drop_notice ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_BEGIN, NULL) ||
        !mzt_dialogs_handle_drop(ui, &blocked, ipc, NULL, false) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_FILE, playlist_path) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_COMPLETE, NULL) || !ui->drop_notice ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_BEGIN, NULL) || ui->drop_notice ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_FILE, playlist_path) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_TEXT, "text") ||
        smoke_drop(ui, ipc, SDL_EVENT_DROP_COMPLETE, NULL) || !ui->drop_notice ||
        ui->dlg.active != MZT_DLG_NONE || ui->drop.count) goto done;

    step = "whole-batch refusal without preview or partial import";
    const char *const pairs[][2] = {
        {"/one.mzt", "/two.MLB"}, {playlist_path, "/two.mhm"}, {playlist_path, "/bad.bin"},
        {playlist_path, playlist_path}, {playlist_path, NULL}, {playlist_path, "https://example.invalid/x.mzt"},
    };
    for (size_t i = 0; i < SDL_arraysize(pairs); ++i) {
        mzt_ui_set_notice(ui, NULL);
        if (!smoke_drop(ui, ipc, SDL_EVENT_DROP_BEGIN, NULL) ||
            !smoke_drop(ui, ipc, SDL_EVENT_DROP_FILE, pairs[i][0]) ||
            !smoke_drop(ui, ipc, SDL_EVENT_DROP_FILE, pairs[i][1]) ||
            !smoke_drop(ui, ipc, SDL_EVENT_DROP_COMPLETE, NULL) ||
            ui->dlg.active != MZT_DLG_NONE || !ui->status_notice[0] || ui->drop.count ||
            (i == 0U && !strstr(ui->status_notice, "one portable file"))) goto done;
    }
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    if (!smoke_drop(ui, ipc, SDL_EVENT_DROP_BEGIN, NULL) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_FILE, playlist_path) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_COMPLETE, NULL) || ui->dlg.active != MZT_DLG_NONE ||
        !strstr(ui->status_notice, "Playlists") || smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;

    step = "file drop and scrollable import preview";
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    if (!smoke_drop(ui, ipc, SDL_EVENT_DROP_BEGIN, NULL) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_FILE, playlist_path) ||
        ui->dlg.active != MZT_DLG_NONE || smoke_peer_drain(peer, ipc, wire, sizeof(wire)) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_COMPLETE, NULL) || ui->dlg.active != MZT_DLG_PLAYLIST_IMPORT ||
        strcmp(p6_text_input_text(&ui->dlg.inputs[0]), playlist_path) != 0) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, playlist_path) || !strstr(wire, "\"dry_run\":true")) goto done;
    int length = snprintf(mock_preview, sizeof(mock_preview),
        "\"ok\":true,\"dry_run\":true,\"preview_token\":\"fixture-preview\",\"entries\":["
        "{\"status\":\"approximate\",\"score\":72,\"title\":\"Original track\",\"artist\":\"Source Artist\","
        "\"resolved\":\"Best Guess\",\"candidates\":[{\"path\":\"/candidate.wav\",\"label\":\"Candidate recording\"}]}");
    for (int i = 1; i < 20 && length > 0 && (size_t)length < sizeof(mock_preview); ++i)
        length += snprintf(mock_preview + length, sizeof(mock_preview) - (size_t)length,
                           ",{\"status\":\"pending\",\"title\":\"Unresolved %d\"}", i);
    if (length <= 0 || (size_t)length + 2U > sizeof(mock_preview)) goto done;
    mock_preview[length++] = ']';
    mock_preview[length] = '\0';
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlist-import-file"), mock_preview)
        || !mzt_ui_build_frame(ui, width, height, st, rnd, &frame)
        || !smoke_frame_has_text(&frame, 0U, "72%") || !smoke_click_label(ui, ipc, &frame, "Best Guess")
        || st->playlist_import.entries[0].choice != 1) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame)) goto done;
    send_wheel_ev(ui, ipc, ui->dlg.pl_list.x + 20.0f, ui->dlg.pl_list.y + 10.0f, 0.0f, -3.0f);
    if (ui->dlg.pl_first <= 0 || !mzt_ui_build_frame(ui, width, height, st, rnd, &frame)
        || !smoke_click_label(ui, ipc, &frame, "No match")
        || st->playlist_import.entries[ui->dlg.pl_first].choice != -1
        || !smoke_click_label(ui, ipc, &frame, "Import 20 songs")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"preview_token\":\"fixture-preview\"") ||
        !strstr(wire, "\"index\":0,\"action\":\"select\",\"path\":\"/candidate.wav\"") ||
        !strstr(wire, "\"action\":\"clear\"")) goto done;
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlist-import-file"), "\"ok\":true,\"imported_count\":20")) goto done;

    step = "paste and URL import";
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_click_label(ui, ipc, &frame, "Paste tracklist")) goto done;
    send_text_ev(ui, ipc, "Source - One");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    send_text_ev(ui, ipc, "Source - Two");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_CTRL);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"text\":\"Source - One\\nSource - Two\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "playlist-import-file"), "\"ok\":true,\"dry_run\":true")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_click_label(ui, ipc, &frame, "URL")) goto done;
    send_text_ev(ui, ipc, "https://music.youtube.com/playlist?list=PLfixture");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"url\":\"https://music.youtube.com/playlist?list=PLfixture\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "playlist-import-file"), "\"ok\":true,\"dry_run\":true")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "playlist provenance and route-blocked row";
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    if (!mzt_ipc_fetch_playlists(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlists-list"),
        "\"ok\":true,\"playlists\":[{\"id\":79,\"core_id\":\"playlist_fixture\",\"is_core\":true,\"name\":\"Review\",\"item_count\":2}]")) goto done;
    ui->selected_playlist = 0;
    ui->selected_is_snapshot = false;
    if (!mzt_ipc_fetch_playlist_tracks(ipc, 79, "playlist_fixture", 0, 0)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlist-tracks"),
        "\"ok\":true,\"items\":[{\"item_id\":17,\"ordinal\":0,\"occurrence_id\":\"occurrence_a\",\"status\":\"multi_match\","
        "\"source_text\":\"Source - One\",\"comment\":\"Review note\",\"recording_id\":\"recording_fixture\","
        "\"route_issue\":{\"kind\":\"no_provider\",\"message\":\"Provider unavailable\"},"
        "\"candidates\":[{\"path\":\"/candidate.wav\",\"label\":\"Saved candidate\"}],"
        "\"track\":{\"title\":\"Source One\"}},{\"item_id\":18,\"ordinal\":1,\"occurrence_id\":\"occurrence_b\","
        "\"status\":\"matched\",\"track\":{\"path\":\"/library.wav\",\"title\":\"Library result\"}}]")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_frame_has_text(&frame, 0U, "⊘") ||
        !smoke_frame_has_text(&frame, 0U, "[multi]")) goto done;

    step = "Edit Match, Edit Comment, and playlist shortcuts";
    send_key_ev(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    mzt_sel_set_single(ui, 0);
    send_key_ev(ui, ipc, SDLK_E, SDL_KMOD_NONE);
    if (ui->dlg.active != MZT_DLG_PLAYLIST_ADD || !ui->dlg.pl_edit_match ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) ||
        !smoke_frame_has_text(&frame, 0U, "Imported as: Source - One") ||
        !smoke_frame_has_text(&frame, 0U, "Saved candidate")) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"playlist-edit-match\"") || !strstr(wire, "\"path\":\"/candidate.wav\"")) goto done;
    send_key_ev(ui, ipc, SDLK_C, SDL_KMOD_NONE);
    if (ui->dlg.active != MZT_DLG_PLAYLIST_ACTION ||
        strcmp(p6_text_input_text(&ui->dlg.inputs[0]), "Review note") != 0) goto done;
    (void)p6_text_input_set_text(&ui->dlg.inputs[0], "New note");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_U, SDL_KMOD_CTRL);
    send_key_ev(ui, ipc, SDLK_Z, SDL_KMOD_CTRL);
    send_key_ev(ui, ipc, SDLK_Z, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"playlist-edit-comment\"") ||
        !strstr(wire, "\"command\":\"playlist-remove-duplicates\"") ||
        !strstr(wire, "\"command\":\"playlist-undo\"") ||
        !strstr(wire, "\"command\":\"playlist-redo\"") || strstr(wire, "\"command\":\"queue-undo\"")) goto done;

    step = "live Add Song search and append";
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_PL_ADD_SONG, ipc, NULL) || ui->dlg.active != MZT_DLG_PLAYLIST_ADD) goto done;
    send_text_ev(ui, ipc, "Library");
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"query\":\"Library\"") || !smoke_reply(peer, ipc, smoke_command_id(wire, "search-query"),
        "\"ok\":true,\"results\":[{\"track\":{\"path\":\"/library.wav\",\"title\":\"Library result\"}}]")) goto done;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_frame_has_text(&frame, 0U, "Added")) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain_and_ack(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"command\":\"playlist-add-items\"") || ui->dlg.inputs[0].len != 0U) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "portable drop and staged import";
    snprintf(source_path, sizeof(source_path), "%s/source.mzt", stage_root);
    snprintf(stage_path, sizeof(stage_path), "%s/stage", stage_root);
    snprintf(staged_file, sizeof(staged_file), "%s/stage/0", stage_root);
    if (mkdir(stage_path, 0700) != 0) goto done;
    FILE *source = fopen(source_path, "w");
    if (source == NULL) goto done;
    (void)fputs("portable fixture\n", source);
    if (fclose(source) != 0) goto done;
    if (!smoke_drop(ui, ipc, SDL_EVENT_DROP_BEGIN, NULL) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_FILE, source_path) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_COMPLETE, NULL) || ui->dlg.active != MZT_DLG_PLAYLIST_ACTION ||
        ui->dlg.pl_action != MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_BEGIN, NULL) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_FILE, playlist_path) ||
        !smoke_drop(ui, ipc, SDL_EVENT_DROP_COMPLETE, NULL) ||
        ui->dlg.active != MZT_DLG_PLAYLIST_ACTION ||
        strcmp(p6_text_input_text(&ui->dlg.inputs[0]), source_path) != 0 ||
        smoke_peer_drain(peer, ipc, wire, sizeof(wire))) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"ancestors\":0") || !strstr(wire, "\"store_generation\":\"fixture-gen\"")) goto done;
    snprintf(mock_preview, sizeof(mock_preview), "\"ok\":true,\"stage\":\"%s\",\"operation\":\"operation_fixture\"", stage_path);
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "portable-prepare"), mock_preview)) goto done;
    for (int i = 0; i < 60; ++i) {
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (strstr(wire, "\"command\":\"portable-import\"")) break;
        SDL_Delay(2);
    }
    if (!strstr(wire, "\"operation\":\"operation_fixture\"") || access(staged_file, R_OK) != 0 ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "portable-import"), "\"ok\":true,\"playlists\":1")) goto done;
    mzt_dialogs_close(ui, NULL);

    step = "portable library export";
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_PL_EXPORT_LIBRARY, ipc, NULL)) goto done;
    (void)p6_text_input_set_text(&ui->dlg.inputs[0], "/fixture/export.mlb");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!strstr(wire, "\"format\":\"mlb\"") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "portable-export"), "\"ok\":true,\"written\":true")) goto done;
    mzt_dialogs_close(ui, NULL);

    static const char options[] =
        "\"ok\":true,\"matches\":[{\"other\":\"recording_match\",\"basis\":\"verified\",\"withdraw\":false},"
        "{\"other\":\"recording_old\",\"basis\":\"prior\",\"withdraw\":true}]";
    for (int action = 0; action < 2; ++action) {
        step = action == 0 ? "inspect and accept portable match" : "inspect and withdraw portable match";
        mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_MATCHES,
            &st->playlists[0], &st->playlist_tracks[0], NULL, ipc, NULL);
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (!smoke_reply(peer, ipc, smoke_command_id(wire, "portable-matches"), options) ||
            !mzt_ui_build_frame(ui, width, height, st, rnd, &frame) || !smoke_frame_has_text(&frame, 0U, "recording_match")) goto done;
        if (action != 0) send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_NONE);
        send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
        (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
        if (!strstr(wire, action == 0 ? "\"withdraw\":false" : "\"withdraw\":true") ||
            !strstr(wire, action == 0 ? "\"other\":\"recording_match\"" : "\"other\":\"recording_old\"") ||
            !smoke_reply(peer, ipc, smoke_command_id(wire, "portable-match"), "\"ok\":true,\"revision\":\"link_fixture\"")) goto done;
        mzt_dialogs_close(ui, NULL);
    }
    ok = true;

done:
    if (!ok) fprintf(stderr, "smoke-layout: Series 3C failed (%s)\n", step);
    if (sockets[0] >= 0) close(sockets[0]);
    if (sockets[1] >= 0) close(sockets[1]);
    mzt_dialogs_close(ui, NULL);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    if (staged_file[0]) (void)unlink(staged_file);
    if (stage_path[0]) (void)rmdir(stage_path);
    if (playlist_path[0]) (void)unlink(playlist_path);
    if (source_path[0]) (void)unlink(source_path);
    (void)rmdir(stage_root);
    return ok;
}

static bool smoke_playlist_order(mzt_renderer *rnd) {
    int sockets[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    char wire[8192];
    if (!ui || !ipc || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets) ||
        !mzt_ipc_attach_smoke_socket(ipc, sockets[0])) goto done;
    sockets[0] = -1;
    const int peer = sockets[1];
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc,
        "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,\"generation\":\"fixture\"}")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, NULL, 0);
    if (!mzt_ipc_fetch_playlists(ipc) || !mzt_ipc_fetch_playlist_tracks(ipc, 17, "", 0, 0)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlists-list"),
        "\"ok\":true,\"revision\":7,\"playlists\":[{\"id\":17,\"track_count\":4}]") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "playlist-tracks"),
        "\"ok\":true,\"revision\":7,\"offset\":0,\"total_count\":4,\"has_more\":false,\"playlist\":{\"id\":17},"
        "\"playlist_basis\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\","
        "\"items\":[{\"item_id\":41,\"track\":{\"path\":\"/d.wav\"}},{\"item_id\":42,\"track\":{\"path\":\"/a.wav\"}},"
        "{\"item_id\":43,\"track\":{\"path\":\"/a.wav\"}},{\"item_id\":44,\"track\":{\"path\":\"/c.wav\"}}]")) goto done;
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    mzt_ui_select_playlist(ui, st, 0, NULL);
    ui->playlist_items_focused = true;
    ui->last_table_total_rows = 4;
    mzt_sel_set_range(ui, 1, 2);
    send_key_ev(ui, ipc, SDLK_N, SDL_KMOD_LSHIFT);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_command_id(wire, "playlist-move-items") || !strstr(wire, "\"item_ids\":[41,44,42,43]") ||
        !strstr(wire, "\"expected_playlist_revision\":7") || ui->selected_row_count != 2) goto done;
    mzt_sel_set_single(ui, 0);
    send_key_ev(ui, ipc, SDLK_W, SDL_KMOD_LALT);
    mzt_sel_set_single(ui, 1);
    send_key_ev(ui, ipc, SDLK_Y, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    ok = smoke_command_id(wire, "playlist-insert-items") && strstr(wire, "\"after_item_id\":42") &&
         strstr(wire, "\"paths\":[\"/d.wav\"]");
done:
    if (!ok) fprintf(stderr, "smoke-layout: playlist move or paste failed\\n");
    if (sockets[0] >= 0) close(sockets[0]);
    if (sockets[1] >= 0) close(sockets[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_playlist_albums(mzt_renderer *rnd) {
    int sockets[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "setup";
    char wire[8192];
    if (!ui || !ipc || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets) ||
        !mzt_ipc_attach_smoke_socket(ipc, sockets[0])) goto done;
    sockets[0] = -1;
    const int peer = sockets[1];
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc,
        "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,\"generation\":\"fixture\"}")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, NULL, 0);
    if (!mzt_ipc_fetch_library_albums(ipc, "album_artist", "", "", "year", "asc", 0, 2) ||
        !mzt_ipc_fetch_playlists(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "library-albums"),
        "\"ok\":true,\"playlist_editions\":true,\"revision\":12,\"total_count\":2,\"albums\":["
        "{\"title\":\"Same\",\"album_artist\":\"One\",\"selection_key\":\"B\",\"track_count\":2},"
        "{\"title\":\"Same\",\"album_artist\":\"One\",\"selection_key\":\"A\",\"track_count\":3}]") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "playlists-list"),
        "\"ok\":true,\"revision\":4,\"playlists\":[{\"id\":17,\"core_id\":\"pl-17\"}]")) goto done;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->lib_focus_panel = MZT_LP_ALBUMS;
    ui->layout.show_album_grid = true;
    umber_frame frame;
    gishur_box album;
    mzt_ui_set_demo_mode(ui, true);
    if (!mzt_ui_build_frame(ui, 1280, 800, st, rnd, &frame) ||
        !mzt_find_box(&ui->last_gframe, ID_ALBUM_TILE_BASE, &album)) goto done;
    ui->album_cursor_idx = 1;
    ui->popup_modal_rect = (mzt_popup_rect){20, 20, 540, 440, true};
    ui->popup_add_pl_list_rect = (mzt_popup_rect){45, 100, 480, 300, true};
    ui->popup_add_pl_new_rect = (mzt_popup_rect){45, 50, 480, 30, true};
    step = "same legacy title under two artists";
    if (ui->catalog.album_count != 2) goto done;
    const mzt_cat_album a = ui->catalog.albums[1], b = ui->catalog.albums[0];
    const mzt_cat_album gone = {.selection_key = "gone"};
    if (strcmp(a.selection_key, "A") || strcmp(b.selection_key, "B")) goto done;
    cat_copy(ui->catalog.albums[0].selection_key, sizeof(b.selection_key), "A");
    cat_copy(ui->catalog.albums[0].artist, sizeof(b.artist), "Two");
    if (!mzt_album_mark_add(ui, &a) || mzt_album_is_marked(ui, &ui->catalog.albums[0])) goto done;
    mzt_album_mark_all(ui);
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    if (ui->active_modal != MZT_MODAL_ADD_TO_PLAYLIST || ui->album_add.count != 2 ||
        strcmp(ui->album_add.albums[0].artist, "Two") || strcmp(ui->album_add.albums[1].artist, "One")) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    mzt_album_mark_clear(ui);
    ui->catalog.albums[0] = b;
    step = "missing mark";
    if (!mzt_album_mark_add(ui, &a) || !mzt_album_mark_add(ui, &gone)) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    if (ui->active_modal != MZT_MODAL_NONE) goto done;
    mzt_album_mark_remove(ui, &gone);
    if (!mzt_album_mark_add(ui, &b)) goto done;
    step = "track pane owns its shortcut";
    ui->lib_focus_panel = MZT_LP_TRACKS;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    if (ui->active_modal != MZT_MODAL_NONE) goto done;
    ui->lib_focus_panel = MZT_LP_ALBUMS;
    step = "cancel chooser and prompt";
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    if (ui->active_modal != MZT_MODAL_ADD_TO_PLAYLIST) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->active_modal != MZT_MODAL_NONE) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, 60, 60, 1);
    if (ui->active_modal != MZT_MODAL_TEXT_PROMPT) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    send_text_ev(ui, ipc, "a");
    if (ui->active_modal != MZT_MODAL_TEXT_PROMPT || strcmp(p6_text_input_text(&ui->modal_text_input), "a")) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    step = "selection drift";
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    mzt_album_mark_remove(ui, &a);
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, 60, 110, 1);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, "playlist-") || st->album_write_pending || !mzt_album_mark_add(ui, &a)) goto done;
    step = "marked model order and delayed reply";
    if (!mzt_ui_open_context_menu_at(ui, album.x + 8.0f, album.y + 8.0f, st) ||
        !smoke_invoke_context_label(ui, ipc, "Add to Playlist...")) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, 60, 110, 1);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t id = smoke_command_id(wire, "playlist-add-items");
    if (!id || !st->album_write_pending || !strstr(wire, "\"albums\":[\"B\",\"A\"]") ||
        !strstr(wire, "\"library_revision\":12") || !strstr(wire, "\"playlists_revision\":4") ||
        !strstr(wire, "\"core_id\":\"pl-17\"") || strstr(wire, "\"paths\"") || strstr(wire, "queue-") ||
        !smoke_reply(peer, ipc, id + 100, "\"ok\":true,\"added\":5") || !st->album_write_pending ||
        !smoke_reply(peer, ipc, id, "\"ok\":false,\"error\":\"stale edition\"") ||
        !st->notice_is_error || st->album_write_pending) goto done;
    step = "current album and new playlist";
    mzt_album_mark_clear(ui);
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, 60, 60, 1);
    send_text_ev(ui, ipc, "New");
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    id = smoke_command_id(wire, "playlist-create");
    if (!id || !st->album_write_pending || !strstr(wire, "\"albums\":[\"A\"]") ||
        !strstr(wire, "\"name\":\"New\"") || strstr(wire, "\"paths\"") ||
        !smoke_reply(peer, ipc, id, "\"ok\":true,\"core_id\":\"new-id\",\"added\":3") ||
        st->notice_is_error || !strstr(st->notice_text, "Added 3 tracks") || st->album_write_pending) goto done;
    step = "stale destination";
    if (!mzt_ipc_fetch_playlists(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlists-list"),
        "\"ok\":true,\"revision\":5,\"playlists\":[{\"id\":17,\"core_id\":\"pl-17\"}]")) goto done;
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    if (!mzt_ipc_fetch_playlists(ipc)) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlists-list"),
        "\"ok\":true,\"revision\":6,\"playlists\":[{\"id\":21,\"core_id\":\"other\"}]")) goto done;
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, 60, 110, 1);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (strstr(wire, "playlist-add-items") || st->album_write_pending) goto done;
    step = "disconnect";
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_NONE);
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, 60, 110, 1);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (!st->album_write_pending) goto done;
    close(peer);
    sockets[1] = -1;
    mzt_ipc_poll(ipc, 0);
    ok = !st->album_write_pending && st->notice_is_error;
done:
    if (!ok) fprintf(stderr, "smoke-layout: album playlist failed at %s\n", step);
    if (sockets[0] >= 0) close(sockets[0]);
    if (sockets[1] >= 0) close(sockets[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_stop_after(mzt_ui *ui, mzt_ipc *ipc) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const mzt_menu_def *timeline = mzt_stop_after_menu(st);
    const mzt_menu_def *playback = mzt_visible_menu_def(4, st);
    if (!st->stop_after_active || timeline->entries[timeline->count - 1].action_id != MZT_ACT_PB_STOP_AFTER_CANCEL ||
        playback->entries[playback->count - 1].action_id != MZT_ACT_PB_STOP_AFTER_CANCEL) return false;
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_PB_STOP_AFTER_CANCEL, ipc, NULL) || st->stop_after_active ||
        mzt_stop_after_menu(st)->count != timeline->count - 1 ||
        mzt_visible_menu_def(4, st)->count != playback->count - 1) return false;
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_PB_STOP_AFTER_10, ipc, NULL) ||
        st->stop_after_remaining_tracks != 10 || st->stop_after_remaining_ms) return false;
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_PB_STOP_AFTER_120M, ipc, NULL) ||
        st->stop_after_remaining_ms != 7200000 || st->stop_after_remaining_tracks ||
        mzt_stop_after_seconds(st, st->stop_after_deadline_ms - 61000.0) != 61) return false;

    mzt_dialogs_open(ui, MZT_DLG_STOP_AFTER, ipc, NULL);
    static const char *const invalid[] = {"", "0", "1441", "7x", "-3"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
        send_key_ev(ui, ipc, SDLK_BACKSPACE, SDL_KMOD_NONE);
        if (*invalid[i]) send_text_ev(ui, ipc, invalid[i]);
        send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
        if (ui->dlg.active != MZT_DLG_STOP_AFTER || st->stop_after_remaining_ms != 7200000) return false;
    }
    send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_CTRL);
    send_text_ev(ui, ipc, "1439");
    send_key_ev(ui, ipc, SDLK_UP, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_UP, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    return ui->dlg.active == MZT_DLG_NONE && st->stop_after_remaining_ms == 86400000;
}

static bool smoke_keyboard_menus(mzt_renderer *rnd) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    if (!ui || !ipc) goto done;
    mzt_ipc_load_demo_fixture(ipc);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    umber_frame frame;
    if (!mzt_ui_build_frame(ui, 960, 640, st, rnd, &frame)) goto done;
    send_key_ev(ui, ipc, SDLK_HOME, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_F10, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_END, SDL_KMOD_NONE);
    if (!mzt_ui_build_frame(ui, 960, 256, st, rnd, &frame) || ui->open_menu_idx != 0 ||
        !ui->popup_menu_rect.visible || ui->popup_scroll[MZT_POPUP_SCROLL_MENU].y <= 0.0) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    ui->menu_compact_menu = true;
    send_key_ev(ui, ipc, SDLK_F10, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_NONE);
    const mzt_menu_def *library = mzt_get_menu_def(0);
    int i = 0;
    for (; i < library->count && !library->entries[i].has_submenu; ++i)
        if (!library->entries[i].is_sep && mzt_menu_action_enabled(ui, st, library->entries[i].action_id))
            send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_NONE);
    if (i >= library->count || ui->menu_cursor.row != i) goto done;
    send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_NONE);
    if (!ui->ctx_menu.open || ui->ctx_menu.hover_idx != 0 || ush_overlay_stack_count(ui->overlays) != 3U) goto done;
    send_key_ev(ui, ipc, SDLK_TAB, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_3, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (ui->ctx_menu.open || ui->open_menu_idx != 0 || ui->menu_cursor.row != i) goto done;
    send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_NONE);
    if (!ui->compact_menu_open || ui->open_menu_idx != -1) goto done;
    send_key_ev(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    if (mzt_has_any_overlay(ui) || ui->view != MZT_VIEW_QUEUE || ui->focused_row != 0) goto done;
    if (!mzt_ui_build_frame(ui, 960, 640, st, rnd, &frame)) goto done;
    send_key_ev(ui, ipc, SDLK_F10, SDL_KMOD_SHIFT);
    if (!ui->ctx_menu.open || ui->ctx_menu.target_row != 0 || ui->ctx_menu.hover_idx != 0) goto done;
    ui->ctx_menu.items[0].disabled = true;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (!ui->ctx_menu.open) goto done;
    ui->ctx_menu.items[0].disabled = false;
    send_key_ev(ui, ipc, SDLK_HOME, SDL_KMOD_NONE);
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    ok = !mzt_has_any_overlay(ui) && st->current_index == 0;
done:
    if (!ok) fprintf(stderr, "smoke-layout: keyboard menu focus or action failed\n");
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_text_optics(mzt_renderer *rnd, bool dark) {
    const mzt_theme *th = mzt_theme_get(dark ? MZT_THEME_DARK : MZT_THEME_LIGHT);
    uint32_t normal = th->text_secondary;
    uint32_t playing = dark ? MZT_RGBA(227, 227, 227, 255) : MZT_RGBA(38, 56, 78, 255);
    if (mzt_row_detail(th, false, false, normal) != normal ||
        mzt_row_detail(th, false, true, normal) != playing ||
        mzt_row_detail(th, true, false, normal) != th->text_on_sel_secondary ||
        mzt_row_detail(th, true, true, normal) != th->text_on_sel_secondary) {
        fprintf(stderr, "smoke: metadata color does not match table row state\n");
        return false;
    }
    ush_host *host = mzt_renderer_host(rnd);
    if (host && ush_host_wait_idle(host) != USH_OK) return false;
    umber *vk = mzt_renderer_vk_core(rnd);
    umber_text_optics drawn = vk ? umber_text_optics_get(vk) : umber_cpu_text_optics_get(mzt_renderer_cpu(rnd));
    umber_text_optics measured = umber_text_optics_get(mzt_renderer_measure_core(rnd));
#if MUZAITEN_UMBER_DEV_TOOLS
    if (host) {
        umber_cpu *popout = mzt_renderer_studio_cpu(rnd);
        if (!popout) return false;
        umber_text_optics pop = umber_cpu_text_optics_get(popout);
        if (popout == mzt_renderer_cpu(rnd) ||
            pop.gamma != drawn.gamma || pop.contrast != drawn.contrast) {
            fprintf(stderr, "smoke: Studio CPU fallback differs from the host text settings\n");
            return false;
        }
    }
#endif
    if (drawn.gamma != measured.gamma || drawn.contrast != measured.contrast ||
        (!getenv("MUZAITEN_TEXT_GAMMA") && drawn.gamma != 1.6f) ||
        (!getenv("MUZAITEN_TEXT_CONTRAST") && drawn.contrast != 0.35f)) {
        fprintf(stderr, "smoke: %s text optics draw=(%.3f,%.3f) measure=(%.3f,%.3f)\n",
                dark ? "dark" : "light", drawn.gamma, drawn.contrast, measured.gamma, measured.contrast);
        return false;
    }
    return true;
}

static bool smoke_playlist_extension_add(mzt_renderer *rnd) {
    int sockets[2] = {-1, -1};
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *ipc = mzt_ipc_create();
    bool ok = false;
    const char *step = "setup";
    char wire[8192];
    if (!ui || !ipc || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets) ||
        !mzt_ipc_attach_smoke_socket(ipc, sockets[0])) goto done;
    sockets[0] = -1;
    const int peer = sockets[1];
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    (void)smoke_peer_drain(peer, ipc, NULL, 0);
    if (!smoke_peer_send_and_poll(peer, ipc,
        "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,\"generation\":\"ext-add\"}")) goto done;
    (void)smoke_peer_drain_and_ack(peer, ipc, NULL, 0);
    if (!mzt_ipc_fetch_playlists(ipc) ||
        !mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_OBS_LIST, "observed-playlists", "{\"action\":\"list\"}")) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    if (!smoke_reply(peer, ipc, smoke_command_id(wire, "playlists-list"),
        "\"ok\":true,\"revision\":2,\"playlists\":[{\"id\":9,\"core_id\":\"pl-9\",\"name\":\"Local Mix\",\"track_count\":1}]") ||
        !smoke_reply(peer, ipc, smoke_command_id(wire, "observed-playlists"),
        "\"ok\":true,\"playlists\":[{\"id\":\"obs-1\",\"title\":\"Remote Mix\",\"count\":3,"
        "\"extension\":\"example.service\",\"service\":\"example-music\",\"collection_kind\":\"finite\",\"independent\":false}]")) goto done;

    mzt_playlist_add_item item = {0};
    cat_copy(item.path, sizeof(item.path), "muzaiten-ext:example.service/vid-42");
    cat_copy(item.ext_connection_id, sizeof(item.ext_connection_id), "conn-example-1");
    cat_copy(item.title, sizeof(item.title), "Ext Song");
    cat_copy(item.artist, sizeof(item.artist), "Ext Artist");
    cat_copy(item.album, sizeof(item.album), "Ext Album");
    item.duration_sec = 195.0;
    cat_copy(item.catalogue_route, sizeof(item.catalogue_route), "11111111-1111-1111-1111-111111111111");
    item.catalogue_serial = 7U;
    item.catalogue_row = 3;
    item.has_catalogue_coords = true;
    item.catalogue_detail = false;

    /* 1. Adding to local playlist sends structured items alongside paths, no premature toast, error toast on failure. */
    step = "local add error toast";
    if (!mzt_ui_set_add_pl_items(ui, &item, 1)) goto done;
    mzt_add_pl_reset_state(ui, st);
    ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
    ui->status_notice[0] = '\0';
    uint64_t notice_before = st->notice_seq;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (ui->active_modal != MZT_MODAL_NONE || ui->status_notice[0] != '\0' || st->notice_seq != notice_before) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t add_id = smoke_command_id(wire, "playlist-add-items");
    if (!add_id || !strstr(wire, "\"paths\":[\"muzaiten-ext:example.service/vid-42\"]") ||
        !strstr(wire, "\"items\":[{\"path\":\"muzaiten-ext:example.service/vid-42\"") ||
        !strstr(wire, "\"extension_connection_id\":\"conn-example-1\"") ||
        !strstr(wire, "\"route_id\":\"11111111-1111-1111-1111-111111111111\"") ||
        !strstr(wire, "\"serial\":7") || !strstr(wire, "\"row\":3")) goto done;
    if (!smoke_reply(peer, ipc, add_id, "\"ok\":false,\"error\":\"Extension account not connected\"")) goto done;
    if (st->notice_seq <= notice_before || !st->notice_is_error ||
        !strstr(st->notice_text, "Extension account not connected")) goto done;

    /* 2. Success reply emits non-error confirmation notice. */
    step = "local add ok toast";
    notice_before = st->notice_seq;
    if (!mzt_ui_set_add_pl_items(ui, &item, 1)) goto done;
    mzt_add_pl_reset_state(ui, st);
    ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    add_id = smoke_command_id(wire, "playlist-add-items");
    if (!add_id || !smoke_reply(peer, ipc, add_id, "\"ok\":true,\"added\":1")) goto done;
    if (st->notice_seq <= notice_before || st->notice_is_error ||
        !strstr(st->notice_text, "Added track to playlist")) goto done;

    /* 3. Selecting observed playlist sends observed-diff add without premature toast. */
    step = "observed add";
    notice_before = st->notice_seq;
    if (!mzt_ui_set_add_pl_items(ui, &item, 1)) goto done;
    mzt_add_pl_reset_state(ui, st);
    ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
    ui->status_notice[0] = '\0';
    send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_NONE);
    if (strcmp(ui->add_pl_selected_observed_id, "obs-1") != 0) goto done;
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (ui->active_modal != MZT_MODAL_NONE || ui->status_notice[0] != '\0' || st->notice_seq != notice_before) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t obs_add_id = smoke_command_id(wire, "observed-diff");
    if (!obs_add_id || !strstr(wire, "\"action\":\"add\"") || !strstr(wire, "\"id\":\"obs-1\"") ||
        !strstr(wire, "\"path\":\"muzaiten-ext:example.service/vid-42\"")) goto done;
    if (!smoke_reply(peer, ipc, obs_add_id, "\"ok\":true,\"id\":\"obs-1\"")) goto done;
    if (st->notice_seq <= notice_before || st->notice_is_error ||
        !strstr(st->notice_text, "draft")) goto done;

    /* 4. Create new playlist with extension items defers toast until reply. */
    step = "create with ext items";
    notice_before = st->notice_seq;
    if (!mzt_ui_set_add_pl_items(ui, &item, 1)) goto done;
    ui->active_modal = MZT_MODAL_TEXT_PROMPT;
    ui->prompt_action = MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS;
    (void)p6_text_input_set_text(&ui->modal_text_input, "Fresh Ext Playlist");
    ui->status_notice[0] = '\0';
    send_key_ev(ui, ipc, SDLK_RETURN, SDL_KMOD_NONE);
    if (ui->active_modal != MZT_MODAL_NONE || ui->status_notice[0] != '\0' || st->notice_seq != notice_before) goto done;
    (void)smoke_peer_drain(peer, ipc, wire, sizeof(wire));
    uint64_t create_id = smoke_command_id(wire, "playlist-create");
    if (!create_id || !strstr(wire, "\"name\":\"Fresh Ext Playlist\"") ||
        !strstr(wire, "\"items\":[{\"path\":\"muzaiten-ext:example.service/vid-42\"")) goto done;
    if (!smoke_reply(peer, ipc, create_id, "\"ok\":true,\"added\":1,\"core_id\":\"pl-new\"")) goto done;
    if (st->notice_seq <= notice_before || st->notice_is_error ||
        !strstr(st->notice_text, "Created playlist")) goto done;

    ok = true;
done:
    if (!ok) fprintf(stderr, "smoke-layout: playlist extension add failed at %s\n", step);
    if (sockets[0] >= 0) close(sockets[0]);
    if (sockets[1] >= 0) close(sockets[1]);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    return ok;
}

static bool smoke_skeletons_inline_paging_radio_ui(mzt_renderer *rnd, int width, int height) {
    bool ok = false;
    mzt_ui *u = mzt_ui_create(mzt_renderer_measure_core(rnd));
    mzt_ipc *c = mzt_ipc_create();
    mzt_access *acc = mzt_access_create();
    int sv[2] = {-1, -1};
    const char *fail_step = "init";
    if (!u || !c || !acc) goto cleanup;
    mzt_ui_attach_renderer(u, rnd);
    mzt_ui_apply_preset(u, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_theme(u, MZT_THEME_DARK);

    /* 1. Status bar job gating: radio_loading and dynamic_queue_loading must NOT trigger status bar. */
    {
        mzt_ipc_state probe = {0};
        probe.conn = MZT_CONN_CONNECTED;
        probe.protocol_version = 2;
        probe.radio_loading = true;
        probe.dynamic_queue_loading = true;
        if (mzt_ipc_has_active_job(&probe)) { fail_step = "active_job_radio_dyn"; goto cleanup; }
        umber_frame uf = {0};
        gishur_box sb = {0};
        if (!mzt_ui_build_frame(u, width, height, &probe, rnd, &uf) ||
            mzt_find_box(&u->last_gframe, ID_STATUS_BAR, &sb)) {
            fail_step = "status_bar_hidden_for_radio_dyn";
            goto cleanup;
        }
        probe.scan_running = true;
        if (!mzt_ipc_has_active_job(&probe)) { fail_step = "active_job_scan"; goto cleanup; }
        probe.scan_running = false;
        probe.backfill_running = true;
        if (!mzt_ipc_has_active_job(&probe)) { fail_step = "active_job_backfill"; goto cleanup; }
        probe.backfill_running = false;
        probe.analysis_running = true;
        if (!mzt_ipc_has_active_job(&probe)) { fail_step = "active_job_analysis"; goto cleanup; }
    }

    /* 2. Skeleton wave math: rest/peak alpha for dark/light, diagonal phase, reduced-motion & 10s freeze. */
    {
        uint8_t dark_rest = mzt_skel_bar_alpha(true, true, 900.0, 0.0f, 0.0f, 1.0f);
        uint8_t light_rest = mzt_skel_bar_alpha(false, true, 900.0, 0.0f, 0.0f, 1.0f);
        uint8_t dark_t0 = mzt_skel_bar_alpha(true, false, 0.0, 0.0f, 0.0f, 1.0f);
        uint8_t dark_peak = mzt_skel_bar_alpha(true, false, 900.0, 0.0f, 0.0f, 1.0f);
        uint8_t light_peak = mzt_skel_bar_alpha(false, false, 900.0, 0.0f, 0.0f, 1.0f);
        uint8_t dark_diag = mzt_skel_bar_alpha(true, false, 900.0, 700.0f, 0.0f, 1.0f);
        if (dark_rest != 20U || light_rest != 18U || dark_t0 != 20U ||
            dark_peak != 34U || light_peak != 30U || dark_diag != 20U) {
            fail_step = "skel_alpha_math";
            goto cleanup;
        }
        /* Width clamping to col_w - 16 px and empty rating column. */
        /* Width clamping to col_w - 16 px and empty rating column. */
        if (mzt_skel_col_width(0, COL_KIND_RATING, 100.0f) != 0.0f ||
            mzt_skel_col_width(3, COL_KIND_TITLE, 100.0f) != 84.0f ||
            mzt_skel_col_width(0, COL_KIND_INDEX, 48.0f) != 14.0f ||
            mzt_skel_col_width(0, COL_KIND_DURATION, 70.0f) != 28.0f ||
            mzt_skel_col_width(0, COL_KIND_YEAR, 58.0f) != 28.0f) {
            fail_step = "skel_col_width";
            goto cleanup;
        }
        /* Local-read reveal timing: 0 during first 100 ms, linear fade over next 120 ms, 1.0 at >= 220 ms. */
        u->skel_test_now_ms = 20000.0;
        u->skel_now_ms = 20000.0;
        u->skel_deadline_ns = 0ULL;
        u->system_reduced_motion = false;
        float f0 = mzt_skel_local_fade(u, 0xABCD1234ULL);
        bool woke_at_100 = (u->skel_deadline_ns != 0ULL);
        u->skel_now_ms = 20160.0;
        float f_mid = mzt_skel_local_fade(u, 0xABCD1234ULL);
        u->skel_now_ms = 20225.0;
        float f_full = mzt_skel_local_fade(u, 0xABCD1234ULL);
        if (f0 != 0.0f || !woke_at_100 || fabsf(f_mid - 0.5f) > 0.02f || f_full != 1.0f) {
            fail_step = "skel_local_read_fade";
            goto cleanup;
        }
        for (int swi = 0; swi < 4; ++swi) {
            u->skel_local_waits[swi].key = 0ULL;
            u->skel_local_waits[swi].since_ms = 0.0;
            u->skel_local_waits[swi].seen = false;
        }
    }

    /* 3. Socket-backed IPC + Pending/5s/Failed/Cancel Extension Radio + Queue Traps. */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) { fail_step = "socketpair"; goto cleanup; }
    if (!mzt_ipc_attach_smoke_socket(c, sv[0])) { close(sv[0]); fail_step = "attach_socket"; goto cleanup; }
    sv[0] = -1;
    const mzt_ipc_state *st = mzt_ipc_get_state(c);

    const char *hello_lines[] = {
        "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}",
        "{\"ok\":true,\"subscribed\":true}",
        "{\"ok\":true,\"queue_revision\":9,\"queue_index\":1,\"queue_autoplay_source\":\"Old Local\","
            "\"queue_source\":{\"id\":\"sess-r1\"},\"queue_radio_start\":null}",
        "{\"ok\":true,\"revision\":9,\"offset\":0,\"total\":2,\"tracks\":["
            "{\"index\":0,\"occurrence_id\":\"prev-occ-0\",\"title\":\"Previous First Track\",\"artist\":\"Prev Artist\","
            "\"album\":\"Prev Album\",\"path\":\"/tmp/prev.flac\"},"
            "{\"index\":1,\"occurrence_id\":\"seed-occ-1\",\"title\":\"Seed Song\",\"artist\":\"Seed Artist\","
            "\"album\":\"Seed Album\",\"path\":\"muzaiten-ext://ext.demo/track/1\","
            "\"extension_radio\":{\"extension_id\":\"ext.demo\",\"connection_id\":\"conn-1\","
            "\"connection_generation\":1,\"process_generation\":1}}]}",
    };
    for (size_t i = 0; i < sizeof(hello_lines) / sizeof(hello_lines[0]); ++i) {
        size_t len = strlen(hello_lines[i]);
        if (write(sv[1], hello_lines[i], len) != (ssize_t)len || write(sv[1], "\n", 1) != 1) {
            fail_step = "write_hello";
            goto cleanup;
        }
        (void)mzt_ipc_poll(c, 0);
    }

    /* 3a. Toast suppression when Queue is visible vs kept when Queue is hidden. */
    mzt_ui_set_view(u, MZT_VIEW_SEARCH);
    u->layout.show_right_sidebar = false;
    {
        mzt_extension_session sess = {0};
        cat_copy(sess.extension_id, sizeof(sess.extension_id), "ext.demo");
        cat_copy(sess.connection_id, sizeof(sess.connection_id), "conn-1");
        sess.connection_generation = 1;
        sess.process_generation = 1;
        if (!mzt_ipc_start_extension_radio(c, "seed-occ-1", &sess)) {
            fail_step = "start_ext_radio_hidden";
            goto cleanup;
        }
        /* Read request_id from wire. */
        char wire[4096] = "";
        (void)mzt_ipc_poll(c, 0);
        ssize_t wn = recv(sv[1], wire, sizeof(wire) - 1U, MSG_DONTWAIT);
        uint64_t req_id = 0;
        if (wn > 0) {
            wire[wn] = '\0';
            char *p = wire;
            while (p && *p) {
                char *nl = strchr(p, '\n');
                size_t l = nl ? (size_t)(nl - p) : strlen(p);
                mzt_json *doc = mzt_json_parse(p, l);
                if (doc && strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), "extension-radio-start") == 0) {
                    req_id = mzt_json_u64(mzt_json_get(doc, "request_id"), 0ULL);
                }
                mzt_json_free(doc);
                p = nl ? (nl + 1) : NULL;
            }
        }
        if (req_id == 0ULL) { fail_step = "ext_radio_req_id_hidden"; goto cleanup; }
        char reply[1024];
        snprintf(reply, sizeof(reply),
                 "{\"request_id\":%llu,\"ok\":true,\"started\":true,\"pending\":true,"
                 "\"status\":{\"queue_revision\":9,\"queue_radio_start\":{\"id\":42,\"state\":\"pending\","
                 "\"seed_occurrence_id\":\"seed-occ-1\",\"source\":\"Demo Stream\","
                 "\"label\":\"Mix\",\"error\":\"\"}}}\n",
                 (unsigned long long)req_id);
        if (write(sv[1], reply, strlen(reply)) != (ssize_t)strlen(reply)) { fail_step = "write_reply_hidden"; goto cleanup; }
        (void)mzt_ipc_poll(c, 0);
        if (mzt_ipc_queue_mutation_pending(c)) { fail_step = "mutation_pending_not_cleared"; goto cleanup; }
        umber_frame uf = {0};
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            strcmp(u->status_notice, "Started Extension Radio") != 0) {
            fail_step = "toast_kept_when_queue_hidden";
            goto cleanup;
        }
    }

    uint64_t inflight_q_req_id = 0ULL;
    /* Now with Queue visible: toast must be dropped. */
    u->status_notice[0] = '\0';
    mzt_ui_set_view(u, MZT_VIEW_QUEUE);
    {
        mzt_extension_session sess = {0};
        cat_copy(sess.extension_id, sizeof(sess.extension_id), "ext.demo");
        cat_copy(sess.connection_id, sizeof(sess.connection_id), "conn-1");
        sess.connection_generation = 1;
        sess.process_generation = 1;
        if (!mzt_ipc_start_extension_radio(c, "seed-occ-1", &sess)) {
            fail_step = "start_ext_radio_visible";
            goto cleanup;
        }
        char wire[4096] = "";
        (void)mzt_ipc_poll(c, 0);
        ssize_t wn = recv(sv[1], wire, sizeof(wire) - 1U, MSG_DONTWAIT);
        uint64_t req_id = 0;
        if (wn > 0) {
            wire[wn] = '\0';
            char *p = wire;
            while (p && *p) {
                char *nl = strchr(p, '\n');
                size_t l = nl ? (size_t)(nl - p) : strlen(p);
                mzt_json *doc = mzt_json_parse(p, l);
                if (doc && strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), "extension-radio-start") == 0) {
                    req_id = mzt_json_u64(mzt_json_get(doc, "request_id"), 0ULL);
                }
                mzt_json_free(doc);
                p = nl ? (nl + 1) : NULL;
            }
        }
        char reply[1024];
        snprintf(reply, sizeof(reply),
                 "{\"request_id\":%llu,\"ok\":true,\"started\":true,\"pending\":true,"
                 "\"status\":{\"queue\":{\"revision\":10,\"count\":1,\"current_index\":0,"
                 "\"queue_radio_start\":{\"id\":43,\"state\":\"pending\","
                 "\"seed_occurrence_id\":\"seed-occ-1\",\"source\":\"Demo Stream\","
                 "\"label\":\"Mix\",\"error\":\"\"}}}}\n",
                 (unsigned long long)req_id);
        if (write(sv[1], reply, strlen(reply)) != (ssize_t)strlen(reply)) { fail_step = "write_reply_visible"; goto cleanup; }
        (void)mzt_ipc_poll(c, 0);
        /* Drain any automatic queue slice fetch and capture its request_id if still in flight. */
        char drain_buf[4096] = "";
        ssize_t dn = recv(sv[1], drain_buf, sizeof(drain_buf) - 1U, MSG_DONTWAIT);
        if (dn > 0) {
            drain_buf[dn] = '\0';
            char *dp = drain_buf;
            while (dp && *dp) {
                char *nl = strchr(dp, '\n');
                size_t l = nl ? (size_t)(nl - dp) : strlen(dp);
                mzt_json *doc = mzt_json_parse(dp, l);
                if (doc && strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), "queue") == 0) {
                    inflight_q_req_id = mzt_json_u64(mzt_json_get(doc, "request_id"), 0ULL);
                }
                mzt_json_free(doc);
                dp = nl ? (nl + 1) : NULL;
            }
        }
    }

    /* 3b. Pending divider at sep == total (1), row 0 shows selected seed even while slice is stale
     * (rev 9 != rev 10), source from queue_radio_start.source (NOT queue_autoplay_source),
     * viewport-filling skeletons with 0 scroll extent, 50ms deadline (NOT continuous frames),
     * unfocused-visible still animating, reduced-motion freeze, 10s freeze, and accessibility single status node. */
    {
        double base_t = st->radio_start_since_ms > 0.0 ? st->radio_start_since_ms : mzt_now_ms();
        u->skel_test_now_ms = base_t + 100.0;
        u->system_reduced_motion = false;
        umber_frame uf = {0};
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf)) { fail_step = "build_pending_q"; goto cleanup; }
        if (u->status_notice[0] != '\0') { fail_step = "toast_not_dropped_when_queue_visible"; goto cleanup; }
        if (mzt_queue_sep_row(u, st) != 1 || u->last_list_max_scroll != 0.0) {
            fail_step = "pending_sep_or_scroll_extent";
            goto cleanup;
        }
        /* Row 0 must show Seed Song (from seed_occurrence_id), NOT Previous First Track from stale rev 9 slice. */
        if (u->vis_row_count < 1 || strcmp(u->vis_rows[0].title, "Seed Song") != 0 ||
            strcmp(u->vis_rows[0].occurrence_id, "seed-occ-1") != 0 ||
            smoke_frame_has_text(&uf, 0U, "Previous First Track")) {
            fail_step = "pending_stale_slice_showed_wrong_seed";
            goto cleanup;
        }
        if (!smoke_frame_has_text(&uf, 0U, "Demo Stream") ||
            smoke_frame_has_text(&uf, 0U, "Old Local") ||
            smoke_frame_has_text(&uf, 0U, "Still loading radio...")) {
            fail_step = "pending_divider_source_lt5s";
            goto cleanup;
        }
        /* Must schedule 50ms deadline (unfocused visible window has no focus gate!) and NEVER continuous frames. */
        if (!u->skel_drawn_this_frame || u->skel_deadline_ns == 0ULL ||
            mzt_skel_wait_ms(u, 250) > 50 || mzt_ui_needs_continuous_frames(u)) {
            fail_step = "skel_50ms_deadline_or_continuous";
            goto cleanup;
        }
        /* Verify vis_rows: row 0 = seed, row 1 = separator, rows 2+ = skeleton (is_skeleton && !is_separator). */
        if (u->vis_row_count < 4 ||
            u->vis_rows[0].global_index != 0 || u->vis_rows[0].is_skeleton || u->vis_rows[0].is_separator ||
            !u->vis_rows[1].is_separator || u->vis_rows[1].is_skeleton ||
            !u->vis_rows[2].is_skeleton || u->vis_rows[2].is_separator || u->vis_rows[2].renders_artwork) {
            fail_step = "pending_vis_rows_flags";
            goto cleanup;
        }
        /* Trap 3 & 4: right-click skeleton row does NOT open Hide separator; left-click does NOT select it. */
        gishur_box skel_b = {0};
        if (!mzt_ui_find_node_box(u, ID_ROW_BASE + 2ULL * 16ULL, &skel_b)) {
            fail_step = "skel_row_box";
            goto cleanup;
        }
        if (mzt_ui_open_context_menu_at(u, skel_b.x + 12.0f, skel_b.y + skel_b.height * 0.5f, st) ||
            u->ctx_menu.open) {
            fail_step = "skel_right_click_opened_menu";
            goto cleanup;
        }
        /* Trap 4 (drag/drop): dragging row 0 onto a skeleton row must NOT send a queue-move command. */
        {
            gishur_box seed_b = {0};
            if (!mzt_ui_find_node_box(u, ID_ROW_BASE, &seed_b)) {
                fail_step = "seed_row_box";
                goto cleanup;
            }
            SDL_Event down = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                .down = true, .clicks = 1, .x = seed_b.x + 20.0f, .y = seed_b.y + seed_b.height * 0.5f}};
            SDL_Event move = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .state = SDL_BUTTON_LMASK,
                .x = skel_b.x + 20.0f, .y = skel_b.y + skel_b.height * 0.5f}};
            SDL_Event up = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_UP, .button = SDL_BUTTON_LEFT,
                .down = false, .clicks = 1, .x = skel_b.x + 20.0f, .y = skel_b.y + skel_b.height * 0.5f}};
            (void)mzt_ui_handle_event(u, &down, c, NULL);
            (void)mzt_ui_handle_event(u, &move, c, NULL);
            if (u->row_drag_drop_row >= 0) {
                fail_step = "skel_drag_drop_row_not_rejected";
                goto cleanup;
            }
            (void)mzt_ui_handle_event(u, &up, c, NULL);
            (void)mzt_ipc_poll(c, 0);
            char drag_wire[2048] = "";
            ssize_t dn = recv(sv[1], drag_wire, sizeof(drag_wire) - 1U, MSG_DONTWAIT);
            if (dn > 0) {
                drag_wire[dn] = '\0';
                if (strstr(drag_wire, "\"queue-move\"") != NULL) {
                    fail_step = "skel_drop_sent_queue_move";
                    goto cleanup;
                }
            }
        }
        /* Trap 2: ui_access.c exposes ONE "Loading tracks" status node, NOT 50 separators. */
        const ush_access_tree *tree = mzt_access_build(acc, u, st, width, height, true);
        if (!tree) { fail_step = "access_tree_pending"; goto cleanup; }
        int sep_cnt = 0, load_cnt = 0;
        for (size_t i = 0; i < tree->count; ++i) {
            if (strcmp(tree->nodes[i].role, "separator") == 0) sep_cnt++;
            if (strcmp(tree->nodes[i].role, "status") == 0 &&
                strcmp(tree->nodes[i].name, "Loading tracks") == 0) load_cnt++;
        }
        if (sep_cnt != 1 || load_cnt != 1) {
            fail_step = "access_single_loading_status";
            goto cleanup;
        }

        /* Context menu on pending divider captures request id 43 at open time; even if a newer request 44
         * arrives before click, clicking the stale menu still sends queue-radio-cancel with id 43. */
        gishur_box div_b = {0};
        if (!mzt_ui_find_node_box(u, ID_ROW_BASE + 16ULL, &div_b) ||
            !mzt_ui_open_context_menu_at(u, div_b.x + 12.0f, div_b.y + div_b.height * 0.5f, st) ||
            !u->ctx_menu.open || u->ctx_menu.count < 1 ||
            strcmp(u->ctx_menu.items[0].label, "Cancel radio") != 0) {
            fail_step = "pending_divider_cancel_ctx";
            goto cleanup;
        }
        const char *newer_radio_delta =
            "{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":1,\"queue_revision\":10,"
            "\"queue_radio_start\":{\"id\":44,\"state\":\"pending\","
            "\"seed_occurrence_id\":\"seed-occ-1\",\"source\":\"Demo Stream\","
            "\"label\":\"Mix\",\"error\":\"\"}}\n";
        if (write(sv[1], newer_radio_delta, strlen(newer_radio_delta)) != (ssize_t)strlen(newer_radio_delta)) {
            fail_step = "write_newer_radio_delta";
            goto cleanup;
        }
        (void)mzt_ipc_poll(c, 0);
        if (!mzt_ui_invoke_ctx_action(u, 0, c, NULL)) { fail_step = "invoke_cancel_radio"; goto cleanup; }
        char cwire[2048] = "";
        (void)mzt_ipc_poll(c, 0);
        ssize_t cn = recv(sv[1], cwire, sizeof(cwire) - 1U, MSG_DONTWAIT);
        if (cn <= 0) { fail_step = "cancel_radio_wire_empty"; goto cleanup; }
        cwire[cn] = '\0';
        if (!strstr(cwire, "\"queue-radio-cancel\"") || !strstr(cwire, "\"id\":43") ||
            strstr(cwire, "\"id\":44") != NULL) {
            fail_step = "cancel_radio_wire_payload";
            goto cleanup;
        }

        /* >= 5 s transition shows "Still loading radio..." on divider. */
        u->skel_test_now_ms = base_t + 5200.0;
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            !smoke_frame_has_text(&uf, 0U, "Still loading radio...")) {
            fail_step = "pending_5s_still_loading";
            goto cleanup;
        }

        /* >= 10 s freezes skeleton motion and stops scheduling 50ms repaints. */
        u->skel_test_now_ms = base_t + 11000.0;
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) || u->skel_deadline_ns != 0ULL) {
            fail_step = "skel_10s_freeze";
            goto cleanup;
        }

        /* Reduced motion freezes shimmer (no 50ms deadline), even at t = 6000 ms (past 5s radio deadline). */
        u->skel_since_ms = base_t;
        u->skel_test_now_ms = base_t + 6000.0;
        u->system_reduced_motion = true;
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) || u->skel_deadline_ns != 0ULL) {
            fail_step = "skel_reduced_motion_freeze";
            goto cleanup;
        }
        u->system_reduced_motion = false;

        /* Mirror check in Right Sidebar Queue while pending (>= 5 s): must ALSO show Seed Song, not Previous First Track. */
        u->layout.show_right_sidebar = true;
        u->layout.show_right_queue = true;
        mzt_ui_set_view(u, MZT_VIEW_LIBRARY);
        u->skel_test_now_ms = base_t + 5500.0;
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            u->vis_rs_row_count < 3 ||
            strcmp(u->vis_rs_rows[0].title, "Seed Song") != 0 ||
            strcmp(u->vis_rs_rows[0].occurrence_id, "seed-occ-1") != 0 ||
            !u->vis_rs_rows[1].is_separator ||
            !u->vis_rs_rows[2].is_skeleton || u->vis_rs_rows[2].is_separator ||
            u->last_rs_queue_max_scroll != 0.0 ||
            !smoke_frame_has_text(&uf, 0U, "Still loading radio...")) {
            fail_step = "rs_queue_pending_mirror";
            goto cleanup;
        }

        /* Sticky pending hold: commit delta uses real runtime nested status.queue.{revision,count}
         * (no top-level queue_revision) and must advance revision 10 -> 11 without reverting it. */
        const char *commit_delta =
            "{\"type\":\"delta\",\"domain\":\"dynamic_queue\",\"status\":{\"queue\":{\"revision\":11,"
            "\"count\":3,\"queue_generated_start_index\":1,\"queue_radio_start\":null}}}\n";
        if (write(sv[1], commit_delta, strlen(commit_delta)) != (ssize_t)strlen(commit_delta)) {
            fail_step = "write_commit_delta";
            goto cleanup;
        }
        (void)mzt_ipc_poll(c, 0);
        mzt_ui_set_view(u, MZT_VIEW_QUEUE);
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            !u->queue_radio_hold_pending || u->vis_row_count < 3 ||
            strcmp(u->vis_rows[0].occurrence_id, "seed-occ-1") != 0 ||
            strcmp(u->vis_rows[0].title, "Seed Song") != 0 ||
            smoke_frame_has_text(&uf, 0U, "Previous First Track") ||
            !u->vis_rows[1].is_separator || !u->vis_rows[2].is_skeleton) {
            fail_step = "sticky_pending_hold_before_slice";
            goto cleanup;
        }
        mzt_ui_set_view(u, MZT_VIEW_LIBRARY);
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            !u->queue_radio_hold_pending || u->vis_rs_row_count < 3 ||
            strcmp(u->vis_rs_rows[0].occurrence_id, "seed-occ-1") != 0 ||
            strcmp(u->vis_rs_rows[0].title, "Seed Song") != 0 ||
            !u->vis_rs_rows[1].is_separator || !u->vis_rs_rows[2].is_skeleton) {
            fail_step = "rs_sticky_pending_hold_before_slice";
            goto cleanup;
        }
        mzt_ui_set_view(u, MZT_VIEW_QUEUE);
        /* Once the matching revision-11 slice arrives, real rows replace skeletons immediately. */
        uint64_t q11_req_id = inflight_q_req_id;
        {
            char qwire[4096] = "";
            ssize_t qn = recv(sv[1], qwire, sizeof(qwire) - 1U, MSG_DONTWAIT);
            if (qn > 0) {
                qwire[qn] = '\0';
                char *qp = qwire;
                while (qp && *qp) {
                    char *nl = strchr(qp, '\n');
                    size_t l = nl ? (size_t)(nl - qp) : strlen(qp);
                    mzt_json *doc = mzt_json_parse(qp, l);
                    if (doc && strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), "queue") == 0) {
                        q11_req_id = mzt_json_u64(mzt_json_get(doc, "request_id"), 0ULL);
                    }
                    mzt_json_free(doc);
                    qp = nl ? (nl + 1) : NULL;
                }
            }
        }
        char slice_11[1024];
        snprintf(slice_11, sizeof(slice_11),
                 "{\"request_id\":%llu,\"ok\":true,\"revision\":11,\"offset\":0,\"total\":3,\"tracks\":["
                 "{\"index\":0,\"occurrence_id\":\"seed-occ-1\",\"title\":\"Seed Song\",\"is_generated\":false,"
                 "\"extension_radio\":{\"extension_id\":\"ext.demo\",\"connection_id\":\"conn-1\","
                 "\"connection_generation\":1,\"process_generation\":1}},"
                 "{\"index\":1,\"occurrence_id\":\"rec-1\",\"title\":\"Rec 1\",\"is_generated\":true},"
                 "{\"index\":2,\"occurrence_id\":\"rec-2\",\"title\":\"Rec 2\",\"is_generated\":true}]}\n",
                 (unsigned long long)q11_req_id);
        if (write(sv[1], slice_11, strlen(slice_11)) != (ssize_t)strlen(slice_11)) {
            fail_step = "write_slice_11";
            goto cleanup;
        }
        (void)mzt_ipc_poll(c, 0);
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            u->queue_radio_hold_pending || u->skel_drawn_this_frame ||
            u->vis_row_count != 4 || u->vis_rows[2].is_skeleton ||
            u->vis_rows[2].global_index != 1 || u->vis_rows[3].global_index != 2) {
            fail_step = "real_rows_replace_skeletons_immediately";
            goto cleanup;
        }
    }

    /* 3c. Failed state ("failed") shows "Could not load radio" + Retry button in both Queue and RS Queue. */
    {
        const char *fail_ev =
            "{\"type\":\"delta\",\"domain\":\"dynamic_queue\",\"status\":{\"queue\":{\"revision\":11,\"count\":1,"
            "\"queue_generated_start_index\":-1,\"queue_radio_start\":"
            "{\"id\":43,\"state\":\"failed\",\"seed_occurrence_id\":\"seed-occ-1\","
            "\"source\":\"Demo Stream\",\"label\":\"Mix\",\"error\":\"Radio failed\"}}}}\n";
        if (write(sv[1], fail_ev, strlen(fail_ev)) != (ssize_t)strlen(fail_ev)) { fail_step = "write_fail_ev"; goto cleanup; }
        (void)mzt_ipc_poll(c, 0);

        umber_frame uf = {0};
        mzt_ui_set_view(u, MZT_VIEW_QUEUE);
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            !smoke_frame_has_text(&uf, 0U, "Could not load radio") ||
            !smoke_frame_has_text(&uf, 0U, "Retry") ||
            u->last_queue_radio_retry_box.width <= 0.0f) {
            fail_step = "queue_failed_divider";
            goto cleanup;
        }
        const ush_access_tree *ftree = mzt_access_build(acc, u, st, width, height, true);
        bool has_retry_btn = false;
        for (size_t i = 0; ftree && i < ftree->count; ++i) {
            if (strcmp(ftree->nodes[i].id, "queue/radio-retry") == 0 &&
                strcmp(ftree->nodes[i].name, "Retry") == 0) has_retry_btn = true;
        }
        if (!has_retry_btn) { fail_step = "queue_failed_access_retry"; goto cleanup; }

        /* Clicking Retry on the failed divider sends extension-radio-start for the seed. */
        {
            char drain_b[4096];
            while (recv(sv[1], drain_b, sizeof(drain_b), MSG_DONTWAIT) > 0) {}
            SDL_Event clk = {.button = {
                .type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT, .down = true, .clicks = 1,
                .x = u->last_queue_radio_retry_box.x + u->last_queue_radio_retry_box.width * 0.5f,
                .y = u->last_queue_radio_retry_box.y + u->last_queue_radio_retry_box.height * 0.5f,
            }};
            (void)mzt_ui_handle_event(u, &clk, c, NULL);
            (void)mzt_ipc_poll(c, 0);
            char rwire[2048] = "";
            ssize_t rn = recv(sv[1], rwire, sizeof(rwire) - 1U, MSG_DONTWAIT);
            if (rn <= 0) { fail_step = "failed_retry_wire_empty"; goto cleanup; }
            rwire[rn] = '\0';
            if (!strstr(rwire, "\"extension-radio-start\"") || !strstr(rwire, "\"seed-occ-1\"")) {
                fail_step = "failed_retry_wire_payload";
                goto cleanup;
            }
            /* Complete the retry request so later queue fetches are not blocked behind it. */
            uint64_t retry_req_id = 0ULL;
            char *rp = rwire;
            while (rp && *rp) {
                char *nl = strchr(rp, '\n');
                size_t l = nl ? (size_t)(nl - rp) : strlen(rp);
                mzt_json *doc = mzt_json_parse(rp, l);
                if (doc && strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), "extension-radio-start") == 0) {
                    retry_req_id = mzt_json_u64(mzt_json_get(doc, "request_id"), 0ULL);
                }
                mzt_json_free(doc);
                rp = nl ? (nl + 1) : NULL;
            }
            if (retry_req_id > 0ULL) {
                char rrep[256];
                snprintf(rrep, sizeof(rrep), "{\"request_id\":%llu,\"ok\":true,\"started\":false}\n",
                         (unsigned long long)retry_req_id);
                if (write(sv[1], rrep, strlen(rrep)) != (ssize_t)strlen(rrep)) {
                    fail_step = "write_retry_ack";
                    goto cleanup;
                }
                (void)mzt_ipc_poll(c, 0);
            }
        }

        /* Mirror in Right Sidebar Queue. */
        u->layout.show_right_sidebar = true;
        u->layout.show_right_queue = true;
        mzt_ui_set_view(u, MZT_VIEW_LIBRARY);
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            !smoke_frame_has_text(&uf, 0U, "Could not load radio") ||
            u->last_rs_radio_retry_box.width <= 0.0f) {
            fail_step = "rs_queue_failed_divider";
            goto cleanup;
        }

        /* 3d. Reordering seed to index 1 while queue_radio_start is active must NOT duplicate the seed on row 0. */
        uint64_t q12_req_id = 0ULL;
        const char *reordered_delta =
            "{\"type\":\"delta\",\"domain\":\"queue\",\"status\":{\"queue\":{\"revision\":12,\"count\":2,"
            "\"queue_generated_start_index\":-1,\"queue_radio_start\":"
            "{\"id\":45,\"state\":\"failed\",\"seed_occurrence_id\":\"seed-occ-1\","
            "\"source\":\"Demo Stream\",\"label\":\"Mix\",\"error\":\"Radio failed\"}}}}\n";
        if (write(sv[1], reordered_delta, strlen(reordered_delta)) != (ssize_t)strlen(reordered_delta)) {
            fail_step = "write_reordered_delta";
            goto cleanup;
        }
        (void)mzt_ipc_poll(c, 0);
        for (int tries = 0; tries < 2 && q12_req_id == 0ULL; ++tries) {
            if (tries == 1) {
                (void)mzt_ipc_fetch_queue(c, 0, 512, false);
                (void)mzt_ipc_poll(c, 0);
            }
            for (;;) {
                char qwire[4096] = "";
                ssize_t qn = recv(sv[1], qwire, sizeof(qwire) - 1U, MSG_DONTWAIT);
                if (qn <= 0) break;
                qwire[qn] = '\0';
                char *qp = qwire;
                while (qp && *qp) {
                    char *nl = strchr(qp, '\n');
                    size_t l = nl ? (size_t)(nl - qp) : strlen(qp);
                    mzt_json *doc = mzt_json_parse(qp, l);
                    if (doc && strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), "queue") == 0) {
                        q12_req_id = mzt_json_u64(mzt_json_get(doc, "request_id"), 0ULL);
                    }
                    mzt_json_free(doc);
                    qp = nl ? (nl + 1) : NULL;
                }
            }
        }
        if (q12_req_id == 0ULL) { fail_step = "q12_req_id_missing"; goto cleanup; }
        char slice_12[1024];
        snprintf(slice_12, sizeof(slice_12),
                 "{\"request_id\":%llu,\"ok\":true,\"revision\":12,\"offset\":0,\"total\":2,\"tracks\":["
                 "{\"index\":0,\"occurrence_id\":\"other-occ-0\",\"title\":\"Other Track\",\"artist\":\"Other\"},"
                 "{\"index\":1,\"occurrence_id\":\"seed-occ-1\",\"title\":\"Seed Song\",\"artist\":\"Seed\","
                 "\"extension_radio\":{\"extension_id\":\"ext.demo\",\"connection_id\":\"conn-1\","
                 "\"connection_generation\":1,\"process_generation\":1}}]}\n",
                 (unsigned long long)q12_req_id);
        if (write(sv[1], slice_12, strlen(slice_12)) != (ssize_t)strlen(slice_12)) {
            fail_step = "write_slice_12";
            goto cleanup;
        }
        (void)mzt_ipc_poll(c, 0);
        mzt_ui_set_view(u, MZT_VIEW_QUEUE);
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            u->vis_row_count < 3 ||
            strcmp(u->vis_rows[0].occurrence_id, "other-occ-0") != 0 ||
            strcmp(u->vis_rows[1].occurrence_id, "seed-occ-1") != 0) {
            fail_step = "reordered_seed_duplicated_in_queue";
            goto cleanup;
        }
        mzt_ui_set_view(u, MZT_VIEW_LIBRARY);
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf) ||
            u->vis_rs_row_count < 3 ||
            strcmp(u->vis_rs_rows[0].occurrence_id, "other-occ-0") != 0 ||
            strcmp(u->vis_rs_rows[1].occurrence_id, "seed-occ-1") != 0) {
            fail_step = "reordered_seed_duplicated_in_rs_queue";
            goto cleanup;
        }

        /* 3e. Stale Retry context menu AND stale inline/accessible Retry button must NOT target a replaced request. */
        mzt_ui_set_view(u, MZT_VIEW_QUEUE);
        if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf)) { fail_step = "build_before_stale_retry"; goto cleanup; }
        const ush_access_tree *tree45 = mzt_access_build(acc, u, st, width, height, true);
        if (!tree45) { fail_step = "access_tree_45"; goto cleanup; }
        uint64_t rev45 = tree45->revision;
        gishur_box retry45_box = u->last_queue_radio_retry_box;
        if (retry45_box.width <= 0.0f || u->last_queue_radio_retry_req_id != 45) {
            fail_step = "retry45_box_or_req_id";
            goto cleanup;
        }
        gishur_box fdiv_b = {0};
        if (!mzt_ui_find_node_box(u, ID_ROW_BASE + 2ULL * 16ULL, &fdiv_b) ||
            !mzt_ui_open_context_menu_at(u, fdiv_b.x + 12.0f, fdiv_b.y + fdiv_b.height * 0.5f, st) ||
            !u->ctx_menu.open || u->ctx_menu.count < 1 ||
            strcmp(u->ctx_menu.items[0].label, "Retry") != 0) {
            fail_step = "open_failed_retry_ctx";
            goto cleanup;
        }
        /* Replace failed request 45 (seed-occ-1) with failed request 46 (other-occ-0). */
        const char *replace_fail_delta =
            "{\"type\":\"delta\",\"domain\":\"dynamic_queue\",\"status\":{\"queue\":{\"revision\":12,\"count\":2,"
            "\"queue_radio_start\":{\"id\":46,\"state\":\"failed\",\"seed_occurrence_id\":\"other-occ-0\","
            "\"source\":\"Demo Stream\",\"label\":\"Mix\",\"error\":\"Radio failed\"}}}}\n";
        if (write(sv[1], replace_fail_delta, strlen(replace_fail_delta)) != (ssize_t)strlen(replace_fail_delta)) {
            fail_step = "write_replace_fail_delta";
            goto cleanup;
        }
        (void)mzt_ipc_poll(c, 0);
        {
            char drain_b[4096];
            while (recv(sv[1], drain_b, sizeof(drain_b), MSG_DONTWAIT) > 0) {}
            /* Clicking stale context menu Retry (captured id 45) must send nothing. */
            (void)mzt_ui_invoke_ctx_action(u, 0, c, NULL);
            /* Clicking cached inline Retry button box (drawn for id 45) before redraw must send nothing. */
            SDL_Event stale_clk = {.button = {
                .type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT, .down = true, .clicks = 1,
                .x = retry45_box.x + retry45_box.width * 0.5f,
                .y = retry45_box.y + retry45_box.height * 0.5f,
            }};
            (void)mzt_ui_handle_event(u, &stale_clk, c, NULL);
            (void)mzt_ipc_poll(c, 0);
            char swire[2048] = "";
            ssize_t sn = recv(sv[1], swire, sizeof(swire) - 1U, MSG_DONTWAIT);
            if (sn > 0) {
                swire[sn] = '\0';
                if (strstr(swire, "\"extension-radio-start\"") != NULL) {
                    fail_step = "stale_retry_started_radio";
                    goto cleanup;
                }
            }
            /* Rebuilding frame + access tree for request 46 must bump accessibility revision. */
            if (!mzt_ui_build_frame(u, width, height, st, rnd, &uf)) { fail_step = "build_after_req46"; goto cleanup; }
            const ush_access_tree *tree46 = mzt_access_build(acc, u, st, width, height, true);
            if (!tree46 || tree46->revision == rev45) {
                fail_step = "access_rev_did_not_bump_on_req46";
                goto cleanup;
            }
        }

        /* 3f. Empty-table Library local-read skeleton at 300 ms must expose a Loading tracks access status node. */
        {
            mzt_ipc_state *ls = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
            if (!ls) { fail_step = "lib_skel_oom"; goto cleanup; }
            ls->conn = MZT_CONN_CONNECTED;
            ls->protocol_version = 2;
            ls->lib_tracks_loading = true;
            ls->lib_tracks_loaded = false;
            ls->lib_track_count = 0;
            mzt_ui_set_view(u, MZT_VIEW_LIBRARY);
            u->layout.show_right_sidebar = false;
            double lib_t = mzt_now_ms() + 20000.0;
            u->skel_test_now_ms = lib_t;
            if (!mzt_ui_build_frame(u, width, height, ls, rnd, &uf)) {
                free(ls);
                fail_step = "lib_skel_frame0";
                goto cleanup;
            }
            u->skel_test_now_ms = lib_t + 300.0;
            if (!mzt_ui_build_frame(u, width, height, ls, rnd, &uf) ||
                !u->list_local_loading_skel) {
                free(ls);
                fail_step = "lib_skel_300ms";
                goto cleanup;
            }
            const ush_access_tree *ltree = mzt_access_build(acc, u, ls, width, height, true);
            int lib_load_cnt = 0;
            for (size_t i = 0; ltree && i < ltree->count; ++i) {
                if (strcmp(ltree->nodes[i].role, "status") == 0 &&
                    strcmp(ltree->nodes[i].name, "Loading tracks") == 0) lib_load_cnt++;
            }
            free(ls);
            if (lib_load_cnt != 1) {
                fail_step = "lib_skel_access_status_missing";
                goto cleanup;
            }
        }
    }

    /* 4. Extension detail: fixed overlay footer fbox removed (vp_h unchanged), reserved skeleton tail
     * does NOT change last_ext_real_max_scroll or ext_vis_order, End jumps to real rows,
     * no skeletons on quiet_refresh or saved_tail, and loading_visit never modifies ext_scroll_y. */
    {
        mzt_ipc_state *es = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
        mzt_ext_item *eitems = (mzt_ext_item *)calloc(60U, sizeof(mzt_ext_item));
        int *ridxs = (int *)calloc(60U, sizeof(int));
        mzt_ext_section esec = {0};
        if (!es || !eitems || !ridxs) { free(es); free(eitems); free(ridxs); fail_step = "ext_oom"; goto cleanup; }
        es->conn = MZT_CONN_CONNECTED;
        es->protocol_version = 2;
        es->extensions_loaded = true;
        es->ext_route_open = true;
        es->ext_in_detail = true;
        es->ext_has_detail_root = true;
        es->ext_content_id = 77ULL;
        es->ext_items_rev = 1ULL;
        es->ext_total_count = 120;
        cat_copy(es->ext_collection_kind, sizeof(es->ext_collection_kind), "finite");
        cat_copy(es->ext_detail_root.kind, sizeof(es->ext_detail_root.kind), "playlist");
        cat_copy(es->ext_detail_root.title, sizeof(es->ext_detail_root.title), "Long Playlist");
        for (int i = 0; i < 60; ++i) {
            snprintf(eitems[i].title, sizeof(eitems[i].title), "Track %02d", i + 1);
            snprintf(eitems[i].artist, sizeof(eitems[i].artist), "Artist %02d", i + 1);
            eitems[i].playable = true;
            eitems[i].duration_sec = 180.0;
            ridxs[i] = i;
        }
        esec.is_list = true;
        esec.row_indices = ridxs;
        esec.row_count = 60;
        es->ext_items = eitems;
        es->ext_item_count = 60U;
        es->ext_sections = &esec;
        es->ext_section_count = 1U;

        mzt_ui_set_view(u, MZT_VIEW_EXTENSIONS);
        u->ext_scroll_y = 0.0;
        u->skel_test_now_ms = 50000.0;
        umber_frame uf = {0};

        /* Complete state (has_more = false): measure baseline ext_last_vp_h and real max scroll. */
        es->ext_has_more = false;
        if (!mzt_ui_build_frame(u, width, height, es, rnd, &uf)) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_complete_build"; goto cleanup;
        }
        float vp_h_complete = u->ext_last_vp_h;
        double real_max_complete = u->last_ext_real_max_scroll;
        if (smoke_frame_has_text(&uf, 0U, "Showing 60")) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_showing_text_removed"; goto cleanup;
        }

        /* Finite has_more = true: viewport height MUST stay identical (no fixed fbox),
         * last_ext_real_max_scroll MUST stay identical (Trap 1), last_ext_max_scroll grows by reserved tail,
         * and ext_vis_order_count stays 60 (Trap 4). */
        es->ext_has_more = true;
        cat_copy(es->ext_next_cursor, sizeof(es->ext_next_cursor), "page-2");
        if (!mzt_ui_build_frame(u, width, height, es, rnd, &uf)) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_has_more_build"; goto cleanup;
        }
        if (fabsf(u->ext_last_vp_h - vp_h_complete) > 0.5f ||
            fabs(u->last_ext_real_max_scroll - real_max_complete) > 0.5 ||
            u->last_ext_max_scroll <= real_max_complete + 100.0 ||
            u->ext_vis_order_count != 60) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_reserved_tail_invariants"; goto cleanup;
        }

        /* Scroll to bottom of real rows so skeleton tail is visible; verify single access status node. */
        u->ext_scroll_y = u->last_ext_real_max_scroll + 120.0;
        if (!mzt_ui_build_frame(u, width, height, es, rnd, &uf) || !u->skel_drawn_this_frame ||
            u->ext_skel_tail_box.height <= 0.0f) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_skel_tail_visible"; goto cleanup;
        }
        const ush_access_tree *etree = mzt_access_build(acc, u, es, width, height, true);
        int eload_cnt = 0;
        for (size_t i = 0; etree && i < etree->count; ++i) {
            if (strcmp(etree->nodes[i].id, "extensions/list-loading") == 0 &&
                strcmp(etree->nodes[i].name, "Loading tracks") == 0) eload_cnt++;
        }
        if (eload_cnt != 1) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_access_single_loading"; goto cleanup;
        }

        /* No skeletons during ext_quiet_refresh or ext_saved_tail. */
        es->ext_quiet_refresh = true;
        if (!mzt_ui_build_frame(u, width, height, es, rnd, &uf) || u->skel_drawn_this_frame) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_quiet_refresh_no_skel"; goto cleanup;
        }
        es->ext_quiet_refresh = false;
        es->ext_saved_tail = 10U;
        if (!mzt_ui_build_frame(u, width, height, es, rnd, &uf) || u->skel_drawn_this_frame) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_saved_tail_no_skel"; goto cleanup;
        }
        es->ext_saved_tail = 0U;

        /* Trap 5: loading_visit draws skeletons on frame 0 and NEVER modifies ext_scroll_y. */
        u->ext_visit_restoring = true;
        es->ext_loading = true;
        u->ext_scroll_y = 321.5;
        if (!mzt_ui_build_frame(u, width, height, es, rnd, &uf) ||
            !u->skel_drawn_this_frame || fabs(u->ext_scroll_y - 321.5) > 0.01) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_loading_visit_preserves_scroll"; goto cleanup;
        }
        u->ext_visit_restoring = false;
        es->ext_loading = false;

        /* Unified failed and expired tails. */
        es->ext_detail_load_failed = true;
        u->ext_scroll_y = 100000.0;
        if (!mzt_ui_build_frame(u, width, height, es, rnd, &uf) ||
            !smoke_frame_has_text(&uf, 0U, "Could not load more tracks.") ||
            !smoke_frame_has_text(&uf, 0U, "Retry")) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_failed_tail"; goto cleanup;
        }
        es->ext_cursor_expired = true;
        u->ext_scroll_y = 100000.0;
        if (!mzt_ui_build_frame(u, width, height, es, rnd, &uf) ||
            !smoke_frame_has_text(&uf, 0U, "This list expired.") ||
            !smoke_frame_has_text(&uf, 0U, "Refresh")) {
            free(ridxs); free(eitems); free(es); fail_step = "ext_expired_tail"; goto cleanup;
        }
        free(ridxs);
        free(eitems);
        free(es);
    }

    ok = true;

cleanup:
    if (!ok) {
        fprintf(stderr, "smoke-layout: skeletons_inline_paging_radio_ui failed at %s\n", fail_step);
    }
    if (sv[0] >= 0) close(sv[0]);
    if (sv[1] >= 0) close(sv[1]);
    mzt_access_destroy(acc);
    mzt_ipc_destroy(c);
    mzt_ui_destroy(u);
    return ok;
}

bool mzt_ui_run_smoke_layout(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                             int width, int height, const char *layout_roundtrip_path) {
    if (ui == NULL || ipc == NULL || rnd == NULL) return false;
    if (!smoke_playlist_order(rnd)) return false;
    if (!smoke_playlist_albums(rnd)) return false;
    if (!smoke_playlist_extension_add(rnd)) return false;
    if (!smoke_keyboard_menus(rnd)) return false;
    if (!smoke_wheel_surfaces(rnd, ipc)) return false;
    if (!smoke_ipc_instance_ids()) {
        fprintf(stderr, "smoke-layout: IPC instance identity or command sequence failed\n");
        return false;
    }
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    umber_frame uf = {0};
    float vw = (float)width;
    float vh = (float)height;

    /* 1. Verify all 3 presets: classic, queue-focus, compact */
    mzt_preset presets[3] = {MZT_PRESET_CLASSIC, MZT_PRESET_QUEUE_FOCUS, MZT_PRESET_COMPACT};
    for (int p = 0; p < 3; ++p) {
        mzt_ui_apply_preset(ui, presets[p], true);
        if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
            !validate_frame_geometry(ui, &ui->last_gframe, vw, vh, mzt_preset_name(presets[p]))) {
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

    /* 2. Verify pane toggles, idle status bar omission, theme toggle & bottom player bar toggle */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_theme(ui, MZT_THEME_DARK);
    ui->layout.show_status_bar = true;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !smoke_text_optics(rnd, true) ||
        !validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "dark-idle-status")) {
        return false;
    }
    gishur_box chk = {0}, pb = {0}, body = {0};
    if (!mzt_ipc_has_active_job(st) && mzt_find_box(&ui->last_gframe, ID_STATUS_BAR, &chk)) {
        fprintf(stderr, "smoke-layout: idle state unexpectedly emitted ID_STATUS_BAR\n");
        return false;
    }

    ui->layout.show_menu_bar = false;
    ui->layout.show_album_grid = false;
    ui->layout.show_artist_sidebar = false;
    ui->layout.show_right_sidebar = false;
    ui->layout.show_status_bar = false;
    ui->layout.player_bar_bottom = true;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "toggles")) {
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
        !validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "tab-reorder")) {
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

    /* 4. Verify column toggles (accounting for responsive auto-drop at narrow table widths) */
    int cols_before = ui->active_col_count;
    ui->layout.col_album = false;
    ui->layout.col_rating = false;
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "col-toggles")) {
        return false;
    }
    bool found_album = false, found_rating = false;
    for (int ci = 0; ci < ui->active_col_count; ++ci) {
        if (ui->active_cols[ci].col_kind == COL_KIND_ALBUM) found_album = true;
        if (ui->active_cols[ci].col_kind == COL_KIND_RATING) found_rating = true;
    }
    if (found_album || found_rating || ui->active_col_count >= cols_before) {
        fprintf(stderr, "smoke-layout: hiding album+rating failed (before=%d after=%d album=%d rating=%d)\n",
                cols_before, ui->active_col_count, found_album ? 1 : 0, found_rating ? 1 : 0);
        return false;
    }
    if (mzt_find_box(&ui->last_gframe, (uint64_t)(ID_TH_BASE + ui->active_col_count), &chk)) {
        fprintf(stderr, "smoke-layout: unexpected extra table header box after hiding columns\n");
        return false;
    }

    /* 5. Verify 2-space .layout DSL parse -> format -> parse exact round-trip + invalid-indent refusal */
    char save_path[PATH_MAX];
    if (layout_roundtrip_path != NULL && layout_roundtrip_path[0] != '\0') {
        snprintf(save_path, sizeof(save_path), "%s", layout_roundtrip_path);
    } else {
        mzt_paths_smoke_layout_file(&ui->paths, save_path, sizeof(save_path));
    }
    char err[256] = "";
    char dsl_buf1[16384], dsl_buf2[16384];
    if (!mzt_layout_dsl_format(&ui->layout, dsl_buf1, sizeof(dsl_buf1))) {
        fprintf(stderr, "smoke-layout: .layout DSL format failed\n");
        return false;
    }
    mzt_layout_config dsl_parsed;
    mzt_layout_apply_preset(&dsl_parsed, MZT_PRESET_COMPACT);
    if (!mzt_layout_dsl_parse(&dsl_parsed, dsl_buf1, strlen(dsl_buf1), "smoke.layout", err, sizeof(err))) {
        fprintf(stderr, "smoke-layout: .layout DSL parse failed: %s\n", err);
        return false;
    }
    if (!mzt_layout_dsl_format(&dsl_parsed, dsl_buf2, sizeof(dsl_buf2)) ||
        strcmp(dsl_buf1, dsl_buf2) != 0 ||
        !mzt_layout_equals(&ui->layout, &dsl_parsed)) {
        fprintf(stderr, "smoke-layout: .layout DSL parse->format->parse round-trip mismatch\n");
        return false;
    }
    /* Invalid indent & non-declarative refusals must fail with explicit error */
    static const char *const bad_dsls[4] = {
        "layout version=1\n\tchrome\n",
        "layout version=1\n   chrome\n",
        "layout version=1\n    chrome\n",
        "layout version=1\n  chrome { visible=yes }\n",
    };
    for (int bi = 0; bi < 4; ++bi) {
        mzt_layout_config tmp_bad;
        mzt_layout_apply_preset(&tmp_bad, MZT_PRESET_CLASSIC);
        err[0] = '\0';
        if (mzt_layout_dsl_parse(&tmp_bad, bad_dsls[bi], strlen(bad_dsls[bi]),
                                 "bad.layout", err, sizeof(err)) || err[0] == '\0') {
            fprintf(stderr, "smoke-layout: bad .layout case %d was not refused cleanly\n", bi);
            return false;
        }
    }

    /* Legacy JSON fallback round-trip */
    char json_tmp[PATH_MAX + 32];
    int jn = snprintf(json_tmp, sizeof(json_tmp), "%s.legacy.json", save_path);
    if (jn <= 0 || (size_t)jn >= sizeof(json_tmp)) {
        fprintf(stderr, "smoke-layout: legacy JSON path overflow\n");
        return false;
    }
    if (!mzt_layout_save_json_file(&ui->layout, json_tmp, err, sizeof(err))) {
        fprintf(stderr, "smoke-layout: legacy JSON save failed: %s\n", err);
        return false;
    }
    mzt_layout_config reloaded;
    mzt_layout_apply_preset(&reloaded, MZT_PRESET_COMPACT);
    err[0] = '\0';
    if (!mzt_layout_dsl_load_file(&reloaded, json_tmp, err, sizeof(err)) ||
        !mzt_layout_equals(&ui->layout, &reloaded)) {
        fprintf(stderr, "smoke-layout: legacy JSON fallback load mismatch: %s\n", err);
        (void)remove(json_tmp);
        return false;
    }
    (void)remove(json_tmp);

    /* 6. Verify Mahaf-style .skin parser + token application + '=' refusal */
    static const char sample_skin[] =
        "# Sample skin\n"
        "[light]\n"
        "accent bg #2ec27e\n"
        "chrome bg #f5f4f3\n"
        "[motion]\n"
        "scroll friction 12.5\n"
        "scroll stop 0.28\n";
    mzt_skin sk;
    mzt_skin_init_defaults(&sk);
    if (!mzt_skin_parse(&sk, sample_skin, sizeof(sample_skin) - 1U, "sample.skin", err, sizeof(err)) ||
        sk.light.accent != MZT_RGBA(0x2e, 0xc2, 0x7e, 0xff) ||
        sk.light.window_base != MZT_RGBA(0xf5, 0xf4, 0xf3, 0xff) ||
        fabs(sk.motion.scroll_friction - 12.5) > 0.01 ||
        fabs(sk.motion.scroll_stop_sec - 0.28) > 0.01) {
        fprintf(stderr, "smoke-layout: .skin parse/application failed: %s\n", err);
        return false;
    }
    char skin_fmt[8192];
    size_t sk_len = mzt_skin_format(&sk, skin_fmt, sizeof(skin_fmt));
    mzt_skin sk_rt;
    mzt_skin_init_defaults(&sk_rt);
    if (sk_len == 0U || !mzt_skin_parse(&sk_rt, skin_fmt, sk_len, "rt.skin", err, sizeof(err)) ||
        sk_rt.light.accent != sk.light.accent ||
        fabs(sk_rt.motion.scroll_friction - sk.motion.scroll_friction) > 0.01) {
        fprintf(stderr, "smoke-layout: .skin format->parse round-trip failed: %s\n", err);
        return false;
    }
    mzt_skin bad_sk;
    mzt_skin_init_defaults(&bad_sk);
    static const char bad_skin_src[] = "[light]\naccent = #112233\n";
    if (mzt_skin_parse(&bad_sk, bad_skin_src, sizeof(bad_skin_src) - 1U, "bad.skin", err, sizeof(err))) {
        fprintf(stderr, "smoke-layout: .skin parser failed to refuse '=' syntax\n");
        return false;
    }

    /* 7. Verify Hash-Aware Config-vs-State Ownership */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    char ws_state_path[PATH_MAX], sess_state_path[PATH_MAX];
    mzt_paths_workspace_state_file(&ui->paths, ws_state_path, sizeof(ws_state_path));
    mzt_paths_session_state_file(&ui->paths, sess_state_path, sizeof(sess_state_path));
    (void)remove(save_path);
    (void)remove(ws_state_path);
    (void)remove(sess_state_path);
    mzt_ui_set_layout_path(ui, save_path);
    /* Initial save creates clean base .layout in config */
    if (!mzt_ui_save_layout_to_config(ui, err, sizeof(err))) {
        fprintf(stderr, "smoke-layout: initial save_layout_to_config failed: %s\n", err);
        return false;
    }
    char hash_before[65] = "";
    if (!mzt_sha256_file_hex(save_path, hash_before)) {
        fprintf(stderr, "smoke-layout: sha256_file_hex failed on saved .layout\n");
        return false;
    }
    /* Runtime adjustment persists ONLY to workspace.state, NEVER touches .layout on disk */
    ui->layout.artist_sidebar_width = 246.0f;
    ui->layout.lib_split_sizes[0] = 246.0f;
    ui->layout.tracks_row_height = 28;
    mzt_ui_persist_workspace_runtime(ui);
    mzt_window_state smoke_window = {.w = width, .h = height};
    mzt_ui_update_session(ui, &smoke_window, 0.0, true);

    char hash_after_drag[65] = "";
    if (!mzt_sha256_file_hex(save_path, hash_after_drag) || strcmp(hash_before, hash_after_drag) != 0) {
        fprintf(stderr, "smoke-layout: runtime drag unexpectedly modified base .layout on disk!\n");
        return false;
    }
    /* Reload with matching hash: runtime deltas MUST persist! */
    mzt_layout_config loaded_ws;
    mzt_workspace_load_result wres;
    if (!mzt_workspace_load(&ui->paths, save_path, MZT_PRESET_CLASSIC, &loaded_ws, &wres, err, sizeof(err)) ||
        !wres.applied_workspace_state ||
        fabsf(loaded_ws.artist_sidebar_width - 246.0f) > 0.5f ||
        loaded_ws.tracks_row_height != 28) {
        fprintf(stderr, "smoke-layout: matching-hash workspace.state reload failed (applied=%d w=%.1f rh=%d)\n",
                wres.applied_workspace_state ? 1 : 0, (double)loaded_ws.artist_sidebar_width,
                loaded_ws.tracks_row_height);
        return false;
    }
    /* Hand-edit .layout on disk: hash mismatch -> edited .layout MUST win immediately! */
    mzt_layout_config hand_edited = loaded_ws;
    hand_edited.artist_sidebar_width = 212.0f;
    hand_edited.lib_split_sizes[0] = 212.0f;
    hand_edited.tracks_row_height = 24;
    if (!mzt_layout_dsl_save_file(&hand_edited, save_path, err, sizeof(err))) {
        fprintf(stderr, "smoke-layout: hand-edit write failed: %s\n", err);
        return false;
    }
    if (!mzt_workspace_load(&ui->paths, save_path, MZT_PRESET_CLASSIC, &loaded_ws, &wres, err, sizeof(err)) ||
        !wres.base_hash_changed ||
        wres.applied_workspace_state ||
        fabsf(loaded_ws.artist_sidebar_width - 212.0f) > 0.5f ||
        loaded_ws.tracks_row_height != 24 ||
        strcmp(wres.notice, "Reloaded layout from config") != 0) {
        fprintf(stderr, "smoke-layout: hash-changed .layout did not override stale workspace.state (chg=%d w=%.1f notice='%s')\n",
                wres.base_hash_changed ? 1 : 0, (double)loaded_ws.artist_sidebar_width, wres.notice);
        return false;
    }
    /* Reset layout to base clears workspace.state without wiping session.state */
    ui->layout.tracks_row_height = 36;
    mzt_ui_persist_workspace_runtime(ui);
    if (!mzt_ui_reset_layout_to_base(ui, err, sizeof(err)) || ui->layout.tracks_row_height != 24) {
        fprintf(stderr, "smoke-layout: reset_layout_to_base failed (rh=%d)\n", ui->layout.tracks_row_height);
        return false;
    }
    mzt_session_state sess_check;
    if (!mzt_session_load(&ui->paths, &sess_check) || sess_check.window.w != width) {
        fprintf(stderr, "smoke-layout: reset_layout_to_base unexpectedly wiped session.state\n");
        return false;
    }

    /* 8. Verify NeighborColumnResizer trade math + ResponsiveColumnLayout drop order */
    mzt_col_table ctbl;
    mzt_col_table_init_tracks(&ctbl);
    mzt_col_solved solved_wide;
    mzt_columns_solve(&ctbl, MZT_ART_SEPARATE, 1100.0f, 6.0f, &solved_wide);
    if (solved_wide.count < 6) {
        fprintf(stderr, "smoke-layout: expected >=6 visible cols on wide viewport, got %d\n", solved_wide.count);
        return false;
    }
    /* Trade resize between col 2 (title) and col 3 (album): pair sum constant & locked right edge */
    int idx_a = solved_wide.col_indices[2];
    int idx_b = solved_wide.col_indices[3];
    float sum_before = solved_wide.widths[2] + solved_wide.widths[3];
    float last_before = solved_wide.widths[solved_wide.count - 1];
    if (!mzt_columns_trade_resize(&ctbl, &solved_wide, 2, 40.0f)) {
        fprintf(stderr, "smoke-layout: NeighborColumnResizer trade resize returned false\n");
        return false;
    }
    float sum_after = ctbl.cols[idx_a].baseline_width + ctbl.cols[idx_b].baseline_width;
    if (fabsf(sum_after - sum_before) > 0.5f) {
        fprintf(stderr, "smoke-layout: column trade did not preserve pair sum (%.1f vs %.1f)\n",
                (double)sum_before, (double)sum_after);
        return false;
    }
    /* Last visible column handle must be refused (locked right edge) */
    if (mzt_columns_trade_resize(&ctbl, &solved_wide, solved_wide.count - 1, 20.0f) ||
        fabsf(solved_wide.widths[solved_wide.count - 1] - last_before) > 0.5f) {
        fprintf(stderr, "smoke-layout: rightmost column edge was not locked\n");
        return false;
    }
    /* Narrow viewport must drop HideEarly before Normal and keep Keep (title) */
    mzt_col_table ctbl_narrow;
    mzt_col_table_init_tracks(&ctbl_narrow);
    mzt_col_solved solved_narrow;
    mzt_columns_solve(&ctbl_narrow, MZT_ART_SEPARATE, 340.0f, 6.0f, &solved_narrow);
    bool title_present = false;
    for (int i = 0; i < solved_narrow.count; ++i) {
        if (ctbl_narrow.cols[solved_narrow.col_indices[i]].kind == MZT_CK_TITLE) title_present = true;
    }
    if (!title_present || solved_narrow.count >= solved_wide.count) {
        fprintf(stderr, "smoke-layout: ResponsiveColumnLayout failed dropping on narrow viewport (vis=%d)\n",
                solved_narrow.count);
        return false;
    }

    /* 9. Verify Ctrl+Scroll clamping on Artists, AlbumGrid, Tracks, Files, Extensions + SmoothScroller */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
    gishur_box b_as = {0}, b_alb = {0}, b_lv = {0};
    if (!mzt_find_box(&ui->last_gframe, ID_ARTIST_SIDEBAR, &b_as) ||
        !mzt_find_box(&ui->last_gframe, ID_ALBUM_PANE, &b_alb) ||
        !mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &b_lv)) {
        fprintf(stderr, "smoke-layout: missing boxes for Ctrl+Scroll check\n");
        return false;
    }
    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, b_as.x + 10.0f, b_as.y + 10.0f, 1.0f, true, false, ipc);
    int art_max = ui->layout.artists_row_height;
    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, b_as.x + 10.0f, b_as.y + 10.0f, -1.0f, true, false, ipc);
    int art_min = ui->layout.artists_row_height;

    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, b_alb.x + 10.0f, b_alb.y + 10.0f, 1.0f, true, false, ipc);
    int alb_max = ui->layout.albums_art_size;
    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, b_alb.x + 10.0f, b_alb.y + 10.0f, -1.0f, true, false, ipc);
    int alb_min = ui->layout.albums_art_size;

    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, b_lv.x + 10.0f, b_lv.y + 10.0f, 1.0f, true, false, ipc);
    int trk_max = ui->layout.tracks_row_height;
    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, b_lv.x + 10.0f, b_lv.y + 10.0f, -1.0f, true, false, ipc);
    int trk_min = ui->layout.tracks_row_height;

    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, 300.0f, 300.0f, 1.0f, true, false, ipc);
    int fil_max = ui->layout.files_row_height;
    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, 300.0f, 300.0f, -1.0f, true, false, ipc);
    int fil_min = ui->layout.files_row_height;

    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, 300.0f, 220.0f, 1.0f, true, false, ipc);
    int ext_max = ui->layout.ext_grid_cover;
    for (int k = 0; k < 30; ++k) (void)mzt_ui_handle_wheel(ui, 300.0f, 220.0f, -1.0f, true, false, ipc);
    int ext_min = ui->layout.ext_grid_cover;

    if (art_min != 18 || art_max != 40 || alb_min != 96 || alb_max != 260 ||
        trk_min != 18 || trk_max != 48 || fil_min != 16 || fil_max != 40 ||
        ext_min != 72 || ext_max != 240) {
        fprintf(stderr,
                "smoke-layout: Ctrl+Scroll clamping mismatch: art=%d..%d alb=%d..%d trk=%d..%d fil=%d..%d ext=%d..%d\n",
                art_min, art_max, alb_min, alb_max, trk_min, trk_max, fil_min, fil_max, ext_min, ext_max);
        return false;
    }

    /* SmoothScroller curve check */
    mzt_smooth_scroller sm_test;
    mzt_smooth_init(&sm_test);
    double sc_pos = 0.0;
    (void)mzt_smooth_apply_wheel(&sm_test, &sc_pos, USH_SCROLL_CALM_WHEEL_STEP_PX, false, 1000.0, 1000.0);
    for (int f = 1; f <= 30; ++f) {
        (void)mzt_smooth_tick(&sm_test, &sc_pos, 1000.0, 1000.0 + (double)f * 16.0);
    }
    bool glide_active = ush_scroll_is_active(sm_test.core);
    mzt_smooth_deinit(&sm_test);
    if (glide_active || sc_pos != USH_SCROLL_CALM_WHEEL_STEP_PX) {
        fprintf(stderr, "smoke-layout: SmoothScroller glide check failed (active=%d pos=%.1f)\n",
                glide_active ? 1 : 0, sc_pos);
        return false;
    }

    /* 10. Verify Right-Click Context Menu on Table Header + toggling Inline vs Separate Art */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
    gishur_box th_box = {0};
    if (!mzt_find_box(&ui->last_gframe, ID_TABLE_HEADER, &th_box) ||
        !mzt_ui_open_context_menu_at(ui, th_box.x + 24.0f, th_box.y + 10.0f, st) ||
        !ui->ctx_menu.open) {
        fprintf(stderr, "smoke-layout: failed opening table header right-click context menu\n");
        return false;
    }
    int inline_idx = -1, sep_idx = -1;
    for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
        if (strcmp(ui->ctx_menu.items[ci].label, "Art inline in Title") == 0) inline_idx = ci;
        if (strcmp(ui->ctx_menu.items[ci].label, "Separate Art column") == 0) sep_idx = ci;
        if (strstr(ui->ctx_menu.items[ci].label, "\xE2\x80\x94") != NULL) {
            fprintf(stderr, "smoke-layout: forbidden em-dash in context menu label '%s'\n",
                    ui->ctx_menu.items[ci].label);
            return false;
        }
    }
    if (inline_idx < 0 || sep_idx < 0 || !mzt_ui_invoke_ctx_action(ui, inline_idx, ipc, NULL) ||
        ui->layout.tracks_art_mode != MZT_ART_BOTH) {
        fprintf(stderr, "smoke-layout: toggling Art inline in Title from Separate did not reach Both (mode=%d)\n",
                (int)ui->layout.tracks_art_mode);
        return false;
    }
    /* Re-open and disable Separate Art column -> Inline only */
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !mzt_ui_open_context_menu_at(ui, th_box.x + 24.0f, th_box.y + 10.0f, st) ||
        !mzt_ui_invoke_ctx_action(ui, sep_idx, ipc, NULL) ||
        ui->layout.tracks_art_mode != MZT_ART_INLINE) {
        fprintf(stderr, "smoke-layout: toggling Separate Art column from Both did not reach Inline (mode=%d)\n",
                (int)ui->layout.tracks_art_mode);
        return false;
    }
    /* Re-open and re-enable Separate -> Both, then toggle Inline off -> Separate */
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !mzt_ui_open_context_menu_at(ui, th_box.x + 24.0f, th_box.y + 10.0f, st) ||
        !mzt_ui_invoke_ctx_action(ui, sep_idx, ipc, NULL) ||
        ui->layout.tracks_art_mode != MZT_ART_BOTH ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !mzt_ui_open_context_menu_at(ui, th_box.x + 24.0f, th_box.y + 10.0f, st) ||
        !mzt_ui_invoke_ctx_action(ui, inline_idx, ipc, NULL) ||
        ui->layout.tracks_art_mode != MZT_ART_SEPARATE) {
        fprintf(stderr, "smoke-layout: completing 3-state artwork placement cycle failed (mode=%d)\n",
                (int)ui->layout.tracks_art_mode);
        return false;
    }

    /* 11. Verify zero em-dashes and valid unique enum actions across all 10 top menus */
    for (int mi = 0; mi < 10; ++mi) {
        if (strstr(MZT_MENU_ITEMS[mi], "\xE2\x80\x94") != NULL) {
            fprintf(stderr, "smoke-layout: forbidden em-dash in top menu '%s'\n", MZT_MENU_ITEMS[mi]);
            return false;
        }
        const mzt_menu_def *md = mzt_get_menu_def(mi);
        if (md == NULL) {
            fprintf(stderr, "smoke-layout: missing menu definition %d\n", mi);
            return false;
        }
        for (int ei = 0; ei < md->count; ++ei) {
            const mzt_menu_entry *ent = &md->entries[ei];
            if (ent->label != NULL && strstr(ent->label, "\xE2\x80\x94") != NULL) {
                fprintf(stderr, "smoke-layout: forbidden em-dash in menu item '%s'\n", ent->label);
                return false;
            }
            if (!ent->is_sep) {
                if (ent->action_id <= MZT_ACT_NONE || ent->action_id > MZT_ACT_HELP_ABOUT) {
                    fprintf(stderr, "smoke-layout: menu %d entry %d ('%s') has invalid action_id %d\n",
                            mi, ei, ent->label != NULL ? ent->label : "", (int)ent->action_id);
                    return false;
                }
                for (int ej = ei + 1; ej < md->count; ++ej) {
                    if (!md->entries[ej].is_sep && md->entries[ej].action_id == ent->action_id) {
                        fprintf(stderr, "smoke-layout: duplicate action_id %d in menu %d\n",
                                (int)ent->action_id, mi);
                        return false;
                    }
                }
            }
        }
    }

    /* 12. Verify enum-dispatched menu actions + compact menu picker button */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    ui->menu_compact_menu = false;
    ui->request_arm_pin = false;
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_ART_INLINE, ipc, NULL) ||
        ui->layout.tracks_art_mode != MZT_ART_BOTH ||
        !mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_ART_SEPARATE, ipc, NULL) ||
        ui->layout.tracks_art_mode != MZT_ART_INLINE ||
        !mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_ART_SEPARATE, ipc, NULL) ||
        ui->layout.tracks_art_mode != MZT_ART_BOTH ||
        !mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_ART_INLINE, ipc, NULL) ||
        ui->layout.tracks_art_mode != MZT_ART_SEPARATE) {
        fprintf(stderr, "smoke-layout: menu View artwork actions misaligned\n");
        return false;
    }
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_SET_THEME, ipc, NULL) ||
        ui->layout.theme != MZT_THEME_DARK ||
        !mzt_ui_execute_menu_action(ui, MZT_ACT_SET_THEME, ipc, NULL) ||
        ui->layout.theme != MZT_THEME_LIGHT) {
        fprintf(stderr, "smoke-layout: menu Settings theme toggle misaligned\n");
        return false;
    }
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_SET_COMPACT_MENU, ipc, NULL) ||
        !ui->menu_compact_menu || ui->request_arm_pin) {
        fprintf(stderr, "smoke-layout: menu Compact Menu toggle misaligned (compact=%d pin_arm=%d)\n",
                ui->menu_compact_menu ? 1 : 0, ui->request_arm_pin ? 1 : 0);
        return false;
    }
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
    gishur_box compact_btn = {0};
    if (!mzt_find_box(&ui->last_gframe, ID_MENU_ITEM_BASE, &compact_btn)) {
        fprintf(stderr, "smoke-layout: missing compact Menu button\n");
        return false;
    }
    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT,
                      compact_btn.x + compact_btn.width * 0.5f,
                      compact_btn.y + compact_btn.height * 0.5f, 1U);
    if (!ui->compact_menu_open) {
        fprintf(stderr, "smoke-layout: clicking compact Menu button did not open picker\n");
        return false;
    }
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !ui->popup_compact_picker_rect.visible) {
        fprintf(stderr, "smoke-layout: compact menu picker popup rect not emitted\n");
        return false;
    }
    (void)mzt_ui_execute_menu_action(ui, MZT_ACT_SET_COMPACT_MENU, ipc, NULL);
    if (ui->menu_compact_menu) {
        fprintf(stderr, "smoke-layout: disabling compact menu failed\n");
        return false;
    }
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_QUEUE_SHOW, ipc, NULL) || ui->view != MZT_VIEW_QUEUE ||
        !mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL) ||
        ui->active_modal != MZT_MODAL_SCROBBLING || ui->history_modal_subtab != 1 || ui->view != MZT_VIEW_QUEUE) {
        fprintf(stderr, "smoke-layout: menu view navigation actions misaligned\n");
        return false;
    }
    ui->active_modal = MZT_MODAL_NONE;
    if (!mzt_ui_execute_menu_action(ui, MZT_ACT_PL_SHOW, ipc, NULL) || ui->view != MZT_VIEW_PLAYLISTS ||
        !mzt_ui_execute_menu_action(ui, MZT_ACT_HELP_DIAG, ipc, NULL) || ui->view != MZT_VIEW_DIAGNOSTICS) {
        fprintf(stderr, "smoke-layout: menu view navigation actions misaligned\n");
        return false;
    }

    /* 13. Verify Right Sidebar Track Info splitter & Center V splitter change solved Gishur heights */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "splitter-before")) {
        return false;
    }
    gishur_box rs_info_before = {0}, alb_before = {0};
    if (!mzt_find_box(&ui->last_gframe, ID_RS_INFO_PANE, &rs_info_before) ||
        !mzt_find_box(&ui->last_gframe, ID_ALBUM_PANE, &alb_before) ||
        !ui->split_rects[MZT_SPLIT_RS_Q_INFO].visible ||
        !ui->split_rects[MZT_SPLIT_CENTER_V].visible) {
        fprintf(stderr, "smoke-layout: missing right info or center vertical splitter geometry\n");
        return false;
    }
    {
        float sx = ui->split_rects[MZT_SPLIT_RS_Q_INFO].x + ui->split_rects[MZT_SPLIT_RS_Q_INFO].w * 0.5f;
        float sy = ui->split_rects[MZT_SPLIT_RS_Q_INFO].y + ui->split_rects[MZT_SPLIT_RS_Q_INFO].h * 0.5f;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, sx, sy, 1U);
        send_mouse_move_ev(ui, ipc, sx, sy - 40.0f, SDL_BUTTON_LMASK);
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, sx, sy - 40.0f, 1U);
    }
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "splitter-rs-info")) {
        return false;
    }
    gishur_box rs_info_after = {0};
    if (!mzt_find_box(&ui->last_gframe, ID_RS_INFO_PANE, &rs_info_after) ||
        rs_info_after.height < rs_info_before.height + 25.0f) {
        fprintf(stderr, "smoke-layout: MZT_SPLIT_RS_Q_INFO drag did not resize ID_RS_INFO_PANE (%.1f -> %.1f)\n",
                (double)rs_info_before.height, (double)rs_info_after.height);
        return false;
    }
    {
        float sx = ui->split_rects[MZT_SPLIT_CENTER_V].x + ui->split_rects[MZT_SPLIT_CENTER_V].w * 0.5f;
        float sy = ui->split_rects[MZT_SPLIT_CENTER_V].y + ui->split_rects[MZT_SPLIT_CENTER_V].h * 0.5f;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, sx, sy, 1U);
        send_mouse_move_ev(ui, ipc, sx, sy + 45.0f, SDL_BUTTON_LMASK);
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, sx, sy + 45.0f, 1U);
    }
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "splitter-center-v")) {
        return false;
    }
    gishur_box alb_after = {0};
    if (!mzt_find_box(&ui->last_gframe, ID_ALBUM_PANE, &alb_after) ||
        alb_after.height < alb_before.height + 25.0f) {
        fprintf(stderr, "smoke-layout: MZT_SPLIT_CENTER_V drag did not resize ID_ALBUM_PANE (%.1f -> %.1f)\n",
                (double)alb_before.height, (double)alb_after.height);
        return false;
    }

    /* 14. Verify column resize drag tracks pointer 1:1 across frame rebuilds (no runaway) */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    ui->layout.show_right_sidebar = false;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
    gishur_box q_th = {0};
    int drag_ci = -1;
    for (int ci = 0; ci + 1 < ui->active_col_count; ++ci) {
        if (ui->active_cols[ci].col_kind == COL_KIND_TITLE) {
            drag_ci = ci;
            break;
        }
    }
    if (drag_ci < 0 || !mzt_find_box(&ui->last_gframe, ID_TABLE_HEADER, &q_th)) {
        fprintf(stderr, "smoke-layout: missing Title column for 1:1 resize drag test\n");
        return false;
    }
    {
        float w_before = ui->last_col_w[drag_ci];
        float hx = ui->last_col_x[drag_ci] + ui->last_col_w[drag_ci] + 3.0f;
        float hy = q_th.y + q_th.height * 0.5f;
        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, hx, hy, 1U);
        if (ui->drag_col_handle != drag_ci) {
            fprintf(stderr, "smoke-layout: column resize handle hit mismatch (got %d expected %d)\n",
                    ui->drag_col_handle, drag_ci);
            return false;
        }
        for (int step = 1; step <= 5; ++step) {
            send_mouse_move_ev(ui, ipc, hx + (float)step * 6.0f, hy, SDL_BUTTON_LMASK);
            if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
        }
        send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, hx + 30.0f, hy, 1U);
        if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
        float w_after = ui->last_col_w[drag_ci];
        float delta = w_after - w_before;
        if (fabsf(delta - 30.0f) > 6.0f) {
            fprintf(stderr, "smoke-layout: column resize drag runaway/drift (before=%.1f after=%.1f delta=%.1f)\n",
                    (double)w_before, (double)w_after, (double)delta);
            return false;
        }
    }

    /* 15. Verify view switch clears unused OverlayScrollBar hit rects (zero ghost hits) */
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
    ui->layout.show_right_sidebar = false;
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
    if (ui->facet_sb.last_vp.w > 0.0f || ui->facet_sb.last_max_scroll > 0.0 ||
        ui->album_sb.last_vp.w > 0.0f || ui->album_sb.last_max_scroll > 0.0 ||
        ui->rs_queue_sb.last_vp.w > 0.0f || ui->rs_queue_sb.last_max_scroll > 0.0) {
        fprintf(stderr, "smoke-layout: hidden OverlayScrollBar retained stale hit rect after view switch\n");
        return false;
    }

    /* 16. Verify tall viewport (>48 rows/facets, zero cutoff), Search/Queue isolation, and unrated stars */
    mzt_ipc_state *syn = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
    mzt_track *syn_q = (mzt_track *)calloc(100U, sizeof(mzt_track));
    mzt_lib_artist *syn_ar = (mzt_lib_artist *)calloc(100U, sizeof(mzt_lib_artist));
    mzt_lib_album *syn_al = (mzt_lib_album *)calloc(80U, sizeof(mzt_lib_album));
    mzt_track *syn_lt = (mzt_track *)calloc(100U, sizeof(mzt_track));
    if (syn == NULL || syn_q == NULL || syn_ar == NULL || syn_al == NULL || syn_lt == NULL) {
        free(syn); free(syn_q); free(syn_ar); free(syn_al); free(syn_lt);
        return false;
    }
    syn->conn = MZT_CONN_CONNECTED;
    syn->protocol_version = 2;
    syn->queue_items = syn_q;
    syn->queue_count = 100U;
    syn->queue_cap = 100U;
    syn->queue_total = 100;
    syn->queue_slice_offset = 0;
    syn->lib_artists = syn_ar;
    syn->lib_artists_loaded = true;
    syn->lib_artist_count = 100U;
    syn->lib_artist_cap = 100U;
    syn->lib_artist_total = 100;
    syn->lib_albums = syn_al;
    syn->lib_albums_loaded = true;
    syn->lib_album_count = 80U;
    syn->lib_album_cap = 80U;
    syn->lib_album_total = 80;
    syn->lib_tracks = syn_lt;
    syn->lib_tracks_loaded = true;
    syn->lib_track_count = 100U;
    syn->lib_track_cap = 100U;
    syn->lib_track_total = 100;
    for (int i = 0; i < 100; ++i) {
        mzt_track *qi = &syn_q[i];
        qi->index = i;
        snprintf(qi->path, sizeof(qi->path), "/music/smoke_unrated_%03d.flac", i);
        snprintf(qi->title, sizeof(qi->title), "Smoke Track %03d", i);
        snprintf(qi->artist, sizeof(qi->artist), "Smoke Artist %03d", i);
        snprintf(qi->album, sizeof(qi->album), "Smoke Album %03d", i % 80);
        qi->duration_sec = 215.0;
        qi->effective_rating = -1;

        mzt_lib_artist *ar = &syn_ar[i];
        ar->id = (int64_t)(i + 1);
        snprintf(ar->selection_key, sizeof(ar->selection_key), "artist:%03d", i);
        snprintf(ar->name, sizeof(ar->name), "Smoke Artist %03d", i);
        ar->album_count = 1;

        mzt_track *lt = &syn_lt[i];
        lt->index = i;
        snprintf(lt->path, sizeof(lt->path), "/music/smoke_unrated_%03d.flac", i);
        snprintf(lt->title, sizeof(lt->title), "Smoke Track %03d", i);
        snprintf(lt->artist, sizeof(lt->artist), "Smoke Artist %03d", i);
        snprintf(lt->album, sizeof(lt->album), "Smoke Album %03d", i % 80);
        lt->duration_sec = 215.0;
        lt->effective_rating = -1;
    }
    for (int i = 0; i < 80; ++i) {
        mzt_lib_album *al = &syn_al[i];
        al->id = (int64_t)(i + 1);
        snprintf(al->selection_key, sizeof(al->selection_key), "album:%03d", i);
        snprintf(al->title, sizeof(al->title), "Smoke Album %03d", i);
        snprintf(al->album_artist, sizeof(al->album_artist), "Smoke Artist %03d", i);
        al->track_count = 1;
        al->effective_rating = -1;
        al->average_rating = -1;
    }

    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    ui->layout.show_right_sidebar = false;
    ui->layout.tracks_row_height = 22;
    ui->layout.artists_row_height = 20;
    ui->queue_scroll_y = 0.0;
    ui->facet_scroll_y = 0.0;
    mzt_ui_set_search_query(ui, "zzznomatch");
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    bool tall_q_ok = mzt_ui_build_frame(ui, 1800, 1300, syn, rnd, &uf) &&
                     validate_frame_geometry(ui, &ui->last_gframe, 1800.0f, 1300.0f, "tall-queue") &&
                     ui->vis_row_count > 48;
    int empty_star_cmds = 0;
    for (uint32_t k = 0U; k < uf.count; ++k) {
        const umber_command *cmd = &uf.commands[k];
        if (cmd->kind == UMBER_IMAGE &&
            cmd->element >= (uint32_t)ID_ROW_BASE && cmd->element < (uint32_t)(ID_ROW_BASE + 16U)) {
            if (cmd->ref == MZT_IMG_STAR_EMPTY) {
                empty_star_cmds++;
            } else if (cmd->ref == MZT_IMG_STAR_STRIP_TABLE_BASE) {
                empty_star_cmds += 5;
            }
        }
    }
    mzt_ui_set_search_query(ui, "");
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    bool tall_lib_ok = mzt_ui_build_frame(ui, 1800, 1300, syn, rnd, &uf) &&
                       validate_frame_geometry(ui, &ui->last_gframe, 1800.0f, 1300.0f, "tall-library") &&
                       ui->vis_facet_count > 48;
    free(syn_lt);
    free(syn_al);
    free(syn_ar);
    free(syn_q);
    free(syn);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);

    if (!tall_q_ok) {
        fprintf(stderr, "smoke-layout: tall queue check failed (vis_rows=%d with non-empty search query)\n",
                ui->vis_row_count);
        return false;
    }
    if (empty_star_cmds != 5) {
        fprintf(stderr, "smoke-layout: unrated queue row 0 expected 5 empty star commands, got %d\n",
                empty_star_cmds);
        return false;
    }
    if (!tall_lib_ok) {
        fprintf(stderr, "smoke-layout: tall library check failed (vis_facets=%d)\n", ui->vis_facet_count);
        return false;
    }

    /* 17. Verify dynamic mzt_catalog handles >2500 facets, >512 albums, >1024 tracks cleanly */
    {
        enum { BIG_FACETS = 2600, BIG_ALBUMS = 600, BIG_TRACKS = 1200 };
        mzt_ipc_state *syn_big = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
        mzt_lib_artist *big_ar = (mzt_lib_artist *)calloc((size_t)BIG_FACETS, sizeof(mzt_lib_artist));
        mzt_lib_album *big_al = (mzt_lib_album *)calloc((size_t)BIG_ALBUMS, sizeof(mzt_lib_album));
        mzt_track *big_tr = (mzt_track *)calloc((size_t)BIG_TRACKS, sizeof(mzt_track));
        if (syn_big == NULL || big_ar == NULL || big_al == NULL || big_tr == NULL) {
            free(big_tr); free(big_al); free(big_ar); free(syn_big);
            return false;
        }
        syn_big->conn = MZT_CONN_CONNECTED;
        syn_big->protocol_version = 2;
        syn_big->lib_artists = big_ar;
        syn_big->lib_artists_loaded = true;
        syn_big->lib_artist_count = (size_t)BIG_FACETS;
        syn_big->lib_artist_cap = (size_t)BIG_FACETS;
        syn_big->lib_artist_total = BIG_FACETS;
        syn_big->lib_albums = big_al;
        syn_big->lib_albums_loaded = true;
        syn_big->lib_album_count = (size_t)BIG_ALBUMS;
        syn_big->lib_album_cap = (size_t)BIG_ALBUMS;
        syn_big->lib_album_total = BIG_ALBUMS;
        syn_big->lib_tracks = big_tr;
        syn_big->lib_tracks_loaded = true;
        syn_big->lib_track_count = (size_t)BIG_TRACKS;
        syn_big->lib_track_cap = (size_t)BIG_TRACKS;
        syn_big->lib_track_total = BIG_TRACKS;
        for (int i = 0; i < BIG_FACETS; ++i) {
            big_ar[i].id = (int64_t)(i + 1);
            snprintf(big_ar[i].selection_key, sizeof(big_ar[i].selection_key), "big_ar:%04d", i);
            snprintf(big_ar[i].name, sizeof(big_ar[i].name), "Big Artist %04d", i);
            big_ar[i].album_count = 1;
        }
        for (int i = 0; i < BIG_ALBUMS; ++i) {
            big_al[i].id = (int64_t)(i + 1);
            snprintf(big_al[i].selection_key, sizeof(big_al[i].selection_key), "big_al:%04d", i);
            snprintf(big_al[i].title, sizeof(big_al[i].title), "Big Album %04d", i);
            snprintf(big_al[i].album_artist, sizeof(big_al[i].album_artist), "Big Artist %04d", i);
            big_al[i].track_count = 2;
            big_al[i].effective_rating = -1;
            big_al[i].average_rating = -1;
        }
        for (int i = 0; i < BIG_TRACKS; ++i) {
            big_tr[i].index = i;
            snprintf(big_tr[i].path, sizeof(big_tr[i].path), "/music/big/t_%04d.flac", i);
            snprintf(big_tr[i].title, sizeof(big_tr[i].title), "Big Track %04d", i);
            snprintf(big_tr[i].artist, sizeof(big_tr[i].artist), "Big Artist %04d", i % BIG_FACETS);
            snprintf(big_tr[i].album, sizeof(big_tr[i].album), "Big Album %04d", i % BIG_ALBUMS);
            big_tr[i].duration_sec = 180.0;
            big_tr[i].effective_rating = -1;
        }

        mzt_catalog big_cat;
        memset(&big_cat, 0, sizeof(big_cat));
        cat_rebuild(&big_cat, syn_big, MZT_SIDEBAR_ARTISTS, "", "");
        bool big_ok = (big_cat.facet_count == BIG_FACETS &&
                       big_cat.album_count == BIG_ALBUMS &&
                       big_cat.track_count == BIG_TRACKS &&
                       big_cat.facets != NULL &&
                       strcmp(big_cat.facets[BIG_FACETS - 1].label, "Big Artist 2599") == 0 &&
                       big_cat.albums != NULL &&
                       strcmp(big_cat.albums[BIG_ALBUMS - 1].album, "Big Album 0599") == 0 &&
                       big_cat.tracks != NULL &&
                       strcmp(big_cat.tracks[BIG_TRACKS - 1].title, "Big Track 1199") == 0);
        int got_f = big_cat.facet_count;
        int got_a = big_cat.album_count;
        int got_t = big_cat.track_count;
        mzt_catalog_free(&big_cat);
        bool freed_ok = (big_cat.facets == NULL && big_cat.albums == NULL && big_cat.tracks == NULL);
        /* A saved offset beyond the first page must survive the first frame.
         * The loaded edge stays visible to drive the next page request. */
        mzt_ui *reader = mzt_ui_create(mzt_renderer_measure_core(rnd));
        bool restored = reader && mzt_ui_build_frame(reader, 1280, 800, syn_big, rnd, &uf);
        if (restored) {
            mzt_session_state saved = {.has_active_view = true, .active_view = MZT_VIEW_LIBRARY,
                .library_scroll_y = reader->last_list_max_scroll - 25.0,
                .album_scroll_y = reader->last_album_max_scroll - 25.0};
            mzt_ui_load_workspace_and_skin(reader, NULL, false, MZT_PRESET_CLASSIC, true, &saved);
            mzt_ui_apply_preset(reader, MZT_PRESET_CLASSIC, false);
            syn_big->lib_track_count = syn_big->lib_album_count = 512U;
            restored = mzt_ui_build_frame(reader, 1280, 800, syn_big, rnd, &uf) &&
                reader->vis_row_count && reader->vis_rows[reader->vis_row_count - 1].global_index == 511 &&
                reader->vis_album_count && reader->vis_album_indices[reader->vis_album_count - 1] == 511 &&
                reader->library_scroll_y == saved.library_scroll_y && reader->album_scroll_y == saved.album_scroll_y;
            syn_big->lib_track_count = BIG_TRACKS;
            syn_big->lib_album_count = BIG_ALBUMS;
            restored = restored && mzt_ui_build_frame(reader, 1280, 800, syn_big, rnd, &uf) &&
                reader->library_scroll_y == saved.library_scroll_y && reader->album_scroll_y == saved.album_scroll_y &&
                reader->vis_row_count && reader->vis_rows[0].global_index > 511 &&
                reader->vis_album_count && reader->vis_album_indices[0] > 511;
        }
        mzt_ui_destroy(reader);
        free(big_tr);
        free(big_al);
        free(big_ar);
        free(syn_big);
        if (!restored) {
            fprintf(stderr, "smoke-layout: paged Library scroll restoration failed\n");
            return false;
        }
        if (!big_ok || !freed_ok) {
            fprintf(stderr, "smoke-layout: dynamic mzt_catalog check failed (f=%d a=%d t=%d freed=%d)\n",
                    got_f, got_a, got_t, freed_ok ? 1 : 0);
            return false;
        }
    }

    /* 18. Verify duplicate album titles with distinct selection_key highlight ONLY the clicked card */
    {
        mzt_ipc_state *syn_dup = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
        mzt_lib_artist *dup_ar = (mzt_lib_artist *)calloc(1U, sizeof(mzt_lib_artist));
        mzt_lib_album *dup_al = (mzt_lib_album *)calloc(2U, sizeof(mzt_lib_album));
        mzt_track *dup_tr = (mzt_track *)calloc(2U, sizeof(mzt_track));
        if (syn_dup == NULL || dup_ar == NULL || dup_al == NULL || dup_tr == NULL) {
            free(dup_tr); free(dup_al); free(dup_ar); free(syn_dup);
            return false;
        }
        syn_dup->conn = MZT_CONN_CONNECTED;
        syn_dup->protocol_version = 2;
        syn_dup->lib_artists = dup_ar;
        syn_dup->lib_artists_loaded = true;
        syn_dup->lib_artist_count = 1U;
        syn_dup->lib_artist_cap = 1U;
        syn_dup->lib_artist_total = 1;
        syn_dup->lib_albums = dup_al;
        syn_dup->lib_albums_loaded = true;
        syn_dup->lib_album_count = 2U;
        syn_dup->lib_album_cap = 2U;
        syn_dup->lib_album_total = 2;
        syn_dup->lib_tracks = dup_tr;
        syn_dup->lib_tracks_loaded = true;
        syn_dup->lib_track_count = 2U;
        syn_dup->lib_track_cap = 2U;
        syn_dup->lib_track_total = 2;

        dup_ar[0].id = 1;
        snprintf(dup_ar[0].selection_key, sizeof(dup_ar[0].selection_key), "ar:sapao");
        snprintf(dup_ar[0].name, sizeof(dup_ar[0].name), "Sapao Artist");
        dup_ar[0].album_count = 2;

        dup_al[0].id = 101;
        snprintf(dup_al[0].selection_key, sizeof(dup_al[0].selection_key), "sapao::ed1");
        snprintf(dup_al[0].title, sizeof(dup_al[0].title), "Sapao Original");
        snprintf(dup_al[0].album_artist, sizeof(dup_al[0].album_artist), "Sapao Artist");
        snprintf(dup_al[0].date, sizeof(dup_al[0].date), "2001-01-01");
        dup_al[0].track_count = 1;
        dup_al[0].effective_rating = -1;
        dup_al[0].average_rating = -1;

        dup_al[1].id = 102;
        snprintf(dup_al[1].selection_key, sizeof(dup_al[1].selection_key), "sapao::ed2");
        snprintf(dup_al[1].title, sizeof(dup_al[1].title), "Sapao Original");
        snprintf(dup_al[1].album_artist, sizeof(dup_al[1].album_artist), "Sapao Artist");
        snprintf(dup_al[1].date, sizeof(dup_al[1].date), "2020-05-01");
        dup_al[1].track_count = 1;
        dup_al[1].effective_rating = -1;
        dup_al[1].average_rating = -1;

        for (int i = 0; i < 2; ++i) {
            dup_tr[i].index = i;
            snprintf(dup_tr[i].path, sizeof(dup_tr[i].path), "/music/sapao_%d.flac", i);
            snprintf(dup_tr[i].title, sizeof(dup_tr[i].title), "Sapao Track %d", i + 1);
            snprintf(dup_tr[i].artist, sizeof(dup_tr[i].artist), "Sapao Artist");
            snprintf(dup_tr[i].album, sizeof(dup_tr[i].album), "Sapao Original");
            dup_tr[i].duration_sec = 200.0;
            dup_tr[i].effective_rating = -1;
        }

        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        ui->library_music_explorer = false;
        ui->selected_facet[0] = '\0';
        ui->selected_album[0] = '\0';
        ui->selected_album_key[0] = '\0';
        ui->album_scroll_y = 0.0;
        ui->mouse_x = 0.0f;
        ui->mouse_y = 0.0f;

        bool dup_ok = mzt_ui_build_frame(ui, width, height, syn_dup, rnd, &uf);
        gishur_box t0_box = {0}, t1_box = {0};
        dup_ok = dup_ok &&
                 mzt_find_box(&ui->last_gframe, (uint64_t)ID_ALBUM_TILE_BASE, &t0_box) &&
                 mzt_find_box(&ui->last_gframe, (uint64_t)(ID_ALBUM_TILE_BASE + 1), &t1_box);
        if (dup_ok) {
            /* Click tile 1 upper area (above the 20px star strip) */
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT,
                              t1_box.x + t1_box.width * 0.5f, t1_box.y + t1_box.height * 0.4f, 1U);
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT,
                              t1_box.x + t1_box.width * 0.5f, t1_box.y + t1_box.height * 0.4f, 1U);
            dup_ok = (strcmp(ui->selected_album, "Sapao Original") == 0 &&
                      strcmp(ui->selected_album_key, "sapao::ed2") == 0 &&
                      mzt_ui_build_frame(ui, width, height, syn_dup, rnd, &uf));
        }
        bool t0_hi = false, t1_hi = false;
        if (dup_ok) {
            uint32_t sel_col = ui->theme->album_card_selected;
            for (uint32_t k = 0U; k < uf.count; ++k) {
                const umber_command *cmd = &uf.commands[k];
                if (cmd->kind == UMBER_FILL && cmd->colour == sel_col) {
                    if (cmd->element == (uint32_t)ID_ALBUM_TILE_BASE) t0_hi = true;
                    if (cmd->element == (uint32_t)(ID_ALBUM_TILE_BASE + 1)) t1_hi = true;
                }
            }
            dup_ok = (!t0_hi && t1_hi);
        }
        if (dup_ok) {
            /* Clicking tile 0 switches selection to sapao::ed1 instead of deselecting */
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT,
                              t0_box.x + t0_box.width * 0.5f, t0_box.y + t0_box.height * 0.4f, 1U);
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT,
                              t0_box.x + t0_box.width * 0.5f, t0_box.y + t0_box.height * 0.4f, 1U);
            dup_ok = (strcmp(ui->selected_album_key, "sapao::ed1") == 0 &&
                      mzt_ui_build_frame(ui, width, height, syn_dup, rnd, &uf));
            bool t0_hi2 = false, t1_hi2 = false;
            uint32_t sel_col = ui->theme->album_card_selected;
            for (uint32_t k = 0U; k < uf.count; ++k) {
                const umber_command *cmd = &uf.commands[k];
                if (cmd->kind == UMBER_FILL && cmd->colour == sel_col) {
                    if (cmd->element == (uint32_t)ID_ALBUM_TILE_BASE) t0_hi2 = true;
                    if (cmd->element == (uint32_t)(ID_ALBUM_TILE_BASE + 1)) t1_hi2 = true;
                }
            }
            dup_ok = dup_ok && (t0_hi2 && !t1_hi2);
        }

        ui->selected_album[0] = '\0';
        ui->selected_album_key[0] = '\0';
        free(dup_tr);
        free(dup_al);
        free(dup_ar);
        free(syn_dup);
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        if (!dup_ok) {
            fprintf(stderr, "smoke-layout: duplicate album selection_key highlight check failed (t0=%d t1=%d)\n",
                    t0_hi ? 1 : 0, t1_hi ? 1 : 0);
            return false;
        }
    }

    /* 19. Verify art_cache damage state machine + single re-check + artwork_updated invalidation + dynamic growth */
    {
        mzt_ipc *art_ipc = mzt_ipc_create();
        if (art_ipc == NULL) return false;
        const mzt_ipc_state *ast = mzt_ipc_get_state(art_ipc);

        /* READY with readable file on disk (save_path exists from step 7) -> no recheck */
        bool ok_r = mzt_ipc_artwork_apply_result(art_ipc, "k_ready_ok", "ck_ready_ok",
                                                 "ready", true, save_path, 256, 256, 1000.0);
        const mzt_art_entry *e_r = mzt_ipc_artwork_entry(ast, "k_ready_ok");
        ok_r = ok_r && e_r != NULL && e_r->status == MZT_ART_READY &&
               !mzt_ipc_artwork_needs_recheck(e_r, 10000.0, true);

        /* READY with missing file on disk -> triggers ONE damage recheck only */
        bool ok_rb = mzt_ipc_artwork_apply_result(art_ipc, "k_ready_broken", "ck_ready_broken",
                                                  "ready", true, "/nonexistent/mzt_missing_art.png",
                                                  256, 256, 1000.0);
        const mzt_art_entry *e_rb = mzt_ipc_artwork_entry(ast, "k_ready_broken");
        ok_rb = ok_rb && e_rb != NULL && e_rb->status == MZT_ART_READY &&
                mzt_ipc_artwork_needs_recheck(e_rb, 1500.0, false);
        mzt_ipc_artwork_mark_damage_checked(art_ipc, "k_ready_broken", 1500.0);
        e_rb = mzt_ipc_artwork_entry(ast, "k_ready_broken");
        ok_rb = ok_rb && e_rb != NULL && !mzt_ipc_artwork_needs_recheck(e_rb, 20000.0, true);

        /* DEFINITIVE_MISS -> never rechecks (0% idle cost) */
        bool ok_def = mzt_ipc_artwork_apply_result(art_ipc, "k_def", "ck_def",
                                                   "definitive_missing", false, "", 0, 0, 1000.0);
        const mzt_art_entry *e_def = mzt_ipc_artwork_entry(ast, "k_def");
        ok_def = ok_def && e_def != NULL && e_def->status == MZT_ART_DEFINITIVE_MISS &&
                 !mzt_ipc_artwork_needs_recheck(e_def, 60000.0, true);

        /* TRANSIENT_MISS -> exponential backoff (5s -> 15s -> 30s), never frozen by damage_checked, resets on ext_ready */
        bool ok_tr = mzt_ipc_artwork_apply_result(art_ipc, "k_trans", "ck_trans",
                                                  "transient_missing", false, "", 0, 0, 1000.0);
        const mzt_art_entry *e_tr = mzt_ipc_artwork_entry(ast, "k_trans");
        ok_tr = ok_tr && e_tr != NULL && e_tr->status == MZT_ART_TRANSIENT_MISS &&
                e_tr->transient_retries == 1U && !e_tr->damage_checked &&
                !mzt_ipc_artwork_needs_recheck(e_tr, 2500.0, false) &&
                mzt_ipc_artwork_needs_recheck(e_tr, 2500.0, true) &&
                mzt_ipc_artwork_needs_recheck(e_tr, 6100.0, false);
        mzt_ipc_artwork_mark_damage_checked(art_ipc, "k_trans", 6100.0);
        ok_tr = ok_tr && mzt_ipc_artwork_apply_result(art_ipc, "k_trans", "ck_trans",
                                                      "transient_missing", false, "", 0, 0, 6200.0);
        e_tr = mzt_ipc_artwork_entry(ast, "k_trans");
        ok_tr = ok_tr && e_tr != NULL && !e_tr->damage_checked && e_tr->transient_retries == 2U &&
                !mzt_ipc_artwork_needs_recheck(e_tr, 16000.0, false) &&
                mzt_ipc_artwork_needs_recheck(e_tr, 21200.0, false) &&
                mzt_ipc_artwork_needs_recheck(e_tr, 7000.0, true);

        /* Revalidation keeps a resolved path through both invalidations and transient failures. */
        uint64_t rev0 = ast->artwork_invalidation_rev;
        bool inv_matched = mzt_ipc_artwork_handle_update(art_ipc, "ck_ready_ok", "", true);
        e_r = mzt_ipc_artwork_entry(ast, "k_ready_ok");
        const char *visible = mzt_ipc_artwork_lookup(ast, "k_ready_ok", NULL, NULL);
        bool ok_inv = inv_matched && ast->artwork_invalidation_rev == rev0 &&
                      e_r != NULL && e_r->needs_recheck && visible != NULL &&
                      strcmp(visible, save_path) == 0 &&
                      mzt_ipc_artwork_needs_recheck(e_r, 20000.0, false);
        ok_inv = ok_inv && mzt_ipc_artwork_handle_update(art_ipc, "", "", true) &&
                 ast->artwork_invalidation_rev == rev0 + 1ULL && strcmp(e_r->path, save_path) == 0;
        bool ok_upd = mzt_ipc_artwork_apply_result(art_ipc, "k_ready_ok", "ck_ready_ok",
                                                   "ready", true, save_path, 256, 256, 20000.0) &&
                      !e_r->needs_recheck && strcmp(e_r->path, save_path) == 0 &&
                      mzt_ipc_artwork_apply_result(art_ipc, "k_ready_ok", "", "transient_missing",
                                                   false, "", 0, 0, 21000.0) &&
                      strcmp(e_r->path, save_path) == 0;
        ok_upd = ok_upd && mzt_ipc_artwork_apply_result(art_ipc, "k_ready_ok", "", "definitive_missing",
                                                        false, "", 0, 0, 22000.0) &&
                 mzt_ipc_artwork_lookup(ast, "k_ready_ok", NULL, NULL) == NULL &&
                 e_r->path[0] == '\0';

        /* Dynamic open-addressed hash table grows beyond legacy 128 cap with zero eviction */
        bool ok_grow = true;
        for (int i = 0; i < 300; ++i) {
            char kbuf[64], pbuf[128];
            snprintf(kbuf, sizeof(kbuf), "dyn_art_key_%03d", i);
            snprintf(pbuf, sizeof(pbuf), "/cache/art_%03d.png", i);
            if (!mzt_ipc_artwork_apply_result(art_ipc, kbuf, kbuf, "ready", true, pbuf, 128, 128, 2000.0)) {
                ok_grow = false;
                break;
            }
        }
        const mzt_art_entry *e0 = mzt_ipc_artwork_entry(ast, "dyn_art_key_000");
        const mzt_art_entry *e299 = mzt_ipc_artwork_entry(ast, "dyn_art_key_299");
        ok_grow = ok_grow && ast->art_cache_count >= 300U &&
                  e0 != NULL && strcmp(e0->path, "/cache/art_000.png") == 0 &&
                  e299 != NULL && strcmp(e299->path, "/cache/art_299.png") == 0;

        mzt_ipc_destroy(art_ipc);
        bool ok_current = smoke_ipc_current_artwork(save_path);
        bool ok_core_ev = smoke_artwork_core_evidence(rnd, save_path);
        if (!ok_r || !ok_rb || !ok_def || !ok_tr || !ok_inv || !ok_upd || !ok_grow || !ok_current || !ok_core_ev) {
            fprintf(stderr,
                    "smoke-layout: art_cache state machine check failed (r=%d rb=%d def=%d tr=%d inv=%d upd=%d grow=%d current=%d core_ev=%d)\n",
                    ok_r ? 1 : 0, ok_rb ? 1 : 0, ok_def ? 1 : 0, ok_tr ? 1 : 0,
                    ok_inv ? 1 : 0, ok_upd ? 1 : 0, ok_grow ? 1 : 0, ok_current ? 1 : 0, ok_core_ev ? 1 : 0);
            return false;
        }
    }

    /* 20. Verify Queue viewport bounds, right-click Autoplay and the scrolling continuation action. */
    {
        mzt_ipc_state *syn_q2 = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
        mzt_track *q2_items = (mzt_track *)calloc(60U, sizeof(mzt_track));
        if (syn_q2 == NULL || q2_items == NULL) {
            free(q2_items);
            free(syn_q2);
            return false;
        }
        syn_q2->conn = MZT_CONN_CONNECTED;
        syn_q2->protocol_version = 2;
        syn_q2->queue_items = q2_items;
        syn_q2->queue_count = 60U;
        syn_q2->queue_cap = 60U;
        syn_q2->queue_total = 60;
        syn_q2->initial_queue_done = true;
        syn_q2->queue_slice_offset = 0;
        syn_q2->dynamic_queue_has_more = false;
        syn_q2->dynamic_queue_loading = false;
        for (int qi = 0; qi < 60; ++qi) {
            q2_items[qi].index = qi;
            snprintf(q2_items[qi].occurrence_id, sizeof(q2_items[qi].occurrence_id), "q2_occ_%03d", qi);
            snprintf(q2_items[qi].path, sizeof(q2_items[qi].path), "/music/q2_%03d.flac", qi);
            snprintf(q2_items[qi].title, sizeof(q2_items[qi].title), "Queue Track %03d", qi);
            snprintf(q2_items[qi].artist, sizeof(q2_items[qi].artist), "Queue Artist");
            snprintf(q2_items[qi].album, sizeof(q2_items[qi].album), "Queue Album");
            q2_items[qi].duration_sec = 210.0;
            q2_items[qi].effective_rating = -1;
        }

        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        ui->layout.show_right_sidebar = false;
        ui->layout.tracks_row_height = 24;
        mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
        ui->queue_scroll_y = 0.0;

        bool q_ok = mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf) &&
                    validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "queue-local-no-footer");
        gishur_box qvp = {0}, qf = {0}, qbtn = {0}, qrow = {0};
        q_ok = q_ok &&
               !mzt_find_box(&ui->last_gframe, ID_BTN_LOAD_MORE, &qbtn) &&
               !mzt_find_box(&ui->last_gframe, ID_CHK_AUTOPLAY, &qbtn) &&
               !mzt_find_box(&ui->last_gframe, ID_RS_AUTOPLAY, &qbtn) &&
               !mzt_find_box(&ui->last_gframe, ID_QUEUE_FOOTER, &qf) &&
               mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &qvp) &&
               ui->vis_row_count > 0;
        /* Transient Player Bar Autoplay button appears when autoplay is enabled and disappears when toggled off */
        bool saved_ap = ui->autoplay_enabled;
        ui->autoplay_enabled = true;
        gishur_box apb = {0};
        q_ok = q_ok &&
               mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf) &&
               mzt_find_box(&ui->last_gframe, ID_BTN_AUTOPLAY, &apb) &&
               apb.width >= 30.0f && apb.height >= 30.0f &&
               apb.x + apb.width <= vw + 0.5f;
        ui->autoplay_enabled = false;
        q_ok = q_ok &&
               mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf) &&
               !mzt_find_box(&ui->last_gframe, ID_BTN_AUTOPLAY, &apb);
        ui->autoplay_enabled = saved_ap;
        q_ok = q_ok && mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf);
        for (int s = 0; q_ok && s < ui->vis_row_count; ++s) {
            gishur_rect vr = {0};
            if (find_visible_rect(ui, &ui->last_gframe, ID_ROW_BASE + (uint64_t)s * UINT64_C(16), &vr)) {
                if (vr.y < qvp.y - 0.5f || vr.y + vr.height > qvp.y + qvp.height + 0.5f ||
                    vr.y + vr.height > vh + 0.5f) {
                    q_ok = false;
                }
            }
        }
        for (uint32_t k = 0U; q_ok && k < uf.count; ++k) {
            const umber_command *cmd = &uf.commands[k];
            if (cmd->element >= (uint32_t)ID_ROW_BASE &&
                cmd->element < (uint32_t)(ID_ROW_BASE + 512U * 16U)) {
                if (cmd->clip == 0U || cmd->clip > uf.clip_count) {
                    q_ok = false;
                    break;
                }
                const int32_t *cl = &uf.clips[(size_t)(cmd->clip - 1U) * 4U];
                if ((float)cl[1] < qvp.y - 1.0f || (float)(cl[1] + cl[3]) > qvp.y + qvp.height + 1.0f) {
                    q_ok = false;
                    break;
                }
            }
        }
        /* Right-click on Queue row exposes Autoplay toggle in context menu */
        bool has_autoplay_ctx = false;
        if (q_ok && mzt_find_box(&ui->last_gframe, ID_ROW_BASE, &qrow) &&
            mzt_ui_open_context_menu_at(ui, qrow.x + 24.0f, qrow.y + qrow.height * 0.5f, syn_q2) &&
            ui->ctx_menu.open) {
            for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
                if (strstr(ui->ctx_menu.items[ci].label, "Autoplay") != NULL) {
                    has_autoplay_ctx = true;
                    break;
                }
            }
            mzt_ctx_menu_close(ui);
        }
        q_ok = q_ok && has_autoplay_ctx;

        /* The continuation extends the content without reducing viewport height or adding a row. */
        float old_height = qvp.height;
        syn_q2->dynamic_queue_has_more = false;
        syn_q2->queue_can_generate = true;
        q_ok = q_ok && mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf) &&
               ui->last_table_total_rows == 60 &&
               (ui->last_list_max_scroll < QUEUE_FOOTER_H || ui->last_queue_load_more_box.width == 0.0f);
        ui->queue_scroll_y = ui->last_list_max_scroll;
        q_ok = q_ok &&
               mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf) &&
               validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "queue-remote-footer") &&
               mzt_find_box(&ui->last_gframe, ID_QUEUE_FOOTER, &qf) &&
               mzt_find_box(&ui->last_gframe, ID_BTN_LOAD_MORE, &qbtn) &&
               mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &qvp) &&
               fabsf(qvp.height - old_height) < 0.5f &&
               qbtn.y + qbtn.height <= qvp.y + qvp.height + 0.5f &&
               fabsf(qbtn.x + qbtn.width * 0.5f - (qvp.x + qvp.width * 0.5f)) < 0.5f &&
               ui->vis_row_count > 0 && ui->vis_rows[ui->vis_row_count - 1].global_index == 59 &&
               mzt_find_box(&ui->last_gframe, ID_ROW_BASE + (uint64_t)(ui->vis_row_count - 1) * 16U, &qrow) &&
               fabsf(qrow.y + qrow.height - qf.y) < 0.5f &&
               smoke_frame_has_text(&uf, ID_BTN_LOAD_MORE, "Add recommended tracks");
        for (int s = 0; q_ok && s < ui->vis_row_count; ++s) {
            gishur_rect vr = {0};
            if (find_visible_rect(ui, &ui->last_gframe, ID_ROW_BASE + (uint64_t)s * UINT64_C(16), &vr)) {
                if (vr.y + vr.height > qf.y + 0.5f) q_ok = false;
            }
        }
        for (uint32_t k = 0U; q_ok && k < uf.count; ++k) {
            const umber_command *cmd = &uf.commands[k];
            if (cmd->element == ID_BTN_LOAD_MORE && (!cmd->clip || cmd->clip > uf.clip_count)) q_ok = false;
        }
        /* Healthy finite Queue reserves inline skeleton rows and hides the clickable footer button. */
        syn_q2->dynamic_queue_has_more = true;
        syn_q2->queue_can_generate = false;
        cat_copy(syn_q2->queue_continuation_kind, sizeof(syn_q2->queue_continuation_kind), "finite");
        q_ok = q_ok && mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf) &&
               !mzt_find_box(&ui->last_gframe, ID_BTN_LOAD_MORE, &qbtn) &&
               ui->last_queue_load_more_box.width == 0.0f;
        syn_q2->dynamic_queue_loading = true;
        q_ok = q_ok && mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf);
        ui->queue_scroll_y = ui->last_list_max_scroll;
        q_ok = q_ok && mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf) &&
               ui->last_queue_load_more_box.width == 0.0f &&
               ui->skel_drawn_this_frame &&
               ui->vis_row_count > 0 && ui->vis_rows[ui->vis_row_count - 1].is_skeleton;
        syn_q2->dynamic_queue_loading = false;
        syn_q2->dynamic_queue_has_more = false;
        /* Queue inline Autoplay separator with softer middle dot opacity */
        for (int qi = 5; qi < 60; ++qi) q2_items[qi].is_generated = true;
        cat_copy(syn_q2->queue_autoplay_source, sizeof(syn_q2->queue_autoplay_source), "Example Service");
        ui->queue_scroll_y = 0.0;
        q_ok = q_ok && mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf) &&
               ui->last_table_total_rows == 60 &&
               ui->vis_row_count > 6 && ui->vis_rows[5].is_separator && ui->vis_rows[6].global_index == 5 &&
               smoke_frame_has_text(&uf, 0U, "Autoplay") &&
               smoke_frame_has_text(&uf, 0U, "Example Service");
        if (q_ok) {
            uint32_t lbl_a = 0U, dot_a = 255U;
            for (uint32_t k = 0U; k < uf.count; ++k) {
                const umber_command *cmd = &uf.commands[k];
                if (cmd->kind != UMBER_TEXT || !cmd->text) continue;
                if (cmd->length == 8U && memcmp(cmd->text, "Autoplay", 8U) == 0) lbl_a = (cmd->colour >> 24) & 0xFFU;
                if (cmd->length == 4U && memcmp(cmd->text, " \xC2\xB7 ", 4U) == 0) dot_a = (cmd->colour >> 24) & 0xFFU;
            }
            if (lbl_a == 0U || dot_a >= lbl_a) q_ok = false;
        }
        /* Right-click on the Queue Autoplay separator exposes "Hide separator" and hides only the divider. */
        if (q_ok) {
            gishur_box sep_b = {0};
            if (!mzt_ui_find_node_box(ui, ID_ROW_BASE + 5ULL * 16ULL, &sep_b) ||
                !mzt_ui_open_context_menu_at(ui, sep_b.x + 12.0f, sep_b.y + sep_b.height * 0.5f, syn_q2) ||
                !ui->ctx_menu.open || ui->ctx_menu.count != 1 ||
                strcmp(ui->ctx_menu.items[0].label, "Hide separator") != 0) {
                q_ok = false;
            } else {
                ui->queue_sep_hidden = true;
                ui->queue_sep_hidden_connection = syn_q2->connection_generation;
                ui->queue_sep_hidden_incarnation = syn_q2->incarnation;
                cat_copy(ui->queue_sep_hidden_session, sizeof(ui->queue_sep_hidden_session), syn_q2->queue_session_id);
                cat_copy(ui->queue_sep_hidden_run, sizeof(ui->queue_sep_hidden_run), syn_q2->queue_autoplay_run);
                ui->queue_sep_hidden_gen_count = syn_q2->queue_total - ui->queue_sep_index;
                mzt_ctx_menu_close(ui);
                q_ok = mzt_queue_sep_row(ui, syn_q2) == -1 &&
                       mzt_ui_build_frame(ui, width, height, syn_q2, rnd, &uf) &&
                       ui->vis_row_count > 5 && !ui->vis_rows[5].is_separator &&
                       ui->vis_rows[5].global_index == 5 && q2_items[5].is_generated;
                ui->queue_sep_hidden = false;
                ui->queue_sep_hidden_run[0] = '\0';
            }
        }
        ui->queue_scroll_y = 0.0;

        free(q2_items);
        free(syn_q2);
        if (!q_ok) {
            fprintf(stderr, "smoke-layout: queue_footer_bounds_ok failed (autoplay_ctx=%d)\n",
                    has_autoplay_ctx ? 1 : 0);
            return false;
        }
    }

    /* 21. Verify Two-Tier Status UI: idle 0px status bar, bottom-left toast bubble, active-job docked status bar */
    {
        mzt_ipc_state *syn_st = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
        if (syn_st == NULL) return false;
        syn_st->conn = MZT_CONN_CONNECTED;
        syn_st->protocol_version = 2;

        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        ui->status_notice[0] = '\0';
        ui->status_notice_until_ms = 0.0;

        gishur_box sb_b = {0}, bd_b = {0};
        bool st_ok = mzt_ui_build_frame(ui, width, height, syn_st, rnd, &uf) &&
                     validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "two-tier-idle") &&
                     !mzt_find_box(&ui->last_gframe, ID_STATUS_BAR, &sb_b) &&
                     !ui->popup_toast_rect.visible;

        mzt_ui_set_notice(ui, "Added to queue");
        st_ok = st_ok &&
                mzt_ui_build_frame(ui, width, height, syn_st, rnd, &uf) &&
                !mzt_find_box(&ui->last_gframe, ID_STATUS_BAR, &sb_b) &&
                ui->popup_toast_rect.visible &&
                ui->popup_toast_rect.x < 40.0f &&
                ui->popup_toast_rect.y + ui->popup_toast_rect.h <= vh + 0.5f;
        bool found_toast_cmd = false;
        for (uint32_t k = 0U; st_ok && k < uf.count; ++k) {
            if (uf.commands[k].element == (uint32_t)ID_TOAST_BUBBLE) {
                found_toast_cmd = true;
                break;
            }
        }
        st_ok = st_ok && found_toast_cmd;

        syn_st->scan_running = true;
        snprintf(syn_st->scan_text, sizeof(syn_st->scan_text), "Scanning library 42/100");
        syn_st->scan_progress = 0.42;
        st_ok = st_ok &&
                mzt_ui_build_frame(ui, width, height, syn_st, rnd, &uf) &&
                validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "two-tier-active-job") &&
                mzt_find_box(&ui->last_gframe, ID_STATUS_BAR, &sb_b) &&
                sb_b.height >= 20.0f && sb_b.height <= 28.0f &&
                mzt_find_box(&ui->last_gframe, ID_BODY, &bd_b) &&
                (bd_b.y + bd_b.height <= sb_b.y + 0.5f);

        ui->status_notice[0] = '\0';
        ui->status_notice_until_ms = 0.0;
        free(syn_st);
        if (!st_ok) {
            fprintf(stderr, "smoke-layout: two_tier_status_ok failed (toast_cmd=%d)\n",
                    found_toast_cmd ? 1 : 0);
            return false;
        }
    }

    /* 22. Verify uncapped scrollable Playlists sidebar, 3 folded Saved Queue groups, and uncapped Add-to-Playlist */
    {
        enum { PL_COUNT = 25, SNAP_COUNT = 3 };
        mzt_ipc_state *syn_pl = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
        mzt_playlist_info *pls = (mzt_playlist_info *)calloc((size_t)PL_COUNT, sizeof(mzt_playlist_info));
        mzt_snapshot_info *snaps = (mzt_snapshot_info *)calloc((size_t)SNAP_COUNT, sizeof(mzt_snapshot_info));
        if (syn_pl == NULL || pls == NULL || snaps == NULL) {
            free(snaps); free(pls); free(syn_pl);
            return false;
        }
        syn_pl->conn = MZT_CONN_CONNECTED;
        syn_pl->protocol_version = 2;
        syn_pl->playlists = pls;
        syn_pl->playlist_count = (size_t)PL_COUNT;
        syn_pl->playlist_cap = (size_t)PL_COUNT;
        syn_pl->playlists_loaded = true;
        for (int pi = 0; pi < PL_COUNT; ++pi) {
            pls[pi].id = (int64_t)(pi + 1);
            snprintf(pls[pi].core_id, sizeof(pls[pi].core_id), "pl_core_%02d", pi + 1);
            snprintf(pls[pi].name, sizeof(pls[pi].name), "Playlist %02d", pi + 1);
            pls[pi].track_count = (pi + 1) * 3;
        }
        syn_pl->snapshots = snaps;
        syn_pl->snapshot_count = (size_t)SNAP_COUNT;
        syn_pl->snapshot_cap = (size_t)SNAP_COUNT;
        syn_pl->snapshots_loaded = true;
        snprintf(snaps[0].key, sizeof(snaps[0].key), "snap_saved_1");
        snprintf(snaps[0].kind, sizeof(snaps[0].kind), "saved");
        snprintf(snaps[0].name, sizeof(snaps[0].name), "Evening Saved Queue");
        snaps[0].track_count = 14;
        snprintf(snaps[1].key, sizeof(snaps[1].key), "snap_auto_1");
        snprintf(snaps[1].kind, sizeof(snaps[1].kind), "backlog");
        snprintf(snaps[1].name, sizeof(snaps[1].name), "Auto Backlog 1");
        snaps[1].track_count = 22;
        snprintf(snaps[2].key, sizeof(snaps[2].key), "snap_radio_1");
        snprintf(snaps[2].kind, sizeof(snaps[2].kind), "radio");
        snprintf(snaps[2].name, sizeof(snaps[2].name), "Radio Session 1");
        snaps[2].track_count = 18;

        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
        ui->saved_queue_group_open[0] = false;
        ui->saved_queue_group_open[1] = false;
        ui->saved_queue_group_open[2] = false;
        ui->playlist_sidebar_scroll_y = 0.0;
        ui->selected_is_snapshot = false;
        ui->selected_playlist = 0;

        bool pl_ok = mzt_ui_build_frame(ui, width, height, syn_pl, rnd, &uf) &&
                     validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "playlists-uncapped");
        int grp_hdrs = 0, snap_rows_folded = 0;
        for (int ei = 0; ei < ui->pl_sb_count; ++ei) {
            if (ui->pl_sb_entries[ei].kind == MZT_PL_SB_GROUP_HDR) grp_hdrs++;
            if (ui->pl_sb_entries[ei].kind == MZT_PL_SB_SNAPSHOT) snap_rows_folded++;
        }
        pl_ok = pl_ok && (ui->pl_sb_count == PL_COUNT + 3) &&
                (grp_hdrs == 3) && (snap_rows_folded == 0) &&
                (ui->last_playlist_sidebar_max_scroll > 0.0);

        /* Scroll cleanly past legacy 12-item cap and verify playlist >= 20 becomes visible */
        ui->playlist_sidebar_scroll_y = ui->last_playlist_sidebar_max_scroll * 0.75;
        pl_ok = pl_ok && mzt_ui_build_frame(ui, width, height, syn_pl, rnd, &uf);
        bool saw_past_20 = false;
        for (int vs = 0; vs < ui->vis_pl_sb_count; ++vs) {
            int eidx = ui->vis_pl_sb_indices[vs];
            if (eidx >= 0 && eidx < ui->pl_sb_count &&
                ui->pl_sb_entries[eidx].kind == MZT_PL_SB_PLAYLIST &&
                ui->pl_sb_entries[eidx].index >= 18) {
                saw_past_20 = true;
            }
        }
        pl_ok = pl_ok && saw_past_20;

        /* Scroll to bottom, locate Saved queues group header 0, click to expand */
        ui->playlist_sidebar_scroll_y = ui->last_playlist_sidebar_max_scroll;
        pl_ok = pl_ok && mzt_ui_build_frame(ui, width, height, syn_pl, rnd, &uf);
        int hdr0_slot = -1;
        for (int vs = 0; vs < ui->vis_pl_sb_count; ++vs) {
            int eidx = ui->vis_pl_sb_indices[vs];
            if (eidx >= 0 && eidx < ui->pl_sb_count &&
                ui->pl_sb_entries[eidx].kind == MZT_PL_SB_GROUP_HDR &&
                ui->pl_sb_entries[eidx].index == 0) {
                hdr0_slot = vs;
                break;
            }
        }
        gishur_box hdr0_b = {0};
        if (pl_ok && hdr0_slot >= 0 &&
            mzt_find_box(&ui->last_gframe, (uint64_t)(ID_PL_SB_ROW_BASE + hdr0_slot), &hdr0_b)) {
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT,
                              hdr0_b.x + hdr0_b.width * 0.5f, hdr0_b.y + hdr0_b.height * 0.5f, 1U);
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT,
                              hdr0_b.x + hdr0_b.width * 0.5f, hdr0_b.y + hdr0_b.height * 0.5f, 1U);
            pl_ok = ui->saved_queue_group_open[0] &&
                    mzt_ui_build_frame(ui, width, height, syn_pl, rnd, &uf) &&
                    ui->pl_sb_count == PL_COUNT + 4;
        } else {
            pl_ok = false;
        }

        /* Add-to-Playlist modal displays all 25 playlists (uncapped past 6) with scrolling */
        ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
        ui->add_pl_scroll_y = 0.0;
        pl_ok = pl_ok &&
                mzt_ui_build_frame(ui, width, height, syn_pl, rnd, &uf) &&
                ui->popup_modal_rect.visible &&
                ui->add_pl_max_scroll > 10.0 * 28.0;

        mzt_close_all_popups(ui);
        ui->saved_queue_group_open[0] = false;
        ui->saved_queue_group_open[1] = false;
        ui->saved_queue_group_open[2] = false;
        ui->playlist_sidebar_scroll_y = 0.0;
        free(snaps);
        free(pls);
        free(syn_pl);
        if (!pl_ok) {
            fprintf(stderr, "smoke-layout: playlists_uncapped_drawer_ok failed (hdrs=%d past20=%d hdr0=%d)\n",
                    grp_hdrs, saw_past_20 ? 1 : 0, hdr0_slot);
            return false;
        }
    }

    /* 23. Verify unified overlay hover guard suppresses base-layer row & tile hover highlights */
    {
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        ui->selected_facet[0] = '\0';
        ui->selected_album[0] = '\0';
        ui->selected_album_key[0] = '\0';
        mzt_sel_clear(ui);
        mzt_close_all_popups(ui);

        bool hov_ok = mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        gishur_box r1_box = {0}, tile0_box = {0};
        uint64_t r1_id = ID_ROW_BASE + 16ULL; /* row slot 1 (non-playing, non-selected) */
        hov_ok = hov_ok &&
                 mzt_find_box(&ui->last_gframe, r1_id, &r1_box) &&
                 mzt_find_box(&ui->last_gframe, (uint64_t)ID_ALBUM_TILE_BASE, &tile0_box);
        float rx = r1_box.x + r1_box.width * 0.5f;
        float ry = r1_box.y + r1_box.height * 0.5f;
        ui->mouse_x = rx;
        ui->mouse_y = ry;
        hov_ok = hov_ok && !mzt_has_any_overlay(ui) &&
                 mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        bool row_hov_no_ov = false;
        uint32_t hov_col = ui->theme->row_hover;
        for (uint32_t k = 0U; hov_ok && k < uf.count; ++k) {
            if (uf.commands[k].kind == UMBER_FILL && uf.commands[k].element == (uint32_t)r1_id &&
                uf.commands[k].colour == hov_col) {
                row_hov_no_ov = true;
                break;
            }
        }
        hov_ok = hov_ok && row_hov_no_ov;

        /* Open context menu over row 1 -> mzt_has_any_overlay must suppress row 1 hover fill */
        hov_ok = hov_ok && mzt_ui_open_context_menu_at(ui, rx, ry, st) &&
                 mzt_has_any_overlay(ui) &&
                 mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        bool row_hov_with_ov = false;
        for (uint32_t k = 0U; hov_ok && k < uf.count; ++k) {
            if (uf.commands[k].kind == UMBER_FILL && uf.commands[k].element == (uint32_t)r1_id &&
                uf.commands[k].colour == hov_col) {
                row_hov_with_ov = true;
                break;
            }
        }
        hov_ok = hov_ok && !row_hov_with_ov;
        mzt_close_all_popups(ui);

        /* Hover album tile 0 with Group By dropdown open -> tile hover fill suppressed */
        ui->mouse_x = tile0_box.x + tile0_box.width * 0.5f;
        ui->mouse_y = tile0_box.y + tile0_box.height * 0.4f;
        ui->group_by_dropdown_open = true;
        hov_ok = hov_ok && mzt_has_any_overlay(ui) &&
                 mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        bool tile_hov_with_ov = false;
        for (uint32_t k = 0U; hov_ok && k < uf.count; ++k) {
            if (uf.commands[k].kind == UMBER_FILL && uf.commands[k].element == (uint32_t)ID_ALBUM_TILE_BASE &&
                uf.commands[k].colour == hov_col) {
                tile_hov_with_ov = true;
                break;
            }
        }
        hov_ok = hov_ok && !tile_hov_with_ov;
        mzt_close_all_popups(ui);
        if (!hov_ok) {
            fprintf(stderr, "smoke-layout: overlay_hover_guard_ok failed (no_ov=%d with_ov=%d tile_ov=%d)\n",
                    row_hov_no_ov ? 1 : 0, row_hov_with_ov ? 1 : 0, tile_hov_with_ov ? 1 : 0);
            return false;
        }
    }

    /* 24. Verify multi-select (Ctrl/Shift/Ctrl+A), keyboard nav, seek drag + preview, and 6 Group By modes */
    {
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        ui->layout.show_right_sidebar = false;
        mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
        ui->queue_scroll_y = 0.0;
        mzt_sel_clear(ui);
        mzt_close_all_popups(ui);

        bool mns_ok = mzt_ui_build_frame(ui, width, height, st, rnd, &uf) &&
                      ui->vis_row_count >= 5 && ui->last_table_total_rows >= 5;
        gishur_box rb0 = {0}, rb2 = {0}, rb4 = {0};
        mns_ok = mns_ok &&
                 mzt_find_box(&ui->last_gframe, ID_ROW_BASE + 0ULL * 16ULL, &rb0) &&
                 mzt_find_box(&ui->last_gframe, ID_ROW_BASE + 2ULL * 16ULL, &rb2) &&
                 mzt_find_box(&ui->last_gframe, ID_ROW_BASE + 4ULL * 16ULL, &rb4);
        SDL_Keymod prev_mod = SDL_GetModState();
        if (mns_ok) {
            SDL_SetModState(SDL_KMOD_NONE);
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, rb0.x + 20.0f, rb0.y + rb0.height * 0.5f, 1U);
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, rb0.x + 20.0f, rb0.y + rb0.height * 0.5f, 1U);
            mns_ok = (ui->selected_row_count == 1 && mzt_sel_contains(ui, 0) && ui->focused_row == 0);

            SDL_SetModState(SDL_KMOD_LCTRL);
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, rb2.x + 20.0f, rb2.y + rb2.height * 0.5f, 1U);
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, rb2.x + 20.0f, rb2.y + rb2.height * 0.5f, 1U);
            mns_ok = mns_ok && (ui->selected_row_count == 2 && mzt_sel_contains(ui, 0) && mzt_sel_contains(ui, 2));

            SDL_SetModState(SDL_KMOD_LSHIFT);
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, rb4.x + 20.0f, rb4.y + rb4.height * 0.5f, 1U);
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, rb4.x + 20.0f, rb4.y + rb4.height * 0.5f, 1U);
            mns_ok = mns_ok && (ui->selected_row_count >= 3 && mzt_sel_contains(ui, 2) &&
                                mzt_sel_contains(ui, 3) && mzt_sel_contains(ui, 4));

            SDL_SetModState(SDL_KMOD_NONE);
            send_key_ev(ui, ipc, SDLK_A, SDL_KMOD_LCTRL);
            mns_ok = mns_ok && (ui->selected_row_count == ui->last_table_total_rows && ui->selected_row_count >= 5);

            mzt_sel_set_single(ui, 1);
            send_key_ev(ui, ipc, SDLK_DOWN, SDL_KMOD_NONE);
            mns_ok = mns_ok && (ui->focused_row == 2 && ui->selected_row == 2);
            send_key_ev(ui, ipc, SDLK_UP, SDL_KMOD_NONE);
            mns_ok = mns_ok && (ui->focused_row == 1 && ui->selected_row == 1);
        }
        SDL_SetModState(prev_mod);

        /* Seek bar hover timestamp preview & vertical-tolerant drag scrubbing */
        gishur_box skb = {0};
        mns_ok = mns_ok && mzt_find_box(&ui->last_gframe, ID_SEEK_TRACK, &skb) && skb.width > 20.0f;
        if (mns_ok) {
            send_mouse_move_ev(ui, ipc, skb.x + skb.width * 0.5f, skb.y + skb.height * 0.5f, 0U);
            mns_ok = mzt_ui_build_frame(ui, width, height, st, rnd, &uf) && ui->seek_hover_active;
            bool found_pill = false;
            for (uint32_t k = 0U; mns_ok && k < uf.count; ++k) {
                if (uf.commands[k].element == (uint32_t)ID_SEEK_PREVIEW_PILL) {
                    found_pill = true;
                    break;
                }
            }
            mns_ok = mns_ok && found_pill;

            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, skb.x + skb.width * 0.25f, skb.y + skb.height * 0.5f, 1U);
            send_mouse_move_ev(ui, ipc, skb.x + skb.width * 0.75f, skb.y + 80.0f, SDL_BUTTON_LMASK);
            mns_ok = mns_ok && ui->seek_dragging && fabs(ui->seek_drag_ratio - 0.75) < 0.05;
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, skb.x + skb.width * 0.75f, skb.y + 80.0f, 1U);
            mns_ok = mns_ok && !ui->seek_dragging;
        }

        /* All 8 Qt-HEAD Artist Group By modes via floating corner popover (zero permanent top chrome) */
        static const char *const k_group_modes[8] = {
            "album_artist", "track_artist", "genre", "label", "year", "directory", "rating", "unrated"
        };
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        mns_ok = mns_ok && mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        for (int gm = 0; mns_ok && gm < 8; ++gm) {
            gishur_box gbtn = ui->last_as_corner_box;
            if (gbtn.width <= 1.0f || gbtn.height <= 1.0f) {
                mns_ok = false;
                break;
            }
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT,
                              gbtn.x + gbtn.width * 0.5f, gbtn.y + gbtn.height * 0.5f, 1U);
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT,
                              gbtn.x + gbtn.width * 0.5f, gbtn.y + gbtn.height * 0.5f, 1U);
            if (!ui->group_by_dropdown_open ||
                !mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
                !ui->popup_group_by_rect.visible) {
                mns_ok = false;
                break;
            }
            float gx = ui->popup_group_by_rect.x + ui->popup_group_by_rect.w * 0.5f;
            float gy = ui->popup_group_by_rect.y + 24.0f + ((float)gm + 0.5f) * 24.0f;
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, gx, gy, 1U);
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, gx, gy, 1U);
            if (ui->group_by_dropdown_open ||
                strcmp(ui->layout.artists_group_by, k_group_modes[gm]) != 0 ||
                !mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
                !validate_frame_geometry(ui, &ui->last_gframe, vw, vh, k_group_modes[gm])) {
                mns_ok = false;
                break;
            }
        }
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        if (!mns_ok) {
            fprintf(stderr, "smoke-layout: multiselect_nav_seek_groupby_ok failed (group='%s' sel=%d)\n",
                    ui->layout.artists_group_by, ui->selected_row_count);
            return false;
        }
    }

    /* 25. Slice 3: Verify p6_text_input grapheme/word/mouse/undo/redo/scroll/IME with renderer geometry */
    {
        p6_text_input ti;
        p6_text_input_init(&ti);
        mzt_text_geom_ctx gctx;
        p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
        const float vp_w = 220.0f;
        bool ti_ok = true;

        p6_text_input_set_focused(&ti, true, 100ULL);
        /* ASCII + Thai (กรุงเทพ, ผู้) + Emoji ZWJ (👨‍👩‍👧‍👦) */
        static const char k_thai_bkk[] = "\xE0\xB8\x81\xE0\xB8\xA3\xE0\xB8\xB8\xE0\xB8\x87\xE0\xB9\x80\xE0\xB8\x97\xE0\xB8\x9E";
        static const char k_thai_phu[] = "\xE0\xB8\x9C\xE0\xB8\xB9\xE0\xB9\x89";
        static const char k_zwj_fam[] = "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6";
        bool ch = false;
        ti_ok = ti_ok && p6_text_input_insert_utf8(&ti, "abc ", 4U, 1000ULL, vp_w, &geom);
        ti_ok = ti_ok && p6_text_input_insert_utf8(&ti, k_thai_bkk, strlen(k_thai_bkk), 2000ULL, vp_w, &geom);
        ti_ok = ti_ok && p6_text_input_insert_utf8(&ti, " ", 1U, 3000ULL, vp_w, &geom);
        ti_ok = ti_ok && p6_text_input_insert_utf8(&ti, k_thai_phu, strlen(k_thai_phu), 4000ULL, vp_w, &geom);
        ti_ok = ti_ok && p6_text_input_insert_utf8(&ti, " ", 1U, 5000ULL, vp_w, &geom);
        size_t len_before_emoji = ti.len;
        ti_ok = ti_ok && p6_text_input_insert_utf8(&ti, k_zwj_fam, strlen(k_zwj_fam), 6000ULL, vp_w, &geom);
        ti_ok = ti_ok && (ti.len == len_before_emoji + strlen(k_zwj_fam));

        /* Single Left/Right across ZWJ emoji never splits the 25-byte cluster */
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_LEFT, SDL_KMOD_NONE, 6100ULL, vp_w, &geom, &ch);
        ti_ok = ti_ok && (ti.caret == len_before_emoji);
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_RIGHT, SDL_KMOD_NONE, 6200ULL, vp_w, &geom, &ch);
        ti_ok = ti_ok && (ti.caret == ti.len);

        /* Single Backspace deletes whole 25-byte ZWJ emoji */
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_BACKSPACE, SDL_KMOD_NONE, 6300ULL, vp_w, &geom, &ch) && ch;
        ti_ok = ti_ok && (ti.len == len_before_emoji);

        /* Backspace space, then single Left across Thai "ผู้" (9 bytes: consonant + vowel + tone mark) */
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_BACKSPACE, SDL_KMOD_NONE, 7000ULL, vp_w, &geom, &ch) && ch;
        size_t end_phu = ti.len;
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_LEFT, SDL_KMOD_NONE, 7100ULL, vp_w, &geom, &ch);
        ti_ok = ti_ok && (ti.caret + strlen(k_thai_phu) == end_phu);
        /* Delete forward removes whole 9-byte Thai grapheme cluster */
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_DELETE, SDL_KMOD_NONE, 7200ULL, vp_w, &geom, &ch) && ch;
        ti_ok = ti_ok && (ti.len + strlen(k_thai_phu) == end_phu);

        /* Undo restores deleted Thai grapheme, Redo re-deletes it */
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_Z, SDL_KMOD_CTRL, 7300ULL, vp_w, &geom, &ch) && ch;
        ti_ok = ti_ok && (ti.len == end_phu);
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_Z, (SDL_Keymod)(SDL_KMOD_CTRL | SDL_KMOD_SHIFT),
                                                  7400ULL, vp_w, &geom, &ch) && ch;
        ti_ok = ti_ok && (ti.len + strlen(k_thai_phu) == end_phu);

        /* Click-to-caret, drag-to-select, double-click word select, triple-click select-all, Ctrl/Shift nav */
        ti_ok = ti_ok && p6_text_input_set_text(&ti, "Miles Davis Kind of Blue");
        umber_text_caret_rect cr_word = {0};
        ti_ok = ti_ok && geom.caret(geom.userdata, p6_text_input_text(&ti), (uint32_t)ti.len, 8U, &cr_word);
        ti_ok = ti_ok && p6_text_input_mouse_down(&ti, cr_word.x, vp_w, false, 10000ULL, &geom);
        size_t click1_pos = ti.caret;
        ti_ok = ti_ok && (click1_pos > 0U && click1_pos < ti.len && !p6_text_input_has_selection(&ti));
        ti_ok = ti_ok && p6_text_input_mouse_move(&ti, cr_word.x + 48.0f, vp_w, &geom);
        ti_ok = ti_ok && p6_text_input_mouse_up(&ti);
        ti_ok = ti_ok && (p6_text_input_has_selection(&ti) && ti.anchor == click1_pos && ti.caret > click1_pos);

        /* Double-click selects "Davis" */
        ti_ok = ti_ok && p6_text_input_mouse_down(&ti, cr_word.x, vp_w, false, 11000ULL, &geom);
        ti_ok = ti_ok && p6_text_input_mouse_down(&ti, cr_word.x, vp_w, false, 11100ULL, &geom);
        size_t ws = 0U, we = 0U;
        p6_text_input_selection_range(&ti, &ws, &we);
        ti_ok = ti_ok && (we > ws && (we - ws) == 5U && memcmp(p6_text_input_text(&ti) + ws, "Davis", 5U) == 0);
        /* Triple-click selects all */
        ti_ok = ti_ok && p6_text_input_mouse_down(&ti, cr_word.x, vp_w, false, 11200ULL, &geom);
        p6_text_input_selection_range(&ti, &ws, &we);
        ti_ok = ti_ok && (ws == 0U && we == ti.len);

        /* Ctrl+Left / Ctrl+Right + Shift+Right */
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_HOME, SDL_KMOD_NONE, 12000ULL, vp_w, &geom, &ch);
        ti_ok = ti_ok && (ti.caret == 0U);
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_RIGHT, SDL_KMOD_CTRL, 12100ULL, vp_w, &geom, &ch);
        ti_ok = ti_ok && (ti.caret >= 5U && ti.caret <= 6U);
        size_t after_word = ti.caret;
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_LEFT, SDL_KMOD_CTRL, 12200ULL, vp_w, &geom, &ch);
        ti_ok = ti_ok && (ti.caret == 0U && after_word > 0U);
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_RIGHT, SDL_KMOD_SHIFT, 12300ULL, vp_w, &geom, &ch);
        ti_ok = ti_ok && (ti.anchor == 0U && ti.caret == 1U);

        /* Horizontal scroll on long (>120 char) string */
        static const char k_long_str[] =
            "The quick brown fox jumps over the lazy dog while listening to Miles Davis Kind of Blue "
            "at 24-bit 96kHz lossless FLAC with zero fixed truncation caps in p6_text_input";
        ti_ok = ti_ok && p6_text_input_set_text(&ti, k_long_str);
        p6_text_input_ensure_caret_visible(&ti, vp_w, &geom);
        float scroll_end = ti.scroll_x;
        ti_ok = ti_ok && (ti.len > 120U && scroll_end > 20.0f);
        ti_ok = ti_ok && p6_text_input_handle_key(&ti, SDLK_HOME, SDL_KMOD_NONE, 13000ULL, vp_w, &geom, &ch);
        ti_ok = ti_ok && (ti.scroll_x == 0.0f);

        /* IME preedit set / compose / clear */
        ti_ok = ti_ok && p6_text_input_set_preedit(&ti, "\xE3\x81\x8B\xE3\x81\xAA", 2, 0, vp_w, &geom);
        size_t clen = 0U, ps = 0U, pe = 0U, cb = 0U;
        char *comp = p6_text_input_compose_alloc(&ti, &clen, &ps, &pe, &cb);
        ti_ok = ti_ok && (comp != NULL && ti.preedit_len == 6U && pe - ps == 6U && cb == 6U && clen == ti.len + 6U);
        free(comp);
        (void)p6_text_input_set_preedit(&ti, "", 0, 0, vp_w, &geom);
        ti_ok = ti_ok && (ti.preedit_len == 0U);

        p6_text_input_destroy(&ti);
        if (!ti_ok) {
            fprintf(stderr, "smoke-layout: p6_text_input_ok failed\n");
            return false;
        }
    }

    /* 26. Slice 3: Verify Search p6_text_input, Fuzzy toggle chip, and uncapped dynamic span highlights */
    {
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
        mzt_ui_set_search_query(ui, "");
        ui->live_search_fuzzy = false;
        mzt_close_all_popups(ui);

        bool sf_ok = mzt_ui_build_frame(ui, width, height, st, rnd, &uf) &&
                     validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "search-slice3-init");
        gishur_box sbox = {0}, fzbox = {0};
        sf_ok = sf_ok &&
                mzt_find_box(&ui->last_gframe, ID_SEARCH_BOX, &sbox) &&
                !mzt_find_box(&ui->last_gframe, ID_SEARCH_FUZZY_BTN, &fzbox);
        if (sf_ok) {
            send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, sbox.x + 16.0f, sbox.y + sbox.height * 0.5f, 1U);
            send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, sbox.x + 16.0f, sbox.y + sbox.height * 0.5f, 1U);
            send_text_ev(ui, ipc, "blue");
            sf_ok = ui->search_input.focused && strcmp(p6_text_input_text(&ui->search_input), "blue") == 0;

            /* Ctrl+F toggles Fuzzy mode (Qt-HEAD parity without extra toolbar checkbox) */
            send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_CTRL);
            bool flipped_on = ui->live_search_fuzzy;
            send_key_ev(ui, ipc, SDLK_F, SDL_KMOD_CTRL);
            sf_ok = sf_ok && flipped_on && !ui->live_search_fuzzy;
        }

        /* Build Search view with synthetic live v2 hit carrying 10 dynamic spans (> legacy 8-span cap) */
        mzt_ipc_state *syn_s = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
        mzt_search_hit *hits = (mzt_search_hit *)calloc(1U, sizeof(mzt_search_hit));
        mzt_span *tsp = (mzt_span *)calloc(10U, sizeof(mzt_span));
        mzt_span *asp = (mzt_span *)calloc(1U, sizeof(mzt_span));
        mzt_span *alsp = (mzt_span *)calloc(1U, sizeof(mzt_span));
        if (syn_s != NULL && hits != NULL && tsp != NULL && asp != NULL && alsp != NULL) {
            syn_s->conn = MZT_CONN_CONNECTED;
            syn_s->protocol_version = 2;
            syn_s->search_hits = hits;
            syn_s->search_hit_count = 1U;
            syn_s->search_hit_cap = 1U;
            syn_s->search_total_matches = 1;
            syn_s->search_indexed_tracks = 1000;
            snprintf(hits[0].track.title, sizeof(hits[0].track.title),
                     "a b a b a b a b a b a b a b a b a b a b");
            snprintf(hits[0].track.artist, sizeof(hits[0].track.artist), "Miles Davis");
            snprintf(hits[0].track.album, sizeof(hits[0].track.album), "Kind of Blue");
            snprintf(hits[0].track.path, sizeof(hits[0].track.path), "/music/kind_of_blue.flac");
            for (uint32_t si = 0U; si < 10U; ++si) {
                tsp[si].start = si * 4U;
                tsp[si].end = si * 4U + 1U;
            }
            asp[0] = (mzt_span){0U, 5U};
            alsp[0] = (mzt_span){8U, 12U};
            hits[0].title_spans = tsp;
            hits[0].title_span_count = 10;
            hits[0].artist_spans = asp;
            hits[0].artist_span_count = 1;
            hits[0].album_spans = alsp;
            hits[0].album_span_count = 1;

            sf_ok = sf_ok &&
                    mzt_ui_build_frame(ui, width, height, syn_s, rnd, &uf) &&
                    validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "search-slice3-spans");
            int hi_fills = 0;
            for (uint32_t k = 0U; sf_ok && k < uf.count; ++k) {
                const umber_command *cmd = &uf.commands[k];
                if (cmd->kind == UMBER_FILL && cmd->element == (uint32_t)ID_ROW_BASE &&
                    (cmd->colour & 0x00FFFFFFU) == (MZT_RGBA(246, 211, 45, 0) & 0x00FFFFFFU)) {
                    hi_fills++;
                }
            }
            sf_ok = sf_ok && (hi_fills >= 12);
        } else {
            sf_ok = false;
        }
        free(alsp);
        free(asp);
        free(tsp);
        free(hits);
        free(syn_s);
        mzt_ui_set_search_query(ui, "");
        mzt_blur_all_text_inputs(ui);
        if (!sf_ok) {
            fprintf(stderr, "smoke-layout: search_fuzzy_spans_ok failed\n");
            return false;
        }
    }

    /* 27. Slice 3: Verify real MZT_MODAL_TEXT_PROMPT for New Playlist, Rename Playlist, and Save Queue As */
    {
        mzt_ipc *pm_ipc = mzt_ipc_create();
        bool pm_ok = (pm_ipc != NULL);
        if (pm_ok) {
            mzt_ipc_load_demo_fixture(pm_ipc);
            const mzt_ipc_state *pm_st = mzt_ipc_get_state(pm_ipc);
            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
            mzt_close_all_popups(ui);

            /* New Playlist modal */
            pm_ok = mzt_ui_execute_menu_action(ui, MZT_ACT_PL_NEW, pm_ipc, NULL) &&
                    ui->active_modal == MZT_MODAL_TEXT_PROMPT &&
                    ui->modal_text_input.focused &&
                    mzt_ui_build_frame(ui, width, height, pm_st, rnd, &uf) &&
                    ui->popup_prompt_input_rect.visible;
            send_text_ev(ui, pm_ipc, "Midnight Jazz");
            send_key_ev(ui, pm_ipc, SDLK_RETURN, SDL_KMOD_NONE);
            pm_ok = pm_ok &&
                    ui->active_modal == MZT_MODAL_NONE &&
                    pm_st->playlist_count == 1U &&
                    strcmp(pm_st->playlists[0].name, "Midnight Jazz") == 0;

            /* Rename Playlist modal (pre-populated & pre-selected) */
            ui->selected_is_snapshot = false;
            ui->selected_playlist = 0;
            pm_ok = pm_ok &&
                    mzt_ui_execute_menu_action(ui, MZT_ACT_PL_RENAME, pm_ipc, NULL) &&
                    ui->active_modal == MZT_MODAL_TEXT_PROMPT &&
                    strcmp(p6_text_input_text(&ui->modal_text_input), "Midnight Jazz") == 0 &&
                    p6_text_input_has_selection(&ui->modal_text_input) &&
                    mzt_ui_build_frame(ui, width, height, pm_st, rnd, &uf);
            send_text_ev(ui, pm_ipc, "Late Night Jazz");
            send_key_ev(ui, pm_ipc, SDLK_RETURN, SDL_KMOD_NONE);
            pm_ok = pm_ok &&
                    ui->active_modal == MZT_MODAL_NONE &&
                    pm_st->playlist_count == 1U &&
                    strcmp(pm_st->playlists[0].name, "Late Night Jazz") == 0;

            /* Save Queue As modal */
            pm_ok = pm_ok &&
                    mzt_ui_execute_menu_action(ui, MZT_ACT_QUEUE_SAVE_AS, pm_ipc, NULL) &&
                    ui->active_modal == MZT_MODAL_TEXT_PROMPT &&
                    ui->modal_text_input.focused &&
                    mzt_ui_build_frame(ui, width, height, pm_st, rnd, &uf);
            send_text_ev(ui, pm_ipc, "Studio Session Mix");
            send_key_ev(ui, pm_ipc, SDLK_RETURN, SDL_KMOD_NONE);
            pm_ok = pm_ok &&
                    ui->active_modal == MZT_MODAL_NONE &&
                    pm_st->snapshot_count == 1U &&
                    strcmp(pm_st->snapshots[0].name, "Studio Session Mix") == 0;

            mzt_close_all_popups(ui);
            mzt_ipc_destroy(pm_ipc);
        }
        if (!pm_ok) {
            fprintf(stderr, "smoke-layout: text_prompt_modals_ok failed\n");
            return false;
        }
    }

    /* 28. Slice 3: Verify multi-script Thai text shaping, geometry, and rendering */
    {
        static const char k_thai_sample[] =
            "BNK48 \xE0\xB8\x81\xE0\xB8\xA3\xE0\xB8\xB8\xE0\xB8\x87\xE0\xB9\x80\xE0\xB8\x97\xE0\xB8\x9E "
            "\xE0\xB8\x9C\xE0\xB8\xB9\xE0\xB9\x89 \xE0\xB8\x81\xE0\xB9\x87";
        uint32_t tlen = (uint32_t)strlen(k_thai_sample);
        umber_extent ext = umber_measure(ui->measure_core, k_thai_sample, tlen, 14.0f, 400, 0U, 0.0f, NULL, 0U);
        umber_text_caret_rect c0 = {0}, cmid = {0}, cend = {0};
        umber_text_hit_result hit = {0};
        umber_text_sel_rect srects[8];
        bool thai_ok = (ext.width > 40.0f) &&
                       mzt_renderer_text_caret(rnd, k_thai_sample, tlen, 14.0f, 400, 0U, 0U, &c0) &&
                       mzt_renderer_text_caret(rnd, k_thai_sample, tlen, 14.0f, 400, 0U, 6U, &cmid) &&
                       mzt_renderer_text_caret(rnd, k_thai_sample, tlen, 14.0f, 400, 0U, tlen, &cend) &&
                       (c0.x == 0.0f && cmid.x > 0.0f && cend.x > cmid.x) &&
                       mzt_renderer_text_hit(rnd, k_thai_sample, tlen, 14.0f, 400, 0U, cend.x * 0.5f, &hit) &&
                       (hit.byte_offset > 0U && hit.byte_offset <= tlen) &&
                       (mzt_renderer_text_selection_rects(rnd, k_thai_sample, tlen, 14.0f, 400, 0U,
                                                          6U, 27U, srects, 8U) >= 1U) &&
                       (srects[0].width > 10.0f);

        mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
        mzt_ui_set_search_query(ui, k_thai_sample);
        thai_ok = thai_ok &&
                  mzt_ui_build_frame(ui, width, height, st, rnd, &uf) &&
                  mzt_renderer_draw(rnd, &uf, false, true);
        mzt_ui_post_draw_scrub(ui);
        mzt_ui_set_search_query(ui, "");
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        if (!thai_ok) {
            fprintf(stderr, "smoke-layout: multiscript_thai_ok failed (ext_w=%.1f cend=%.1f)\n",
                    (double)ext.width, (double)cend.x);
            return false;
        }
    }

    /* 29. Slice 4: Verify lazy-stopped extension eligibility (stopped + connected=false -> browsable) */
    {
        mzt_ipc_state *syn_lazy = (mzt_ipc_state *)calloc(1U, sizeof(*syn_lazy));
        mzt_ext_info *exts = (mzt_ext_info *)calloc(2U, sizeof(*exts));
        mzt_ext_dest *dests0 = (mzt_ext_dest *)calloc(2U, sizeof(*dests0));
        bool lazy_ok = (syn_lazy != NULL && exts != NULL && dests0 != NULL);
        if (lazy_ok) {
            syn_lazy->conn = MZT_CONN_CONNECTED;
            syn_lazy->extensions_loaded = true;
            syn_lazy->extensions = exts;
            syn_lazy->extension_count = 2U;
            syn_lazy->extension_cap = 2U;

            /* Extension 0: disabled -> must NOT be browsable */
            cat_copy(exts[0].id, sizeof(exts[0].id), "disabled-ext");
            cat_copy(exts[0].name, sizeof(exts[0].name), "Disabled Ext");
            cat_copy(exts[0].state, sizeof(exts[0].state), "disabled");
            exts[0].enabled = false;
            exts[0].can_invoke_actions = false;
            exts[0].has_can_invoke_actions = true;
            exts[0].connected = false;
            exts[0].has_catalogue = true;

            /* Extension 1: lazy-stopped Example Service (connected=false, enabled=true, can_invoke_actions=true) */
            cat_copy(exts[1].id, sizeof(exts[1].id), "example.service");
            cat_copy(exts[1].name, sizeof(exts[1].name), "Example Service");
            cat_copy(exts[1].version, sizeof(exts[1].version), "0.4.0");
            cat_copy(exts[1].state, sizeof(exts[1].state), "stopped");
            exts[1].enabled = true;
            exts[1].can_invoke_actions = true;
            exts[1].has_can_invoke_actions = true;
            exts[1].connected = false;
            exts[1].has_catalogue = true;
            cat_copy(dests0[0].id, sizeof(dests0[0].id), "home");
            cat_copy(dests0[0].label, sizeof(dests0[0].label), "Home");
            cat_copy(dests0[1].id, sizeof(dests0[1].id), "library");
            cat_copy(dests0[1].label, sizeof(dests0[1].label), "Library");
            exts[1].destinations = dests0;
            exts[1].destination_count = 2;
            exts[1].destination_cap = 2;

            bool dis_ok = !mzt_ext_can_browse(&exts[0]);
            bool stop_ok = mzt_ext_can_browse(&exts[1]) && (mzt_pick_browsable_ext(syn_lazy) == &exts[1]);
            /* Verify fallback heuristic when server omits can_invoke_actions */
            mzt_ext_info fb_ext = exts[1];
            fb_ext.has_can_invoke_actions = false;
            fb_ext.can_invoke_actions = false;
            bool fallback_ok = mzt_ext_can_browse(&fb_ext);

            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
            mzt_close_all_popups(ui);
            syn_lazy->ext_route_open = false;
            syn_lazy->ext_loading = true;
            bool frame_ok = mzt_ui_build_frame(ui, width, height, syn_lazy, rnd, &uf) &&
                            validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "ext-lazy-stopped") &&
                            buf_contains_bytes(ui->text_arena, ui->text_used, "Starting Example Service") &&
                            !buf_contains_bytes(ui->text_arena, ui->text_used, "\xE2\x80\x94");
            mzt_ui_post_draw_scrub(ui);
            lazy_ok = dis_ok && stop_ok && fallback_ok && frame_ok;
        }
        free(dests0);
        free(exts);
        free(syn_lazy);
        if (!lazy_ok) {
            fprintf(stderr, "smoke-layout: ext_lazy_stopped_ok failed\n");
            return false;
        }
    }

    /* 30. Slice 4: Verify uncapped Extensions destinations (7), 5 sections (15-card & 25-row), scroll, nav stack, ctx menu */
    {
        static const struct { const char *id; const char *lbl; } k_dests[7] = {
            {"home", "Home"}, {"mixes", "Mixes"}, {"explore", "Explore"},
            {"library", "Library"}, {"playlists", "Playlists"},
            {"liked", "Liked Songs"}, {"history", "History"},
        };
        mzt_ipc_state *syn_u = (mzt_ipc_state *)calloc(1U, sizeof(*syn_u));
        mzt_ext_info *exts = (mzt_ext_info *)calloc(1U, sizeof(*exts));
        mzt_ext_dest *dests = (mzt_ext_dest *)calloc(7U, sizeof(*dests));
        mzt_ext_section *secs = (mzt_ext_section *)calloc(5U, sizeof(*secs));
        mzt_ext_item *items = (mzt_ext_item *)calloc(95U, sizeof(*items));
        mzt_ext_account *accts = (mzt_ext_account *)calloc(2U, sizeof(*accts));
        mzt_ext_comp_action *acts = (mzt_ext_comp_action *)calloc(2U, sizeof(*acts));
        bool uncapped_ok = (syn_u != NULL && exts != NULL && dests != NULL && secs != NULL &&
                            items != NULL && accts != NULL && acts != NULL);
        if (uncapped_ok) {
            syn_u->conn = MZT_CONN_CONNECTED;
            syn_u->extensions_loaded = true;
            syn_u->extensions = exts;
            syn_u->extension_count = 1U;
            syn_u->extension_cap = 1U;

            cat_copy(exts[0].id, sizeof(exts[0].id), "example.service");
            cat_copy(exts[0].name, sizeof(exts[0].name), "Example Service");
            cat_copy(exts[0].state, sizeof(exts[0].state), "ready");
            exts[0].enabled = true;
            exts[0].can_invoke_actions = true;
            exts[0].has_can_invoke_actions = true;
            exts[0].connected = true;
            exts[0].has_catalogue = true;
            for (int d = 0; d < 7; ++d) {
                cat_copy(dests[d].id, sizeof(dests[d].id), k_dests[d].id);
                cat_copy(dests[d].label, sizeof(dests[d].label), k_dests[d].lbl);
                dests[d].searchable = true;
            }
            exts[0].destinations = dests;
            exts[0].destination_count = 7;
            exts[0].destination_cap = 7;

            cat_copy(accts[0].id, sizeof(accts[0].id), "acct-main");
            cat_copy(accts[0].label, sizeof(accts[0].label), "Primary Account");
            cat_copy(accts[0].handle, sizeof(accts[0].handle), "@primary");
            accts[0].active = true;
            cat_copy(accts[1].id, sizeof(accts[1].id), "acct-brand");
            cat_copy(accts[1].label, sizeof(accts[1].label), "Brand Channel");
            cat_copy(accts[1].handle, sizeof(accts[1].handle), "@brand");
            accts[1].is_brand = true;
            syn_u->ext_accounts = accts;
            syn_u->ext_account_count = 2U;
            syn_u->ext_account_cap = 2U;

            cat_copy(acts[0].label, sizeof(acts[0].label), "Play All");
            cat_copy(acts[0].action, sizeof(acts[0].action), "play_now");
            acts[0].action_row = -1;
            acts[0].section_index = -1;
            cat_copy(acts[1].label, sizeof(acts[1].label), "Save Playlist");
            cat_copy(acts[1].action, sizeof(acts[1].action), "custom");
            acts[1].action_row = 0;
            acts[1].section_index = 0;
            syn_u->ext_actions = acts;
            syn_u->ext_action_count = 2U;
            syn_u->ext_action_cap = 2U;

            syn_u->ext_route_open = true;
            cat_copy(syn_u->ext_active_id, sizeof(syn_u->ext_active_id), "example.service");
            cat_copy(syn_u->ext_destination, sizeof(syn_u->ext_destination), "home");
            syn_u->ext_has_more = true;
            cat_copy(syn_u->ext_next_cursor, sizeof(syn_u->ext_next_cursor), "cursor_page_2");

            static const int k_sec_counts[5] = {15, 25, 15, 25, 15};
            static const bool k_sec_list[5] = {false, true, false, true, false};
            static const char *const k_sec_titles[5] = {
                "Listen Again", "Quick Picks", "Recommended Playlists", "Trending Tracks", "Featured Artists"
            };
            int item_pos = 0;
            for (int s = 0; s < 5; ++s) {
                cat_copy(secs[s].title, sizeof(secs[s].title), k_sec_titles[s]);
                secs[s].is_list = k_sec_list[s];
                secs[s].row_indices = (int *)calloc((size_t)k_sec_counts[s], sizeof(int));
                if (secs[s].row_indices == NULL) { uncapped_ok = false; break; }
                secs[s].row_cap = k_sec_counts[s];
                secs[s].row_count = k_sec_counts[s];
                if (s == 4) {
                    secs[s].has_more = true;
                    cat_copy(secs[s].next_cursor, sizeof(secs[s].next_cursor), "sec4_next");
                }
                for (int r = 0; r < k_sec_counts[s]; ++r) {
                    secs[s].row_indices[r] = item_pos;
                    mzt_ext_item *it = &items[item_pos];
                    it->row_index = item_pos;
                    cat_copy(it->service, sizeof(it->service), "example.service");
                    if (k_sec_list[s]) {
                        cat_copy(it->kind, sizeof(it->kind), "track");
                        cat_copy(it->item_type, sizeof(it->item_type), "track");
                        snprintf(it->title, sizeof(it->title), "Track S%d #%d", s + 1, r + 1);
                        snprintf(it->artist, sizeof(it->artist), "Artist %d", r + 1);
                        it->duration_sec = 195.0 + (double)r;
                        it->playable = true;
                    } else {
                        cat_copy(it->kind, sizeof(it->kind), s == 4 ? "artist" : (s == 2 ? "playlist" : "album"));
                        cat_copy(it->item_type, sizeof(it->item_type), it->kind);
                        snprintf(it->title, sizeof(it->title), "Collection S%d #%d", s + 1, r + 1);
                        snprintf(it->artist, sizeof(it->artist), "Creator %d", r + 1);
                        it->playable = true;
                    }
                    snprintf(it->key, sizeof(it->key), "key_%d_%d", s, r);
                    item_pos++;
                }
            }
            syn_u->ext_sections = secs;
            syn_u->ext_section_count = 5U;
            syn_u->ext_section_cap = 5U;
            syn_u->ext_items = items;
            syn_u->ext_item_count = (size_t)item_pos;
            syn_u->ext_item_cap = 95U;

            if (uncapped_ok) {
                mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
                mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
                mzt_close_all_popups(ui);
                mzt_ext_nav_clear(ui);
                ui->ext_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->ext_smooth);
                ui->ext_subtab = 0;
                cat_copy(ui->ext_active_dest, sizeof(ui->ext_active_dest), "home");

                bool build1 = mzt_ui_build_frame(ui, width, height, syn_u, rnd, &uf) &&
                              validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "ext-uncapped-top") &&
                              mzt_renderer_draw(rnd, &uf, false, true);
                mzt_ui_post_draw_scrub(ui);

                /* All 7 destinations accounted for (directly visible pills + overflow remainder if narrow) */
                int dest_pills = 0;
                bool has_card_hit = false;
                gishur_box card_box = {0};
                for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                    if (ui->ext_hits[hi].kind == MZT_EXT_HIT_DEST_PILL) dest_pills++;
                    if (!has_card_hit && ui->ext_hits[hi].kind == MZT_EXT_HIT_CARD) {
                        has_card_hit = true;
                        card_box = ui->ext_hits[hi].rect;
                    }
                }
                int overflow_rem = (ui->ext_dest_overflow_first >= 0 && ui->ext_dest_overflow_first < 7)
                    ? (7 - ui->ext_dest_overflow_first) : 0;
                bool all_7_dests = (dest_pills + overflow_rem == 7) && (dest_pills >= 1);

                /* Vertical wheel scrolling advances ext_scroll_y > 0 */
                gishur_box vp_b = {0};
                bool has_vp = mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &vp_b);
                bool has_scroll_range = (ui->last_ext_max_scroll > 400.0);
                if (has_vp) {
                    (void)mzt_ui_handle_wheel(ui, vp_b.x + 40.0f, vp_b.y + 40.0f, -4.0f, false, true, ipc);
                }
                bool scrolled_ok = (ui->ext_scroll_y > 20.0) &&
                                   mzt_ui_build_frame(ui, width, height, syn_u, rnd, &uf) &&
                                   validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "ext-uncapped-scrolled");

                /* Context menu on catalogue item opens with mzt_has_any_overlay(ui) == true */
                ui->ext_scroll_y = 0.0;
                (void)mzt_ui_build_frame(ui, width, height, syn_u, rnd, &uf);
                bool ctx_ok = false;
                if (has_card_hit &&
                    mzt_ui_open_context_menu_at(ui, card_box.x + 12.0f, card_box.y + 12.0f, syn_u) &&
                    ui->ctx_menu.open && mzt_has_any_overlay(ui)) {
                    ctx_ok = true;
                    for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
                        if (strstr(ui->ctx_menu.items[ci].label, "\xE2\x80\x94") != NULL) ctx_ok = false;
                    }
                    mzt_ctx_menu_close(ui);
                }

                /* Detail breadcrumbs follow single-fire Back and Forward gestures. */
                mzt_ext_item artist = {0}, album = {0};
                cat_copy(artist.title, sizeof(artist.title), "Artist One");
                cat_copy(artist.key, sizeof(artist.key), "art_1");
                cat_copy(artist.kind, sizeof(artist.kind), "artist");
                cat_copy(album.title, sizeof(album.title), "Album One");
                cat_copy(album.key, sizeof(album.key), "alb_1");
                cat_copy(album.kind, sizeof(album.kind), "album");
                const mzt_ipc_state *demo = mzt_ipc_get_state(ipc);
                mzt_ext_visit_destination(ui, ipc, demo, "crumb-smoke", 0, "home", false);
                mzt_ext_visit_detail(ui, ipc, demo, &artist);
                mzt_ext_visit_detail(ui, ipc, demo, &album);
                bool nav_ok = ui->ext_nav_count == 2;
                syn_u->ext_in_detail = true;
                syn_u->ext_detail_root = items[0];
                nav_ok = nav_ok && mzt_ui_build_frame(ui, width, height, syn_u, rnd, &uf);
                bool saw_bc = false;
                for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                    if (ui->ext_hits[hi].kind == MZT_EXT_HIT_BREADCRUMB) saw_bc = true;
                }
                send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_X1, 0, 0, 1U);
                send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_X1, 0, 0, 1U);
                bool popped_1 = ui->ext_nav_count == 1;
                send_key_ev(ui, ipc, SDLK_LEFT, SDL_KMOD_ALT);
                bool popped_0 = ui->ext_nav_count == 0;
                send_key_ev(ui, ipc, SDLK_RIGHT, SDL_KMOD_ALT);
                bool forward = ui->ext_nav_count == 1 && strcmp(ui->ext_nav_stack[0].key, "art_1") == 0;
                nav_ok = nav_ok && saw_bc && popped_1 && popped_0 && forward;
                ui->ext_history = NULL;
                mzt_ext_nav_clear(ui);

                uncapped_ok = build1 && all_7_dests && has_vp && has_scroll_range && scrolled_ok && ctx_ok && nav_ok;
            }
        }
        if (secs != NULL) {
            for (int s = 0; s < 5; ++s) free(secs[s].row_indices);
        }
        free(acts);
        free(accts);
        free(items);
        free(secs);
        free(dests);
        free(exts);
        free(syn_u);
        if (!uncapped_ok) {
            fprintf(stderr, "smoke-layout: ext_uncapped_scroll_ok failed\n");
            return false;
        }
    }

    /* 31. Slice 4: Verify Extensions Manager, Passphrase Vault, Interactive Sign-In, & Secret Scrubbing */
    {
        mzt_ipc *mgr_ipc = mzt_ipc_create();
        mzt_ipc_state *syn_mgr = (mzt_ipc_state *)calloc(1U, sizeof(*syn_mgr));
        mzt_ext_info *exts = (mzt_ext_info *)calloc(2U, sizeof(*exts));
        mzt_ext_conn *conns = (mzt_ext_conn *)calloc(1U, sizeof(*conns));
        bool mgr_ok = (mgr_ipc != NULL && syn_mgr != NULL && exts != NULL && conns != NULL);
        if (mgr_ok) {
            mzt_ipc_load_demo_fixture(mgr_ipc);
            const mzt_ipc_state *mst = mzt_ipc_get_state(mgr_ipc);

            /* Exercise demo Vault & Sign-In IPC transitions directly */
            bool demo_ipc_ok =
                mzt_ipc_ext_vault_select_backend(mgr_ipc, "passphrase") &&
                strcmp(mst->ext_vault.backend, "passphrase") == 0 &&
                !mst->ext_vault.unlocked &&
                mzt_ipc_ext_vault_open(mgr_ipc, true, "demo-vault-pass") &&
                mst->ext_vault.unlocked && mst->ext_vault.exists &&
                mzt_ipc_ext_vault_lock(mgr_ipc) && !mst->ext_vault.unlocked &&
                mzt_ipc_ext_vault_select_backend(mgr_ipc, "memory") && !mst->ext_vault.persistent &&
                mzt_ipc_ext_signin_begin(mgr_ipc, "example.service", "default", 1, NULL) &&
                mst->ext_signin.active &&
                strcmp(mst->ext_signin.stage, "device_code") == 0 &&
                mst->ext_signin.user_code[0] != '\0' &&
                mzt_ipc_ext_signin_launch(mgr_ipc, "example.service", mst->ext_signin.owner, mst->ext_signin.ticket);
            char launch_url[256] = "";
            mzt_ipc_ext_signin_take_launch_url(mgr_ipc, launch_url, sizeof(launch_url));
            demo_ipc_ok = demo_ipc_ok && (launch_url[0] != '\0') &&
                          mzt_ipc_ext_signin_cancel(mgr_ipc, "example.service", mst->ext_signin.owner) &&
                          !mst->ext_signin.active &&
                          mzt_ipc_ext_set_online_checks(mgr_ipc, false) && !mst->ext_online_checks &&
                          mzt_ipc_ext_set_online_checks(mgr_ipc, true) && mst->ext_online_checks;

            /* Build full Extensions Manager + Vault + Sign-In sheet frame */
            syn_mgr->conn = MZT_CONN_CONNECTED;
            syn_mgr->extensions_loaded = true;
            syn_mgr->ext_online_checks = true;
            syn_mgr->ext_storage_ready = true;
            syn_mgr->extensions = exts;
            syn_mgr->extension_count = 2U;
            syn_mgr->extension_cap = 2U;

            cat_copy(exts[0].id, sizeof(exts[0].id), "example.service");
            cat_copy(exts[0].name, sizeof(exts[0].name), "Example Service");
            cat_copy(exts[0].version, sizeof(exts[0].version), "0.4.0");
            cat_copy(exts[0].latest_version, sizeof(exts[0].latest_version), "0.4.1");
            cat_copy(exts[0].state, sizeof(exts[0].state), "needs-sign-in");
            exts[0].enabled = true;
            exts[0].can_invoke_actions = true;
            exts[0].has_can_invoke_actions = true;
            exts[0].has_catalogue = true;
            exts[0].update_available = true;
            exts[0].auto_update = true;
            cat_copy(conns[0].connection, sizeof(conns[0].connection), "primary");
            cat_copy(conns[0].account_label, sizeof(conns[0].account_label), "Studio Account");
            conns[0].generation = 1;
            conns[0].connected = true;
            exts[0].connections = conns;
            exts[0].connection_count = 1;
            exts[0].connection_cap = 1;

            cat_copy(exts[1].id, sizeof(exts[1].id), "example.alt");
            cat_copy(exts[1].name, sizeof(exts[1].name), "Example Alt");
            cat_copy(exts[1].version, sizeof(exts[1].version), "0.1.0");
            cat_copy(exts[1].state, sizeof(exts[1].state), "disabled");
            exts[1].enabled = false;
            exts[1].has_can_invoke_actions = true;

            cat_copy(syn_mgr->ext_vault.backend, sizeof(syn_mgr->ext_vault.backend), "passphrase");
            cat_copy(syn_mgr->ext_vault.state, sizeof(syn_mgr->ext_vault.state), "locked");
            cat_copy(syn_mgr->ext_vault.description, sizeof(syn_mgr->ext_vault.description), "The passphrase vault is locked.");
            syn_mgr->ext_vault.persistent = true;
            syn_mgr->ext_vault.exists = true;
            syn_mgr->ext_vault.unlocked = false;
            syn_mgr->ext_vault.loaded = true;

            syn_mgr->ext_signin.active = true;
            syn_mgr->ext_signin.can_launch = true;
            cat_copy(syn_mgr->ext_signin.extension_id, sizeof(syn_mgr->ext_signin.extension_id), "example.service");
            cat_copy(syn_mgr->ext_signin.stage, sizeof(syn_mgr->ext_signin.stage), "device_code");
            cat_copy(syn_mgr->ext_signin.title, sizeof(syn_mgr->ext_signin.title), "Sign in to Example Service");
            cat_copy(syn_mgr->ext_signin.message, sizeof(syn_mgr->ext_signin.message), "Enter this code in your browser.");
            cat_copy(syn_mgr->ext_signin.user_code, sizeof(syn_mgr->ext_signin.user_code), "WXYZ-1234");
            cat_copy(syn_mgr->ext_signin.verification_uri, sizeof(syn_mgr->ext_signin.verification_uri),
                     "https://example.invalid/device");

            mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, NULL);
            ui->ext_mgr_selected = 0;
            bool sh_build_ok = mzt_ui_build_frame(ui, width, height, syn_mgr, rnd, &uf) &&
                               mzt_renderer_draw(rnd, &uf, false, true) &&
                               ui->has_sheet_gframe &&
                               !buf_contains_bytes(ui->text_arena, ui->text_used, "\xE2\x80\x94");
            mzt_ui_post_draw_scrub(ui);

            gishur_box b_vc = {0}, b_vt = {0}, b_vu = {0}, b_pw = {0};
            bool sh_nodes_ok = mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_COMBO, &b_vc) &&
                               mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_TOGGLE, &b_vt);
            bool saw_manage = false, saw_copy = false, saw_launch = false, saw_conn_rm = false;
            gishur_box b_mgr = {0};
            for (int mi = 0; mi < ui->ext_mgr_hit_count; ++mi) {
                if (ui->ext_mgr_hits[mi].kind == MZT_MGR_HIT_MANAGE_BTN) {
                    saw_manage = true;
                    b_mgr = ui->ext_mgr_hits[mi].rect;
                }
                if (ui->ext_mgr_hits[mi].kind == MZT_MGR_HIT_SIGNIN_COPY) saw_copy = true;
                if (ui->ext_mgr_hits[mi].kind == MZT_MGR_HIT_SIGNIN_LAUNCH) saw_launch = true;
                if (ui->ext_mgr_hits[mi].kind == MZT_MGR_HIT_CONN_REMOVE) saw_conn_rm = true;
            }

            /* Click Manage v -> verify Enable/Disable + Sign in + named active-connection Remove items, then Esc dismisses menu only */
            bool saw_toggle = false, saw_signin = false, saw_named_rm = false;
            if (saw_manage) {
                send_mouse_btn_ev(ui, mgr_ipc, true, SDL_BUTTON_LEFT, b_mgr.x + 8.0f, b_mgr.y + 8.0f, 1);
                if (ui->ext_mgr_manage_open && mzt_ui_build_frame(ui, width, height, syn_mgr, rnd, &uf)) {
                    for (int mi = 0; mi < ui->ext_mgr_hit_count; ++mi) {
                        if (ui->ext_mgr_hits[mi].kind == MZT_MGR_HIT_MANAGE_ITEM) {
                            if (ui->ext_mgr_hits[mi].aux_index == 0) saw_signin = true;
                            if (ui->ext_mgr_hits[mi].aux_index == 2) saw_toggle = true;
                            if (ui->ext_mgr_hits[mi].aux_index >= 100) saw_named_rm = true;
                        }
                    }
                    if (!buf_contains_bytes(ui->text_arena, ui->text_used, "Remove connection: Studio Account")) {
                        saw_named_rm = false;
                    }
                    mzt_ui_post_draw_scrub(ui);
                }
                send_key_ev(ui, mgr_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                if (ui->ext_mgr_manage_open || ui->active_sheet != MZT_SHEET_AUTH) {
                    saw_toggle = false;
                }
            }

            /* Open Credential storage combo -> select Passphrase vault -> unlocks vault & scrubs secret */
            bool click_ok = false;
            if (sh_nodes_ok) {
                send_mouse_btn_ev(ui, mgr_ipc, true, SDL_BUTTON_LEFT, b_vc.x + 8.0f, b_vc.y + 8.0f, 1);
                if (ui->ext_mgr_storage_open && mzt_ui_build_frame(ui, width, height, syn_mgr, rnd, &uf)) {
                    for (int mi = 0; mi < ui->ext_mgr_hit_count; ++mi) {
                        if (ui->ext_mgr_hits[mi].kind == MZT_MGR_HIT_STORAGE_ITEM && ui->ext_mgr_hits[mi].aux_index == 2) {
                            gishur_box sr = ui->ext_mgr_hits[mi].rect;
                            send_mouse_btn_ev(ui, mgr_ipc, true, SDL_BUTTON_LEFT, sr.x + 8.0f, sr.y + 8.0f, 1);
                            break;
                        }
                    }
                    mzt_ui_post_draw_scrub(ui);
                }
                if (ui->ext_mgr_vault_expanded && mzt_ui_build_frame(ui, width, height, syn_mgr, rnd, &uf) &&
                    mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_UNLOCK, &b_vu) &&
                    mzt_find_box(&ui->last_sheet_gframe, ID_SH_PW_FIELD, &b_pw)) {
                    mzt_ui_post_draw_scrub(ui);
                    send_mouse_btn_ev(ui, mgr_ipc, true, SDL_BUTTON_LEFT, b_pw.x + 8.0f, b_pw.y + 8.0f, 1);
                    send_text_ev(ui, mgr_ipc, "vault-secret-7788");
                    send_mouse_btn_ev(ui, mgr_ipc, true, SDL_BUTTON_LEFT, b_vu.x + 8.0f, b_vu.y + 8.0f, 1);
                    bool unlocked_scrubbed = mst->ext_vault.unlocked && mzt_backing_buffer_is_zeroed(ui);

                    /* Type another secret and press Esc -> sheet closes & backing buffer zeroed */
                    send_mouse_btn_ev(ui, mgr_ipc, true, SDL_BUTTON_LEFT, b_pw.x + 8.0f, b_pw.y + 8.0f, 1);
                    send_text_ev(ui, mgr_ipc, "close-secret-9900");
                    send_key_ev(ui, mgr_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                    bool closed_scrubbed = (ui->active_sheet == MZT_SHEET_NONE) && mzt_backing_buffer_is_zeroed(ui);
                    click_ok = unlocked_scrubbed && closed_scrubbed;
                }
            }

            mgr_ok = demo_ipc_ok && sh_build_ok && sh_nodes_ok &&
                     saw_toggle && saw_signin && saw_named_rm && saw_copy && saw_launch && saw_conn_rm && click_ok;
        }
        mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        free(conns);
        free(exts);
        free(syn_mgr);
        mzt_ipc_destroy(mgr_ipc);
        if (!mgr_ok) {
            fprintf(stderr, "smoke-layout: ext_manager_vault_signin_ok failed\n");
            return false;
        }
    }

    /* 26. Slice 5: Real Scrobblers view + IPC wiring + protected password scrubbing */
    {
        bool scrob_ok = false;
        mzt_ipc *sc_ipc = mzt_ipc_create();
        if (sc_ipc != NULL) {
            mzt_ipc_load_demo_fixture(sc_ipc);
            const mzt_ipc_state *sst = mzt_ipc_get_state(sc_ipc);
            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
            ui->history_subtab = 1;

            bool frame_ok = mzt_ui_build_frame(ui, width, height, sst, rnd, &uf) &&
                            mzt_renderer_draw(rnd, &uf, false, true);
            bool has_real_dests = buf_contains_bytes(ui->text_arena, ui->text_used, "ListenBrainz") &&
                                  buf_contains_bytes(ui->text_arena, ui->text_used, "Koito") &&
                                  buf_contains_bytes(ui->text_arena, ui->text_used, "Last.fm") &&
                                  buf_contains_bytes(ui->text_arena, ui->text_used, "Authenticated as listener");
            bool no_fake_demo = !buf_contains_bytes(ui->text_arena, ui->text_used, "Connected as demo");
            bool no_emdash = !buf_contains_bytes(ui->text_arena, ui->text_used, "\xE2\x80\x94");
            mzt_ui_post_draw_scrub(ui);

            gishur_box b_tog = {0}, b_test = {0}, b_bf_go = {0}, b_bf_can = {0}, b_add = {0};
            bool has_tog = false, has_test = false, has_bf_go = false, has_bf_can = false, has_add = false;
            for (int hi = 0; hi < ui->hist_hit_count; ++hi) {
                const mzt_hist_hit *hh = &ui->hist_hits[hi];
                if (hh->kind == MZT_HHIT_SCROB_TOGGLE && hh->index == 0) { b_tog = hh->rect; has_tog = true; }
                else if (hh->kind == MZT_HHIT_SCROB_TEST && hh->index == 0) { b_test = hh->rect; has_test = true; }
                else if (hh->kind == MZT_HHIT_BF_START) { b_bf_go = hh->rect; has_bf_go = true; }
                else if (hh->kind == MZT_HHIT_BF_CANCEL) { b_bf_can = hh->rect; has_bf_can = true; }
                else if (hh->kind == MZT_HHIT_SCROB_ADD) { b_add = hh->rect; has_add = true; }
            }
            bool boxes_ok = has_tog && has_test && has_bf_go && !has_bf_can && has_add;

            bool toggle_ok = false, test_ok = false, backfill_ok = false, creds_scrub_ok = false;
            if (boxes_ok && sst->scrobbler_count >= 1U) {
                bool before_en = sst->scrobblers[0].enabled;
                send_mouse_btn_ev(ui, sc_ipc, true, SDL_BUTTON_LEFT, b_tog.x + 8.0f, b_tog.y + 8.0f, 1);
                toggle_ok = (sst->scrobblers[0].enabled != before_en);

                send_mouse_btn_ev(ui, sc_ipc, true, SDL_BUTTON_LEFT, b_test.x + 8.0f, b_test.y + 8.0f, 1);
                test_ok = (sst->scrobbler_notice[0] != '\0');

                send_mouse_btn_ev(ui, sc_ipc, true, SDL_BUTTON_LEFT, b_bf_go.x + 8.0f, b_bf_go.y + 8.0f, 1);
                bool bf_started = sst->scrobbler_backfill.running && sst->backfill_running && mzt_ipc_has_active_job(sst);
                bool bf_frame = mzt_ui_build_frame(ui, width, height, sst, rnd, &uf);
                gishur_box b_stat = {0};
                bool bf_bar = bf_frame && mzt_find_box(&ui->last_gframe, ID_STATUS_BAR, &b_stat);
                has_bf_can = false;
                for (int hi = 0; hi < ui->hist_hit_count; ++hi) {
                    if (ui->hist_hits[hi].kind == MZT_HHIT_BF_CANCEL) { b_bf_can = ui->hist_hits[hi].rect; has_bf_can = true; break; }
                }
                if (has_bf_can) {
                    send_mouse_btn_ev(ui, sc_ipc, true, SDL_BUTTON_LEFT, b_bf_can.x + 8.0f, b_bf_can.y + 8.0f, 1);
                }
                bool bf_cancelled = has_bf_can && !sst->scrobbler_backfill.running && !sst->backfill_running;
                backfill_ok = bf_started && bf_bar && bf_cancelled;

                /* Open MZT_DLG_SCROBBLE_CREDS via Add server... button, type secret, test copy block + Esc scrub */
                (void)mzt_ui_build_frame(ui, width, height, sst, rnd, &uf);
                for (int hi = 0; hi < ui->hist_hit_count; ++hi) {
                    if (ui->hist_hits[hi].kind == MZT_HHIT_SCROB_ADD) { b_add = ui->hist_hits[hi].rect; break; }
                }
                send_mouse_btn_ev(ui, sc_ipc, true, SDL_BUTTON_LEFT, b_add.x + 8.0f, b_add.y + 8.0f, 1);
                bool opened_creds = (ui->dlg.active == MZT_DLG_SCROBBLE_CREDS) && mzt_has_any_overlay(ui);
                (void)mzt_ui_build_frame(ui, width, height, sst, rnd, &uf);
                gishur_box pw_rect = {0};
                bool found_pw = false;
                for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                    if (ui->dlg.hits[hi].kind == MZT_DHIT_PW_INPUT) {
                        pw_rect = ui->dlg.hits[hi].rect;
                        found_pw = true;
                        break;
                    }
                }
                if (opened_creds && found_pw) {
                    send_mouse_btn_ev(ui, sc_ipc, true, SDL_BUTTON_LEFT, pw_rect.x + 8.0f, pw_rect.y + 8.0f, 1);
                    send_text_ev(ui, sc_ipc, "scrob-secret-4242");
                    bool has_sec = !mzt_dialogs_secret_is_zeroed(ui);
                    uint32_t blk_before = ui->dlg.scrob_clipboard_blocked;
                    send_key_ev(ui, sc_ipc, SDLK_C, SDL_KMOD_CTRL);
                    bool copy_blocked = (ui->dlg.scrob_clipboard_blocked > blk_before);
                    send_key_ev(ui, sc_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                    bool esc_scrubbed = (ui->dlg.active == MZT_DLG_NONE) && mzt_dialogs_secret_is_zeroed(ui);
                    creds_scrub_ok = has_sec && copy_blocked && esc_scrubbed;
                    if (!creds_scrub_ok) {
                        fprintf(stderr, "smoke-layout: creds detail: has_sec=%d copy_blocked=%d esc_scrubbed=%d pw_foc=%d\n",
                                (int)has_sec, (int)copy_blocked, (int)esc_scrubbed, (int)ui->dlg.scrob_token_pw.focused);
                    }
                } else {
                    fprintf(stderr, "smoke-layout: creds pre: opened=%d found_pw=%d active=%d hits=%d\n",
                            (int)opened_creds, (int)found_pw, (int)ui->dlg.active, ui->dlg.hit_count);
                }
            }
            scrob_ok = frame_ok && has_real_dests && no_fake_demo && no_emdash &&
                       boxes_ok && toggle_ok && test_ok && backfill_ok && creds_scrub_ok;
            if (!scrob_ok) {
                fprintf(stderr,
                        "smoke-layout: real_scrobblers_ok detail: frame=%d dests=%d no_fake=%d no_em=%d boxes=%d tog=%d test=%d bf=%d creds=%d\n",
                        (int)frame_ok, (int)has_real_dests, (int)no_fake_demo, (int)no_emdash,
                        (int)boxes_ok, (int)toggle_ok, (int)test_ok, (int)backfill_ok, (int)creds_scrub_ok);
            }
            mzt_ipc_destroy(sc_ipc);
        }
        mzt_dialogs_close(ui, NULL);
        if (!scrob_ok) {
            fprintf(stderr, "smoke-layout: real_scrobblers_ok failed\n");
            return false;
        }
    }

    /* 27. Slice 5: Full Qt Dialog Parity (all 20 dialogs open, frame bounds/overlap/overlay guard, interactive checks, Esc close) */
    {
        bool dialogs_ok = true;
        mzt_ipc *dlg_ipc = mzt_ipc_create();
        if (dlg_ipc == NULL) {
            dialogs_ok = false;
        } else {
            mzt_ipc_load_demo_fixture(dlg_ipc);
            const mzt_ipc_state *dst = mzt_ipc_get_state(dlg_ipc);
            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);

            for (int did = (int)MZT_DLG_SOURCE_DIRS; did < (int)MZT_DLG_COUNT; ++did) {
                mzt_dialog_id d_id = (mzt_dialog_id)did;
                mzt_dialogs_open(ui, d_id, dlg_ipc, NULL);
                if (ui->dlg.active != d_id || !mzt_has_any_overlay(ui)) {
                    fprintf(stderr, "smoke-layout: dialog %d failed to open or guard overlay\n", did);
                    dialogs_ok = false;
                    break;
                }
                bool built = mzt_ui_build_frame(ui, width, height, dst, rnd, &uf) &&
                             mzt_renderer_draw(rnd, &uf, false, true);
                bool has_title = buf_contains_bytes(ui->text_arena, ui->text_used, mzt_dialog_title(d_id));
                bool no_em = !buf_contains_bytes(ui->text_arena, ui->text_used, "\xE2\x80\x94");
                mzt_ui_post_draw_scrub(ui);

                const gishur_box cr = ui->dlg.card_rect;
                const gishur_box br = ui->dlg.body_rect;
                bool bounds_ok = cr.x >= -0.5f && cr.y >= -0.5f &&
                                 (cr.x + cr.width) <= (float)width + 0.5f &&
                                 (cr.y + cr.height) <= (float)height + 0.5f &&
                                 br.x >= cr.x - 0.5f && br.y >= cr.y + 40.0f &&
                                 (br.y + br.height) <= (cr.y + cr.height - 40.0f);
                /* Verify no hit rect overflows outside card_rect */
                bool hits_ok = ui->dlg.hit_count > 0;
                for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                    const gishur_box hr = ui->dlg.hits[hi].rect;
                    if (hr.x < cr.x - 1.0f || hr.y < cr.y - 1.0f ||
                        (hr.x + hr.width) > (cr.x + cr.width) + 1.0f ||
                        (hr.y + hr.height) > (cr.y + cr.height) + 1.0f) {
                        hits_ok = false;
                        break;
                    }
                }
                if (!built || !has_title || !no_em || !bounds_ok || !hits_ok) {
                    fprintf(stderr, "smoke-layout: dialog %d ('%s') geometry/render failed (built=%d title=%d em=%d bounds=%d hits=%d)\n",
                            did, mzt_dialog_title(d_id), built, has_title, no_em, bounds_ok, hits_ok);
                    dialogs_ok = false;
                    break;
                }

                /* Targeted interactive checks across key dialogs */
                if (d_id == MZT_DLG_TRACK_PROPERTIES) {
                    if (!dst->properties_details.loaded) { dialogs_ok = false; break; }
                    if (ui->dlg.max_scroll > 0.0) {
                        ui->dlg.scroll_y = ui->dlg.max_scroll;
                        (void)mzt_ui_build_frame(ui, width, height, dst, rnd, &uf);
                    }
                    bool prev_nr = dst->properties_details.never_radio;
                    /* Toggle 'Never play on radio' switch (second toggle in Track Properties) */
                    int t_seen = 0;
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_TOGGLE) {
                            if (t_seen == 1) {
                                gishur_box r = ui->dlg.hits[hi].rect;
                                send_mouse_btn_ev(ui, dlg_ipc, true, SDL_BUTTON_LEFT, r.x + 8.0f, r.y + 8.0f, 1);
                                break;
                            }
                            t_seen++;
                        }
                    }
                    if (dst->properties_details.never_radio == prev_nr) {
                        fprintf(stderr, "smoke-layout: Track Properties flag toggle failed\n");
                        dialogs_ok = false; break;
                    }
                } else if (d_id == MZT_DLG_STOP_AFTER) {
                    /* Picking Condition must NOT arm before OK; Cancel discards; OK commits including Minutes */
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_COMBO) {
                            gishur_box r = ui->dlg.hits[hi].rect;
                            send_mouse_btn_ev(ui, dlg_ipc, true, SDL_BUTTON_LEFT, r.x + 10.0f, r.y + 10.0f, 1);
                            break;
                        }
                    }
                    if (ui->dlg.combo.open && mzt_ui_build_frame(ui, width, height, dst, rnd, &uf)) {
                        gishur_box pr = ui->dlg.combo.rect;
                        /* Off is absent while disarmed. */
                        send_mouse_btn_ev(ui, dlg_ipc, true, SDL_BUTTON_LEFT, pr.x + 12.0f, pr.y + 4.0f + 2.0f * 26.0f + 12.0f, 1);
                        mzt_ui_post_draw_scrub(ui);
                    }
                    if (dst->stop_after_active || ui->dlg.stop_after_mode_idx != 3) {
                        fprintf(stderr, "smoke-layout: Stop After mode pick committed before OK (active=%d idx=%d)\n",
                                dst->stop_after_active ? 1 : 0, ui->dlg.stop_after_mode_idx);
                        dialogs_ok = false; break;
                    }
                    /* Cancel via Esc must leave stop-after unarmed */
                    send_key_ev(ui, dlg_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                    if (dst->stop_after_active) {
                        fprintf(stderr, "smoke-layout: Stop After Cancel left player armed\n");
                        dialogs_ok = false; break;
                    }
                    /* Reopen, pick Minutes, press OK -> commits minutes mode with positive remaining_ms */
                    mzt_dialogs_open(ui, MZT_DLG_STOP_AFTER, dlg_ipc, NULL);
                    (void)mzt_ui_build_frame(ui, width, height, dst, rnd, &uf);
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_COMBO) {
                            gishur_box r = ui->dlg.hits[hi].rect;
                            send_mouse_btn_ev(ui, dlg_ipc, true, SDL_BUTTON_LEFT, r.x + 10.0f, r.y + 10.0f, 1);
                            break;
                        }
                    }
                    if (ui->dlg.combo.open && mzt_ui_build_frame(ui, width, height, dst, rnd, &uf)) {
                        gishur_box pr = ui->dlg.combo.rect;
                        send_mouse_btn_ev(ui, dlg_ipc, true, SDL_BUTTON_LEFT, pr.x + 12.0f, pr.y + 4.0f + 2.0f * 26.0f + 12.0f, 1);
                        mzt_ui_post_draw_scrub(ui);
                    }
                    send_key_ev(ui, dlg_ipc, SDLK_A, SDL_KMOD_CTRL);
                    send_text_ev(ui, dlg_ipc, "7");
                    (void)mzt_ui_build_frame(ui, width, height, dst, rnd, &uf);
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN && ui->dlg.hits[hi].rect.y >= br.y + br.height) {
                            gishur_box okb = ui->dlg.hits[hi].rect;
                            send_mouse_btn_ev(ui, dlg_ipc, true, SDL_BUTTON_LEFT, okb.x + 8.0f, okb.y + 8.0f, 1);
                            break;
                        }
                    }
                    if (!dst->stop_after_active || strcasecmp(dst->stop_after_mode, "minutes") != 0 ||
                        dst->stop_after_remaining_ms != 420000) {
                        fprintf(stderr, "smoke-layout: Stop After Minutes OK failed (active=%d mode=%s ms=%lld)\n",
                                dst->stop_after_active ? 1 : 0, dst->stop_after_mode, (long long)dst->stop_after_remaining_ms);
                        dialogs_ok = false; break;
                    }
                    if (!smoke_stop_after(ui, dlg_ipc)) {
                        fprintf(stderr, "smoke-layout: Stop After presets, cancellation or numeric editing failed\n");
                        dialogs_ok = false; break;
                    }
                    /* Reopen for generic Esc close check at loop tail */
                    mzt_dialogs_open(ui, MZT_DLG_STOP_AFTER, dlg_ipc, NULL);
                    (void)mzt_ui_build_frame(ui, width, height, dst, rnd, &uf);
                } else if (d_id == MZT_DLG_PANEL_ORDER) {
                    int p0_before = ui->layout.panel_order[0];
                    int p1_before = ui->layout.panel_order[1];
                    if (!smoke_click_dialog_text(ui, dlg_ipc, &uf, "Move down") ||
                        ui->layout.panel_order[0] != p1_before || ui->layout.panel_order[1] != p0_before) {
                        fprintf(stderr, "smoke-layout: Panel Order live move failed\n");
                        dialogs_ok = false; break;
                    }
                    send_key_ev(ui, dlg_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                    mzt_dialogs_open(ui, MZT_DLG_PANEL_ORDER, dlg_ipc, NULL);
                    if (!mzt_ui_build_frame(ui, width, height, dst, rnd, &uf) ||
                        ui->layout.panel_order[0] != p1_before || ui->layout.panel_order[1] != p0_before ||
                        !smoke_click_dialog_text(ui, dlg_ipc, &uf, "Reset") ||
                        ui->layout.panel_order[0] != 0 || ui->layout.panel_order[1] != 1) {
                        fprintf(stderr, "smoke-layout: Panel Order live reset failed\n");
                        dialogs_ok = false; break;
                    }
                } else if (d_id == MZT_DLG_COLUMN_OPTIONS) {
                    float w0_before = ui->layout.track_cols.cols[0].baseline_width;
                    /* Active body buttons: Move down (0), - (1), + (2) */
                    int b_seen = 0;
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN &&
                            ui->dlg.hits[hi].rect.y < br.y + br.height) {
                            if (b_seen == 2) {
                                gishur_box r = ui->dlg.hits[hi].rect;
                                send_mouse_btn_ev(ui, dlg_ipc, true, SDL_BUTTON_LEFT, r.x + 8.0f, r.y + 8.0f, 1);
                                break;
                            }
                            b_seen++;
                        }
                    }
                    if (ui->layout.track_cols.cols[0].baseline_width <= w0_before) {
                        fprintf(stderr, "smoke-layout: Column Options width adjust failed\n");
                        dialogs_ok = false; break;
                    }
                    /* Click footer Reset defaults button */
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN &&
                            ui->dlg.hits[hi].rect.y >= br.y + br.height) {
                            gishur_box rst = ui->dlg.hits[hi].rect;
                            send_mouse_btn_ev(ui, dlg_ipc, true, SDL_BUTTON_LEFT, rst.x + 8.0f, rst.y + 8.0f, 1);
                            break;
                        }
                    }
                } else if (d_id == MZT_DLG_KEYBINDINGS) {
                    /* Click contextual 'Add key' button (74px wide in chip bar at bottom of body) */
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN &&
                            ui->dlg.hits[hi].rect.y >= br.y + br.height - 40.0f &&
                            ui->dlg.hits[hi].rect.y < br.y + br.height &&
                            fabsf(ui->dlg.hits[hi].rect.width - 74.0f) < 1.0f) {
                            gishur_box r = ui->dlg.hits[hi].rect;
                            send_mouse_btn_ev(ui, dlg_ipc, true, SDL_BUTTON_LEFT, r.x + 8.0f, r.y + 8.0f, 1);
                            break;
                        }
                    }
                    bool cap_ok = (ui->dlg.kb_capturing && ui->dlg.rebinding_idx == 0);
                    mzt_keybinds saved_bindings = ui->kb;
                    bool was_demo = ui->demo_mode;
                    mzt_ui_set_demo_mode(ui, true);
                    send_key_ev(ui, dlg_ipc, SDLK_9, SDL_KMOD_ALT);
                    bool bound_ok = (!ui->dlg.kb_capturing && ui->dlg.rebinding_idx == -1) &&
                                    mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue") &&
                                    smoke_kb_edits(ui, dlg_ipc, rnd);
                    ui->kb = saved_bindings;
                    mzt_ui_set_demo_mode(ui, was_demo);
                    if (!cap_ok || !bound_ok) {
                        fprintf(stderr, "smoke-layout: Keybindings rebind failed (cap=%d bound=%d)\n", cap_ok, bound_ok);
                        dialogs_ok = false; break;
                    }
                } else if (d_id == MZT_DLG_SEMANTIC_SEARCH) {
                    send_text_ev(ui, dlg_ipc, "warm late night jazz");
                    send_key_ev(ui, dlg_ipc, SDLK_RETURN, SDL_KMOD_NONE);
                    if (dst->semantic.result_count == 0U) {
                        fprintf(stderr, "smoke-layout: Semantic Search query returned 0 results\n");
                        dialogs_ok = false; break;
                    }
                }

                /* Esc closes cleanly and clears overlay guard */
                send_key_ev(ui, dlg_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                if (ui->dlg.active != MZT_DLG_NONE || mzt_has_any_overlay(ui)) {
                    fprintf(stderr, "smoke-layout: dialog %d failed to close on Esc\n", did);
                    dialogs_ok = false;
                    break;
                }
            }
            mzt_dialogs_close(ui, NULL);
            mzt_ipc_destroy(dlg_ipc);
        }
        mzt_dialogs_close(ui, NULL);
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        if (!dialogs_ok) {
            fprintf(stderr, "smoke-layout: qt_dialogs_parity_ok failed\n");
            return false;
        }
    }

    /* 27b. R5 modal repair regression suite (all 12 review findings) */
    {
        bool r5_ok = true;
        mzt_ipc *r5_ipc = mzt_ipc_create();
        if (r5_ipc == NULL) {
            r5_ok = false;
        } else {
            mzt_ipc_load_demo_fixture(r5_ipc);
            const mzt_ipc_state *rst = mzt_ipc_get_state(r5_ipc);

            /* (1) Empty Extensions manager exposes Install... and opens + focuses installer */
            mzt_ipc_state *empty_ext = (mzt_ipc_state *)calloc(1U, sizeof(*empty_ext));
            if (empty_ext == NULL) {
                r5_ok = false;
            } else {
                *empty_ext = *rst;
                empty_ext->extension_count = 0U;
                empty_ext->extensions = NULL;
                mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, NULL);
                (void)mzt_ui_build_frame(ui, width, height, empty_ext, rnd, &uf);
                gishur_box b_ins = {0};
                bool found_ins = false;
                for (int mi = 0; mi < ui->ext_mgr_hit_count; ++mi) {
                    if (ui->ext_mgr_hits[mi].kind == MZT_MGR_HIT_INSTALL_OPEN) {
                        b_ins = ui->ext_mgr_hits[mi].rect;
                        found_ins = true;
                        break;
                    }
                }
                if (!found_ins) {
                    fprintf(stderr, "smoke-layout: r5(1) empty Extensions missing Install button\n");
                    r5_ok = false;
                } else {
                    /* Also verify compact 640x440 empty state exposes Install... */
                    (void)mzt_ui_build_frame(ui, 640, 440, empty_ext, rnd, &uf);
                    bool found_ins_compact = false;
                    for (int mi = 0; mi < ui->ext_mgr_hit_count; ++mi) {
                        if (ui->ext_mgr_hits[mi].kind == MZT_MGR_HIT_INSTALL_OPEN) {
                            found_ins_compact = true;
                            break;
                        }
                    }
                    if (!found_ins_compact) {
                        fprintf(stderr, "smoke-layout: r5(1) empty Extensions missing Install button at 640x440\n");
                        r5_ok = false;
                    }
                    (void)mzt_ui_build_frame(ui, width, height, empty_ext, rnd, &uf);
                    send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_ins.x + 8.0f, b_ins.y + 8.0f, 1);
                    if (!ui->ext_mgr_install_open || !ui->ext_install_input.focused) {
                        fprintf(stderr, "smoke-layout: r5(1) empty Install click did not open/focus installer\n");
                        r5_ok = false;
                    }
                }

                /* (4) Hidden extension installer Cancel blurs, wipes undo stack, blocks Ctrl+Z + Enter */
                if (r5_ok) {
                    send_text_ev(ui, r5_ipc, "/tmp/demo-ext.tar.gz");
                    (void)mzt_ui_build_frame(ui, width, height, empty_ext, rnd, &uf);
                    gishur_box b_can = {0};
                    if (!mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_INSTALL_CANCEL, &b_can)) {
                        fprintf(stderr, "smoke-layout: r5(4) missing installer Cancel button\n");
                        r5_ok = false;
                    } else {
                        send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_can.x + 8.0f, b_can.y + 8.0f, 1);
                        if (ui->ext_mgr_install_open || ui->ext_install_input.focused || ui->ext_install_input.len != 0U) {
                            fprintf(stderr, "smoke-layout: r5(4) Cancel left installer open/focused/non-empty\n");
                            r5_ok = false;
                        }
                        send_key_ev(ui, r5_ipc, SDLK_Z, SDL_KMOD_CTRL);
                        send_key_ev(ui, r5_ipc, SDLK_RETURN, SDL_KMOD_NONE);
                        if (ui->ext_install_input.len != 0U || strstr(ui->auth_notice, "Installing") != NULL) {
                            fprintf(stderr, "smoke-layout: r5(4) Ctrl+Z + Enter resurrected hidden installer\n");
                            r5_ok = false;
                        }
                    }
                }

                /* (3) Vault options collapse scrubs passphrase, resets reveal, blurs focus, hides cleartext */
                if (r5_ok) {
                    gishur_box b_vt = {0}, b_pw = {0}, b_rv = {0};
                    (void)mzt_ui_build_frame(ui, width, height, empty_ext, rnd, &uf);
                    if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_TOGGLE, &b_vt)) {
                        send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_vt.x + 8.0f, b_vt.y + 8.0f, 1);
                    }
                    (void)mzt_ui_build_frame(ui, width, height, empty_ext, rnd, &uf);
                    if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_PW_FIELD, &b_pw) &&
                        mzt_find_box(&ui->last_sheet_gframe, ID_SH_REVEAL_SW, &b_rv) &&
                        mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_TOGGLE, &b_vt)) {
                        send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_pw.x + 8.0f, b_pw.y + 8.0f, 1);
                        send_text_ev(ui, r5_ipc, "vault-collapse-canary-42");
                        send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_rv.x + 8.0f, b_rv.y + 8.0f, 1);
                        (void)mzt_ui_build_frame(ui, width, height, empty_ext, rnd, &uf);
                        mzt_ui_post_draw_scrub(ui);
                        /* Collapse Vault options ^ */
                        send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_vt.x + 8.0f, b_vt.y + 8.0f, 1);
                        (void)mzt_ui_build_frame(ui, width, height, empty_ext, rnd, &uf);
                        gishur_box b_pw_after = {0};
                        bool still_shown = mzt_find_box(&ui->last_sheet_gframe, ID_SH_PW_FIELD, &b_pw_after);
                        bool leaked = buf_contains_bytes(ui->text_arena, ui->text_used, "vault-collapse-canary-42");
                        mzt_ui_post_draw_scrub(ui);
                        if (ui->ext_mgr_vault_expanded || ui->auth_password.reveal || ui->auth_password.focused ||
                            !mzt_backing_buffer_is_zeroed(ui) || still_shown || leaked) {
                            fprintf(stderr, "smoke-layout: r5(3) Vault collapse failed (exp=%d rev=%d foc=%d zero=%d shown=%d leak=%d)\n",
                                    ui->ext_mgr_vault_expanded ? 1 : 0, ui->auth_password.reveal ? 1 : 0,
                                    ui->auth_password.focused ? 1 : 0, mzt_backing_buffer_is_zeroed(ui) ? 1 : 0,
                                    still_shown ? 1 : 0, leaked ? 1 : 0);
                            r5_ok = false;
                        }
                    } else {
                        fprintf(stderr, "smoke-layout: r5(3) Vault options failed to expand\n");
                        r5_ok = false;
                    }
                }
                mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
                free(empty_ext);
            }

            /* (5) Long combo list (32 shared endpoints at 1280x600) clamps, scrolls on wheel/keys, and clicks scrolled row */
            if (r5_ok) {
                mzt_ipc_state *syn_pb = (mzt_ipc_state *)calloc(1U, sizeof(*syn_pb));
                mzt_audio_device *devs = (mzt_audio_device *)calloc(36U, sizeof(*devs));
                if (syn_pb == NULL || devs == NULL) {
                    r5_ok = false;
                } else {
                    *syn_pb = *rst;
                    syn_pb->audio_profile.loaded = true;
                    syn_pb->audio_profile.exclusive_mode = false;
                    syn_pb->audio_profile.devices = devs;
                    syn_pb->audio_profile.device_count = 36U;
                    for (size_t di = 0U; di < 36U; ++di) {
                        snprintf(devs[di].id, sizeof(devs[di].id), di == 0U ? "default" : "ep-%02zu", di);
                        snprintf(devs[di].name, sizeof(devs[di].name), di == 0U ? "System default" : "USB DAC Endpoint %02zu", di);
                        devs[di].is_default = (di == 0U);
                        devs[di].is_direct = false;
                    }
                    mzt_dialogs_open(ui, MZT_DLG_PLAYBACK_PROFILE, r5_ipc, NULL);
                    (void)mzt_ui_build_frame(ui, 1280.0f, 600.0f, syn_pb, rnd, &uf);
                    /* Second combo in Playback Profile is Output (shared endpoint) */
                    int cseen = 0;
                    gishur_box c_ep = {0};
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_COMBO) {
                            if (cseen == 1) { c_ep = ui->dlg.hits[hi].rect; break; }
                            cseen++;
                        }
                    }
                    /* Open combo using syn_pb? dlg_open_combo reads ipc state; test with synthetic combo directly via ipc */
                    mzt_ipc_state *mut_st = (mzt_ipc_state *)rst;
                    mzt_audio_device *orig_devs = mut_st->audio_profile.devices;
                    size_t orig_cnt = mut_st->audio_profile.device_count;
                    mut_st->audio_profile.devices = devs;
                    mut_st->audio_profile.device_count = 36U;
                    send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, c_ep.x + 10.0f, c_ep.y + 10.0f, 1);
                    (void)mzt_ui_build_frame(ui, 1280.0f, 600.0f, syn_pb, rnd, &uf);
                    gishur_box pr = ui->dlg.combo.rect;
                    bool bounded = ui->dlg.combo.open && ui->dlg.combo.count == 36 &&
                                   pr.y >= 7.5f && (pr.y + pr.height) <= 592.5f &&
                                   ui->dlg.combo.max_scroll > 100.0;
                    /* Wheel scroll down inside popup */
                    double sc0 = ui->dlg.combo.scroll_y;
                    send_wheel_ev(ui, r5_ipc, pr.x + 20.0f, pr.y + 20.0f, 0.0f, -4.0f);
                    bool wheel_moved = ui->dlg.combo.scroll_y > sc0 + 1.0;
                    /* Keyboard End scrolls to bottom row */
                    send_key_ev(ui, r5_ipc, SDLK_END, SDL_KMOD_NONE);
                    bool end_scrolled = (ui->dlg.combo.hover_idx == 35) &&
                                        (ui->dlg.combo.scroll_y >= ui->dlg.combo.max_scroll - 1.0);
                    /* Click bottom visible row -> picks scrolled endpoint (NOT row 0..N!) */
                    send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, pr.x + 20.0f, pr.y + pr.height - 14.0f, 1);
                    bool picked_bottom = !ui->dlg.combo.open && strcmp(ui->dlg.audio_shared_endpoint, "ep-35") == 0;
                    mut_st->audio_profile.devices = orig_devs;
                    mut_st->audio_profile.device_count = orig_cnt;
                    mzt_dialogs_close(ui, NULL);
                    if (!bounded || !wheel_moved || !end_scrolled || !picked_bottom) {
                        fprintf(stderr, "smoke-layout: r5(5) combo scroll failed (bnd=%d whl=%d end=%d pick=%d ep='%s')\n",
                                bounded ? 1 : 0, wheel_moved ? 1 : 0, end_scrolled ? 1 : 0,
                                picked_bottom ? 1 : 0, ui->dlg.audio_shared_endpoint);
                        r5_ok = false;
                    }
                }
                free(devs);
                free(syn_pb);
            }

            /* (8) Playlist Import Match is dry-run and honors Exact only; Add writes playlist */
            if (r5_ok) {
                mzt_dialogs_open(ui, MZT_DLG_PLAYLIST_IMPORT, r5_ipc, NULL);
                (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                uint64_t rev0 = rst->playlists_push_rev;
                send_text_ev(ui, r5_ipc, "/music/test.m3u8");
                /* Click Match button (body btn) */
                gishur_box b_match = {0}, b_exact = {0}, b_add = {0};
                for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                    if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN && ui->dlg.hits[hi].rect.y < ui->dlg.body_rect.y + ui->dlg.body_rect.height) {
                        b_match = ui->dlg.hits[hi].rect;
                    } else if (ui->dlg.hits[hi].kind == MZT_DHIT_TOGGLE) {
                        b_exact = ui->dlg.hits[hi].rect;
                    } else if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN && ui->dlg.hits[hi].rect.y >= ui->dlg.body_rect.y + ui->dlg.body_rect.height) {
                        b_add = ui->dlg.hits[hi].rect;
                    }
                }
                send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_match.x + 8.0f, b_match.y + 8.0f, 1);
                bool dry_fuzzy_ok = rst->playlist_import.has_result && rst->playlist_import.dry_run &&
                                    !rst->playlist_import.exact_only && rst->playlist_import.imported_count == 2 &&
                                    rst->playlists_push_rev == rev0;
                /* Toggle Exact only -> must immediately invalidate stale fuzzy preview! */
                send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_exact.x + 8.0f, b_exact.y + 8.0f, 1);
                bool stale_cleared_ok = !rst->playlist_import.has_result;
                send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_match.x + 8.0f, b_match.y + 8.0f, 1);
                bool dry_exact_ok = rst->playlist_import.dry_run && rst->playlist_import.exact_only &&
                                    rst->playlist_import.imported_count == 1 && rst->playlists_push_rev == rev0;
                /* Editing input text must also clear stale preview */
                send_text_ev(ui, r5_ipc, "x");
                bool edit_cleared_ok = !rst->playlist_import.has_result;
                /* Restore path and re-run Add -> non-dry-run import */
                send_key_ev(ui, r5_ipc, SDLK_BACKSPACE, SDL_KMOD_NONE);
                send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, b_add.x + 8.0f, b_add.y + 8.0f, 1);
                bool add_ok = !rst->playlist_import.dry_run && rst->playlist_import.exact_only &&
                              rst->playlists_push_rev == rev0 + 1ULL;
                mzt_dialogs_close(ui, NULL);
                if (!dry_fuzzy_ok || !stale_cleared_ok || !dry_exact_ok || !edit_cleared_ok || !add_ok) {
                    fprintf(stderr, "smoke-layout: r5(8) Playlist Match/Add failed (fuzzy=%d stale=%d exact=%d edit=%d add=%d)\n",
                            dry_fuzzy_ok ? 1 : 0, stale_cleared_ok ? 1 : 0, dry_exact_ok ? 1 : 0,
                            edit_cleared_ok ? 1 : 0, add_ok ? 1 : 0);
                    r5_ok = false;
                }
            }

            /* Resume and queue retention changes survive close and reopen. */
            if (r5_ok) {
                mzt_dialogs_open(ui, MZT_DLG_PLAYBACK_RESUME, r5_ipc, NULL);
                (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                bool sp0 = rst->playback_resume.save_position;
                bool rs0 = rst->playback_resume.restore_state;
                const bool regular0 = rst->playback_resume.queue_unlimited[0];
                const bool radio0 = rst->playback_resume.queue_unlimited[1];
                /* Toggle playback and queue settings. */
                int t_cnt = 0;
                for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                    if (ui->dlg.hits[hi].kind == MZT_DHIT_TOGGLE) {
                        gishur_box tr = ui->dlg.hits[hi].rect;
                        send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, tr.x + 8.0f, tr.y + 8.0f, 1);
                        t_cnt++;
                    }
                }
                bool can_ok = t_cnt == 4 && ui->dlg.active == MZT_DLG_PLAYBACK_RESUME &&
                    rst->playback_resume.save_position != sp0 && rst->playback_resume.restore_state != rs0 &&
                    rst->playback_resume.queue_unlimited[0] != regular0 &&
                    rst->playback_resume.queue_unlimited[1] != radio0;
                send_key_ev(ui, r5_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                mzt_dialogs_open(ui, MZT_DLG_PLAYBACK_RESUME, r5_ipc, NULL);
                (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                send_key_ev(ui, r5_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                bool ok_saved = (rst->playback_resume.save_position == !sp0) && (rst->playback_resume.restore_state == !rs0) &&
                    rst->playback_resume.queue_unlimited[0] != regular0 && rst->playback_resume.queue_unlimited[1] != radio0;
                if (!can_ok || !ok_saved) {
                    fprintf(stderr, "smoke-layout: r5(9) Playback Resume persist failed (can=%d ok=%d)\n",
                            can_ok ? 1 : 0, ok_saved ? 1 : 0);
                    r5_ok = false;
                }
            }

            /* (10) Source Directories toggles mutate real root flags & Scan Selected scopes to selected root */
            if (r5_ok) {
                mzt_dialogs_open(ui, MZT_DLG_SOURCE_DIRS, r5_ipc, NULL);
                (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                if (rst->lib_root_count > 0U) {
                    bool sc0 = rst->lib_roots[0].scan_enabled;
                    bool lb0 = rst->lib_roots[0].library_enabled;
                    int t_idx = 0;
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_TOGGLE) {
                            gishur_box tr = ui->dlg.hits[hi].rect;
                            send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, tr.x + 8.0f, tr.y + 8.0f, 1);
                            t_idx++;
                            if (t_idx == 2) break;
                        }
                    }
                    bool flags_ok = (rst->lib_roots[0].scan_enabled == !sc0) &&
                                    (rst->lib_roots[0].library_enabled == !lb0);
                    /* Footer buttons: Add(0), Remove(1), Scan Selected(2) */
                    int fb = 0;
                    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                        if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN &&
                            ui->dlg.hits[hi].rect.y >= ui->dlg.body_rect.y + ui->dlg.body_rect.height) {
                            if (fb == 2) {
                                gishur_box sb = ui->dlg.hits[hi].rect;
                                send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, sb.x + 8.0f, sb.y + 8.0f, 1);
                                break;
                            }
                            fb++;
                        }
                    }
                    bool scan_scoped = rst->scan_running && strstr(rst->scan_text, rst->lib_roots[0].path) != NULL;
                    if (!flags_ok || !scan_scoped) {
                        fprintf(stderr, "smoke-layout: r5(10) Source Dirs failed (flags=%d scoped=%d txt='%s')\n",
                                flags_ok ? 1 : 0, scan_scoped ? 1 : 0, rst->scan_text);
                        r5_ok = false;
                    }
                    /* Verify paused fill state shows Resume Fill + Discard Pending with zero em-dashes. */
                    if (r5_ok) {
                        mzt_ipc_state paused_st = *rst;
                        paused_st.scan_running = false;
                        paused_st.scan_fill_paused = true;
                        paused_st.scan_pending_fill_count = 42;
                        (void)mzt_ui_build_frame(ui, width, height, &paused_st, rnd, &uf);
                        bool has_paused_txt = smoke_frame_has_text(&uf, 0U, "Metadata fill paused (42 tracks remaining)");
                        bool has_resume_btn = smoke_frame_has_text(&uf, 0U, "Resume Fill");
                        bool has_discard_btn = smoke_frame_has_text(&uf, 0U, "Discard Pending");
                        bool no_emdash = !smoke_frame_has_text(&uf, 0U, "\xE2\x80\x94");
                        if (!has_paused_txt || !has_resume_btn || !has_discard_btn || !no_emdash) {
                            fprintf(stderr,
                                    "smoke-layout: r5(10) paused Source Dirs failed (txt=%d res=%d dis=%d em=%d)\n",
                                    has_paused_txt ? 1 : 0, has_resume_btn ? 1 : 0,
                                    has_discard_btn ? 1 : 0, no_emdash ? 1 : 0);
                            r5_ok = false;
                        }
                    }
                    /* Verify Excluded directories tab renders defaults, pins header/input when scrolled, adds, removes, resets with zero overlaps. */
                    if (r5_ok) {
                        (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                        bool clicked_tab = false;
                        for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                            if (ui->dlg.hits[hi].kind == MZT_DHIT_TAB && ui->dlg.hits[hi].index == 1) {
                                gishur_box tb = ui->dlg.hits[hi].rect;
                                send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, tb.x + 8.0f, tb.y + 8.0f, 1);
                                clicked_tab = true;
                                break;
                            }
                        }
                        bool excl_built = clicked_tab && ui->dlg.src_tab == 1 &&
                                          mzt_ui_build_frame(ui, width, height, rst, rnd, &uf) &&
                                          mzt_renderer_draw(rnd, &uf, false, true);
                        bool has_def = excl_built && rst->scan_excluded_dir_count == 11U &&
                                       smoke_frame_has_text(&uf, 0U, ".Trash-*") &&
                                       !smoke_frame_has_text(&uf, 0U, "\xE2\x80\x94");
                        gishur_box tab0_y0 = {0}, in0_y0 = {0}, add0_y0 = {0};
                        bool add_disabled_empty = false;
                        for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                            if (ui->dlg.hits[hi].kind == MZT_DHIT_TAB && ui->dlg.hits[hi].index == 0) tab0_y0 = ui->dlg.hits[hi].rect;
                            else if (ui->dlg.hits[hi].kind == MZT_DHIT_TEXT_INPUT && ui->dlg.hits[hi].index == 1) in0_y0 = ui->dlg.hits[hi].rect;
                            else if (ui->dlg.hits[hi].control == MZT_DHIT_BTN && strcmp(ui->dlg.hits[hi].label, "Add") == 0) {
                                add0_y0 = ui->dlg.hits[hi].rect;
                                add_disabled_empty = (ui->dlg.hits[hi].kind == MZT_DHIT_NONE);
                            }
                        }
                        /* Scroll excluded list to 60 px and verify tab strip, subtitle, and input stay pinned inside body_rect with zero overlap. */
                        ui->dlg.scroll_y = 60.0;
                        bool scrolled_ok = has_def && add_disabled_empty && ui->dlg.max_scroll > 0.0 &&
                                           mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                        gishur_box tab0_sc = {0}, in0_sc = {0}, add0_sc = {0};
                        for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                            if (ui->dlg.hits[hi].kind == MZT_DHIT_TAB && ui->dlg.hits[hi].index == 0) tab0_sc = ui->dlg.hits[hi].rect;
                            else if (ui->dlg.hits[hi].kind == MZT_DHIT_TEXT_INPUT && ui->dlg.hits[hi].index == 1) in0_sc = ui->dlg.hits[hi].rect;
                            else if (ui->dlg.hits[hi].control == MZT_DHIT_BTN && strcmp(ui->dlg.hits[hi].label, "Add") == 0) add0_sc = ui->dlg.hits[hi].rect;
                        }
                        const gishur_box ebr = ui->dlg.body_rect;
                        bool pinned_ok = scrolled_ok && ui->dlg.scroll_y > 0.0 &&
                                         fabsf(tab0_sc.y - tab0_y0.y) < 0.5f &&
                                         fabsf(in0_sc.y - in0_y0.y) < 0.5f &&
                                         fabsf(add0_sc.y - add0_y0.y) < 0.5f &&
                                         tab0_sc.y >= ebr.y - 0.5f &&
                                         in0_sc.y >= ebr.y - 0.5f;
                        /* Verify every clipped text command inside the dialog body stays within body_rect (text input clip intersection). */
                        for (uint32_t ci = 0U; pinned_ok && ci < uf.count; ++ci) {
                            const umber_command *cmd = &uf.commands[ci];
                            if (cmd->kind == UMBER_TEXT && cmd->clip > 0U && cmd->clip <= uf.clip_count) {
                                const int32_t *cl = &uf.clips[(size_t)(cmd->clip - 1U) * 4U];
                                float cx0 = (float)cl[0];
                                float cy0 = (float)cl[1];
                                float cx1 = (float)(cl[0] + cl[2]);
                                float cy1 = (float)(cl[1] + cl[3]);
                                if (cx0 >= ui->dlg.card_rect.x - 1.0f &&
                                    cx1 <= ui->dlg.card_rect.x + ui->dlg.card_rect.width + 1.0f &&
                                    cy0 >= ui->dlg.card_rect.y - 1.0f &&
                                    cy1 <= ui->dlg.card_rect.y + ui->dlg.card_rect.height + 1.0f) {
                                    /* The footer has an independent clip entirely below the scrolling body. */
                                    if (cy0 >= ui->dlg.card_rect.y + ui->dlg.card_rect.height - 44.0f &&
                                        cy1 <= ui->dlg.card_rect.y + ui->dlg.card_rect.height) continue;
                                    if (cy1 <= ebr.y && cy0 < ui->dlg.card_rect.y + 40.0f) continue;
                                    if (cy0 < ebr.y - 1.5f || cy1 > ebr.y + ebr.height + 1.5f) {
                                        pinned_ok = false;
                                    }
                                }
                            }
                        }
                        bool geom_ok = pinned_ok && ui->dlg.hit_count > 0;
                        const gishur_box ecr = ui->dlg.card_rect;
                        for (int hi = 0; geom_ok && hi < ui->dlg.hit_count; ++hi) {
                            const gishur_box ha = ui->dlg.hits[hi].rect;
                            if (ha.x < ecr.x - 1.0f || ha.y < ecr.y - 1.0f ||
                                (ha.x + ha.width) > (ecr.x + ecr.width) + 1.0f ||
                                (ha.y + ha.height) > (ecr.y + ecr.height) + 1.0f) {
                                geom_ok = false;
                                break;
                            }
                            for (int hj = hi + 1; hj < ui->dlg.hit_count; ++hj) {
                                const gishur_box hb = ui->dlg.hits[hj].rect;
                                if (ha.x < hb.x + hb.width - 0.5f && ha.x + ha.width > hb.x + 0.5f &&
                                    ha.y < hb.y + hb.height - 0.5f && ha.y + ha.height > hb.y + 0.5f) {
                                    geom_ok = false;
                                    break;
                                }
                            }
                        }
                        ui->dlg.scroll_y = 0.0;
                        bool add_ok = false, rm_ok = false, reset_ok = false;
                        if (geom_ok) {
                            (void)p6_text_input_set_text(&ui->dlg.inputs[1], "backups/old");
                            (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                            for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                                if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN &&
                                    strcmp(ui->dlg.hits[hi].label, "Add") == 0) {
                                    gishur_box ab = ui->dlg.hits[hi].rect;
                                    send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, ab.x + 8.0f, ab.y + 8.0f, 1);
                                    break;
                                }
                            }
                            add_ok = (rst->scan_excluded_dir_count == 12U &&
                                      strcmp(rst->scan_excluded_dirs[11], "backups/old") == 0);
                            (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                            for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                                if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN &&
                                    strcmp(ui->dlg.hits[hi].label, "Remove") == 0) {
                                    gishur_box rb = ui->dlg.hits[hi].rect;
                                    send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, rb.x + 8.0f, rb.y + 8.0f, 1);
                                    break;
                                }
                            }
                            rm_ok = (rst->scan_excluded_dir_count == 11U &&
                                     strcmp(rst->scan_excluded_dirs[0], ".Trash-*") == 0);
                            (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                            for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                                if (ui->dlg.hits[hi].kind == MZT_DHIT_BTN &&
                                    strcmp(ui->dlg.hits[hi].label, "Reset defaults") == 0) {
                                    gishur_box rsb = ui->dlg.hits[hi].rect;
                                    send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT, rsb.x + 8.0f, rsb.y + 8.0f, 1);
                                    break;
                                }
                            }
                            reset_ok = (rst->scan_excluded_dir_count == 11U &&
                                        strcmp(rst->scan_excluded_dirs[0], ".Trash") == 0 &&
                                        strcmp(rst->scan_excluded_dirs[1], ".Trash-*") == 0);
                        }
                        if (!geom_ok || !add_ok || !rm_ok || !reset_ok) {
                            fprintf(stderr,
                                    "smoke-layout: r5(10) Excluded dirs tab failed (pinned=%d geom=%d add=%d rm=%d reset=%d count=%zu)\n",
                                    pinned_ok ? 1 : 0, geom_ok ? 1 : 0, add_ok ? 1 : 0, rm_ok ? 1 : 0, reset_ok ? 1 : 0,
                                    rst->scan_excluded_dir_count);
                            r5_ok = false;
                        }
                    }
                }
                mzt_dialogs_close(ui, NULL);
            }

            /* (10b) Conditional menu enablement, Settings queue_play_config controls, and ext context overrides */
            if (r5_ok) {
                mzt_ipc_state probe = *rst;
                probe.scan_running = false;
                bool en_scan_idle = !mzt_menu_action_enabled(ui, &probe, MZT_ACT_LIB_STOP_SCAN);
                probe.scan_running = true;
                bool en_scan_busy = mzt_menu_action_enabled(ui, &probe, MZT_ACT_LIB_STOP_SCAN);
                probe.queue_total = 0;
                bool en_q_empty = !mzt_menu_action_enabled(ui, &probe, MZT_ACT_QUEUE_CLEAR);
                probe.queue_total = 3;
                bool en_q_full = mzt_menu_action_enabled(ui, &probe, MZT_ACT_QUEUE_CLEAR);
                probe.radio_active = false;
                probe.radio_loading = false;
                bool en_rad_off = !mzt_menu_action_enabled(ui, &probe, MZT_ACT_RADIO_STOP);
                probe.radio_active = true;
                bool en_rad_on = mzt_menu_action_enabled(ui, &probe, MZT_ACT_RADIO_STOP);
                bool menu_en_ok = en_scan_idle && en_scan_busy && en_q_empty && en_q_full && en_rad_off && en_rad_on;

                /* Settings sheet generic queue_play_config controls layout & bounds */
                mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, NULL);
                bool qplay_ok = mzt_settings_activate(ui, MZT_SETTINGS_QUEUE, r5_ipc, NULL) &&
                                mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                gishur_box scard = ui->hub.body, qboxes[4] = {{0}};
                for (int qi = 0; qplay_ok && qi < 4; ++qi) {
                    for (int j = 0; j < ui->hub.count; ++j)
                        if (ui->hub.hits[j].action == 114 + qi) qboxes[qi] = ui->hub.hits[j].box;
                    if (qboxes[qi].width <= 0 || qboxes[qi].height <= 0) {
                        qplay_ok = false;
                        break;
                    }
                    if (qboxes[qi].x < scard.x - 0.5f || qboxes[qi].y < scard.y - 0.5f ||
                        qboxes[qi].x + qboxes[qi].width > scard.x + scard.width + 0.5f ||
                        qboxes[qi].y + qboxes[qi].height > scard.y + scard.height + 0.5f) {
                        qplay_ok = false;
                        break;
                    }
                    for (int qj = 0; qj < qi; ++qj) {
                        if (qboxes[qi].x < qboxes[qj].x + qboxes[qj].width - 0.5f &&
                            qboxes[qi].x + qboxes[qi].width > qboxes[qj].x + 0.5f &&
                            qboxes[qi].y < qboxes[qj].y + qboxes[qj].height - 0.5f &&
                            qboxes[qi].y + qboxes[qi].height > qboxes[qj].y + 0.5f) {
                            qplay_ok = false;
                            break;
                        }
                    }
                }
                if (qplay_ok) {
                    send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT,
                                      qboxes[1].x + 8.0f, qboxes[1].y + 8.0f, 1);
                    send_mouse_btn_ev(ui, r5_ipc, true, SDL_BUTTON_LEFT,
                                      qboxes[2].x + 8.0f, qboxes[2].y + 8.0f, 1);
                    qplay_ok = (strcmp(rst->queue_play_items, "replace") == 0 &&
                                strcmp(rst->queue_play_collections, "append") == 0);
                    /* Restore defaults */
                    (void)mzt_ipc_queue_play_config_set(r5_ipc, "append", "replace");
                }
                mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);

                /* Verify extension item right-click menu opposite-placement override labels */
                mzt_ext_item ext_pair[2];
                memset(ext_pair, 0, sizeof(ext_pair));
                snprintf(ext_pair[0].kind, sizeof(ext_pair[0].kind), "album");
                snprintf(ext_pair[0].title, sizeof(ext_pair[0].title), "Test Album");
                snprintf(ext_pair[1].kind, sizeof(ext_pair[1].kind), "playlist");
                snprintf(ext_pair[1].title, sizeof(ext_pair[1].title), "Test Playlist");
                mzt_ipc_state ext_st = *rst;
                snprintf(ext_st.queue_play_items, sizeof(ext_st.queue_play_items), "append");
                snprintf(ext_st.queue_play_collections, sizeof(ext_st.queue_play_collections), "replace");
                ext_st.ext_items = ext_pair;
                ext_st.ext_item_count = 2U;

                mzt_open_ext_item_ctx_menu(ui, 120.0f, 120.0f, &ext_st, 0);
                bool album_alt_ok = false;
                for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
                    if (strcmp(ui->ctx_menu.items[ci].label, "Play (replace queue)") == 0) {
                        album_alt_ok = true;
                        break;
                    }
                }
                mzt_open_ext_item_ctx_menu(ui, 120.0f, 120.0f, &ext_st, 1);
                bool pl_alt_ok = false;
                for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
                    if (strcmp(ui->ctx_menu.items[ci].label, "Play (append to queue)") == 0) {
                        pl_alt_ok = true;
                        break;
                    }
                }
                mzt_ctx_menu_close(ui);

                if (!menu_en_ok || !qplay_ok || !album_alt_ok || !pl_alt_ok) {
                    fprintf(stderr,
                            "smoke-layout: r5(10b) polish checks failed (menu_en=%d qplay=%d album_alt=%d pl_alt=%d)\n",
                            menu_en_ok ? 1 : 0, qplay_ok ? 1 : 0, album_alt_ok ? 1 : 0, pl_alt_ok ? 1 : 0);
                    r5_ok = false;
                }
            }

            /* Separator edits commit on Enter and Escape cancels only the active edit. */
            if (r5_ok) {
                mzt_layout_config snap_before = ui->layout;
                mzt_dialogs_open(ui, MZT_DLG_TRACK_INFO_CFG, r5_ipc, NULL);
                (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                p6_text_input_set_focused(&ui->dlg.inputs[0], true, 0);
                (void)p6_text_input_set_text(&ui->dlg.inputs[0], " ... ");
                send_key_ev(ui, r5_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                bool ti_can_ok = mzt_layout_equals(&ui->layout, &snap_before) &&
                                 ui->dlg.active == MZT_DLG_TRACK_INFO_CFG;
                ui->layout.ti_line_spacing = 6;
                strcpy(ui->layout.ti_vert_align, "center");
                ui->layout.ti_item_spacing = 2;
                ui->layout.ti_meta_visible[3] = true;
                ui->layout.ti_meta_when[3] = 0;
                p6_text_input_set_focused(&ui->dlg.inputs[0], true, 0);
                (void)p6_text_input_set_text(&ui->dlg.inputs[0], " | ");
                send_key_ev(ui, r5_ipc, SDLK_RETURN, 0);
                send_key_ev(ui, r5_ipc, SDLK_ESCAPE, 0);
                bool ti_applied = (ui->layout.ti_line_spacing == 6) &&
                                  (strcasecmp(ui->layout.ti_vert_align, "center") == 0) &&
                                  (strchr(ui->layout.ti_separator, '|') != NULL) &&
                                  (ui->layout.ti_item_spacing == 2) &&
                                  ui->layout.ti_meta_visible[3];
                char dsl_buf[16384];
                size_t dsl_n = mzt_layout_dsl_format(&ui->layout, dsl_buf, sizeof(dsl_buf));
                mzt_layout_config parsed_cfg;
                char perr[128] = "";
                bool dsl_rt = (dsl_n > 0U) &&
                              mzt_layout_dsl_parse(&parsed_cfg, dsl_buf, dsl_n, "r5-test.layout", perr, sizeof(perr)) &&
                              mzt_layout_equals(&ui->layout, &parsed_cfg);
                /* Render main view and confirm pipe-separated bitrate appears in Right Sidebar Track Info */
                mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
                (void)mzt_ui_build_frame(ui, width, height, rst, rnd, &uf);
                bool rendered_meta = buf_contains_bytes(ui->text_arena, ui->text_used, "  |  960 kbps");
                mzt_ui_post_draw_scrub(ui);
                if (!ti_can_ok || !ti_applied || !dsl_rt || !rendered_meta) {
                    fprintf(stderr, "smoke-layout: r5(11/12) Track Info failed (can=%d app=%d dsl=%d(%s) rnd=%d)\n",
                            ti_can_ok ? 1 : 0, ti_applied ? 1 : 0, dsl_rt ? 1 : 0, perr, rendered_meta ? 1 : 0);
                    r5_ok = false;
                }
                mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            }
            mzt_ipc_destroy(r5_ipc);
        }
        mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
        mzt_dialogs_close(ui, NULL);
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        if (!r5_ok) {
            fprintf(stderr, "smoke-layout: r5_modal_repairs_ok failed\n");
            return false;
        }
    }

    /* 28. Sub-pixel scrolling across Queue & Library viewports, mid-row click accuracy, presolve cache, and async cover decode */
    {
        bool sp_ok = true;
        mzt_ipc *sp_ipc = mzt_ipc_create();
        if (sp_ipc == NULL) {
            sp_ok = false;
        } else {
            mzt_ipc_load_bench_fixture(sp_ipc);
            const mzt_ipc_state *spst = mzt_ipc_get_state(sp_ipc);
            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            mzt_close_all_popups(ui);
            mzt_sel_clear(ui);

            /* Queue fractional scroll: 3.5 rows -> row 0 starts at vp.y - 0.5*row_h, clipped at vp.y */
            ui->layout.queue_row_height = 24;
            ui->layout.tracks_row_height = 24;
            ui->layout.show_right_sidebar = false;
            mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
            ui->queue_scroll_y = 24.0 * 3.5;
            mzt_smooth_cancel(&ui->list_smooth);

            sp_ok = sp_ok &&
                    mzt_ui_build_frame(ui, width, height, spst, rnd, &uf) &&
                    validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "subpixel-queue");
            gishur_box qvp = {0}, qr0 = {0}, qr2 = {0};
            gishur_rect qr0_vis = {0};
            sp_ok = sp_ok &&
                    mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &qvp) &&
                    mzt_find_box(&ui->last_gframe, ID_ROW_BASE, &qr0) &&
                    mzt_find_box(&ui->last_gframe, ID_ROW_BASE + 2ULL * 16ULL, &qr2) &&
                    find_visible_rect(ui, &ui->last_gframe, ID_ROW_BASE, &qr0_vis) &&
                    fabsf(qr0.y - (qvp.y - 12.0f)) <= 0.51f &&
                    qr0_vis.y >= qvp.y - 0.5f &&
                    qr0_vis.height <= 12.51f &&
                    ui->vis_row_count > 3 &&
                    ui->vis_rows[0].global_index == 3;
            if (!sp_ok) {
                fprintf(stderr, "smoke-layout: subpixel queue box check failed: qvp.y=%.2f qr0.y=%.2f vis=(%.2f,%.2f) row0=%d\n",
                        (double)qvp.y, (double)qr0.y, (double)qr0_vis.y, (double)qr0_vis.height,
                        ui->vis_row_count > 0 ? ui->vis_rows[0].global_index : -1);
            }
            if (sp_ok) {
                /* Click visible bottom half of partially-scrolled top row (row index 3) */
                send_mouse_btn_ev(ui, sp_ipc, true, SDL_BUTTON_LEFT,
                                  qvp.x + 48.0f, qvp.y + 6.0f, 1U);
                send_mouse_btn_ev(ui, sp_ipc, false, SDL_BUTTON_LEFT,
                                  qvp.x + 48.0f, qvp.y + 6.0f, 1U);
                sp_ok = (ui->selected_row == 3);
                if (!sp_ok) fprintf(stderr, "smoke-layout: subpixel queue click row0 got %d expected 3\n", ui->selected_row);
            }
            if (sp_ok) {
                /* Click middle of slot 2 (row index 5) */
                send_mouse_btn_ev(ui, sp_ipc, true, SDL_BUTTON_LEFT,
                                  qr2.x + 48.0f, qr2.y + qr2.height * 0.5f, 1U);
                send_mouse_btn_ev(ui, sp_ipc, false, SDL_BUTTON_LEFT,
                                  qr2.x + 48.0f, qr2.y + qr2.height * 0.5f, 1U);
                sp_ok = (ui->selected_row == 5);
                if (!sp_ok) fprintf(stderr, "smoke-layout: subpixel queue click row2 got %d expected 5\n", ui->selected_row);
            }

            /* Library fractional scroll across Track Table, Artist Sidebar, Album Grid, and Right Queue */
            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
            ui->layout.tracks_row_height = 24;
            ui->layout.artists_row_height = 20;
            ui->layout.rs_queue_row_height = 20;
            mzt_ui_bench_set_scroll(ui, 24.0 * 3.5, 20.0 * 2.5, 37.5, 20.0 * 1.5, 0.0, 0.0);
            sp_ok = sp_ok &&
                    mzt_ui_build_frame(ui, width, height, spst, rnd, &uf) &&
                    validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "subpixel-library");

            gishur_box lvp = {0}, lr0 = {0}, lr2 = {0};
            gishur_box avp = {0}, ar0 = {0};
            gishur_box albvp = {0}, albt0 = {0};
            gishur_box rsvp = {0}, rsr0 = {0};
            bool lib_boxes_ok = sp_ok &&
                    mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &lvp) &&
                    mzt_find_box(&ui->last_gframe, ID_ROW_BASE, &lr0) &&
                    mzt_find_box(&ui->last_gframe, ID_ROW_BASE + 2ULL * 16ULL, &lr2) &&
                    fabsf(lr0.y - (lvp.y - 12.0f)) <= 0.51f &&
                    mzt_find_box(&ui->last_gframe, ID_AS_VIEWPORT, &avp) &&
                    mzt_find_box(&ui->last_gframe, ID_AS_ROW_BASE, &ar0) &&
                    fabsf(ar0.y - (avp.y - 10.0f)) <= 0.51f &&
                    mzt_find_box(&ui->last_gframe, ID_ALBUM_GRID, &albvp) &&
                    mzt_find_box(&ui->last_gframe, ID_ALBUM_TILE_BASE, &albt0) &&
                    (albt0.y < albvp.y - 1.0f) &&
                    mzt_find_box(&ui->last_gframe, ID_RS_QUEUE_LIST, &rsvp) &&
                    mzt_find_box(&ui->last_gframe, ID_RS_QUEUE_ROW_BASE, &rsr0) &&
                    fabsf(rsr0.y - (rsvp.y - 10.0f)) <= 0.51f;
            if (sp_ok && !lib_boxes_ok) {
                fprintf(stderr,
                        "smoke-layout: subpixel library boxes failed: lvp=%.1f lr0=%.1f avp=%.1f ar0=%.1f albvp=%.1f albt0=%.1f rsvp=%.1f rsr0=%.1f\n",
                        (double)lvp.y, (double)lr0.y, (double)avp.y, (double)ar0.y,
                        (double)albvp.y, (double)albt0.y, (double)rsvp.y, (double)rsr0.y);
            }
            sp_ok = lib_boxes_ok;

            if (sp_ok) {
                int expect_idx = ui->vis_rows[2].global_index;
                send_mouse_btn_ev(ui, sp_ipc, true, SDL_BUTTON_LEFT,
                                  lr2.x + 48.0f, lr2.y + lr2.height * 0.5f, 1U);
                send_mouse_btn_ev(ui, sp_ipc, false, SDL_BUTTON_LEFT,
                                  lr2.x + 48.0f, lr2.y + lr2.height * 0.5f, 1U);
                sp_ok = (ui->selected_row == expect_idx && expect_idx == 5);
                if (!sp_ok) fprintf(stderr, "smoke-layout: subpixel library click got %d expected %d\n", ui->selected_row, expect_idx);
            }

            /* Scroll again and verify presolve shell cache remains valid across scrolled builds */
            if (sp_ok) {
                mzt_ui_bench_set_scroll(ui, 24.0 * 4.25, 20.0 * 3.25, 51.25, 20.0 * 2.25, 0.0, 0.0);
                sp_ok = mzt_ui_build_frame(ui, width, height, spst, rnd, &uf) &&
                        ui->presolve_cache.valid &&
                        validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "subpixel-library-cached");
            }

            /* Verify async background PNG decode queue -> pump -> O(1) cache hit -> clean destroy */
            if (sp_ok) {
                char png_tmp[PATH_MAX + 32];
                char save_err[128] = "";
                int pn = snprintf(png_tmp, sizeof(png_tmp), "%s.async_cover.png", save_path);
                bool png_ready = (pn > 0 && (size_t)pn < sizeof(png_tmp)) &&
                                 mzt_renderer_draw(rnd, &uf, true, false) &&
                                 mzt_renderer_save_png(rnd, png_tmp, save_err, sizeof(save_err));
                mzt_ui_post_draw_scrub(ui);
                if (!png_ready) {
                    fprintf(stderr, "smoke-layout: async cover temp PNG write failed: %s\n", save_err);
                    sp_ok = false;
                } else {
                    mzt_icon_bank ab;
                    mzt_icon_bank_init(&ab);
                    mzt_icon_bank_set_sync_decode(&ab, false);
                    uint32_t fb = ui->theme->is_dark
                        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK
                        : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
                    uint32_t first_slot = mzt_icon_bank_resolve_png_file(&ab, rnd, ui->theme,
                                                                         png_tmp, NULL, NULL, NULL);
                    bool queued_ok = (first_slot == fb) && mzt_icon_bank_has_pending(&ab);
                    bool pumped = false;
                    double deadline = mzt_now_ms() + 2000.0;
                    while (queued_ok && mzt_now_ms() < deadline) {
                        if (mzt_icon_bank_pump_decoded(&ab, rnd, 8)) {
                            pumped = true;
                            break;
                        }
                        SDL_Delay(2);
                    }
                    uint32_t loaded_slot = mzt_icon_bank_resolve_png_file(&ab, rnd, ui->theme,
                                                                          png_tmp, NULL, NULL, NULL);
                    bool async_ok = queued_ok && pumped &&
                                    loaded_slot >= (uint32_t)MZT_IMG_COVER_BASE &&
                                    loaded_slot != fb &&
                                    !mzt_icon_bank_has_pending(&ab);
                    /* Unchanged stat on specific invalidation must NOT mark stale or queue re-decode. */
                    mzt_icon_bank_invalidate_png(&ab, png_tmp);
                    uint32_t same_stat_slot = mzt_icon_bank_resolve_png_file(&ab, rnd, ui->theme,
                                                                             png_tmp, NULL, NULL, NULL);
                    bool no_churn_ok = (same_stat_slot == loaded_slot) && !mzt_icon_bank_has_pending(&ab);
                    mzt_icon_bank_invalidate_png(&ab, NULL);
                    uint32_t same_global_slot = mzt_icon_bank_resolve_png_file(&ab, rnd, ui->theme,
                                                                               png_tmp, NULL, NULL, NULL);
                    no_churn_ok = no_churn_ok && same_global_slot == loaded_slot &&
                                  !mzt_icon_bank_has_pending(&ab);

                    char replacement[PATH_MAX + 32], latest[PATH_MAX + 32];
                    snprintf(replacement, sizeof(replacement), "%s.swap.png", save_path);
                    snprintf(latest, sizeof(latest), "%s.latest.png", save_path);
                    const char *display_key = "artwork-smoke-album";
                    bool no_flicker_ok = mzt_renderer_save_png(rnd, replacement, save_err, sizeof(save_err)) &&
                        mzt_renderer_save_png(rnd, latest, save_err, sizeof(save_err)) &&
                        mzt_icon_bank_resolve_png_presented(&ab, rnd, ui->theme, png_tmp,
                            display_key, 0, NULL, NULL, NULL) == loaded_slot &&
                        mzt_icon_bank_resolve_png_presented(&ab, rnd, ui->theme, replacement,
                            display_key, 0, NULL, NULL, NULL) == loaded_slot &&
                        mzt_icon_bank_resolve_png_presented(&ab, rnd, ui->theme, latest,
                            display_key, 0, NULL, NULL, NULL) == loaded_slot;
                    deadline = mzt_now_ms() + 2000.0;
                    while (no_flicker_ok && mzt_icon_bank_has_pending(&ab) && mzt_now_ms() < deadline) {
                        (void)mzt_icon_bank_pump_decoded(&ab, rnd, 8);
                        SDL_Delay(2);
                    }
                    uint32_t latest_slot = mzt_icon_bank_resolve_png_file(&ab, rnd, ui->theme, latest, NULL, NULL, NULL);
                    uint32_t swapped_slot = mzt_icon_bank_resolve_png_presented(&ab, rnd, ui->theme,
                        latest, display_key, 0, NULL, NULL, NULL);
                    uint32_t cleared_slot = mzt_icon_bank_resolve_png_presented(&ab, rnd, ui->theme,
                        NULL, display_key, 0, NULL, NULL, NULL);
                    no_flicker_ok = no_flicker_ok && swapped_slot == latest_slot &&
                                   swapped_slot != loaded_slot && swapped_slot != fb && cleared_slot == fb;
                    (void)remove(replacement);
                    (void)remove(latest);
                    /* Deleting the file + invalidating keeps old texture until failed decode pumps, then falls back. */
                    (void)remove(png_tmp);
                    mzt_icon_bank_invalidate_png(&ab, png_tmp);
                    uint32_t deleted_mid_slot = mzt_icon_bank_resolve_png_file(&ab, rnd, ui->theme,
                                                                               png_tmp, NULL, NULL, NULL);
                    bool del_ok = (deleted_mid_slot == loaded_slot) && mzt_icon_bank_has_pending(&ab);
                    deadline = mzt_now_ms() + 2000.0;
                    while (del_ok && mzt_now_ms() < deadline) {
                        if (mzt_icon_bank_pump_decoded(&ab, rnd, 8)) break;
                        SDL_Delay(2);
                    }
                    uint32_t deleted_after_slot = mzt_icon_bank_resolve_png_file(&ab, rnd, ui->theme,
                                                                                 png_tmp, NULL, NULL, NULL);
                    del_ok = del_ok && (deleted_after_slot == fb);
                    mzt_icon_bank_destroy(&ab);
                    if (!async_ok || !no_churn_ok || !no_flicker_ok || !del_ok) {
                        fprintf(stderr,
                                "smoke-layout: async icon bank lifecycle failed (async=%d nochurn=%d noflicker=%d del=%d slot=%u)\n",
                                async_ok ? 1 : 0, no_churn_ok ? 1 : 0, no_flicker_ok ? 1 : 0,
                                del_ok ? 1 : 0, (unsigned)loaded_slot);
                        sp_ok = false;
                    }
                }
            }

            mzt_ipc_destroy(sp_ipc);
        }
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        mzt_ui_bench_set_scroll(ui, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        if (!sp_ok) {
            fprintf(stderr, "smoke-layout: subpixel_scroll_and_perf_ok failed\n");
            return false;
        }
    }

    /* 34. Verify integer font sizes, calibrated text optics, HiDPI scaling (1.5x/2.0x), and error toast persistence */
    {
        bool sharp_ok = true;
        /* Every semantic style must have an exact integer base font size (zero fractional .5f). */
        for (uint32_t sid = (uint32_t)STYLE_HEADING; sid <= (uint32_t)STYLE_CAPTION_BOLD; ++sid) {
            mzt_text_style si = mzt_style_info(sid);
            if (si.size <= 0.0f || fabsf(si.size - floorf(si.size)) > 0.001f) {
                fprintf(stderr, "smoke-layout: fractional base font size %.3f for style %u\n",
                        (double)si.size, sid);
                sharp_ok = false;
                break;
            }
        }
        if (!smoke_text_optics(rnd, mzt_ui_effective_is_dark(ui))) sharp_ok = false;
        /* Verify ush_snap_font_px produces whole device pixels and HiDPI scaling works cleanly at 1.5x & 2.0x. */
        const float test_scales[3] = {1.0f, 1.5f, 2.0f};
        for (int si = 0; si < 3 && sharp_ok; ++si) {
            float sc = test_scales[si];
            mzt_renderer_set_test_scale(rnd, sc, sc);
            int lw = 0, lh = 0, pw = 0, ph = 0;
            mzt_renderer_size(rnd, &lw, &lh, &pw, &ph);
            if (pw != (int)lroundf((float)lw * sc) || ph != (int)lroundf((float)lh * sc)) {
                fprintf(stderr, "smoke-layout: HiDPI size mismatch at %.1fx (%dx%d -> %dx%d)\n",
                        (double)sc, lw, lh, pw, ph);
                sharp_ok = false;
                break;
            }
            if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) {
                fprintf(stderr, "smoke-layout: HiDPI frame build failed at %.1fx\n", (double)sc);
                sharp_ok = false;
                break;
            }
            float max_cmd_x = 0.0f;
            int text_cmds = 0;
            for (uint32_t k = 0U; k < uf.count; ++k) {
                const umber_command *cmd = &uf.commands[k];
                if (cmd->x + cmd->w > max_cmd_x) max_cmd_x = cmd->x + cmd->w;
                if (cmd->kind == UMBER_TEXT) {
                    text_cmds++;
                    if (cmd->p[0] <= 0.0f || fabsf(cmd->p[0] - floorf(cmd->p[0])) > 0.001f) {
                        fprintf(stderr, "smoke-layout: fractional UMBER_TEXT size %.3f at %.1fx\n",
                                (double)cmd->p[0], (double)sc);
                        sharp_ok = false;
                        break;
                    }
                }
            }
            if (sharp_ok && (text_cmds == 0 || max_cmd_x < (float)pw * 0.9f)) {
                fprintf(stderr, "smoke-layout: HiDPI geometry did not scale at %.1fx (max_x=%.1f pw=%d)\n",
                        (double)sc, (double)max_cmd_x, pw);
                sharp_ok = false;
            }
            gishur_box play_b = {0};
            if (sharp_ok && mzt_find_box(&ui->last_gframe, ID_BTN_PLAY, &play_b)) {
                uint64_t hit_id = 0ULL;
                gishur_rect hit_r = {0};
                float cx = play_b.x + play_b.width * 0.5f;
                float cy = play_b.y + play_b.height * 0.5f;
                if (!mzt_ui_hit_test_node(ui, cx, cy, &hit_id, &hit_r) ||
                    hit_id != (uint64_t)ID_BTN_PLAY ||
                    fabsf(hit_r.x - play_b.x) > 1.5f || fabsf(hit_r.y - play_b.y) > 1.5f) {
                    fprintf(stderr, "smoke-layout: HiDPI hit-test mismatch at %.1fx (hit=%llu)\n",
                            (double)sc, (unsigned long long)hit_id);
                    sharp_ok = false;
                }
            }
            if (sharp_ok && !mzt_renderer_draw(rnd, &uf, false, false)) {
                fprintf(stderr, "smoke-layout: HiDPI draw failed at %.1fx\n", (double)sc);
                sharp_ok = false;
            }
            mzt_ui_post_draw_scrub(ui);
        }
        mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);
        if (!sharp_ok) return false;

        /* S1-S4 regression assertions:
         * 1. Adaptive glass governor off by default (ush_host_config_default + Muzaiten host config + live renderer).
         * 2. 1/120-lattice stable text scaling across 800 -> 801 -> 802 at 125% fractional DPI.
         * 3. Geometry snapshot submission + stale-frame drop + wake callback registration & clean teardown. */
        {
            ush_host_config raw_def = ush_host_config_default();
            if (raw_def.enable_governor) {
                fprintf(stderr, "smoke-layout: ush_host_config_default().enable_governor must be false\n");
                return false;
            }
            if (getenv("MUZAITEN_ADAPTIVE_GLASS") == NULL) {
                ush_host_config mzt_def = mzt_renderer_default_host_config(width, height, MZT_BACKEND_AUTO);
                if (mzt_def.enable_governor) {
                    fprintf(stderr, "smoke-layout: Muzaiten default host config enabled governor unexpectedly\n");
                    return false;
                }
            }
            bool orig_gov = mzt_renderer_governor_enabled(rnd);
            mzt_renderer_set_governor_enabled(rnd, true);
            if (!mzt_renderer_governor_enabled(rnd)) {
                fprintf(stderr, "smoke-layout: mzt_renderer_set_governor_enabled(true) did not take effect\n");
                return false;
            }
            mzt_renderer_set_glass_mode(rnd, UMBER_GLASS_REDUCED);
            mzt_renderer_clear_glass_override(rnd);
            mzt_renderer_set_governor_enabled(rnd, orig_gov);
            if (mzt_renderer_governor_enabled(rnd) != orig_gov) {
                fprintf(stderr, "smoke-layout: mzt_renderer_set_governor_enabled restore failed\n");
                return false;
            }

            /* S2: 1/120-lattice stability across 800 -> 801 -> 802 at 125% scale. */
            const float u800 = umber_snap_text_scale(1000.0f / 800.0f, 800.0f, 0.0f);
            const float u801 = umber_snap_text_scale(1001.0f / 801.0f, 801.0f, u800);
            const float u802 = umber_snap_text_scale(1003.0f / 802.0f, 802.0f, u801);
            const float h800 = ush_snap_text_scale(1000.0f / 800.0f, 800.0f, 0.0f);
            const float h801 = ush_snap_text_scale(1001.0f / 801.0f, 801.0f, h800);
            const float h802 = ush_snap_text_scale(1003.0f / 802.0f, 802.0f, h801);
            if (u800 != 1.25f || u801 != 1.25f || u802 != 1.25f ||
                h800 != 1.25f || h801 != 1.25f || h802 != 1.25f) {
                fprintf(stderr, "smoke-layout: 1/120-lattice text_scale drift (u=%.6f,%.6f,%.6f h=%.6f,%.6f,%.6f)\n",
                        (double)u800, (double)u801, (double)u802,
                        (double)h800, (double)h801, (double)h802);
                return false;
            }

            const int frac_widths[3] = {800, 801, 802};
            const int frac_pixels[3] = {1000, 1001, 1003};
            float label_widths[3] = {0.0f, 0.0f, 0.0f};
            mzt_renderer_resize(rnd, 800, 600);
            mzt_renderer_set_test_scale(rnd, 1.25f, 1.25f);
            uint64_t prev_gen = 0U;
            for (int fi = 0; fi < 3; ++fi) {
                if (fi > 0) {
                    mzt_renderer_resize(rnd, frac_widths[fi], 600);
                }
                ush_geometry_snapshot g = mzt_renderer_geometry(rnd);
                if (g.text_scale != 1.25f || g.pixel_w != frac_pixels[fi] ||
                    fabsf(g.viewport_w - ((float)frac_pixels[fi] / 1.25f)) > 0.001f ||
                    g.geometry_gen <= prev_gen) {
                    fprintf(stderr, "smoke-layout: S2 geometry snapshot mismatch at w=%d (ts=%.6f pw=%d vw=%.3f gen=%llu)\n",
                            frac_widths[fi], (double)g.text_scale, g.pixel_w, (double)g.viewport_w,
                            (unsigned long long)g.geometry_gen);
                    mzt_renderer_resize(rnd, width, height);
                    mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);
                    return false;
                }
                prev_gen = g.geometry_gen;
                mzt_ui_set_scale(ui, g.text_scale, g.text_scale);
                label_widths[fi] = mzt_measure_text_w(ui, "Smooth Resize!", STYLE_TITLE);
            }
            if (!(label_widths[0] > 0.0f) ||
                label_widths[0] != label_widths[1] ||
                label_widths[1] != label_widths[2]) {
                fprintf(stderr, "smoke-layout: 14-unit label width jittered at 125%% (%.4f vs %.4f vs %.4f)\n",
                        (double)label_widths[0], (double)label_widths[1], (double)label_widths[2]);
                mzt_renderer_resize(rnd, width, height);
                mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);
                return false;
            }
            mzt_renderer_resize(rnd, width, height);
            mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);
            mzt_ui_set_scale(ui, 1.0f, 1.0f);

            /* S3+S4: renderer geometry-snapshot submit + wake callback registration/teardown. */
            smoke_wake_state rnd_wake;
            atomic_init(&rnd_wake.flags, 0U);
            atomic_init(&rnd_wake.last_gen, UINT64_C(0));
            mzt_renderer_set_wake_callback(rnd, smoke_wake_cb, &rnd_wake);
            ush_geometry_snapshot cur_g = mzt_renderer_geometry(rnd);
            if (!mzt_ui_build_frame_viewport(ui, cur_g.viewport_w, cur_g.viewport_h, st, rnd, &uf) ||
                !mzt_renderer_draw_for_geometry(rnd, &uf, &cur_g, false, false)) {
                mzt_ui_post_draw_scrub(ui);
                mzt_renderer_set_wake_callback(rnd, NULL, NULL);
                fprintf(stderr, "smoke-layout: mzt_renderer_draw_for_geometry failed\n");
                return false;
            }
            mzt_ui_post_draw_scrub(ui);
            mzt_renderer_set_wake_callback(rnd, NULL, NULL);

            /* Offscreen ush_host render-thread stale-frame drop & wake callback verification. */
            size_t face_count = 0U;
            const umber_face *faces = mzt_renderer_faces(rnd, &face_count);
            ush_host_config ocfg = ush_host_config_default();
            ocfg.width = 800;
            ocfg.height = 600;
            ocfg.backend = USH_BACKEND_CPU;
            ocfg.offscreen = true;
            ocfg.use_render_thread = true;
            ocfg.max_pending_upload_bytes = 4U;
            ocfg.faces = faces;
            ocfg.face_count = face_count;
            ush_host *ohost = NULL;
            if (ush_host_open(&ocfg, &ohost) != USH_OK || ohost == NULL) {
                fprintf(stderr, "smoke-layout: offscreen ush_host_open failed\n");
                return false;
            }
            if (ush_host_governor_enabled(ohost)) {
                ush_host_close(ohost);
                fprintf(stderr, "smoke-layout: offscreen ush_host enabled governor by default\n");
                return false;
            }
            smoke_wake_state host_wake;
            atomic_init(&host_wake.flags, 0U);
            atomic_init(&host_wake.last_gen, UINT64_C(0));
            ush_host_set_typed_wake_callback(ohost, smoke_wake_cb, &host_wake);
            ush_geometry_snapshot stale_snap = ush_host_geometry(ohost);
            if (!ush_host_note_geometry_change(ohost, 801, 600, 1001, 750)) {
                ush_host_set_typed_wake_callback(ohost, NULL, NULL);
                ush_host_close(ohost);
                fprintf(stderr, "smoke-layout: ush_host_note_geometry_change returned false\n");
                return false;
            }
            ush_geometry_snapshot fresh_snap;
            (void)ush_host_begin_frame(ohost, &fresh_snap);
            if (fresh_snap.text_scale != 1.25f ||
                fabsf(fresh_snap.viewport_w - (1001.0f / 1.25f)) > 0.001f ||
                fresh_snap.geometry_gen <= stale_snap.geometry_gen) {
                ush_host_set_typed_wake_callback(ohost, NULL, NULL);
                ush_host_close(ohost);
                fprintf(stderr, "smoke-layout: ush_host fresh geometry mismatch (ts=%.4f vw=%.3f gen=%llu)\n",
                        (double)fresh_snap.text_scale, (double)fresh_snap.viewport_w,
                        (unsigned long long)fresh_snap.geometry_gen);
                return false;
            }
            umber_frame empty_f = {0};
            empty_f.clear = MZT_RGBA(24, 24, 28, 255);
            if (ush_host_submit_frame_for_geometry(ohost, &empty_f, &stale_snap) != USH_OK ||
                ush_host_wait_idle_timeout(ohost, UINT64_C(1000000000)) != USH_OK) {
                ush_host_set_typed_wake_callback(ohost, NULL, NULL);
                ush_host_close(ohost);
                fprintf(stderr, "smoke-layout: ush_host stale submit/wait failed\n");
                return false;
            }
            ush_host_stats hst;
            memset(&hst, 0, sizeof(hst));
            ush_host_stats_get(ohost, &hst);
            uint32_t flags = atomic_load_explicit(&host_wake.flags, memory_order_acquire);
            uint64_t wgen = atomic_load_explicit(&host_wake.last_gen, memory_order_acquire);
            bool stale_ok = hst.stale_frame_drops > 0U && (flags & USH_WAKE_REDRAW) != 0U &&
                            (ush_host_take_wake_flags(ohost) & USH_WAKE_REDRAW) != 0U &&
                            wgen == fresh_snap.geometry_gen;
            uint8_t pixel[8] = {0xff, 0x88, 0x44, 0xff};
            uint64_t retire_before = ush_host_image_retire_seq(ohost);
            bool image_ok = ush_host_set_image(ohost, 1U, 2, 1, pixel) == USH_ERR_BUSY &&
                            ush_host_set_image(ohost, 1U, 1, 1, pixel) == USH_OK;
            if (image_ok) {
                ush_host_purge_images(ohost);
                image_ok = ush_host_wait_idle_timeout(ohost, UINT64_C(1000000000)) == USH_OK &&
                           ush_host_image_retire_seq(ohost) >= retire_before + 2U &&
                           (ush_host_take_wake_flags(ohost) & USH_WAKE_RETIREMENT) != 0U &&
                           (atomic_load(&host_wake.flags) & USH_WAKE_RETIREMENT) != 0U;
            }
            bool resume_ok = smoke_host_resume(ohost, ui, &empty_f);
            ush_host_set_typed_wake_callback(ohost, NULL, NULL);
            ush_host_close(ohost);
            bool poll_ok = smoke_poll_vulkan_record(rnd) && smoke_coalesced_wait();
            if (!stale_ok || !image_ok || !resume_ok || !poll_ok) {
                fprintf(stderr, "smoke-layout: host contract failed (stale=%d image=%d resume=%d poll=%d)\n",
                        stale_ok, image_ok, resume_ok, poll_ok);
                return false;
            }
        }

        /* Persistent error toast: pushed IPC error must render in crimson error style and survive subsequent updates. */
        mzt_ipc *err_ipc = mzt_ipc_create();
        if (err_ipc == NULL) return false;
        mzt_ipc_load_demo_fixture(err_ipc);
        ui->seen_ipc_notice_seq = 0ULL;
        mzt_ui_set_notice(ui, "");
        mzt_ipc_push_notice(err_ipc, "extension-catalogue-action", "Stream token expired",
                            "auth_expired", true, false, 7000);
        const mzt_ipc_state *est = mzt_ipc_get_state(err_ipc);
        bool err_ok = (est->notice_seq == 1ULL) && est->notice_is_error &&
                      mzt_ui_build_frame(ui, width, height, est, rnd, &uf) &&
                      ui->status_notice_is_error &&
                      strcmp(ui->status_notice, "Stream token expired") == 0 &&
                      ui->popup_toast_rect.visible;
        bool has_err_border = false;
        for (uint32_t k = 0U; err_ok && k < uf.count; ++k) {
            if (uf.commands[k].element == (uint32_t)ID_TOAST_BUBBLE &&
                uf.commands[k].kind == UMBER_BORDER &&
                uf.commands[k].colour == ui->theme->err_red) {
                has_err_border = true;
                break;
            }
        }
        err_ok = err_ok && has_err_border;
        /* Unrelated successful action must NOT wipe the persistent error toast. */
        (void)mzt_ipc_volume(err_ipc, 62.0);
        err_ok = err_ok &&
                 est->notice_seq == 1ULL && est->notice_is_error &&
                 mzt_ui_build_frame(ui, width, height, est, rnd, &uf) &&
                 ui->status_notice_is_error &&
                 strcmp(ui->status_notice, "Stream token expired") == 0 &&
                 ui->popup_toast_rect.visible;
        mzt_ui_set_notice(ui, "");
        ui->seen_ipc_notice_seq = st->notice_seq;
        mzt_ipc_destroy(err_ipc);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        if (!err_ok) {
            fprintf(stderr, "smoke-layout: error_toast_persist_ok failed (border=%d)\n",
                    has_err_border ? 1 : 0);
            return false;
        }
    }

    /* 35. Slice B: Extensions artwork handles, Pin #1 multi-select, Pin #6 deliverable playability & card play overlay,
     *     Pin #3 detail hero primary+overflow & detail-root action dispatch, single non-duplicated breadcrumb,
     *     unified 1-row Hub Header & customization persistence, horizontal carousels, and 8-column CatalogueTrackTable */
    {
        bool sb_ok = true;
        char sock_path[108];
        snprintf(sock_path, sizeof(sock_path), "/tmp/mzt-smoke-sb-%ld.sock", (long)getpid());
        (void)unlink(sock_path);
        int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
        int pfd = -1;
        mzt_ipc *sb_ipc = NULL;
        char wire_buf[16384];

        if (lfd < 0) {
            fprintf(stderr, "smoke-layout: slice-b socket failed\n");
            sb_ok = false;
        } else {
            struct sockaddr_un addr;
            memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            cat_copy(addr.sun_path, sizeof(addr.sun_path), sock_path);
            if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 2) != 0) {
                fprintf(stderr, "smoke-layout: slice-b bind/listen failed (%d)\n", errno);
                sb_ok = false;
            } else {
                (void)fcntl(lfd, F_SETFL, O_NONBLOCK);
                sb_ipc = mzt_ipc_create();
                if (sb_ipc == NULL || !mzt_ipc_connect(sb_ipc, sock_path)) {
                    fprintf(stderr, "smoke-layout: slice-b connect failed\n");
                    sb_ok = false;
                } else {
                    for (int tries = 0; tries < 20 && pfd < 0; ++tries) {
                        pfd = accept(lfd, NULL, NULL);
                        if (pfd < 0) SDL_Delay(2);
                    }
                    if (pfd < 0) {
                        fprintf(stderr, "smoke-layout: slice-b accept failed\n");
                        sb_ok = false;
                    } else {
                        (void)fcntl(pfd, F_SETFL, O_NONBLOCK);
                    }
                }
            }
        }

        if (sb_ok) {
            /* Drain hello/subscribe/status/queue/diagnostics and reply in FIFO order */
            (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
            (void)smoke_peer_send_and_poll(pfd, sb_ipc,
                "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":false,\"store_generation\":\"sb1\",\"incarnation\":1}");
            (void)smoke_peer_send_and_poll(pfd, sb_ipc, "{\"ok\":true,\"subscribed\":true}");
            (void)smoke_peer_send_and_poll(pfd, sb_ipc,
                "{\"ok\":true,\"state\":\"Playing\",\"volume\":70,\"current_path\":\"muzaiten-ext:mock-ext/trk-1\"}");
            (void)smoke_peer_send_and_poll(pfd, sb_ipc, "{\"ok\":true,\"items\":[],\"total\":0}");
            (void)smoke_peer_send_and_poll(pfd, sb_ipc, "{\"ok\":true}");

            /* Request extensions list + open catalogue route and feed REAL runtime JSON */
            (void)mzt_ipc_fetch_extensions_list(sb_ipc);
            (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
            (void)smoke_peer_send_and_poll(pfd, sb_ipc,
                "{\"ok\":true,\"extensions\":[{\"id\":\"mock-ext\",\"name\":\"Mock Stream\",\"version\":\"1.0\","
                "\"state\":\"running\",\"enabled\":true,\"connected\":true,\"has_catalogue\":true,"
                "\"can_invoke_actions\":true,"
                "\"granted\":[\"catalogue\",\"connections\"],"
                "\"account_label\":\"Mock Listener\",\"account_handle\":\"@mock\","
                "\"connections\":[{\"connection\":\"conn-1\",\"generation\":1,\"connected\":true,\"retired\":false,"
                "\"account_label\":\"Mock Listener\",\"account_handle\":\"@mock\"}],"
                "\"destinations\":["
                "{\"id\":\"home\",\"label\":\"Home\",\"kind\":\"home\",\"searchable\":true},"
                "{\"id\":\"mixes\",\"label\":\"Mixes\",\"kind\":\"feed\",\"searchable\":false},"
                "{\"id\":\"explore\",\"label\":\"Explore\",\"kind\":\"feed\",\"searchable\":false},"
                "{\"id\":\"library\",\"label\":\"Library\",\"kind\":\"library\",\"searchable\":false},"
                "{\"id\":\"playlists\",\"label\":\"Playlists\",\"kind\":\"playlists\",\"searchable\":false},"
                "{\"id\":\"liked\",\"label\":\"Liked Songs\",\"kind\":\"liked\",\"searchable\":false},"
                "{\"id\":\"history\",\"label\":\"History\",\"kind\":\"history\",\"searchable\":false}],"
                "\"actions\":["
                "{\"id\":\"play-collection\",\"label\":\"Play collection\",\"placement\":\"catalogue\",\"catalogue\":{}},"
                "{\"id\":\"play-collection-next\",\"label\":\"Play next\",\"placement\":\"catalogue\",\"catalogue\":{}},"
                "{\"id\":\"enqueue-collection\",\"label\":\"Add to queue\",\"placement\":\"catalogue\",\"catalogue\":{}},"
                "{\"id\":\"start-radio\",\"label\":\"Start radio\",\"placement\":\"catalogue\",\"catalogue\":{}},"
                "{\"id\":\"sync-now\",\"label\":\"Sync catalogue\",\"placement\":\"extensions-menu\"}"
                "]}]}");

            (void)mzt_ipc_ext_catalogue_open(sb_ipc, "mock-ext", "home");
            (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
            (void)smoke_peer_send_and_poll(pfd, sb_ipc,
                "{\"ok\":true,\"route_id\":\"route-sliceb-1\",\"extension_id\":\"mock-ext\","
                "\"destination\":\"home\",\"connection_id\":\"conn-1\"}");
            (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));

            /* Build a 2-section browse page with 10 cards in shelf 0 + 6 cards in shelf 1:
             * item 0: playable="unknown", deliverable=true (Pin #6!) + artwork.handle="hdl-0"
             * item 1: kind="playlist", playable="unknown", deliverable=false, title="mus.7" (playable collection!)
             * item 2: kind="artist", playable="unplayable", deliverable=false (NOT playable!)
             * items 3..15: playable tracks/albums */
            char page_json[12288];
            snap_buf pj = {page_json, sizeof(page_json), 0U};
            sb_append_raw(&pj, "{\"ok\":true,\"route_id\":\"route-sliceb-1\",\"serial\":10,\"destination\":\"home\","
                               "\"session\":{\"connection_id\":\"conn-1\"},\"items\":[");
            for (int i = 0; i < 16; ++i) {
                const char *kind = (i == 1) ? "playlist" : (i == 2 ? "artist" : "track");
                const char *playable_str = (i == 0 || i == 1) ? "unknown" : (i == 2 ? "unplayable" : "playable");
                const char *deliv_str = (i == 0 || i >= 3) ? "true" : "false";
                const char *title = (i == 1) ? "mus.7" : NULL;
                char tbuf[48];
                if (title == NULL) { snprintf(tbuf, sizeof(tbuf), "Item %d", i); title = tbuf; }
                sb_append_fmt(&pj,
                    "%s{\"kind\":\"%s\",\"title\":\"%s\",\"artist\":\"Studio Artist\","
                    "\"playable\":\"%s\",\"deliverable\":%s,"
                    "\"source\":{\"service\":\"mock\",\"item\":\"%s\",\"key\":\"k-%d\"},"
                    "\"delivering_key\":\"dk-%d\","
                    "\"artwork\":{\"ref\":\"art-%d\",\"handle\":\"hdl-%d\"}}",
                    i == 0 ? "" : ",", kind, title, playable_str, deliv_str, kind, i, i, i, i);
            }
            sb_append_raw(&pj, "],\"presentation\":{\"components\":["
                               "{\"kind\":\"grid\",\"title\":\"Listen again\",\"rows\":[0,1,2,3,4,5,6,7,8,9]},"
                               "{\"kind\":\"grid\",\"title\":\"Quick picks\",\"rows\":[10,11,12,13,14,15]}"
                               "]}}");
            (void)smoke_peer_send_and_poll(pfd, sb_ipc, page_json);

            const mzt_ipc_state *sbst = mzt_ipc_get_state(sb_ipc);
            /* Verify Pin #6 JSON parsing: item 0 playable=="unknown" + deliverable==true => playable==true & artwork_handle=="hdl-0" */
            bool parse_ok = (sbst->conn == MZT_CONN_CONNECTED) &&
                            sbst->ext_route_open &&
                            strcmp(sbst->ext_route_id, "route-sliceb-1") == 0 &&
                            sbst->ext_item_count == 16U &&
                            sbst->ext_items[0].deliverable &&
                            sbst->ext_items[0].playable &&
                            strcmp(sbst->ext_items[0].artwork_handle, "hdl-0") == 0 &&
                            !sbst->ext_items[1].deliverable && !sbst->ext_items[1].playable &&
                            !sbst->ext_items[2].deliverable && !sbst->ext_items[2].playable;
            if (!parse_ok) {
                fprintf(stderr, "smoke-layout: slice-b parse_ext_item deliverable/artwork_handle failed\n");
                sb_ok = false;
            }

            if (sb_ok) {
                mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
                mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
                mzt_close_all_popups(ui);
                mzt_ext_nav_clear(ui);
                mzt_ext_sel_clear(ui);
                ui->ext_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->ext_smooth);
                ui->ext_subtab = 0;
                cat_copy(ui->ext_active_dest, sizeof(ui->ext_active_dest), "home");
                cat_copy(ui->live_ext_opened_id, sizeof(ui->live_ext_opened_id), "mock-ext");
                cat_copy(ui->live_ext_dest_sent, sizeof(ui->live_ext_dest_sent), "home");
                ui->live_ext_subtab_sent = 0;
                ui->live_ext_list_requested = true;
                mzt_ext_sec_set_scroll_x(ui, 0, 0.0, 0.0);

                sb_ok = mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf) &&
                        validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "slice-b-browse");

                /* 35a. Unified 1-row Hub Header check */
                gishur_box b_sh = {0}, b_bk = {0}, b_fw = {0}, b_ti = {0}, b_db = {0}, b_sb = {0}, b_sbtn = {0}, b_ac = {0}, b_mo = {0};
                bool hdr_ok = mzt_find_box(&ui->last_gframe, ID_EXT_SUBHDR, &b_sh) &&
                              mzt_find_box(&ui->last_gframe, ID_EXT_BACK, &b_bk) &&
                              mzt_find_box(&ui->last_gframe, ID_EXT_FORWARD, &b_fw) &&
                              !mzt_find_box(&ui->last_gframe, ID_EXT_TITLE, &b_ti) &&
                              mzt_find_box(&ui->last_gframe, ID_EXT_DEST_BAR, &b_db) &&
                              mzt_find_box(&ui->last_gframe, ID_EXT_SEARCH_BOX, &b_sb) &&
                              !mzt_find_box(&ui->last_gframe, ID_EXT_SEARCH_BTN, &b_sbtn) &&
                              mzt_find_box(&ui->last_gframe, ID_EXT_ACCT_BTN, &b_ac) &&
                              !mzt_find_box(&ui->last_gframe, ID_EXT_MORE_BTN, &b_mo) &&
                              b_sh.height <= 42.0f &&
                              b_bk.width == 26.0f && b_fw.width == 26.0f &&
                              b_ac.width == 28.0f && b_ac.height == 28.0f &&
                              fabsf(b_bk.y - b_ac.y) <= 4.0f &&
                              fabsf(b_db.y - b_sb.y) <= 4.0f &&
                              !smoke_frame_has_text(&uf, 0U, "\xE2\x80\x94");
                if (!hdr_ok) {
                    fprintf(stderr, "smoke-layout: slice-b unified 1-row hub header failed (h=%.1f)\n", (double)b_sh.height);
                    sb_ok = false;
                }

                /* 35b. Hub popover via circular avatar button + Customize tabs/shelves persistence round-trip */
                if (sb_ok) {
                    send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                      b_ac.x + b_ac.width * 0.5f, b_ac.y + b_ac.height * 0.5f, 1U);
                    bool hub_menu_ok = ui->ctx_menu.open && ui->ctx_menu.is_ext_hub &&
                                       ui->ctx_menu.has_hub_account_card && ui->ctx_menu.count >= 4;
                    bool has_cust_tabs = false, has_cust_shelves = false, has_manage = false;
                    for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
                        if (strcmp(ui->ctx_menu.items[ci].label, "Customize extension tabs...") == 0) has_cust_tabs = true;
                        if (strcmp(ui->ctx_menu.items[ci].label, "Customize page shelves...") == 0) has_cust_shelves = true;
                        if (strcmp(ui->ctx_menu.items[ci].label, "Manage extensions...") == 0) has_manage = true;
                    }
                    mzt_ctx_menu_close(ui);
                    /* Hide "mixes" tab & shelf "quick picks", save, clear ONLY in-memory counts (simulating restart), reload, and verify */
                    mzt_ext_dest_set_hidden(ui, "mock-ext", "mixes", true);
                    mzt_ext_shelf_set_hidden(ui, "mock-ext", "home", "quick picks", true);
                    mzt_ext_prefs_save(ui);
                    for (int pi = 0; pi < ui->ext_tab_pref_count; ++pi) ui->ext_tab_prefs[pi].hidden_count = 0;
                    for (int pi = 0; pi < ui->ext_shelf_pref_count; ++pi) ui->ext_shelf_prefs[pi].hidden_count = 0;
                    mzt_ext_prefs_load(ui);
                    bool prefs_ok = mzt_ext_dest_is_hidden(ui, "mock-ext", "mixes") &&
                                    mzt_ext_shelf_is_hidden(ui, "mock-ext", "home", "quick picks");
                    /* Restore defaults for subsequent tests */
                    mzt_ext_dest_reset(ui, "mock-ext");
                    mzt_ext_shelves_show_all(ui, "mock-ext", "home");
                    mzt_ext_prefs_save(ui);
                    if (!hub_menu_ok || !has_cust_tabs || !has_cust_shelves || !has_manage || !prefs_ok) {
                        fprintf(stderr, "smoke-layout: slice-b hub menu/prefs failed (m=%d t=%d s=%d mg=%d p=%d)\n",
                                hub_menu_ok, has_cust_tabs, has_cust_shelves, has_manage, prefs_ok);
                        sb_ok = false;
                    }
                }

                /* 35c. Pin #6 / #25 card play overlay hit target (44x44, ONLY when hovered/selected and playable) */
                if (sb_ok) {
                    float prev_mx = ui->mouse_x, prev_my = ui->mouse_y;
                    ui->mouse_x = 0.0f;
                    ui->mouse_y = 0.0f;
                    mzt_ext_sel_clear(ui);
                    (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                    gishur_box play0 = {0}, play1 = {0}, card0 = {0}, card1 = {0}, card2 = {0}, card4 = {0};
                    bool any_play_idle = false;
                    bool has_p0 = false, has_p1 = false, has_p2 = false;
                    bool has_c0 = false, has_c1 = false, has_c2 = false, has_c4 = false;
                    for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                        const mzt_ext_hit *h = &ui->ext_hits[hi];
                        if (h->kind == MZT_EXT_HIT_CARD_PLAY) {
                            any_play_idle = true;
                        } else if (h->kind == MZT_EXT_HIT_CARD) {
                            if (h->index == 0) { has_c0 = true; card0 = h->rect; }
                            if (h->index == 1) { has_c1 = true; card1 = h->rect; }
                            if (h->index == 2) { has_c2 = true; card2 = h->rect; }
                            if (h->index == 4) { has_c4 = true; card4 = h->rect; }
                        }
                    }
                    if (has_c0) {
                        ui->mouse_x = card0.x + 12.0f;
                        ui->mouse_y = card0.y + 12.0f;
                        (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                        for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                            const mzt_ext_hit *h = &ui->ext_hits[hi];
                            if (h->kind == MZT_EXT_HIT_CARD_PLAY && h->index == 0) { has_p0 = true; play0 = h->rect; }
                        }
                    }
                    if (has_c1) {
                        ui->mouse_x = card1.x + 12.0f;
                        ui->mouse_y = card1.y + 12.0f;
                        (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                        for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                            const mzt_ext_hit *h = &ui->ext_hits[hi];
                            if (h->kind == MZT_EXT_HIT_CARD_PLAY && h->index == 1) { has_p1 = true; play1 = h->rect; }
                        }
                    }
                    if (has_c2) {
                        ui->mouse_x = card2.x + 12.0f;
                        ui->mouse_y = card2.y + 12.0f;
                        (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                        for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                            const mzt_ext_hit *h = &ui->ext_hits[hi];
                            if (h->kind == MZT_EXT_HIT_CARD_PLAY && h->index == 2) { has_p2 = true; }
                        }
                    }
                    ui->mouse_x = prev_mx;
                    ui->mouse_y = prev_my;
                    bool overlay_ok = !any_play_idle && has_p0 && has_p1 && !has_p2 &&
                                      fabsf(play0.width - 44.0f) < 0.5f && fabsf(play0.height - 44.0f) < 0.5f &&
                                      fabsf(play1.width - 44.0f) < 0.5f && fabsf(play1.height - 44.0f) < 0.5f &&
                                      has_c0 && has_c1 && has_c2 && has_c4;
                    if (!overlay_ok) {
                        fprintf(stderr, "smoke-layout: slice-b card play overlay presence failed (idle=%d p0=%d(%.0fx%.0f) p1=%d(%.0fx%.0f) p2=%d)\n",
                                any_play_idle, has_p0, play0.width, play0.height, has_p1, play1.width, play1.height, has_p2);
                        sb_ok = false;
                    }

                    /* Click play overlay on item 0 -> sends play_now, does NOT navigate into detail */
                    if (sb_ok) {
                        ui->mouse_x = card0.x + 12.0f;
                        ui->mouse_y = card0.y + 12.0f;
                        (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                          play0.x + play0.width * 0.5f, play0.y + play0.height * 0.5f, 1U);
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        bool qp0_ok = (strstr(wire_buf, "\"extension-catalogue-direct-action\"") != NULL) &&
                                      (strstr(wire_buf, "\"action\":\"play_now\"") != NULL) &&
                                      (strstr(wire_buf, "\"extension-catalogue-detail\"") == NULL) &&
                                      (ui->ext_nav_count == 0);
                        /* Click play overlay on collection item 1 -> sends play-collection, does NOT open detail */
                        ui->mouse_x = card1.x + 12.0f;
                        ui->mouse_y = card1.y + 12.0f;
                        (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                        send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                          play1.x + play1.width * 0.5f, play1.y + play1.height * 0.5f, 1U);
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        bool qp1_ok = (strstr(wire_buf, "\"extension-catalogue-direct-action\"") != NULL) &&
                                      (strstr(wire_buf, "\"action\":\"play-collection\"") != NULL) &&
                                      (ui->ext_nav_count == 0);
                        ui->mouse_x = prev_mx;
                        ui->mouse_y = prev_my;
                        if (!qp0_ok || !qp1_ok) {
                            fprintf(stderr, "smoke-layout: slice-b card play overlay click failed (qp0=%d qp1=%d wire=%s)\n",
                                    qp0_ok, qp1_ok, wire_buf);
                            sb_ok = false;
                        }
                    }

                    /* 35d. Pin #1 Multi-select: single click selects without auto-play; Shift/Ctrl/Ctrl+Shift/Ctrl+A/Right-click */
                    if (sb_ok) {
                        SDL_Keymod prev_mod = SDL_GetModState();
                        mzt_ext_sel_clear(ui);
                        (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        /* Single click on card 0 (upper-left away from play overlay) -> selects ONLY, zero IPC play/detail! */
                        SDL_SetModState(SDL_KMOD_NONE);
                        send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT, card0.x + 12.0f, card0.y + 12.0f, 1U);
                        (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        bool sel_single_ok = (mzt_ext_sel_count(ui) == 1U) && mzt_ext_sel_contains(ui, 0) &&
                                             (ui->ext_nav_count == 0) && (wire_buf[0] == '\0');
                        /* Shift-click card 2 -> range {0,1,2} */
                        SDL_SetModState(SDL_KMOD_LSHIFT);
                        send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT, card2.x + 12.0f, card2.y + 12.0f, 1U);
                        bool sel_shift_ok = (mzt_ext_sel_count(ui) == 3U) &&
                                            mzt_ext_sel_contains(ui, 0) && mzt_ext_sel_contains(ui, 1) && mzt_ext_sel_contains(ui, 2);
                        /* Ctrl-click card 1 -> toggles off 1 => {0,2} */
                        SDL_SetModState(SDL_KMOD_LCTRL);
                        send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT, card1.x + 12.0f, card1.y + 12.0f, 1U);
                        bool sel_ctrl_ok = (mzt_ext_sel_count(ui) == 2U) &&
                                           mzt_ext_sel_contains(ui, 0) && !mzt_ext_sel_contains(ui, 1) && mzt_ext_sel_contains(ui, 2);
                        /* Ctrl+Shift-click card 4 -> unions range {1..4} or {2..4} with existing {0,2} */
                        SDL_SetModState((SDL_Keymod)(SDL_KMOD_LCTRL | SDL_KMOD_LSHIFT));
                        send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT, card4.x + 12.0f, card4.y + 12.0f, 1U);
                        bool sel_cs_ok = (mzt_ext_sel_count(ui) >= 4U) &&
                                         mzt_ext_sel_contains(ui, 0) && mzt_ext_sel_contains(ui, 2) && mzt_ext_sel_contains(ui, 4);
                        SDL_SetModState(SDL_KMOD_NONE);
                        /* Right-click inside selected card 2 preserves multi-selection & dispatches multi-row enqueue! */
                        bool rclick_ok = mzt_ui_open_context_menu_at(ui, card2.x + 12.0f, card2.y + 12.0f, sbst) &&
                                         (mzt_ext_sel_count(ui) >= 4U);
                        int enq_idx = -1;
                        for (int ci = 0; rclick_ok && ci < ui->ctx_menu.count; ++ci) {
                            if (strcmp(ui->ctx_menu.items[ci].label, "Add to Queue") == 0) { enq_idx = ci; break; }
                        }
                        bool multi_enq_ok = false;
                        if (rclick_ok && enq_idx >= 0) {
                            (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                            (void)mzt_ui_invoke_ctx_action(ui, enq_idx, sb_ipc, NULL);
                            (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                            multi_enq_ok = (strstr(wire_buf, "\"action\":\"enqueue\"") != NULL) &&
                                           (strstr(wire_buf, "\"rows\":[0,") != NULL);
                        }
                        mzt_ctx_menu_close(ui);
                        /* Ctrl+A selects all 10 items in section 0 */
                        send_key_ev(ui, sb_ipc, SDLK_A, SDL_KMOD_LCTRL);
                        bool ctrl_a_ok = (mzt_ext_sel_count(ui) == 10U);
                        /* Keyboard Down / Shift+Down */
                        mzt_ext_sel_set_single(ui, 0, 16U);
                        send_key_ev(ui, sb_ipc, SDLK_DOWN, SDL_KMOD_NONE);
                        bool kb_down_ok = (mzt_ext_sel_count(ui) == 1U && mzt_ext_sel_focus(ui) == 1);
                        send_key_ev(ui, sb_ipc, SDLK_DOWN, SDL_KMOD_LSHIFT);
                        bool kb_sdown_ok = (mzt_ext_sel_count(ui) == 2U && mzt_ext_sel_contains(ui, 1) && mzt_ext_sel_contains(ui, 2));
                        SDL_SetModState(prev_mod);

                        if (!sel_single_ok || !sel_shift_ok || !sel_ctrl_ok || !sel_cs_ok ||
                            !rclick_ok || !multi_enq_ok || !ctrl_a_ok || !kb_down_ok || !kb_sdown_ok) {
                            fprintf(stderr, "smoke-layout: slice-b multi-select failed (s1=%d sh=%d ct=%d cs=%d rc=%d mq=%d ca=%d dn=%d sdn=%d)\n",
                                    sel_single_ok, sel_shift_ok, sel_ctrl_ok, sel_cs_ok,
                                    rclick_ok, multi_enq_ok, ctrl_a_ok, kb_down_ok, kb_sdown_ok);
                            sb_ok = false;
                        }
                    }

                    /* 35e. Horizontal carousel scroll on multi-section grid shelf (wheel.x, Shift+wheel.y, and > button) */
                    if (sb_ok) {
                        bool car_ok = (ui->ext_carousel_count >= 1) && (mzt_ext_sec_get_max_scroll_x(ui, 0) > 144.0);
                        gishur_box cz = ui->ext_carousel_count > 0 ? ui->ext_carousels[0].rect : card0;
                        SDL_Keymod prev_mod = SDL_GetModState();
                        SDL_SetModState(SDL_KMOD_NONE);
                        send_wheel_ev(ui, sb_ipc, cz.x + 40.0f, cz.y + 40.0f, 1.0f, 0.0f);
                        bool wheel_glides = mzt_ui_is_animating(ui);
                        smoke_drain_scroll(ui, mzt_now_ms());
                        double sx1 = mzt_ext_sec_get_scroll_x(ui, 0);
                        SDL_SetModState(SDL_KMOD_LSHIFT);
                        send_wheel_ev(ui, sb_ipc, cz.x + 40.0f, cz.y + 40.0f, 0.0f, -1.0f);
                        bool shift_glides = mzt_ui_is_animating(ui);
                        smoke_drain_scroll(ui, mzt_now_ms());
                        double sx2 = mzt_ext_sec_get_scroll_x(ui, 0);
                        SDL_SetModState(prev_mod);
                        /* Hover carousel so > button renders, then click MZT_EXT_HIT_CAROUSEL_NEXT */
                        ui->mouse_x = cz.x + 60.0f;
                        ui->mouse_y = cz.y + 40.0f;
                        (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                        gishur_box nxt_b = {0};
                        bool has_nxt = false;
                        for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                            if (ui->ext_hits[hi].kind == MZT_EXT_HIT_CAROUSEL_NEXT && ui->ext_hits[hi].index == 0) {
                                has_nxt = true; nxt_b = ui->ext_hits[hi].rect; break;
                            }
                        }
                        if (has_nxt) {
                            send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                              nxt_b.x + nxt_b.width * 0.5f, nxt_b.y + nxt_b.height * 0.5f, 1U);
                        }
                        smoke_drain_scroll(ui, mzt_now_ms());
                        double sx3 = mzt_ext_sec_get_scroll_x(ui, 0);
                        if (!car_ok || !wheel_glides || !shift_glides || sx1 != 144.0 || !(sx2 > sx1) || !has_nxt || !(sx3 > sx2)) {
                            fprintf(stderr, "smoke-layout: slice-b carousel scroll failed (ok=%d sx=%.1f/%.1f/%.1f nxt=%d)\n",
                                    car_ok, sx1, sx2, sx3, has_nxt);
                            sb_ok = false;
                        }

                        /* 35e-2. Unified horizontal carousel overlay scrollbar: 2px resting -> 10px hover + 1:1 mouse drag */
                        if (sb_ok) {
                            mzt_overlay_scrollbar *csb = mzt_ext_sec_get_sb(ui, 0);
                            bool hsb_ok = (csb != NULL && csb->last_max_scroll > 40.0);
                            if (hsb_ok) {
                                /* Resting state: move pointer outside bottom 16px ghost zone, rebuild, check 2px height */
                                ui->mouse_x = cz.x + 20.0f;
                                ui->mouse_y = cz.y + 10.0f;
                                (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                                bool rest_ok = !csb->hovered && !csb->dragging;
                                bool found_rest_2px = false;
                                mzt_sb_rect exp_hr = {0};
                                (void)mzt_overlay_sb_h_handle_rect(csb->last_vp, mzt_ext_sec_get_scroll_x(ui, 0),
                                                                   csb->last_max_scroll, csb->last_page_h, &exp_hr);
                                float sx_sc = ui->scale_x > 0.0f ? ui->scale_x : 1.0f;
                                float sy_sc = ui->scale_y > 0.0f ? ui->scale_y : 1.0f;
                                for (size_t ci = 0U; ci < ui->cmd_count; ++ci) {
                                    const umber_command *c = &ui->cmds[ci];
                                    if (c->kind == UMBER_FILL &&
                                        fabsf(c->x / sx_sc - exp_hr.x) < 1.5f &&
                                        fabsf(c->w / sx_sc - exp_hr.w) < 1.5f &&
                                        fabsf(c->h / sy_sc - MZT_OVERLAY_SB_IDLE_W) < 0.5f) {
                                        found_rest_2px = true;
                                        break;
                                    }
                                }
                                /* Bottom pixel of a carousel card MUST select the card and NOT trigger scrollbar */
                                gishur_box bot_card = {0};
                                int bot_card_idx = -1;
                                for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                                    if (ui->ext_hits[hi].kind == MZT_EXT_HIT_CARD && ui->ext_hits[hi].aux == 0) {
                                        bot_card = ui->ext_hits[hi].rect;
                                        bot_card_idx = ui->ext_hits[hi].index;
                                        break;
                                    }
                                }
                                bool bot_card_ok = false;
                                if (bot_card_idx >= 0) {
                                    mzt_ext_sel_clear(ui);
                                    float bcx = bot_card.x + bot_card.width * 0.5f;
                                    float bcy = bot_card.y + bot_card.height - 1.0f;
                                    send_mouse_move_ev(ui, sb_ipc, bcx, bcy, 0U);
                                    bool not_hov_at_card_bot = !csb->hovered;
                                    send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT, bcx, bcy, 1U);
                                    bool not_drag_at_card_bot = !csb->dragging;
                                    send_mouse_btn_ev(ui, sb_ipc, false, SDL_BUTTON_LEFT, bcx, bcy, 1U);
                                    bot_card_ok = not_hov_at_card_bot && not_drag_at_card_bot &&
                                                  mzt_ext_sel_contains(ui, bot_card_idx);
                                }
                                /* Hover into bottom 16px ghost zone (strictly below card bottom + 2px) -> expands to 10px pill */
                                float gz_x = exp_hr.x + exp_hr.w * 0.5f;
                                float gz_y = csb->last_vp.y + csb->last_vp.h - 4.0f;
                                send_mouse_move_ev(ui, sb_ipc, gz_x, gz_y, 0U);
                                (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                                bool hov_ok = csb->hovered;
                                bool found_hov_10px = false;
                                for (size_t ci = 0U; ci < ui->cmd_count; ++ci) {
                                    const umber_command *c = &ui->cmds[ci];
                                    if (c->kind == UMBER_FILL &&
                                        fabsf(c->x / sx_sc - exp_hr.x) < 1.5f &&
                                        fabsf(c->w / sx_sc - exp_hr.w) < 1.5f &&
                                        fabsf(c->h / sy_sc - MZT_OVERLAY_SB_HANDLE_W) < 0.5f) {
                                        found_hov_10px = true;
                                        break;
                                    }
                                }
                                /* 1:1 mouse thumb drag to the left (and back right) -> scroll_x tracks proportionally */
                                double sx_before = mzt_ext_sec_get_scroll_x(ui, 0);
                                float drag_dx = (sx_before > csb->last_max_scroll * 0.5) ? -48.0f : 48.0f;
                                send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT, gz_x, gz_y, 1U);
                                bool drag_started = csb->dragging;
                                send_mouse_move_ev(ui, sb_ipc, gz_x + drag_dx, gz_y, SDL_BUTTON_LMASK);
                                double sx_after = mzt_ext_sec_get_scroll_x(ui, 0);
                                send_mouse_btn_ev(ui, sb_ipc, false, SDL_BUTTON_LEFT, gz_x + drag_dx, gz_y, 1U);
                                bool drag_ended = !csb->dragging;
                                bool drag_moved = (drag_dx < 0.0f)
                                    ? (sx_after < sx_before - 20.0)
                                    : (sx_after > sx_before + 20.0);
                                if (!rest_ok || !found_rest_2px || !bot_card_ok || !hov_ok || !found_hov_10px ||
                                    !drag_started || !drag_ended || !drag_moved) {
                                    fprintf(stderr,
                                            "smoke-layout: carousel overlay scrollbar failed (rest=%d/%d cardbot=%d hov=%d/%d drag=%d/%d sx=%.1f->%.1f)\n",
                                            rest_ok, found_rest_2px, bot_card_ok, hov_ok, found_hov_10px,
                                            drag_started, drag_ended, sx_before, sx_after);
                                    sb_ok = false;
                                }
                            } else {
                                fprintf(stderr, "smoke-layout: carousel overlay scrollbar missing\n");
                                sb_ok = false;
                            }
                        }
                    }

                    /* 35f. Visible-only extension artwork scheduler passes route_id + artwork_handle + canonical tier (256) */
                    if (sb_ok) {
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        mzt_ui_sync_live_ipc(ui, sb_ipc, mzt_now_ms());
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        bool art_ok = (strstr(wire_buf, "\"command\":\"artwork-sync\"") != NULL) &&
                                      (strstr(wire_buf, "\"route_id\":\"route-sliceb-1\"") != NULL) &&
                                      (strstr(wire_buf, "\"artwork_handle\":\"hdl-") != NULL) &&
                                      (strstr(wire_buf, "\"tier\":256") != NULL) &&
                                      (strstr(wire_buf, "\"priority\":\"viewport\"") != NULL);
                        if (!art_ok) {
                            fprintf(stderr, "smoke-layout: slice-b visible artwork resolve wire check failed (%s)\n", wire_buf);
                            sb_ok = false;
                        }
                    }
                }
            }

            /* 35g. Detail View: duplicate breadcrumb fix, Pin #3 hero primary+overflow & detail-root action dispatch,
             *      Qt fast-path play, collapsible hero, 8-column sortable CatalogueTrackTable, star rating, dynamic wording */
            if (sb_ok) {
                mzt_ext_nav_clear(ui);
                mzt_ext_nav_entry ne;
                memset(&ne, 0, sizeof(ne));
                ne.is_detail = true;
                cat_copy(ne.service, sizeof(ne.service), "mock");
                cat_copy(ne.item_type, sizeof(ne.item_type), "playlist");
                cat_copy(ne.key, sizeof(ne.key), "root-mus7");
                cat_copy(ne.kind, sizeof(ne.kind), "playlist");
                cat_copy(ne.title, sizeof(ne.title), "mus.7");
                /* Push identical entry twice -> must deduplicate to count == 1! */
                (void)mzt_ext_nav_push(ui, &ne);
                (void)mzt_ext_nav_push(ui, &ne);
                bool dedup_nav_ok = (ui->ext_nav_count == 1);

                (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                (void)mzt_ipc_ext_catalogue_detail(sb_ipc, "mock", "playlist", "root-mus7", "playlist");
                (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                if (strstr(wire_buf, "\"extension-catalogue-detail\"") == NULL) {
                    fprintf(stderr, "smoke-layout: slice-b detail wire missing detail cmd: '%s'\n", wire_buf);
                }

                char det_json[12288];
                snap_buf dj = {det_json, sizeof(det_json), 0U};
                sb_append_raw(&dj,
                    "{\"ok\":true,\"route_id\":\"route-sliceb-1\",\"serial\":20,\"detail_dynamic\":true,"
                    "\"has_more\":true,\"next_cursor\":\"cur-2\",\"total_count\":12,"
                    "\"session\":{\"connection_id\":\"conn-1\"},"
                    "\"item\":{\"kind\":\"playlist\",\"title\":\"mus.7\",\"artist\":\"Creator\","
                    "\"released\":\"2026-01-15\",\"playable\":\"unknown\",\"deliverable\":false,"
                    "\"source\":{\"service\":\"mock\",\"item\":\"playlist\",\"key\":\"root-mus7\"},"
                    "\"release\":{\"title\":\"Orig Album\",\"ref\":{\"service\":\"mock\",\"item\":\"album\",\"key\":\"alb-99\"}},"
                    "\"credits\":[{\"name\":\"Creator\",\"artist\":{\"service\":\"mock\",\"item\":\"artist\",\"key\":\"art-99\"}}],"
                    "\"artwork\":{\"ref\":\"art-root\",\"handle\":\"hdl-root\"}},"
                    "\"items\":[");
                for (int i = 0; i < 12; ++i) {
                    sb_append_fmt(&dj,
                        "%s{\"kind\":\"track\",\"title\":\"Track %02d\",\"artist\":\"Band %c\",\"album\":\"LP %d\","
                        "\"released\":\"2025-0%d-10\",\"duration_ms\":%d,\"track_number\":%d,\"effective_rating\":%d,"
                        "\"playable\":\"playable\",\"deliverable\":true,"
                        "\"source\":{\"service\":\"mock\",\"item\":\"track\",\"key\":\"trk-%d\"},"
                        "\"delivering_key\":\"trk-%d\","
                        "\"artwork\":{\"ref\":\"art-t%d\",\"handle\":\"hdl-t%d\"}}",
                        i == 0 ? "" : ",", i + 1, 'A' + (i % 4), (i % 3) + 1, (i % 9) + 1,
                        180000 + i * 7000, i + 1, (i == 0 ? 80 : 0), i, i, i, i);
                }
                sb_append_raw(&dj,
                    "],\"presentation\":{\"components\":["
                    "{\"kind\":\"text\",\"text\":\"Curated ambient and jazz electronics\"},"
                    "{\"kind\":\"action\",\"text\":\"Play now\",\"action\":\"invoke\",\"target\":\"play-collection\",\"action_index\":0,\"action_row\":0},"
                    "{\"kind\":\"action\",\"text\":\"Enqueue all\",\"action\":\"invoke\",\"target\":\"enqueue-collection\",\"action_index\":1,\"action_row\":0},"
                    "{\"kind\":\"action\",\"text\":\"Global action\",\"action\":\"invoke\",\"target\":\"refresh-mix\",\"action_index\":2,\"action_row\":-1}"
                    "]}}");
                (void)smoke_peer_send_and_poll(pfd, sb_ipc, det_json);

                ui->ext_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->ext_smooth);
                ui->ext_sort_col = MZT_CK_TRACK;
                ui->ext_sort_desc = false;
                sb_ok = sb_ok && dedup_nav_ok &&
                        mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf) &&
                        validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "slice-b-detail");

                /* Breadcrumb mus.7 must appear EXACTLY ONCE (never Home > mus.7 > mus.7) */
                int mus7_crumbs = smoke_frame_count_text(&uf, ID_EXT_BREADCRUMBS, "mus.7");
                /* Hero must emit ONLY 1 primary button + 1 overflow (...) button, NOT 3 flat buttons */
                int comp_hits = 0, ov_hits = 0, col_hdr_hits = 0;
                gishur_box primary_b = {0}, ov_b = {0}, title_col_b = {0}, rate0_b = {0};
                bool has_title_col = false, has_rate0 = false;
                for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                    const mzt_ext_hit *h = &ui->ext_hits[hi];
                    if (h->kind == MZT_EXT_HIT_COMP_ACTION) { comp_hits++; primary_b = h->rect; }
                    else if (h->kind == MZT_EXT_HIT_DETAIL_OVERFLOW) { ov_hits++; ov_b = h->rect; }
                    else if (h->kind == MZT_EXT_HIT_LIST_COL_HDR) {
                        col_hdr_hits++;
                        if (h->aux == (int)MZT_CK_TITLE) { has_title_col = true; title_col_b = h->rect; }
                    } else if (h->kind == MZT_EXT_HIT_LIST_RATING && !has_rate0 && h->index == 0) {
                        has_rate0 = true; rate0_b = h->rect;
                    }
                }
                bool hero_layout_ok = (mus7_crumbs == 1) && (comp_hits == 1) && (ov_hits == 1) &&
                                      (ui->layout.ext_track_cols.count == 8) && (col_hdr_hits >= 7) &&
                                      has_title_col && has_rate0 &&
                                      smoke_frame_has_text(&uf, 0U, "Curated ambient") &&
                                      !smoke_frame_has_text(&uf, 0U, "\xE2\x80\x94");
                if (!hero_layout_ok) {
                    fprintf(stderr, "smoke-layout: slice-b detail hero/8col failed (in_det=%d has_root=%d items=%zu secs=%zu acts=%zu load=%d err='%s' crumbs=%d comp=%d ov=%d cols=%d/%d title=%d rate=%d)\n",
                            sbst->ext_in_detail, sbst->ext_has_detail_root, sbst->ext_item_count,
                            sbst->ext_section_count, sbst->ext_action_count, sbst->ext_loading, sbst->ext_error,
                            mus7_crumbs, comp_hits, ov_hits, ui->layout.ext_track_cols.count, col_hdr_hits, has_title_col, has_rate0);
                    sb_ok = false;
                }

                /* Pin #3a: Clicking primary Play now triggers Qt fast-path direct-action play_now with rows + continuation */
                if (sb_ok) {
                    (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                      primary_b.x + primary_b.width * 0.5f, primary_b.y + primary_b.height * 0.5f, 1U);
                    (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    bool fast_ok = (strstr(wire_buf, "\"extension-catalogue-direct-action\"") != NULL) &&
                                   (strstr(wire_buf, "\"action\":\"play_now\"") != NULL) &&
                                   (strstr(wire_buf, "\"detail\":true") != NULL) &&
                                   (strstr(wire_buf, "\"with_continuation\":true") != NULL) &&
                                   (strstr(wire_buf, "\"rows\":[0,1,") != NULL);
                    if (!fast_ok) {
                        fprintf(stderr, "smoke-layout: slice-b Qt fast-path play failed (%s)\n", wire_buf);
                        sb_ok = false;
                    }
                    /* Multi-page detail continuation: page 2 items must preserve offset row_index & update serial */
                    (void)mzt_ipc_ext_catalogue_detail_ex(sb_ipc, "mock", "playlist", "root-mus7", "playlist", "cur-2");
                    (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    (void)smoke_peer_send_and_poll(pfd, sb_ipc,
                        "{\"ok\":true,\"route_id\":\"route-sliceb-1\",\"serial\":25,\"detail_dynamic\":true,"
                        "\"has_more\":true,\"next_cursor\":\"cur-3\",\"total_count\":20,"
                        "\"items\":["
                        "{\"kind\":\"track\",\"title\":\"Track 13\",\"artist\":\"Band A\",\"playable\":\"playable\",\"deliverable\":true,"
                        "\"source\":{\"service\":\"mock\",\"item\":\"track\",\"key\":\"trk-12\"}},"
                        "{\"kind\":\"track\",\"title\":\"Track 14\",\"artist\":\"Band B\",\"playable\":\"playable\",\"deliverable\":true,"
                        "\"source\":{\"service\":\"mock\",\"item\":\"track\",\"key\":\"trk-13\"}}]}");
                    bool page2_ok = (sbst->ext_item_count == 14U) &&
                                    (sbst->ext_detail_serial == 25ULL) &&
                                    (sbst->ext_items[0].row_index == 0) &&
                                    (sbst->ext_items[0].item_serial == 25ULL) &&
                                    (sbst->ext_items[12].row_index == 12) &&
                                    (sbst->ext_items[13].row_index == 13) &&
                                    (sbst->ext_action_count > 0U && sbst->ext_actions[0].serial == 25ULL) &&
                                    (sbst->ext_section_count == 1U) &&
                                    (sbst->ext_sections[0].row_count == 14);
                    if (!page2_ok) {
                        fprintf(stderr, "smoke-layout: slice-b page-2 detail pagination alignment failed "
                                "(items=%zu ser=%llu r0=%d s0=%llu r12=%d r13=%d secs=%zu sec_rows=%d)\n",
                                sbst->ext_item_count, (unsigned long long)sbst->ext_detail_serial,
                                sbst->ext_items[0].row_index, (unsigned long long)sbst->ext_items[0].item_serial,
                                sbst->ext_item_count > 12U ? sbst->ext_items[12].row_index : -1,
                                sbst->ext_item_count > 13U ? sbst->ext_items[13].row_index : -1,
                                sbst->ext_section_count,
                                sbst->ext_section_count > 0U ? sbst->ext_sections[0].row_count : -1);
                        sb_ok = false;
                    }
                    if (sb_ok) {
                        (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                          primary_b.x + primary_b.width * 0.5f, primary_b.y + primary_b.height * 0.5f, 1U);
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        bool page2_play_ok = (strstr(wire_buf, "\"serial\":25") != NULL) &&
                                             (strstr(wire_buf, ",12,13]") != NULL);
                        if (!page2_play_ok) {
                            fprintf(stderr, "smoke-layout: slice-b page-2 play wire failed (%s)\n", wire_buf);
                            sb_ok = false;
                        }
                    }
                }

                /* Pin #3b: Overflow menu has renamed "Add to queue", "Global action", "Go to album", "Go to artist", "Refresh";
                 * invoking action_row>=0 sends detail_root ("root-mus7"), NOT "trk-0"; action_row<0 sends empty "" subject! */
                if (sb_ok) {
                    send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                      ov_b.x + ov_b.width * 0.5f, ov_b.y + ov_b.height * 0.5f, 1U);
                    int idx_add_q = -1, idx_global = -1;
                    bool has_go_alb = false, has_go_art = false, has_refresh = false;
                    for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
                        if (strcmp(ui->ctx_menu.items[ci].label, "Add to queue") == 0) idx_add_q = ci;
                        if (strcmp(ui->ctx_menu.items[ci].label, "Global action") == 0) idx_global = ci;
                        if (strcmp(ui->ctx_menu.items[ci].label, "Go to album") == 0) has_go_alb = true;
                        if (strcmp(ui->ctx_menu.items[ci].label, "Go to artist") == 0) has_go_art = true;
                        if (strcmp(ui->ctx_menu.items[ci].label, "Refresh") == 0) has_refresh = true;
                    }
                    bool ov_items_ok = ui->ctx_menu.open && idx_add_q >= 0 && idx_global >= 0 &&
                                       has_go_alb && has_go_art && has_refresh;
                    bool root_subj_ok = false, empty_subj_ok = false;
                    if (ov_items_ok) {
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        (void)mzt_ui_invoke_ctx_action(ui, idx_add_q, sb_ipc, NULL);
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        root_subj_ok = (strstr(wire_buf, "\"extension-catalogue-action\"") != NULL) &&
                                       (strstr(wire_buf, "\"key\":\"root-mus7\"") != NULL) &&
                                       (strstr(wire_buf, "\"key\":\"trk-0\"") == NULL);
                        /* Re-open overflow and invoke action_row == -1 -> empty subject "" */
                        send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                          ov_b.x + ov_b.width * 0.5f, ov_b.y + ov_b.height * 0.5f, 1U);
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        (void)mzt_ui_invoke_ctx_action(ui, idx_global, sb_ipc, NULL);
                        (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                        empty_subj_ok = (strstr(wire_buf, "\"extension-catalogue-action\"") != NULL) &&
                                        (strstr(wire_buf, "\"service\":\"\",\"item\":\"\",\"key\":\"\"") != NULL);
                    }
                    mzt_ctx_menu_close(ui);
                    if (!ov_items_ok || !root_subj_ok || !empty_subj_ok) {
                        fprintf(stderr, "smoke-layout: slice-b detail overflow/subject failed (ov=%d root=%d empty=%d wire=%s)\n",
                                ov_items_ok, root_subj_ok, empty_subj_ok, wire_buf);
                        sb_ok = false;
                    }
                }

                /* Detail hero artwork requests tier=512 & hdl-root */
                if (sb_ok) {
                    (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    mzt_ui_sync_live_ipc(ui, sb_ipc, mzt_now_ms() + 100.0);
                    (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    bool hero_art_ok = (strstr(wire_buf, "\"artwork_handle\":\"hdl-root\"") != NULL) &&
                                       (strstr(wire_buf, "\"tier\":512") != NULL);
                    if (!hero_art_ok) {
                        fprintf(stderr, "smoke-layout: slice-b detail hero 512px artwork failed (%s)\n", wire_buf);
                        sb_ok = false;
                    }
                }

                /* Column sort toggle + inline star rating + collapsible hero & dynamic "Get more tracks" wording */
                if (sb_ok) {
                    send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                      title_col_b.x + 8.0f, title_col_b.y + 8.0f, 1U);
                    bool sort1_ok = (ui->ext_sort_col == (int)MZT_CK_TITLE && !ui->ext_sort_desc);
                    send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                      title_col_b.x + 8.0f, title_col_b.y + 8.0f, 1U);
                    bool sort2_ok = (ui->ext_sort_col == (int)MZT_CK_TITLE && ui->ext_sort_desc);
                    /* Click star rating cell at 5 stars -> updates rating and sends rate-track */
                    (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    send_mouse_btn_ev(ui, sb_ipc, true, SDL_BUTTON_LEFT,
                                      rate0_b.x + 59.0f, rate0_b.y + rate0_b.height * 0.5f, 1U);
                    (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    bool rate_ok = (sbst->ext_items[0].rating == 100) &&
                                   (strstr(wire_buf, "\"command\":\"rate\"") != NULL) &&
                                   (strstr(wire_buf, "muzaiten-ext:mock-ext/trk-0") != NULL);
                    /* Scroll detail down so collapsible hero collapses & footer "Add recommended tracks" becomes visible */
                    ui->ext_scroll_y = ui->last_ext_max_scroll;
                    (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                    bool dyn_word_ok = smoke_frame_has_text(&uf, 0U, "Add recommended tracks");
                    /* Sticky table header must still have col hdr hits after hero collapses */
                    int sticky_cols = 0;
                    for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                        if (ui->ext_hits[hi].kind == MZT_EXT_HIT_LIST_COL_HDR) sticky_cols++;
                    }
                    bool sticky_ok = (sticky_cols >= 7);
                    /* Healthy finite detail hides the clickable Load more button and registers no page-more hit */
                    (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    (void)mzt_ipc_ext_catalogue_detail(sb_ipc, "mock", "playlist", "root-mus7", "playlist");
                    (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    (void)smoke_peer_send_and_poll(pfd, sb_ipc,
                        "{\"ok\":true,\"route_id\":\"route-sliceb-1\",\"serial\":21,\"detail_dynamic\":false,"
                        "\"collection_kind\":\"finite\",\"has_more\":true,\"next_cursor\":\"cur-3\",\"total_count\":12,"
                        "\"item\":{\"kind\":\"album\",\"title\":\"Finite LP\",\"playable\":\"unknown\",\"deliverable\":false,"
                        "\"source\":{\"service\":\"mock\",\"item\":\"album\",\"key\":\"alb-fin\"}},"
                        "\"items\":[{\"kind\":\"track\",\"title\":\"T1\",\"playable\":\"playable\",\"deliverable\":true,"
                        "\"source\":{\"service\":\"mock\",\"item\":\"track\",\"key\":\"t1\"}}]}");
                    ui->ext_scroll_y = 0.0;
                    (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                    bool fin_has_btn_hit = false;
                    for (int hi = 0; hi < ui->ext_hit_count; ++hi) {
                        if (ui->ext_hits[hi].kind == MZT_EXT_HIT_PAGE_LOAD_MORE) fin_has_btn_hit = true;
                    }
                    bool fin_word_ok = !fin_has_btn_hit &&
                                       !smoke_frame_has_text(&uf, 0U, "Load more tracks") &&
                                       !smoke_frame_has_text(&uf, 0U, "Add recommended tracks");
                    /* Single-section grid page renders as wrapped vertical grid (ext_carousel_count == 0) */
                    (void)smoke_peer_drain_and_ack(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    (void)mzt_ipc_ext_catalogue_browse(sb_ipc, "playlists", NULL);
                    (void)smoke_peer_drain(pfd, sb_ipc, wire_buf, sizeof(wire_buf));
                    (void)smoke_peer_send_and_poll(pfd, sb_ipc,
                        "{\"ok\":true,\"route_id\":\"route-sliceb-1\",\"serial\":22,\"destination\":\"playlists\","
                        "\"has_more\":true,\"next_cursor\":\"pl-2\","
                        "\"items\":[{\"kind\":\"playlist\",\"title\":\"P1\",\"playable\":\"unknown\",\"deliverable\":false,"
                        "\"source\":{\"service\":\"mock\",\"item\":\"playlist\",\"key\":\"p1\"}},"
                        "{\"kind\":\"playlist\",\"title\":\"P2\",\"playable\":\"unknown\",\"deliverable\":false,"
                        "\"source\":{\"service\":\"mock\",\"item\":\"playlist\",\"key\":\"p2\"}}],"
                        "\"presentation\":{\"components\":[{\"kind\":\"grid\",\"title\":\"Your playlists\",\"rows\":[0,1]}]}}");
                    ui->ext_scroll_y = 0.0;
                    (void)mzt_ui_build_frame(ui, width, height, sbst, rnd, &uf);
                    bool single_grid_ok = (ui->ext_carousel_count == 0) &&
                                          smoke_frame_has_text(&uf, 0U, "Load next page");
                    if (!sort1_ok || !sort2_ok || !rate_ok || !dyn_word_ok || !sticky_ok || !fin_word_ok || !single_grid_ok) {
                        fprintf(stderr, "smoke-layout: slice-b table sort/rating/dynamic failed (s1=%d s2=%d r=%d dyn=%d st=%d fin=%d sg=%d)\n",
                                sort1_ok, sort2_ok, rate_ok, dyn_word_ok, sticky_ok, fin_word_ok, single_grid_ok);
                        sb_ok = false;
                    }
                }
            }
        }

        if (sb_ipc != NULL) mzt_ipc_destroy(sb_ipc);
        if (pfd >= 0) close(pfd);
        if (lfd >= 0) close(lfd);
        (void)unlink(sock_path);
        mzt_ext_nav_clear(ui);
        mzt_ext_sel_clear(ui);
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        if (!sb_ok) {
            fprintf(stderr, "smoke-layout: ext_slice_b_pins_qt_head_ok failed\n");
            return false;
        }
    }

    /* 31. Slice C: Qt-HEAD Parity, Pin #4 Floating Popovers + PanelSearchBar, Pin #5 keybindings.dsl + Migration, Dual History Modal */
    {
        bool sc_ok = true;
        char why_sc[256] = "";
        mzt_ipc *c_ipc = mzt_ipc_create();
        if (c_ipc == NULL) {
            sc_ok = false;
            snprintf(why_sc, sizeof(why_sc), "ipc create failed");
        } else {
            mzt_ipc_load_demo_fixture(c_ipc);
            const mzt_ipc_state *cst = mzt_ipc_get_state(c_ipc);

            /* 31a. Pin #4: Zero permanent top chrome in Library, floating corner popovers + bottom PanelSearchBar */
            mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
            mzt_close_all_popups(ui);
            mzt_psb_close(ui, NULL);
            mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
            ui->library_music_explorer = false;
            ui->selected_facet[0] = '\0';
            ui->selected_album[0] = '\0';
            ui->selected_album_key[0] = '\0';
            ui->cat_cache_valid = false;
            sc_ok = sc_ok && mzt_ui_build_frame(ui, width, height, cst, rnd, &uf) &&
                    validate_frame_geometry(ui, &ui->last_gframe, vw, vh, "slice-c-lib");
            gishur_box tmp_b = {0};
            bool no_top_chrome = !mzt_find_box(&ui->last_gframe, ID_AS_HEADER, &tmp_b) &&
                                 !mzt_find_box(&ui->last_gframe, ID_ALBUM_HEADER, &tmp_b) &&
                                 !mzt_find_box(&ui->last_gframe, ID_TRACK_FILTER_BAR, &tmp_b);
            bool corners_ok = (ui->last_as_corner_box.width > 16.0f && ui->last_album_corner_box.width > 16.0f &&
                               ui->last_track_corner_box.width > 16.0f);
            bool no_em_lib = !buf_contains_bytes(ui->text_arena, ui->text_used, "\xE2\x80\x94");
            if (!no_top_chrome || !corners_ok || !no_em_lib) {
                sc_ok = false;
                snprintf(why_sc, sizeof(why_sc), "pin4 chrome/corners (no_top=%d corners=%d no_em=%d)",
                         no_top_chrome, corners_ok, no_em_lib);
            }

            /* Albums corner popover: Descending + Reverse groups too + Left alignment */
            if (sc_ok) {
                gishur_box ac = ui->last_album_corner_box;
                send_mouse_btn_ev(ui, c_ipc, true, SDL_BUTTON_LEFT, ac.x + 10.0f, ac.y + 10.0f, 1U);
                send_mouse_btn_ev(ui, c_ipc, false, SDL_BUTTON_LEFT, ac.x + 10.0f, ac.y + 10.0f, 1U);
                sc_ok = ui->album_sort_dropdown_open && mzt_ui_build_frame(ui, width, height, cst, rnd, &uf) &&
                        ui->popup_album_sort_rect.visible;
                if (sc_ok) {
                    float px = ui->popup_album_sort_rect.x;
                    float py = ui->popup_album_sort_rect.y;
                    ui->layout.albums_sort_desc = false;
                    ui->layout.albums_reverse_groups = false;
                    /* Click Descending (py + 189), then Reverse groups too (py + 213), then Left align (px + 30, py + 266) */
                    send_mouse_btn_ev(ui, c_ipc, true, SDL_BUTTON_LEFT, px + 40.0f, py + 189.0f, 1U);
                    send_mouse_btn_ev(ui, c_ipc, true, SDL_BUTTON_LEFT, px + 40.0f, py + 213.0f, 1U);
                    send_mouse_btn_ev(ui, c_ipc, true, SDL_BUTTON_LEFT, px + 30.0f, py + 266.0f, 1U);
                    sc_ok = ui->layout.albums_sort_desc && ui->layout.albums_reverse_groups &&
                            strcmp(ui->layout.albums_text_align, "left") == 0;
                    mzt_close_all_popups(ui);
                }
                if (!sc_ok) snprintf(why_sc, sizeof(why_sc), "albums corner popover controls failed");
            }

            /* Tracks corner popover: responsive priority cycle + Filter Tracks -> opens PanelSearchBar */
            if (sc_ok) {
                (void)mzt_ui_build_frame(ui, width, height, cst, rnd, &uf);
                gishur_box tc = ui->last_track_corner_box;
                send_mouse_btn_ev(ui, c_ipc, true, SDL_BUTTON_LEFT, tc.x + 10.0f, tc.y + 10.0f, 1U);
                send_mouse_btn_ev(ui, c_ipc, false, SDL_BUTTON_LEFT, tc.x + 10.0f, tc.y + 10.0f, 1U);
                sc_ok = ui->track_cols_popover_open && mzt_ui_build_frame(ui, width, height, cst, rnd, &uf) &&
                        ui->popup_track_cols_rect.visible;
                if (sc_ok) {
                    mzt_col_priority pr_before = ui->layout.track_cols.cols[0].priority;
                    float px = ui->popup_track_cols_rect.x;
                    float pw = ui->popup_track_cols_rect.w;
                    float py = ui->popup_track_cols_rect.y;
                    send_mouse_btn_ev(ui, c_ipc, true, SDL_BUTTON_LEFT, px + pw - 24.0f, py + 36.0f, 1U);
                    bool pr_changed = (ui->layout.track_cols.cols[0].priority != pr_before);
                    float flt_y = py + 24.0f + (float)ui->layout.track_cols.count * 24.0f + 9.0f + 36.0f;
                    send_mouse_btn_ev(ui, c_ipc, true, SDL_BUTTON_LEFT, px + 40.0f, flt_y, 1U);
                    bool psb_opened = ui->psb_open && ui->psb_target == MZT_PSB_LIB_TRACKS && ui->psb_input.focused;
                    send_text_ev(ui, c_ipc, "a");
                    bool psb_matched = (ui->psb_match_count > 0);
                    send_key_ev(ui, c_ipc, SDLK_N, SDL_KMOD_ALT);
                    send_key_ev(ui, c_ipc, SDLK_P, SDL_KMOD_ALT);
                    (void)mzt_ui_build_frame(ui, width, height, cst, rnd, &uf);
                    send_key_ev(ui, c_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                    sc_ok = pr_changed && psb_opened && psb_matched && !ui->psb_open;
                    if (!sc_ok) snprintf(why_sc, sizeof(why_sc), "track popover/psb (pr=%d op=%d m=%d cl=%d)",
                                         pr_changed, psb_opened, psb_matched, !ui->psb_open);
                }
            }

            /* TrackTable header sort click + AlbumGrid m/M/u/U marking + MusicExplorer uncapped drawer (>8 rows) */
            if (sc_ok) {
                ui->track_sort_col = -1;
                ui->track_sort_desc = false;
                (void)mzt_ui_build_frame(ui, width, height, cst, rnd, &uf);
                gishur_box thb = {0};
                if (mzt_find_box(&ui->last_gframe, ID_TABLE_HEADER, &thb) && ui->active_col_count > 2) {
                    int tc_i = (ui->active_cols[0].col_kind == MZT_CK_COVER) ? 1 : 0;
                    float cx = ui->last_col_x[tc_i] + ui->last_col_w[tc_i] * 0.5f;
                    send_mouse_btn_ev(ui, c_ipc, true, SDL_BUTTON_LEFT, cx, thb.y + thb.height * 0.5f, 1U);
                    send_mouse_btn_ev(ui, c_ipc, false, SDL_BUTTON_LEFT, cx, thb.y + thb.height * 0.5f, 1U);
                }
                bool sort_ok = (ui->track_sort_col >= 0);
                ui->track_sort_col = -1;
                ui->lib_focus_panel = MZT_LP_ALBUMS;
                ui->album_cursor_idx = 0;
                mzt_album_mark_clear(ui);
                send_key_ev(ui, c_ipc, SDLK_M, SDL_KMOD_NONE);
                bool mark1_ok = (ui->album_marked_count == 1);
                send_key_ev(ui, c_ipc, SDLK_M, SDL_KMOD_SHIFT);
                bool markall_ok = (ui->album_marked_count == ui->catalog.album_count && ui->album_marked_count > 1);
                send_key_ev(ui, c_ipc, SDLK_U, SDL_KMOD_SHIFT);
                bool unmark_ok = (ui->album_marked_count == 0);

                /* MusicExplorer uncapped drawer: create synthetic IPC with 14 tracks on one album */
                mzt_ipc_state *syn_me = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
                mzt_track *me_tr = (mzt_track *)calloc(14U, sizeof(mzt_track));
                mzt_lib_album *me_al = (mzt_lib_album *)calloc(1U, sizeof(mzt_lib_album));
                bool drawer_uncapped_ok = false;
                if (syn_me != NULL && me_tr != NULL && me_al != NULL) {
                    syn_me->conn = MZT_CONN_CONNECTED;
                    syn_me->protocol_version = 2;
                    syn_me->lib_albums = me_al;
                    syn_me->lib_album_count = 1U;
                    syn_me->lib_tracks = me_tr;
                    syn_me->lib_track_count = 14U;
                    cat_copy(me_al[0].album_artist, sizeof(me_al[0].album_artist), "Miles Davis");
                    cat_copy(me_al[0].title, sizeof(me_al[0].title), "Uncapped Double LP");
                    cat_copy(me_al[0].selection_key, sizeof(me_al[0].selection_key), "miles::uncapped");
                    me_al[0].track_count = 14;
                    for (int k = 0; k < 14; ++k) {
                        snprintf(me_tr[k].title, sizeof(me_tr[k].title), "Track %02d", k + 1);
                        cat_copy(me_tr[k].artist, sizeof(me_tr[k].artist), "Miles Davis");
                        cat_copy(me_tr[k].album, sizeof(me_tr[k].album), "Uncapped Double LP");
                        snprintf(me_tr[k].path, sizeof(me_tr[k].path), "/music/uncapped_%02d.flac", k + 1);
                        me_tr[k].track_number = k + 1;
                        me_tr[k].duration_sec = 200.0;
                    }
                    ui->library_music_explorer = true;
                    cat_copy(ui->explorer_expanded_album, sizeof(ui->explorer_expanded_album), "Uncapped Double LP");
                    cat_copy(ui->explorer_expanded_album_key, sizeof(ui->explorer_expanded_album_key), "miles::uncapped");
                    ui->cat_cache_valid = false;
                    (void)mzt_ui_build_frame(ui, width, 960, syn_me, rnd, &uf);
                    drawer_uncapped_ok = (ui->vis_drawer_row_count > 8);
                    ui->library_music_explorer = false;
                    ui->explorer_expanded_album[0] = '\0';
                    ui->explorer_expanded_album_key[0] = '\0';
                    ui->cat_cache_valid = false;
                }
                free(me_al);
                free(me_tr);
                free(syn_me);
                sc_ok = sort_ok && mark1_ok && markall_ok && unmark_ok && drawer_uncapped_ok;
                if (!sc_ok) snprintf(why_sc, sizeof(why_sc), "lib parity (sort=%d m1=%d ma=%d um=%d dr=%d)",
                                     sort_ok, mark1_ok, markall_ok, unmark_ok, drawer_uncapped_ok);
            }

            /* 31b. Pin #5: keybindings.dsl roundtrip (libush_dsl) + one-time legacy state.sqlite migration + zero-collision scope dispatch */
            if (sc_ok) {
                mzt_keybinds kb_a, kb_b;
                mzt_keybinds_init_defaults(&kb_a);
                mzt_kb_set_profile(&kb_a, MZT_KB_SCOPE_EXPLORER, "dired_hjkl");
                kb_a.explorer_show_hints = true;
                mzt_kb_focus_order_move(&kb_a, MZT_LP_ALBUMS, -1);
                mzt_key_seq s_custom = {0};
                (void)mzt_kb_parse_seq("Ctrl+Shift+Q", &s_custom);
                mzt_kb_set_action_override(&kb_a, MZT_KB_SCOPE_NAVIGATION, "open_queue", &s_custom, 1);
                mzt_kb_unbind_action(&kb_a, MZT_KB_SCOPE_QUEUE, "clear_queue");

                char kb_path[PATH_MAX];
                snprintf(kb_path, sizeof(kb_path), "%.3900s/smoke-keybinds-%d.dsl",
                         ui->paths.cache_dir[0] ? ui->paths.cache_dir : "/tmp", (int)getpid());
                char kerr[160] = "";
                bool saved_ok = mzt_keybinds_save_file(&kb_a, kb_path, kerr, sizeof(kerr));
                bool loaded_ok = saved_ok && mzt_keybinds_load_file(&kb_b, kb_path, kerr, sizeof(kerr));
                (void)unlink(kb_path);
                mzt_key_seq eff_q[4];
                int n_eff_q = mzt_kb_effective_keys(&kb_b, MZT_KB_SCOPE_NAVIGATION, "open_queue", eff_q, 4);
                int n_eff_clr = mzt_kb_effective_keys(&kb_b, MZT_KB_SCOPE_QUEUE, "clear_queue", eff_q, 4);
                bool dsl_kb_ok = loaded_ok &&
                                 strcmp(kb_b.scopes[MZT_KB_SCOPE_EXPLORER].profile, "dired_hjkl") == 0 &&
                                 kb_b.explorer_show_hints &&
                                 mzt_kb_has_explicit_focus_order(&kb_b) &&
                                 kb_b.focus_order[0] == MZT_LP_ALBUMS &&
                                 n_eff_q == 1 && mzt_kb_seq_equals(&eff_q[0], &s_custom) &&
                                 n_eff_clr == 0;

                /* Key-only save omits focus-order and stays automatic; explicit default wins over panel_order. */
                mzt_keybinds kb_key_only, kb_key_only_reloaded, kb_explicit_def;
                mzt_keybinds_init_defaults(&kb_key_only);
                mzt_kb_set_action_override(&kb_key_only, MZT_KB_SCOPE_NAVIGATION, "open_queue", &s_custom, 1);
                char *dsl_auto = NULL;
                size_t dsl_auto_len = 0U;
                bool key_only_ok = mzt_keybinds_format_dsl(&kb_key_only, &dsl_auto, &dsl_auto_len) &&
                                   dsl_auto != NULL && strstr(dsl_auto, "focus-order") == NULL &&
                                   mzt_keybinds_parse_dsl(&kb_key_only_reloaded, dsl_auto, dsl_auto_len, NULL, 0U) &&
                                   !mzt_kb_has_explicit_focus_order(&kb_key_only_reloaded);
                free(dsl_auto);
                static const char k_explicit_default_dsl[] =
                    "[library]\nprofile dired_hjkl\nfocus-order artists albums tracks queue\n";
                mzt_keybinds_init_defaults(&kb_explicit_def);
                bool exp_def_ok = mzt_keybinds_parse_dsl(&kb_explicit_def, k_explicit_default_dsl,
                                                         strlen(k_explicit_default_dsl), NULL, 0U) &&
                                  mzt_kb_has_explicit_focus_order(&kb_explicit_def);
                dsl_kb_ok = dsl_kb_ok && key_only_ok && exp_def_ok;

                /* One-time legacy state.sqlite JSON migration */
                mzt_keybinds kb_mig;
                mzt_legacy_view_prefs lvp;
                mzt_keybinds_init_defaults(&kb_mig);
                static const char k_legacy_json[] =
                    "{\"fileExplorer.keyBindingProfile\":\"dired_hjkl\","
                    "\"mainPanel.focusOrder\":\"[\\\"tracks\\\",\\\"albums\\\",\\\"artists\\\"]\","
                    "\"navigation.keyBindingOverrides\":\"{\\\"open_queue\\\":[\\\"Ctrl+1\\\"]}\","
                    "\"albumGrid.view\":\"{\\\"sortReverseGroups\\\":true,\\\"textAlignment\\\":\\\"left\\\"}\","
                    "\"fileExplorer.startDirectory\":\"/music/jazz\"}";
                bool mig_ret = mzt_keybinds_migrate_legacy_json(&kb_mig, k_legacy_json, &lvp);
                bool mig_ok = mig_ret &&
                              strcmp(kb_mig.scopes[MZT_KB_SCOPE_EXPLORER].profile, "dired_hjkl") == 0 &&
                              kb_mig.focus_order_count == 3 &&
                              kb_mig.focus_order[0] == MZT_LP_TRACKS &&
                              mzt_kb_action_is_customized(&kb_mig, MZT_KB_SCOPE_NAVIGATION, "open_queue") &&
                              lvp.has_albums_reverse_groups && lvp.albums_reverse_groups &&
                              lvp.has_files_start_dir && strcmp(lvp.files_start_dir, "/music/jazz") == 0;

                /* Per-scope dispatch with ZERO global collisions */
                mzt_keybinds_init_defaults(&ui->kb);
                mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
                ui->lib_focus_panel = MZT_LP_ARTISTS;
                (void)mzt_ui_build_frame(ui, width, height, cst, rnd, &uf);
                /* h/l cycles focus_order (Artists -> Albums -> Tracks), / opens PanelSearchBar without leaving Library */
                send_key_ev(ui, c_ipc, SDLK_L, SDL_KMOD_NONE);
                bool hl1 = (ui->lib_focus_panel == MZT_LP_ALBUMS);
                send_key_ev(ui, c_ipc, SDLK_L, SDL_KMOD_NONE);
                bool hl2 = (ui->lib_focus_panel == MZT_LP_TRACKS);
                send_key_ev(ui, c_ipc, SDLK_H, SDL_KMOD_NONE);
                bool hl3 = (ui->lib_focus_panel == MZT_LP_ALBUMS);
                bool playing_before = cst->is_playing;
                send_key_ev(ui, c_ipc, SDLK_SPACE, SDL_KMOD_NONE);
                bool no_space_hijack = (cst->is_playing == playing_before);
                send_key_ev(ui, c_ipc, SDLK_SLASH, SDL_KMOD_NONE);
                bool lib_slash_psb = (ui->view == MZT_VIEW_LIBRARY && ui->psb_open && ui->psb_target == MZT_PSB_LIB_ALBUMS);
                mzt_psb_close(ui, NULL);

                /* Automatic traversal follows layout.panel_order and skips hidden panes; explicit default overrides. */
                int saved_po[4];
                memcpy(saved_po, ui->layout.panel_order, sizeof(saved_po));
                bool saved_show_tracks = ui->layout.show_tracks_pane;
                ui->layout.panel_order[0] = MZT_LP_ALBUMS;
                ui->layout.panel_order[1] = MZT_LP_ARTISTS;
                ui->layout.panel_order[2] = MZT_LP_TRACKS;
                ui->layout.panel_order[3] = MZT_LP_QUEUE;
                ui->lib_focus_panel = MZT_LP_TRACKS;
                send_key_ev(ui, c_ipc, SDLK_H, SDL_KMOD_NONE);
                bool po_auto_ok = (ui->lib_focus_panel == MZT_LP_ARTISTS);
                ui->layout.show_tracks_pane = false;
                send_key_ev(ui, c_ipc, SDLK_L, SDL_KMOD_NONE);
                po_auto_ok = po_auto_ok && (ui->lib_focus_panel == MZT_LP_QUEUE);
                ui->layout.show_tracks_pane = saved_show_tracks;
                ui->kb = kb_explicit_def;
                ui->lib_focus_panel = MZT_LP_TRACKS;
                send_key_ev(ui, c_ipc, SDLK_H, SDL_KMOD_NONE);
                bool po_exp_ok = (ui->lib_focus_panel == MZT_LP_ALBUMS);
                mzt_keybinds_reset_focus_order(&ui->kb);
                ui->lib_focus_panel = MZT_LP_TRACKS;
                send_key_ev(ui, c_ipc, SDLK_H, SDL_KMOD_NONE);
                bool po_back_auto_ok = (ui->lib_focus_panel == MZT_LP_ARTISTS);
                memcpy(ui->layout.panel_order, saved_po, sizeof(saved_po));
                mzt_keybinds_init_defaults(&ui->kb);
                hl3 = hl3 && po_auto_ok && po_exp_ok && po_back_auto_ok;

                /* Queue scope: j/k/n/p, Alt+W copy -> track_clipboard, y paste, / opens PanelSearchBar */
                mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
                (void)mzt_ui_build_frame(ui, width, height, cst, rnd, &uf);
                mzt_sel_set_single(ui, 0);
                send_key_ev(ui, c_ipc, SDLK_J, SDL_KMOD_NONE);
                bool q_j = (ui->focused_row == 1);
                send_key_ev(ui, c_ipc, SDLK_W, SDL_KMOD_ALT);
                bool q_copy = (ui->track_clipboard_count == 1);
                send_key_ev(ui, c_ipc, SDLK_Y, SDL_KMOD_NONE);
                send_key_ev(ui, c_ipc, SDLK_SLASH, SDL_KMOD_NONE);
                bool q_slash = (ui->view == MZT_VIEW_QUEUE && ui->psb_open && ui->psb_target == MZT_PSB_QUEUE);
                mzt_psb_close(ui, NULL);

                /* Files scope: vim 'G' -> bottom, 2-stroke 'gg' -> top; dired_hjkl 's' does NOT trigger global Shuffle */
                mzt_ui_set_view(ui, MZT_VIEW_FILES);
                ui->files_freeroam = false;
                cat_copy(ui->files_current_path, sizeof(ui->files_current_path), "Library/music");
                mzt_refresh_files_entries(ui);
                (void)mzt_ui_build_frame(ui, width, height, cst, rnd, &uf);
                mzt_kb_set_profile(&ui->kb, MZT_KB_SCOPE_EXPLORER, "vim");
                send_key_ev(ui, c_ipc, SDLK_G, SDL_KMOD_SHIFT);
                bool vim_G = (ui->files_entry_count > 1 && ui->focused_row == ui->files_entry_count - 1);
                send_key_ev(ui, c_ipc, SDLK_G, SDL_KMOD_NONE);
                bool vim_g1 = ui->kb.chord_pending;
                send_key_ev(ui, c_ipc, SDLK_G, SDL_KMOD_NONE);
                bool vim_gg = (!ui->kb.chord_pending && ui->focused_row == 0);
                mzt_kb_set_profile(&ui->kb, MZT_KB_SCOPE_EXPLORER, "dired_hjkl");
                uint32_t shuf_before = ui->shuffle_select.selected_index;
                send_key_ev(ui, c_ipc, SDLK_S, SDL_KMOD_NONE);
                bool no_s_hijack = (ui->shuffle_select.selected_index == shuf_before);
                /* Hint bar toggle via '?' + per-directory selection memory */
                ui->kb.explorer_show_hints = false;
                send_key_ev(ui, c_ipc, SDLK_QUESTION, SDL_KMOD_NONE);
                (void)mzt_ui_build_frame(ui, width, height, cst, rnd, &uf);
                gishur_box hb = {0};
                bool files_hint_ok = ui->kb.explorer_show_hints && mzt_find_box(&ui->last_gframe, ID_FILES_HINT_BAR, &hb);
                mzt_files_dir_mem_save(ui, "/music/jazz", "/music/jazz/so_what.flac");
                const char *mem_hit = mzt_files_dir_mem_lookup(ui, "/music/jazz");
                bool dir_mem_ok = (mem_hit != NULL && strcmp(mem_hit, "/music/jazz/so_what.flac") == 0);
                mzt_keybinds_init_defaults(&ui->kb);

                sc_ok = dsl_kb_ok && mig_ok && hl1 && hl2 && hl3 && no_space_hijack && lib_slash_psb &&
                        q_j && q_copy && q_slash && vim_G && vim_g1 && vim_gg && no_s_hijack &&
                        files_hint_ok && dir_mem_ok;
                if (!sc_ok) {
                    snprintf(why_sc, sizeof(why_sc),
                             "pin5 (dsl=%d mig=%d hl=%d%d%d sp=%d ls=%d q=%d%d%d vim=%d%d%d s=%d fh=%d dm=%d)",
                             dsl_kb_ok, mig_ok, hl1, hl2, hl3, no_space_hijack, lib_slash_psb,
                             q_j, q_copy, q_slash, vim_G, vim_g1, vim_gg, no_s_hijack, files_hint_ok, dir_mem_ok);
                }
            }

            /* 31c. Dual History & Scrobblers (In-Window View + In-Window Modal + Multi-Select Dest + Inline Edit) */
            if (sc_ok) {
                mzt_ipc_state *syn_h = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
                mzt_scrobbler_dest *sd = (mzt_scrobbler_dest *)calloc(2U, sizeof(mzt_scrobbler_dest));
                if (syn_h != NULL && sd != NULL) {
                    syn_h->conn = MZT_CONN_CONNECTED;
                    syn_h->protocol_version = 2;
                    syn_h->scrobblers = sd;
                    syn_h->scrobbler_count = 2U;
                    syn_h->scrobblers_loaded = true;
                    syn_h->scrobblers_read = MZT_READ_READY;
                    cat_copy(sd[0].id, sizeof(sd[0].id), "listenbrainz");
                    cat_copy(sd[0].name, sizeof(sd[0].name), "ListenBrainz");
                    sd[0].reserved = true;
                    sd[0].enabled = true;
                    cat_copy(sd[1].id, sizeof(sd[1].id), "custom_maloja");
                    cat_copy(sd[1].name, sizeof(sd[1].name), "Maloja");
                    cat_copy(sd[1].endpoint, sizeof(sd[1].endpoint), "https://maloja.local");
                    sd[1].reserved = false;
                    sd[1].enabled = true;

                    /* Full-window view */
                    mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
                    ui->history_subtab = 0;
                    (void)mzt_ui_build_frame(ui, width, height, syn_h, rnd, &uf);
                    bool h_ftr_ok = smoke_frame_has_text(&uf, 0U, "Scrobble selected") &&
                                    smoke_frame_has_text(&uf, 0U, "Forget track's listening behavior...") &&
                                    smoke_frame_has_text(&uf, 0U, "Retry pending") &&
                                    smoke_frame_has_text(&uf, 0U, "Clear backlog");
                    /* Menu bar opens SAME panel as native in-window modal over Library without switching view */
                    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
                    (void)mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, c_ipc, NULL);
                    bool modal_ok = (ui->active_modal == MZT_MODAL_SCROBBLING && ui->view == MZT_VIEW_LIBRARY &&
                                     ui->history_modal_subtab == 1);
                    (void)mzt_ui_build_frame(ui, width, height, syn_h, rnd, &uf);
                    bool scrob_lbl_ok = smoke_frame_has_text(&uf, 0U, "Add server...") &&
                                        smoke_frame_has_text(&uf, 0U, "Last.fm API settings...");
                    /* Click custom server Name hit to activate inline editor */
                    bool inline_ok = false;
                    for (int hi = 0; hi < ui->hist_hit_count; ++hi) {
                        if (ui->hist_hits[hi].kind == MZT_HHIT_SCROB_NAME && ui->hist_hits[hi].index == 1) {
                            gishur_box r = ui->hist_hits[hi].rect;
                            send_mouse_btn_ev(ui, c_ipc, true, SDL_BUTTON_LEFT, r.x + 8.0f, r.y + 8.0f, 1U);
                            inline_ok = (ui->history_modal.inline_row == 1 && ui->history_modal.inline_field == 0 && ui->history_modal.inline_input.focused);
                            mzt_ui_cancel_scrob_inline(ui, NULL);
                            break;
                        }
                    }
                    /* Multi-select destination toggle */
                    mzt_hist_dest_clear(ui);
                    mzt_hist_dest_toggle(ui, "listenbrainz");
                    mzt_hist_dest_toggle(ui, "custom_maloja");
                    bool mdest_ok = ui->history_modal.destination_count == 2 &&
                                    mzt_hist_dest_is_selected(ui, "listenbrainz") &&
                                    mzt_hist_dest_is_selected(ui, "custom_maloja");
                    mzt_hist_dest_clear(ui);
                    send_key_ev(ui, c_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                    bool modal_esc_ok = (ui->active_modal == MZT_MODAL_NONE);
                    sc_ok = h_ftr_ok && modal_ok && scrob_lbl_ok && inline_ok && mdest_ok && modal_esc_ok;
                    if (!sc_ok) snprintf(why_sc, sizeof(why_sc), "dual history (ftr=%d mod=%d lbl=%d inl=%d md=%d esc=%d)",
                                         h_ftr_ok, modal_ok, scrob_lbl_ok, inline_ok, mdest_ok, modal_esc_ok);
                }
                free(sd);
                free(syn_h);
            }

            /* 31d. PlayerBar personal-provider gating + StopAfter + NavBar attention + Queue Radio Tuner + Playlists no-toolbar + RightSidebar links */
            if (sc_ok) {
                mzt_ipc_state *syn_p = (mzt_ipc_state *)calloc(1U, sizeof(mzt_ipc_state));
                mzt_ext_info *ex = (mzt_ext_info *)calloc(1U, sizeof(mzt_ext_info));
                mzt_radio_tuner_chip *chips = (mzt_radio_tuner_chip *)calloc(2U, sizeof(mzt_radio_tuner_chip));
                if (syn_p != NULL && ex != NULL && chips != NULL) {
                    syn_p->conn = MZT_CONN_CONNECTED;
                    syn_p->protocol_version = 2;
                    syn_p->is_playing = true;
                    cat_copy(syn_p->current_title, sizeof(syn_p->current_title), "So What");
                    cat_copy(syn_p->current_artist, sizeof(syn_p->current_artist), "Miles Davis");
                    cat_copy(syn_p->current_album, sizeof(syn_p->current_album), "Kind of Blue");
                    cat_copy(syn_p->current_path, sizeof(syn_p->current_path), "/music/jazz/so_what.flac");
                    syn_p->current_is_personal = false;
                    syn_p->current_navigation.local_library = true;

                    /* Frame zero: the unfiltered library page and now-playing metadata are independent. */
                    mzt_track first_track = {0};
                    cat_copy(first_track.title, sizeof(first_track.title), "First Library Row");
                    cat_copy(first_track.path, sizeof(first_track.path), "/music/first.flac");
                    syn_p->lib_tracks = &first_track;
                    syn_p->lib_track_count = 1U;
                    syn_p->lib_tracks_loaded = true;
                    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
                    mzt_sel_clear(ui);
                    ui->selected_facet[0] = '\0';
                    ui->selected_album[0] = '\0';
                    ui->selected_album_key[0] = '\0';
                    ui->library_music_explorer = false;
                    bool first_frame = mzt_ui_build_frame(ui, width, height, syn_p, rnd, &uf);
                    bool library_loaded = first_frame && ui->vis_row_count == 1 &&
                                          smoke_frame_has_text(&uf, 0U, first_track.title);
                    bool live_info = first_frame &&
                                     smoke_frame_has_text(&uf, ID_PB_TITLE, "So What") &&
                                     smoke_frame_has_text(&uf, ID_RS_INFO_ROW_BASE, "So What") &&
                                     smoke_frame_has_text(&uf, ID_RS_INFO_ROW_BASE + 1U, "Miles Davis") &&
                                     smoke_frame_has_text(&uf, ID_RS_INFO_ROW_BASE + 2U, "Kind of Blue");
                    bool non_personal_hidden = !mzt_find_box(&ui->last_gframe, ID_PB_FAV_BTN, &tmp_b) &&
                                               !mzt_find_box(&ui->last_gframe, ID_PB_DETAILS_BTN, &tmp_b);

                    /* RightSidebar clickable Artist / Album / File links */
                    bool rs_links_ok = ui->rs_info_link_valid[1] && ui->rs_info_link_valid[2] && ui->rs_info_link_valid[5];

                    mzt_sel_set_single(ui, 0);
                    bool selected_info = mzt_ui_build_frame(ui, width, height, syn_p, rnd, &uf) &&
                                         smoke_frame_has_text(&uf, ID_RS_INFO_ROW_BASE, "So What") &&
                                         !smoke_frame_has_text(&uf, ID_RS_INFO_ROW_BASE, first_track.title) &&
                                         smoke_frame_has_text(&uf, ID_PB_TITLE, "So What");
                    mzt_sel_clear(ui);
                    live_info = live_info && mzt_ui_build_frame(ui, width, height, syn_p, rnd, &uf) &&
                                smoke_frame_has_text(&uf, ID_RS_INFO_ROW_BASE, "So What");

                    /* Personal provider active + StopAfter + NavBar attention pill */
                    syn_p->current_is_personal = true;
                    syn_p->stop_after_active = true;
                    cat_copy(syn_p->stop_after_mode, sizeof(syn_p->stop_after_mode), "completions");
                    syn_p->stop_after_remaining_tracks = 2;
                    syn_p->extensions = ex;
                    syn_p->extension_count = 1U;
                    cat_copy(ex[0].id, sizeof(ex[0].id), "example.service");
                    cat_copy(ex[0].name, sizeof(ex[0].name), "Example Service");
                    ex[0].enabled = true;
                    ex[0].connected = false;
                    ex[0].sign_in_available = true;
                    (void)mzt_ui_build_frame(ui, width, height, syn_p, rnd, &uf);
                    bool personal_shown = mzt_find_box(&ui->last_gframe, ID_PB_FAV_BTN, &tmp_b) &&
                                          !mzt_find_box(&ui->last_gframe, ID_PB_DETAILS_BTN, &tmp_b);
                    bool stop_after_ok = mzt_find_box(&ui->last_gframe, ID_PB_STOP_AFTER, &tmp_b);
                    bool attn_ok = mzt_find_box(&ui->last_gframe, ID_NAV_EXT_ATTENTION, &tmp_b);

                    /* The radio tuner shares the explicit Queue continuation. */
                    syn_p->radio_tuner_active = true;
                    cat_copy(syn_p->radio_tuner_title, sizeof(syn_p->radio_tuner_title), "Late Night Radio");
                    syn_p->radio_tuner_chips = chips;
                    syn_p->radio_tuner_chip_count = 2U;
                    cat_copy(chips[0].label, sizeof(chips[0].label), "Familiar");
                    chips[0].active = true;
                    cat_copy(chips[1].label, sizeof(chips[1].label), "Deep cuts");
                    syn_p->dynamic_queue_has_more = true;
                    syn_p->dynamic_queue_generated = true;
                    syn_p->initial_queue_done = true;
                    syn_p->queue_items = &first_track;
                    syn_p->queue_total = 1;
                    syn_p->queue_count = 1U;
                    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
                    (void)mzt_ui_build_frame(ui, width, height, syn_p, rnd, &uf);
                    bool tuner_ok = mzt_find_box(&ui->last_gframe, ID_QUEUE_RADIO_TUNER, &tmp_b) &&
                                    ui->tuner_chip_box_count == 2 &&
                                    smoke_frame_has_text(&uf, ID_BTN_LOAD_MORE, "Add recommended tracks");

                    /* Playlists view: zero extra 4-button toolbar (ID_PL_BTN_BASE absent) */
                    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
                    (void)mzt_ui_build_frame(ui, width, height, syn_p, rnd, &uf);
                    bool pl_no_tb = !mzt_find_box(&ui->last_gframe, ID_PL_BTN_BASE, &tmp_b);

                    sc_ok = library_loaded && live_info && selected_info &&
                            non_personal_hidden && rs_links_ok && personal_shown &&
                            stop_after_ok && attn_ok && tuner_ok && pl_no_tb;
                    if (!sc_ok) {
                        snprintf(why_sc, sizeof(why_sc), "chrome parity (library=%d live=%d selected=%d nph=%d rsl=%d ps=%d sa=%d at=%d tun=%d pltb=%d)",
                                 library_loaded, live_info, selected_info, non_personal_hidden, rs_links_ok, personal_shown,
                                 stop_after_ok, attn_ok, tuner_ok, pl_no_tb);
                    }
                }
                free(chips);
                free(ex);
                free(syn_p);
            }

            mzt_ipc_destroy(c_ipc);
        }
        mzt_close_all_popups(ui);
        mzt_psb_close(ui, NULL);
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
        if (!sc_ok) {
            fprintf(stderr, "smoke-layout: slice_c_qt_head_parity_ok failed (%s)\n", why_sc);
            return false;
        }
    }

    /* 37. Round-4 Batch 3 (Pins #5, #6, #7, #8, #9) */
    {
        /* Pin #5: nav.queue identical bar thickness, peak alpha (255), symmetric gaps & 1:1 whole-pixel rects at 1.0x/1.5x/2.0x */
        static const float scales[3] = {1.0f, 1.5f, 2.0f};
        mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
        for (int si = 0; si < 3; ++si) {
            float sc = scales[si];
            mzt_renderer_set_test_scale(rnd, sc, sc);
            if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) {
                mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);
                fprintf(stderr, "smoke-layout: pin5 build failed at scale %.2f\n", (double)sc);
                return false;
            }
            int tw = 0, th_px = 0;
            const uint8_t *rgba = NULL;
            int expect_sz = mzt_icon_phys_px(14.0f, sc);
            if (!mzt_renderer_get_image(rnd, MZT_IMG_NAV_QUEUE, &tw, &th_px, &rgba) ||
                tw != expect_sz || th_px != expect_sz || rgba == NULL) {
                mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);
                fprintf(stderr, "smoke-layout: pin5 nav.queue tex size mismatch at scale %.2f (got %dx%d, want %d)\n",
                        (double)sc, tw, th_px, expect_sz);
                return false;
            }
            /* Scan interior bar column x = tw / 3 to verify 3 identical horizontal bar bands */
            int probe_x = tw / 3;
            int b_start[8] = {0}, b_end[8] = {0}, b_peak[8] = {0};
            int b_count = 0;
            bool in_band = false;
            for (int y = 0; y < th_px; ++y) {
                int a = (int)rgba[(y * tw + probe_x) * 4 + 3];
                if (a > 0) {
                    if (!in_band) {
                        in_band = true;
                        if (b_count < 8) {
                            b_start[b_count] = y;
                            b_peak[b_count] = a;
                        }
                    } else if (b_count < 8 && a > b_peak[b_count]) {
                        b_peak[b_count] = a;
                    }
                    if (b_count < 8) b_end[b_count] = y + 1;
                } else if (in_band) {
                    in_band = false;
                    b_count++;
                }
            }
            if (in_band) b_count++;
            int h0 = (b_count == 3) ? (b_end[0] - b_start[0]) : 0;
            int h1 = (b_count == 3) ? (b_end[1] - b_start[1]) : 0;
            int h2 = (b_count == 3) ? (b_end[2] - b_start[2]) : 0;
            int g01 = (b_count == 3) ? (b_start[1] - b_end[0]) : -1;
            int g12 = (b_count == 3) ? (b_start[2] - b_end[1]) : -1;
            if (b_count != 3 || h0 < 1 || h0 != h1 || h1 != h2 ||
                b_peak[0] != 255 || b_peak[1] != 255 || b_peak[2] != 255 ||
                g01 < 1 || g01 != g12) {
                mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);
                fprintf(stderr, "smoke-layout: pin5 nav.queue uneven bars at scale %.2f "
                        "(bands=%d h=%d/%d/%d peak=%d/%d/%d gaps=%d/%d)\n",
                        (double)sc, b_count, h0, h1, h2, b_peak[0], b_peak[1], b_peak[2], g01, g12);
                return false;
            }
            /* Verify emitted UMBER_IMAGE rect for nav.queue is whole-pixel snapped and 1:1 with texture */
            bool found_cmd = false;
            for (uint32_t k = 0U; k < uf.count; ++k) {
                const umber_command *cmd = &uf.commands[k];
                if (cmd->kind == UMBER_IMAGE && cmd->ref == (uint32_t)MZT_IMG_NAV_QUEUE) {
                    found_cmd = true;
                    if (fabsf(cmd->x - floorf(cmd->x)) > 1e-4f ||
                        fabsf(cmd->y - floorf(cmd->y)) > 1e-4f ||
                        fabsf(cmd->w - (float)tw) > 1e-4f ||
                        fabsf(cmd->h - (float)th_px) > 1e-4f) {
                        mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);
                        fprintf(stderr, "smoke-layout: pin5 nav.queue draw rect not 1:1 snapped at scale %.2f "
                                "(rect=%.2f,%.2f %.2fx%.2f tex=%dx%d)\n",
                                (double)sc, (double)cmd->x, (double)cmd->y,
                                (double)cmd->w, (double)cmd->h, tw, th_px);
                        return false;
                    }
                    break;
                }
            }
            if (!found_cmd) {
                mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);
                fprintf(stderr, "smoke-layout: pin5 nav.queue draw command missing at scale %.2f\n", (double)sc);
                return false;
            }
        }
        mzt_renderer_set_test_scale(rnd, 1.0f, 1.0f);

        /* Pin #6: enlarged 16px star glyphs inside the exact same stable 90px strip width */
        if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) {
            fprintf(stderr, "smoke-layout: pin6 build failed\n");
            return false;
        }
        float pb_star_x[5] = {0};
        int pb_star_n = 0;
        for (uint32_t k = 0U; k < uf.count; ++k) {
            const umber_command *cmd = &uf.commands[k];
            if (cmd->kind == UMBER_IMAGE && cmd->element == (uint32_t)ID_PB_RATING_STRIP &&
                (cmd->ref == MZT_IMG_STAR_FULL || cmd->ref == MZT_IMG_STAR_HALF ||
                 cmd->ref == MZT_IMG_STAR_HALF_SEL || cmd->ref == MZT_IMG_STAR_EMPTY)) {
                if (fabsf(cmd->w - 16.0f) > 0.5f || fabsf(cmd->h - 16.0f) > 0.5f) {
                    fprintf(stderr, "smoke-layout: pin6 playerbar star expected 16x16, got %.1fx%.1f\n",
                            (double)cmd->w, (double)cmd->h);
                    return false;
                }
                if (pb_star_n < 5) pb_star_x[pb_star_n++] = cmd->x;
            }
        }
        if (pb_star_n != 5 || fabsf((pb_star_x[4] - pb_star_x[0]) - 72.0f) > 0.5f) {
            fprintf(stderr, "smoke-layout: pin6 playerbar star strip geometry failed (n=%d span=%.1f)\n",
                    pb_star_n, pb_star_n == 5 ? (double)(pb_star_x[4] - pb_star_x[0]) : -1.0);
            return false;
        }

        /* Pin #7: context menu hover stays stable across separators/headers/padding, clears outside rect */
        mzt_ctx_menu_begin(ui, 120.0f, 120.0f);
        mzt_ctx_menu_add_item(ui, "Play", "Enter", 1, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Remove", "Del", 2, 0, NULL);
        mzt_ctx_menu_add_header(ui, "Section");
        mzt_ctx_menu_add_item(ui, "Clear queue", "c", 3, 0, NULL);
        if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) || !ui->ctx_menu.rect.visible) {
            fprintf(stderr, "smoke-layout: pin7 ctx menu did not populate rect\n");
            return false;
        }
        float mx_in = ui->ctx_menu.rect.x + ui->ctx_menu.rect.w * 0.5f;
        float ry0 = ui->ctx_menu.rect.y + 4.0f + 12.0f;           /* item 0 */
        float rsep = ui->ctx_menu.rect.y + 4.0f + 24.0f + 4.0f;   /* separator */
        float ry2 = ui->ctx_menu.rect.y + 4.0f + 24.0f + 9.0f + 12.0f; /* item 2 */
        float rhdr = ui->ctx_menu.rect.y + 4.0f + 24.0f + 9.0f + 24.0f + 10.0f; /* header */

        SDL_Event mev;
        memset(&mev, 0, sizeof(mev));
        mev.type = SDL_EVENT_MOUSE_MOTION;
        mev.motion.x = mx_in; mev.motion.y = ry0;
        (void)mzt_ui_handle_event(ui, &mev, ipc, NULL);
        int h_item0 = ui->ctx_menu.hover_idx;

        mev.motion.x = mx_in; mev.motion.y = rsep;
        (void)mzt_ui_handle_event(ui, &mev, ipc, NULL);
        int h_on_sep = ui->ctx_menu.hover_idx;

        mev.motion.x = ui->ctx_menu.rect.x + 1.0f; mev.motion.y = ui->ctx_menu.rect.y + 1.0f;
        (void)mzt_ui_handle_event(ui, &mev, ipc, NULL);
        int h_on_pad = ui->ctx_menu.hover_idx;

        mev.motion.x = mx_in; mev.motion.y = ry2;
        (void)mzt_ui_handle_event(ui, &mev, ipc, NULL);
        int h_item2 = ui->ctx_menu.hover_idx;

        mev.motion.x = mx_in; mev.motion.y = rhdr;
        (void)mzt_ui_handle_event(ui, &mev, ipc, NULL);
        int h_on_hdr = ui->ctx_menu.hover_idx;

        SDL_Event kev;
        memset(&kev, 0, sizeof(kev));
        kev.type = SDL_EVENT_KEY_DOWN;
        kev.key.key = SDLK_DOWN;
        (void)mzt_ui_handle_event(ui, &kev, ipc, NULL);
        int h_key_dn = ui->ctx_menu.hover_idx;

        kev.key.key = SDLK_UP;
        (void)mzt_ui_handle_event(ui, &kev, ipc, NULL);
        int h_key_up1 = ui->ctx_menu.hover_idx;
        (void)mzt_ui_handle_event(ui, &kev, ipc, NULL);
        int h_key_up2 = ui->ctx_menu.hover_idx;

        mev.motion.x = ui->ctx_menu.rect.x - 12.0f; mev.motion.y = ui->ctx_menu.rect.y - 12.0f;
        (void)mzt_ui_handle_event(ui, &mev, ipc, NULL);
        int h_outside = ui->ctx_menu.hover_idx;
        mzt_ctx_menu_close(ui);

        if (h_item0 != 0 || h_on_sep != 0 || h_on_pad != 0 ||
            h_item2 != 2 || h_on_hdr != 2 ||
            h_key_dn != 4 || h_key_up1 != 2 || h_key_up2 != 0 ||
            h_outside != -1) {
            fprintf(stderr, "smoke-layout: pin7 ctx menu hover failed "
                    "(item0=%d sep=%d pad=%d item2=%d hdr=%d dn=%d up1=%d up2=%d out=%d)\n",
                    h_item0, h_on_sep, h_on_pad, h_item2, h_on_hdr,
                    h_key_dn, h_key_up1, h_key_up2, h_outside);
            return false;
        }

        /* Pin #8: in-memory area-downsampled thumbnail tier vs full-res tier without touching disk file */
        {
            char pin8_png[PATH_MAX + 32];
            char err8[128] = "";
            int n8 = snprintf(pin8_png, sizeof(pin8_png), "%s.pin8_art.png", save_path);
            bool saved8 = (n8 > 0 && (size_t)n8 < sizeof(pin8_png)) &&
                          mzt_renderer_draw(rnd, &uf, true, false) &&
                          mzt_renderer_save_png(rnd, pin8_png, err8, sizeof(err8));
            if (!saved8) {
                fprintf(stderr, "smoke-layout: pin8 failed to write temp PNG (%s)\n", err8);
                return false;
            }
            struct stat st_before, st_after;
            bool stat_ok = (stat(pin8_png, &st_before) == 0);
            mzt_icon_bank tb8;
            mzt_icon_bank_init(&tb8);
            mzt_icon_bank_set_sync_decode(&tb8, true);
            uint32_t thumb_slot = mzt_icon_bank_resolve_png_file_sized(&tb8, rnd, ui->theme, pin8_png, 26, NULL, NULL, NULL);
            uint32_t card_slot  = mzt_icon_bank_resolve_png_file_sized(&tb8, rnd, ui->theme, pin8_png, 200, NULL, NULL, NULL);
            int tw8 = 0, th8 = 0, cw8 = 0, ch8 = 0;
            bool got_t = mzt_renderer_get_image(rnd, thumb_slot, &tw8, &th8, NULL);
            bool got_c = mzt_renderer_get_image(rnd, card_slot, &cw8, &ch8, NULL);
            bool stat_after_ok = (stat(pin8_png, &st_after) == 0);
            bool phase_b_ok = smoke_umber_phase_b_volatile_images(rnd, ui->theme, pin8_png);
            mzt_icon_bank_destroy(&tb8);
            (void)remove(pin8_png);
            if (!stat_ok || !stat_after_ok || st_before.st_size != st_after.st_size ||
                !got_t || !got_c || thumb_slot == card_slot ||
                tw8 > 32 || th8 > 32 || (tw8 != 32 && th8 != 32) ||
                (cw8 != 256 && ch8 != 256) || !phase_b_ok) {
                fprintf(stderr, "smoke-layout: pin8 area-downsampled tiers / phase-b volatile failed "
                        "(slots=%u/%u thumb=%dx%d card=%dx%d sz=%lld/%lld phase_b=%d)\n",
                        thumb_slot, card_slot, tw8, th8, cw8, ch8,
                        (long long)st_before.st_size, (long long)st_after.st_size,
                        phase_b_ok ? 1 : 0);
                return false;
            }
        }

        /* Pin #9: Queue Review Diff... / Live Mirror banner gated strictly on queue_is_playlist_sourced */
        {
            mzt_ipc_state *qsyn = (mzt_ipc_state *)calloc(1U, sizeof(*qsyn));
            if (qsyn == NULL) return false;
            *qsyn = *st;
            qsyn->conn = MZT_CONN_CONNECTED;
            snprintf(qsyn->queue_source_name, sizeof(qsyn->queue_source_name), "%s", "Session Mix");
            snprintf(qsyn->queue_source_kind, sizeof(qsyn->queue_source_kind), "%s", "queue");
            qsyn->queue_is_playlist_sourced = false;

            mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
            (void)mzt_ui_build_frame(ui, width, height, qsyn, rnd, &uf);
            gishur_box tmp_b = {0};
            bool saved_has_diff = mzt_find_box(&ui->last_gframe, ID_BTN_QUEUE_DIFF, &tmp_b);
            bool saved_has_mirror = mzt_find_box(&ui->last_gframe, ID_CHK_LIVE_MIRROR, &tmp_b);

            snprintf(qsyn->queue_source_name, sizeof(qsyn->queue_source_name), "%s", "Favorites");
            snprintf(qsyn->queue_source_kind, sizeof(qsyn->queue_source_kind), "%s", "playlist");
            qsyn->queue_is_playlist_sourced = true;
            qsyn->diff_loaded = true;
            qsyn->queue_live_mirror = false;
            qsyn->diff_added_count = 0;
            qsyn->diff_removed_count = 0;
            qsyn->diff_moved_count = 0;
            qsyn->diff_ephemeral_count = 0;
            (void)mzt_ui_build_frame(ui, width, height, qsyn, rnd, &uf);
            bool synced_hidden = !mzt_find_box(&ui->last_gframe, ID_BTN_QUEUE_DIFF, &tmp_b);
            qsyn->diff_added_count = 3;
            qsyn->diff_removed_count = 2;
            qsyn->diff_moved_count = 1;
            (void)mzt_ui_build_frame(ui, width, height, qsyn, rnd, &uf);
            bool exact_diff = smoke_frame_has_text(&uf, ID_TOOLBAR_SUMMARY, "+3 -2 ↕1");
            bool pl_has_diff = mzt_find_box(&ui->last_gframe, ID_BTN_QUEUE_DIFF, &tmp_b);
            bool pl_has_mirror = mzt_find_box(&ui->last_gframe, ID_CHK_LIVE_MIRROR, &tmp_b);

            qsyn->queue_source_name[0] = '\0';
            snprintf(qsyn->queue_source_kind, sizeof(qsyn->queue_source_kind), "%s", "queue");
            qsyn->queue_is_playlist_sourced = false;
            (void)mzt_ui_build_frame(ui, width, height, qsyn, rnd, &uf);
            bool spont_has_diff = mzt_find_box(&ui->last_gframe, ID_BTN_QUEUE_DIFF, &tmp_b);
            bool spont_has_mirror = mzt_find_box(&ui->last_gframe, ID_CHK_LIVE_MIRROR, &tmp_b);
            free(qsyn);

            if (saved_has_diff || saved_has_mirror ||
                !synced_hidden || !exact_diff || !pl_has_diff || !pl_has_mirror ||
                spont_has_diff || spont_has_mirror) {
                fprintf(stderr, "smoke-layout: pin9 queue banner gating failed "
                        "(saved=%d/%d pl=%d/%d spont=%d/%d)\n",
                        saved_has_diff, saved_has_mirror,
                        pl_has_diff, pl_has_mirror,
                        spont_has_diff, spont_has_mirror);
                return false;
            }
        }

        /* Round-4 Batch 4 + Pin #10:
         * 1) Interactive 1:1 column drag-resizing on ALL track tables (Library, Queue, Playlists, History, Files, Extensions)
         * 2) Portal appearance drives system theme and accessibility preferences
         * 3) Extensions Manager modal hides retired connections by default with zero overlap & reveals on toggle
         * 4) Playback Output & Profile modal renders Shared and Bit-perfect mode sections cleanly without overlap
         */
        {
            /* 1) Per-view column drag-resize 1:1 across Library, Queue, Playlists, History, Files */
            static const mzt_view col_views[5] = {
                MZT_VIEW_LIBRARY, MZT_VIEW_QUEUE, MZT_VIEW_PLAYLISTS, MZT_VIEW_HISTORY, MZT_VIEW_FILES
            };
            static const char *col_view_names[5] = {
                "library", "queue", "playlists", "history", "files"
            };
            for (int vi = 0; vi < 5; ++vi) {
                mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
                ui->layout.show_right_sidebar = false;
                ui->history_subtab = 0;
                mzt_ui_set_view(ui, col_views[vi]);
                if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;

                gishur_box thb = {0};
                bool has_hdr = (col_views[vi] == MZT_VIEW_HISTORY)
                    ? (ui->last_hist_hdr_box.width > 10.0f && ui->last_hist_hdr_box.height > 4.0f)
                    : mzt_find_box(&ui->last_gframe, ID_TABLE_HEADER, &thb);
                if (col_views[vi] == MZT_VIEW_HISTORY) thb = ui->last_hist_hdr_box;

                mzt_col_table *vtbl = mzt_ui_col_table_for_view(ui, col_views[vi]);
                int dci = -1;
                if (has_hdr && vtbl != NULL) {
                    for (int ci = 0; ci + 1 < ui->last_solved_cols.count; ++ci) {
                        int ca = ui->last_solved_cols.col_indices[ci];
                        int cb = ui->last_solved_cols.col_indices[ci + 1];
                        if (ca >= 0 && ca < vtbl->count && cb >= 0 && cb < vtbl->count &&
                            ui->last_col_w[ci] >= vtbl->cols[ca].min_width + 28.0f &&
                            ui->last_col_w[ci + 1] >= vtbl->cols[cb].min_width + 28.0f) {
                            dci = ci;
                            break;
                        }
                    }
                }
                if (!has_hdr || dci < 0) {
                    fprintf(stderr, "smoke-layout: pin10 view '%s' missing resizable header/cols (has_hdr=%d solved=%d)\n",
                            col_view_names[vi], (int)has_hdr, ui->last_solved_cols.count);
                    return false;
                }
                float wb = ui->last_col_w[dci];
                float hx = ui->last_col_x[dci] + ui->last_col_w[dci] + 3.0f;
                float hy = thb.y + thb.height * 0.5f;
                send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, hx, hy, 1U);
                if (ui->drag_col_handle != dci || ui->drag_col_is_ext) {
                    fprintf(stderr, "smoke-layout: pin10 view '%s' handle hit mismatch (got %d ext=%d expected %d)\n",
                            col_view_names[vi], ui->drag_col_handle, (int)ui->drag_col_is_ext, dci);
                    return false;
                }
                for (int step = 1; step <= 4; ++step) {
                    send_mouse_move_ev(ui, ipc, hx + (float)step * 6.0f, hy, SDL_BUTTON_LMASK);
                    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
                }
                send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, hx + 24.0f, hy, 1U);
                if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
                float wa = ui->last_col_w[dci];
                if (fabsf((wa - wb) - 24.0f) > 8.0f) {
                    fprintf(stderr, "smoke-layout: pin10 view '%s' col drag delta mismatch (%.1f -> %.1f, delta=%.1f)\n",
                            col_view_names[vi], (double)wb, (double)wa, (double)(wa - wb));
                    return false;
                }
            }

            /* Extensions track table 1:1 column drag-resize */
            {
                mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
                ui->layout.show_right_sidebar = false;
                mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
                ui->ext_subtab = 5; /* Liked Songs track table in demo fixture */
                snprintf(ui->ext_active_dest, sizeof(ui->ext_active_dest), "%s", "liked");
                ui->ext_nav_count = 0;
                if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
                if (ui->ext_hdr_zone_count <= 0) {
                    fprintf(stderr, "smoke-layout: pin10 extensions table did not register any header drag zones\n");
                    return false;
                }
                const mzt_ext_hdr_zone *ez = &ui->ext_hdr_zones[0];
                int dci = -1;
                for (int ci = 0; ci + 1 < ez->solved.count; ++ci) {
                    int ea = ez->solved.col_indices[ci];
                    int eb = ez->solved.col_indices[ci + 1];
                    if (ea >= 0 && ea < ui->layout.ext_track_cols.count &&
                        eb >= 0 && eb < ui->layout.ext_track_cols.count &&
                        ez->col_w[ci] >= ui->layout.ext_track_cols.cols[ea].min_width + 28.0f &&
                        ez->col_w[ci + 1] >= ui->layout.ext_track_cols.cols[eb].min_width + 28.0f) {
                        dci = ci;
                        break;
                    }
                }
                if (dci < 0) {
                    fprintf(stderr, "smoke-layout: pin10 extensions header zone has no resizable adjacent pair\n");
                    return false;
                }
                float wb = ez->col_w[dci];
                float hx = ez->col_x[dci] + ez->col_w[dci] + 3.0f;
                float hy = ez->rect.y + ez->rect.height * 0.5f;
                send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, hx, hy, 1U);
                if (ui->drag_col_handle != dci || !ui->drag_col_is_ext) {
                    fprintf(stderr, "smoke-layout: pin10 extensions handle hit mismatch (got %d ext=%d expected %d)\n",
                            ui->drag_col_handle, (int)ui->drag_col_is_ext, dci);
                    return false;
                }
                for (int step = 1; step <= 4; ++step) {
                    send_mouse_move_ev(ui, ipc, hx + (float)step * 6.0f, hy, SDL_BUTTON_LMASK);
                    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
                }
                send_mouse_btn_ev(ui, ipc, false, SDL_BUTTON_LEFT, hx + 24.0f, hy, 1U);
                if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) return false;
                float wa = ui->ext_hdr_zone_count > 0 ? ui->ext_hdr_zones[0].col_w[dci] : 0.0f;
                if (fabsf((wa - wb) - 24.0f) > 8.0f) {
                    fprintf(stderr, "smoke-layout: pin10 extensions col drag delta mismatch (%.1f -> %.1f, delta=%.1f)\n",
                            (double)wb, (double)wa, (double)(wa - wb));
                    return false;
                }
            }

            /* 2) Pin #3: system theme follows portal appearance and lists skins. */
            {
                mzt_ui_set_theme(ui, MZT_THEME_SYSTEM);
                ush_portal_appearance app = {.initial_read_done = true, .color_scheme = USH_COLOR_SCHEME_LIGHT};
                mzt_ui_set_portal_appearance(ui, &app);
                bool sys_light_ok = (ui->layout.theme == MZT_THEME_SYSTEM) &&
                                    !mzt_ui_effective_is_dark(ui) &&
                                    ui->theme != NULL && !ui->theme->is_dark && smoke_text_optics(rnd, false);
                uint32_t light_bg = ui->theme != NULL ? ui->theme->window_base : 0U;

                app.color_scheme = USH_COLOR_SCHEME_DARK;
                mzt_ui_set_portal_appearance(ui, &app);
                bool sys_dark_ok = (ui->layout.theme == MZT_THEME_SYSTEM) &&
                                   mzt_ui_effective_is_dark(ui) &&
                                   ui->theme != NULL && ui->theme->is_dark &&
                                   ui->theme->window_base != light_bg && smoke_text_optics(rnd, true);

                app.color_scheme = USH_COLOR_SCHEME_UNKNOWN;
                app.has_reduced_motion = app.reduced_motion = true;
                app.has_reduced_transparency = app.reduced_transparency = true;
                mzt_ui_set_portal_appearance(ui, &app);
                bool sys_preferences_ok = mzt_ui_effective_is_dark(ui) &&
                                          ui->system_reduced_motion && ui->system_reduced_transparency;

                app = (ush_portal_appearance){.initial_read_done = true, .color_scheme = USH_COLOR_SCHEME_LIGHT};
                mzt_ui_set_portal_appearance(ui, &app);
                bool sys_back_ok = (ui->layout.theme == MZT_THEME_SYSTEM) &&
                                   !mzt_ui_effective_is_dark(ui) &&
                                   ui->theme != NULL && !ui->theme->is_dark &&
                                   ui->theme->window_base == light_bg && smoke_text_optics(rnd, false) &&
                                   !ui->system_reduced_motion && !ui->system_reduced_transparency;

                char skin_names[8][64];
                size_t skin_cnt = mzt_ui_list_skins(ui, skin_names, 8U);
                bool skin_ok = (skin_cnt >= 1U && strcmp(skin_names[0], "classic") == 0);
                mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
                if (!sys_light_ok || !sys_dark_ok || !sys_preferences_ok || !sys_back_ok || !skin_ok) {
                    fprintf(stderr, "smoke-layout: pin3 system theme/skin failed (light=%d dark=%d prefs=%d back=%d skin=%d cnt=%zu)\n",
                            (int)sys_light_ok, (int)sys_dark_ok, (int)sys_preferences_ok,
                            (int)sys_back_ok, (int)skin_ok, skin_cnt);
                    return false;
                }
            }

            /* 3) Pin #1: Extensions Manager hides retired connections by default with zero overlap */
            {
                mzt_ipc_state *rsyn = (mzt_ipc_state *)calloc(1U, sizeof(*rsyn));
                mzt_ext_info *rexts = (mzt_ext_info *)calloc(1U, sizeof(*rexts));
                mzt_ext_conn *rconns = (mzt_ext_conn *)calloc(3U, sizeof(*rconns));
                if (rsyn == NULL || rexts == NULL || rconns == NULL) {
                    free(rsyn); free(rexts); free(rconns);
                    return false;
                }
                *rsyn = *st;
                rsyn->conn = MZT_CONN_CONNECTED;
                rsyn->protocol_version = 2;
                rsyn->extensions_loaded = true;
                rsyn->extensions = rexts;
                rsyn->extension_count = 1U;
                snprintf(rexts[0].id, sizeof(rexts[0].id), "%s", "example.service");
                snprintf(rexts[0].name, sizeof(rexts[0].name), "%s", "Example Service");
                snprintf(rexts[0].version, sizeof(rexts[0].version), "%s", "0.2.3");
                snprintf(rexts[0].state, sizeof(rexts[0].state), "%s", "ready");
                rexts[0].enabled = true;
                rexts[0].can_invoke_actions = true;
                rexts[0].has_can_invoke_actions = true;
                rexts[0].has_catalogue = true;

                snprintf(rconns[0].connection, sizeof(rconns[0].connection), "%s", "conn-active-1");
                snprintf(rconns[0].account_label, sizeof(rconns[0].account_label), "%s", "Primary Account");
                rconns[0].generation = 1;
                rconns[0].connected = true;
                rconns[0].retired = false;

                snprintf(rconns[1].connection, sizeof(rconns[1].connection), "%s", "conn-retired-1");
                snprintf(rconns[1].account_label, sizeof(rconns[1].account_label), "%s", "Retired Legacy Account Alpha");
                rconns[1].generation = 1;
                rconns[1].connected = false;
                rconns[1].retired = true;

                snprintf(rconns[2].connection, sizeof(rconns[2].connection), "%s", "conn-retired-2");
                snprintf(rconns[2].account_label, sizeof(rconns[2].account_label), "%s", "Retired Legacy Account Beta");
                rconns[2].generation = 1;
                rconns[2].connected = false;
                rconns[2].retired = true;

                rexts[0].connections = rconns;
                rexts[0].connection_count = 3U;
                rexts[0].connection_cap = 3U;

                /* Unrelated catalogue error must not leak into Extensions Manager vault notice */
                snprintf(rsyn->ext_error, sizeof(rsyn->ext_error), "%s", "Selected items are stale or unavailable.");
                rsyn->ext_manager_notice[0] = '\0';

                mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
                mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, NULL);
                ui->ext_mgr_selected = 0;
                bool b1 = mzt_ui_build_frame(ui, width, height, rsyn, rnd, &uf) &&
                          mzt_renderer_draw(rnd, &uf, false, true);
                bool has_trust = buf_contains_bytes(ui->text_arena, ui->text_used,
                                                    "Extensions run locally with your user permissions and are not sandboxed.");
                bool has_active = buf_contains_bytes(ui->text_arena, ui->text_used, "Primary Account");
                bool hides_retired = !buf_contains_bytes(ui->text_arena, ui->text_used, "Retired Legacy Account Alpha") &&
                                     buf_contains_bytes(ui->text_arena, ui->text_used, "Show retired (2)");
                gishur_box b_vn = {0};
                bool no_stale_leak = !buf_contains_bytes(ui->text_arena, ui->text_used, "Selected items are stale or unavailable.") &&
                                     !mzt_find_box(&ui->last_sheet_gframe, ID_SH_AUTH_NOTICE, &b_vn);
                bool no_em1 = !buf_contains_bytes(ui->text_arena, ui->text_used, "\xE2\x80\x94");
                mzt_ui_post_draw_scrub(ui);

                gishur_box b_det = {0}, b_sep = {0}, b_vrow = {0};
                bool no_overlap = mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_DETAIL_VP, &b_det) &&
                                  mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_STORAGE_SEP, &b_sep) &&
                                  mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_ROW, &b_vrow) &&
                                  (b_det.y + b_det.height <= b_sep.y + 1.0f) &&
                                  (b_sep.y + b_sep.height <= b_vrow.y + 40.0f);

                /* Find and click MZT_MGR_HIT_TOGGLE_RETIRED */
                bool toggle_found = false;
                for (int hi = 0; hi < ui->ext_mgr_hit_count; ++hi) {
                    if (ui->ext_mgr_hits[hi].kind == MZT_MGR_HIT_TOGGLE_RETIRED) {
                        gishur_box tr = ui->ext_mgr_hits[hi].rect;
                        send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, tr.x + 8.0f, tr.y + 8.0f, 1U);
                        toggle_found = true;
                        break;
                    }
                }
                bool b2 = toggle_found && ui->ext_mgr_show_retired &&
                          mzt_ui_build_frame(ui, width, height, rsyn, rnd, &uf);
                bool shows_retired = b2 &&
                                     buf_contains_bytes(ui->text_arena, ui->text_used, "Retired Legacy Account Alpha") &&
                                     buf_contains_bytes(ui->text_arena, ui->text_used, "Hide retired (2)");
                mzt_ui_post_draw_scrub(ui);
                mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
                free(rconns);
                free(rexts);
                free(rsyn);

                if (!b1 || !has_trust || !has_active || !hides_retired || !no_stale_leak ||
                    !no_em1 || !no_overlap || !shows_retired) {
                    fprintf(stderr, "smoke-layout: pin1 extensions manager failed "
                            "(b1=%d trust=%d act=%d hide=%d noleak=%d noem=%d novlp=%d show=%d)\n",
                            (int)b1, (int)has_trust, (int)has_active, (int)hides_retired,
                            (int)no_stale_leak, (int)no_em1, (int)no_overlap, (int)shows_retired);
                    return false;
                }
            }

            /* 4) Pin #2: Playback Output & Profile renders Shared + Bit-perfect cards cleanly */
            {
                mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
                mzt_dialogs_open(ui, MZT_DLG_PLAYBACK_PROFILE, ipc, NULL);
                bool bpb = mzt_ui_build_frame(ui, width, height, st, rnd, &uf) &&
                           mzt_renderer_draw(rnd, &uf, false, true);
                bool has_shared = buf_contains_bytes(ui->text_arena, ui->text_used, "Shared");
                bool has_bp = buf_contains_bytes(ui->text_arena, ui->text_used, "Bit-perfect");
                bool has_ra = buf_contains_bytes(ui->text_arena, ui->text_used, "Disk read-ahead");
                bool no_em2 = !buf_contains_bytes(ui->text_arena, ui->text_used, "\xE2\x80\x94");
                mzt_ui_post_draw_scrub(ui);

                /* Check no two interactive hits overlap inside the Playback Profile dialog */
                bool pb_no_overlap = (ui->dlg.hit_count >= 6);
                for (int i = 0; i < ui->dlg.hit_count && pb_no_overlap; ++i) {
                    for (int j = i + 1; j < ui->dlg.hit_count; ++j) {
                        gishur_box a = ui->dlg.hits[i].rect;
                        gishur_box b = ui->dlg.hits[j].rect;
                        float ix0 = a.x > b.x ? a.x : b.x;
                        float iy0 = a.y > b.y ? a.y : b.y;
                        float ix1 = (a.x + a.width) < (b.x + b.width) ? (a.x + a.width) : (b.x + b.width);
                        float iy1 = (a.y + a.height) < (b.y + b.height) ? (a.y + a.height) : (b.y + b.height);
                        if (ix1 - ix0 > 1.0f && iy1 - iy0 > 1.0f) {
                            pb_no_overlap = false;
                            break;
                        }
                    }
                }
                /* Verify side-by-side Shared and Bit-perfect mode card checkboxes and toggle mode */
                gishur_box sh_hit = {0}, bp_hit = {0};
                bool found_sh_hit = false, found_bp_hit = false;
                float mid_x = ui->dlg.body_rect.x + ui->dlg.body_rect.width * 0.5f;
                for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                    if (ui->dlg.hits[hi].kind == MZT_DHIT_TOGGLE) {
                        gishur_box hr = ui->dlg.hits[hi].rect;
                        if (hr.x < mid_x && (!found_sh_hit || hr.y < sh_hit.y)) {
                            sh_hit = hr;
                            found_sh_hit = true;
                        } else if (hr.x >= mid_x && (!found_bp_hit || hr.y < bp_hit.y)) {
                            bp_hit = hr;
                            found_bp_hit = true;
                        }
                    }
                }
                int saved_hits = ui->dlg.hit_count;
                bool mode_switch_ok = false;
                if (found_sh_hit && found_bp_hit && fabsf(sh_hit.y - bp_hit.y) <= 2.0f) {
                    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, bp_hit.x + 8.0f, bp_hit.y + 8.0f, 1U);
                    bool to_bp = ui->dlg.audio_exclusive;
                    send_mouse_btn_ev(ui, ipc, true, SDL_BUTTON_LEFT, sh_hit.x + 8.0f, sh_hit.y + 8.0f, 1U);
                    bool back_sh = !ui->dlg.audio_exclusive;
                    mode_switch_ok = to_bp && back_sh;
                }
                mzt_dialogs_close(ui, NULL);
                if (!bpb || !has_shared || !has_bp || !has_ra || !no_em2 || !pb_no_overlap || !mode_switch_ok) {
                    fprintf(stderr, "smoke-layout: pin2 playback profile failed "
                            "(bpb=%d sh=%d bp=%d ra=%d noem=%d novlp=%d sw=%d hits=%d)\n",
                            (int)bpb, (int)has_shared, (int)has_bp, (int)has_ra,
                            (int)no_em2, (int)pb_no_overlap, (int)mode_switch_ok, saved_hits);
                    return false;
                }
            }
        }

        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        (void)mzt_ui_build_frame(ui, width, height, st, rnd, &uf);
    }

    /* 38. Verify apply_track_rating_everywhere across all collections + status effective_rating: null clears PlayerBar */
    {
        mzt_ipc *r_ipc = mzt_ipc_create();
        if (r_ipc == NULL) return false;
        mzt_ipc_state *rs = (mzt_ipc_state *)mzt_ipc_get_state(r_ipc);
        rs->conn = MZT_CONN_CONNECTED;
        const char *ext_uri = "muzaiten-ext:ext.demo/item-77";
        snprintf(rs->current_path, sizeof(rs->current_path), "%s", ext_uri);
        rs->current_rating = -1;
        snprintf(rs->ext_active_id, sizeof(rs->ext_active_id), "ext.demo");

        rs->queue_items = (mzt_track *)calloc(1U, sizeof(mzt_track));
        rs->queue_count = 1U; rs->queue_cap = 1U;
        snprintf(rs->queue_items[0].path, sizeof(rs->queue_items[0].path), "%s", ext_uri);
        rs->queue_items[0].effective_rating = -1;

        rs->lib_tracks = (mzt_track *)calloc(1U, sizeof(mzt_track));
        rs->lib_track_count = 1U; rs->lib_track_cap = 1U;
        snprintf(rs->lib_tracks[0].path, sizeof(rs->lib_tracks[0].path), "%s", ext_uri);
        rs->lib_tracks[0].effective_rating = -1;

        rs->playlist_tracks = (mzt_playlist_track *)calloc(1U, sizeof(mzt_playlist_track));
        rs->playlist_track_count = 1U; rs->playlist_track_cap = 1U;
        snprintf(rs->playlist_tracks[0].track.path, sizeof(rs->playlist_tracks[0].track.path), "%s", ext_uri);
        rs->playlist_tracks[0].track.effective_rating = -1;

        rs->search_hits = (mzt_search_hit *)calloc(1U, sizeof(mzt_search_hit));
        rs->search_hit_count = 1U; rs->search_hit_cap = 1U;
        snprintf(rs->search_hits[0].track.path, sizeof(rs->search_hits[0].track.path), "%s", ext_uri);
        rs->search_hits[0].track.effective_rating = -1;

        rs->history_rows = (mzt_history_row *)calloc(1U, sizeof(mzt_history_row));
        rs->history_count = 1U; rs->history_cap = 1U;
        snprintf(rs->history_rows[0].track.path, sizeof(rs->history_rows[0].track.path), "%s", ext_uri);
        rs->history_rows[0].track.effective_rating = -1;

        rs->ext_items = (mzt_ext_item *)calloc(1U, sizeof(mzt_ext_item));
        rs->ext_item_count = 1U; rs->ext_item_cap = 1U;
        snprintf(rs->ext_items[0].delivering_key, sizeof(rs->ext_items[0].delivering_key), "item-77");
        rs->ext_items[0].rating = -1;

        mzt_ipc_apply_track_rating(r_ipc, ext_uri, NULL, NULL, 80);
        bool all_80 = (rs->current_rating == 80) &&
                      (rs->queue_items[0].effective_rating == 80 && rs->queue_items[0].has_user_rating) &&
                      (rs->lib_tracks[0].effective_rating == 80 && rs->lib_tracks[0].has_user_rating) &&
                      (rs->playlist_tracks[0].track.effective_rating == 80) &&
                      (rs->search_hits[0].track.effective_rating == 80) &&
                      (rs->history_rows[0].track.effective_rating == 80) &&
                      (rs->ext_items[0].rating == 80);

        /* Library domain delta updates every cached view to 60 */
        const char *lib_ev = "{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"rating\"],"
                             "\"path\":\"muzaiten-ext:ext.demo/item-77\",\"effective_rating\":60}";
        bool ev_ok = mzt_ipc_ingest_json_line(r_ipc, lib_ev) &&
                     rs->current_rating == 60 &&
                     rs->queue_items[0].effective_rating == 60 &&
                     rs->lib_tracks[0].effective_rating == 60 &&
                     rs->ext_items[0].rating == 60;

        /* Status delta with effective_rating: null clears current_rating to -1 even without track_changed */
        const char *st_ev = "{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{"
                            "\"playback_status\":\"Playing\",\"track\":{"
                            "\"title\":\"Stream\",\"path\":\"muzaiten-ext:ext.demo/item-77\","
                            "\"effective_rating\":null}}}";
        bool null_ok = mzt_ipc_ingest_json_line(r_ipc, st_ev) && (rs->current_rating == -1);

        mzt_ipc_destroy(r_ipc);
        if (!all_80 || !ev_ok || !null_ok) {
            fprintf(stderr, "smoke-layout: rating sync / null clear check failed (all80=%d ev=%d null=%d)\n",
                    all_80 ? 1 : 0, ev_ok ? 1 : 0, null_ok ? 1 : 0);
            return false;
        }
    }

    /* 39. Verify R5 review repairs:
     *   (a) Rejected extension rating rollback + overlapping clicks baseline + authoritative ratingEdit.path mismatch
     *       + connection-scoped mirroring (Findings 1, 3, 4)
     *   (b) Pathless bytes-only artwork update does NOT trigger global PNG cache invalidation (Finding 7)
     *   (c) Escape cancels modal scrollbar drag and dismissed modals ignore subsequent motion (Finding 9) */
    {
        bool r5_ok = true;

        /* (a) AF_UNIX loopback IPC check for REQ_RATE rollback, overlapping edits, path mismatch & conn scoping */
        char rsock[108];
        snprintf(rsock, sizeof(rsock), "/tmp/mzt-smoke-r5-%ld.sock", (long)getpid());
        (void)unlink(rsock);
        int rlfd = socket(AF_UNIX, SOCK_STREAM, 0);
        int rpfd = -1;
        mzt_ipc *r5_ipc = NULL;
        char rwire[8192];
        if (rlfd >= 0) {
            struct sockaddr_un addr;
            memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            cat_copy(addr.sun_path, sizeof(addr.sun_path), rsock);
            if (bind(rlfd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(rlfd, 2) == 0) {
                (void)fcntl(rlfd, F_SETFL, O_NONBLOCK);
                r5_ipc = mzt_ipc_create();
                if (r5_ipc != NULL && mzt_ipc_connect(r5_ipc, rsock)) {
                    for (int tries = 0; tries < 20 && rpfd < 0; ++tries) {
                        rpfd = accept(rlfd, NULL, NULL);
                        if (rpfd < 0) SDL_Delay(2);
                    }
                    if (rpfd >= 0) (void)fcntl(rpfd, F_SETFL, O_NONBLOCK);
                }
            }
        }
        if (r5_ipc == NULL || rpfd < 0) {
            fprintf(stderr, "smoke-layout: r5 loopback socket setup failed\n");
            r5_ok = false;
        } else {
            (void)smoke_peer_drain(rpfd, r5_ipc, rwire, sizeof(rwire));
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc,
                "{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":false,\"store_generation\":\"r5\",\"incarnation\":1}");
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc, "{\"ok\":true,\"subscribed\":true}");
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc,
                "{\"ok\":true,\"playback_status\":\"Playing\",\"track\":{\"title\":\"Song A\",\"path\":\"/music/a.flac\",\"effective_rating\":20}}");
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc, "{\"ok\":true,\"items\":[],\"total\":0}");
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc, "{\"ok\":true}");

            mzt_ipc_state *rs = (mzt_ipc_state *)mzt_ipc_get_state(r5_ipc);
            const char *ext_uri = "muzaiten-ext:ext.demo/trk-9";
            snprintf(rs->ext_active_id, sizeof(rs->ext_active_id), "ext.demo");
            snprintf(rs->ext_connection_id, sizeof(rs->ext_connection_id), "conn-a");
            rs->ext_items = (mzt_ext_item *)calloc(1U, sizeof(mzt_ext_item));
            rs->ext_item_count = 1U; rs->ext_item_cap = 1U;
            snprintf(rs->ext_items[0].delivering_key, sizeof(rs->ext_items[0].delivering_key), "trk-9");
            rs->ext_items[0].rating = 40;

            rs->queue_items = (mzt_track *)calloc(4U, sizeof(mzt_track));
            rs->queue_count = 4U; rs->queue_cap = 4U;
            snprintf(rs->queue_items[0].path, sizeof(rs->queue_items[0].path), "%s", ext_uri);
            snprintf(rs->queue_items[0].ext_connection_id, sizeof(rs->queue_items[0].ext_connection_id), "conn-a");
            rs->queue_items[0].effective_rating = 40;
            snprintf(rs->queue_items[1].path, sizeof(rs->queue_items[1].path), "%s", ext_uri);
            snprintf(rs->queue_items[1].ext_connection_id, sizeof(rs->queue_items[1].ext_connection_id), "conn-b");
            rs->queue_items[1].effective_rating = -1;
            snprintf(rs->queue_items[2].path, sizeof(rs->queue_items[2].path), "/music/a.flac");
            rs->queue_items[2].effective_rating = 20;
            snprintf(rs->queue_items[3].path, sizeof(rs->queue_items[3].path), "/music/b.flac");
            rs->queue_items[3].effective_rating = -1;

            /* Overlapping clicks on conn-a (40 -> 80 -> 100): first fails (stays 100), second fails (restores 40!),
             * and conn-b queue row MUST remain untouched (-1). */
            (void)smoke_peer_drain(rpfd, r5_ipc, rwire, sizeof(rwire));
            bool sent1 = mzt_ipc_rate_track_ex(r5_ipc, ext_uri, "conn-a", 80, false);
            bool opt1_ok = sent1 && rs->ext_items[0].rating == 80 &&
                           rs->queue_items[0].effective_rating == 80 &&
                           rs->queue_items[1].effective_rating == -1;
            bool sent2 = mzt_ipc_rate_track_ex(r5_ipc, ext_uri, "conn-a", 100, false);
            bool opt2_ok = sent2 && rs->ext_items[0].rating == 100 &&
                           rs->queue_items[0].effective_rating == 100 &&
                           rs->queue_items[1].effective_rating == -1;
            (void)smoke_peer_drain(rpfd, r5_ipc, rwire, sizeof(rwire));
            bool wire_conn_ok = (strstr(rwire, "\"extension_connection_id\":\"conn-a\"") != NULL);
            /* Fail req #1 -> newer req #2 is still in flight, so UI stays at 100 */
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc, "{\"ok\":false,\"error\":\"rejected 1\"}");
            bool err1_keep_ok = (rs->ext_items[0].rating == 100 && rs->queue_items[0].effective_rating == 100);
            /* Fail req #2 -> no more pending edits -> restores original baseline 40 (NOT 80!) */
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc, "{\"ok\":false,\"error\":\"rejected 2\"}");
            bool err2_rb_ok = (rs->ext_items[0].rating == 40 && rs->queue_items[0].effective_rating == 40 &&
                               rs->queue_items[1].effective_rating == -1);
            /* Drain status + queue refreshes queued on final error (and restore our test queue items) */
            (void)smoke_peer_drain(rpfd, r5_ipc, rwire, sizeof(rwire));
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc,
                "{\"ok\":true,\"playback_status\":\"Playing\",\"track\":{\"title\":\"Song A\",\"path\":\"/music/a.flac\",\"effective_rating\":20}}");
            (void)smoke_peer_drain(rpfd, r5_ipc, rwire, sizeof(rwire));
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc,
                "{\"ok\":true,\"items\":["
                "{\"path\":\"muzaiten-ext:ext.demo/trk-9\",\"extension_connection_id\":\"conn-a\",\"effective_rating\":40},"
                "{\"path\":\"muzaiten-ext:ext.demo/trk-9\",\"extension_connection_id\":\"conn-b\",\"effective_rating\":null},"
                "{\"path\":\"/music/a.flac\",\"effective_rating\":20},"
                "{\"path\":\"/music/b.flac\",\"effective_rating\":null}"
                "],\"total\":4}");

            /* Authoritative ratingEdit.path mismatch rollback: send NULL path while client thinks current is a.flac (20),
             * server actually rated b.flac to 90 -> a.flac restores 20, b.flac becomes 90! */
            bool sent3 = mzt_ipc_rate_track_ex(r5_ipc, NULL, NULL, 90, false);
            bool opt3_ok = sent3 && rs->current_rating == 90 && rs->queue_items[2].effective_rating == 90;
            (void)smoke_peer_drain(rpfd, r5_ipc, rwire, sizeof(rwire));
            (void)smoke_peer_send_and_poll(rpfd, r5_ipc,
                "{\"ok\":true,\"status\":{\"playback_status\":\"Playing\",\"track\":{\"title\":\"Song B\",\"path\":\"/music/b.flac\",\"effective_rating\":90}},"
                "\"ratingEdit\":{\"id\":\"e1\",\"recording\":\"recording_1\",\"path\":\"/music/b.flac\",\"value\":90}}");
            bool mismatch_ok = (strcmp(rs->current_path, "/music/b.flac") == 0) &&
                               (rs->current_rating == 90) &&
                               (rs->queue_items[2].effective_rating == 20) &&
                               (rs->queue_items[3].effective_rating == 90);

            /* (b) Pathless bytes-only artwork update MUST NOT trigger global PNG cache invalidation */
            char png_r5[PATH_MAX + 32];
            char png_err[128] = "";
            int r5pn = snprintf(png_r5, sizeof(png_r5), "%s.r5_art.png", save_path);
            bool png_ok = (r5pn > 0 && (size_t)r5pn < sizeof(png_r5)) &&
                          mzt_renderer_draw(rnd, &uf, true, false) &&
                          mzt_renderer_save_png(rnd, png_r5, png_err, sizeof(png_err));
            mzt_ui_post_draw_scrub(ui);
            bool art_bytes_ok = false;
            if (png_ok) {
                mzt_icon_bank_set_sync_decode(&ui->icon_bank, false);
                (void)mzt_icon_bank_resolve_png_file(&ui->icon_bank, rnd, ui->theme, png_r5, NULL, NULL, NULL);
                double dl = mzt_now_ms() + 2000.0;
                while (mzt_now_ms() < dl) {
                    if (mzt_icon_bank_pump_decoded(&ui->icon_bank, rnd, 8)) break;
                    SDL_Delay(2);
                }
                uint32_t loaded = mzt_icon_bank_resolve_png_file(&ui->icon_bank, rnd, ui->theme, png_r5, NULL, NULL, NULL);
                ui->live_seen_art_inval_rev = rs->artwork_invalidation_rev;
                /* Unrelated bytes-only artwork update (empty path, invalidated=false) */
                (void)mzt_ipc_artwork_handle_update(r5_ipc, "unrelated-bytes-key", "", false);
                uint64_t slot_b = rs->artwork_invalidation_rev % 64ULL;
                bool non_global_flag = !rs->art_inval_is_global[slot_b] && rs->art_inval_ring[slot_b][0] == '\0';
                mzt_ui_sync_live_ipc(ui, r5_ipc, mzt_now_ms());
                uint32_t after_bytes = mzt_icon_bank_resolve_png_file(&ui->icon_bank, rnd, ui->theme, png_r5, NULL, NULL, NULL);
                bool no_refresh_on_bytes = (after_bytes == loaded) && !mzt_icon_bank_has_pending(&ui->icon_bank);
                /* Global invalidation keeps an unchanged file resident. */
                (void)mzt_ipc_artwork_handle_update(r5_ipc, "", "", true);
                uint64_t slot_g = rs->artwork_invalidation_rev % 64ULL;
                bool global_flag = rs->art_inval_is_global[slot_g];
                mzt_ui_sync_live_ipc(ui, r5_ipc, mzt_now_ms());
                (void)mzt_icon_bank_resolve_png_file(&ui->icon_bank, rnd, ui->theme, png_r5, NULL, NULL, NULL);
                bool global_unchanged = !mzt_icon_bank_has_pending(&ui->icon_bank);
                dl = mzt_now_ms() + 1000.0;
                while (mzt_icon_bank_has_pending(&ui->icon_bank) && mzt_now_ms() < dl) {
                    (void)mzt_icon_bank_pump_decoded(&ui->icon_bank, rnd, 8);
                    SDL_Delay(2);
                }
                (void)remove(png_r5);
                art_bytes_ok = (loaded >= (uint32_t)MZT_IMG_COVER_BASE) && non_global_flag &&
                               no_refresh_on_bytes && global_flag && global_unchanged;
            }

            if (!opt1_ok || !opt2_ok || !wire_conn_ok || !err1_keep_ok || !err2_rb_ok ||
                !opt3_ok || !mismatch_ok || !art_bytes_ok) {
                fprintf(stderr,
                        "smoke-layout: r5 rating/art checks failed (opt1=%d opt2=%d wconn=%d e1=%d e2=%d opt3=%d mis=%d art=%d)\n",
                        opt1_ok, opt2_ok, wire_conn_ok, err1_keep_ok, err2_rb_ok,
                        opt3_ok, mismatch_ok, art_bytes_ok);
                r5_ok = false;
            }
        }
        if (rpfd >= 0) close(rpfd);
        if (rlfd >= 0) close(rlfd);
        if (r5_ipc != NULL) mzt_ipc_destroy(r5_ipc);
        (void)unlink(rsock);

        /* (c) Escape cancels modal scrollbar drag & dismissed modals / released LMB ignore motion */
        {
            mzt_ipc *m_ipc = mzt_ipc_create();
            mzt_ipc_state *ms = m_ipc != NULL ? (mzt_ipc_state *)mzt_ipc_get_state(m_ipc) : NULL;
            if (m_ipc == NULL || ms == NULL) {
                r5_ok = false;
            } else {
                ms->playlists_loaded = true;
                ms->playlists = (mzt_playlist_info *)calloc(24U, sizeof(mzt_playlist_info));
                ms->playlist_count = 24U;
                ms->playlist_cap = 24U;
                for (size_t i = 0U; i < 24U; ++i) {
                    ms->playlists[i].id = (int64_t)(i + 1U);
                    snprintf(ms->playlists[i].name, sizeof(ms->playlists[i].name), "Playlist %zu", i + 1U);
                }
                ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
                ui->add_pl_scroll_y = 0.0;
                (void)mzt_ui_build_frame(ui, width, height, ms, rnd, &uf);
                mzt_sb_rect hr = {0};
                bool has_hr = mzt_overlay_sb_handle_rect(ui->add_pl_sb.last_vp, ui->add_pl_scroll_y,
                                                         ui->add_pl_sb.last_max_scroll,
                                                         ui->add_pl_sb.last_page_h, &hr);
                float hx = hr.x + hr.w * 0.5f;
                float hy = hr.y + hr.h * 0.5f;
                send_mouse_btn_ev(ui, m_ipc, true, SDL_BUTTON_LEFT, hx, hy, 1U);
                bool started = has_hr && ui->add_pl_sb.dragging;
                /* Escape closes modal AND cancels scrollbar drag */
                send_key_ev(ui, m_ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
                bool esc_cancelled = (ui->active_modal == MZT_MODAL_NONE) && !ui->add_pl_sb.dragging;
                double sy_after_esc = ui->add_pl_scroll_y;
                send_mouse_move_ev(ui, m_ipc, hx, hy + 80.0f, SDL_BUTTON_LMASK);
                bool no_scroll_after_esc = (fabs(ui->add_pl_scroll_y - sy_after_esc) < 0.01);

                /* Even if a stale dragging bit is set while modal is closed, motion clears it without scrolling */
                ui->diff_modal_scroll_y = 0.0;
                ui->diff_modal_sb.last_max_scroll = 200.0;
                ui->diff_modal_sb.last_vp = ui->add_pl_sb.last_vp;
                ui->diff_modal_sb.last_page_h = 120.0;
                ui->diff_modal_sb.dragging = true;
                send_mouse_move_ev(ui, m_ipc, hx, hy + 90.0f, SDL_BUTTON_LMASK);
                bool stale_cleared = !ui->diff_modal_sb.dragging && (fabs(ui->diff_modal_scroll_y) < 0.01);

                /* Motion with LMB released cancels an active modal drag without scrolling */
                ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
                ui->add_pl_scroll_y = 0.0;
                (void)mzt_ui_build_frame(ui, width, height, ms, rnd, &uf);
                send_mouse_btn_ev(ui, m_ipc, true, SDL_BUTTON_LEFT, hx, hy, 1U);
                bool started2 = ui->add_pl_sb.dragging;
                send_mouse_move_ev(ui, m_ipc, hx, hy + 80.0f, 0U);
                bool lmb_gate_ok = started2 && !ui->add_pl_sb.dragging && (fabs(ui->add_pl_scroll_y) < 0.01);
                mzt_close_all_popups(ui);
                mzt_ipc_destroy(m_ipc);

                if (!started || !esc_cancelled || !no_scroll_after_esc || !stale_cleared || !lmb_gate_ok) {
                    fprintf(stderr,
                            "smoke-layout: modal sb drag cancel failed (st=%d esc=%d noscr=%d stale=%d lmb=%d)\n",
                            started, esc_cancelled, no_scroll_after_esc, stale_cleared, lmb_gate_ok);
                    r5_ok = false;
                }
            }
        }
        if (!r5_ok) return false;
    }

    if (!smoke_track_detail_owners(ui, rnd, width, height)) return false;
    if (!smoke_sidebar_queue(rnd, width, height)) return false;
    if (!smoke_track_source(false, true) || !smoke_track_source(false, false) ||
        !smoke_track_source(true, true) || !smoke_track_source(true, false)) return false;
    if (!smoke_track_entity_links(ui, rnd, width, height)) return false;
    if (!smoke_history_hydration(rnd, width, height)) return false;
    if (!smoke_scrobbler_removal(rnd, false) || !smoke_scrobbler_removal(rnd, true)) return false;
    if (!smoke_player_keyboard(rnd)) return false;
    if (!smoke_overlay_containment(rnd, width, height)) return false;
    if (!smoke_search_selection()) return false;
    if (!smoke_page_navigation(rnd)) return false;
    if (!smoke_command_dispatch(rnd, width, height)) return false;
    if (!smoke_file_commands(&ui->paths) || !smoke_files_pages()) return false;
    if (!smoke_menu_bindings_and_playlist_sort(rnd)) return false;
    if (!smoke_browse_history(rnd, width, height) || !smoke_live_browse_history(rnd)) return false;
    if (!smoke_drawer_track_identity(rnd, width, height)) return false;
    if (!smoke_playlist_edit(rnd)) return false;
    if (!smoke_s3b_fixes_dialogs_ipc(rnd, width, height)) return false;
    if (!smoke_s3d_indicators_pickers_tooltips(rnd)) return false;
    if (!smoke_ext_manager_preferences(rnd)) return false;
    if (!smoke_player_annotations(rnd)) return false;
    if (!smoke_s3e_secondary_workflows(rnd)) return false;
    if (!smoke_classic_rating_review_dialogs(rnd)) return false;
    if (!smoke_s3c_playlist_resolution_portable(rnd, width, height)) return false;
    if (!smoke_skeletons_inline_paging_radio_ui(rnd, width, height)) return false;

    if (!smoke_s3a_persistence(&ui->paths, ipc, rnd)) return false;

    printf("LAYOUT_SMOKE_JSON {\"ok\":true,\"s3a_persistence_ok\":true,\"presets_verified\":[\"classic\",\"queue-focus\",\"compact\"],"
           "\"themes_verified\":[\"system\",\"light\",\"dark\"],\"gishur_hit_test_ok\":true,"
           "\"pane_toggles_ok\":true,\"tab_reorder_ok\":true,\"column_toggles_ok\":true,"
           "\"json_roundtrip_ok\":true,\"dsl_roundtrip_ok\":true,\"dsl_invalid_refused_ok\":true,"
           "\"skin_parse_ok\":true,\"hash_state_ok\":true,\"column_trade_ok\":true,"
           "\"ctrl_scroll_ok\":true,\"calm_scroll_ok\":true,\"context_menu_ok\":true,\"zero_emdash_ok\":true,\"right_sidebar_queue_ok\":true,"
           "\"keyboard_dispatch_ok\":true,\"menu_actions_ok\":true,\"splitter_drag_ok\":true,\"col_resize_1to1_ok\":true,"
           "\"ghost_sb_cleared_ok\":true,\"tall_viewport_ok\":true,\"search_queue_isolated_ok\":true,"
           "\"unrated_stars_ok\":true,\"dynamic_catalog_ok\":true,\"dup_album_selection_key_ok\":true,"
           "\"art_damage_state_machine_ok\":true,\"queue_footer_bounds_ok\":true,"
           "\"two_tier_status_ok\":true,\"playlists_uncapped_drawer_ok\":true,"
           "\"overlay_hover_guard_ok\":true,\"multiselect_nav_seek_groupby_ok\":true,"
           "\"p6_text_input_ok\":true,\"search_fuzzy_spans_ok\":true,"
           "\"text_prompt_modals_ok\":true,\"multiscript_thai_ok\":true,"
           "\"ext_lazy_stopped_ok\":true,\"ext_uncapped_scroll_ok\":true,\"ext_manager_vault_signin_ok\":true,"
           "\"ext_manager_preferences_ok\":true,"
           "\"real_scrobblers_ok\":true,\"qt_dialogs_parity_ok\":true,"
           "\"subpixel_scroll_and_perf_ok\":true,"
           "\"text_sharpness_hidpi_ok\":true,\"error_toast_persist_ok\":true,"
           "\"host_resume_ok\":true,\"focus_cancel_ok\":true,\"typed_wake_ok\":true,"
           "\"image_retirement_ok\":true,\"ext_slice_b_pins_qt_head_ok\":true,"
           "\"slice_c_qt_head_parity_ok\":true,"
           "\"track_entity_links_ok\":true,\"track_detail_owners_ok\":true,\"live_sidebar_track_info_ok\":true,\"initial_library_tracks_ok\":true,"
           "\"history_hydration_and_vault_sync_ok\":true,"
           "\"overlay_containment_ok\":true,\"browse_history_ok\":true,\"drawer_track_identity_ok\":true,"
           "\"s3b_fixes_dialogs_ipc_ok\":true,\"s3c_playlist_resolution_portable_ok\":true,"
           "\"s3d_indicators_pickers_tooltips_ok\":true,\"s3e_secondary_workflows_ok\":true,"
           "\"r4_pins_5_to_9_ok\":true,"
           "\"r4_pins_1_to_4_10_ok\":true,"
           "\"bounds_and_overlap_ok\":true,\"saved_path\":\"%s\"}\n",
           save_path);
    fflush(stdout);
    return true;
}

#if MUZAITEN_UMBER_DEV_TOOLS
static bool smoke_pin_click(mzt_ui *ui, const mzt_ipc_state *st, mzt_renderer *rnd,
                            mzt_studio_bridge *studio, umber_frame *uf,
                            int width, int height, gishur_box target, const char *note) {
    SDL_Window *win = SDL_CreateWindow("Pin input smoke", 16, 16, SDL_WINDOW_HIDDEN);
    if (win == NULL) {
        fprintf(stderr, "smoke-pins: SDL input window failed: %s\n", SDL_GetError());
        return false;
    }

    umber_studio_pins *pins = mzt_studio_bridge_pins(studio);
    SDL_WindowID id = SDL_GetWindowID(win);
    const float x = target.x + target.width * 0.5f;
    const float y = target.y + target.height * 0.5f;
    SDL_Event f9 = {.key = {.type = SDL_EVENT_KEY_DOWN, .windowID = id, .key = SDLK_F9}};
    SDL_Event move = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .windowID = id, .x = x, .y = y}};
    SDL_Event click = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .windowID = id,
                                   .button = SDL_BUTTON_LEFT, .down = true, .x = x, .y = y}};
    SDL_Event text = {.text = {.type = SDL_EVENT_TEXT_INPUT, .windowID = id, .text = note}};
    SDL_Event enter = {.key = {.type = SDL_EVENT_KEY_DOWN, .windowID = id, .key = SDLK_RETURN}};
    bool consumed = false;
    bool ok = false;
    const char *step = "arm";
    if (!mzt_studio_bridge_handle_event(studio, ui, rnd, uf, &f9, width, height, win, &consumed) ||
        !consumed || !umber_studio_pins_armed(pins)) goto done;
    f9.key.repeat = true;
    if (mzt_studio_bridge_handle_event(studio, ui, rnd, uf, &f9, width, height, win, &consumed) ||
        !consumed || !umber_studio_pins_armed(pins)) goto done;

    step = "move and press";
    (void)mzt_studio_bridge_handle_event(studio, ui, rnd, uf, &move, width, height, win, &consumed);
    if (!consumed ||
        !mzt_studio_bridge_handle_event(studio, ui, rnd, uf, &click, width, height, win, &consumed) ||
        !consumed || umber_studio_pins_open_index(pins) != 0 ||
        umber_studio_pins_pending_shot(pins) != 0 || !SDL_TextInputActive(win)) goto done;

    step = "capture and draw";
    ush_geometry_snapshot geom;
    if (!mzt_renderer_begin_frame(rnd, &geom) ||
        !mzt_ui_build_frame(ui, width, height, st, rnd, uf)) goto done;
    mzt_studio_bridge_sync(studio, ui, rnd, width, height);
    if (!mzt_studio_bridge_process_pending_shot(studio, ui, rnd, uf) ||
        umber_studio_pins_pending_shot(pins) >= 0) goto done;

    ush_host *host = mzt_renderer_host(rnd);
    ush_host_stats before = {0};
    if (host != NULL) {
        step = "transient skip";
        if (ush_host_wait_idle(host) != USH_OK) goto done;
        (void)ush_host_take_redraw_needed(host);
        ush_host_stats_get(host, &before);
        ush_host_test_skip_next_frame(host);
        if (!mzt_renderer_draw_for_geometry(rnd, uf, &geom, false, true) ||
            ush_host_wait_idle(host) != USH_OK || !ush_host_take_redraw_needed(host)) goto done;
        ush_host_stats skipped = {0};
        ush_host_stats_get(host, &skipped);
        if (skipped.presented_frames != before.presented_frames ||
            skipped.transient_skips <= before.transient_skips ||
            umber_studio_pins_open_index(pins) != 0 || !SDL_TextInputActive(win)) goto done;

        step = "retry draw";
        if (!mzt_renderer_begin_frame(rnd, &geom) ||
            !mzt_ui_build_frame(ui, width, height, st, rnd, uf)) goto done;
        mzt_studio_bridge_sync(studio, ui, rnd, width, height);
    }
    if (!mzt_renderer_draw_for_geometry(rnd, uf, &geom, false, true)) goto done;
    if (host != NULL) {
        if (ush_host_wait_idle(host) != USH_OK) goto done;
        ush_host_stats stats = {0};
        ush_host_stats_get(host, &stats);
        if (stats.presented_frames <= before.presented_frames || ush_host_take_redraw_needed(host)) goto done;
    }
    umber_studio_pin_card_view card = {0};
    if (!umber_studio_pins_card_view(pins, &card) || !card.caret_visible) goto done;

    step = "release";
    click.type = SDL_EVENT_MOUSE_BUTTON_UP;
    click.button.down = false;
    (void)mzt_studio_bridge_handle_event(studio, ui, rnd, uf, &click, width, height, win, &consumed);
    if (!consumed || !mzt_studio_bridge_pins_visible(studio) ||
        umber_studio_pins_open_index(pins) != 0 ||
        !umber_studio_pins_card_view(pins, &card) || !card.caret_visible || !SDL_TextInputActive(win)) goto done;

    step = "type and save";
    if (!mzt_studio_bridge_handle_event(studio, ui, rnd, uf, &text, width, height, win, &consumed) ||
        !consumed || strcmp(umber_studio_pins_get(pins, 0)->text, note) != 0 ||
        !mzt_studio_bridge_handle_event(studio, ui, rnd, uf, &enter, width, height, win, &consumed) ||
        !consumed || umber_studio_pins_open_index(pins) >= 0 ||
        !mzt_studio_bridge_pins_visible(studio) || SDL_TextInputActive(win)) goto done;
    ok = true;

done:
    if (!ok) fprintf(stderr, "smoke-pins: F9 click failed at %s\n", step);
    SDL_DestroyWindow(win);
    return ok;
}
static bool smoke_file_nonempty(const char *path) {
    struct stat st;
    return path != NULL && path[0] != '\0' && lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static bool smoke_find_recovery_file(const char *dir_path, char out[PATH_MAX]) {
    out[0] = '\0';
    DIR *dir = opendir(dir_path);
    if (dir == NULL) return false;
    struct dirent *entry;
    bool found = false;
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "pins-unsaved-", 13U) == 0) {
            int n = snprintf(out, PATH_MAX, "%s/%s", dir_path, entry->d_name);
            found = (n > 0 && (size_t)n < PATH_MAX);
            break;
        }
    }
    (void)closedir(dir);
    return found;
}

static void smoke_remove_dir_contents(const char *dir_path) {
    if (dir_path == NULL || dir_path[0] == '\0') return;
    DIR *dir = opendir(dir_path);
    if (dir != NULL) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
                (void)unlinkat(dirfd(dir), entry->d_name, 0);
            }
        }
        (void)closedir(dir);
    }
    (void)rmdir(dir_path);
}

static bool smoke_pin_persistence(mzt_ui *ui, const mzt_ipc_state *st, mzt_renderer *rnd,
                                  int width, int height, gishur_box play_box, gishur_box tile_box) {
    bool ok = false;
    const char *step = "setup";
    char persist_root[PATH_MAX] = "";
    char state_dir[PATH_MAX] = "";
    char umber_dir[PATH_MAX] = "";
    char pins_path[PATH_MAX] = "";
    mzt_studio_bridge *s1 = NULL;
    mzt_studio_bridge *s2 = NULL;
    mzt_studio_bridge *s3 = NULL;
    umber_studio_pins *re = NULL;

    int rn = snprintf(persist_root, sizeof(persist_root), "%s/smoke-pins-persist-XXXXXX", ui->paths.cache_dir);
    if (ui->paths.cache_dir[0] == '\0' || rn <= 0 || (size_t)rn >= sizeof(persist_root) ||
        !mzt_paths_mkdir_p(ui->paths.cache_dir, 0700) || mkdtemp(persist_root) == NULL) {
        goto done;
    }

    mzt_paths ppaths = ui->paths;
    int sn = snprintf(state_dir, sizeof(state_dir), "%s/state", persist_root);
    if (sn <= 0 || (size_t)sn >= sizeof(state_dir)) goto done;
    snprintf(ppaths.state_dir, sizeof(ppaths.state_dir), "%s", state_dir);
    mzt_paths_state_dir_umber(&ppaths, umber_dir, sizeof(umber_dir));
    mzt_paths_pins_file(&ppaths, pins_path, sizeof(pins_path));

    umber_frame uf = {0};
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf)) goto done;

    static const char note1[] = "Session 1 pin one";
    static const char note2[] = "Session 1 pin two";
    static const char note3[] = "Session 2 pin three";
    char shot1_jxl[UMBER_STUDIO_PIN_PATH_MAX] = "";
    char shot1_umbf[UMBER_STUDIO_PIN_PATH_MAX] = "";
    char shot2_jxl[UMBER_STUDIO_PIN_PATH_MAX] = "";
    char shot2_umbf[UMBER_STUDIO_PIN_PATH_MAX] = "";
    char shot3_jxl[UMBER_STUDIO_PIN_PATH_MAX] = "";
    char shot3_umbf[UMBER_STUDIO_PIN_PATH_MAX] = "";
    char why[256] = "";

    /* Session 1: normal default state dir (no --pins), drop 2 pins and capture/save both. */
    step = "session1 create";
    s1 = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &ppaths, NULL, false);
    if (s1 == NULL || mzt_studio_bridge_pins_visible(s1) ||
        umber_studio_pins_count(mzt_studio_bridge_pins(s1)) != 0) {
        goto done;
    }

    step = "session1 drop 2 pins";
    SDL_Event f9 = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_F9, .down = true}};
    bool consumed = false;
    if (!mzt_studio_bridge_handle_event(s1, ui, rnd, &uf, &f9, width, height, NULL, &consumed) ||
        !consumed || !mzt_studio_bridge_pins_visible(s1)) {
        goto done;
    }
    int idx0 = mzt_studio_bridge_drop_pin_at(s1, ui,
                                             play_box.x + play_box.width * 0.5f,
                                             play_box.y + play_box.height * 0.5f,
                                             width, height);
    if (idx0 != 0 || !mzt_studio_bridge_process_pending_shot(s1, ui, rnd, &uf) ||
        !umber_studio_pins_set_text(mzt_studio_bridge_pins(s1), idx0, note1) ||
        !mzt_studio_bridge_save_pins(s1, NULL, why, sizeof(why))) {
        goto done;
    }
    int idx1 = mzt_studio_bridge_drop_pin_at(s1, ui,
                                             tile_box.x + tile_box.width * 0.5f,
                                             tile_box.y + tile_box.height * 0.45f,
                                             width, height);
    if (idx1 != 1 || !mzt_studio_bridge_process_pending_shot(s1, ui, rnd, &uf) ||
        !umber_studio_pins_set_text(mzt_studio_bridge_pins(s1), idx1, note2) ||
        !mzt_studio_bridge_save_pins(s1, NULL, why, sizeof(why))) {
        goto done;
    }
    const umber_studio_pin *s1p0 = umber_studio_pins_get(mzt_studio_bridge_pins(s1), 0);
    const umber_studio_pin *s1p1 = umber_studio_pins_get(mzt_studio_bridge_pins(s1), 1);
    if (s1p0 == NULL || s1p1 == NULL) goto done;
    snprintf(shot1_jxl, sizeof(shot1_jxl), "%s", s1p0->shot_png);
    snprintf(shot1_umbf, sizeof(shot1_umbf), "%s", s1p0->shot_umbf);
    snprintf(shot2_jxl, sizeof(shot2_jxl), "%s", s1p1->shot_png);
    snprintf(shot2_umbf, sizeof(shot2_umbf), "%s", s1p1->shot_umbf);
    if (!smoke_file_nonempty(shot1_jxl) || !smoke_file_nonempty(shot1_umbf) ||
        !smoke_file_nonempty(shot2_jxl) || !smoke_file_nonempty(shot2_umbf) ||
        strcmp(shot1_jxl, shot2_jxl) == 0 || strcmp(shot1_umbf, shot2_umbf) == 0) {
        goto done;
    }
    mzt_studio_bridge_destroy(s1);
    s1 = NULL;

    /* Session 2: fresh bridge on same default state dir (no --pins), F9, drop 3rd pin, save. */
    step = "session2 create";
    s2 = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &ppaths, NULL, false);
    if (s2 == NULL || mzt_studio_bridge_pins_visible(s2) ||
        umber_studio_pins_count(mzt_studio_bridge_pins(s2)) != 2) {
        goto done;
    }

    step = "session2 F9 and 3rd pin";
    consumed = false;
    if (!mzt_studio_bridge_handle_event(s2, ui, rnd, &uf, &f9, width, height, NULL, &consumed) ||
        !consumed || !mzt_studio_bridge_pins_visible(s2) ||
        umber_studio_pins_armed(mzt_studio_bridge_pins(s2)) == 0 ||
        umber_studio_pins_count(mzt_studio_bridge_pins(s2)) != 2) {
        goto done;
    }
    int idx2 = mzt_studio_bridge_drop_pin_at(s2, ui,
                                             play_box.x + play_box.width * 0.25f,
                                             play_box.y + play_box.height * 0.5f,
                                             width, height);
    if (idx2 != 2 || !mzt_studio_bridge_process_pending_shot(s2, ui, rnd, &uf) ||
        !umber_studio_pins_set_text(mzt_studio_bridge_pins(s2), idx2, note3) ||
        !mzt_studio_bridge_save_pins(s2, NULL, why, sizeof(why))) {
        goto done;
    }
    const umber_studio_pin *s2p2 = umber_studio_pins_get(mzt_studio_bridge_pins(s2), 2);
    if (s2p2 == NULL || s2p2->number != 3) goto done;
    snprintf(shot3_jxl, sizeof(shot3_jxl), "%s", s2p2->shot_png);
    snprintf(shot3_umbf, sizeof(shot3_umbf), "%s", s2p2->shot_umbf);
    mzt_studio_bridge_destroy(s2);
    s2 = NULL;

    /* Reload and verify all 3 pins and all 6 distinct non-clobbered capture files. */
    step = "reload 3 pins";
    re = umber_studio_pins_open();
    if (re == NULL || !umber_studio_pins_load_json(re, pins_path, why, sizeof(why)) ||
        umber_studio_pins_count(re) != 3) {
        goto done;
    }
    const umber_studio_pin *r0 = umber_studio_pins_get(re, 0);
    const umber_studio_pin *r1 = umber_studio_pins_get(re, 1);
    const umber_studio_pin *r2 = umber_studio_pins_get(re, 2);
    if (r0 == NULL || r1 == NULL || r2 == NULL ||
        strcmp(r0->text, note1) != 0 || strcmp(r1->text, note2) != 0 || strcmp(r2->text, note3) != 0 ||
        strcmp(r0->shot_png, shot1_jxl) != 0 || strcmp(r0->shot_umbf, shot1_umbf) != 0 ||
        strcmp(r1->shot_png, shot2_jxl) != 0 || strcmp(r1->shot_umbf, shot2_umbf) != 0 ||
        strcmp(r2->shot_png, shot3_jxl) != 0 || strcmp(r2->shot_umbf, shot3_umbf) != 0 ||
        strcmp(shot1_jxl, shot3_jxl) == 0 || strcmp(shot2_jxl, shot3_jxl) == 0 ||
        strcmp(shot1_umbf, shot3_umbf) == 0 || strcmp(shot2_umbf, shot3_umbf) == 0 ||
        !smoke_file_nonempty(shot1_jxl) || !smoke_file_nonempty(shot1_umbf) ||
        !smoke_file_nonempty(shot2_jxl) || !smoke_file_nonempty(shot2_umbf) ||
        !smoke_file_nonempty(shot3_jxl) || !smoke_file_nonempty(shot3_umbf)) {
        goto done;
    }
    umber_studio_pins_close(re);
    re = NULL;

    /* Retake and delete+re-drop must never clobber prior captures on disk. */
    step = "retake and delete non-clobber";
    s2 = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &ppaths, NULL, false);
    if (s2 == NULL || umber_studio_pins_count(mzt_studio_bridge_pins(s2)) != 3 ||
        !umber_studio_pins_request_retake(mzt_studio_bridge_pins(s2), 0) ||
        !mzt_studio_bridge_process_pending_shot(s2, ui, rnd, &uf)) {
        goto done;
    }
    const umber_studio_pin *retaken = umber_studio_pins_get(mzt_studio_bridge_pins(s2), 0);
    if (retaken == NULL ||
        strcmp(retaken->shot_png, shot1_jxl) == 0 || strcmp(retaken->shot_umbf, shot1_umbf) == 0 ||
        !smoke_file_nonempty(shot1_jxl) || !smoke_file_nonempty(shot1_umbf) ||
        !smoke_file_nonempty(retaken->shot_png) || !smoke_file_nonempty(retaken->shot_umbf)) {
        goto done;
    }
    if (!umber_studio_pins_remove(mzt_studio_bridge_pins(s2), 2) ||
        !mzt_studio_bridge_save_pins(s2, NULL, why, sizeof(why))) {
        goto done;
    }
    mzt_studio_bridge_destroy(s2);
    s2 = NULL;

    s2 = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &ppaths, NULL, false);
    if (s2 == NULL || umber_studio_pins_count(mzt_studio_bridge_pins(s2)) != 2) goto done;
    int idx_re = mzt_studio_bridge_drop_pin_at(s2, ui,
                                               tile_box.x + tile_box.width * 0.25f,
                                               tile_box.y + tile_box.height * 0.25f,
                                               width, height);
    if (idx_re != 2 || !mzt_studio_bridge_process_pending_shot(s2, ui, rnd, &uf)) goto done;
    const umber_studio_pin *reused = umber_studio_pins_get(mzt_studio_bridge_pins(s2), 2);
    if (reused == NULL || reused->number != 3 ||
        strcmp(reused->shot_png, shot3_jxl) == 0 || strcmp(reused->shot_umbf, shot3_umbf) == 0 ||
        !smoke_file_nonempty(shot3_jxl) || !smoke_file_nonempty(shot3_umbf) ||
        !smoke_file_nonempty(reused->shot_png) || !smoke_file_nonempty(reused->shot_umbf)) {
        goto done;
    }
    mzt_studio_bridge_destroy(s2);
    s2 = NULL;

    /* 1) External modification while a note is unsaved: preserve external pins.json,
     * write unsaved notes to a sibling recovery file, and keep subsequent F9 working. */
    step = "external conflict recovery";
    s2 = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &ppaths, NULL, false);
    if (s2 == NULL || umber_studio_pins_count(mzt_studio_bridge_pins(s2)) != 3) goto done;
    if (!mzt_studio_bridge_open_pin(s2, 0)) goto done;
    SDL_Event unsaved_txt = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = " [unsaved conflict note]"}};
    consumed = false;
    if (!mzt_studio_bridge_handle_event(s2, ui, rnd, &uf, &unsaved_txt, width, height, NULL, &consumed) ||
        !consumed) {
        goto done;
    }
    static const char external_json[] =
        "{\n  \"format\": \"umber-pins/1\",\n  \"pins\": [\n"
        "    {\n      \"number\": 1,\n      \"view\": \"library\",\n      \"theme\": \"light\",\n"
        "      \"node_id\": 1,\n      \"node_label\": \"root\",\n"
        "      \"u\": 0.2500,\n      \"v\": 0.2500,\n      \"shot_w\": 1280,\n      \"shot_h\": 800,\n"
        "      \"text\": \"External editor pin\",\n      \"shot_png\": \"\",\n      \"shot_umbf\": \"\"\n"
        "    }\n  ]\n}\n";
    FILE *ef = fopen(pins_path, "wb");
    if (ef == NULL) goto done;
    size_t ew = fwrite(external_json, 1U, sizeof(external_json) - 1U, ef);
    if (fclose(ef) != 0 || ew != sizeof(external_json) - 1U) goto done;

    if (mzt_studio_bridge_save_pins(s2, NULL, why, sizeof(why)) ||
        !mzt_studio_bridge_pin_refusal_active(s2, (uint64_t)mzt_now_ms())) {
        goto done;
    }
    char recovery_path[PATH_MAX] = "";
    if (!smoke_find_recovery_file(umber_dir, recovery_path) || !smoke_file_nonempty(recovery_path)) {
        goto done;
    }
    re = umber_studio_pins_open();
    if (re == NULL || !umber_studio_pins_load_json(re, recovery_path, why, sizeof(why)) ||
        umber_studio_pins_count(re) != 3 ||
        strstr(umber_studio_pins_get(re, 0)->text, "[unsaved conflict note]") == NULL) {
        goto done;
    }
    if (!umber_studio_pins_load_json(re, pins_path, why, sizeof(why)) ||
        umber_studio_pins_count(re) != 1 ||
        strcmp(umber_studio_pins_get(re, 0)->text, "External editor pin") != 0) {
        goto done;
    }
    umber_studio_pins_close(re);
    re = NULL;

    /* Subsequent F9 + drop + save on s2 must recover cleanly against external pins.json. */
    consumed = false;
    if (!mzt_studio_bridge_handle_event(s2, ui, rnd, &uf, &f9, width, height, NULL, &consumed) ||
        !consumed || !mzt_studio_bridge_pins_visible(s2) ||
        umber_studio_pins_count(mzt_studio_bridge_pins(s2)) != 1) {
        goto done;
    }
    int idx_after = mzt_studio_bridge_drop_pin_at(s2, ui,
                                                  play_box.x + play_box.width * 0.5f,
                                                  play_box.y + play_box.height * 0.5f,
                                                  width, height);
    if (idx_after != 1 || !mzt_studio_bridge_process_pending_shot(s2, ui, rnd, &uf) ||
        !umber_studio_pins_set_text(mzt_studio_bridge_pins(s2), idx_after, "Post-conflict pin") ||
        !mzt_studio_bridge_save_pins(s2, NULL, why, sizeof(why))) {
        goto done;
    }
    mzt_studio_bridge_destroy(s2);
    s2 = NULL;

    /* 2) chmod 000 -> fresh bridge refuses F9 -> chmod 600 -> next F9 loads without restart. */
    if (geteuid() != 0) {
        step = "chmod 000 to 600 recovery";
        if (chmod(pins_path, 0000) != 0) goto done;
        s3 = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &ppaths, NULL, false);
        if (s3 == NULL) goto done;
        consumed = false;
        (void)mzt_studio_bridge_handle_event(s3, ui, rnd, &uf, &f9, width, height, NULL, &consumed);
        if (!consumed || mzt_studio_bridge_pins_visible(s3) ||
            umber_studio_pins_armed(mzt_studio_bridge_pins(s3)) != 0 ||
            !mzt_studio_bridge_pin_refusal_active(s3, (uint64_t)mzt_now_ms())) {
            goto done;
        }
        if (chmod(pins_path, 0600) != 0) goto done;
        consumed = false;
        if (!mzt_studio_bridge_handle_event(s3, ui, rnd, &uf, &f9, width, height, NULL, &consumed) ||
            !consumed || !mzt_studio_bridge_pins_visible(s3) ||
            umber_studio_pins_armed(mzt_studio_bridge_pins(s3)) == 0 ||
            umber_studio_pins_count(mzt_studio_bridge_pins(s3)) != 2) {
            goto done;
        }
        mzt_studio_bridge_destroy(s3);
        s3 = NULL;
    }

    /* 3) Quit during active badge drag must persist typed note instead of dropping it. */
    step = "destroy during active drag";
    s2 = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &ppaths, NULL, false);
    if (s2 == NULL || umber_studio_pins_count(mzt_studio_bridge_pins(s2)) != 2) goto done;
    mzt_studio_bridge_resolve_pins(s2, ui, width, height);
    if (!mzt_studio_bridge_open_pin(s2, 1)) goto done;
    SDL_Event drag_txt = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = " [typed before drag]"}};
    consumed = false;
    if (!mzt_studio_bridge_handle_event(s2, ui, rnd, &uf, &drag_txt, width, height, NULL, &consumed) ||
        !consumed) {
        goto done;
    }
    umber_studio_pins *s2_pins = mzt_studio_bridge_pins(s2);
    umber_rect canvas = {0.0f, 0.0f, (float)width, (float)height};
    umber_studio_pins_layout(s2_pins, mzt_studio_bridge_ctx(s2), canvas, width, height, 1.0f);
    umber_rect brect = {0};
    if (!umber_studio_pins_badge_rect(s2_pins, 1, &brect, NULL)) goto done;
    float bx = brect.x + brect.w * 0.5f;
    float by = brect.y + brect.h * 0.5f;
    (void)umber_studio_pins_pointer(s2_pins, mzt_studio_bridge_ctx(s2), UMBER_STUDIO_PTR_DOWN, bx, by, NULL);
    (void)umber_studio_pins_pointer(s2_pins, mzt_studio_bridge_ctx(s2), UMBER_STUDIO_PTR_MOVE, bx + 20.0f, by, NULL);
    if (umber_studio_pins_dragging(s2_pins) == 0) goto done;
    mzt_studio_bridge_destroy(s2);
    s2 = NULL;

    re = umber_studio_pins_open();
    if (re == NULL || !umber_studio_pins_load_json(re, pins_path, why, sizeof(why)) ||
        umber_studio_pins_count(re) != 2 ||
        strstr(umber_studio_pins_get(re, 1)->text, "[typed before drag]") == NULL) {
        goto done;
    }
    umber_studio_pins_close(re);
    re = NULL;

    /* Corrupt pins.json on disk: opening pin mode and saving must refuse to overwrite it. */
    step = "corrupt pins refusal";
    static const char corrupt_payload[] = "{malformed pins json";
    FILE *cf = fopen(pins_path, "wb");
    if (cf == NULL) goto done;
    size_t cw_n = fwrite(corrupt_payload, 1U, sizeof(corrupt_payload) - 1U, cf);
    if (fclose(cf) != 0 || cw_n != sizeof(corrupt_payload) - 1U) goto done;

    s3 = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &ppaths, NULL, false);
    if (s3 == NULL) goto done;
    consumed = false;
    (void)mzt_studio_bridge_handle_event(s3, ui, rnd, &uf, &f9, width, height, NULL, &consumed);
    if (!consumed || mzt_studio_bridge_pins_visible(s3) ||
        umber_studio_pins_armed(mzt_studio_bridge_pins(s3)) != 0 ||
        !mzt_studio_bridge_pin_refusal_active(s3, (uint64_t)mzt_now_ms()) ||
        mzt_studio_bridge_drop_pin_at(s3, ui, play_box.x + 2.0f, play_box.y + 2.0f, width, height) != -1 ||
        mzt_studio_bridge_save_pins(s3, NULL, why, sizeof(why))) {
        goto done;
    }
    mzt_studio_bridge_destroy(s3);
    s3 = NULL;

    char readback[64] = "";
    FILE *rf = fopen(pins_path, "rb");
    if (rf == NULL) goto done;
    size_t rr = fread(readback, 1U, sizeof(readback) - 1U, rf);
    (void)fclose(rf);
    readback[rr] = '\0';
    if (rr != sizeof(corrupt_payload) - 1U || strcmp(readback, corrupt_payload) != 0) {
        goto done;
    }

    ok = true;

done:
    mzt_ui_post_draw_scrub(ui);
    if (!ok) fprintf(stderr, "smoke-pins: persistence check failed at %s (%s)\n", step, why);
    if (re != NULL) umber_studio_pins_close(re);
    if (s1 != NULL) mzt_studio_bridge_destroy(s1);
    if (s2 != NULL) mzt_studio_bridge_destroy(s2);
    if (s3 != NULL) mzt_studio_bridge_destroy(s3);
    if (pins_path[0] != '\0') (void)chmod(pins_path, 0600);
    if (umber_dir[0] != '\0') smoke_remove_dir_contents(umber_dir);
    if (state_dir[0] != '\0') (void)rmdir(state_dir);
    if (persist_root[0] != '\0') (void)rmdir(persist_root);
    return ok;
}
#endif

bool mzt_ui_run_smoke_pins(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                           mzt_studio_bridge *studio, int width, int height,
                           const char *offscreen_shot, const char *dump_umbf) {
#if !MUZAITEN_UMBER_DEV_TOOLS
    (void)ui; (void)ipc; (void)rnd; (void)studio;
    (void)width; (void)height; (void)offscreen_shot; (void)dump_umbf;
    fprintf(stderr, "smoke-pins: dev tools disabled at build time\n");
    return false;
#else
    if (ui == NULL || ipc == NULL || rnd == NULL || studio == NULL) return false;
    umber_studio_pins *pins = mzt_studio_bridge_pins(studio);
    if (pins == NULL) return false;

    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_theme(ui, MZT_THEME_DARK);
    if (!smoke_text_optics(rnd, true)) return false;
    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    if (!smoke_text_optics(rnd, false)) return false;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->selected_facet[0] = '\0';
    ui->selected_album[0] = '\0';
    ui->selected_album_key[0] = '\0';
    ui->explorer_expanded_album[0] = '\0';
    ui->explorer_expanded_album_key[0] = '\0';
    ui->cat_cache_valid = false;
    mzt_studio_bridge_set_active(studio, false);
    mzt_studio_bridge_set_pins_visible(studio, false);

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
    static const char first_note[] = "Verify Play/Pause contrast on Adwaita Light";
    if (!smoke_pin_click(ui, st, rnd, studio, &uf, width, height, play_box, first_note)) return false;
    const int i0 = 0;
    int i1 = mzt_studio_bridge_drop_pin_at(studio, ui,
                                           tile_box.x + tile_box.width * 0.5f,
                                           tile_box.y + tile_box.height * 0.45f,
                                           width, height);
    if (i1 < 0) {
        fprintf(stderr, "smoke-pins: album pin drop failed\n");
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

    /* Exercise wrapping and grapheme editing in the second note. */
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

    /* Open pin card must swallow printable keydowns (Space, 1, R) so player shortcuts never fire. */
    {
        static const SDL_Keycode swallow_keys[3] = {SDLK_SPACE, SDLK_1, SDLK_R};
        for (int ki = 0; ki < 3; ++ki) {
            SDL_Event kev;
            memset(&kev, 0, sizeof(kev));
            kev.type = SDL_EVENT_KEY_DOWN;
            kev.key.key = swallow_keys[ki];
            kev.key.mod = SDL_KMOD_NONE;
            bool consumed = false;
            (void)mzt_studio_bridge_handle_event(studio, ui, rnd, &uf, &kev, width, height, NULL, &consumed);
            if (!consumed || umber_studio_pins_open_index(pins) != i1) {
                fprintf(stderr, "smoke-pins: open pin card did not swallow key index %d (consumed=%d open=%d)\n",
                        ki, consumed ? 1 : 0, umber_studio_pins_open_index(pins));
                return false;
            }
        }
    }

    /* Read back the clean UMBF from the placement click. */
    char why[256] = "";
    const char *umbf_path = p0->shot_umbf;
    if (dump_umbf != NULL && dump_umbf[0] != '\0') {
        if (!mzt_renderer_save_umbf(rnd, &uf, ui, dump_umbf, why, sizeof(why))) {
            fprintf(stderr, "smoke-pins: UMBF export failed: %s\n", why);
            return false;
        }
        umbf_path = dump_umbf;
    }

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
        strcmp(r0->text, first_note) != 0 ||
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

    /* Toggling F9 off must hide pin overlays cleanly. */
    {
        SDL_Event f9;
        memset(&f9, 0, sizeof(f9));
        f9.type = SDL_EVENT_KEY_DOWN;
        f9.key.key = SDLK_F9;
        f9.key.mod = SDL_KMOD_NONE;
        bool consumed = false;
        (void)mzt_studio_bridge_handle_event(studio, ui, rnd, &uf, &f9, 1440, 900, NULL, &consumed);
        if (!consumed || mzt_studio_bridge_pins_visible(studio) || mzt_studio_bridge_has_overlay(studio)) {
            fprintf(stderr, "smoke-pins: F9 toggle off did not hide pin overlays (consumed=%d vis=%d overlay=%d)\n",
                    consumed ? 1 : 0, mzt_studio_bridge_pins_visible(studio) ? 1 : 0,
                    mzt_studio_bridge_has_overlay(studio) ? 1 : 0);
            return false;
        }
    }

    if (!smoke_pin_persistence(ui, st, rnd, width, height, play_box, tile_box)) {
        return false;
    }

    printf("PINS_SMOKE_JSON {\"ok\":true,\"pin_count\":2,\"pin1_node\":\"%s\",\"pin2_node\":\"%s\","
           "\"wrapped_lines\":%d,\"card_wrapped\":%d,\"grapheme_backspace_ok\":true,"
           "\"card_key_swallow_ok\":true,\"f9_click_capture_release_text_ok\":true,\"f9_toggle_hide_ok\":true,"
           "\"persistence_across_restart_ok\":true,\"corrupt_pins_refusal_ok\":true,"
           "\"compat_json_ok\":true,\"umbf_frames\":1,\"umbf_cmds\":%u,\"umbf_names\":%u,"
           "\"pin2_before\":[%.1f,%.1f],\"pin2_after\":[%.1f,%.1f],\"tracked_after_resize\":true}\n",
           n0_lbl, n1_lbl, wrapped_lines, cv.wrapped_count, umbf_cmds, umbf_names,
           (double)p1_x1, (double)p1_y1, (double)p1_x2, (double)p1_y2);
    fflush(stdout);
    return true;
#endif
}

bool mzt_ui_run_smoke_studio(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                             mzt_studio_bridge *studio, int width, int height,
                             const char *offscreen_shot) {
#if !MUZAITEN_UMBER_DEV_TOOLS
    (void)ui; (void)ipc; (void)rnd; (void)studio;
    (void)width; (void)height; (void)offscreen_shot;
    fprintf(stderr, "smoke-studio: dev tools disabled at build time\n");
    return false;
#else
    if (ui == NULL || ipc == NULL || rnd == NULL || studio == NULL) return false;
    umber_studio_ctx *ctx = mzt_studio_bridge_ctx(studio);
    if (ctx == NULL) return false;

    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->selected_facet[0] = '\0';
    ui->selected_album[0] = '\0';
    ui->selected_album_key[0] = '\0';
    ui->explorer_expanded_album[0] = '\0';
    ui->explorer_expanded_album_key[0] = '\0';
    ui->cat_cache_valid = false;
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

    /* 5. Dual light/dark resolved swatches & "system" (Follow OS) theme mode. */
    mzt_studio_theme_audit taudit;
    memset(&taudit, 0, sizeof(taudit));
    if (!mzt_studio_bridge_audit_theme(studio, ui, &taudit) ||
        taudit.dual_swatch_count < 5 ||
        !taudit.has_system_mode ||
        !taudit.system_has_follow_os_label ||
        taudit.skin_token_count < 7) {
        fprintf(stderr, "smoke-studio: theme audit failed (dual=%d sys=%d follow_os=%d skin_tokens=%d)\n",
                taudit.dual_swatch_count, taudit.has_system_mode ? 1 : 0,
                taudit.system_has_follow_os_label ? 1 : 0, taudit.skin_token_count);
        return false;
    }
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_SET_VALUE, 201ULL, "", "", "", "system", 0);
    if (!mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height) ||
        mzt_ui_get_theme(ui) != MZT_THEME_SYSTEM) {
        fprintf(stderr, "smoke-studio: setting theme mode to 'system' failed (theme=%d)\n",
                (int)mzt_ui_get_theme(ui));
        return false;
    }

    /* 6. Skin token edit -> undo -> reset round-trip (H_SKIN_CONTROL_R=210, H_SKIN_MENU_H=214). */
    float orig_ctrl_r = mzt_ui_get_skin(ui)->radius.control_r;
    float orig_menu_h = mzt_ui_get_skin(ui)->geometry.menu_height;
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_SET_VALUE, 210ULL, "", "", "", "9.5", 0);
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_SET_VALUE, 214ULL, "", "", "", "28", 0);
    if (!mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height)) {
        fprintf(stderr, "smoke-studio: skin token edits did not apply\n");
        return false;
    }
    float edit_ctrl_r = mzt_ui_get_skin(ui)->radius.control_r;
    float edit_menu_h = mzt_ui_get_skin(ui)->geometry.menu_height;
    if (fabsf(edit_ctrl_r - 9.5f) > 0.05f || fabsf(edit_menu_h - 28.0f) > 0.05f) {
        fprintf(stderr, "smoke-studio: skin token mismatch (ctrl_r=%.2f menu_h=%.2f)\n",
                (double)edit_ctrl_r, (double)edit_menu_h);
        return false;
    }
    if (!mzt_ui_build_frame(ui, width, height, st, rnd, &uf) ||
        !mzt_renderer_draw(rnd, &uf, false, true)) {
        fprintf(stderr, "smoke-studio: draw after skin token edit failed\n");
        return false;
    }
    /* Undo reverses menu_height back to orig_menu_h while keeping control_r at 9.5. */
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_UNDO, 0ULL, "", "", "", "", 0);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    if (fabsf(mzt_ui_get_skin(ui)->geometry.menu_height - orig_menu_h) > 0.05f ||
        fabsf(mzt_ui_get_skin(ui)->radius.control_r - 9.5f) > 0.05f) {
        fprintf(stderr, "smoke-studio: skin token undo failed (ctrl_r=%.2f menu_h=%.2f)\n",
                (double)mzt_ui_get_skin(ui)->radius.control_r,
                (double)mzt_ui_get_skin(ui)->geometry.menu_height);
        return false;
    }
    /* Reset item on H_SKIN_CONTROL_R restores default control_r. */
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_RESET_ITEM, 210ULL, "", "", "", "", 0);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    if (fabsf(mzt_ui_get_skin(ui)->radius.control_r - orig_ctrl_r) > 0.05f) {
        fprintf(stderr, "smoke-studio: skin token reset failed (ctrl_r=%.2f expected=%.2f)\n",
                (double)mzt_ui_get_skin(ui)->radius.control_r, (double)orig_ctrl_r);
        return false;
    }

    /* 7. Live 72x48 cropped thumbnail upload to slot 511. */
    mzt_studio_bridge_select_node(studio, ui, ID_BTN_PLAY, false);
    mzt_studio_bridge_sync(studio, ui, rnd, width, height);
    if (!mzt_studio_bridge_update_thumb(studio, ui, rnd, &uf, width, height)) {
        fprintf(stderr, "smoke-studio: live 72x48 thumbnail update failed\n");
        return false;
    }
    int thumb_w = 0, thumb_h = 0;
    const uint8_t *thumb_rgba = NULL;
    if (!mzt_renderer_get_image(rnd, MZT_STUDIO_THUMB_IMAGE_REF, &thumb_w, &thumb_h, &thumb_rgba) ||
        thumb_w != 72 || thumb_h != 48 || thumb_rgba == NULL) {
        fprintf(stderr, "smoke-studio: thumbnail slot 511 invalid (%dx%d ptr=%d)\n",
                thumb_w, thumb_h, thumb_rgba != NULL ? 1 : 0);
        return false;
    }

    /* 8. Isolate workbench: open -> backdrop cycle -> zoom -> pan -> kind -> draw -> close. */
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_ISOLATE_TOGGLE, 0ULL, "", "", "", "", 1);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    if (!mzt_studio_bridge_isolate_active(studio)) {
        fprintf(stderr, "smoke-studio: isolate workbench failed to open\n");
        return false;
    }
    umber_studio_isolate *iso = mzt_studio_bridge_isolate(studio);
    int iso_bd_before = umber_studio_isolate_backdrop(iso);
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_ISOLATE_BACKDROP, 0ULL, "", "", "", "", 1);
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_ISOLATE_ZOOM, 0ULL, "", "", "", "", 2);
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_ISOLATE_PAN, 0ULL, "", "", "", "18,-12", 0);
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_ISOLATE_KIND, 0ULL, "", "", "", "player-bar", 0);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    int iso_bd_after = umber_studio_isolate_backdrop(iso);
    int iso_zoom_after = umber_studio_isolate_zoom(iso);
    if (iso_bd_after == iso_bd_before || iso_zoom_after != 2 ||
        strcmp(mzt_studio_bridge_isolate_kind(studio), "player-bar") != 0) {
        fprintf(stderr, "smoke-studio: isolate state update failed (bd=%d->%d zoom=%d kind=%s)\n",
                iso_bd_before, iso_bd_after, iso_zoom_after, mzt_studio_bridge_isolate_kind(studio));
        return false;
    }
    mzt_studio_bridge_sync(studio, ui, rnd, width, height);
    if (!mzt_renderer_draw(rnd, &uf, false, true)) {
        fprintf(stderr, "smoke-studio: draw with isolate workbench active failed\n");
        return false;
    }
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_ISOLATE_TOGGLE, 0ULL, "", "", "", "", 0);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    if (mzt_studio_bridge_isolate_active(studio)) {
        fprintf(stderr, "smoke-studio: isolate workbench failed to close\n");
        return false;
    }

    /* 9. Compact mode toggle (UMBER_STUDIO_ACT_TOGGLE_COMPACT). */
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_TOGGLE_COMPACT, 0ULL, "", "", "", "", 1);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    if (!mzt_studio_bridge_compact(studio)) {
        fprintf(stderr, "smoke-studio: compact mode failed to enable\n");
        return false;
    }
    mzt_studio_bridge_sync(studio, ui, rnd, width, height);
    if (!mzt_renderer_draw(rnd, &uf, false, true)) {
        fprintf(stderr, "smoke-studio: draw in compact mode failed\n");
        return false;
    }
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_TOGGLE_COMPACT, 0ULL, "", "", "", "", 0);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    if (mzt_studio_bridge_compact(studio)) {
        fprintf(stderr, "smoke-studio: compact mode failed to disable\n");
        return false;
    }

    /* 10. Offscreen ush_studio_window pop-out: open -> draw -> presented_frames >= 1 -> resize -> close. */
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_TOGGLE_POPOUT, 0ULL, "", "", "", "", 1);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    if (!mzt_studio_bridge_popout_open(studio)) {
        fprintf(stderr, "smoke-studio: ush_studio_window pop-out failed to open\n");
        return false;
    }
    mzt_studio_bridge_draw_popout(studio);
    uint64_t pop_frames_1 = mzt_studio_bridge_popout_presented_frames(studio);
    if (pop_frames_1 < 1U) {
        fprintf(stderr, "smoke-studio: ush_studio_window pop-out presented_frames=%llu (< 1)\n",
                (unsigned long long)pop_frames_1);
        return false;
    }
    SDL_Event resize_ev;
    memset(&resize_ev, 0, sizeof(resize_ev));
    resize_ev.type = SDL_EVENT_WINDOW_RESIZED;
    resize_ev.window.windowID = 0U;
    resize_ev.window.data1 = 480;
    resize_ev.window.data2 = 900;
    bool consumed = false;
    (void)mzt_studio_bridge_handle_event(studio, ui, rnd, &uf, &resize_ev, width, height, NULL, &consumed);
    uint64_t pop_frames_2 = mzt_studio_bridge_popout_presented_frames(studio);
    if (!consumed || pop_frames_2 <= pop_frames_1) {
        fprintf(stderr, "smoke-studio: pop-out resize event did not re-present (consumed=%d frames=%llu->%llu)\n",
                consumed ? 1 : 0, (unsigned long long)pop_frames_1, (unsigned long long)pop_frames_2);
        return false;
    }
    const Uint32 redraw_events[] = {
        SDL_EVENT_WINDOW_EXPOSED, SDL_EVENT_WINDOW_SHOWN,
        SDL_EVENT_WINDOW_RESTORED, SDL_EVENT_WINDOW_FOCUS_GAINED,
    };
    for (size_t i = 0; i < sizeof(redraw_events) / sizeof(redraw_events[0]); ++i) {
        SDL_Event ev = {.window = {.type = redraw_events[i], .windowID = 0U}};
        (void)mzt_studio_bridge_handle_event(studio, ui, rnd, &uf, &ev, width, height, NULL, &consumed);
        uint64_t presented = mzt_studio_bridge_popout_presented_frames(studio);
        if (!consumed || presented <= pop_frames_2) {
            fprintf(stderr, "smoke-studio: same-size event %u did not redraw the pop-out\n", ev.type);
            return false;
        }
        pop_frames_2 = presented;
    }
    SDL_Event occluded = {.window = {.type = SDL_EVENT_WINDOW_OCCLUDED, .windowID = 0U}};
    (void)mzt_studio_bridge_handle_event(studio, ui, rnd, &uf, &occluded, width, height, NULL, &consumed);
    mzt_studio_bridge_draw_popout(studio);
    if (!consumed || mzt_studio_bridge_popout_presented_frames(studio) != pop_frames_2) {
        fprintf(stderr, "smoke-studio: occlusion check failed (consumed=%d frames=%llu->%llu)\n",
                consumed, (unsigned long long)pop_frames_2,
                (unsigned long long)mzt_studio_bridge_popout_presented_frames(studio));
        return false;
    }
    SDL_Event resumed = {.window = {.type = SDL_EVENT_WINDOW_EXPOSED, .windowID = 0U}};
    (void)mzt_studio_bridge_handle_event(studio, ui, rnd, &uf, &resumed, width, height, NULL, &consumed);
    if (!consumed || mzt_studio_bridge_popout_presented_frames(studio) <= pop_frames_2 ||
        mzt_studio_bridge_retry_popout(studio)) {
        fprintf(stderr, "smoke-studio: resumed pop-out did not settle\n");
        return false;
    }
    pop_frames_2 = mzt_studio_bridge_popout_presented_frames(studio);
    umber_studio_push_action(ctx, UMBER_STUDIO_ACT_TOGGLE_POPOUT, 0ULL, "", "", "", "", 0);
    (void)mzt_studio_bridge_apply_actions(studio, ui, rnd, &uf, width, height);
    if (mzt_studio_bridge_popout_open(studio)) {
        fprintf(stderr, "smoke-studio: ush_studio_window pop-out failed to close\n");
        return false;
    }

    {
        ush_studio_window_config cfg = ush_studio_window_config_default();
        cfg.offscreen = true;
        cfg.width = 48;
        cfg.height = 48;
        cfg.vk_core = mzt_renderer_vk_core(rnd);
        cfg.vk_backend = mzt_renderer_vk_backend(rnd);
        cfg.faces = mzt_renderer_faces(rnd, &cfg.face_count);
        ush_studio_window *pop = NULL;
        if (ush_studio_window_open(&cfg, &pop) != USH_OK) return false;
        ush_window_metrics metrics;
        umber_frame empty = {.clear = 0xff221100U};
        ush_studio_window_test_skip_next_frame(pop);
        bool retry_ok = ush_studio_window_is_vulkan(pop) == mzt_renderer_is_vulkan_active(rnd) &&
                        ush_studio_window_begin_frame(pop, &metrics) && metrics.pixel_w == cfg.width &&
                        ush_studio_window_present(pop, &empty) == USH_ERR_BUSY &&
                        ush_studio_window_presented_frames(pop) == 0U &&
                        ush_studio_window_take_retry_needed(pop) && !ush_studio_window_take_retry_needed(pop);
        retry_ok = retry_ok && ush_studio_window_present(pop, &empty) == USH_OK &&
                   ush_studio_window_presented_frames(pop) == 1U && !ush_studio_window_take_retry_needed(pop);
        ush_studio_window_close(pop);
        if (!retry_ok) {
            fprintf(stderr, "smoke-studio: pop-out retry did not recover\n");
            return false;
        }
    }

    mzt_ui_post_draw_scrub(ui);

    printf("STUDIO_SMOKE_JSON {\"ok\":true,\"contract_ok\":true,\"framing_ok\":true,"
           "\"tabs_verified\":%d,\"oklch_boxes_ok\":true,\"card_metrics_ok\":true,"
           "\"live_artist_w\":%.1f,\"live_theme\":\"%s\",\"undo_ok\":true,"
           "\"dual_swatches\":%d,\"system_theme_ok\":true,\"skin_tokens\":%d,"
           "\"skin_roundtrip_ok\":true,\"thumb_ok\":true,\"thumb_size\":[%d,%d],"
           "\"isolate_ok\":true,\"compact_ok\":true,"
           "\"popout_ok\":true,\"popout_redraw_ok\":true,\"popout_presented_frames\":%llu}\n",
           metrics_ok_tabs, (double)new_artist_w, mzt_theme_name(new_theme),
           taudit.dual_swatch_count, taudit.skin_token_count,
           thumb_w, thumb_h, (unsigned long long)pop_frames_2);
    fflush(stdout);
    return true;
#endif
}
