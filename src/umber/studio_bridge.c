#include "studio_bridge.h"

#if MUZAITEN_UMBER_DEV_TOOLS

#include "json.h"
#include "layout_config.h"
#include "mzt_skin.h"
#include "ui_theme.h"

#include <umber-shell/host.h>
#include <umber/studio_sdl.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    H_ELEM_VIEW = 101,
    H_ELEM_NOTICE = 102,
    H_ELEM_ISOLATE = 103,

    H_THEME_MODE = 201,
    H_THEME_ACCENT = 202,
    H_THEME_CHROME = 203,
    H_THEME_SURFACE = 204,
    H_THEME_SELECTION = 205,
    H_THEME_SEEK = 206,
    H_THEME_STATUS_BAR = 207,
    H_THEME_SKIN = 208,

    H_SKIN_CONTROL_R = 210,
    H_SKIN_CARD_R = 211,
    H_SKIN_BODY_SIZE = 212,
    H_SKIN_SMALL_SIZE = 213,
    H_SKIN_MENU_H = 214,
    H_SKIN_PLAYER_H = 215,
    H_SKIN_NAV_H = 216,

    H_LAY_PRESET = 301,
    H_LAY_ARTIST_W = 302,
    H_LAY_RIGHT_W = 303,
    H_LAY_MENU_BAR = 304,
    H_LAY_NAV_BAR = 305,
    H_LAY_ARTIST_SB = 306,
    H_LAY_ALBUM_GRID = 307,
    H_LAY_RIGHT_SB = 308,
    H_LAY_STATUS_BAR = 309,
    H_LAY_PB_BOTTOM = 310,
    H_LAY_COL_ALBUM = 311,
    H_LAY_COL_RATING = 312,

    H_INSP_CAPTURE = 401,
    H_INSP_GLASS = 402,
    H_INSP_HEAT_METRIC = 403,
    H_INSP_OKLCH_BOXES = 404,
    H_INSP_BOXES = 405,
    H_INSP_HEAT = 406,
    H_INSP_LENSES = 407,
    H_INSP_TOTALS = 408,
    H_INSP_EVENTS = 409,
    H_INSP_GOVERNOR = 410,
};

enum {
    MZT_STUDIO_UNDO_CAP = 16,
    MZT_SKIN_TOKEN_COUNT = 7,
    MZT_ISO_MAX_HITS = 24,
};

typedef enum mzt_iso_hit_kind {
    MZT_ISO_HIT_NONE = 0,
    MZT_ISO_HIT_CLOSE,
    MZT_ISO_HIT_ZOOM,
    MZT_ISO_HIT_PLAY,
    MZT_ISO_HIT_BOXES,
    MZT_ISO_HIT_PASSES,
    MZT_ISO_HIT_BACKDROP,
} mzt_iso_hit_kind;

typedef struct mzt_iso_hit {
    mzt_iso_hit_kind kind;
    int arg;
    umber_rect box; /* physical device pixels */
} mzt_iso_hit;

typedef struct mzt_studio_snapshot {
    mzt_layout_config layout;
    mzt_skin skin;
    bool ov_enabled[MZT_TCOL_COUNT];
    uint32_t ov_rgba[MZT_TCOL_COUNT];
    bool skin_edited;
} mzt_studio_snapshot;

struct mzt_studio_bridge {
    umber_studio_ctx *studio;
    umber_studio_pins *pins;
    umber_studio_isolate *isolate;
    umber_studio_thumb *thumb;
    ush_studio_window *popout;
    umber_studio_sdl_cursors cursors;

    const umber_target *overlay_target;

    bool active;
    bool compact;
    bool boxes_on;
    bool help_open;
    bool info_open;
    bool comparing;
    bool popout_open;
    bool popout_retry;
    bool in_popout_present;
    int dock;
    float float_x;
    float float_y;
    char frame_id[32];
    char active_tab[32];
    uint64_t tab_selected[4];
    int dirty_count;
    char diagnostic[160];

    /* Reusable scratch buffers for HiDPI pop-out umber_frame rendering */
    umber_command *pop_cmds;
    uint32_t pop_cmd_cap;
    int32_t *pop_clips;
    uint32_t pop_clip_cap;
    char *pop_text;
    size_t pop_text_cap;

    /* Isolate workbench backdrop cache, hit table & telemetry mirror */
    char isolate_kind[128];
    umber_studio_backdrop *isolate_bg;
    int isolate_bg_kind;
    float isolate_bg_w;
    float isolate_bg_h;
    float isolate_bg_pan_x;
    float isolate_bg_pan_y;
    uint32_t isolate_bg_rev;
    double isolate_last_tick_ms;
    bool isolate_pan_dragging;
    float isolate_pan_last_x;
    float isolate_pan_last_y;
    umber_rect isolate_stage_px;
    mzt_iso_hit iso_hits[MZT_ISO_MAX_HITS];
    int iso_hit_count;
    umber_record isolate_last_rec;
    bool isolate_has_rec;
    float isolate_targ_w;
    float isolate_targ_h;
    bool vk_overlay_prepared;
    uint64_t vk_overlay_now_ms;
    bool vk_overlay_pins_vis;
    bool vk_overlay_show_refusal;

    /* Live 72x48 cropped thumbnail upload tracking */
    uint64_t thumb_uploaded_rev;
    bool thumb_uploaded;
    uint64_t flash_until_ms;

    /* Unified inspector & glass tier mirrors */
    uint32_t inspector_parts;
    umber_inspector_heat inspector_heat;
    umber_glass glass_tier;
    bool glass_explicit_fallback;
    uint32_t umbf_capture_seq;

    /* Selected gishur node & stamped breadcrumb table */
    uint64_t selected_node_id;
    uint64_t tree_stamp;
    uint64_t crumb_ids[UMBER_STUDIO_MAX_CRUMBS];
    int crumb_count;

    /* Layout box cache to avoid unnecessary O(N^2) OKLCH recoloring */
    uint64_t last_boxes_seq;
    mzt_view last_boxes_view;
    int last_boxes_w;
    int last_boxes_h;

    /* Current computed workspace/canvas/panel layout */
    umber_studio_layout layout;
    int last_win_w;
    int last_win_h;
    float scale_x;
    float scale_y;

    /* Undo / compare / bypass state */
    bool has_baseline;
    mzt_studio_snapshot baseline;
    bool drag_edited;
    bool has_compare_saved;
    mzt_studio_snapshot compare_saved;
    mzt_studio_snapshot undo_ring[MZT_STUDIO_UNDO_CAP];
    int undo_count;
    bool skin_edited; /* differs from its .skin file */
    bool colour_bypassed[MZT_TCOL_COUNT];
    uint32_t colour_bypass_saved[MZT_TCOL_COUNT];

    /* Pins & capture persistence metadata */
    mzt_paths paths;
    char pins_json_path[PATH_MAX];
    char smoke_pins_dir[UMBER_STUDIO_PIN_PATH_MAX - 32];
    char pin_refusal[160];
    uint64_t pin_refusal_until_ms;
    struct stat pins_saved_stat;
    bool pins_file_exists;
    bool pins_loaded;
    bool pins_load_blocked;
    bool pins_conflict_blocked;
    bool pin_refusal_is_sensitive;
    bool pins_visible;
    bool pins_dirty_save;
    bool swallow_app_mouse_up;
    bool pin_key_down;
};

static const umber_studio_tab MZT_STUDIO_TABS[4] = {
    {"element", "Element"},
    {"theme", "Theme"},
    {"layout", "Layout"},
    {"inspector", "Inspector"},
};

static const umber_studio_frame_preset MZT_STUDIO_PRESETS[5] = {
    {"unframed", "Full", 0.0f, 0.0f},
    {"1440x900", "1440", 1440.0f, 900.0f},
    {"1280x800", "1280", 1280.0f, 800.0f},
    {"1024x640", "1024", 1024.0f, 640.0f},
    {"412x892", "Phone", 412.0f, 892.0f},
};

static const char *const MZT_WIDGET_NAMES[UMBER_STUDIO_W_COUNT] = {
    "slider", "toggle", "choice", "bitmask", "colour", "compound", "text", "notice",
};

static const char *const MZT_TAB_IDS[4] = {
    "element", "theme", "layout", "inspector",
};

static void mkdir_parent(const char *path) {
    if (path == NULL) return;
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash == path) return;
    char tmp[PATH_MAX];
    size_t len = (size_t)(slash - path);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, path, len);
    tmp[len] = '\0';
    for (size_t i = 1U; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0755);
}

static size_t studio_inspector_name_cb(void *data, uint32_t element, char *out, size_t cap) {
    (void)data;
    return mzt_ui_node_label((uint64_t)element, out, cap);
}

static size_t count_utf8_codepoints(const char *s, size_t len) {
    size_t n = 0U;
    for (size_t i = 0U; i < len; ++i) {
        if (((unsigned char)s[i] & 0xC0U) != 0x80U) n++;
    }
    return n;
}

static int tab_index_from_id(const char *tab_id) {
    if (tab_id == NULL) return 0;
    for (int i = 0; i < 4; ++i) {
        if (strcmp(tab_id, MZT_TAB_IDS[i]) == 0) return i;
    }
    return 0;
}

static void preset_dims_for_id(const char *frame_id, float *out_w, float *out_h) {
    *out_w = 0.0f;
    *out_h = 0.0f;
    if (frame_id == NULL) return;
    for (size_t i = 0U; i < sizeof(MZT_STUDIO_PRESETS) / sizeof(*MZT_STUDIO_PRESETS); ++i) {
        if (strcmp(frame_id, MZT_STUDIO_PRESETS[i].id) == 0) {
            *out_w = MZT_STUDIO_PRESETS[i].width;
            *out_h = MZT_STUDIO_PRESETS[i].height;
            return;
        }
    }
}

static void capture_snapshot(const mzt_ui *ui, mzt_studio_snapshot *out) {
    memset(out, 0, sizeof(*out));
    const mzt_layout_config *lay = mzt_ui_get_layout(ui);
    if (lay != NULL) out->layout = *lay;
    const mzt_skin *sk = mzt_ui_get_skin(ui);
    if (sk != NULL) out->skin = *sk;
    else mzt_skin_init_defaults(&out->skin);
    for (int i = 0; i < (int)MZT_TCOL_COUNT; ++i) {
        out->ov_enabled[i] = mzt_ui_has_theme_color_override(ui, (mzt_theme_color_slot)i);
        out->ov_rgba[i] = mzt_ui_get_theme_color(ui, (mzt_theme_color_slot)i);
    }
}

static void restore_snapshot(mzt_ui *ui, const mzt_studio_snapshot *snap) {
    if (ui == NULL || snap == NULL) return;
    mzt_ui_set_skin(ui, &snap->skin);
    mzt_ui_set_layout(ui, &snap->layout, false);
    mzt_ui_set_theme(ui, snap->layout.theme);
    for (int i = 0; i < (int)MZT_TCOL_COUNT; ++i) {
        mzt_ui_set_theme_color_override(ui, (mzt_theme_color_slot)i, snap->ov_enabled[i], snap->ov_rgba[i]);
    }
}

typedef struct mzt_skin_token_spec {
    uint64_t handle;
    const char *label;
    const char *subtitle;
    const char *group;
    int fmt;
    float min_val;
    float max_val;
    float step;
    float def_val;
    uint64_t flash_node_id;
} mzt_skin_token_spec;

static const mzt_skin_token_spec MZT_SKIN_TOKENS[MZT_SKIN_TOKEN_COUNT] = {
    {H_SKIN_CONTROL_R,  "Control Radius",  "Button & input corner radius (px)",     "Radius",     UMBER_STUDIO_FMT_FLOAT,  0.0f, 12.0f, 0.5f,  4.0f,  43ULL},
    {H_SKIN_CARD_R,     "Card Radius",     "Album tile & card corner radius (px)",  "Radius",     UMBER_STUDIO_FMT_FLOAT,  0.0f, 16.0f, 0.5f,  6.0f, 211ULL},
    {H_SKIN_BODY_SIZE,  "Body Text Size",  "Primary table & list font size (px)",   "Typography", UMBER_STUDIO_FMT_FLOAT,  9.0f, 18.0f, 0.5f, 12.0f, 330ULL},
    {H_SKIN_SMALL_SIZE, "Small Text Size", "Menu, tab & secondary label size (px)", "Typography", UMBER_STUDIO_FMT_FLOAT,  9.0f, 16.0f, 0.5f, 11.5f,  80ULL},
    {H_SKIN_MENU_H,     "Menu Bar Height", "Top menu bar strip height (px)",        "Geometry",   UMBER_STUDIO_FMT_INT,   18.0f, 36.0f, 1.0f, 22.0f,  10ULL},
    {H_SKIN_PLAYER_H,   "Player Height",   "Playback transport bar height (px)",    "Geometry",   UMBER_STUDIO_FMT_INT,   48.0f, 96.0f, 2.0f, 62.0f,  40ULL},
    {H_SKIN_NAV_H,      "Nav Bar Height",  "Workspace navigation tab bar height",   "Geometry",   UMBER_STUDIO_FMT_INT,   24.0f, 48.0f, 1.0f, 34.0f,  80ULL},
};

static const mzt_skin_token_spec *find_skin_token_spec(uint64_t handle) {
    for (int i = 0; i < MZT_SKIN_TOKEN_COUNT; ++i) {
        if (MZT_SKIN_TOKENS[i].handle == handle) return &MZT_SKIN_TOKENS[i];
    }
    return NULL;
}

static float read_skin_token_val(const mzt_skin *sk, uint64_t handle) {
    if (sk == NULL) return 0.0f;
    switch (handle) {
    case H_SKIN_CONTROL_R:  return sk->radius.control_r;
    case H_SKIN_CARD_R:     return sk->radius.card_r;
    case H_SKIN_BODY_SIZE:  return sk->type.body_size;
    case H_SKIN_SMALL_SIZE: return sk->type.small_size;
    case H_SKIN_MENU_H:     return sk->geometry.menu_height;
    case H_SKIN_PLAYER_H:   return sk->geometry.player_height;
    case H_SKIN_NAV_H:      return sk->geometry.nav_height;
    default:                return 0.0f;
    }
}

static void write_skin_token_val(mzt_skin *sk, uint64_t handle, float val) {
    if (sk == NULL) return;
    switch (handle) {
    case H_SKIN_CONTROL_R:  sk->radius.control_r = val; break;
    case H_SKIN_CARD_R:     sk->radius.card_r = val; break;
    case H_SKIN_BODY_SIZE:  sk->type.body_size = val; break;
    case H_SKIN_SMALL_SIZE: sk->type.small_size = val; break;
    case H_SKIN_MENU_H:     sk->geometry.menu_height = val; break;
    case H_SKIN_PLAYER_H:   sk->geometry.player_height = val; break;
    case H_SKIN_NAV_H:      sk->geometry.nav_height = val; break;
    default: break;
    }
}

static void format_skin_token_val(const mzt_skin_token_spec *sp, float val, char *out, size_t cap) {
    if (sp != NULL && sp->fmt == UMBER_STUDIO_FMT_INT) {
        snprintf(out, cap, "%d", (int)lroundf(val));
    } else {
        snprintf(out, cap, "%.1f", (double)val);
    }
}

static void flash_node_rect(mzt_studio_bridge *b, const mzt_ui *ui, uint64_t node_id, const char *label) {
    if (b == NULL || b->studio == NULL || ui == NULL) return;
    gishur_box gb = {0};
    uint64_t nid = node_id != 0ULL ? node_id : (b->selected_node_id != 0ULL ? b->selected_node_id : 1ULL);
    if (!mzt_ui_find_node_box(ui, nid, &gb)) {
        if (!mzt_ui_find_node_box(ui, 1ULL, &gb)) return;
    }
    umber_rect fr = {gb.x, gb.y, gb.width, gb.height};
    char lbl[64] = "";
    if (label != NULL && label[0] != '\0') {
        snprintf(lbl, sizeof(lbl), "%s", label);
    } else {
        (void)mzt_ui_node_label(nid, lbl, sizeof(lbl));
    }
    uint64_t now_ms = (uint64_t)mzt_now_ms();
    int dur_ms = 550;
    umber_studio_flash_boxes(b->studio, &fr, 1, lbl, 0, now_ms, dur_ms);
    b->flash_until_ms = now_ms + (uint64_t)dur_ms;
    if (b->thumb != NULL) {
        umber_studio_thumb_set_flash(b->thumb, b->flash_until_ms, 1);
    }
}

static void close_popout_window(mzt_studio_bridge *b) {
    if (b == NULL) return;
    if (b->popout != NULL) {
        ush_studio_window_close(b->popout);
        b->popout = NULL;
    }
    b->popout_open = false;
    b->popout_retry = false;
    b->in_popout_present = false;
}

static bool open_popout_window(mzt_studio_bridge *b, mzt_renderer *rnd) {
    if (b == NULL) return false;
    if (b->popout != NULL) {
        b->popout_open = true;
        return true;
    }
    ush_studio_window_config cfg = ush_studio_window_config_default();
    cfg.title = "Umber Studio - Muzaiten Classic";
    cfg.width = 440;
    cfg.height = 860;
    cfg.vsync = false;
    if (rnd != NULL) {
        size_t fc = 0U;
        cfg.faces = mzt_renderer_faces(rnd, &fc);
        cfg.face_count = fc;
        cfg.text_optics = mzt_renderer_text_optics(rnd);
        cfg.offscreen = mzt_renderer_is_offscreen(rnd);
        struct ush_host *host = mzt_renderer_host(rnd);
        if (host != NULL) {
            cfg.host = host;
        } else {
            umber_backend *vkb = mzt_renderer_vk_backend(rnd);
            umber *vkc = mzt_renderer_vk_core(rnd);
            if (vkb != NULL && vkc != NULL) {
                cfg.vk_backend = vkb;
                cfg.vk_core = vkc;
            }
        }
        cfg.cpu = mzt_renderer_studio_cpu(rnd);
    }
    ush_status st = ush_studio_window_open(&cfg, &b->popout);
    if (st != USH_OK || b->popout == NULL) {
        b->popout = NULL;
        b->popout_open = false;
        snprintf(b->diagnostic, sizeof(b->diagnostic), "Pop-out window unavailable (%d)", (int)st);
        return false;
    }
    b->popout_open = true;
    snprintf(b->diagnostic, sizeof(b->diagnostic), "Pop-out Studio opened (%s)",
             ush_studio_window_is_vulkan(b->popout) ? "Vulkan" : "CPU");
    return true;
}

static void push_undo(mzt_studio_bridge *b, const mzt_ui *ui) {
    if (b == NULL || ui == NULL) return;
    if (!b->has_baseline) {
        capture_snapshot(ui, &b->baseline);
        b->has_baseline = true;
    }
    if (b->undo_count >= MZT_STUDIO_UNDO_CAP) {
        memmove(&b->undo_ring[0], &b->undo_ring[1],
                (size_t)(MZT_STUDIO_UNDO_CAP - 1) * sizeof(b->undo_ring[0]));
        b->undo_count = MZT_STUDIO_UNDO_CAP - 1;
    }
    mzt_studio_snapshot *undo = &b->undo_ring[b->undo_count++];
    capture_snapshot(ui, undo);
    undo->skin_edited = b->skin_edited;
}

/* A drag sends many values and is one edit, so one undo takes all of it back. */
static void begin_value_edit(mzt_studio_bridge *b, const mzt_ui *ui, bool gesturing) {
    if (gesturing && b->drag_edited) return;
    push_undo(b, ui);
    b->dirty_count++;
    b->drag_edited = gesturing;
}

static bool pins_parent_dir(const mzt_studio_bridge *b, char *out, size_t cap) {
    const char *slash = strrchr(b->pins_json_path, '/');
    if (slash != NULL && slash > b->pins_json_path) {
        size_t n = (size_t)(slash - b->pins_json_path);
        if (n >= cap) return false;
        memcpy(out, b->pins_json_path, n);
        out[n] = '\0';
        return true;
    }
    return snprintf(out, cap, ".") == 1;
}

static bool pin_shot_path_in_use(const mzt_studio_bridge *b, const char *jxl_path, const char *umbf_path) {
    if (b == NULL || b->pins == NULL) return false;
    int cnt = umber_studio_pins_count(b->pins);
    for (int i = 0; i < cnt; ++i) {
        const umber_studio_pin *ep = umber_studio_pins_get(b->pins, i);
        if (ep == NULL) continue;
        if ((ep->shot_png[0] != '\0' && strcmp(ep->shot_png, jxl_path) == 0) ||
            (ep->shot_umbf[0] != '\0' && strcmp(ep->shot_umbf, umbf_path) == 0)) {
            return true;
        }
    }
    return false;
}

static bool reserve_pin_file(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    (void)close(fd);
    return true;
}

static bool format_pin_shot_candidate(const char *dir, int number, const struct tm *tm_val, unsigned seq,
                                      char jxl_out[UMBER_STUDIO_PIN_PATH_MAX],
                                      char umbf_out[UMBER_STUDIO_PIN_PATH_MAX]) {
    int y = tm_val->tm_year + 1900;
    int mo = tm_val->tm_mon + 1;
    int md = tm_val->tm_mday;
    int hh = tm_val->tm_hour;
    int mm = tm_val->tm_min;
    int ss = tm_val->tm_sec;
    int n1, n2;
    if (seq == 0U) {
        n1 = snprintf(jxl_out, UMBER_STUDIO_PIN_PATH_MAX,
                      "%s/pin-%02d-%04d%02d%02d-%02d%02d%02d.jxl",
                      dir, number, y, mo, md, hh, mm, ss);
        n2 = snprintf(umbf_out, UMBER_STUDIO_PIN_PATH_MAX,
                      "%s/pin-%02d-%04d%02d%02d-%02d%02d%02d.umbf",
                      dir, number, y, mo, md, hh, mm, ss);
    } else {
        n1 = snprintf(jxl_out, UMBER_STUDIO_PIN_PATH_MAX,
                      "%s/pin-%02d-%04d%02d%02d-%02d%02d%02d-%u.jxl",
                      dir, number, y, mo, md, hh, mm, ss, seq);
        n2 = snprintf(umbf_out, UMBER_STUDIO_PIN_PATH_MAX,
                      "%s/pin-%02d-%04d%02d%02d-%02d%02d%02d-%u.umbf",
                      dir, number, y, mo, md, hh, mm, ss, seq);
    }
    return n1 > 0 && (size_t)n1 < UMBER_STUDIO_PIN_PATH_MAX &&
           n2 > 0 && (size_t)n2 < UMBER_STUDIO_PIN_PATH_MAX;
}

/* Reserves a fresh, non-colliding .jxl/.umbf file pair in the pins directory so
 * new captures and retakes never overwrite existing captures on disk. */
static bool reserve_unique_pin_shot_paths(const mzt_studio_bridge *b, int number,
                                          char jxl_out[UMBER_STUDIO_PIN_PATH_MAX],
                                          char umbf_out[UMBER_STUDIO_PIN_PATH_MAX]) {
    char dir[UMBER_STUDIO_PIN_PATH_MAX - 48];
    if (!pins_parent_dir(b, dir, sizeof(dir)) || !mzt_paths_mkdir_p(dir, 0755)) {
        return false;
    }

    time_t now = time(NULL);
    struct tm tm_val;
    memset(&tm_val, 0, sizeof(tm_val));
    if (localtime_r(&now, &tm_val) == NULL) {
        tm_val.tm_year = 70;
        tm_val.tm_mday = 1;
    }

    for (unsigned seq = 0U; seq < 10000U; ++seq) {
        if (!format_pin_shot_candidate(dir, number, &tm_val, seq, jxl_out, umbf_out)) {
            return false;
        }
        if (pin_shot_path_in_use(b, jxl_out, umbf_out)) {
            continue;
        }
        if (!reserve_pin_file(umbf_out)) {
            if (errno == EEXIST) continue;
            return false;
        }
        if (!reserve_pin_file(jxl_out)) {
            int saved_err = errno;
            (void)unlink(umbf_out);
            if (saved_err == EEXIST) continue;
            return false;
        }
        return true;
    }
    return false;
}

static bool fsync_and_stat_file(const char *path, struct stat *out_st) {
    int fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = (fsync(fd) == 0) && (fstat(fd, out_st) == 0) &&
              S_ISREG(out_st->st_mode) && out_st->st_size > 0;
    if (close(fd) != 0) ok = false;
    return ok;
}

static bool format_pins_recovery_path(const char *dir, const struct tm *tm_val, unsigned seq,
                                      char out[PATH_MAX]) {
    int y = tm_val->tm_year + 1900;
    int mo = tm_val->tm_mon + 1;
    int md = tm_val->tm_mday;
    int hh = tm_val->tm_hour;
    int mm = tm_val->tm_min;
    int ss = tm_val->tm_sec;
    int n;
    if (seq == 0U) {
        n = snprintf(out, PATH_MAX, "%s/pins-unsaved-%04d%02d%02d-%02d%02d%02d.json",
                     dir, y, mo, md, hh, mm, ss);
    } else {
        n = snprintf(out, PATH_MAX, "%s/pins-unsaved-%04d%02d%02d-%02d%02d%02d-%u.json",
                     dir, y, mo, md, hh, mm, ss, seq);
    }
    return n > 0 && (size_t)n < PATH_MAX;
}

/* Atomically preserves an fsync'd temp pins snapshot into a non-clobbering sibling
 * recovery file when pins.json was changed externally. */
static bool preserve_unsaved_pins_recovery(const mzt_studio_bridge *b, const char *tmp_path,
                                           char recovery_out[PATH_MAX]) {
    char dir[PATH_MAX - 64];
    if (!pins_parent_dir(b, dir, sizeof(dir)) || !mzt_paths_mkdir_p(dir, 0755)) {
        return false;
    }
    time_t now = time(NULL);
    struct tm tm_val;
    memset(&tm_val, 0, sizeof(tm_val));
    if (localtime_r(&now, &tm_val) == NULL) {
        tm_val.tm_year = 70;
        tm_val.tm_mday = 1;
    }
    for (unsigned seq = 0U; seq < 10000U; ++seq) {
        if (!format_pins_recovery_path(dir, &tm_val, seq, recovery_out)) {
            return false;
        }
        if (link(tmp_path, recovery_out) == 0) {
            return true;
        }
        if (errno == EEXIST) {
            continue;
        }
        if (errno == EPERM || errno == EOPNOTSUPP || errno == ENOSYS) {
            if (!reserve_pin_file(recovery_out)) {
                if (errno == EEXIST) continue;
                return false;
            }
            struct stat rst;
            if (umber_studio_pins_save_json(b->pins, recovery_out, UMBER_STUDIO_PINS_FMT_UMBER, NULL, 0U) != 0 &&
                fsync_and_stat_file(recovery_out, &rst)) {
                return true;
            }
            (void)unlink(recovery_out);
            return false;
        }
        return false;
    }
    return false;
}

static bool pins_stat_matches(const struct stat *a, const struct stat *b) {
    return S_ISREG(a->st_mode) &&
           S_ISREG(b->st_mode) &&
           a->st_mode == b->st_mode &&
           a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec;
}

static bool pins_disk_unchanged(const mzt_studio_bridge *b) {
    if (b == NULL || b->pins_json_path[0] == '\0') return false;
    struct stat st;
    if (lstat(b->pins_json_path, &st) != 0) {
        return !b->pins_file_exists && errno == ENOENT;
    }
    if (!b->pins_file_exists) {
        return false;
    }
    return pins_stat_matches(&st, &b->pins_saved_stat);
}

static bool pin_string_field(const mzt_json *row, const char *key, size_t capacity) {
    const mzt_json *field = mzt_json_get(row, key);
    const char *text = mzt_json_str(field, NULL);
    return text != NULL && mzt_json_len(field) < capacity && strlen(text) == mzt_json_len(field);
}

static bool pin_valid_row(const mzt_json *row) {
    if (row == NULL || row->type != MZT_JSON_OBJECT || mzt_json_len(row) != 12U) {
        return false;
    }
    double number = mzt_json_num(mzt_json_get(row, "number"), -1.0);
    double width = mzt_json_num(mzt_json_get(row, "shot_w"), -1.0);
    double height = mzt_json_num(mzt_json_get(row, "shot_h"), -1.0);
    double u = mzt_json_num(mzt_json_get(row, "u"), -1.0);
    double v = mzt_json_num(mzt_json_get(row, "v"), -1.0);
    const mzt_json *nid = mzt_json_get(row, "node_id");
    return number >= 1.0 && number <= (double)(INT_MAX - UMBER_STUDIO_MAX_PINS) &&
           number == trunc(number) &&
           width >= 0.0 && width <= 16384.0 && width == trunc(width) &&
           height >= 0.0 && height <= 16384.0 && height == trunc(height) &&
           u >= 0.0 && u <= 1.0 && v >= 0.0 && v <= 1.0 &&
           nid != NULL && nid->type == MZT_JSON_NUMBER && mzt_json_num(nid, 0.0) > 0.0 &&
           pin_string_field(row, "view", sizeof(((umber_studio_pin *)0)->view)) &&
           pin_string_field(row, "theme", sizeof(((umber_studio_pin *)0)->theme)) &&
           pin_string_field(row, "node_label", UMBER_STUDIO_PIN_LABEL_MAX) &&
           pin_string_field(row, "text", UMBER_STUDIO_PIN_TEXT_MAX) &&
           pin_string_field(row, "shot_png", UMBER_STUDIO_PIN_PATH_MAX) &&
           pin_string_field(row, "shot_umbf", UMBER_STUDIO_PIN_PATH_MAX);
}

static char *read_pins_bytes(const char *path, const struct stat *expected_st, size_t *out_len) {
    *out_len = 0U;
    if (!S_ISREG(expected_st->st_mode) || expected_st->st_size <= 0 ||
        expected_st->st_size > 2 * 1024 * 1024) {
        return NULL;
    }
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat fst;
    if (fstat(fd, &fst) != 0 || !pins_stat_matches(expected_st, &fst)) {
        (void)close(fd);
        return NULL;
    }
    size_t want = (size_t)fst.st_size;
    char *buf = (char *)malloc(want + 1U);
    if (buf == NULL) {
        (void)close(fd);
        return NULL;
    }
    size_t got = 0U;
    while (got < want) {
        ssize_t r = read(fd, buf + got, want - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            (void)close(fd);
            return NULL;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    char extra = 0;
    ssize_t tail = read(fd, &extra, 1U);
    (void)close(fd);
    if (got != want || tail != 0) {
        free(buf);
        return NULL;
    }
    buf[want] = '\0';
    *out_len = want;
    return buf;
}

/* Validates and loads b->pins_json_path from disk. A missing file (ENOENT)
 * starts an empty collection; an unreadable or malformed existing file blocks
 * writes so prior annotations are never silently clobbered. */
static bool sync_pins_from_disk(mzt_studio_bridge *b, char *err, size_t err_cap, bool log_err) {
    if (b == NULL || b->pins == NULL || b->pins_json_path[0] == '\0') return false;

    struct stat st;
    if (lstat(b->pins_json_path, &st) != 0) {
        if (errno == ENOENT) {
            umber_studio_pins_reset(b->pins);
            b->pins_file_exists = false;
            memset(&b->pins_saved_stat, 0, sizeof(b->pins_saved_stat));
            b->pins_loaded = true;
            b->pins_load_blocked = false;
            b->pins_dirty_save = false;
            return true;
        }
        int saved_err = errno;
        umber_studio_pins_reset(b->pins);
        b->pins_file_exists = true;
        memset(&b->pins_saved_stat, 0, sizeof(b->pins_saved_stat));
        b->pins_loaded = false;
        b->pins_load_blocked = true;
        b->pins_dirty_save = false;
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "stat %s: %s", b->pins_json_path, strerror(saved_err));
        }
        if (log_err) {
            fprintf(stderr, "muzaiten-umber: could not read pins %s: %s\n",
                    b->pins_json_path, strerror(saved_err));
        }
        return false;
    }

    size_t n = 0U;
    char *bytes = read_pins_bytes(b->pins_json_path, &st, &n);
    mzt_json *root = bytes != NULL ? mzt_json_parse(bytes, n) : NULL;
    free(bytes);

    bool ok = false;
    if (root != NULL && root->type == MZT_JSON_OBJECT && mzt_json_len(root) == 2U) {
        const char *fmt = mzt_json_str(mzt_json_get(root, "format"), "");
        const mzt_json *rows = mzt_json_get(root, "pins");
        size_t count = mzt_json_len(rows);
        ok = (strcmp(fmt, "umber-pins/1") == 0 || strcmp(fmt, "muzaiten-pins/1") == 0) &&
             rows != NULL && rows->type == MZT_JSON_ARRAY && count <= (size_t)UMBER_STUDIO_MAX_PINS;
        for (size_t i = 0U; ok && i < count; ++i) {
            ok = pin_valid_row(mzt_json_at(rows, i));
        }
        if (ok) {
            struct stat st2;
            ok = umber_studio_pins_load_json(b->pins, b->pins_json_path, err, err_cap) != 0 &&
                 lstat(b->pins_json_path, &st2) == 0 && pins_stat_matches(&st, &st2) &&
                 umber_studio_pins_count(b->pins) == (int)count;
            for (int i = 0; ok && i < (int)count; ++i) {
                const umber_studio_pin *pin = umber_studio_pins_get(b->pins, i);
                const mzt_json *row = mzt_json_at(rows, (size_t)i);
                const char *text = mzt_json_str(mzt_json_get(row, "text"), "");
                const char *shot_png = mzt_json_str(mzt_json_get(row, "shot_png"), "");
                const char *shot_umbf = mzt_json_str(mzt_json_get(row, "shot_umbf"), "");
                ok = pin != NULL && pin->node_id != 0ULL &&
                     umber_studio_pins_set_text(b->pins, i, text) != 0;
                if (ok) {
                    umber_studio_pins_complete_shot(b->pins, i, shot_png, shot_umbf, 0, 0);
                }
            }
        }
    }
    mzt_json_free(root);

    if (!ok) {
        umber_studio_pins_reset(b->pins);
        b->pins_file_exists = true;
        b->pins_saved_stat = st;
        b->pins_loaded = false;
        b->pins_load_blocked = true;
        b->pins_dirty_save = false;
        if (err != NULL && err_cap > 0U && err[0] == '\0') {
            snprintf(err, err_cap, "invalid or unreadable pins file: %s", b->pins_json_path);
        }
        if (log_err) {
            fprintf(stderr, "muzaiten-umber: could not parse pins file %s; refusing to overwrite\n",
                    b->pins_json_path);
        }
        return false;
    }

    b->pins_file_exists = true;
    b->pins_saved_stat = st;
    b->pins_loaded = true;
    b->pins_load_blocked = false;
    b->pins_dirty_save = false;
    return true;
}

/* ==================== Lifecycle ==================== */

bool mzt_studio_bridge_is_enabled(void) {
    return true;
}

static const char MZT_PIN_REFUSAL_SENSITIVE[] =
    "Spatial pins unavailable on sensitive authentication or credential surfaces.";
static const char MZT_PIN_REFUSAL_CAPTURE[] =
    "Pin capture refused on sensitive authentication or credential surfaces.";
static const char MZT_PIN_REFUSAL_CORRUPT[] =
    "Cannot load pins.json: file is invalid or unreadable. Refusing to overwrite.";
static const char MZT_PIN_REFUSAL_EXTERNAL[] =
    "Could not save pins: pins.json changed externally.";
static const char MZT_PIN_REFUSAL_SAVE[] =
    "Could not save pins. Check permissions or disk space in the state directory.";

static bool pins_effective_visible(const mzt_studio_bridge *b) {
    if (b == NULL || b->pins == NULL) return false;
    return b->pins_visible || b->active ||
           umber_studio_pins_armed(b->pins) != 0 ||
           umber_studio_pins_open_index(b->pins) >= 0;
}

static bool pin_refusal_active(const mzt_studio_bridge *b, uint64_t now_ms) {
    return b != NULL && b->pin_refusal[0] != '\0' && b->pin_refusal_until_ms > now_ms;
}

static void clear_pin_refusal(mzt_studio_bridge *b) {
    if (b == NULL) return;
    b->pin_refusal[0] = '\0';
    b->pin_refusal_until_ms = 0ULL;
    b->pin_refusal_is_sensitive = false;
}

static void set_pin_refusal_ex(mzt_studio_bridge *b, const char *msg, bool is_sensitive) {
    if (b == NULL) return;
    if (msg == NULL || msg[0] == '\0') {
        clear_pin_refusal(b);
        return;
    }
    (void)snprintf(b->pin_refusal, sizeof(b->pin_refusal), "%s", msg);
    b->pin_refusal_until_ms = (uint64_t)mzt_now_ms() + 4000ULL;
    b->pin_refusal_is_sensitive = is_sensitive;
}

static void set_pin_refusal(mzt_studio_bridge *b, const char *msg) {
    set_pin_refusal_ex(b, msg, true);
}

static void set_pin_error(mzt_studio_bridge *b, const char *msg) {
    set_pin_refusal_ex(b, msg, false);
}

static void clear_pending_pin_shot(mzt_studio_bridge *b) {
    if (b == NULL || b->pins == NULL) return;
    int pending = umber_studio_pins_pending_shot(b->pins);
    if (pending >= 0 && pending < umber_studio_pins_count(b->pins)) {
        umber_studio_pins_complete_shot(b->pins, pending, NULL, NULL, 0, 0);
    }
}

static void sync_main_window_text_input(const mzt_studio_bridge *b, mzt_ui *ui, SDL_Window *main_win) {
    if (main_win == NULL) return;
    bool pins_vis = pins_effective_visible(b);
    if (pins_vis && b->pins != NULL && umber_studio_pins_open_index(b->pins) >= 0) {
        SDL_StartTextInput(main_win);
        return;
    }
    if (pins_vis && b->pins != NULL && umber_studio_pins_armed(b->pins) != 0) {
        SDL_StopTextInput(main_win);
        return;
    }
    if (b != NULL && b->active && !b->popout_open && b->studio != NULL &&
        umber_studio_text_focused(b->studio) != 0) {
        SDL_StartTextInput(main_win);
        return;
    }
    if (ui != NULL) {
        mzt_ui_sync_text_input(ui, main_win);
    } else {
        SDL_StopTextInput(main_win);
    }
}

static void open_pins_mode(mzt_studio_bridge *b) {
    if (b == NULL || b->pins == NULL) return;
    if (b->pins_conflict_blocked) {
        b->pins_visible = false;
        umber_studio_pins_set_armed(b->pins, 0);
        (void)umber_studio_pins_set_open(b->pins, -1);
        set_pin_error(b, MZT_PIN_REFUSAL_EXTERNAL);
        return;
    }
    if (!b->pins_dirty_save && (!b->pins_loaded || b->pins_load_blocked || !pins_disk_unchanged(b))) {
        const int was_armed = umber_studio_pins_armed(b->pins);
        if (sync_pins_from_disk(b, NULL, 0U, true) && was_armed != 0) {
            umber_studio_pins_set_armed(b->pins, 1);
            umber_studio_pins_set_banner(b->pins,
                "PIN MODE (F9 exit) - Click element to pin - Enter saves - Shift+Enter newline - Esc closes");
        }
    }
    if (b->pins_load_blocked) {
        b->pins_visible = false;
        umber_studio_pins_set_armed(b->pins, 0);
        (void)umber_studio_pins_set_open(b->pins, -1);
        set_pin_error(b, MZT_PIN_REFUSAL_CORRUPT);
        return;
    }
    clear_pin_refusal(b);
    b->pins_visible = true;
    umber_studio_pins_set_armed(b->pins, 1);
    umber_studio_pins_set_banner(b->pins,
        "PIN MODE (F9 exit) - Click element to pin - Enter saves - Shift+Enter newline - Esc closes");
}

static void close_pins_overlay_ui(mzt_studio_bridge *b, mzt_ui *ui, SDL_Window *main_win) {
    if (b == NULL) return;
    b->pins_visible = false;
    b->swallow_app_mouse_up = false;
    if (b->pins != NULL) {
        umber_studio_pins_set_armed(b->pins, 0);
        (void)umber_studio_pins_set_open(b->pins, -1);
        umber_studio_pins_focus_lost(b->pins);
    }
    umber_studio_sdl_apply_cursor(&b->cursors, UMBER_STUDIO_CURSOR_DEFAULT);
    sync_main_window_text_input(b, ui, main_win);
    if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
}

static void close_pins_overlay(mzt_studio_bridge *b, SDL_Window *main_win) {
    close_pins_overlay_ui(b, NULL, main_win);
}

static void suppress_pins_on_sensitive(mzt_studio_bridge *b, mzt_ui *ui, SDL_Window *main_win) {
    if (b == NULL) return;
    clear_pending_pin_shot(b);
    b->pins_visible = false;
    b->swallow_app_mouse_up = false;
    if (b->pins != NULL) {
        umber_studio_pins_set_armed(b->pins, 0);
        (void)umber_studio_pins_set_open(b->pins, -1);
        umber_studio_pins_focus_lost(b->pins);
    }
    umber_studio_sdl_apply_cursor(&b->cursors, UMBER_STUDIO_CURSOR_DEFAULT);
    sync_main_window_text_input(b, ui, main_win);
}

static bool create_smoke_pins_path(mzt_studio_bridge *b) {
    char dir[sizeof(b->smoke_pins_dir)];
    int n = snprintf(dir, sizeof(dir), "%s/smoke-pins-XXXXXX", b->paths.cache_dir);
    if (b->paths.cache_dir[0] == '\0' || n < 0 || (size_t)n >= sizeof(dir) ||
        !mzt_paths_mkdir_p(b->paths.cache_dir, 0700) || mkdtemp(dir) == NULL) {
        return false;
    }
    snprintf(b->smoke_pins_dir, sizeof(b->smoke_pins_dir), "%s", dir);
    snprintf(b->pins_json_path, sizeof(b->pins_json_path), "%s/pins.json", dir);
    return true;
}

static void remove_smoke_pins_files(const char *path) {
    if (path[0] == '\0') return;
    DIR *dir = opendir(path);
    if (dir != NULL) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
                (void)unlinkat(dirfd(dir), entry->d_name, 0);
            }
        }
        (void)closedir(dir);
    }
    (void)rmdir(path);
}

mzt_studio_bridge *mzt_studio_bridge_create(umber *measure_core, const mzt_paths *paths,
                                            const char *pins_json_path, bool smoke_pins) {
    mzt_studio_bridge *b = (mzt_studio_bridge *)calloc(1U, sizeof(*b));
    if (b == NULL) return NULL;

    umber_studio_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.measure_core = measure_core;
    cfg.ui_family = MZT_STUDIO_UI_FAMILY;
    cfg.mono_family = MZT_STUDIO_MONO_FAMILY;
    cfg.inspector_family = MZT_STUDIO_INSPECTOR_FAMILY;
    cfg.thumb_image_ref = MZT_STUDIO_THUMB_IMAGE_REF;
    cfg.title = "Umber Studio";
    cfg.features = UMBER_STUDIO_FEAT_ALL;
    cfg.overlay_target = NULL;

    b->studio = umber_studio_open(&cfg);
    b->pins = umber_studio_pins_open();
    b->isolate = umber_studio_isolate_open();
    b->thumb = umber_studio_thumb_open();
    if (b->studio == NULL || b->pins == NULL || b->isolate == NULL || b->thumb == NULL) {
        mzt_studio_bridge_destroy(b);
        return NULL;
    }

    umber_inspector *ins = umber_studio_inspector_get(b->studio);
    if (ins != NULL) {
        umber_inspector_names(ins, studio_inspector_name_cb, NULL);
    }

    (void)umber_studio_set_tabs(b->studio, MZT_STUDIO_TABS, 4);
    (void)umber_studio_set_frame_presets(b->studio, MZT_STUDIO_PRESETS, 5);

    b->dock = UMBER_STUDIO_DOCK_RIGHT;
    b->float_x = 40.0f;
    b->float_y = 40.0f;
    snprintf(b->frame_id, sizeof(b->frame_id), "unframed");
    snprintf(b->active_tab, sizeof(b->active_tab), "element");
    b->tab_selected[0] = H_ELEM_VIEW;
    b->tab_selected[1] = H_THEME_ACCENT;
    b->tab_selected[2] = H_LAY_ARTIST_W;
    b->tab_selected[3] = H_INSP_CAPTURE;
    b->inspector_parts = 0U;
    b->inspector_heat = UMBER_HEAT_GPU;
    b->glass_tier = UMBER_GLASS_FULL;
    b->selected_node_id = 1ULL;
    b->tree_stamp = 1ULL;
    b->last_win_w = 1280;
    b->last_win_h = 800;
    b->scale_x = 1.0f;
    b->scale_y = 1.0f;

    if (paths != NULL) {
        b->paths = *paths;
    } else {
        (void)mzt_paths_resolve(NULL, &b->paths);
    }

    if (pins_json_path != NULL && pins_json_path[0] != '\0') {
        snprintf(b->pins_json_path, sizeof(b->pins_json_path), "%s", pins_json_path);
    } else if (smoke_pins) {
        if (!create_smoke_pins_path(b)) {
            fprintf(stderr, "smoke-pins: could not create a private cache directory\n");
            mzt_studio_bridge_destroy(b);
            return NULL;
        }
    } else {
        mzt_paths_pins_file(&b->paths, b->pins_json_path, sizeof(b->pins_json_path));
    }

    if (smoke_pins) {
        struct stat st;
        if (pins_json_path != NULL && pins_json_path[0] != '\0' &&
            (lstat(b->pins_json_path, &st) == 0 || errno != ENOENT)) {
            fprintf(stderr, "smoke-pins: refusing to overwrite existing file %s\n", b->pins_json_path);
            mzt_studio_bridge_destroy(b);
            return NULL;
        }
        b->pins_loaded = true;
        b->pins_file_exists = false;
        b->pins_load_blocked = false;
    } else if (b->pins_json_path[0] != '\0') {
        (void)sync_pins_from_disk(b, NULL, 0U, true);
    }

    return b;
}

void mzt_studio_bridge_destroy(mzt_studio_bridge *b) {
    if (b == NULL) return;
    if (b->pins != NULL) {
        umber_studio_pins_focus_lost(b->pins);
        if (b->pins_dirty_save) {
            (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
        }
    }
    remove_smoke_pins_files(b->smoke_pins_dir);
    close_popout_window(b);
    free(b->pop_cmds);
    free(b->pop_clips);
    free(b->pop_text);
    if (b->isolate_bg != NULL) {
        umber_studio_backdrop_release(b->isolate_bg);
        b->isolate_bg = NULL;
    }
    umber_studio_sdl_cursors_free(&b->cursors);
    umber_studio_thumb_close(b->thumb);
    umber_studio_isolate_close(b->isolate);
    umber_studio_pins_close(b->pins);
    umber_studio_close(b->studio);
    free(b);
}

umber_studio_ctx *mzt_studio_bridge_ctx(mzt_studio_bridge *b) {
    return b != NULL ? b->studio : NULL;
}

umber_studio_pins *mzt_studio_bridge_pins(mzt_studio_bridge *b) {
    return b != NULL ? b->pins : NULL;
}

umber_studio_isolate *mzt_studio_bridge_isolate(mzt_studio_bridge *b) {
    return b != NULL ? b->isolate : NULL;
}

umber_studio_thumb *mzt_studio_bridge_thumb(mzt_studio_bridge *b) {
    return b != NULL ? b->thumb : NULL;
}

/* ==================== Studio State Accessors ==================== */

void mzt_studio_bridge_set_active(mzt_studio_bridge *b, bool active) {
    if (b == NULL) return;
    b->active = active;
    if (active) {
        if (!b->pins_dirty_save && !b->pins_conflict_blocked &&
            (!b->pins_loaded || b->pins_load_blocked || !pins_disk_unchanged(b))) {
            (void)sync_pins_from_disk(b, NULL, 0U, true);
        }
    } else {
        close_popout_window(b);
        b->isolate_pan_dragging = false;
        if (b->isolate != NULL) {
            umber_studio_isolate_set_active(b->isolate, 0);
        }
        if (b->thumb != NULL) {
            (void)umber_studio_thumb_set_target(b->thumb, 0, 0ULL, (umber_rect){0});
        }
        umber_studio_sdl_apply_cursor(&b->cursors, UMBER_STUDIO_CURSOR_DEFAULT);
        if (!b->pins_visible && b->pins != NULL) {
            umber_studio_pins_set_armed(b->pins, 0);
            (void)umber_studio_pins_set_open(b->pins, -1);
            umber_studio_pins_focus_lost(b->pins);
            if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
        }
    }
}

bool mzt_studio_bridge_popout_open(const mzt_studio_bridge *b) {
    return b != NULL && b->popout_open && b->popout != NULL;
}

uint64_t mzt_studio_bridge_popout_presented_frames(const mzt_studio_bridge *b) {
    if (b == NULL || b->popout == NULL) return 0U;
    return ush_studio_window_presented_frames(b->popout);
}

bool mzt_studio_bridge_compact(const mzt_studio_bridge *b) {
    return b != NULL && b->compact;
}

void mzt_studio_bridge_set_compact(mzt_studio_bridge *b, bool compact) {
    if (b == NULL) return;
    b->compact = compact;
}

bool mzt_studio_bridge_isolate_active(const mzt_studio_bridge *b) {
    return b != NULL && b->active && b->isolate != NULL && umber_studio_isolate_active(b->isolate) != 0;
}

const char *mzt_studio_bridge_isolate_kind(const mzt_studio_bridge *b) {
    return (b != NULL) ? b->isolate_kind : "";
}

void mzt_studio_bridge_set_pins_visible(mzt_studio_bridge *b, bool visible) {
    if (b == NULL) return;
    if (visible) {
        b->pins_visible = true;
    } else {
        close_pins_overlay(b, NULL);
    }
}

bool mzt_studio_bridge_pins_visible(const mzt_studio_bridge *b) {
    return b != NULL && b->pins_visible;
}

void mzt_studio_bridge_arm_pin_mode(mzt_studio_bridge *b, bool armed) {
    if (b == NULL || b->pins == NULL) return;
    if (armed) {
        open_pins_mode(b);
    } else {
        umber_studio_pins_set_armed(b->pins, 0);
        umber_studio_sdl_apply_cursor(&b->cursors, UMBER_STUDIO_CURSOR_DEFAULT);
    }
}

void mzt_studio_bridge_toggle_pins(mzt_studio_bridge *b, SDL_Window *main_win) {
    (void)mzt_studio_bridge_toggle_pins_for_ui(b, NULL, main_win);
}

bool mzt_studio_bridge_toggle_pins_for_ui(mzt_studio_bridge *b, mzt_ui *ui, SDL_Window *main_win) {
    if (b == NULL || b->pins == NULL) return false;
    if (ui != NULL && mzt_ui_surface_is_sensitive(ui)) {
        suppress_pins_on_sensitive(b, ui, main_win);
        set_pin_refusal(b, MZT_PIN_REFUSAL_SENSITIVE);
        return true;
    }
    clear_pin_refusal(b);
    if (b->pins_visible) {
        close_pins_overlay_ui(b, ui, main_win);
    } else {
        open_pins_mode(b);
        sync_main_window_text_input(b, ui, main_win);
    }
    return true;
}

bool mzt_studio_bridge_pin_refusal_active(const mzt_studio_bridge *b, uint64_t now_ms) {
    return pin_refusal_active(b, now_ms);
}

const char *mzt_studio_bridge_pin_refusal(const mzt_studio_bridge *b) {
    return pin_refusal_active(b, (uint64_t)mzt_now_ms()) ? b->pin_refusal : "";
}

bool mzt_studio_bridge_tick(mzt_studio_bridge *b, uint64_t now_ms) {
    if (b == NULL || b->pin_refusal[0] == '\0') return false;
    if (now_ms >= b->pin_refusal_until_ms) {
        clear_pin_refusal(b);
        return true;
    }
    return false;
}

int mzt_studio_bridge_wait_ms(const mzt_studio_bridge *b, uint64_t now_ms, int max_ms) {
    if (!pin_refusal_active(b, now_ms) || max_ms <= 1) return max_ms;
    uint64_t rem = b->pin_refusal_until_ms - now_ms;
    if (rem < (uint64_t)max_ms) {
        return rem > 0ULL ? (int)rem : 1;
    }
    return max_ms;
}

bool mzt_studio_bridge_open_pin(mzt_studio_bridge *b, int index) {
    if (b == NULL || b->pins == NULL || b->pins_conflict_blocked) return false;
    if (b->pins_load_blocked) {
        (void)sync_pins_from_disk(b, NULL, 0U, true);
        if (b->pins_load_blocked) return false;
    }
    int ok = umber_studio_pins_set_open(b->pins, index);
    if (ok != 0 && index >= 0 && umber_studio_pins_open_index(b->pins) >= 0) {
        b->pins_visible = true;
    }
    return ok != 0;
}

bool mzt_studio_bridge_is_dragging(const mzt_studio_bridge *b) {
    if (b == NULL) return false;
    return (b->studio != NULL && umber_studio_dragging(b->studio) != 0) ||
           (b->pins != NULL && umber_studio_pins_dragging(b->pins) != 0);
}

bool mzt_studio_bridge_flash_active(const mzt_studio_bridge *b, uint64_t now_ms) {
    if (b == NULL || b->studio == NULL) return false;
    return umber_studio_flash_active(b->studio, now_ms) != 0;
}

bool mzt_studio_bridge_is_animating(const mzt_studio_bridge *b, uint64_t now_ms) {
    if (b == NULL) return false;
    if (mzt_studio_bridge_is_dragging(b) || mzt_studio_bridge_flash_active(b, now_ms)) {
        return true;
    }
    if (b->active && b->isolate != NULL && umber_studio_isolate_active(b->isolate) &&
        umber_studio_isolate_backdrop(b->isolate) == UMBER_STUDIO_BG_SCROLLING &&
        umber_studio_isolate_playing(b->isolate)) {
        return true;
    }
    return false;
}

bool mzt_studio_bridge_active(const mzt_studio_bridge *b) {
    return b != NULL && b->active;
}

void mzt_studio_bridge_set_tab(mzt_studio_bridge *b, const char *tab_id) {
    if (b == NULL || tab_id == NULL) return;
    int idx = tab_index_from_id(tab_id);
    snprintf(b->active_tab, sizeof(b->active_tab), "%s", MZT_TAB_IDS[idx]);
    if (b->studio != NULL) {
        umber_studio_set_selected(b->studio, b->tab_selected[idx]);
    }
}

const char *mzt_studio_bridge_tab(const mzt_studio_bridge *b) {
    return b != NULL ? b->active_tab : "element";
}

void mzt_studio_bridge_set_boxes(mzt_studio_bridge *b, bool on) {
    if (b == NULL) return;
    b->boxes_on = on;
    if (b->studio != NULL) {
        umber_studio_set_toggles(b->studio, b->boxes_on ? 1 : 0, b->help_open ? 1 : 0);
    }
}

bool mzt_studio_bridge_boxes(const mzt_studio_bridge *b) {
    return b != NULL && b->boxes_on;
}

void mzt_studio_bridge_set_frame_preset(mzt_studio_bridge *b, const char *frame_id) {
    if (b == NULL || frame_id == NULL) return;
    for (size_t i = 0U; i < sizeof(MZT_STUDIO_PRESETS) / sizeof(*MZT_STUDIO_PRESETS); ++i) {
        if (strcmp(frame_id, MZT_STUDIO_PRESETS[i].id) == 0) {
            snprintf(b->frame_id, sizeof(b->frame_id), "%s", MZT_STUDIO_PRESETS[i].id);
            return;
        }
    }
    snprintf(b->frame_id, sizeof(b->frame_id), "unframed");
}

void mzt_studio_bridge_set_inspector_parts(mzt_studio_bridge *b, uint32_t parts, umber_inspector_heat heat) {
    if (b == NULL || b->studio == NULL) return;
    b->inspector_parts = parts & (uint32_t)UMBER_INSPECT_ALL;
    b->inspector_heat = heat;
    umber_studio_inspector_show(b->studio, b->inspector_parts, b->inspector_heat);
}

uint32_t mzt_studio_bridge_inspector_parts(const mzt_studio_bridge *b) {
    if (b == NULL || b->studio == NULL) return 0U;
    return umber_studio_inspector_parts(b->studio);
}

bool mzt_studio_bridge_needs_recording(const mzt_studio_bridge *b) {
    if (b == NULL) return false;
    return b->active || mzt_studio_bridge_inspector_parts(b) != 0U;
}

void mzt_studio_bridge_set_overlay_target(mzt_studio_bridge *b, const umber_target *target) {
    if (b == NULL) return;
    b->overlay_target = target;
    if (b->studio != NULL) {
        umber_studio_set_overlay_target(b->studio, target);
    }
}

void mzt_studio_bridge_set_glass_tier(mzt_studio_bridge *b, mzt_renderer *rnd,
                                      umber_glass tier, bool explicit_fallback) {
    if (b == NULL) return;
    b->glass_tier = tier;
    b->glass_explicit_fallback = explicit_fallback;
    if (b->studio != NULL) {
        umber_studio_set_glass_tier(b->studio, tier, explicit_fallback ? 1 : 0);
    }
    if (rnd != NULL) {
        mzt_renderer_set_glass_mode(rnd, tier);
    }
}

void mzt_studio_bridge_compute_layout(mzt_studio_bridge *b, int win_w, int win_h, umber_studio_layout *out_layout) {
    float ww = (float)(win_w > 1 ? win_w : 1);
    float wh = (float)(win_h > 1 ? win_h : 1);
    umber_studio_layout lay;
    memset(&lay, 0, sizeof(lay));
    lay.window_w = ww;
    lay.window_h = wh;
    lay.canvas_rect = (umber_rect){0.0f, 0.0f, ww, wh};
    if (b != NULL && b->active) {
        float rw = 0.0f, rh = 0.0f;
        preset_dims_for_id(b->frame_id, &rw, &rh);
        (void)umber_studio_compute_layout(rw, rh, b->dock, b->float_x, b->float_y, ww, wh, &lay);
        if (b->compact && !b->popout_open && !lay.is_framed && lay.panel_rect.w > 316.0f) {
            float compact_w = 316.0f;
            float margin = 12.0f;
            lay.panel_rect.w = compact_w;
            if (b->dock == UMBER_STUDIO_DOCK_RIGHT) {
                lay.panel_rect.x = fmaxf(margin, ww - compact_w - margin);
            } else if (b->dock == UMBER_STUDIO_DOCK_FLOAT &&
                       lay.panel_rect.x + compact_w > ww - margin) {
                lay.panel_rect.x = fmaxf(margin, ww - compact_w - margin);
            }
        }
        b->layout = lay;
        b->last_win_w = win_w;
        b->last_win_h = win_h;
    } else if (b != NULL) {
        b->layout = lay;
        b->last_win_w = win_w;
        b->last_win_h = win_h;
    }
    if (out_layout != NULL) {
        *out_layout = lay;
    }
}

umber_rect mzt_studio_bridge_canvas_rect(const mzt_studio_bridge *b, int win_w, int win_h) {
    if (b != NULL && b->active && b->layout.canvas_rect.w > 0.0f && b->layout.canvas_rect.h > 0.0f) {
        return b->layout.canvas_rect;
    }
    return (umber_rect){0.0f, 0.0f, (float)(win_w > 1 ? win_w : 1), (float)(win_h > 1 ? win_h : 1)};
}

/* ==================== Syncing App State -> libumber_studio ==================== */

static void sync_layout_boxes(mzt_studio_bridge *b, const mzt_ui *ui, int win_w, int win_h) {
    if (b == NULL || b->studio == NULL || ui == NULL) return;
    if (!b->boxes_on) {
        if (b->last_boxes_seq != 0ULL) {
            umber_studio_set_layout_boxes(b->studio, NULL, 0);
            b->last_boxes_seq = 0ULL;
        }
        return;
    }
    const gishur_frame *gf = mzt_ui_gishur_frame(ui);
    if (gf == NULL || gf->boxes == NULL || gf->ids == NULL || gf->node_count == 0U) return;

    mzt_view v = mzt_ui_get_view(ui);
    if (gf->sequence == b->last_boxes_seq && v == b->last_boxes_view &&
        win_w == b->last_boxes_w && win_h == b->last_boxes_h) {
        return;
    }

    int cap = (int)(gf->node_count < (uint32_t)UMBER_STUDIO_MAX_BOXES ? gf->node_count : (uint32_t)UMBER_STUDIO_MAX_BOXES);
    umber_studio_layout_box *boxes = (umber_studio_layout_box *)calloc((size_t)cap, sizeof(*boxes));
    if (boxes == NULL) return;

    int count = 0;
    for (uint32_t i = 0U; i < gf->node_count && count < cap; ++i) {
        const gishur_box *gb = &gf->boxes[i];
        if (gb->width < 2.0f || gb->height < 2.0f) continue;
        uint64_t pid = 0ULL;
        float best_area = 1e30f;
        for (int j = (int)i - 1; j >= 0; --j) {
            const gishur_box *pb = &gf->boxes[j];
            if (pb->width < 2.0f || pb->height < 2.0f) continue;
            if (pb->x <= gb->x + 0.5f && pb->y <= gb->y + 0.5f &&
                pb->x + pb->width >= gb->x + gb->width - 0.5f &&
                pb->y + pb->height >= gb->y + gb->height - 0.5f) {
                float area = pb->width * pb->height;
                if (area < best_area) {
                    best_area = area;
                    pid = gf->ids[j].value;
                }
            }
        }
        boxes[count].id = gf->ids[i].value;
        boxes[count].parent_id = pid;
        boxes[count].box = (umber_rect){gb->x, gb->y, gb->width, gb->height};
        boxes[count].fill_rgb = 0U;
        boxes[count].edge_rgb = 0U;
        count++;
    }

    umber_studio_set_layout_boxes(b->studio, boxes, count);
    free(boxes);

    b->last_boxes_seq = gf->sequence;
    b->last_boxes_view = v;
    b->last_boxes_w = win_w;
    b->last_boxes_h = win_h;
}

static void sync_tab_element(mzt_studio_bridge *b, const mzt_ui *ui) {
    static const char *const VIEW_VALS[8] = {
        "queue", "library", "playlists", "search", "files", "history", "extensions", "diagnostics",
    };
    static const char *const VIEW_LABELS[8] = {
        "Queue", "Library", "Playlists", "Search", "Files", "History", "Extensions", "Diag",
    };
    int view_active[8] = {0};
    mzt_view cur_v = mzt_ui_get_view(ui);
    if ((int)cur_v >= 0 && (int)cur_v < 8) view_active[(int)cur_v] = 1;

    uint64_t nid = b->selected_node_id != 0ULL ? b->selected_node_id : 1ULL;
    gishur_box nb = {0};
    if (!mzt_ui_find_node_box(ui, nid, &nb)) {
        nid = 1ULL;
        (void)mzt_ui_find_node_box(ui, nid, &nb);
    }

    uint64_t chain[UMBER_STUDIO_MAX_CRUMBS];
    int nchain = mzt_ui_node_ancestry(ui, nid, chain, UMBER_STUDIO_MAX_CRUMBS);
    char crumb_bufs[UMBER_STUDIO_MAX_CRUMBS][64];
    const char *crumb_ptrs[UMBER_STUDIO_MAX_CRUMBS];
    b->crumb_count = nchain;
    for (int i = 0; i < nchain; ++i) {
        b->crumb_ids[i] = chain[i];
        (void)mzt_ui_node_label(chain[i], crumb_bufs[i], sizeof(crumb_bufs[i]));
        crumb_ptrs[i] = crumb_bufs[i];
    }
    b->tree_stamp++;
    umber_studio_set_selection_tree(b->studio, b->tree_stamp, nchain, crumb_ptrs, 0, NULL, NULL, NULL);

    const gishur_frame *gf = mzt_ui_gishur_frame(ui);
    int total_nodes = gf != NULL ? (int)gf->node_count : 0;
    char scope_buf[96];
    snprintf(scope_buf, sizeof(scope_buf), "%s · %s",
             mzt_view_label(cur_v), mzt_theme_label(mzt_ui_get_theme(ui)));
    umber_studio_set_scope(b->studio, scope_buf, "gishur nodes", total_nodes, 0, NULL, NULL, NULL);

    char nlabel[64] = "root";
    (void)mzt_ui_node_label(nid, nlabel, sizeof(nlabel));
    char summary[192];
    snprintf(summary, sizeof(summary),
             "Click any element in the Muzaiten canvas to inspect its gishur node bounds, ancestry breadcrumbs, and layout attributes.");

    umber_studio_item_desc items[3];
    memset(items, 0, sizeof(items));

    items[0].handle = H_ELEM_VIEW;
    items[0].label = "Active View";
    items[0].subtitle = "Switch live Muzaiten Classic workspace view";
    items[0].group = "Workspace";
    items[0].value = mzt_view_name(cur_v);
    items[0].summary = "Changes the live gishur workspace tree immediately.";
    items[0].widget_kind = UMBER_STUDIO_W_CHOICE;
    items[0].choice_count = 8;
    items[0].choice_values = VIEW_VALS;
    items[0].choice_labels = VIEW_LABELS;
    items[0].choice_active = view_active;

    bool iso_on = (b->isolate != NULL && umber_studio_isolate_active(b->isolate) != 0);
    items[1].handle = H_ELEM_ISOLATE;
    items[1].label = "Isolate Workbench";
    items[1].subtitle = "8 backdrops, 1x-3x zoom, pan & pass telemetry (Ctrl+Shift+I)";
    items[1].group = "Workspace";
    items[1].value = iso_on ? "true" : "false";
    items[1].summary = "Opens the component isolation stage over the canvas with 8 procedural backdrops and live zoom/pan.";
    items[1].widget_kind = UMBER_STUDIO_W_TOGGLE;

    items[2].handle = H_ELEM_NOTICE;
    items[2].label = nlabel;
    items[2].subtitle = "Selected gishur layout node";
    items[2].group = "Selection";
    items[2].value = "gishur";
    items[2].summary = summary;
    items[2].disabled_reason = summary;
    items[2].widget_kind = UMBER_STUDIO_W_NOTICE;

    (void)umber_studio_set_items(b->studio, items, 3);

    const char *keys[11] = {"id", "label", "x", "y", "w", "h", "view", "theme", "preset", "isolate", "compact"};
    char vals_buf[11][64];
    const char *vals[11];
    snprintf(vals_buf[0], sizeof(vals_buf[0]), "%llu", (unsigned long long)nid);
    snprintf(vals_buf[1], sizeof(vals_buf[1]), "%s", nlabel);
    snprintf(vals_buf[2], sizeof(vals_buf[2]), "%.1f px", (double)nb.x);
    snprintf(vals_buf[3], sizeof(vals_buf[3]), "%.1f px", (double)nb.y);
    snprintf(vals_buf[4], sizeof(vals_buf[4]), "%.1f px", (double)nb.width);
    snprintf(vals_buf[5], sizeof(vals_buf[5]), "%.1f px", (double)nb.height);
    snprintf(vals_buf[6], sizeof(vals_buf[6]), "%s", mzt_view_label(cur_v));
    snprintf(vals_buf[7], sizeof(vals_buf[7]), "%s", mzt_theme_label(mzt_ui_get_theme(ui)));
    const mzt_layout_config *lay = mzt_ui_get_layout(ui);
    snprintf(vals_buf[8], sizeof(vals_buf[8]), "%s", lay != NULL ? mzt_preset_label(lay->preset) : "Classic");
    if (iso_on) {
        snprintf(vals_buf[9], sizeof(vals_buf[9]), "%s (%dx)",
                 umber_studio_backdrop_label(umber_studio_isolate_backdrop(b->isolate)),
                 (int)lroundf(umber_studio_isolate_zoom_scale(b->isolate)));
    } else {
        snprintf(vals_buf[9], sizeof(vals_buf[9]), "off");
    }
    snprintf(vals_buf[10], sizeof(vals_buf[10]), "%s", b->compact ? "on" : "off");
    for (int i = 0; i < 11; ++i) vals[i] = vals_buf[i];
    umber_studio_set_box_attrs(b->studio, 11, keys, vals);
}

typedef struct mzt_theme_tab_storage {
    char hex_bufs[MZT_TCOL_COUNT][16];
    char skin_names[UMBER_STUDIO_MAX_CHOICES][64];
    const char *skin_ptrs[UMBER_STUDIO_MAX_CHOICES];
    int skin_active[UMBER_STUDIO_MAX_CHOICES];
    int skin_count;
    int theme_active[3];
    char token_bufs[MZT_SKIN_TOKEN_COUNT][24];
    umber_studio_item_desc items[16];
    int item_count;
} mzt_theme_tab_storage;

static void build_theme_tab_items(const mzt_studio_bridge *b, const mzt_ui *ui, mzt_theme_tab_storage *s) {
    memset(s, 0, sizeof(*s));

    static const char *const THEME_VALS[3] = {"system", "light", "dark"};
    static const char *const THEME_LABELS[3] = {"System (Follow OS)", "Light", "Dark"};
    s->theme_active[0] = (mzt_ui_get_theme(ui) == MZT_THEME_SYSTEM) ? 1 : 0;
    s->theme_active[1] = (mzt_ui_get_theme(ui) == MZT_THEME_LIGHT) ? 1 : 0;
    s->theme_active[2] = (mzt_ui_get_theme(ui) == MZT_THEME_DARK) ? 1 : 0;

    const mzt_layout_config *lay = mzt_ui_get_layout(ui);
    const mzt_skin *sk = mzt_ui_get_skin(ui);
    const char *cur_skin = (sk != NULL && sk->name[0] != '\0')
        ? sk->name
        : ((lay != NULL && lay->skin_name[0] != '\0') ? lay->skin_name : "classic");

    size_t nskins = mzt_ui_list_skins(ui, s->skin_names, (size_t)UMBER_STUDIO_MAX_CHOICES);
    if (nskins == 0U) {
        snprintf(s->skin_names[0], sizeof(s->skin_names[0]), "classic");
        nskins = 1U;
    }
    s->skin_count = (int)nskins;
    for (int i = 0; i < s->skin_count; ++i) {
        s->skin_ptrs[i] = s->skin_names[i];
        s->skin_active[i] = (strcasecmp(s->skin_names[i], cur_skin) == 0) ? 1 : 0;
    }

    uint32_t cols[MZT_TCOL_COUNT];
    uint32_t light_cols[MZT_TCOL_COUNT];
    uint32_t dark_cols[MZT_TCOL_COUNT];
    for (int i = 0; i < (int)MZT_TCOL_COUNT; ++i) {
        cols[i] = mzt_ui_get_theme_color(ui, (mzt_theme_color_slot)i);
        light_cols[i] = mzt_ui_get_theme_color_for_mode(ui, (mzt_theme_color_slot)i, false);
        dark_cols[i] = mzt_ui_get_theme_color_for_mode(ui, (mzt_theme_color_slot)i, true);
        umber_studio_format_hex_rgba(cols[i], 0, s->hex_bufs[i], sizeof(s->hex_bufs[i]));
    }

    int n = 0;
    s->items[n].handle = H_THEME_MODE;
    s->items[n].label = "Color Theme";
    s->items[n].subtitle = "Follow OS desktop preference or lock Light / Dark";
    s->items[n].group = "Appearance";
    s->items[n].value = mzt_theme_name(mzt_ui_get_theme(ui));
    s->items[n].summary = "Switches Muzaiten Classic between System (Follow OS), Adwaita Light, and KvLibadwaitaDark.";
    s->items[n].widget_kind = UMBER_STUDIO_W_CHOICE;
    s->items[n].choice_count = 3;
    s->items[n].choice_values = THEME_VALS;
    s->items[n].choice_labels = THEME_LABELS;
    s->items[n].choice_active = s->theme_active;
    n++;

    s->items[n].handle = H_THEME_SKIN;
    s->items[n].label = "Active Skin";
    s->items[n].subtitle = "Load .skin palette, radii, typography & metrics";
    s->items[n].group = "Appearance";
    s->items[n].value = cur_skin;
    s->items[n].summary = "Switches active Mahaf-style .skin file from <config>/skins. Save writes changes back to disk.";
    s->items[n].widget_kind = UMBER_STUDIO_W_CHOICE;
    s->items[n].choice_count = s->skin_count;
    s->items[n].choice_values = s->skin_ptrs;
    s->items[n].choice_labels = s->skin_ptrs;
    s->items[n].choice_active = s->skin_active;
    n++;

    static const struct {
        uint64_t handle;
        mzt_theme_color_slot slot;
        const char *label;
        const char *subtitle;
        const char *group;
    } cspecs[5] = {
        {H_THEME_ACCENT,    MZT_TCOL_ACCENT,          "Accent Colour",   "Primary Adwaita accent (#3584e4)",        "Palette"},
        {H_THEME_CHROME,    MZT_TCOL_WINDOW_BASE,     "Chrome Surface",  "Menu, player, navigation & sidebar fill", "Palette"},
        {H_THEME_SURFACE,   MZT_TCOL_SURFACE_CONTENT, "Content Surface", "Track table & list viewport background",  "Palette"},
        {H_THEME_SELECTION, MZT_TCOL_ROW_SELECTED,    "Selection Tint",  "Selected track row & album tile highlight", "Palette"},
        {H_THEME_SEEK,      MZT_TCOL_SEEK_FILL,       "Seek Fill",       "Playback timeline progress bar fill",     "Palette"},
    };

    for (int i = 0; i < 5; ++i) {
        s->items[n].handle = cspecs[i].handle;
        s->items[n].label = cspecs[i].label;
        s->items[n].subtitle = cspecs[i].subtitle;
        s->items[n].group = cspecs[i].group;
        s->items[n].value = s->hex_bufs[cspecs[i].slot];
        s->items[n].summary = "Live HSVA preview with dual Light/Dark swatches. Save persists to .skin; Reset restores default.";
        s->items[n].widget_kind = UMBER_STUDIO_W_COLOUR;
        s->items[n].has_resolved_colour = 1;
        s->items[n].resolved_colour = cols[cspecs[i].slot];
        s->items[n].has_resolved_light = 1;
        s->items[n].resolved_light = light_cols[cspecs[i].slot];
        s->items[n].has_resolved_dark = 1;
        s->items[n].resolved_dark = dark_cols[cspecs[i].slot];
        if (mzt_ui_has_theme_color_override(ui, cspecs[i].slot)) {
            s->items[n].flags |= UMBER_STUDIO_ITEM_MODIFIED;
        }
        if (b != NULL && b->colour_bypassed[cspecs[i].slot]) {
            s->items[n].flags |= UMBER_STUDIO_ITEM_BYPASSED;
        }
        n++;
    }

    for (int i = 0; i < MZT_SKIN_TOKEN_COUNT; ++i) {
        const mzt_skin_token_spec *sp = &MZT_SKIN_TOKENS[i];
        float cur_val = (sk != NULL) ? read_skin_token_val(sk, sp->handle) : sp->def_val;
        format_skin_token_val(sp, cur_val, s->token_bufs[i], sizeof(s->token_bufs[i]));
        s->items[n].handle = sp->handle;
        s->items[n].label = sp->label;
        s->items[n].subtitle = sp->subtitle;
        s->items[n].group = sp->group;
        s->items[n].value = s->token_bufs[i];
        s->items[n].summary = "Live .skin metric token. Drag or type exact value; Save persists to .skin; Reset restores default.";
        s->items[n].widget_kind = UMBER_STUDIO_W_SLIDER;
        s->items[n].slider_format = sp->fmt;
        s->items[n].min_val = sp->min_val;
        s->items[n].max_val = sp->max_val;
        s->items[n].step = sp->step;
        s->items[n].default_val = sp->def_val;
        if (fabsf(cur_val - sp->def_val) > 0.05f) {
            s->items[n].flags |= UMBER_STUDIO_ITEM_MODIFIED;
        }
        n++;
    }

    s->items[n].handle = H_THEME_STATUS_BAR;
    s->items[n].label = "Status Bar";
    s->items[n].subtitle = "Show bottom runtime/backend status strip";
    s->items[n].group = "Chrome";
    s->items[n].value = (lay != NULL && lay->show_status_bar) ? "true" : "false";
    s->items[n].summary = "Toggles the 24 px bottom status strip showing connection, track counts, and backend.";
    s->items[n].widget_kind = UMBER_STUDIO_W_TOGGLE;
    n++;

    s->item_count = n;
}

static void sync_tab_theme(mzt_studio_bridge *b, const mzt_ui *ui) {
    umber_studio_set_selection_tree(b->studio, b->tree_stamp, 0, NULL, 0, NULL, NULL, NULL);
    umber_studio_set_scope(b->studio, "", "", 0, 0, NULL, NULL, NULL);
    umber_studio_set_box_attrs(b->studio, 0, NULL, NULL);

    mzt_theme_tab_storage ts;
    build_theme_tab_items(b, ui, &ts);
    (void)umber_studio_set_items(b->studio, ts.items, ts.item_count);
}

bool mzt_studio_bridge_audit_theme(const mzt_studio_bridge *b, const mzt_ui *ui,
                                   mzt_studio_theme_audit *out) {
    if (out != NULL) memset(out, 0, sizeof(*out));
    if (ui == NULL || out == NULL) return false;
    mzt_theme_tab_storage ts;
    build_theme_tab_items(b, ui, &ts);
    out->total_items = ts.item_count;
    for (int i = 0; i < ts.item_count; ++i) {
        const umber_studio_item_desc *it = &ts.items[i];
        if (it->widget_kind == UMBER_STUDIO_W_COLOUR &&
            it->has_resolved_light && it->has_resolved_dark) {
            out->dual_swatch_count++;
        }
        if (it->handle == H_THEME_MODE) {
            for (int c = 0; c < it->choice_count; ++c) {
                if (it->choice_values[c] != NULL && strcmp(it->choice_values[c], "system") == 0) {
                    out->has_system_mode = true;
                    if (it->choice_labels[c] != NULL &&
                        strstr(it->choice_labels[c], "Follow OS") != NULL) {
                        out->system_has_follow_os_label = true;
                    }
                }
            }
        }
        if (find_skin_token_spec(it->handle) != NULL) {
            out->skin_token_count++;
        }
    }
    return true;
}

static void sync_tab_layout(mzt_studio_bridge *b, const mzt_ui *ui) {
    umber_studio_set_selection_tree(b->studio, b->tree_stamp, 0, NULL, 0, NULL, NULL, NULL);
    umber_studio_set_scope(b->studio, "", "", 0, 0, NULL, NULL, NULL);
    umber_studio_set_box_attrs(b->studio, 0, NULL, NULL);

    const mzt_layout_config *lay = mzt_ui_get_layout(ui);
    if (lay == NULL) return;

    static const char *const PRESET_VALS[3] = {"classic", "queue-focus", "compact"};
    static const char *const PRESET_LABELS[3] = {"Classic", "Queue Focus", "Compact"};
    int preset_active[3] = {
        lay->preset == MZT_PRESET_CLASSIC ? 1 : 0,
        lay->preset == MZT_PRESET_QUEUE_FOCUS ? 1 : 0,
        lay->preset == MZT_PRESET_COMPACT ? 1 : 0,
    };

    char artist_w_buf[24];
    char right_w_buf[24];
    snprintf(artist_w_buf, sizeof(artist_w_buf), "%d", (int)lroundf(lay->artist_sidebar_width));
    snprintf(right_w_buf, sizeof(right_w_buf), "%d", (int)lroundf(lay->right_sidebar_width));

    umber_studio_item_desc items[12];
    memset(items, 0, sizeof(items));

    items[0].handle = H_LAY_PRESET;
    items[0].label = "Layout Preset";
    items[0].subtitle = "Declarative workspace configuration";
    items[0].group = "Preset";
    items[0].value = mzt_preset_name(lay->preset);
    items[0].summary = "Applies Classic 3-pane, Queue Focus, or Compact layout preset immediately.";
    items[0].widget_kind = UMBER_STUDIO_W_CHOICE;
    items[0].choice_count = 3;
    items[0].choice_values = PRESET_VALS;
    items[0].choice_labels = PRESET_LABELS;
    items[0].choice_active = preset_active;

    items[1].handle = H_LAY_ARTIST_W;
    items[1].label = "Artist Sidebar Width";
    items[1].subtitle = "Left Artist/Album facet column width (px)";
    items[1].group = "Sizing";
    items[1].value = artist_w_buf;
    items[1].summary = "Drag live at 60 fps or click readout to type an exact pixel width.";
    items[1].widget_kind = UMBER_STUDIO_W_SLIDER;
    items[1].slider_format = UMBER_STUDIO_FMT_INT;
    items[1].min_val = 160.0f;
    items[1].max_val = 320.0f;
    items[1].step = 2.0f;
    items[1].default_val = 198.0f;
    if (fabsf(lay->artist_sidebar_width - 198.0f) > 0.5f) {
        items[1].flags |= UMBER_STUDIO_ITEM_MODIFIED;
    }

    items[2].handle = H_LAY_RIGHT_W;
    items[2].label = "Right Sidebar Width";
    items[2].subtitle = "Right Queue / Track Info / Cover Art width (px)";
    items[2].group = "Sizing";
    items[2].value = right_w_buf;
    items[2].summary = "Adjusts the right sidebar width live; Save persists to layout JSON.";
    items[2].widget_kind = UMBER_STUDIO_W_SLIDER;
    items[2].slider_format = UMBER_STUDIO_FMT_INT;
    items[2].min_val = 220.0f;
    items[2].max_val = 420.0f;
    items[2].step = 2.0f;
    items[2].default_val = 294.0f;
    if (fabsf(lay->right_sidebar_width - 294.0f) > 0.5f) {
        items[2].flags |= UMBER_STUDIO_ITEM_MODIFIED;
    }

    const struct {
        uint64_t handle;
        const char *label;
        const char *subtitle;
        const char *group;
        bool val;
    } tspecs[9] = {
        {H_LAY_MENU_BAR,   "Menu Bar",          "Top 10-menu application strip",       "Panes",   lay->show_menu_bar},
        {H_LAY_NAV_BAR,    "Navigation Bar",    "Workspace view tab strip",            "Panes",   lay->show_nav_bar},
        {H_LAY_ARTIST_SB,  "Artist Sidebar",    "Left library artist facet list",      "Panes",   lay->show_artist_sidebar},
        {H_LAY_ALBUM_GRID, "Album Grid",        "Center album cover art grid",         "Panes",   lay->show_album_grid},
        {H_LAY_RIGHT_SB,   "Right Sidebar",     "Right queue, metadata & album art",   "Panes",   lay->show_right_sidebar},
        {H_LAY_STATUS_BAR, "Status Bar",        "Bottom status & backend telemetry",   "Panes",   lay->show_status_bar},
        {H_LAY_PB_BOTTOM,  "Player Bar Bottom", "Dock transport bar at window bottom", "Panes",   lay->player_bar_bottom},
        {H_LAY_COL_ALBUM,  "Album Column",      "Show Album column in track tables",   "Columns", lay->col_album},
        {H_LAY_COL_RATING, "Rating Column",     "Show 5-star half-step Rating column", "Columns", lay->col_rating},
    };

    for (int i = 0; i < 9; ++i) {
        int idx = 3 + i;
        items[idx].handle = tspecs[i].handle;
        items[idx].label = tspecs[i].label;
        items[idx].subtitle = tspecs[i].subtitle;
        items[idx].group = tspecs[i].group;
        items[idx].value = tspecs[i].val ? "true" : "false";
        items[idx].summary = "Live declarative mzt_layout_config toggle. Use Save to persist JSON.";
        items[idx].widget_kind = UMBER_STUDIO_W_TOGGLE;
    }

    (void)umber_studio_set_items(b->studio, items, 12);
}

static void sync_tab_inspector(mzt_studio_bridge *b, const mzt_renderer *rnd) {
    umber_studio_set_selection_tree(b->studio, b->tree_stamp, 0, NULL, 0, NULL, NULL, NULL);
    umber_studio_set_scope(b->studio, "", "", 0, 0, NULL, NULL, NULL);

    uint32_t parts = umber_studio_inspector_parts(b->studio);
    umber_inspector_heat hm = umber_studio_inspector_heat_mode(b->studio);
    b->inspector_parts = parts;
    b->inspector_heat = hm;

    static const char *const GLASS_VALS[3] = {"full", "reduced", "fallback"};
    static const char *const GLASS_LABELS[3] = {"Full", "Reduced", "Fallback"};
    int glass_active[3] = {
        b->glass_tier == UMBER_GLASS_FULL ? 1 : 0,
        b->glass_tier == UMBER_GLASS_REDUCED ? 1 : 0,
        b->glass_tier == UMBER_GLASS_FALLBACK ? 1 : 0,
    };

    static const char *const HEAT_VALS[2] = {"cpu", "gpu"};
    static const char *const HEAT_LABELS[2] = {"CPU", "GPU"};
    int heat_active[2] = {
        hm == UMBER_HEAT_CPU ? 1 : 0,
        hm == UMBER_HEAT_GPU ? 1 : 0,
    };

    const char *glass_str = (b->glass_tier == UMBER_GLASS_FALLBACK) ? "fallback"
                          : (b->glass_tier == UMBER_GLASS_REDUCED ? "reduced" : "full");
    bool gov_on = rnd != NULL && mzt_renderer_governor_enabled(rnd);

    umber_studio_item_desc items[10];
    memset(items, 0, sizeof(items));

    items[0].handle = H_INSP_CAPTURE;
    items[0].label = "Capture .umbf";
    items[0].subtitle = "Self-contained Umber UMBF v4 frame + fonts + images";
    items[0].group = "Capture";
    items[0].value = "v4";
    items[0].summary = "Writes the active frame, semantic gishur element names, and resident icon/cover textures to a standalone .umbf archive for offline autopsy.";
    items[0].disabled_reason = "Snapshot the current Muzaiten frame as a self-contained UMBF v4 capture for autopsy inspection.";
    items[0].notice_action_label = "Capture .umbf";
    items[0].notice_action_value = "capture_umbf";
    items[0].widget_kind = UMBER_STUDIO_W_NOTICE;

    items[1].handle = H_INSP_GLASS;
    items[1].label = "Glass Quality Tier";
    items[1].subtitle = "Umber backdrop refraction / blur tier";
    items[1].group = "Renderer";
    items[1].value = glass_str;
    items[1].summary = "Controls ush_host_set_glass_mode() and Studio live-glass bypass telemetry.";
    items[1].widget_kind = UMBER_STUDIO_W_CHOICE;
    items[1].choice_count = 3;
    items[1].choice_values = GLASS_VALS;
    items[1].choice_labels = GLASS_LABELS;
    items[1].choice_active = glass_active;

    items[2].handle = H_INSP_GOVERNOR;
    items[2].label = "Adaptive Glass Governor";
    items[2].subtitle = "Opt-in frame-timing glass tier demotion (off by default)";
    items[2].group = "Renderer";
    items[2].value = gov_on ? "true" : "false";
    items[2].summary = "Enables or disables adaptive frame-budget glass tier scaling via ush_host_set_governor_enabled().";
    items[2].widget_kind = UMBER_STUDIO_W_TOGGLE;

    items[3].handle = H_INSP_HEAT_METRIC;
    items[3].label = "Heat Metric";
    items[3].subtitle = "Element heatmap attribution domain";
    items[3].group = "Inspector";
    items[3].value = hm == UMBER_HEAT_GPU ? "gpu" : "cpu";
    items[3].summary = "Switches umber_inspector heatmap between per-element CPU and GPU timings.";
    items[3].widget_kind = UMBER_STUDIO_W_CHOICE;
    items[3].choice_count = 2;
    items[3].choice_values = HEAT_VALS;
    items[3].choice_labels = HEAT_LABELS;
    items[3].choice_active = heat_active;

    items[4].handle = H_INSP_OKLCH_BOXES;
    items[4].label = "OKLCH Layout Boxes";
    items[4].subtitle = "Persistent 72-hue graph-colored gishur boxes (Ctrl+B)";
    items[4].group = "Overlays";
    items[4].value = b->boxes_on ? "true" : "false";
    items[4].widget_kind = UMBER_STUDIO_W_TOGGLE;

    const struct {
        uint64_t handle;
        const char *label;
        const char *subtitle;
        uint32_t bit;
    } layers[5] = {
        {H_INSP_BOXES,  "Inspector: Boxes",  "Umber element bounding boxes",    UMBER_INSPECT_BOXES},
        {H_INSP_HEAT,   "Inspector: Heat",   "Per-element CPU/GPU cost tint",   UMBER_INSPECT_HEAT},
        {H_INSP_LENSES, "Inspector: Lenses", "Glass backdrop & fallback audit", UMBER_INSPECT_LENSES},
        {H_INSP_TOTALS, "Inspector: Totals", "Frame draws, batches & timings",  UMBER_INSPECT_TOTALS},
        {H_INSP_EVENTS, "Inspector: Events", "Recovery & overflow indicators",  UMBER_INSPECT_EVENTS},
    };
    for (int i = 0; i < 5; ++i) {
        int idx = 5 + i;
        items[idx].handle = layers[i].handle;
        items[idx].label = layers[i].label;
        items[idx].subtitle = layers[i].subtitle;
        items[idx].group = "Overlays";
        items[idx].value = (parts & layers[i].bit) != 0U ? "true" : "false";
        items[idx].widget_kind = UMBER_STUDIO_W_TOGGLE;
    }

    (void)umber_studio_set_items(b->studio, items, 10);

    const mzt_render_timings *tm = rnd != NULL ? mzt_renderer_timings(rnd) : NULL;
    const char *keys[5] = {"backend", "frames", "last_draw", "glass_tier", "status"};
    char vals_buf[5][168];
    const char *vals[5];
    snprintf(vals_buf[0], sizeof(vals_buf[0]), "%s", rnd != NULL ? mzt_renderer_badge(rnd) : "CPU");
    snprintf(vals_buf[1], sizeof(vals_buf[1]), "%llu (vk %llu / cpu %llu)",
             tm != NULL ? (unsigned long long)tm->frames_presented : 0ULL,
             tm != NULL ? (unsigned long long)tm->vk_frames : 0ULL,
             tm != NULL ? (unsigned long long)tm->cpu_frames : 0ULL);
    snprintf(vals_buf[2], sizeof(vals_buf[2]), "%.2f ms", tm != NULL ? tm->last_draw_ms : 0.0);
    snprintf(vals_buf[3], sizeof(vals_buf[3]), "%s (governor=%s)%s", glass_str,
             gov_on ? "on" : "off",
             umber_studio_live_glass_bypassed(b->studio) ? " [live-bypass]" : "");
    snprintf(vals_buf[4], sizeof(vals_buf[4]), "%s",
             b->diagnostic[0] != '\0' ? b->diagnostic : "ready");
    for (int i = 0; i < 5; ++i) vals[i] = vals_buf[i];
    umber_studio_set_box_attrs(b->studio, 5, keys, vals);
}

void mzt_studio_bridge_sync(mzt_studio_bridge *b, const mzt_ui *ui, const mzt_renderer *rnd,
                            int win_w, int win_h) {
    if (b == NULL || b->studio == NULL || ui == NULL) return;
    if (!b->has_baseline) {
        capture_snapshot(ui, &b->baseline);
        b->has_baseline = true;
    }

    float ts = 1.0f;
    if (rnd != NULL) {
        ush_geometry_snapshot gsnap = mzt_renderer_geometry(rnd);
        if (isfinite(gsnap.text_scale) && gsnap.text_scale > 0.0f) {
            ts = gsnap.text_scale;
        }
    }
    b->scale_x = ts;
    b->scale_y = ts;

    umber_studio_layout lay;
    mzt_studio_bridge_compute_layout(b, win_w, win_h, &lay);

    char elem_label[64] = "root";
    (void)mzt_ui_node_label(b->selected_node_id != 0ULL ? b->selected_node_id : 1ULL,
                            elem_label, sizeof(elem_label));

    int in_win_panel = b->popout_open ? 0 : 1;
    umber_studio_set_frame(b->studio,
                           b->active ? 1 : 0,
                           in_win_panel,
                           lay.is_framed,
                           lay.canvas_rect,
                           lay.panel_rect,
                           b->frame_id,
                           b->dock,
                           b->dirty_count,
                           b->comparing ? 1 : 0,
                           b->info_open ? 1 : 0,
                           0,
                           b->popout_open ? 1 : 0,
                           b->active_tab,
                           elem_label,
                           b->diagnostic);
    umber_studio_set_toggles(b->studio, b->boxes_on ? 1 : 0, b->help_open ? 1 : 0);
    umber_studio_set_clock_and_density(b->studio, (uint64_t)mzt_now_ms(), ts);
    umber_studio_set_surface_scale(b->studio, 0, ts, ts);

    if (b->active) {
        int tidx = tab_index_from_id(b->active_tab);
        if (tidx == 0) {
            sync_tab_element(b, ui);
        } else if (tidx == 1) {
            sync_tab_theme(b, ui);
        } else if (tidx == 2) {
            sync_tab_layout(b, ui);
        } else {
            sync_tab_inspector(b, rnd);
        }
        umber_studio_set_selected(b->studio, b->tab_selected[tidx]);
        sync_layout_boxes(b, ui, win_w, win_h);
        if (b->isolate != NULL && umber_studio_isolate_active(b->isolate) && rnd != NULL) {
            b->isolate_has_rec = mzt_renderer_last_record(rnd, &b->isolate_last_rec);
        } else {
            b->isolate_has_rec = false;
        }
    }

    if (mzt_ui_surface_is_sensitive(ui)) {
        clear_pending_pin_shot(b);
        b->pins_visible = false;
        b->swallow_app_mouse_up = false;
        if (b->pins != NULL) {
            umber_studio_pins_set_armed(b->pins, 0);
            (void)umber_studio_pins_set_open(b->pins, -1);
            umber_studio_pins_focus_lost(b->pins);
        }
        return;
    }
    if (b->pin_refusal_is_sensitive) {
        clear_pin_refusal(b);
    }

    if (b->pins != NULL &&
        (umber_studio_pins_armed(b->pins) != 0 || umber_studio_pins_open_index(b->pins) >= 0)) {
        b->pins_visible = true;
    }

    if (pins_effective_visible(b)) {
        int cw = (int)lroundf(lay.canvas_rect.w > 1.0f ? lay.canvas_rect.w : (float)win_w);
        int ch = (int)lroundf(lay.canvas_rect.h > 1.0f ? lay.canvas_rect.h : (float)win_h);
        mzt_studio_bridge_resolve_pins(b, ui, cw, ch);
    }
}

/* ==================== Action Queue Drain ==================== */

static void stop_comparing(mzt_studio_bridge *b, mzt_ui *ui) {
    if (!b->comparing) return;
    b->comparing = false;
    mzt_ui_set_theme_compare_base(ui, false);
    if (b->has_compare_saved) restore_snapshot(ui, &b->compare_saved);
}

static bool parse_bool_val(const char *val) {
    return val != NULL &&
           (strcmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcmp(val, "on") == 0);
}

static mzt_theme_color_slot theme_slot_for_handle(uint64_t handle) {
    switch (handle) {
    case H_THEME_ACCENT:    return MZT_TCOL_ACCENT;
    case H_THEME_CHROME:    return MZT_TCOL_WINDOW_BASE;
    case H_THEME_SURFACE:   return MZT_TCOL_SURFACE_CONTENT;
    case H_THEME_SELECTION: return MZT_TCOL_ROW_SELECTED;
    case H_THEME_SEEK:      return MZT_TCOL_SEEK_FILL;
    default:                return MZT_TCOL_COUNT;
    }
}

static void capture_studio_umbf(mzt_studio_bridge *b, const mzt_ui *ui,
                                mzt_renderer *rnd, const umber_frame *frame) {
    if (ui != NULL && mzt_ui_surface_is_sensitive(ui)) {
        if (b != NULL) {
            snprintf(b->diagnostic, sizeof(b->diagnostic), "UMBF capture refused on sensitive surface");
            set_pin_refusal(b, MZT_PIN_REFUSAL_CAPTURE);
        }
        return;
    }
    if (b == NULL || rnd == NULL || frame == NULL || frame->commands == NULL || frame->count == 0U) {
        if (b != NULL) snprintf(b->diagnostic, sizeof(b->diagnostic), "UMBF capture unavailable (no frame)");
        return;
    }
    char path[PATH_MAX];
    b->umbf_capture_seq++;
    mzt_paths_studio_capture_file(&b->paths, b->umbf_capture_seq, path, sizeof(path));
    char why[160] = "";
    if (mzt_renderer_save_umbf(rnd, frame, ui, path, why, sizeof(why))) {
        snprintf(b->diagnostic, sizeof(b->diagnostic), "Captured studio-capture-%03u.umbf", b->umbf_capture_seq);
    } else {
        snprintf(b->diagnostic, sizeof(b->diagnostic), "UMBF failed: %.120s", why);
    }
}

static uint64_t flash_node_for_theme_slot(mzt_theme_color_slot slot) {
    switch (slot) {
    case MZT_TCOL_ACCENT:          return 43ULL;  /* ID_BTN_PLAY */
    case MZT_TCOL_WINDOW_BASE:     return 40ULL;  /* ID_PLAYER_BAR */
    case MZT_TCOL_SURFACE_CONTENT: return 330ULL; /* ID_TABLE_PANE */
    case MZT_TCOL_ROW_SELECTED:    return 330ULL; /* ID_TABLE_PANE */
    case MZT_TCOL_SEEK_FILL:       return 40ULL;  /* ID_PLAYER_BAR */
    default:                       return 1ULL;
    }
}

static uint64_t node_id_for_isolate_kind(const char *kind) {
    if (kind == NULL || kind[0] == '\0') return 0ULL;
    if (strcasecmp(kind, "player-bar") == 0 || strcasecmp(kind, "player") == 0) return 40ULL;
    if (strcasecmp(kind, "nav-bar") == 0 || strcasecmp(kind, "nav") == 0) return 80ULL;
    if (strcasecmp(kind, "menu-bar") == 0 || strcasecmp(kind, "menu") == 0) return 10ULL;
    if (strcasecmp(kind, "album-grid") == 0 || strcasecmp(kind, "albums") == 0) return 211ULL;
    if (strcasecmp(kind, "track-table") == 0 || strcasecmp(kind, "tracks") == 0) return 330ULL;
    if (strcasecmp(kind, "right-sidebar") == 0) return 420ULL;
    if (strcasecmp(kind, "play-btn") == 0 || strcasecmp(kind, "play") == 0) return 43ULL;
    return 0ULL;
}

static int parse_iso_zoom(const umber_studio_action *act, int cur) {
    if (act->val[0] != '\0') {
        if (strcmp(act->val, "3x") == 0 || strcmp(act->val, "3") == 0) return UMBER_STUDIO_ZOOM_3X;
        if (strcmp(act->val, "2x") == 0 || strcmp(act->val, "2") == 0) return UMBER_STUDIO_ZOOM_2X;
        if (strcmp(act->val, "1x") == 0 || strcmp(act->val, "1") == 0) return UMBER_STUDIO_ZOOM_1X;
        if (strcmp(act->val, "next") == 0) return (cur + 1) % 3;
    }
    if (act->flag >= UMBER_STUDIO_ZOOM_1X && act->flag <= UMBER_STUDIO_ZOOM_3X) {
        return act->flag;
    }
    return (cur + 1) % 3;
}

static int parse_iso_state(const umber_studio_action *act, int cur) {
    static const char *const NAMES[6] = {"live", "rest", "hover", "pressed", "selected", "disabled"};
    if (act->val[0] != '\0') {
        for (int i = 0; i < 6; ++i) {
            if (strcasecmp(act->val, NAMES[i]) == 0) return i;
        }
    }
    if (act->flag >= 0 && act->flag <= UMBER_STUDIO_STATE_DISABLED) return act->flag;
    return (cur + 1) % 6;
}

static int parse_iso_appearance(const umber_studio_action *act, int cur) {
    if (act->val[0] != '\0') {
        if (strcasecmp(act->val, "light") == 0) return UMBER_STUDIO_APPEAR_LIGHT;
        if (strcasecmp(act->val, "dark") == 0) return UMBER_STUDIO_APPEAR_DARK;
        if (strcasecmp(act->val, "live") == 0) return UMBER_STUDIO_APPEAR_LIVE;
    }
    if (act->flag >= 0 && act->flag <= UMBER_STUDIO_APPEAR_DARK) return act->flag;
    return (cur + 1) % 3;
}

static int parse_iso_backdrop(const umber_studio_action *act, int cur) {
    if (act->val[0] != '\0') {
        if (strcasecmp(act->val, "next") == 0) return (cur + 1) % UMBER_STUDIO_BACKDROP_COUNT;
        if (strcasecmp(act->val, "prev") == 0) return (cur + UMBER_STUDIO_BACKDROP_COUNT - 1) % UMBER_STUDIO_BACKDROP_COUNT;
        int parsed = umber_studio_backdrop_from_name(act->val);
        if (parsed >= 0) return parsed;
    }
    if (act->flag >= 0 && act->flag < UMBER_STUDIO_BACKDROP_COUNT) {
        return act->flag;
    }
    return (cur + 1) % UMBER_STUDIO_BACKDROP_COUNT;
}

bool mzt_studio_bridge_apply_actions(mzt_studio_bridge *b, mzt_ui *ui, mzt_renderer *rnd,
                                     const umber_frame *last_frame, int win_w, int win_h) {
    if (b == NULL || b->studio == NULL || ui == NULL) return false;
    bool changed = false;
    umber_studio_action act;
    if (!umber_studio_value_gesture(b->studio)) b->drag_edited = false;

    while (umber_studio_poll_action(b->studio, &act) != UMBER_STUDIO_ACT_NONE) {
        changed = true;
        switch (act.kind) {
        case UMBER_STUDIO_ACT_SELECT_TAB:
            mzt_studio_bridge_set_tab(b, act.val[0] != '\0' ? act.val : act.sec);
            break;
        case UMBER_STUDIO_ACT_SELECT_ITEM: {
            int tidx = tab_index_from_id(b->active_tab);
            b->tab_selected[tidx] = act.item;
            break;
        }
        case UMBER_STUDIO_ACT_SET_FRAME:
            mzt_studio_bridge_set_frame_preset(b, act.val);
            b->last_boxes_seq = 0ULL;
            break;
        case UMBER_STUDIO_ACT_SET_DOCK:
            if (strcmp(act.val, "float") == 0) {
                b->dock = UMBER_STUDIO_DOCK_FLOAT;
                b->float_x = (float)strtod(act.sec, NULL);
                b->float_y = (float)strtod(act.name, NULL);
            } else if (strcmp(act.val, "left") == 0) {
                b->dock = UMBER_STUDIO_DOCK_LEFT;
            } else {
                b->dock = UMBER_STUDIO_DOCK_RIGHT;
            }
            break;
        case UMBER_STUDIO_ACT_TOGGLE_POPOUT: {
            bool want_open = (act.flag < 0) ? !b->popout_open : (act.flag != 0);
            if (!want_open) {
                close_popout_window(b);
                snprintf(b->diagnostic, sizeof(b->diagnostic), "Pop-out Studio closed");
            } else {
                (void)open_popout_window(b, rnd);
            }
            break;
        }
        case UMBER_STUDIO_ACT_TOGGLE_COMPACT: {
            bool next = (act.flag < 0) ? !b->compact : (act.flag != 0);
            b->compact = next;
            snprintf(b->diagnostic, sizeof(b->diagnostic), "Compact Studio mode %s", next ? "on" : "off");
            break;
        }
        case UMBER_STUDIO_ACT_TOGGLE_BOXES:
            b->boxes_on = act.flag != 0;
            break;
        case UMBER_STUDIO_ACT_TOGGLE_HELP:
            b->help_open = act.flag != 0;
            break;
        case UMBER_STUDIO_ACT_TOGGLE_INFO:
            b->info_open = act.flag != 0;
            break;
        case UMBER_STUDIO_ACT_INSPECTOR_TOGGLE:
            b->inspector_parts = umber_studio_inspector_parts(b->studio);
            if (rnd != NULL) mzt_renderer_sync_studio_recording(rnd);
            break;
        case UMBER_STUDIO_ACT_INSPECTOR_HEAT:
            b->inspector_heat = (act.flag == (int)UMBER_HEAT_GPU) ? UMBER_HEAT_GPU : UMBER_HEAT_CPU;
            umber_studio_inspector_show(b->studio, b->inspector_parts, b->inspector_heat);
            break;
        case UMBER_STUDIO_ACT_ISOLATE_TOGGLE: {
            if (b->isolate != NULL) {
                bool cur = umber_studio_isolate_active(b->isolate) != 0;
                bool next = (act.flag < 0) ? !cur : (act.flag != 0);
                umber_studio_isolate_set_active(b->isolate, next ? 1 : 0);
                b->isolate_pan_dragging = false;
                if (next) {
                    b->isolate_last_tick_ms = mzt_now_ms();
                    if (act.val[0] != '\0') {
                        snprintf(b->isolate_kind, sizeof(b->isolate_kind), "%s", act.val);
                    }
                    snprintf(b->diagnostic, sizeof(b->diagnostic), "Isolate workbench active (%s)",
                             umber_studio_backdrop_label(umber_studio_isolate_backdrop(b->isolate)));
                } else {
                    snprintf(b->diagnostic, sizeof(b->diagnostic), "Isolate workbench closed");
                }
            }
            break;
        }
        case UMBER_STUDIO_ACT_ISOLATE_ZOOM:
            if (b->isolate != NULL) {
                int z = parse_iso_zoom(&act, umber_studio_isolate_zoom(b->isolate));
                umber_studio_isolate_set_zoom(b->isolate, z);
                snprintf(b->diagnostic, sizeof(b->diagnostic), "Isolate zoom %dx",
                         (int)lroundf(umber_studio_isolate_zoom_scale(b->isolate)));
            }
            break;
        case UMBER_STUDIO_ACT_ISOLATE_STATE:
            if (b->isolate != NULL) {
                int st = parse_iso_state(&act, umber_studio_isolate_state(b->isolate));
                umber_studio_isolate_set_state(b->isolate, st);
            }
            break;
        case UMBER_STUDIO_ACT_ISOLATE_APPEARANCE:
            if (b->isolate != NULL) {
                int ap = parse_iso_appearance(&act, umber_studio_isolate_appearance(b->isolate));
                umber_studio_isolate_set_appearance(b->isolate, ap);
            }
            break;
        case UMBER_STUDIO_ACT_ISOLATE_HC:
            if (b->isolate != NULL) {
                int cur = umber_studio_isolate_high_contrast(b->isolate);
                int next = (act.flag < 0) ? !cur : (act.flag != 0 || parse_bool_val(act.val));
                umber_studio_isolate_set_high_contrast(b->isolate, next);
            }
            break;
        case UMBER_STUDIO_ACT_ISOLATE_BACKDROP:
            if (b->isolate != NULL) {
                int bg = parse_iso_backdrop(&act, umber_studio_isolate_backdrop(b->isolate));
                umber_studio_isolate_set_backdrop(b->isolate, bg);
                snprintf(b->diagnostic, sizeof(b->diagnostic), "Isolate backdrop: %s",
                         umber_studio_backdrop_label(bg));
            }
            break;
        case UMBER_STUDIO_ACT_ISOLATE_PLAY:
            if (b->isolate != NULL) {
                int cur = umber_studio_isolate_playing(b->isolate);
                int next = (act.flag < 0) ? !cur : (act.flag != 0 || parse_bool_val(act.val));
                umber_studio_isolate_set_playing(b->isolate, next);
                b->isolate_last_tick_ms = mzt_now_ms();
            }
            break;
        case UMBER_STUDIO_ACT_ISOLATE_PAN:
            if (b->isolate != NULL) {
                if (act.flag != 0) {
                    umber_studio_isolate_pan_reset(b->isolate);
                } else {
                    float dx = (float)strtod(act.sec, NULL);
                    float dy = (float)strtod(act.name, NULL);
                    umber_studio_isolate_pan_by(b->isolate, dx, dy);
                }
            }
            break;
        case UMBER_STUDIO_ACT_ISOLATE_OVERLAY:
            if (b->isolate != NULL) {
                int sb = 0, sp = 0;
                umber_studio_isolate_overlays(b->isolate, &sb, &sp);
                if (strcasecmp(act.val, "boxes") == 0 || strcasecmp(act.name, "boxes") == 0) {
                    sb = (act.flag < 0) ? !sb : (act.flag != 0);
                } else if (strcasecmp(act.val, "passes") == 0 || strcasecmp(act.name, "passes") == 0) {
                    sp = (act.flag < 0) ? !sp : (act.flag != 0);
                } else if (act.flag >= 0) {
                    sb = (act.flag & 1) != 0;
                    sp = (act.flag & 2) != 0;
                } else {
                    sb = !sb;
                }
                umber_studio_isolate_set_overlays(b->isolate, sb, sp);
            }
            break;
        case UMBER_STUDIO_ACT_ISOLATE_KIND:
            snprintf(b->isolate_kind, sizeof(b->isolate_kind), "%s", act.val);
            if (b->isolate != NULL) {
                uint64_t mapped = node_id_for_isolate_kind(act.val);
                if (mapped != 0ULL) {
                    b->selected_node_id = mapped;
                }
                snprintf(b->diagnostic, sizeof(b->diagnostic), "Isolate target: %s",
                         b->isolate_kind[0] ? b->isolate_kind : "selected");
            }
            break;
        case UMBER_STUDIO_ACT_CAPTURE_UMBF:
            capture_studio_umbf(b, ui, rnd, last_frame);
            break;
        case UMBER_STUDIO_ACT_NOTICE_ACTION:
            if (strcmp(act.val, "capture_umbf") == 0) {
                capture_studio_umbf(b, ui, rnd, last_frame);
            }
            break;
        case UMBER_STUDIO_ACT_SELECT_NODE:
            if (strcmp(act.sec, "crumb") == 0 && act.item == b->tree_stamp &&
                act.flag >= 0 && act.flag < b->crumb_count) {
                mzt_studio_bridge_select_node(b, ui, b->crumb_ids[act.flag], true);
            }
            break;
        case UMBER_STUDIO_ACT_COMPARE:
            if (act.flag != 0 && !b->comparing) {
                capture_snapshot(ui, &b->compare_saved);
                b->has_compare_saved = true;
                b->comparing = true;
                if (b->has_baseline) {
                    restore_snapshot(ui, &b->baseline);
                }
                mzt_ui_set_theme_compare_base(ui, true);
            } else if (act.flag == 0) {
                stop_comparing(b, ui);
            }
            break;
        case UMBER_STUDIO_ACT_UNDO:
            if (b->undo_count > 0) {
                b->undo_count--;
                restore_snapshot(ui, &b->undo_ring[b->undo_count]);
                b->skin_edited = b->undo_ring[b->undo_count].skin_edited;
                b->drag_edited = false;
                if (b->dirty_count > 0) b->dirty_count--;
                snprintf(b->diagnostic, sizeof(b->diagnostic), "Undid last edit");
            }
            break;
        case UMBER_STUDIO_ACT_RESET_ALL:
            if (b->has_baseline) {
                push_undo(b, ui);
                memset(b->colour_bypassed, 0, sizeof(b->colour_bypassed));
                restore_snapshot(ui, &b->baseline);
                b->dirty_count = 0;
                b->skin_edited = false;
                b->drag_edited = false;
                b->last_boxes_seq = 0ULL;
                snprintf(b->diagnostic, sizeof(b->diagnostic), "Reset all edits to baseline");
            }
            break;
        case UMBER_STUDIO_ACT_SAVE: {
            char err[160] = "";
            /* Compare shows the saved look. What gets saved is the edited one. */
            stop_comparing(b, ui);
            /* The skin has a file of its own. An edited one is saved from every tab. */
            const bool theme_tab = strcmp(b->active_tab, "theme") == 0;
            const bool save_skin = theme_tab || b->skin_edited;
            bool ok = !save_skin || mzt_ui_save_skin_to_config(ui, err, sizeof(err));
            if (ok && save_skin) {
                b->skin_edited = false;
                for (int i = 0; i < b->undo_count; ++i) b->undo_ring[i].skin_edited = true;
            }
            if (ok && !theme_tab) ok = mzt_ui_save_layout_to_config(ui, err, sizeof(err));
            if (ok) {
                const char *what = theme_tab ? "Saved skin to config"
                                 : save_skin ? "Saved skin and layout to config" : "Saved layout to config";
                snprintf(b->diagnostic, sizeof(b->diagnostic), "%s", what);
                capture_snapshot(ui, &b->baseline);
                b->has_baseline = true;
                b->dirty_count = 0;
                b->drag_edited = false;
            } else {
                snprintf(b->diagnostic, sizeof(b->diagnostic), "Save failed: %.120s", err);
            }
            break;
        }
        case UMBER_STUDIO_ACT_TOGGLE_BYPASS: {
            mzt_theme_color_slot slot = theme_slot_for_handle(act.item);
            if (slot < MZT_TCOL_COUNT) {
                if (!b->colour_bypassed[slot]) {
                    if (mzt_ui_has_theme_color_override(ui, slot)) {
                        b->colour_bypass_saved[slot] = mzt_ui_get_theme_color(ui, slot);
                        b->colour_bypassed[slot] = true;
                        mzt_ui_set_theme_color_override(ui, slot, false, 0U);
                    }
                } else {
                    b->colour_bypassed[slot] = false;
                    mzt_ui_set_theme_color_override(ui, slot, true, b->colour_bypass_saved[slot]);
                }
            }
            break;
        }
        case UMBER_STUDIO_ACT_RESET_ITEM: {
            mzt_theme_color_slot slot = theme_slot_for_handle(act.item);
            const mzt_skin_token_spec *sksp = find_skin_token_spec(act.item);
            if (slot < MZT_TCOL_COUNT) {
                push_undo(b, ui);
                b->colour_bypassed[slot] = false;
                mzt_ui_set_theme_color_override(ui, slot, false, 0U);
                b->skin_edited = true;
                b->dirty_count++;
                flash_node_rect(b, ui, flash_node_for_theme_slot(slot), "Palette Reset");
            } else if (sksp != NULL) {
                push_undo(b, ui);
                mzt_skin sk = *mzt_ui_get_skin(ui);
                write_skin_token_val(&sk, sksp->handle, sksp->def_val);
                mzt_ui_set_skin(ui, &sk);
                b->skin_edited = true;
                b->dirty_count++;
                b->last_boxes_seq = 0ULL;
                char vbuf[24];
                format_skin_token_val(sksp, sksp->def_val, vbuf, sizeof(vbuf));
                (void)umber_studio_patch_value(b->studio, sksp->handle, vbuf, b->dirty_count, 0, 0);
                flash_node_rect(b, ui, sksp->flash_node_id, sksp->label);
            } else if (act.item == H_THEME_SKIN) {
                push_undo(b, ui);
                (void)mzt_ui_load_skin_name(ui, "classic", NULL, 0U);
                b->skin_edited = false;
                b->dirty_count++;
                b->last_boxes_seq = 0ULL;
                flash_node_rect(b, ui, 1ULL, "Skin: classic");
            } else if (act.item == H_LAY_ARTIST_W || act.item == H_LAY_RIGHT_W) {
                push_undo(b, ui);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                if (act.item == H_LAY_ARTIST_W) cfg.artist_sidebar_width = 198.0f;
                else cfg.right_sidebar_width = 294.0f;
                mzt_ui_set_layout(ui, &cfg, false);
                b->dirty_count++;
                flash_node_rect(b, ui, act.item == H_LAY_ARTIST_W ? 120ULL : 420ULL,
                                act.item == H_LAY_ARTIST_W ? "Artist Sidebar" : "Right Sidebar");
            } else if (act.item == H_LAY_PRESET) {
                push_undo(b, ui);
                mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, false);
                b->dirty_count++;
            } else if (act.item == H_THEME_MODE) {
                push_undo(b, ui);
                mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
                b->dirty_count++;
            } else if (act.item == H_INSP_GLASS) {
                b->glass_tier = UMBER_GLASS_FULL;
                b->glass_explicit_fallback = false;
                if (b->studio != NULL) {
                    umber_studio_set_glass_tier(b->studio, UMBER_GLASS_FULL, 0);
                }
                if (rnd != NULL) {
                    mzt_renderer_clear_glass_override(rnd);
                }
            } else if (act.item == H_INSP_GOVERNOR) {
                if (rnd != NULL) {
                    mzt_renderer_set_governor_enabled(rnd, false);
                }
            }
            break;
        }
        case UMBER_STUDIO_ACT_SNAP: {
            const mzt_skin_token_spec *sksp = find_skin_token_spec(act.item);
            if (sksp != NULL) {
                push_undo(b, ui);
                float v = strcmp(act.val, "min") == 0 ? sksp->min_val
                        : (strcmp(act.val, "max") == 0 ? sksp->max_val : sksp->def_val);
                mzt_skin sk = *mzt_ui_get_skin(ui);
                write_skin_token_val(&sk, sksp->handle, v);
                mzt_ui_set_skin(ui, &sk);
                b->skin_edited = true;
                b->dirty_count++;
                b->last_boxes_seq = 0ULL;
                char vbuf[24];
                format_skin_token_val(sksp, v, vbuf, sizeof(vbuf));
                (void)umber_studio_patch_value(b->studio, sksp->handle, vbuf, b->dirty_count,
                                               fabsf(v - sksp->def_val) > 0.05f ? 1 : 0, 0);
                flash_node_rect(b, ui, sksp->flash_node_id, sksp->label);
            } else if (act.item == H_LAY_ARTIST_W || act.item == H_LAY_RIGHT_W) {
                push_undo(b, ui);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                float lo = act.item == H_LAY_ARTIST_W ? 160.0f : 220.0f;
                float def = act.item == H_LAY_ARTIST_W ? 198.0f : 294.0f;
                float hi = act.item == H_LAY_ARTIST_W ? 320.0f : 420.0f;
                float v = strcmp(act.val, "min") == 0 ? lo : (strcmp(act.val, "max") == 0 ? hi : def);
                if (act.item == H_LAY_ARTIST_W) cfg.artist_sidebar_width = v;
                else cfg.right_sidebar_width = v;
                mzt_ui_set_layout(ui, &cfg, false);
                b->dirty_count++;
                char vbuf[24];
                snprintf(vbuf, sizeof(vbuf), "%d", (int)lroundf(v));
                (void)umber_studio_patch_value(b->studio, act.item, vbuf, b->dirty_count,
                                               fabsf(v - def) > 0.5f ? 1 : 0, 0);
                flash_node_rect(b, ui, act.item == H_LAY_ARTIST_W ? 120ULL : 420ULL,
                                act.item == H_LAY_ARTIST_W ? "Artist Sidebar" : "Right Sidebar");
            }
            break;
        }
        case UMBER_STUDIO_ACT_SET_VALUE:
        case UMBER_STUDIO_ACT_SET_PART: {
            mzt_theme_color_slot slot = theme_slot_for_handle(act.item);
            if (slot < MZT_TCOL_COUNT) {
                uint32_t rgba = 0U;
                int has_a = 0;
                if (umber_studio_parse_hex_rgba(act.val, &rgba, &has_a)) {
                    bool gesturing = umber_studio_value_gesture(b->studio) != 0;
                    begin_value_edit(b, ui, gesturing);
                    b->colour_bypassed[slot] = false;
                    mzt_ui_set_theme_color_override(ui, slot, true, rgba);
                    b->skin_edited = true;
                    (void)umber_studio_patch_value(b->studio, act.item, act.val, b->dirty_count, 1, 0);
                    if (!gesturing) {
                        flash_node_rect(b, ui, flash_node_for_theme_slot(slot), "Theme Colour");
                    }
                }
                break;
            }
            const mzt_skin_token_spec *sksp = find_skin_token_spec(act.item);
            if (sksp != NULL) {
                float v = (float)strtod(act.val, NULL);
                if (v < sksp->min_val) {
                    v = sksp->min_val;
                    umber_studio_set_clamp_notice(b->studio, "Clamped to minimum token value");
                } else if (v > sksp->max_val) {
                    v = sksp->max_val;
                    umber_studio_set_clamp_notice(b->studio, "Clamped to maximum token value");
                } else {
                    umber_studio_set_clamp_notice(b->studio, "");
                }
                bool gesturing = umber_studio_value_gesture(b->studio) != 0;
                begin_value_edit(b, ui, gesturing);
                mzt_skin sk = *mzt_ui_get_skin(ui);
                write_skin_token_val(&sk, sksp->handle, v);
                mzt_ui_set_skin(ui, &sk);
                b->skin_edited = true;
                b->last_boxes_seq = 0ULL;
                char vbuf[24];
                format_skin_token_val(sksp, v, vbuf, sizeof(vbuf));
                (void)umber_studio_patch_value(b->studio, sksp->handle, vbuf, b->dirty_count,
                                               fabsf(v - sksp->def_val) > 0.05f ? 1 : 0, 0);
                if (!gesturing) {
                    flash_node_rect(b, ui, sksp->flash_node_id, sksp->label);
                }
                break;
            }
            if (act.item == H_ELEM_VIEW) {
                mzt_view v = MZT_VIEW_LIBRARY;
                if (mzt_view_from_name(act.val, &v)) {
                    mzt_ui_set_view(ui, v);
                    b->last_boxes_seq = 0ULL;
                }
            } else if (act.item == H_ELEM_ISOLATE) {
                if (b->isolate != NULL) {
                    bool on = parse_bool_val(act.val);
                    umber_studio_isolate_set_active(b->isolate, on ? 1 : 0);
                    b->isolate_pan_dragging = false;
                    b->isolate_last_tick_ms = mzt_now_ms();
                    snprintf(b->diagnostic, sizeof(b->diagnostic),
                             on ? "Isolate workbench active" : "Isolate workbench closed");
                }
            } else if (act.item == H_THEME_MODE) {
                mzt_theme_id tid = MZT_THEME_LIGHT;
                if (mzt_theme_from_name(act.val, &tid)) {
                    push_undo(b, ui);
                    mzt_ui_set_theme(ui, tid);
                    b->dirty_count++;
                    flash_node_rect(b, ui, 1ULL, mzt_theme_label(tid));
                }
            } else if (act.item == H_THEME_SKIN) {
                if (act.val[0] != '\0') {
                    push_undo(b, ui);
                    char serr[128] = "";
                    b->skin_edited = false;
                    if (mzt_ui_load_skin_name(ui, act.val, serr, sizeof(serr))) {
                        b->dirty_count++;
                        b->last_boxes_seq = 0ULL;
                        snprintf(b->diagnostic, sizeof(b->diagnostic), "Loaded skin: %s", act.val);
                        flash_node_rect(b, ui, 1ULL, act.val);
                    } else {
                        snprintf(b->diagnostic, sizeof(b->diagnostic), "Skin load: %.120s",
                                 serr[0] ? serr : act.val);
                    }
                }
            } else if (act.item == H_LAY_PRESET) {
                mzt_preset pr = MZT_PRESET_CLASSIC;
                if (mzt_preset_from_name(act.val, &pr)) {
                    push_undo(b, ui);
                    mzt_ui_apply_preset(ui, pr, false);
                    b->dirty_count++;
                    b->last_boxes_seq = 0ULL;
                }
            } else if (act.item == H_LAY_ARTIST_W || act.item == H_LAY_RIGHT_W) {
                float lo = act.item == H_LAY_ARTIST_W ? 160.0f : 220.0f;
                float def = act.item == H_LAY_ARTIST_W ? 198.0f : 294.0f;
                float hi = act.item == H_LAY_ARTIST_W ? 320.0f : 420.0f;
                float raw = (float)strtod(act.val, NULL);
                float v = raw;
                if (v < lo) {
                    v = lo;
                    umber_studio_set_clamp_notice(b->studio, "Clamped to minimum width");
                } else if (v > hi) {
                    v = hi;
                    umber_studio_set_clamp_notice(b->studio, "Clamped to maximum width");
                } else {
                    umber_studio_set_clamp_notice(b->studio, "");
                }
                bool gesturing = umber_studio_value_gesture(b->studio) != 0;
                begin_value_edit(b, ui, gesturing);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                if (act.item == H_LAY_ARTIST_W) cfg.artist_sidebar_width = v;
                else cfg.right_sidebar_width = v;
                mzt_ui_set_layout(ui, &cfg, false);
                char vbuf[24];
                snprintf(vbuf, sizeof(vbuf), "%d", (int)lroundf(v));
                (void)umber_studio_patch_value(b->studio, act.item, vbuf, b->dirty_count,
                                               fabsf(v - def) > 0.5f ? 1 : 0, 0);
                if (!gesturing) {
                    flash_node_rect(b, ui, act.item == H_LAY_ARTIST_W ? 120ULL : 420ULL,
                                    act.item == H_LAY_ARTIST_W ? "Artist Sidebar" : "Right Sidebar");
                }
            } else if (act.item >= H_LAY_MENU_BAR && act.item <= H_LAY_COL_RATING) {
                push_undo(b, ui);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                bool on = parse_bool_val(act.val);
                switch (act.item) {
                case H_LAY_MENU_BAR:   cfg.show_menu_bar = on; break;
                case H_LAY_NAV_BAR:    cfg.show_nav_bar = on; break;
                case H_LAY_ARTIST_SB:  cfg.show_artist_sidebar = on; break;
                case H_LAY_ALBUM_GRID: cfg.show_album_grid = on; break;
                case H_LAY_RIGHT_SB:   cfg.show_right_sidebar = on; break;
                case H_LAY_STATUS_BAR: cfg.show_status_bar = on; break;
                case H_LAY_PB_BOTTOM:  cfg.player_bar_bottom = on; break;
                case H_LAY_COL_ALBUM:  cfg.col_album = on; mzt_layout_sync_table_from_legacy_cols(&cfg); break;
                case H_LAY_COL_RATING: cfg.col_rating = on; mzt_layout_sync_table_from_legacy_cols(&cfg); break;
                default: break;
                }
                mzt_ui_set_layout(ui, &cfg, false);
                b->dirty_count++;
                b->last_boxes_seq = 0ULL;
            } else if (act.item == H_THEME_STATUS_BAR) {
                push_undo(b, ui);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                cfg.show_status_bar = parse_bool_val(act.val);
                mzt_ui_set_layout(ui, &cfg, false);
                b->dirty_count++;
            } else if (act.item == H_INSP_GLASS) {
                umber_glass tier = UMBER_GLASS_FULL;
                bool fb = false;
                if (strcmp(act.val, "reduced") == 0) tier = UMBER_GLASS_REDUCED;
                else if (strcmp(act.val, "fallback") == 0) { tier = UMBER_GLASS_FALLBACK; fb = true; }
                mzt_studio_bridge_set_glass_tier(b, rnd, tier, fb);
            } else if (act.item == H_INSP_GOVERNOR) {
                bool on = parse_bool_val(act.val);
                if (rnd != NULL) {
                    mzt_renderer_set_governor_enabled(rnd, on);
                }
            } else if (act.item == H_INSP_HEAT_METRIC) {
                b->inspector_heat = strcmp(act.val, "gpu") == 0 ? UMBER_HEAT_GPU : UMBER_HEAT_CPU;
                umber_studio_inspector_show(b->studio, b->inspector_parts, b->inspector_heat);
            } else if (act.item == H_INSP_OKLCH_BOXES) {
                b->boxes_on = parse_bool_val(act.val);
            } else if (act.item >= H_INSP_BOXES && act.item <= H_INSP_EVENTS) {
                uint32_t bit = 0U;
                switch (act.item) {
                case H_INSP_BOXES:  bit = UMBER_INSPECT_BOXES; break;
                case H_INSP_HEAT:   bit = UMBER_INSPECT_HEAT; break;
                case H_INSP_LENSES: bit = UMBER_INSPECT_LENSES; break;
                case H_INSP_TOTALS: bit = UMBER_INSPECT_TOTALS; break;
                case H_INSP_EVENTS: bit = UMBER_INSPECT_EVENTS; break;
                default: break;
                }
                if (parse_bool_val(act.val)) b->inspector_parts |= bit;
                else b->inspector_parts &= ~bit;
                umber_studio_inspector_show(b->studio, b->inspector_parts, b->inspector_heat);
                if (rnd != NULL) mzt_renderer_sync_studio_recording(rnd);
            }
            break;
        }
        default:
            break;
        }
    }

    if (changed) {
        mzt_studio_bridge_sync(b, ui, rnd, win_w, win_h);
        if (b->popout_open) {
            mzt_studio_bridge_draw_popout(b);
        }
    }
    return changed;
}

/* ==================== Spatial Pins Adapter ==================== */

bool mzt_studio_bridge_load_pins(mzt_studio_bridge *b, const char *path, char *err, size_t err_cap) {
    if (b == NULL || b->pins == NULL) return false;
    const char *src = (path != NULL && path[0] != '\0') ? path : b->pins_json_path;
    if (src == NULL || src[0] == '\0') return false;

    bool path_changed = (strcmp(src, b->pins_json_path) != 0);
    if (path_changed) {
        if (strlen(src) >= sizeof(b->pins_json_path)) {
            if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "pins path too long");
            return false;
        }
        snprintf(b->pins_json_path, sizeof(b->pins_json_path), "%s", src);
        b->pins_loaded = false;
        b->pins_file_exists = false;
        b->pins_load_blocked = false;
        memset(&b->pins_saved_stat, 0, sizeof(b->pins_saved_stat));
    }

    if (!path_changed && b->pins_loaded && !b->pins_load_blocked && pins_disk_unchanged(b)) {
        if (!b->pins_file_exists && err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "open %s: %s", b->pins_json_path, strerror(ENOENT));
        }
        return b->pins_file_exists;
    }

    if (!sync_pins_from_disk(b, err, err_cap, true)) {
        return false;
    }
    if (!b->pins_file_exists) {
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "open %s: %s", b->pins_json_path, strerror(ENOENT));
        }
        return false;
    }
    return true;
}

bool mzt_studio_bridge_save_pins(mzt_studio_bridge *b, const char *path, char *err, size_t err_cap) {
    if (b == NULL || b->pins == NULL) return false;
    const char *dst = (path != NULL && path[0] != '\0') ? path : b->pins_json_path;
    if (dst == NULL || dst[0] == '\0') return false;

    bool is_managed = (strcmp(dst, b->pins_json_path) == 0);
    if (is_managed) {
        if (b->pins_load_blocked) {
            if (err != NULL && err_cap > 0U) {
                snprintf(err, err_cap, "refusing to overwrite unreadable pins file %s", dst);
            }
            fprintf(stderr, "muzaiten-umber: refusing to overwrite unreadable pins file %s\n", dst);
            set_pin_error(b, MZT_PIN_REFUSAL_CORRUPT);
            return false;
        }
        if (umber_studio_pins_dragging(b->pins)) {
            return true;
        }
        if (!b->pins_loaded) {
            if (err != NULL && err_cap > 0U) {
                snprintf(err, err_cap, "pins state not loaded for %s", dst);
            }
            return false;
        }
    }

    mkdir_parent(dst);

    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", dst);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) {
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "pins path too long: %s", dst);
        }
        return false;
    }

    int fd = mkstemp(tmp);
    if (fd < 0) {
        int saved_err = errno;
        if (err != NULL && err_cap > 0U) {
            snprintf(err, err_cap, "create temp %s: %s", tmp, strerror(saved_err));
        }
        fprintf(stderr, "muzaiten-umber: could not create temp pins file for %s: %s\n",
                dst, strerror(saved_err));
        set_pin_error(b, MZT_PIN_REFUSAL_SAVE);
        return false;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    (void)close(fd);

    bool ok = false;
    bool external_conflict = false;
    struct stat tmp_st;
    if (umber_studio_pins_save_json(b->pins, tmp, UMBER_STUDIO_PINS_FMT_UMBER, err, err_cap) != 0 &&
        fsync_and_stat_file(tmp, &tmp_st)) {
        if (!is_managed) {
            if (rename(tmp, dst) == 0) {
                ok = true;
            } else if (err != NULL && err_cap > 0U) {
                snprintf(err, err_cap, "rename %s -> %s: %s", tmp, dst, strerror(errno));
            }
        } else if (b->pins_file_exists) {
            if (!pins_disk_unchanged(b)) {
                external_conflict = true;
            } else if (rename(tmp, dst) == 0) {
                b->pins_file_exists = true;
                b->pins_saved_stat = tmp_st;
                b->pins_dirty_save = false;
                b->pins_conflict_blocked = false;
                ok = true;
            } else {
                int saved_err = errno;
                if (err != NULL && err_cap > 0U) {
                    snprintf(err, err_cap, "rename %s -> %s: %s", tmp, dst, strerror(saved_err));
                }
                fprintf(stderr, "muzaiten-umber: could not save pins to %s: %s\n",
                        dst, strerror(saved_err));
                set_pin_error(b, MZT_PIN_REFUSAL_SAVE);
            }
        } else {
            if (link(tmp, dst) == 0) {
                (void)unlink(tmp);
                b->pins_file_exists = true;
                b->pins_saved_stat = tmp_st;
                b->pins_dirty_save = false;
                b->pins_conflict_blocked = false;
                ok = true;
            } else if (errno == EEXIST) {
                external_conflict = true;
            } else if (errno == EPERM || errno == EOPNOTSUPP || errno == ENOSYS) {
                struct stat chk;
                if (lstat(dst, &chk) == 0) {
                    external_conflict = true;
                } else if (errno == ENOENT && rename(tmp, dst) == 0) {
                    b->pins_file_exists = true;
                    b->pins_saved_stat = tmp_st;
                    b->pins_dirty_save = false;
                    b->pins_conflict_blocked = false;
                    ok = true;
                } else {
                    int saved_err = errno;
                    if (err != NULL && err_cap > 0U) {
                        snprintf(err, err_cap, "save %s: %s", dst, strerror(saved_err));
                    }
                    fprintf(stderr, "muzaiten-umber: could not save pins to %s: %s\n",
                            dst, strerror(saved_err));
                    set_pin_error(b, MZT_PIN_REFUSAL_SAVE);
                }
            } else {
                int saved_err = errno;
                if (err != NULL && err_cap > 0U) {
                    snprintf(err, err_cap, "link %s -> %s: %s", tmp, dst, strerror(saved_err));
                }
                fprintf(stderr, "muzaiten-umber: could not save pins to %s: %s\n",
                        dst, strerror(saved_err));
                set_pin_error(b, MZT_PIN_REFUSAL_SAVE);
            }
        }
    } else {
        if (err != NULL && err_cap > 0U && err[0] == '\0') {
            snprintf(err, err_cap, "failed to write valid temp pins file %s", tmp);
        }
        fprintf(stderr, "muzaiten-umber: could not write pins to %s\n", dst);
        set_pin_error(b, MZT_PIN_REFUSAL_SAVE);
    }

    if (external_conflict) {
        char recovery_path[PATH_MAX] = "";
        if (preserve_unsaved_pins_recovery(b, tmp, recovery_path)) {
            const char *base = strrchr(recovery_path, '/');
            base = (base != NULL) ? base + 1 : recovery_path;
            char banner[160];
            snprintf(banner, sizeof(banner),
                     "pins.json changed externally; unsaved notes saved to %s", base);
            if (err != NULL && err_cap > 0U) {
                snprintf(err, err_cap, "pins file %s changed externally; unsaved copy written to %s",
                         dst, recovery_path);
            }
            fprintf(stderr, "muzaiten-umber: refusing to overwrite %s (changed externally); "
                            "preserved unsaved pins to %s\n", dst, recovery_path);
            b->pins_conflict_blocked = false;
            b->pins_dirty_save = false;
            b->pins_visible = false;
            umber_studio_pins_set_armed(b->pins, 0);
            (void)umber_studio_pins_set_open(b->pins, -1);
            (void)sync_pins_from_disk(b, NULL, 0U, true);
            set_pin_error(b, banner);
        } else {
            if (err != NULL && err_cap > 0U) {
                snprintf(err, err_cap, "pins file %s changed externally; recovery write failed", dst);
            }
            fprintf(stderr, "muzaiten-umber: refusing to save %s: changed externally and recovery failed\n", dst);
            b->pins_conflict_blocked = true;
            b->pins_visible = false;
            umber_studio_pins_set_armed(b->pins, 0);
            (void)umber_studio_pins_set_open(b->pins, -1);
            set_pin_error(b, MZT_PIN_REFUSAL_EXTERNAL);
        }
    }

    if (!ok) {
        (void)unlink(tmp);
    }
    return ok;
}

const char *mzt_studio_bridge_pins_path(const mzt_studio_bridge *b) {
    return b != NULL ? b->pins_json_path : "";
}

int mzt_studio_bridge_drop_pin_at(mzt_studio_bridge *b, const mzt_ui *ui, float cx, float cy, int cw, int ch) {
    if (b == NULL || b->pins == NULL || ui == NULL) return -1;
    if (mzt_ui_surface_is_sensitive(ui)) {
        set_pin_refusal(b, MZT_PIN_REFUSAL_SENSITIVE);
        return -1;
    }
    if (b->pins_conflict_blocked) {
        set_pin_error(b, MZT_PIN_REFUSAL_EXTERNAL);
        return -1;
    }
    if (!b->pins_dirty_save && (!b->pins_loaded || b->pins_load_blocked || !pins_disk_unchanged(b))) {
        const int was_armed = umber_studio_pins_armed(b->pins);
        if (sync_pins_from_disk(b, NULL, 0U, true) && was_armed != 0) {
            umber_studio_pins_set_armed(b->pins, 1);
            umber_studio_pins_set_banner(b->pins,
                "PIN MODE (F9 exit) - Click element to pin - Enter saves - Shift+Enter newline - Esc closes");
        }
    }
    if (b->pins_load_blocked) {
        set_pin_error(b, MZT_PIN_REFUSAL_CORRUPT);
        return -1;
    }
    uint64_t nid = 0ULL;
    gishur_rect nr = {0};
    char nlabel[UMBER_STUDIO_PIN_LABEL_MAX] = "";
    if (!mzt_ui_pin_hit_test(ui, cx, cy, &nid, &nr, nlabel, sizeof(nlabel))) {
        nid = 1ULL;
        nr = (gishur_rect){0.0f, 0.0f, (float)cw, (float)ch};
        (void)mzt_ui_node_label(nid, nlabel, sizeof(nlabel));
    }

    float u = nr.width > 0.5f ? (cx - nr.x) / nr.width : 0.5f;
    float v = nr.height > 0.5f ? (cy - nr.y) / nr.height : 0.5f;
    if (u < 0.0f) u = 0.0f;
    if (u > 1.0f) u = 1.0f;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;

    umber_studio_pin desc;
    memset(&desc, 0, sizeof(desc));
    (void)mzt_ui_pin_surface_name(ui, desc.view, sizeof(desc.view));
    snprintf(desc.theme, sizeof(desc.theme), "%s", mzt_theme_name(mzt_ui_get_theme(ui)));
    desc.node_id = nid;
    snprintf(desc.node_label, sizeof(desc.node_label), "%s", nlabel);
    desc.u = u;
    desc.v = v;
    desc.shot_w = cw;
    desc.shot_h = ch;

    int idx = umber_studio_pins_add(b->pins, &desc);
    if (idx >= 0) {
        umber_rect nb = umber_snap_rect(nr.x, nr.y, nr.width, nr.height, 1.0f, 1.0f);
        umber_rect vclip = {0.0f, 0.0f, (float)cw, (float)ch};
        (void)umber_studio_pins_set_resolved(b->pins, idx, 1,
                                             floorf(nb.x + u * nb.w + 0.5f),
                                             floorf(nb.y + v * nb.h + 0.5f),
                                             nb, vclip);
        b->pins_visible = true;
        b->pins_dirty_save = true;
    }
    return idx;
}

void mzt_studio_bridge_resolve_pins(mzt_studio_bridge *b, const mzt_ui *ui, int cw, int ch) {
    if (b == NULL || b->pins == NULL || ui == NULL) return;
    int n = umber_studio_pins_count(b->pins);
    if (n <= 0) return;

    if (mzt_ui_surface_is_sensitive(ui)) {
        for (int i = 0; i < n; ++i) {
            (void)umber_studio_pins_set_resolved(b->pins, i, 0, 0.0f, 0.0f, (umber_rect){0}, (umber_rect){0});
        }
        return;
    }

    char cur_view[64] = "";
    (void)mzt_ui_pin_surface_name(ui, cur_view, sizeof(cur_view));
    umber_rect vclip = {0.0f, 0.0f, (float)(cw > 1 ? cw : 1), (float)(ch > 1 ? ch : 1)};
    for (int i = 0; i < n; ++i) {
        const umber_studio_pin *pin = umber_studio_pins_get(b->pins, i);
        if (pin == NULL) continue;
        if (pin->view[0] != '\0' && strcmp(pin->view, cur_view) != 0) {
            (void)umber_studio_pins_set_resolved(b->pins, i, 0, 0.0f, 0.0f, (umber_rect){0}, (umber_rect){0});
            continue;
        }
        gishur_box gb = {0};
        if (!mzt_ui_pin_find_box(ui, pin->node_id, &gb)) {
            (void)umber_studio_pins_set_resolved(b->pins, i, 0, 0.0f, 0.0f, (umber_rect){0}, (umber_rect){0});
            continue;
        }
        umber_rect sr = umber_snap_rect(gb.x, gb.y, gb.width, gb.height, 1.0f, 1.0f);
        float rx = floorf(sr.x + pin->u * sr.w + 0.5f);
        float ry = floorf(sr.y + pin->v * sr.h + 0.5f);
        (void)umber_studio_pins_set_resolved(b->pins, i, 1, rx, ry, sr, vclip);
    }
}

static void reanchor_moved_pin(mzt_studio_bridge *b, const mzt_ui *ui, int idx, int cw, int ch) {
    if (b == NULL || b->pins == NULL || ui == NULL || mzt_ui_surface_is_sensitive(ui)) return;
    const umber_studio_pin *oldp = umber_studio_pins_get(b->pins, idx);
    if (oldp == NULL) return;
    float cx = oldp->resolved_x;
    float cy = oldp->resolved_y;
    uint64_t nid = 0ULL;
    gishur_rect nr = {0};
    char nlabel[UMBER_STUDIO_PIN_LABEL_MAX] = "";
    if (!mzt_ui_pin_hit_test(ui, cx, cy, &nid, &nr, nlabel, sizeof(nlabel))) {
        nid = 1ULL;
        nr = (gishur_rect){0.0f, 0.0f, (float)cw, (float)ch};
        (void)mzt_ui_node_label(nid, nlabel, sizeof(nlabel));
    }
    if (nid == oldp->node_id) {
        b->pins_dirty_save = true;
        (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
        return;
    }

    umber_studio_pin copy = *oldp;
    int was_open = umber_studio_pins_open_index(b->pins);
    (void)mzt_ui_pin_surface_name(ui, copy.view, sizeof(copy.view));
    copy.node_id = nid;
    snprintf(copy.node_label, sizeof(copy.node_label), "%s", nlabel);
    copy.u = nr.width > 0.5f ? (cx - nr.x) / nr.width : 0.5f;
    copy.v = nr.height > 0.5f ? (cy - nr.y) / nr.height : 0.5f;
    if (copy.u < 0.0f) copy.u = 0.0f;
    if (copy.u > 1.0f) copy.u = 1.0f;
    if (copy.v < 0.0f) copy.v = 0.0f;
    if (copy.v > 1.0f) copy.v = 1.0f;

    (void)umber_studio_pins_remove(b->pins, idx);
    int nidx = umber_studio_pins_add(b->pins, &copy);
    if (nidx >= 0) {
        umber_studio_pins_complete_shot(b->pins, nidx, copy.shot_png, copy.shot_umbf, copy.shot_w, copy.shot_h);
        if (was_open != idx) {
            int restored = was_open > idx ? was_open - 1 : was_open;
            (void)umber_studio_pins_set_open(b->pins, restored);
        }
    }
    mzt_studio_bridge_resolve_pins(b, ui, cw, ch);
    b->pins_dirty_save = true;
    (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
}

bool mzt_studio_bridge_process_pending_shot(mzt_studio_bridge *b, const mzt_ui *ui,
                                            mzt_renderer *rnd, const umber_frame *frame) {
    if (b == NULL || b->pins == NULL || rnd == NULL || frame == NULL) return false;
    int pending = umber_studio_pins_pending_shot(b->pins);
    if (pending < 0 || pending >= umber_studio_pins_count(b->pins)) return false;

    if (ui != NULL && mzt_ui_surface_is_sensitive(ui)) {
        umber_studio_pins_complete_shot(b->pins, pending, NULL, NULL, 0, 0);
        set_pin_refusal(b, MZT_PIN_REFUSAL_CAPTURE);
        return false;
    }
    if (b->pins_conflict_blocked) {
        umber_studio_pins_complete_shot(b->pins, pending, NULL, NULL, 0, 0);
        set_pin_error(b, MZT_PIN_REFUSAL_EXTERNAL);
        return false;
    }
    if (b->pins_load_blocked) {
        umber_studio_pins_complete_shot(b->pins, pending, NULL, NULL, 0, 0);
        set_pin_error(b, MZT_PIN_REFUSAL_CORRUPT);
        return false;
    }

    const umber_studio_pin *pin = umber_studio_pins_get(b->pins, pending);
    if (pin == NULL) return false;

    char png_path[UMBER_STUDIO_PIN_PATH_MAX];
    char umbf_path[UMBER_STUDIO_PIN_PATH_MAX];
    if (!reserve_unique_pin_shot_paths(b, pin->number, png_path, umbf_path)) {
        umber_studio_pins_complete_shot(b->pins, pending, NULL, NULL, 0, 0);
        return false;
    }

    bool have_umbf = false;
    bool have_jxl = false;
    if (mzt_renderer_draw_clean(rnd, frame, true)) {
        have_umbf = mzt_renderer_save_umbf(rnd, frame, ui, umbf_path, NULL, 0U);
        have_jxl = have_umbf && mzt_renderer_save_image(rnd, png_path, NULL, 0U);
    }
    if (!have_umbf) {
        (void)unlink(umbf_path);
        (void)unlink(png_path);
        umber_studio_pins_complete_shot(b->pins, pending, NULL, NULL, 0, 0);
        return false;
    }
    if (!have_jxl) {
        (void)unlink(png_path);
    }
    umber_studio_pins_complete_shot(b->pins, pending, have_jxl ? png_path : "", umbf_path,
                                    b->last_win_w, b->last_win_h);
    b->pins_dirty_save = true;
    (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
    return have_jxl && have_umbf;
}

bool mzt_studio_bridge_update_thumb(mzt_studio_bridge *b, const mzt_ui *ui, mzt_renderer *rnd,
                                    const umber_frame *frame, int win_w, int win_h) {
    if (b == NULL || !b->active || b->thumb == NULL || ui == NULL || rnd == NULL || frame == NULL ||
        mzt_ui_surface_is_sensitive(ui)) {
        return false;
    }
    uint64_t nid = b->selected_node_id != 0ULL ? b->selected_node_id : 1ULL;
    gishur_box nb = {0};
    if (!mzt_ui_find_node_box(ui, nid, &nb) || nb.width < 2.0f || nb.height < 2.0f) {
        (void)umber_studio_thumb_set_target(b->thumb, 0, 0ULL, (umber_rect){0});
        return false;
    }

    uint64_t now_ms = (uint64_t)mzt_now_ms();
    uint64_t key = (nid << 8) ^ ((uint64_t)(uint32_t)mzt_ui_get_view(ui) << 4) ^ (uint64_t)(uint32_t)mzt_ui_get_theme(ui);
    umber_rect logical_rect = {nb.x, nb.y, nb.width, nb.height};
    (void)umber_studio_thumb_set_target(b->thumb, 2, key, logical_rect);
    umber_studio_thumb_set_suppressed(b->thumb,
                                      (umber_studio_value_gesture(b->studio) != 0 ||
                                       umber_studio_dragging(b->studio) != 0) ? 1 : 0);
    umber_studio_thumb_set_flash(b->thumb, b->flash_until_ms,
                                 umber_studio_flash_active(b->studio, now_ms) != 0 ? 1 : 0);

    float sx = b->scale_x > 0.0f ? b->scale_x : 1.0f;
    float sy = b->scale_y > 0.0f ? b->scale_y : 1.0f;
    umber_rect canvas_log = mzt_studio_bridge_canvas_rect(b, win_w, win_h);
    umber_rect canvas_px = {canvas_log.x * sx, canvas_log.y * sy, canvas_log.w * sx, canvas_log.h * sy};
    int pw = 0, ph = 0;
    mzt_renderer_size(rnd, NULL, NULL, &pw, &ph);
    if (pw <= 0) pw = (int)lroundf((float)win_w * sx);
    if (ph <= 0) ph = (int)lroundf((float)win_h * sy);
    umber_rect bounds_px = {0.0f, 0.0f, (float)pw, (float)ph};

    umber_studio_thumb_crop req;
    memset(&req, 0, sizeof(req));
    if (!umber_studio_thumb_prepare(b->thumb, 1, frame, &canvas_px, bounds_px, sy,
                                    b->isolate_bg_rev, NULL, now_ms, &req)) {
        return false;
    }

    umber_studio_thumb_begin(b->thumb, req.seq, now_ms);
    if (!mzt_renderer_draw_clean(rnd, frame, true)) {
        umber_studio_thumb_cancel(b->thumb, req.seq);
        return false;
    }
    const uint8_t *rgba = NULL;
    int rw = 0, rh = 0;
    if (!mzt_renderer_captured_rgba(rnd, &rgba, &rw, &rh) || rgba == NULL || rw <= 0 || rh <= 0) {
        umber_studio_thumb_cancel(b->thumb, req.seq);
        return false;
    }
    umber_studio_thumb_pixels scaled;
    memset(&scaled, 0, sizeof(scaled));
    scaled.seq = req.seq;
    if (!umber_studio_thumb_scale_rgba(rgba, rw, rh, rw * 4, req.x, req.y, req.w, req.h, 0, &scaled)) {
        umber_studio_thumb_cancel(b->thumb, req.seq);
        return false;
    }
    if (!umber_studio_thumb_finish(b->thumb, &scaled, now_ms)) {
        return false;
    }
    umber_studio_thumb_pixels latest;
    uint64_t rev = 0ULL;
    if (umber_studio_thumb_pixels_get(b->thumb, &latest, &rev) && rev != b->thumb_uploaded_rev) {
        if (mzt_renderer_set_image(rnd, MZT_STUDIO_THUMB_IMAGE_REF,
                                   UMBER_STUDIO_THUMB_WIDTH, UMBER_STUDIO_THUMB_HEIGHT,
                                   (const uint8_t *)latest.rgba)) {
            b->thumb_uploaded_rev = rev;
            b->thumb_uploaded = true;
            return true;
        }
    }
    return false;
}

/* ==================== Interactive Selection & Events ==================== */

void mzt_studio_bridge_select_node(mzt_studio_bridge *b, const mzt_ui *ui, uint64_t node_id, bool flash) {
    if (b == NULL || b->studio == NULL || ui == NULL || node_id == 0ULL) return;
    b->selected_node_id = node_id;
    gishur_box gb = {0};
    if (mzt_ui_find_node_box(ui, node_id, &gb)) {
        if (b->thumb != NULL) {
            umber_studio_thumb_mark_dirty(b->thumb);
        }
        if (flash) {
            umber_rect fr = {gb.x, gb.y, gb.width, gb.height};
            char lbl[64] = "";
            (void)mzt_ui_node_label(node_id, lbl, sizeof(lbl));
            uint64_t now_ms = (uint64_t)mzt_now_ms();
            umber_studio_flash_boxes(b->studio, &fr, 1, lbl, 0, now_ms, 750);
            b->flash_until_ms = now_ms + 750ULL;
            if (b->thumb != NULL) {
                umber_studio_thumb_set_flash(b->thumb, b->flash_until_ms, 1);
            }
        }
    }
}

static SDL_WindowID sdl_event_window_id(const SDL_Event *ev) {
    if (ev == NULL) return 0U;
    if (ev->type >= SDL_EVENT_WINDOW_FIRST && ev->type <= SDL_EVENT_WINDOW_LAST) {
        return ev->window.windowID;
    }
    switch (ev->type) {
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        return ev->button.windowID;
    case SDL_EVENT_MOUSE_MOTION:
        return ev->motion.windowID;
    case SDL_EVENT_MOUSE_WHEEL:
        return ev->wheel.windowID;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        return ev->key.windowID;
    case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_TEXT_EDITING:
        return ev->text.windowID;
    default:
        return 0U;
    }
}

static int sdl_mods_to_studio(SDL_Keymod mod) {
    return ((mod & SDL_KMOD_SHIFT) != 0 ? UMBER_STUDIO_MOD_SHIFT : 0) |
           ((mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0 ? UMBER_STUDIO_MOD_CTRL : 0) |
           ((mod & SDL_KMOD_ALT) != 0 ? UMBER_STUDIO_MOD_ALT : 0);
}

static void paste_clipboard_to_pin(mzt_studio_bridge *b) {
    if (b == NULL || b->pins == NULL || umber_studio_pins_open_index(b->pins) < 0) return;
    char *clip = SDL_GetClipboardText();
    if (clip == NULL) return;
    char clean[UMBER_STUDIO_PIN_TEXT_MAX];
    size_t out = 0U;
    for (size_t i = 0U; clip[i] != '\0' && out + 1U < sizeof(clean); ++i) {
        unsigned char c = (unsigned char)clip[i];
        if (c == '\r') {
            if (clip[i + 1U] == '\n') i++;
            clean[out++] = '\n';
        } else if (c >= 0x20U || c == '\n' || c == '\t') {
            clean[out++] = (char)c;
        }
    }
    clean[out] = '\0';
    SDL_free(clip);
    if (clean[0] != '\0' && umber_studio_pins_text_input(b->pins, clean) != UMBER_STUDIO_PIN_EV_NONE) {
        b->pins_dirty_save = true;
    }
}

static bool dispatch_pin_pointer(mzt_studio_bridge *b, mzt_ui *ui, int ptr_kind,
                                 float mx, float my, float lx, float ly, int cw, int ch,
                                 SDL_Window *main_win) {
    int pin_idx = -1;
    int pev = umber_studio_pins_pointer(b->pins, b->studio, ptr_kind, mx, my, &pin_idx);
    if (pev == UMBER_STUDIO_PIN_EV_NONE) {
        return false;
    }
    if (pev == UMBER_STUDIO_PIN_EV_DROP_REQUEST) {
        int idx = mzt_studio_bridge_drop_pin_at(b, ui, lx, ly, cw, ch);
        b->swallow_app_mouse_up = true;
        if (idx >= 0) {
            sync_main_window_text_input(b, ui, main_win);
        }
    } else if (pev == UMBER_STUDIO_PIN_EV_RETAKE_REQUEST) {
        b->swallow_app_mouse_up = true;
        if (mzt_ui_surface_is_sensitive(ui)) {
            clear_pending_pin_shot(b);
            set_pin_refusal(b, MZT_PIN_REFUSAL_CAPTURE);
        }
    } else if (pev == UMBER_STUDIO_PIN_EV_REMOVED) {
        b->swallow_app_mouse_up = true;
        b->pins_dirty_save = true;
        sync_main_window_text_input(b, ui, main_win);
        (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
    } else if (pev == UMBER_STUDIO_PIN_EV_MOVED && pin_idx >= 0) {
        reanchor_moved_pin(b, ui, pin_idx, cw, ch);
    } else if (pev == UMBER_STUDIO_PIN_EV_OPENED) {
        b->pins_visible = true;
        sync_main_window_text_input(b, ui, main_win);
    } else if (pev == UMBER_STUDIO_PIN_EV_CLOSED) {
        sync_main_window_text_input(b, ui, main_win);
        if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
    } else if (ptr_kind == UMBER_STUDIO_PTR_DOWN && pev == UMBER_STUDIO_PIN_EV_CONSUMED && pin_idx < 0) {
        b->swallow_app_mouse_up = true;
    }
    return true;
}

bool mzt_studio_bridge_is_popout_event(const mzt_studio_bridge *b, const SDL_Event *ev) {
    if (b == NULL || !b->popout_open || b->popout == NULL || ev == NULL) {
        return false;
    }
    SDL_WindowID pop_id = ush_studio_window_id(b->popout);
    return pop_id != 0U && sdl_event_window_id(ev) == pop_id;
}

void mzt_studio_bridge_cancel_interaction(mzt_studio_bridge *b) {
    if (b == NULL) return;
    b->swallow_app_mouse_up = false;
    b->isolate_pan_dragging = false;
    umber_studio_focus_lost(b->studio);
    umber_studio_pins_focus_lost(b->pins);
}

void mzt_studio_bridge_on_window_hidden(mzt_studio_bridge *b, mzt_ui *ui, SDL_Window *main_win) {
    (void)ui;
    if (b == NULL) return;
    mzt_studio_bridge_cancel_interaction(b);
    clear_pending_pin_shot(b);
    clear_pin_refusal(b);
    b->pins_visible = false;
    if (b->pins != NULL) {
        umber_studio_pins_set_armed(b->pins, 0);
        (void)umber_studio_pins_set_open(b->pins, -1);
    }
    umber_studio_sdl_apply_cursor(&b->cursors, UMBER_STUDIO_CURSOR_DEFAULT);
    if (main_win != NULL) {
        SDL_StopTextInput(main_win);
    }
}

bool mzt_studio_bridge_handle_event(mzt_studio_bridge *b, mzt_ui *ui, mzt_renderer *rnd,
                                    const umber_frame *last_frame, const SDL_Event *ev,
                                    int win_w, int win_h, SDL_Window *main_win, bool *out_consumed) {
    if (out_consumed != NULL) *out_consumed = false;
    if (b == NULL || ev == NULL) return false;

    /* 1. Pop-out OS window receives its own SDL events first via ush_studio_window
     *    with strict SDL_WindowID isolation (Alt / Alt+Arrows pass through to main window). */
    if (b->popout_open && b->popout != NULL) {
        bool close_req = false;
        bool pop_needs_redraw = false;
        if (ush_studio_window_handle_event(b->popout, ev, &close_req, &pop_needs_redraw)) {
            if (close_req) {
                close_popout_window(b);
                mzt_studio_bridge_sync(b, ui, rnd, win_w, win_h);
                if (out_consumed != NULL) *out_consumed = true;
                return true;
            }
            if (ush_event_cancels_interaction(ev, ush_studio_window_id(b->popout))) {
                mzt_studio_bridge_cancel_interaction(b);
            }
            if (pop_needs_redraw) mzt_studio_bridge_draw_popout(b);
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
        SDL_WindowID pop_id = ush_studio_window_id(b->popout);
        if (pop_id != 0U && sdl_event_window_id(ev) == pop_id) {
            if (ev->type == SDL_EVENT_KEY_DOWN || ev->type == SDL_EVENT_KEY_UP) {
                SDL_Keycode k = ev->key.key;
                SDL_Keymod m = ev->key.mod;
                if (k == SDLK_LALT || k == SDLK_RALT) {
                    return false;
                }
                if ((m & SDL_KMOD_ALT) != 0 &&
                    (m & (SDL_KMOD_SHIFT | SDL_KMOD_CTRL | SDL_KMOD_GUI)) == 0 &&
                    (k == SDLK_UP || k == SDLK_DOWN || k == SDLK_LEFT || k == SDLK_RIGHT)) {
                    return false;
                }
            }
            SDL_Window *pop_sdl = ush_studio_window_sdl(b->popout);
            ush_window_metrics pm;
            memset(&pm, 0, sizeof(pm));
            ush_studio_window_metrics(b->popout, &pm);
            float pop_vx = (pm.logical_w > 0 && isfinite(pm.viewport_w) && pm.viewport_w > 0.0f)
                ? (pm.viewport_w / (float)pm.logical_w) : 1.0f;
            float pop_vy = (pm.logical_h > 0 && isfinite(pm.viewport_h) && pm.viewport_h > 0.0f)
                ? (pm.viewport_h / (float)pm.logical_h) : 1.0f;
            bool pop_redraw = false;
            bool main_redraw = false;
            if (ev->type == SDL_EVENT_WINDOW_MOUSE_LEAVE) {
                pop_redraw = (umber_studio_pointer(b->studio, 1, UMBER_STUDIO_PTR_LEAVE, 0.0f, 0.0f, 0.0f) != 0);
            } else if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev->button.button == SDL_BUTTON_LEFT) {
                (void)umber_studio_pointer(b->studio, 1, UMBER_STUDIO_PTR_DOWN,
                                           ev->button.x * pop_vx, ev->button.y * pop_vy, 0.0f);
                umber_studio_sdl_apply_cursor(&b->cursors, umber_studio_cursor_hint(b->studio));
                if (pop_sdl != NULL) {
                    if (umber_studio_text_focused(b->studio)) SDL_StartTextInput(pop_sdl);
                    else SDL_StopTextInput(pop_sdl);
                }
                pop_redraw = true;
            } else if (ev->type == SDL_EVENT_MOUSE_BUTTON_UP && ev->button.button == SDL_BUTTON_LEFT) {
                (void)umber_studio_pointer(b->studio, 1, UMBER_STUDIO_PTR_UP,
                                           ev->button.x * pop_vx, ev->button.y * pop_vy, 0.0f);
                umber_studio_sdl_apply_cursor(&b->cursors, umber_studio_cursor_hint(b->studio));
                pop_redraw = true;
            } else if (ev->type == SDL_EVENT_MOUSE_MOTION) {
                if (umber_studio_pointer(b->studio, 1, UMBER_STUDIO_PTR_MOVE,
                                         ev->motion.x * pop_vx, ev->motion.y * pop_vy, 0.0f) &&
                    !umber_studio_value_gesture(b->studio)) {
                    pop_redraw = true;
                }
                umber_studio_sdl_apply_cursor(&b->cursors, umber_studio_cursor_hint(b->studio));
            } else if (ev->type == SDL_EVENT_MOUSE_WHEEL) {
                if (umber_studio_pointer(b->studio, 1, UMBER_STUDIO_PTR_WHEEL,
                                         ev->wheel.mouse_x * pop_vx, ev->wheel.mouse_y * pop_vy, -ev->wheel.y)) {
                    pop_redraw = true;
                }
            } else if (ev->type == SDL_EVENT_TEXT_INPUT && ev->text.text != NULL) {
                if (umber_studio_text_input(b->studio, ev->text.text)) {
                    pop_redraw = true;
                }
            } else if (ev->type == SDL_EVENT_KEY_DOWN) {
                if (ev->key.key == SDLK_F12) {
                    mzt_studio_bridge_set_active(b, false);
                    if (rnd != NULL) mzt_renderer_sync_studio_recording(rnd);
                    mzt_studio_bridge_sync(b, ui, rnd, win_w, win_h);
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
                int mods = sdl_mods_to_studio(ev->key.mod);
                int k = umber_studio_sdl_map_key(ev->key.key, ev->key.mod);
                if (k != UMBER_STUDIO_KEY_NONE && umber_studio_key(b->studio, k, mods)) {
                    if (pop_sdl != NULL && !umber_studio_text_focused(b->studio)) {
                        SDL_StopTextInput(pop_sdl);
                    }
                    pop_redraw = true;
                }
            }
            if (mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h)) {
                main_redraw = true;
                pop_redraw = false; /* apply_actions already redrew pop-out */
            }
            if (pop_redraw && b->popout_open) {
                mzt_studio_bridge_draw_popout(b);
            }
            if (out_consumed != NULL) *out_consumed = true;
            return main_redraw;
        }
    }

    /* Mouse leave updates hover without stealing the event. */
    if (ev->type == SDL_EVENT_WINDOW_MOUSE_LEAVE) {
        b->swallow_app_mouse_up = false;
        (void)umber_studio_pointer(b->studio, 0, UMBER_STUDIO_PTR_LEAVE, 0.0f, 0.0f, 0.0f);
        (void)umber_studio_pins_pointer(b->pins, b->studio, UMBER_STUDIO_PTR_LEAVE, 0.0f, 0.0f, NULL);
        return false;
    }

    bool sensitive = mzt_ui_surface_is_sensitive(ui);
    if (sensitive && b->pins != NULL &&
        (b->pins_visible || umber_studio_pins_armed(b->pins) != 0 ||
         umber_studio_pins_open_index(b->pins) >= 0 ||
         umber_studio_pins_pending_shot(b->pins) >= 0)) {
        suppress_pins_on_sensitive(b, ui, main_win);
    }

    /* 3. Global Studio & Pin visibility toggle hotkeys (F12 / F9). */
    bool plain_mod = (ev->type == SDL_EVENT_KEY_DOWN || ev->type == SDL_EVENT_KEY_UP) &&
                     (ev->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI | SDL_KMOD_SHIFT)) == 0;
    bool capture_kb = mzt_ui_is_capturing_keybind(ui) && !pins_effective_visible(b);
    if (ev->type == SDL_EVENT_KEY_DOWN) {
        if (ev->key.key == SDLK_F12 && !mzt_ui_overlay_active(ui)) {
            mzt_studio_bridge_set_active(b, !b->active);
            if (rnd != NULL) mzt_renderer_sync_studio_recording(rnd);
            mzt_studio_bridge_sync(b, ui, rnd, win_w, win_h);
            if (out_consumed != NULL) *out_consumed = true;
            return true;
        }
        if (ev->key.key == SDLK_F9 && !ev->key.repeat) b->pin_key_down = plain_mod && !capture_kb;
        if (ev->key.key == SDLK_F9 && b->pin_key_down) {
            if (out_consumed != NULL) *out_consumed = true;
            if (ev->key.repeat) return false;
            return mzt_studio_bridge_toggle_pins_for_ui(b, ui, main_win);
        }
    } else if (ev->type == SDL_EVENT_KEY_UP) {
        if (ev->key.key == SDLK_F12 && !mzt_ui_overlay_active(ui)) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
        if (ev->key.key == SDLK_F9 && b->pin_key_down) {
            b->pin_key_down = false;
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
    }

    bool pins_vis = !sensitive && pins_effective_visible(b);
    bool pin_card_open = pins_vis && (umber_studio_pins_open_index(b->pins) >= 0);
    bool pins_armed = pins_vis && (umber_studio_pins_armed(b->pins) != 0);

    /* 4. Open Pin card keyboard / text / IME / paste swallow unconditionally. */
    if (pin_card_open) {
        if (ev->type == SDL_EVENT_TEXT_INPUT) {
            if (ev->text.text != NULL &&
                umber_studio_pins_text_input(b->pins, ev->text.text) != UMBER_STUDIO_PIN_EV_NONE) {
                b->pins_dirty_save = true;
            }
            if (out_consumed != NULL) *out_consumed = true;
            return true;
        }
        if (ev->type == SDL_EVENT_TEXT_EDITING) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
        if (ev->type == SDL_EVENT_KEY_DOWN) {
            bool redraw = false;
            bool ctrl = (ev->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
            if (ctrl && ev->key.key == SDLK_V) {
                paste_clipboard_to_pin(b);
                redraw = true;
            } else {
                int mods = sdl_mods_to_studio(ev->key.mod);
                int k = umber_studio_sdl_map_key(ev->key.key, ev->key.mod);
                if (k != UMBER_STUDIO_KEY_NONE) {
                    int pev = umber_studio_pins_key(b->pins, k, mods);
                    if (pev == UMBER_STUDIO_PIN_EV_SAVED) {
                        (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
                        (void)umber_studio_pins_set_open(b->pins, -1);
                        sync_main_window_text_input(b, ui, main_win);
                        redraw = true;
                    } else if (pev == UMBER_STUDIO_PIN_EV_CLOSED) {
                        if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
                        sync_main_window_text_input(b, ui, main_win);
                        redraw = true;
                    } else if (pev == UMBER_STUDIO_PIN_EV_CONSUMED) {
                        b->pins_dirty_save = true;
                        redraw = true;
                    }
                }
            }
            if (out_consumed != NULL) *out_consumed = true;
            return redraw;
        }
        if (ev->type == SDL_EVENT_KEY_UP) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
    }

    /* 5. Armed pin placement mode: Escape cancels cleanly, all other keys swallowed. */
    if (pins_armed) {
        if (ev->type == SDL_EVENT_KEY_DOWN) {
            if (out_consumed != NULL) *out_consumed = true;
            if (ev->key.key == SDLK_ESCAPE) {
                close_pins_overlay_ui(b, ui, main_win);
                return true;
            }
            return false;
        }
        if (ev->type == SDL_EVENT_KEY_UP ||
            ev->type == SDL_EVENT_TEXT_INPUT ||
            ev->type == SDL_EVENT_TEXT_EDITING) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
    }

    /* 6. Studio keyboard / inline readout text input / help modal. */
    if (b->active) {
        bool st_text = (umber_studio_text_focused(b->studio) != 0);
        bool st_help = (umber_studio_help_open(b->studio) != 0);
        if (ev->type == SDL_EVENT_TEXT_INPUT) {
            if (st_text) {
                bool redraw = false;
                if (ev->text.text != NULL && umber_studio_text_input(b->studio, ev->text.text)) {
                    (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
                    redraw = true;
                }
                if (out_consumed != NULL) *out_consumed = true;
                return redraw;
            }
            if (ev->text.text != NULL && strcmp(ev->text.text, "?") == 0 && !pins_armed) {
                if (umber_studio_text_input(b->studio, ev->text.text)) {
                    (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
            }
            if (st_help) {
                if (out_consumed != NULL) *out_consumed = true;
                return false;
            }
        }
        if (ev->type == SDL_EVENT_TEXT_EDITING && (st_text || st_help)) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
        if (ev->type == SDL_EVENT_KEY_DOWN) {
            int mods = sdl_mods_to_studio(ev->key.mod);
            int k = umber_studio_sdl_map_key(ev->key.key, ev->key.mod);
            if (st_text || st_help) {
                bool redraw = false;
                if (k != UMBER_STUDIO_KEY_NONE && umber_studio_key(b->studio, k, mods)) {
                    if (main_win != NULL && !umber_studio_text_focused(b->studio)) {
                        SDL_StopTextInput(main_win);
                    }
                    (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
                    redraw = true;
                }
                if (out_consumed != NULL) *out_consumed = true;
                return redraw;
            }
            if (k != UMBER_STUDIO_KEY_NONE) {
                bool is_studio_shortcut =
                    (k == UMBER_STUDIO_KEY_HELP || k == UMBER_STUDIO_KEY_BOXES ||
                     k == UMBER_STUDIO_KEY_SAVE || k == UMBER_STUDIO_KEY_UNDO ||
                     k == UMBER_STUDIO_KEY_POPOUT || k == UMBER_STUDIO_KEY_ISOLATE);
                if (umber_studio_key_focused(b->studio) || is_studio_shortcut) {
                    if (umber_studio_key(b->studio, k, mods)) {
                        if (main_win != NULL && !umber_studio_text_focused(b->studio)) {
                            SDL_StopTextInput(main_win);
                        }
                        (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
                        if (out_consumed != NULL) *out_consumed = true;
                        return true;
                    }
                }
            }
        }
        if (ev->type == SDL_EVENT_KEY_UP && (st_text || st_help)) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
    }

    /* 7. Pointer events: ALL buttons (left/right/middle), wheel, and motion. */
    bool is_mouse_ev = false;
    bool is_other_btn = false;
    int ptr_kind = 0;
    float mx = 0.0f, my = 0.0f, wheel_dy = 0.0f;
    if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        is_mouse_ev = true;
        mx = ev->button.x;
        my = ev->button.y;
        if (ev->button.button == SDL_BUTTON_LEFT) {
            ptr_kind = UMBER_STUDIO_PTR_DOWN;
        } else {
            is_other_btn = true;
        }
    } else if (ev->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        is_mouse_ev = true;
        mx = ev->button.x;
        my = ev->button.y;
        if (ev->button.button == SDL_BUTTON_LEFT) {
            if (b->swallow_app_mouse_up) {
                b->swallow_app_mouse_up = false;
                if (out_consumed != NULL) *out_consumed = true;
                return false;
            }
            ptr_kind = UMBER_STUDIO_PTR_UP;
        } else {
            is_other_btn = true;
        }
    } else if (ev->type == SDL_EVENT_MOUSE_MOTION) {
        is_mouse_ev = true;
        ptr_kind = UMBER_STUDIO_PTR_MOVE;
        mx = ev->motion.x;
        my = ev->motion.y;
    } else if (ev->type == SDL_EVENT_MOUSE_WHEEL) {
        is_mouse_ev = true;
        ptr_kind = UMBER_STUDIO_PTR_WHEEL;
        mx = ev->wheel.mouse_x;
        my = ev->wheel.mouse_y;
        wheel_dy = -ev->wheel.y;
    }
    if (!is_mouse_ev) return false;

    umber_studio_layout lay;
    mzt_studio_bridge_compute_layout(b, win_w, win_h, &lay);
    int in_win_panel = (b->active && !b->popout_open) ? 1 : 0;
    float lx = mx, ly = my;
    int target = umber_studio_window_to_canvas(&lay, in_win_panel, mx, my, &lx, &ly);
    int cw = (int)lroundf(lay.canvas_rect.w > 1.0f ? lay.canvas_rect.w : (float)win_w);
    int ch = (int)lroundf(lay.canvas_rect.h > 1.0f ? lay.canvas_rect.h : (float)win_h);

    bool over_open_card = false;
    if (pin_card_open) {
        umber_studio_pin_card_view cv;
        if (umber_studio_pins_card_view(b->pins, &cv) &&
            umber_rect_contains_pixel(cv.card_box, mx, my)) {
            over_open_card = true;
        }
    }
    bool pin_dragging = pins_vis && (umber_studio_pins_dragging(b->pins) != 0);
    bool in_studio_panel = (in_win_panel != 0 && target == UMBER_STUDIO_TARGET_PANEL);

    /* 7a. Armed pin mode: swallow ALL mouse buttons, wheel, and motion outside Studio panel. */
    if (pins_armed) {
        if (!in_studio_panel || over_open_card || pin_dragging) {
            bool redraw = false;
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN || ptr_kind == UMBER_STUDIO_PTR_UP ||
                ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                redraw = dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win);
            }
            umber_studio_sdl_apply_cursor(&b->cursors,
                umber_studio_pins_open_index(b->pins) >= 0
                    ? UMBER_STUDIO_CURSOR_DEFAULT : UMBER_STUDIO_CURSOR_CROSSHAIR);
            if (out_consumed != NULL) *out_consumed = true;
            return redraw || (over_open_card && ptr_kind == UMBER_STUDIO_PTR_MOVE);
        }
    }

    /* 7b. Open pin card (when visible and not armed): swallow wheel, non-left buttons,
     * card interactions, and close cleanly on outside canvas click without leaking to app. */
    if (pin_card_open) {
        if (is_other_btn || ptr_kind == UMBER_STUDIO_PTR_WHEEL) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
        if (over_open_card) {
            bool redraw = false;
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN || ptr_kind == UMBER_STUDIO_PTR_UP ||
                ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                redraw = dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win);
            }
            if (out_consumed != NULL) *out_consumed = true;
            return redraw || (ptr_kind == UMBER_STUDIO_PTR_MOVE);
        }
        if (!in_studio_panel || pin_dragging) {
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN || ptr_kind == UMBER_STUDIO_PTR_UP ||
                ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                if (dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win)) {
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
            }
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN) {
                (void)umber_studio_pins_set_open(b->pins, -1);
                sync_main_window_text_input(b, ui, main_win);
                if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
                b->swallow_app_mouse_up = true;
                if (out_consumed != NULL) *out_consumed = true;
                return true;
            }
        }
    }

    /* 7c. Visible pin badges & active badge drag (gated on pins_vis). */
    if (pins_vis && (pin_dragging || umber_studio_pins_count(b->pins) > 0)) {
        if (pin_dragging) {
            if (ptr_kind == UMBER_STUDIO_PTR_UP || ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                (void)dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win);
            }
            if (out_consumed != NULL) *out_consumed = true;
            return true;
        }
        if (!in_studio_panel) {
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN || ptr_kind == UMBER_STUDIO_PTR_UP ||
                ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                if (dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win)) {
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
            } else if (is_other_btn && umber_studio_pins_hit_test(b->pins, mx, my) >= 0) {
                if (out_consumed != NULL) *out_consumed = true;
                return false;
            }
        }
    }

    /* 7d. Studio panel pointer routing (all buttons + wheel inside panel/help/drag swallowed). */
    if (b->active) {
        bool route_to_studio = umber_studio_dragging(b->studio) ||
                               umber_studio_help_open(b->studio) ||
                               in_studio_panel;
        if (route_to_studio) {
            if (is_other_btn) {
                if (out_consumed != NULL) *out_consumed = true;
                return false;
            }
            int hit_redraw = umber_studio_pointer(b->studio, 0, ptr_kind, mx, my, wheel_dy);
            umber_studio_sdl_apply_cursor(&b->cursors, umber_studio_cursor_hint(b->studio));
            if (main_win != NULL) {
                if (umber_studio_text_focused(b->studio)) SDL_StartTextInput(main_win);
                else if (ptr_kind == UMBER_STUDIO_PTR_DOWN) SDL_StopTextInput(main_win);
            }
            bool act_changed = mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
            if (out_consumed != NULL) *out_consumed = true;
            return hit_redraw != 0 || act_changed;
        }

        if (target == UMBER_STUDIO_TARGET_WORKSPACE && ev->type != SDL_EVENT_MOUSE_MOTION) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }

        /* 7e. Isolate workbench toolbar, backdrop swatches, and stage pan interaction. */
        if (b->isolate != NULL && umber_studio_isolate_active(b->isolate) && target == UMBER_STUDIO_TARGET_CANVAS) {
            float sx = b->scale_x > 0.0f ? b->scale_x : 1.0f;
            float sy = b->scale_y > 0.0f ? b->scale_y : 1.0f;
            float px_x = mx * sx;
            float px_y = my * sy;
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN) {
                for (int i = b->iso_hit_count - 1; i >= 0; --i) {
                    if (umber_rect_contains_pixel(b->iso_hits[i].box, px_x, px_y)) {
                        switch (b->iso_hits[i].kind) {
                        case MZT_ISO_HIT_CLOSE:
                            umber_studio_push_action(b->studio, UMBER_STUDIO_ACT_ISOLATE_TOGGLE, 0, "", "", "", "", 0);
                            break;
                        case MZT_ISO_HIT_ZOOM:
                            umber_studio_push_action(b->studio, UMBER_STUDIO_ACT_ISOLATE_ZOOM, 0, "", "", "", "", b->iso_hits[i].arg);
                            break;
                        case MZT_ISO_HIT_PLAY:
                            umber_studio_push_action(b->studio, UMBER_STUDIO_ACT_ISOLATE_PLAY, 0, "", "", "", "", -1);
                            break;
                        case MZT_ISO_HIT_BOXES:
                            umber_studio_push_action(b->studio, UMBER_STUDIO_ACT_ISOLATE_OVERLAY, 0, "", "boxes", "", "boxes", -1);
                            break;
                        case MZT_ISO_HIT_PASSES:
                            umber_studio_push_action(b->studio, UMBER_STUDIO_ACT_ISOLATE_OVERLAY, 0, "", "passes", "", "passes", -1);
                            break;
                        case MZT_ISO_HIT_BACKDROP:
                            umber_studio_push_action(b->studio, UMBER_STUDIO_ACT_ISOLATE_BACKDROP, 0, "", "", "", "", b->iso_hits[i].arg);
                            break;
                        default:
                            break;
                        }
                        (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
                        if (out_consumed != NULL) *out_consumed = true;
                        return true;
                    }
                }
                if (umber_rect_contains_pixel(b->isolate_stage_px, px_x, px_y)) {
                    b->isolate_pan_dragging = true;
                    b->isolate_pan_last_x = mx;
                    b->isolate_pan_last_y = my;
                    if (out_consumed != NULL) *out_consumed = true;
                    return false;
                }
            } else if (ptr_kind == UMBER_STUDIO_PTR_MOVE && b->isolate_pan_dragging) {
                float dx = mx - b->isolate_pan_last_x;
                float dy = my - b->isolate_pan_last_y;
                b->isolate_pan_last_x = mx;
                b->isolate_pan_last_y = my;
                umber_studio_isolate_pan_by(b->isolate, dx, dy);
                if (out_consumed != NULL) *out_consumed = true;
                return true;
            } else if (ptr_kind == UMBER_STUDIO_PTR_UP && b->isolate_pan_dragging) {
                b->isolate_pan_dragging = false;
                if (out_consumed != NULL) *out_consumed = true;
                return false;
            } else if (ptr_kind == UMBER_STUDIO_PTR_WHEEL) {
                int cur_z = umber_studio_isolate_zoom(b->isolate);
                int next_z = wheel_dy < 0.0f ? (cur_z + 1) : (cur_z - 1);
                if (next_z < UMBER_STUDIO_ZOOM_1X) next_z = UMBER_STUDIO_ZOOM_1X;
                if (next_z > UMBER_STUDIO_ZOOM_3X) next_z = UMBER_STUDIO_ZOOM_3X;
                if (next_z != cur_z) {
                    umber_studio_isolate_set_zoom(b->isolate, next_z);
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
            }
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }

        /* Interactive element picking in the app canvas while Studio is open. */
        if (ptr_kind == UMBER_STUDIO_PTR_DOWN && target == UMBER_STUDIO_TARGET_CANVAS && !pins_armed) {
            uint64_t nid = 0ULL;
            gishur_rect nr = {0};
            if (mzt_ui_hit_test_node(ui, lx, ly, &nid, &nr)) {
                mzt_studio_bridge_select_node(b, ui, nid, true);
                mzt_studio_bridge_sync(b, ui, rnd, win_w, win_h);
                if (b->popout_open) mzt_studio_bridge_draw_popout(b);
                /* On the Element tab, clicking inspects without accidentally mutating app state. */
                if (strcmp(b->active_tab, "element") == 0) {
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
            }
        }
    }

    return false;
}

/* ==================== Isolate Workbench Renderer ==================== */

static void iso_record_hit(mzt_studio_bridge *b, mzt_iso_hit_kind kind, int arg, umber_rect box) {
    if (b == NULL || b->iso_hit_count >= MZT_ISO_MAX_HITS) return;
    b->iso_hits[b->iso_hit_count++] = (mzt_iso_hit){.kind = kind, .arg = arg, .box = box};
}

static void iso_draw_chip(mzt_studio_bridge *b, const umber_studio_canvas_ops *ops, float d,
                          umber_rect box, const char *label, bool active,
                          mzt_iso_hit_kind hit_kind, int arg, bool record_hits) {
    uint32_t bg = active ? MZT_RGBA(54, 72, 98, 255) : MZT_RGBA(34, 39, 49, 255);
    uint32_t bd = active ? MZT_RGBA(134, 178, 242, 255) : MZT_RGBA(66, 74, 88, 255);
    uint32_t fg = active ? MZT_RGBA(244, 248, 254, 255) : MZT_RGBA(206, 214, 228, 255);
    float hair = fmaxf(1.0f, roundf(d));
    ops->fill(ops->user, box.x, box.y, box.w, box.h, 4.0f * d, bg);
    ops->border(ops->user, box.x, box.y, box.w, box.h, hair, 4.0f * d, bd);
    int sz = (int)lroundf(11.0f * d);
    int wt = active ? 600 : 400;
    float tw = umber_studio_measure_ui(b->studio, sz, wt, label, -1);
    float tx = box.x + fmaxf(4.0f * d, (box.w - tw) * 0.5f);
    ops->text_ui(ops->user, tx, box.y, box.h, (float)sz, wt, fg, label, (uint32_t)strlen(label));
    if (record_hits && hit_kind != MZT_ISO_HIT_NONE) {
        iso_record_hit(b, hit_kind, arg, box);
    }
}

static void draw_isolate_workbench(mzt_studio_bridge *b, const mzt_ui *ui,
                                   const umber_studio_canvas_ops *ops,
                                   umber_rect canvas_log, float sx, float sy, bool worker_ro) {
    if (b == NULL || b->isolate == NULL || ops == NULL || !umber_studio_isolate_active(b->isolate)) {
        return;
    }
    float d = sy > 0.0f ? sy : 1.0f;
    float hair = fmaxf(1.0f, roundf(d));
    if (!worker_ro) {
        b->iso_hit_count = 0;
    }

    umber_rect cpx = {
        floorf(canvas_log.x * sx + 0.5f),
        floorf(canvas_log.y * sy + 0.5f),
        floorf(canvas_log.w * sx + 0.5f),
        floorf(canvas_log.h * sy + 0.5f),
    };
    if (cpx.w < 64.0f || cpx.h < 64.0f) return;

    int kind = umber_studio_isolate_backdrop(b->isolate);
    int playing = umber_studio_isolate_playing(b->isolate);
    if (!worker_ro && kind == UMBER_STUDIO_BG_SCROLLING && playing) {
        double now = mzt_now_ms();
        if (b->isolate_last_tick_ms > 0.0) {
            float dt = (float)((now - b->isolate_last_tick_ms) * 0.001);
            if (dt > 0.0f && dt < 0.25f) {
                umber_studio_isolate_tick(b->isolate, dt);
            }
        }
        b->isolate_last_tick_ms = now;
    }

    int32_t cclip[4] = {(int32_t)cpx.x, (int32_t)cpx.y, (int32_t)cpx.w, (int32_t)cpx.h};
    ops->clip(ops->user, cclip);

    /* Top Isolate Workbench Toolbar + 8-backdrop miniature swatch strip */
    float pad = roundf(8.0f * d);
    float row_h = roundf(24.0f * d);
    float sw_avail = fmaxf(120.0f * d, cpx.w - 2.0f * pad);
    umber_rect sw_rects[UMBER_STUDIO_BACKDROP_COUNT];
    umber_rect cap_rect = {0};
    (void)umber_studio_isolate_swatch_layout(cpx.x + pad, cpx.y + pad + row_h + roundf(6.0f * d),
                                             sw_avail, d, sw_rects, &cap_rect, NULL, NULL);
    float header_h = (cap_rect.y + cap_rect.h + pad) - cpx.y;
    if (header_h > cpx.h * 0.5f) header_h = cpx.h * 0.5f;

    ops->fill(ops->user, cpx.x, cpx.y, cpx.w, header_h, 0.0f, MZT_RGBA(18, 21, 28, 248));
    ops->fill(ops->user, cpx.x, cpx.y + header_h - hair, cpx.w, hair, 0.0f, MZT_RGBA(64, 74, 92, 255));

    char target_name[128] = "root";
    if (b->isolate_kind[0] != '\0') {
        snprintf(target_name, sizeof(target_name), "%s", b->isolate_kind);
    } else {
        (void)mzt_ui_node_label(b->selected_node_id != 0ULL ? b->selected_node_id : 1ULL,
                                target_name, sizeof(target_name));
    }
    char title[160];
    snprintf(title, sizeof(title), "Isolate: %s", target_name);
    ops->text_ui(ops->user, cpx.x + pad, cpx.y + pad, row_h, 12.5f * d, 700,
                 MZT_RGBA(240, 245, 255, 255), title, (uint32_t)strlen(title));

    float gap = roundf(4.0f * d);
    float rx = cpx.x + cpx.w - pad;
    float cw_close = roundf(46.0f * d);
    rx -= cw_close;
    iso_draw_chip(b, ops, d, (umber_rect){rx, cpx.y + pad, cw_close, row_h}, "Close", false, MZT_ISO_HIT_CLOSE, 0, !worker_ro);

    int show_boxes = 0, show_passes = 0;
    umber_studio_isolate_overlays(b->isolate, &show_boxes, &show_passes);
    float cw_pass = roundf(48.0f * d);
    rx -= cw_pass + gap;
    iso_draw_chip(b, ops, d, (umber_rect){rx, cpx.y + pad, cw_pass, row_h}, "Pass", show_passes != 0, MZT_ISO_HIT_PASSES, 0, !worker_ro);

    float cw_box = roundf(44.0f * d);
    rx -= cw_box + gap;
    iso_draw_chip(b, ops, d, (umber_rect){rx, cpx.y + pad, cw_box, row_h}, "Box", show_boxes != 0, MZT_ISO_HIT_BOXES, 0, !worker_ro);

    float cw_play = roundf(46.0f * d);
    rx -= cw_play + gap;
    iso_draw_chip(b, ops, d, (umber_rect){rx, cpx.y + pad, cw_play, row_h},
                  playing ? "Pause" : "Play", playing != 0, MZT_ISO_HIT_PLAY, 0, !worker_ro);

    int cur_zoom = umber_studio_isolate_zoom(b->isolate);
    static const char *const ZLABELS[3] = {"1x", "2x", "3x"};
    float cw_z = roundf(28.0f * d);
    for (int zi = 2; zi >= 0; --zi) {
        rx -= cw_z + gap;
        iso_draw_chip(b, ops, d, (umber_rect){rx, cpx.y + pad, cw_z, row_h},
                      ZLABELS[zi], cur_zoom == zi, MZT_ISO_HIT_ZOOM, zi, !worker_ro);
    }

    (void)umber_studio_isolate_draw_swatches(b->isolate, b->studio, ops,
                                             cpx.x + pad, cpx.y + pad + row_h + roundf(6.0f * d),
                                             sw_avail, d, -1);
    if (!worker_ro) {
        for (int bi = 0; bi < UMBER_STUDIO_BACKDROP_COUNT; ++bi) {
            iso_record_hit(b, MZT_ISO_HIT_BACKDROP, bi, sw_rects[bi]);
        }
    }

    /* Stage region below toolbar & swatches */
    umber_rect stage = {cpx.x, cpx.y + header_h, cpx.w, fmaxf(1.0f, cpx.h - header_h)};
    if (!worker_ro) {
        b->isolate_stage_px = stage;
    }
    int32_t sclip[4] = {(int32_t)stage.x, (int32_t)stage.y, (int32_t)stage.w, (int32_t)stage.h};
    ops->clip(ops->user, sclip);

    float pan_x = 0.0f, pan_y = 0.0f;
    umber_studio_isolate_pan_get(b->isolate, &pan_x, &pan_y);
    float stage_log_w = fmaxf(1.0f, stage.w / sx);
    float stage_log_h = fmaxf(1.0f, stage.h / sy);

    bool need_bg = !worker_ro && (b->isolate_bg == NULL ||
                    b->isolate_bg_kind != kind ||
                    fabsf(b->isolate_bg_w - stage_log_w) > 1.0f ||
                    fabsf(b->isolate_bg_h - stage_log_h) > 1.0f ||
                    (kind != UMBER_STUDIO_BG_SCROLLING &&
                     (fabsf(b->isolate_bg_pan_x - pan_x) > 0.5f || fabsf(b->isolate_bg_pan_y - pan_y) > 0.5f)));
    if (need_bg) {
        if (b->isolate_bg != NULL) {
            umber_studio_backdrop_release(b->isolate_bg);
            b->isolate_bg = NULL;
        }
        b->isolate_bg_rev++;
        b->isolate_bg = umber_studio_backdrop_build(kind, stage_log_w, stage_log_h, pan_x, pan_y,
                                                    MZT_STUDIO_UI_FAMILY, b->isolate_bg_rev, 1024);
        b->isolate_bg_kind = kind;
        b->isolate_bg_w = stage_log_w;
        b->isolate_bg_h = stage_log_h;
        b->isolate_bg_pan_x = pan_x;
        b->isolate_bg_pan_y = pan_y;
    }

    int bg_emitted = 0;
    if (b->isolate_bg != NULL) {
        umber_studio_backdrop_pan bpan = umber_studio_backdrop_scroll_phase(pan_x, pan_y);
        int ncmds = umber_studio_backdrop_count(b->isolate_bg);
        for (int i = 0; i < ncmds; ++i) {
            umber_command raw;
            if (!umber_studio_backdrop_visible(b->isolate_bg, bpan, i, &raw)) continue;
            umber_command sc = umber_studio_backdrop_scale_cmd(raw, sy, stage.x, stage.y, 0U);
            if (sc.kind == UMBER_FILL) {
                ops->fill(ops->user, sc.x, sc.y, sc.w, sc.h, 0.0f, sc.colour);
                bg_emitted++;
            } else if (sc.kind == UMBER_GRADIENT && ops->gradient != NULL) {
                ops->gradient(ops->user, sc.x, sc.y, sc.w, sc.h, 0.0f, sc.colour, sc.colour2, sc.p[0]);
                bg_emitted++;
            } else if (sc.kind == UMBER_TEXT && sc.text != NULL && sc.length > 0U) {
                ops->text_ui(ops->user, sc.x, sc.y, sc.h, sc.p[0], (int)lroundf(sc.p[1]),
                             sc.colour, sc.text, sc.length);
                bg_emitted++;
            }
        }
    }

    /* Live zoomed/panned target preview centered on stage */
    float targ_w = b->isolate_targ_w >= 4.0f ? b->isolate_targ_w : 180.0f;
    float targ_h = b->isolate_targ_h >= 4.0f ? b->isolate_targ_h : 96.0f;
    if (!worker_ro) {
        gishur_box nb = {0};
        targ_w = 180.0f;
        targ_h = 96.0f;
        if (ui != NULL && mzt_ui_find_node_box(ui, b->selected_node_id != 0ULL ? b->selected_node_id : 1ULL, &nb) &&
            nb.width >= 4.0f && nb.height >= 4.0f) {
            targ_w = nb.width;
            targ_h = nb.height;
        }
        b->isolate_targ_w = targ_w;
        b->isolate_targ_h = targ_h;
    }
    float zoom = umber_studio_isolate_zoom_scale(b->isolate);
    float max_pw = stage.w * 0.82f;
    float max_ph = stage.h * 0.72f;
    float draw_w = targ_w * sx * zoom;
    float draw_h = targ_h * sy * zoom;
    if (draw_w > max_pw || draw_h > max_ph) {
        float fit = fminf(max_pw / fmaxf(1.0f, draw_w), max_ph / fmaxf(1.0f, draw_h));
        draw_w *= fit;
        draw_h *= fit;
    }
    float ox = (kind == UMBER_STUDIO_BG_SCROLLING) ? 0.0f : pan_x * sx;
    float oy = (kind == UMBER_STUDIO_BG_SCROLLING) ? 0.0f : pan_y * sy;
    float px0 = floorf(stage.x + (stage.w - draw_w) * 0.5f + ox + 0.5f);
    float py0 = floorf(stage.y + (stage.h - draw_h) * 0.5f + oy + 0.5f);
    int hc = umber_studio_isolate_high_contrast(b->isolate);
    int appear = umber_studio_isolate_appearance(b->isolate);
    uint32_t card_bg = (appear == UMBER_STUDIO_APPEAR_LIGHT) ? MZT_RGBA(246, 245, 244, 245)
                     : MZT_RGBA(32, 36, 44, 240);
    if (ops->shadow != NULL) {
        ops->shadow(ops->user, px0, py0 + 4.0f * d, draw_w, draw_h, 6.0f * d, 16.0f * d, MZT_RGBA(0, 0, 0, 140));
    }
    ops->fill(ops->user, px0, py0, draw_w, draw_h, 6.0f * d, card_bg);
    if (b->thumb_uploaded && ops->image != NULL) {
        ops->image(ops->user, px0, py0, draw_w, draw_h, MZT_STUDIO_THUMB_IMAGE_REF, 0xFFFFFFFFU);
    } else {
        char info[96];
        snprintf(info, sizeof(info), "%s (%.0fx%.0f @ %dx)", target_name, (double)targ_w, (double)targ_h, (int)lroundf(zoom));
        uint32_t tfg = (appear == UMBER_STUDIO_APPEAR_LIGHT) ? MZT_RGBA(28, 30, 36, 255) : MZT_RGBA(232, 238, 248, 255);
        ops->text_mono(ops->user, px0 + 8.0f * d, py0, draw_h, 11.5f * d, 500, tfg, info, (uint32_t)strlen(info));
    }
    ops->border(ops->user, px0, py0, draw_w, draw_h, hc ? fmaxf(2.0f, roundf(2.0f * d)) : hair, 6.0f * d,
                hc ? MZT_RGBA(255, 255, 255, 255) : MZT_RGBA(116, 174, 248, 255));

    if (show_boxes) {
        float off = roundf(3.0f * d);
        ops->border(ops->user, px0 - off, py0 - off, draw_w + 2.0f * off, draw_h + 2.0f * off,
                    hair, 2.0f * d, MZT_RGBA(245, 196, 70, 230));
    }

    if (show_passes) {
        char lines[4][128];
        const char *gstr = (b->glass_tier == UMBER_GLASS_FALLBACK) ? "fallback"
                         : (b->glass_tier == UMBER_GLASS_REDUCED ? "reduced" : "full");
        int nlines = umber_studio_isolate_format_telemetry(b->isolate_has_rec ? &b->isolate_last_rec : NULL,
                                                           NULL, gstr, bg_emitted, 1, lines, 4);
        if (nlines > 0) {
            float lh = roundf(15.0f * d);
            float hpad = roundf(8.0f * d);
            float hud_h = (float)nlines * lh + 2.0f * hpad;
            float hud_w = fminf(stage.w - 2.0f * pad, roundf(380.0f * d));
            float hx = stage.x + pad;
            float hy = stage.y + stage.h - pad - hud_h;
            ops->fill(ops->user, hx, hy, hud_w, hud_h, 6.0f * d, MZT_RGBA(16, 19, 25, 228));
            ops->border(ops->user, hx, hy, hud_w, hud_h, hair, 6.0f * d, MZT_RGBA(74, 86, 108, 255));
            for (int li = 0; li < nlines; ++li) {
                ops->text_mono(ops->user, hx + hpad, hy + hpad + (float)li * lh, lh, 10.5f * d, 400,
                               MZT_RGBA(200, 214, 234, 255), lines[li], (uint32_t)strlen(lines[li]));
            }
        }
    }

    ops->clip(ops->user, NULL);
}

/* ==================== Vulkan Overlay Sink Canvas Adapter ==================== */

typedef struct vk_canvas_sink {
    umber_studio_ctx *st;
    umber_overlay_sink *sink;
    uint16_t clip;
} vk_canvas_sink;

static umber_command *vk_sink_cmd(vk_canvas_sink *s, uint16_t kind, float x, float y, float w, float h,
                                  float radius, uint32_t rgba) {
    if (w <= 0.0f || h <= 0.0f) return NULL;
    umber_command *c = umber_overlay_command(s->sink);
    if (c == NULL) return NULL;
    float max_r = 0.5f * fminf(w, h);
    float r = radius > max_r ? max_r : (radius > 0.0f ? radius : 0.0f);
    c->kind = kind;
    c->clip = s->clip;
    c->x = floorf(x + 0.5f);
    c->y = floorf(y + 0.5f);
    c->w = floorf(x + w + 0.5f) - c->x;
    c->h = floorf(y + h + 0.5f) - c->y;
    c->radii[0] = c->radii[1] = c->radii[2] = c->radii[3] = r;
    c->colour = rgba;
    c->plane = UINT16_MAX;
    c->reflect = UMBER_UNREFLECTED;
    return c;
}

static void vk_sink_clip(void *user, const int32_t *rect) {
    vk_canvas_sink *s = (vk_canvas_sink *)user;
    if (rect == NULL) {
        s->clip = 0U;
        return;
    }
    int32_t w = rect[2] > 0 ? rect[2] : 0;
    int32_t h = rect[3] > 0 ? rect[3] : 0;
    s->clip = umber_overlay_clip(s->sink, rect[0], rect[1], w, h);
}

static void vk_sink_fill(void *user, float x, float y, float w, float h, float radius, uint32_t rgba) {
    (void)vk_sink_cmd((vk_canvas_sink *)user, UMBER_FILL, x, y, w, h, radius, rgba);
}

static void vk_sink_border(void *user, float x, float y, float w, float h, float band, float radius, uint32_t rgba) {
    umber_command *c = vk_sink_cmd((vk_canvas_sink *)user, UMBER_BORDER, x, y, w, h, radius, rgba);
    if (c != NULL) c->p[0] = band;
}

static void vk_sink_shadow(void *user, float x, float y, float w, float h, float radius, float blur, uint32_t rgba) {
    umber_command *c = vk_sink_cmd((vk_canvas_sink *)user, UMBER_SHADOW, x, y, w, h, radius, rgba);
    if (c != NULL) c->p[0] = blur;
}

static void vk_sink_gradient(void *user, float x, float y, float w, float h, float radius,
                             uint32_t from, uint32_t to, float angle) {
    umber_command *c = vk_sink_cmd((vk_canvas_sink *)user, UMBER_GRADIENT, x, y, w, h, radius, from);
    if (c != NULL) {
        c->colour2 = to;
        c->p[0] = angle;
    }
}

static void vk_sink_text_impl(void *user, float x, float y, float h, float size, int weight,
                              uint32_t rgba, const char *utf8, uint32_t len, int is_mono) {
    vk_canvas_sink *s = (vk_canvas_sink *)user;
    if (utf8 == NULL || len == 0U || size <= 0.0f) return;
    const char *kept = umber_overlay_text(s->sink, utf8, len);
    if (kept == NULL) return;
    float snapped = ush_snap_font_px(size, 1.0f);
    float w = is_mono
        ? (float)count_utf8_codepoints(utf8, len) * umber_studio_mono_advance(s->st, (int)lroundf(snapped), weight)
        : umber_studio_measure_ui(s->st, (int)lroundf(snapped), weight, utf8, (int)len);
    umber_command *c = vk_sink_cmd(s, UMBER_TEXT, x, y, ceilf(w) + 4.0f, h, 0.0f, rgba);
    if (c == NULL) return;
    c->text = kept;
    c->length = len;
    c->ref = is_mono ? MZT_STUDIO_MONO_FAMILY : MZT_STUDIO_UI_FAMILY;
    c->p[0] = snapped;
    c->p[1] = (float)weight;
    c->p[2] = is_mono ? 1.0f : 0.0f;
}

static void vk_sink_text_ui(void *user, float x, float y, float h, float size, int weight,
                            uint32_t rgba, const char *utf8, uint32_t len) {
    vk_sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 0);
}

static void vk_sink_text_mono(void *user, float x, float y, float h, float size, int weight,
                              uint32_t rgba, const char *utf8, uint32_t len) {
    vk_sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 1);
}

static void vk_sink_image(void *user, float x, float y, float w, float h, uint32_t ref, uint32_t tint) {
    umber_command *c = vk_sink_cmd((vk_canvas_sink *)user, UMBER_IMAGE, x, y, w, h, 0.0f, tint);
    if (c != NULL) c->ref = ref;
}

static umber_studio_canvas_ops make_vk_sink_ops(vk_canvas_sink *state) {
    return (umber_studio_canvas_ops){
        .clip = vk_sink_clip,
        .fill = vk_sink_fill,
        .border = vk_sink_border,
        .shadow = vk_sink_shadow,
        .gradient = vk_sink_gradient,
        .text_ui = vk_sink_text_ui,
        .text_mono = vk_sink_text_mono,
        .image = vk_sink_image,
        .user = state,
    };
}

static void draw_pin_refusal_banner(const mzt_studio_bridge *b, const umber_studio_canvas_ops *ops,
                                    int frame_w, float d) {
    if (b == NULL || ops == NULL || b->pin_refusal[0] == '\0' || frame_w <= 0) {
        return;
    }
    int text_sz = (int)lroundf(13.0f * d);
    float adv = umber_studio_mono_advance(b->studio, text_sz, 700);
    if (!(adv > 0.0f)) {
        adv = 7.5f * d;
    }
    float line = roundf(1.4f * (float)text_sz);
    float inset = roundf(14.0f * d);
    float margin = roundf(8.0f * d);
    int fits = (int)fmaxf(1.0f, ((float)frame_w - 2.0f * margin - 2.0f * inset) / adv);
    size_t len = umber_studio_over_prefix(b->pin_refusal, fits, 0);
    if (len == 0U) {
        return;
    }
    float bw = ceilf((float)len * adv) + 2.0f * inset;
    float bh = line + roundf(10.0f * d);
    float bx = roundf(((float)frame_w - bw) * 0.5f);
    if (bx < margin) {
        bx = margin;
    }
    float hair = fmaxf(1.0f, roundf(d));
    if (ops->shadow != NULL) {
        ops->shadow(ops->user, bx, margin + 2.0f * d, bw, bh, bh * 0.5f, 12.0f * d, MZT_RGBA(0, 0, 0, 120));
    }
    ops->fill(ops->user, bx, margin, bw, bh, bh * 0.5f, MZT_RGBA(168, 36, 44, 245));
    ops->border(ops->user, bx, margin, bw, bh, hair, bh * 0.5f, MZT_RGBA(255, 200, 200, 230));
    ops->text_mono(ops->user, bx + inset, margin, bh, (float)text_sz, 700, MZT_RGBA(255, 255, 255, 255),
                   b->pin_refusal, (uint32_t)len);
}

bool mzt_studio_bridge_has_overlay(const mzt_studio_bridge *b) {
    if (b == NULL) return false;
    if (b->active || mzt_studio_bridge_inspector_parts(b) != 0U) return true;
    if (pin_refusal_active(b, (uint64_t)mzt_now_ms())) return true;
    if (!pins_effective_visible(b)) return false;
    return umber_studio_pins_armed(b->pins) != 0 ||
           umber_studio_pins_count(b->pins) > 0 ||
           umber_studio_pins_open_index(b->pins) >= 0;
}

static void noop_clip(void *u, const int32_t *r) { (void)u; (void)r; }
static void noop_fill(void *u, float x, float y, float w, float h, float r, uint32_t c) {
    (void)u; (void)x; (void)y; (void)w; (void)h; (void)r; (void)c;
}
static void noop_border(void *u, float x, float y, float w, float h, float b, float r, uint32_t c) {
    (void)u; (void)x; (void)y; (void)w; (void)h; (void)b; (void)r; (void)c;
}
static void noop_shadow(void *u, float x, float y, float w, float h, float r, float bl, uint32_t c) {
    (void)u; (void)x; (void)y; (void)w; (void)h; (void)r; (void)bl; (void)c;
}
static void noop_gradient(void *u, float x, float y, float w, float h, float r, uint32_t f, uint32_t t, float a) {
    (void)u; (void)x; (void)y; (void)w; (void)h; (void)r; (void)f; (void)t; (void)a;
}
static void noop_text(void *u, float x, float y, float h, float sz, int wt, uint32_t c, const char *s, uint32_t l) {
    (void)u; (void)x; (void)y; (void)h; (void)sz; (void)wt; (void)c; (void)s; (void)l;
}
static void noop_image(void *u, float x, float y, float w, float h, uint32_t ref, uint32_t tint) {
    (void)u; (void)x; (void)y; (void)w; (void)h; (void)ref; (void)tint;
}

void mzt_studio_bridge_prepare_vk_overlay(mzt_studio_bridge *b, const mzt_ui *ui, int view_w, int view_h) {
    if (b == NULL) return;
    b->vk_overlay_prepared = false;
    if (!mzt_studio_bridge_has_overlay(b)) return;
    uint64_t now_ms = (uint64_t)mzt_now_ms();
    bool sensitive = mzt_ui_surface_is_sensitive(ui);
    bool pins_vis = !sensitive && pins_effective_visible(b);
    bool show_refusal = pin_refusal_active(b, now_ms);
    float sx = b->scale_x > 0.0f ? b->scale_x : 1.0f;
    float d = b->scale_y > 0.0f ? b->scale_y : 1.0f;
    int log_w = b->last_win_w > 0 ? b->last_win_w : (view_w > 0 ? (int)lroundf((float)view_w / sx) : 0);
    int log_h = b->last_win_h > 0 ? b->last_win_h : (view_h > 0 ? (int)lroundf((float)view_h / d) : 0);
    umber_rect canvas = mzt_studio_bridge_canvas_rect(b, log_w, log_h);
    if (ui != NULL && pins_vis) {
        int cw = (int)lroundf(canvas.w > 1.0f ? canvas.w : (float)log_w);
        int ch = (int)lroundf(canvas.h > 1.0f ? canvas.h : (float)log_h);
        mzt_studio_bridge_resolve_pins(b, ui, cw, ch);
    }
    if (b->active && b->isolate != NULL && umber_studio_isolate_active(b->isolate)) {
        umber_studio_canvas_ops noop_ops = {
            .clip = noop_clip,
            .fill = noop_fill,
            .border = noop_border,
            .shadow = noop_shadow,
            .gradient = noop_gradient,
            .text_ui = noop_text,
            .text_mono = noop_text,
            .image = noop_image,
            .user = NULL,
        };
        draw_isolate_workbench(b, ui, &noop_ops, canvas, sx, d, false);
    }
    umber_studio_set_clock_and_density(b->studio, now_ms, d);
    b->vk_overlay_now_ms = now_ms;
    b->vk_overlay_pins_vis = pins_vis;
    b->vk_overlay_show_refusal = show_refusal;
    b->vk_overlay_prepared = true;
}

void mzt_studio_bridge_draw_vk_overlay(mzt_studio_bridge *b, const mzt_ui *ui,
                                       const umber_overlay_view *view, umber_overlay_sink *sink) {
    if (b == NULL || view == NULL || sink == NULL) return;
    if (b->in_popout_present) return;
    if (b->overlay_target != NULL && view->target != b->overlay_target) return;
    if (!mzt_studio_bridge_has_overlay(b)) return;

    bool worker_ro = b->vk_overlay_prepared;
    uint64_t now_ms = worker_ro ? b->vk_overlay_now_ms : (uint64_t)mzt_now_ms();
    bool pins_vis = worker_ro ? b->vk_overlay_pins_vis : (!mzt_ui_surface_is_sensitive(ui) && pins_effective_visible(b));
    bool show_refusal = worker_ro ? b->vk_overlay_show_refusal : pin_refusal_active(b, now_ms);
    float sx = b->scale_x > 0.0f ? b->scale_x : 1.0f;
    float d = b->scale_y > 0.0f ? b->scale_y : 1.0f;
    int log_w = b->last_win_w > 0 ? b->last_win_w : (int)lroundf((float)view->width / sx);
    int log_h = b->last_win_h > 0 ? b->last_win_h : (int)lroundf((float)view->height / d);
    umber_rect canvas = mzt_studio_bridge_canvas_rect(b, log_w, log_h);
    if (!worker_ro && ui != NULL && pins_vis) {
        int cw = (int)lroundf(canvas.w > 1.0f ? canvas.w : (float)log_w);
        int ch = (int)lroundf(canvas.h > 1.0f ? canvas.h : (float)log_h);
        mzt_studio_bridge_resolve_pins(b, ui, cw, ch);
    }

    vk_canvas_sink vk_state = {.st = b->studio, .sink = sink, .clip = 0U};
    umber_studio_canvas_ops ops = make_vk_sink_ops(&vk_state);

    /* Stage 0: Isolate Workbench backdrop + zoomed preview + toolbar UNDER panel. */
    if (b->active && b->isolate != NULL && umber_studio_isolate_active(b->isolate)) {
        draw_isolate_workbench(b, worker_ro ? NULL : ui, &ops, canvas, sx, d, worker_ro);
    }

    /* Stage 1: Pin marks & edge tabs UNDER Studio panel. */
    if (pins_vis && umber_studio_pins_count(b->pins) > 0) {
        umber_studio_pins_draw_marks(b->pins, b->studio, &ops, canvas, view->width, view->height, d);
    }

    /* Stage 2: Studio workspace + embedded Inspector (or standalone Inspector if Studio closed). */
    if (!worker_ro) {
        umber_studio_set_clock_and_density(b->studio, now_ms, d);
    }
    if (b->active) {
        umber_studio_draw_overlay(b->studio, view, sink);
    } else if (mzt_studio_bridge_inspector_parts(b) != 0U) {
        umber_inspector *ins = umber_studio_inspector_get(b->studio);
        if (ins != NULL) {
            umber_inspector_style(ins, MZT_STUDIO_INSPECTOR_FAMILY, d);
            umber_inspector_draw(ins, view, sink);
        }
    }

    /* Stage 3: Open pin note card (re-drawing open badge over shadow & under card) + armed banner OVER panel. */
    if (pins_vis && (umber_studio_pins_open_index(b->pins) >= 0 || umber_studio_pins_armed(b->pins))) {
        umber_studio_pins_draw_card(b->pins, b->studio, &ops, canvas, view->width, view->height, d);
    }
    if (show_refusal) {
        draw_pin_refusal_banner(b, &ops, view->width, d);
    }
}

/* ==================== Command-Buffer Canvas Adapter ==================== */

typedef struct cpu_canvas_sink {
    umber_studio_ctx *st;
    umber_command **cmds;
    uint32_t *cmd_count;
    uint32_t *cmd_cap;
    int32_t **clips;
    uint32_t *clip_count;
    uint32_t *clip_cap;
    char **text;
    size_t *text_used;
    size_t *text_cap;
    /* Track command indices that hold text offsets into *text for post-realloc fixup. */
    uint32_t *txt_cmd_indices;
    size_t *txt_offsets;
    uint32_t txt_fixup_count;
    uint32_t txt_fixup_cap;
    uint16_t cur_clip;
    bool oom;
} cpu_canvas_sink;

static umber_command *cpu_sink_alloc_cmd(cpu_canvas_sink *s, uint16_t kind, float x, float y, float w, float h,
                                         float radius, uint32_t rgba) {
    if (s->oom || w <= 0.0f || h <= 0.0f) return NULL;
    if (*s->cmd_count >= *s->cmd_cap) {
        uint32_t ncap = (*s->cmd_cap == 0U) ? 512U : (*s->cmd_cap * 2U);
        umber_command *nc = (umber_command *)realloc(*s->cmds, (size_t)ncap * sizeof(*nc));
        if (nc == NULL) { s->oom = true; return NULL; }
        *s->cmds = nc;
        *s->cmd_cap = ncap;
    }
    umber_command *c = &(*s->cmds)[(*s->cmd_count)++];
    memset(c, 0, sizeof(*c));
    float max_r = 0.5f * fminf(w, h);
    float r = radius > max_r ? max_r : (radius > 0.0f ? radius : 0.0f);
    c->kind = kind;
    c->clip = s->cur_clip;
    c->x = floorf(x + 0.5f);
    c->y = floorf(y + 0.5f);
    c->w = floorf(x + w + 0.5f) - c->x;
    c->h = floorf(y + h + 0.5f) - c->y;
    c->radii[0] = c->radii[1] = c->radii[2] = c->radii[3] = r;
    c->colour = rgba;
    c->plane = UINT16_MAX;
    c->reflect = UMBER_UNREFLECTED;
    return c;
}

static void cpu_sink_clip(void *user, const int32_t *rect) {
    cpu_canvas_sink *s = (cpu_canvas_sink *)user;
    if (s->oom) return;
    if (rect == NULL) {
        s->cur_clip = 0U;
        return;
    }
    if (*s->clip_count >= *s->clip_cap) {
        uint32_t ncap = (*s->clip_cap == 0U) ? 64U : (*s->clip_cap * 2U);
        if (ncap > 65534U) ncap = 65534U;
        if (*s->clip_count >= ncap) return;
        int32_t *nb = (int32_t *)realloc(*s->clips, (size_t)ncap * 4U * sizeof(int32_t));
        if (nb == NULL) { s->oom = true; return; }
        *s->clips = nb;
        *s->clip_cap = ncap;
    }
    uint32_t idx = (*s->clip_count)++;
    (*s->clips)[idx * 4U + 0U] = rect[0];
    (*s->clips)[idx * 4U + 1U] = rect[1];
    (*s->clips)[idx * 4U + 2U] = rect[2] > 0 ? rect[2] : 0;
    (*s->clips)[idx * 4U + 3U] = rect[3] > 0 ? rect[3] : 0;
    s->cur_clip = (uint16_t)(idx + 1U);
}

static void cpu_sink_fill(void *user, float x, float y, float w, float h, float radius, uint32_t rgba) {
    (void)cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_FILL, x, y, w, h, radius, rgba);
}

static void cpu_sink_border(void *user, float x, float y, float w, float h, float band, float radius, uint32_t rgba) {
    umber_command *c = cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_BORDER, x, y, w, h, radius, rgba);
    if (c != NULL) c->p[0] = band;
}

static void cpu_sink_shadow(void *user, float x, float y, float w, float h, float radius, float blur, uint32_t rgba) {
    umber_command *c = cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_SHADOW, x, y, w, h, radius, rgba);
    if (c != NULL) c->p[0] = blur;
}

static void cpu_sink_gradient(void *user, float x, float y, float w, float h, float radius,
                              uint32_t from, uint32_t to, float angle) {
    umber_command *c = cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_GRADIENT, x, y, w, h, radius, from);
    if (c != NULL) {
        c->colour2 = to;
        c->p[0] = angle;
    }
}

static void cpu_sink_text_impl(void *user, float x, float y, float h, float size, int weight,
                               uint32_t rgba, const char *utf8, uint32_t len, int is_mono) {
    cpu_canvas_sink *s = (cpu_canvas_sink *)user;
    if (s->oom || utf8 == NULL || len == 0U || size <= 0.0f) return;

    if (*s->text_used + (size_t)len + 1U > *s->text_cap) {
        size_t ncap = (*s->text_cap == 0U) ? 16384U : (*s->text_cap * 2U);
        while (ncap < *s->text_used + (size_t)len + 1U) ncap *= 2U;
        char *nt = (char *)realloc(*s->text, ncap);
        if (nt == NULL) { s->oom = true; return; }
        *s->text = nt;
        *s->text_cap = ncap;
    }
    if (s->txt_fixup_count >= s->txt_fixup_cap) {
        uint32_t ncap = (s->txt_fixup_cap == 0U) ? 256U : (s->txt_fixup_cap * 2U);
        uint32_t *ni = (uint32_t *)realloc(s->txt_cmd_indices, (size_t)ncap * sizeof(*ni));
        size_t *no = (size_t *)realloc(s->txt_offsets, (size_t)ncap * sizeof(*no));
        if (ni == NULL || no == NULL) {
            if (ni != NULL) s->txt_cmd_indices = ni;
            if (no != NULL) s->txt_offsets = no;
            s->oom = true;
            return;
        }
        s->txt_cmd_indices = ni;
        s->txt_offsets = no;
        s->txt_fixup_cap = ncap;
    }

    size_t off = *s->text_used;
    memcpy(*s->text + off, utf8, (size_t)len);
    (*s->text)[off + (size_t)len] = '\0';
    *s->text_used += (size_t)len + 1U;

    float snapped = ush_snap_font_px(size, 1.0f);
    float w = is_mono
        ? (float)count_utf8_codepoints(utf8, len) * umber_studio_mono_advance(s->st, (int)lroundf(snapped), weight)
        : umber_studio_measure_ui(s->st, (int)lroundf(snapped), weight, utf8, (int)len);
    uint32_t cmd_idx = *s->cmd_count;
    umber_command *c = cpu_sink_alloc_cmd(s, UMBER_TEXT, x, y, ceilf(w) + 4.0f, h, 0.0f, rgba);
    if (c == NULL) return;
    c->length = len;
    c->ref = is_mono ? MZT_STUDIO_MONO_FAMILY : MZT_STUDIO_UI_FAMILY;
    c->p[0] = snapped;
    c->p[1] = (float)weight;
    c->p[2] = is_mono ? 1.0f : 0.0f;

    s->txt_cmd_indices[s->txt_fixup_count] = cmd_idx;
    s->txt_offsets[s->txt_fixup_count] = off;
    s->txt_fixup_count++;
}

static void cpu_sink_text_ui(void *user, float x, float y, float h, float size, int weight,
                             uint32_t rgba, const char *utf8, uint32_t len) {
    cpu_sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 0);
}

static void cpu_sink_text_mono(void *user, float x, float y, float h, float size, int weight,
                               uint32_t rgba, const char *utf8, uint32_t len) {
    cpu_sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 1);
}

static void cpu_sink_image(void *user, float x, float y, float w, float h, uint32_t ref, uint32_t tint) {
    umber_command *c = cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_IMAGE, x, y, w, h, 0.0f, tint);
    if (c != NULL) c->ref = ref;
}

void mzt_studio_bridge_draw_popout(mzt_studio_bridge *b) {
    if (b == NULL || !b->popout_open || b->popout == NULL || b->studio == NULL) return;
    b->popout_retry = false;
    ush_window_metrics m;
    if (!ush_studio_window_begin_frame(b->popout, &m)) return;

    float ts = (isfinite(m.text_scale) && m.text_scale > 0.0f) ? m.text_scale
             : ((isfinite(m.density) && m.density > 0.0f) ? m.density : 1.0f);
    float vw = (isfinite(m.viewport_w) && m.viewport_w > 0.0f) ? m.viewport_w : ((float)m.pixel_w / ts);
    float vh = (isfinite(m.viewport_h) && m.viewport_h > 0.0f) ? m.viewport_h : ((float)m.pixel_h / ts);
    umber_studio_set_surface_scale(b->studio, 1, ts, ts);

    uint32_t cmd_count = 0U;
    uint32_t clip_count = 0U;
    size_t text_used = 0U;
    cpu_canvas_sink cs;
    memset(&cs, 0, sizeof(cs));
    cs.st = b->studio;
    cs.cmds = &b->pop_cmds;
    cs.cmd_count = &cmd_count;
    cs.cmd_cap = &b->pop_cmd_cap;
    cs.clips = &b->pop_clips;
    cs.clip_count = &clip_count;
    cs.clip_cap = &b->pop_clip_cap;
    cs.text = &b->pop_text;
    cs.text_used = &text_used;
    cs.text_cap = &b->pop_text_cap;

    umber_studio_canvas_ops ops = {
        .clip = cpu_sink_clip,
        .fill = cpu_sink_fill,
        .border = cpu_sink_border,
        .shadow = cpu_sink_shadow,
        .gradient = cpu_sink_gradient,
        .text_ui = cpu_sink_text_ui,
        .text_mono = cpu_sink_text_mono,
        .image = cpu_sink_image,
        .user = &cs,
    };

    umber_studio_draw_panel(b->studio, &ops,
                            (umber_rect){0.0f, 0.0f, vw * ts, vh * ts},
                            ts, 1);

    if (!cs.oom && b->pop_text != NULL && b->pop_cmds != NULL) {
        for (uint32_t i = 0U; i < cs.txt_fixup_count; ++i) {
            uint32_t idx = cs.txt_cmd_indices[i];
            if (idx < cmd_count) {
                b->pop_cmds[idx].text = b->pop_text + cs.txt_offsets[i];
            }
        }
    }
    free(cs.txt_cmd_indices);
    free(cs.txt_offsets);

    if (cs.oom) return;

    umber_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.commands = b->pop_cmds;
    frame.count = cmd_count;
    frame.clips = b->pop_clips;
    frame.clip_count = clip_count;
    frame.clear = MZT_RGBA(20, 23, 29, 255);

    b->in_popout_present = true;
    ush_status status = ush_studio_window_present(b->popout, &frame);
    b->in_popout_present = false;
    bool retry = ush_studio_window_take_retry_needed(b->popout);
    b->popout_retry = retry || status == USH_ERR_BUSY || status == USH_ERR_TIMEOUT;
}

bool mzt_studio_bridge_retry_popout(mzt_studio_bridge *b) {
    if (b == NULL || !b->popout_retry) return false;
    mzt_studio_bridge_draw_popout(b);
    return b->popout_retry;
}

bool mzt_studio_bridge_emit_canvas_overlay(mzt_studio_bridge *b, const mzt_ui *ui, int vw, int vh,
                                        umber_command **io_cmds, uint32_t *io_cmd_count, uint32_t *io_cmd_cap,
                                        int32_t **io_clips, uint32_t *io_clip_count, uint32_t *io_clip_cap,
                                        char **io_text, size_t *io_text_used, size_t *io_text_cap) {
    if (b == NULL || !mzt_studio_bridge_has_overlay(b)) return false;

    uint64_t now_ms = (uint64_t)mzt_now_ms();
    bool sensitive = mzt_ui_surface_is_sensitive(ui);
    bool pins_vis = !sensitive && pins_effective_visible(b);
    bool show_refusal = pin_refusal_active(b, now_ms);
    float sx = b->scale_x > 0.0f ? b->scale_x : 1.0f;
    float d = b->scale_y > 0.0f ? b->scale_y : 1.0f;
    int log_w = b->last_win_w > 0 ? b->last_win_w : (int)lroundf((float)vw / sx);
    int log_h = b->last_win_h > 0 ? b->last_win_h : (int)lroundf((float)vh / d);
    umber_rect canvas = mzt_studio_bridge_canvas_rect(b, log_w, log_h);
    if (ui != NULL && pins_vis) {
        int cw = (int)lroundf(canvas.w > 1.0f ? canvas.w : (float)log_w);
        int ch = (int)lroundf(canvas.h > 1.0f ? canvas.h : (float)log_h);
        mzt_studio_bridge_resolve_pins(b, ui, cw, ch);
    }

    cpu_canvas_sink cs;
    memset(&cs, 0, sizeof(cs));
    cs.st = b->studio;
    cs.cmds = io_cmds;
    cs.cmd_count = io_cmd_count;
    cs.cmd_cap = io_cmd_cap;
    cs.clips = io_clips;
    cs.clip_count = io_clip_count;
    cs.clip_cap = io_clip_cap;
    cs.text = io_text;
    cs.text_used = io_text_used;
    cs.text_cap = io_text_cap;

    umber_studio_canvas_ops ops = {
        .clip = cpu_sink_clip,
        .fill = cpu_sink_fill,
        .border = cpu_sink_border,
        .shadow = cpu_sink_shadow,
        .gradient = cpu_sink_gradient,
        .text_ui = cpu_sink_text_ui,
        .text_mono = cpu_sink_text_mono,
        .image = cpu_sink_image,
        .user = &cs,
    };

    if (b->active && b->isolate != NULL && umber_studio_isolate_active(b->isolate)) {
        draw_isolate_workbench(b, ui, &ops, canvas, sx, d, false);
    }
    if (pins_vis && umber_studio_pins_count(b->pins) > 0) {
        umber_studio_pins_draw_marks(b->pins, b->studio, &ops, canvas, vw, vh, d);
    }
    if (b->active) {
        umber_studio_draw_canvas(b->studio, &ops, vw, vh, d, now_ms);
    }
    if (pins_vis && (umber_studio_pins_open_index(b->pins) >= 0 || umber_studio_pins_armed(b->pins))) {
        umber_studio_pins_draw_card(b->pins, b->studio, &ops, canvas, vw, vh, d);
    }
    if (show_refusal) {
        draw_pin_refusal_banner(b, &ops, vw, d);
    }

    /* Resolve final text pointers after all text buffer reallocs have settled. */
    if (!cs.oom && *io_text != NULL && *io_cmds != NULL) {
        for (uint32_t i = 0U; i < cs.txt_fixup_count; ++i) {
            uint32_t idx = cs.txt_cmd_indices[i];
            if (idx < *io_cmd_count) {
                (*io_cmds)[idx].text = *io_text + cs.txt_offsets[i];
            }
        }
    }
    free(cs.txt_cmd_indices);
    free(cs.txt_offsets);
    return !cs.oom;
}

bool mzt_studio_bridge_verify_contract(const mzt_studio_bridge *b, char *err, size_t err_cap) {
    if (b == NULL || b->studio == NULL) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "NULL Studio bridge");
        return false;
    }
    return umber_studio_verify_contract(b->studio, UMBER_STUDIO_W_COUNT, MZT_WIDGET_NAMES,
                                        4, MZT_TAB_IDS, err, err_cap) != 0;
}

#else /* !MUZAITEN_UMBER_DEV_TOOLS */

typedef int mzt_studio_bridge_disabled_tu;

#endif /* MUZAITEN_UMBER_DEV_TOOLS */
