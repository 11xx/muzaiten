#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

typedef struct category {
    const char *title, *keywords;
    uint32_t icon;
    mzt_dialog_id dialog;
} category;

static const char layout_terms[] =
    "layout skin preset queue focus compact menu bar navigation tabs status bar album column rating column "
    "files layout files explorer columns covers tree places folders";

static const category pages[MZT_SETTINGS_PAGES] = {
    {"Appearance", "cover art light dark theme color scheme row height bar position truncate scroll", MZT_IMG_DISC, MZT_DLG_NONE},
    {"Library", "music directories scan exclude sources", MZT_IMG_NAV_LIBRARY, MZT_DLG_SOURCE_DIRS},
    [MZT_SETTINGS_QUEUE] = {"Queue", "add append replace autoplay playlist mixes", MZT_IMG_NAV_QUEUE, MZT_DLG_NONE},
    {"Audio output", "device bit-perfect bit perfect alsa take over release delay", MZT_IMG_VOL_HIGH, MZT_DLG_PLAYBACK_PROFILE},
    {"Resume", "playback startup remember position", MZT_IMG_REPEAT, MZT_DLG_PLAYBACK_RESUME},
    {"Radio", "recommendations taste weights", MZT_IMG_RADIO, MZT_DLG_RADIO_CUSTOM},
    {"Search", "ranking relevance", MZT_IMG_NAV_SEARCH, MZT_DLG_RANKING},
    {"Shortcuts", "keyboard keybindings focus order", MZT_IMG_KEY, MZT_DLG_KEYBINDINGS},
    {"Scrobbling", "history listens scrobblers server address last.fm listenbrainz offline threshold seconds backfill", MZT_IMG_NAV_HISTORY, MZT_DLG_NONE},
    {"Recovery", "directory backup checkpoint restore", MZT_IMG_FOLDER_OUTLINE, MZT_DLG_CHECKPOINT_RESTORE},
    {"Panel order", "library panes sidebar artist album grid tracks arrangement", MZT_IMG_SORT, MZT_DLG_PANEL_ORDER},
    {"Artwork cache", "cover art disk space budget", MZT_IMG_DISC, MZT_DLG_ARTWORK_CACHE},
    {"Audio analysis", "semantic search provider features", MZT_IMG_WAVE, MZT_DLG_AUDIO_ANALYSIS},
    {"Track info", "fields metadata separator alignment spacing", MZT_IMG_MUSIC_NOTE, MZT_DLG_TRACK_INFO_CFG},
};

enum {
    FIND = MZT_SETTINGS_FIND, CLOSE, SYSTEM, LIGHT, DARK, SHORTER, TALLER,
    COVER, TOP, BOTTOM, SCROLL, TRUNCATE, RESET, ITEMS_APPEND = 114,
    ITEMS_REPLACE, MIX_APPEND, MIX_REPLACE, AUTOPLAY, PREV_SOURCE, NEXT_SOURCE,
    STYLE_TAB, LAYOUT_TAB, PRESET_CLASSIC, PRESET_QUEUE, PRESET_COMPACT,
    MENU_BAR, TAB_BAR, STATUS_BAR, ALBUM_COL, RATING_COL, SKIN_PREV, SKIN_NEXT,
    TAB_LEFT, TAB_RIGHT, FILES_PLACES, FILES_COLUMNS, FILES_COVERS
};

static gishur_box rect(float x, float y, float w, float h) {
    return (gishur_box){x, y, w, h, gishur_attach_idx_invalid(), 0U};
}

static void label(mzt_ui *ui, gishur_box b, const char *text, uint32_t font, uint32_t color, bool center) {
    mzt_emit_text(ui, ID_SH_ROOT, &b, text, font, color, center, false, 0U);
}

static void surface(mzt_ui *ui, gishur_box b, uint32_t fill) {
    mzt_emit_fill(ui, ID_SH_ROOT, &b, 7, fill, 0U);
    mzt_emit_border(ui, ID_SH_ROOT, &b, 7, 1, ui->theme->border_subtle, 0U);
}

static bool hit(mzt_ui *ui, gishur_box b, const char *text, int action, bool selected) {
    mzt_settings_hub *h = &ui->hub;
    if (h->count >= (int)(sizeof(h->hits) / sizeof(h->hits[0]))) return false;
    bool tab = action < MZT_SETTINGS_PAGES || action == STYLE_TAB || action == LAYOUT_TAB;
    bool check = action == COVER || action == AUTOPLAY || (action >= MENU_BAR && action <= RATING_COL);
    const char *name = text;
    switch (action) {
    case CLOSE: name = "Close"; break;
    case SHORTER: name = "Decrease row height"; break;
    case TALLER: name = "Increase row height"; break;
    case PREV_SOURCE: name = "Previous Autoplay source"; break;
    case NEXT_SOURCE: name = "Next Autoplay source"; break;
    case SKIN_PREV: name = "Previous skin"; break;
    case SKIN_NEXT: name = "Next skin"; break;
    case TAB_LEFT: name = "Move current tab left"; break;
    case TAB_RIGHT: name = "Move current tab right"; break;
    case FILES_PLACES: name = "Files layout: Places"; break;
    case FILES_COLUMNS: name = "Files layout: Columns"; break;
    case FILES_COVERS: name = "Files layout: Covers"; break;
    default: break;
    }
    h->hits[h->count++] = (mzt_settings_hit){b, name, action, selected, tab, check};
    if (h->keyboard == action)
        mzt_emit_border_xywh(ui, ID_SH_ROOT, b.x - 2, b.y - 2, b.width + 4, b.height + 4, 7, 2, ui->theme->accent, 0U);
    return mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b);
}

static void button(mzt_ui *ui, gishur_box b, const char *text, int action, bool primary, bool selected) {
    bool hover = hit(ui, b, text, action, selected);
    mzt_emit_kv_button(ui, ID_SH_ROOT, &b, text, primary, selected, hover, 0U);
}

static void toggle(mzt_ui *ui, gishur_box b, const char *text, int action, bool on) {
    const mzt_theme *t = ui->theme;
    bool hover = hit(ui, b, text, action, on);
    label(ui, b, text, STYLE_SMALL_BOLD, t->text_primary, false);
    float x = b.x + b.width - 36, y = b.y + (b.height - 20) / 2;
    mzt_emit_fill_xywh(ui, ID_SH_ROOT, x, y, 36, 20, 10, on ? t->accent : t->slider_trough, 0U);
    mzt_emit_fill_xywh(ui, ID_SH_ROOT, x + (on ? 18 : 2), y + 2, 16, 16, 8, t->text_on_accent, 0U);
    if (hover) mzt_emit_border_xywh(ui, ID_SH_ROOT, x, y, 36, 20, 10, 1, t->accent_pressed, 0U);
}

static mzt_appearance appearance(const mzt_layout_config *cfg) {
    int i = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_COVER);
    return (mzt_appearance){cfg->theme, cfg->tracks_row_height, i >= 0 && cfg->track_cols.cols[i].visible,
                            cfg->player_bar_bottom, cfg->ti_overflow_scroll};
}

const char *mzt_settings_page_name(int page, const char **keywords) {
    if (page < 0 || page >= MZT_SETTINGS_PAGES) return NULL;
    *keywords = pages[page].keywords;
    return pages[page].title;
}

void mzt_settings_begin(mzt_ui *ui) {
    ui->hub = (mzt_settings_hub){.open = true, .page = MZT_SETTINGS_APPEARANCE, .keyboard = -1};
}

void mzt_settings_open(mzt_ui *ui, SDL_Window *win) {
    mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win);
    mzt_sync_text_input_mode(ui, win);
}

bool mzt_settings_hosted(const mzt_ui *ui) {
    if (!ui->hub.open) return false;
    if (ui->hub.page == MZT_SETTINGS_SCROBBLING) return ui->active_modal == MZT_MODAL_SCROBBLING;
    mzt_dialog_id owner = pages[ui->hub.page].dialog;
    return owner == MZT_DLG_NONE ? ui->active_sheet == MZT_SHEET_SETTINGS : ui->dlg.active == owner;
}

static bool matches(int page, const char *q) {
    if (!pages[page].title) return false;
    return !q[0] || SDL_strcasestr(pages[page].title, q) || SDL_strcasestr(pages[page].keywords, q) ||
           (page == MZT_SETTINGS_APPEARANCE && SDL_strcasestr(layout_terms, q));
}

float mzt_settings_rail_width(float vw) {
    return vw >= 800 ? 192 : vw >= 620 ? 154 : vw >= 395 ? 48 : 0;
}

void mzt_settings_rail(mzt_ui *ui, gishur_box body) {
    mzt_settings_hub *h = &ui->hub;
    const mzt_theme *t = ui->theme;
    h->count = 0;
    h->body = body;
    float x = h->rail.x, y = body.y;
    float rw = body.x - x;
    bool compact = rw < 120;
    h->rail = rect(x, y, rw, body.height);
    if (rw < 20) return;
    gishur_box bg = rect(x, y, rw + 14, body.height);
    mzt_emit_shadow(ui, ID_SH_ROOT, &bg, 9, 16, 5, t->shadow_soft, 0U);
    surface(ui, bg, t->window_base);
    bool short_view = body.height < 440;
    if (!compact && !short_view) {
        label(ui, rect(x + 16, y, rw - 24, 46), "Settings", STYLE_TITLE, t->text_primary, false);
        y += 46;
    } else y += 6;
    gishur_box filter = rect(x + 8, y, rw - 16, short_view ? 25 : 32);
    surface(ui, filter, t->input_bg);
    if (h->searching) mzt_emit_border(ui, ID_SH_ROOT, &filter, 7, 2, t->accent, 0U);
    (void)hit(ui, filter, "Find a setting", FIND, false);
    mzt_emit_image_xywh(ui, ID_SH_ROOT, MZT_IMG_NAV_SEARCH, x + 16, y + (filter.height - 14) / 2, 14, 14, 0, t->text_secondary, 0U);
    if (!compact)
        label(ui, rect(x + 36, y, rw - 50, filter.height), h->query[0] ? h->query : "Find a setting",
              STYLE_SMALL, h->query[0] ? t->text_primary : t->text_secondary, false);
    y += filter.height + 8;
    float gap = short_view ? 0 : 10;
    float row = fminf(41, floorf((body.y + body.height - y - 6 - gap * 2) / (MZT_SETTINGS_PAGES - 1)));
    int shown = 0;
    for (int i = 0; i < MZT_SETTINGS_PAGES; ++i) {
        if (!matches(i, h->query)) continue;
        if (!h->query[0] && (i == MZT_SETTINGS_RADIO || i == MZT_SETTINGS_SCROBBLING) && gap > 0) {
            mzt_emit_fill_xywh(ui, ID_SH_ROOT, x + 14, y + 5, rw - 28, 1, 0, t->border_subtle, 0U);
            y += gap;
        }
        gishur_box b = rect(x + 7, y + 1, rw - 14, row - 2);
        bool current = (int)h->page == i;
        bool hover = hit(ui, b, pages[i].title, i, current);
        bool high = h->searching ? h->result == i : current;
        if (high || hover) mzt_emit_fill(ui, ID_SH_ROOT, &b, 6, high ? t->tab_active_bg : t->row_hover, 0U);
        mzt_emit_image_xywh(ui, ID_SH_ROOT, pages[i].icon, x + 16, y + (row - 16) / 2, 16, 16, 0,
                            high ? t->accent : t->text_secondary, 0U);
        if (!compact)
            label(ui, rect(x + 41, y, rw - 49, row), pages[i].title,
                  high ? STYLE_SMALL_BOLD : STYLE_SMALL, t->text_primary, false);
        y += row;
        ++shown;
    }
    if (!shown) label(ui, rect(x, y, rw, 30), compact ? "?" : "No results", STYLE_SMALL, t->text_secondary, true);
}

gishur_box mzt_settings_frame(mzt_ui *ui, float vw, float vh) {
    float side = mzt_settings_rail_width(vw);
    float w = fminf(vw - 24, 720 + side);
    float h = fminf(vh - 24, 634);
    float x = floorf((vw - w) / 2);
    ui->hub.rail.x = x;
    gishur_box body = rect(x + side, floorf((vh - h) / 2), w - side, h);
    mzt_settings_rail(ui, body);
    return body;
}

static void preview_half(mzt_ui *ui, gishur_box b, bool dark, uint16_t clip) {
    uint32_t paper = dark ? MZT_RGBA(47, 47, 51, 255) : MZT_RGBA(250, 250, 250, 255);
    uint32_t chrome = dark ? MZT_RGBA(67, 67, 72, 255) : MZT_RGBA(231, 231, 233, 255);
    uint32_t ink = dark ? MZT_RGBA(132, 133, 140, 255) : MZT_RGBA(186, 192, 201, 255);
    mzt_emit_fill(ui, ID_SH_ROOT, &b, 6, paper, clip);
    float x = b.x + 6, y = b.y + 5;
    mzt_emit_fill_xywh(ui, ID_SH_ROOT, b.x, b.y, b.width, b.height * .23f, 5, chrome, clip);
    for (int i = 0; i < 3; ++i)
        mzt_emit_fill_xywh(ui, ID_SH_ROOT, x + (float)i * 7, y, 4, 4, 2, ink, clip);
    mzt_emit_fill_xywh(ui, ID_SH_ROOT, x + 24, y, b.width * .25f, 3, 1, ink, clip);
    float col = b.width * .19f;
    float tile = fminf(b.height * .31f, col - 4);
    y += b.height * .23f;
    const uint32_t colors[] = {MZT_RGBA(53, 139, 147, 255), MZT_RGBA(194, 84, 39, 255), MZT_RGBA(26, 79, 91, 255)};
    for (int i = 0; i < 3; ++i) {
        float tx = x + (float)(i + 1) * col;
        mzt_emit_fill_xywh(ui, ID_SH_ROOT, tx, y, tile, tile, 1, colors[i], clip);
        mzt_emit_fill_xywh(ui, ID_SH_ROOT, tx + tile * .2f, y + tile * .2f, tile * .6f, tile * .6f,
                           tile * .3f, MZT_RGBA(247, 204, 144, 255), clip);
    }
    for (int i = 0; i < 5; ++i) {
        float ly = y + (float)i * b.height * .13f;
        mzt_emit_fill_xywh(ui, ID_SH_ROOT, x, ly, col - 5, 1, 0, ink, clip);
        mzt_emit_fill_xywh(ui, ID_SH_ROOT, x + col * 4, ly, col - 5, 1, 0, ink, clip);
        if (i > 2)
            mzt_emit_fill_xywh(ui, ID_SH_ROOT, x + col, ly, col * 3 - 6, i == 3 ? 4 : 1, 0,
                               i == 3 ? MZT_RGBA(56, 164, 133, 210) : ink, clip);
    }
}

static void scheme(mzt_ui *ui, gishur_box b, const char *title, int action, bool selected) {
    const mzt_theme *t = ui->theme;
    bool hover = hit(ui, b, title, action, selected);
    if (b.height < 48) {
        mzt_emit_kv_button(ui, ID_SH_ROOT, &b, title, false, selected, hover, 0U);
        return;
    }
    b.height -= 23;
    if (action == SYSTEM) {
        gishur_box half = b;
        half.width /= 2;
        preview_half(ui, b, false, mzt_push_clip(ui, &half));
        half.x += half.width;
        half.width += 1;
        preview_half(ui, b, true, mzt_push_clip(ui, &half));
    } else preview_half(ui, b, action == DARK, 0U);
    mzt_emit_border(ui, ID_SH_ROOT, &b, 6, selected ? 2 : 1, selected || hover ? t->accent : t->btn_border, 0U);
    if (selected) {
        mzt_emit_fill_xywh(ui, ID_SH_ROOT, b.x + b.width - 23, b.y + b.height - 23, 18, 18, 9, t->accent, 0U);
        mzt_emit_image_xywh(ui, ID_SH_ROOT, MZT_IMG_CHECK, b.x + b.width - 21, b.y + b.height - 21,
                            14, 14, 0, t->text_on_accent, 0U);
    }
    label(ui, rect(b.x, b.y + b.height, b.width, 23), title, STYLE_SMALL_BOLD, t->text_primary, true);
}

static void switch_pair(mzt_ui *ui, gishur_box row, const char *name, const char *a, const char *b,
                        int first_action, int second_action, bool second) {
    float w = row.width >= 440 ? 88 : 69;
    label(ui, rect(row.x, row.y, row.width - 2 * w - 10, row.height), name, STYLE_SMALL_BOLD, ui->theme->text_primary, false);
    float x = row.x + row.width - 2 * w - 4, y = row.y + (row.height - 26) / 2;
    button(ui, rect(x, y, w, 26), a, first_action, false, !second);
    button(ui, rect(x + w + 4, y, w, 26), b, second_action, false, second);
}

static void appearance_tabs(mzt_ui *ui, gishur_box b) {
    const mzt_theme *t = ui->theme;
    mzt_emit_fill_xywh(ui, ID_SH_ROOT, b.x + 16, b.y + 70, b.width - 32, 1, 0, t->border_subtle, 0);
    for (int n = 0; n < 2; ++n) {
        gishur_box tab = rect(b.x + 16 + 88 * (float)n, b.y + 40, 86, 30);
        bool selected = ui->hub.layout_tab == (n == 1);
        const char *name = n ? "Layout" : "Display";
        if (hit(ui, tab, name, n ? LAYOUT_TAB : STYLE_TAB, selected))
            mzt_emit_fill(ui, ID_SH_ROOT, &tab, 5, t->row_hover, 0);
        label(ui, tab, name, STYLE_SMALL_BOLD, selected ? t->accent : t->text_secondary, true);
        if (selected)
            mzt_emit_fill_xywh(ui, ID_SH_ROOT, tab.x, tab.y + 28, tab.width, 2, 1, t->accent, 0);
    }
}

static bool column_visible(const mzt_layout_config *cfg, mzt_col_kind kind) {
    int i = mzt_col_table_find_kind(&cfg->track_cols, kind);
    return i >= 0 && cfg->track_cols.cols[i].visible;
}

static void layout_page(mzt_ui *ui, gishur_box b) {
    const mzt_layout_config *cfg = &ui->layout;
    const mzt_theme *t = ui->theme;
    float x = b.x + 16, w = b.width - 32, y = b.y + 80;
    float titles = b.height >= 565 ? 64 : b.height >= 530 ? 32 : 0;
    float rh = fminf(49, floorf((b.height - 104 - titles) / 9));
    float col = (w - 12) / 3;
    if (b.height >= 530) {
        label(ui, rect(x, y, w, 32), "Workspace preset", STYLE_SMALL_BOLD, t->text_primary, false);
        y += 32;
    }
    for (int i = 0; i < 3; ++i) {
        button(ui, rect(x + (float)i * (col + 6), y, col, fminf(34, rh)),
               mzt_preset_label((mzt_preset)i), PRESET_CLASSIC + i, false, (int)cfg->preset == i);
    }
    y += rh + 6;
    surface(ui, rect(x, y, w, 5 * rh), t->surface_content);
    float bx = x + w - 82;
    const char *skin = cfg->skin_name[0] && strcasecmp(cfg->skin_name, "classic") ? cfg->skin_name : "Classic";
    label(ui, rect(x + 12, y, w - 104, rh), mzt_arena_ellipsize(ui, mzt_arena_printf(ui, "Skin    %s", skin),
          w - 104, STYLE_SMALL_BOLD), STYLE_SMALL_BOLD, t->text_primary, false);
    float h = fminf(28, rh - 2);
    if (ui->hub.skin_count > 1) {
        button(ui, rect(bx, y + (rh - h) / 2, 32, h), "‹", SKIN_PREV, false, false);
        button(ui, rect(bx + 37, y + (rh - h) / 2, 32, h), "›", SKIN_NEXT, false, false);
    }
    toggle(ui, rect(x + 12, y + rh, w - 24, rh), "Menu bar", MENU_BAR, cfg->show_menu_bar);
    toggle(ui, rect(x + 12, y + 2 * rh, w - 24, rh), "Navigation tabs", TAB_BAR, cfg->show_nav_bar);
    toggle(ui, rect(x + 12, y + 3 * rh, w - 24, rh), "Status bar", STATUS_BAR, cfg->show_status_bar);
    static const char *const files_layouts[] = {"Places", "Columns", "Covers"};
    float fw = w >= 440 ? 80 : 62;
    label(ui, rect(x + 12, y + 4 * rh, w - 3 * fw - 40, rh), w >= 440 ? "Files layout" : "Files",
          STYLE_SMALL_BOLD, t->text_primary, false);
    for (int i = 0; i < 3; ++i) {
        button(ui, rect(x + w - 12 - (float)(3 - i) * fw - (float)(2 - i) * 4, y + 4 * rh + (rh - h) / 2, fw, h),
               files_layouts[i], FILES_PLACES + i, false, cfg->files_layout == i);
    }
    y += 5 * rh + 6;
    if (b.height >= 565) {
        label(ui, rect(x, y, w, 32), "Library tracks", STYLE_SMALL_BOLD, t->text_primary, false);
        y += 32;
    }
    surface(ui, rect(x, y, w, 2 * rh), t->surface_content);
    toggle(ui, rect(x + 12, y, w - 24, rh), "Album column", ALBUM_COL, column_visible(cfg, MZT_CK_ALBUM));
    toggle(ui, rect(x + 12, y + rh, w - 24, rh), "Rating column", RATING_COL, column_visible(cfg, MZT_CK_RATING));
    y += 2 * rh + 6;
    if (cfg->show_nav_bar && !ui->hub.error[0]) {
        label(ui, rect(x + 12, y, w - 105, rh), mzt_arena_printf(ui, "Move %s tab", mzt_view_label(ui->view)),
              STYLE_SMALL_BOLD, t->text_primary, false);
        for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
            if (cfg->tab_order[i] != ui->view) continue;
            if (i > 0) button(ui, rect(bx, y + (rh - h) / 2, 32, h), "←", TAB_LEFT, false, false);
            if (i + 1 < MZT_NAV_TAB_COUNT)
                button(ui, rect(bx + 37, y + (rh - h) / 2, 32, h), "→", TAB_RIGHT, false, false);
        }
    }
}

static void appearance_page(mzt_ui *ui, gishur_box b) {
    const mzt_theme *t = ui->theme;
    const mzt_appearance current = appearance(&ui->layout);
    const mzt_appearance *a = &current;
    float x = b.x + 16, w = b.width - 32;
    float y = b.y + 78;
    bool short_view = b.height < 528;
    float thumb = fminf(114, fmaxf(53, (b.height - 264) / 3));
    if (b.height < 324) thumb = 28;
    float col = floorf((w - 24) / 3);
    if (!short_view) {
        label(ui, rect(x, y, w, 28), "Color scheme", STYLE_SMALL_BOLD, t->text_primary, false);
        y += 28;
    }
    scheme(ui, rect(x, y, col, thumb), "System", SYSTEM, a->theme == MZT_THEME_SYSTEM);
    scheme(ui, rect(x + col + 12, y, col, thumb), "Light", LIGHT, a->theme == MZT_THEME_LIGHT);
    scheme(ui, rect(x + col * 2 + 24, y, col, thumb), "Dark", DARK, a->theme == MZT_THEME_DARK);
    y += thumb + 6;
    float rh = short_view ? fminf(33, fmaxf(28, (b.height - 163) / 4)) : 46;
    if (!short_view) {
        label(ui, rect(x, y, w, 30), "Library tracks", STYLE_SMALL_BOLD, t->text_primary, false);
        y += 30;
    }
    float height = (float)a->height;
    int lines = (int)fminf(3, fmaxf(0, floorf((b.y + b.height - y - 4 * rh - (short_view ? 64 : 99)) / height)));
    float sample = height * (float)lines;
    surface(ui, rect(x, y, w, 2 * rh + sample), t->surface_content);
    label(ui, rect(x + 12, y, w - 150, rh), "Row height", STYLE_SMALL_BOLD, t->text_primary, false);
    button(ui, rect(x + w - 128, y + (rh - 26) / 2, 30, 26), "−", SHORTER, false, false);
    label(ui, rect(x + w - 96, y, 52, rh), mzt_arena_printf(ui, "%d px", a->height), STYLE_SMALL_BOLD, t->text_primary, true);
    button(ui, rect(x + w - 42, y + (rh - 26) / 2, 30, 26), "+", TALLER, false, false);
    y += rh;
    const char *tracks[] = {"So What", "Blue in Green", "Giant Steps"};
    const char *lengths[] = {"9:22", "5:37", "4:43"};
    for (int i = 0; i < lines; i++, y += height) {
        if (i == 1)
            mzt_emit_fill_xywh(ui, ID_SH_ROOT, x + 10, y, w - 20, height, 0, t->row_playing, 0U);
        label(ui, rect(x + 14, y, 18, height), mzt_arena_printf(ui, "%d", i + 1), STYLE_CAPTION, t->text_secondary, true);
        if (a->cover) {
            float size = fminf(height - 2, 28);
            float top = y + (height - size) / 2;
            mzt_emit_fill_xywh(ui, ID_SH_ROOT, x + 36, top, size, size, 2,
                               i == 2 ? MZT_RGBA(188, 81, 37, 255) : MZT_RGBA(32, 96, 113, 255), 0U);
            mzt_emit_image_xywh(ui, ID_SH_ROOT, MZT_IMG_DISC, x + 36, top, size, size, 0, t->text_on_accent, 0U);
        }
        label(ui, rect(x + (a->cover ? 72 : 36), y, w * .44f - 40, height), tracks[i],
              i == 1 ? STYLE_SMALL_BOLD : STYLE_SMALL, t->text_primary, false);
        if (w > 340) label(ui, rect(x + w * .48f, y, w * .4f, height), i == 2 ? "John Coltrane" : "Miles Davis",
                           STYLE_SMALL, t->text_secondary, false);
        label(ui, rect(x + w - 55, y, 40, height), lengths[i], STYLE_SMALL, t->text_primary, true);
    }
    toggle(ui, rect(x + 12, y, w - 24, rh), "Cover art column", COVER, a->cover);
    y += rh + 9;
    if (!short_view) {
        label(ui, rect(x, y, w, 30), "Player", STYLE_SMALL_BOLD, t->text_primary, false);
        y += 30;
    }
    surface(ui, rect(x, y, w, 2 * rh), t->surface_content);
    switch_pair(ui, rect(x + 12, y, w - 24, rh), w >= 400 ? "Player bar position" : "Player bar", "Top", "Bottom", TOP, BOTTOM, a->bottom);
    switch_pair(ui, rect(x + 12, y + rh, w - 24, rh), w >= 400 ? "Long text in Track Info" : "Long text",
                "Scroll", "Truncate", SCROLL, TRUNCATE, !a->scroll);
    if (b.height >= 310 && !ui->hub.error[0])
        button(ui, rect(x, b.y + b.height - 39, 139, 28), "Reset appearance", RESET, false, false);
}

static int source_index(const mzt_ipc_state *st) {
    for (size_t i = 0; i < st->queue_autoplay_source_count; i++)
        if (!strcmp(st->queue_autoplay_preference, st->queue_autoplay_sources[i].id)) return (int)i;
    return -1;
}

static void queue_example(mzt_ui *ui, gishur_box row, bool append, int count) {
    const mzt_theme *t = ui->theme;
    float edge = fminf(26, row.height - 8);
    float pitch = edge + 5;
    float x = row.x + row.width - pitch * (float)(count + (append ? 3 : 0));
    float y = row.y + (row.height - edge) / 2;
    const char *caption = append ? "Keep the queue and play the addition" : "Play a new queue";
    if (x - row.x < 260) caption = append ? "Append" : "Replace";
    if (x - row.x > 62)
        label(ui, rect(row.x, row.y, x - row.x - 8, row.height), caption, STYLE_SMALL, t->text_secondary, false);
    for (int i = append ? -3 : 0; i < count; ++i, x += pitch) {
        bool added = i >= 0;
        gishur_box tile = rect(x, y, edge, edge);
        mzt_emit_fill(ui, ID_SH_ROOT, &tile, 5, added ? t->tab_active_bg : t->row_alt, 0U);
        const char *text = added ? mzt_arena_printf(ui, "%d", i + 1) : mzt_arena_printf(ui, "%c", 'D' + i);
        label(ui, tile, text, STYLE_SMALL_BOLD, added ? t->tab_active_text : t->text_secondary, true);
    }
}

static void queue_page(mzt_ui *ui, const mzt_ipc_state *st, gishur_box b) {
    const mzt_theme *t = ui->theme;
    float x = b.x + 12, w = b.width - 24, y = b.y + 52;
    float rh = fminf(52, (b.height - 116) / 6);
    bool items = !strcasecmp(st->queue_play_items, "replace");
    bool mix = !strcasecmp(st->queue_play_collections, "append");
    bool examples = b.height >= 425;
    if (examples) {
        label(ui, rect(x, y, w, 28), "When you press Play", STYLE_SMALL_BOLD, t->text_primary, false);
        y += 28;
        rh = fminf(54, (b.height - 160) / 7);
    }
    float group = examples ? 2 * rh : rh;
    surface(ui, rect(x, y, w, group * 2), t->surface_content);
    switch_pair(ui, rect(x + 12, y, w - 24, rh), w < 405 ? "Tracks" : "Tracks and albums",
                "Append", "Replace", ITEMS_APPEND, ITEMS_REPLACE, items);
    if (examples) queue_example(ui, rect(x + 12, y + rh - 5, w - 24, rh), !items, 1);
    y += group;
    mzt_emit_fill_xywh(ui, ID_SH_ROOT, x + 12, y, w - 24, 1, 0, t->border_subtle, 0U);
    switch_pair(ui, rect(x + 12, y, w - 24, rh), w < 405 ? "Playlists" : "Playlists and mixes",
                "Append", "Replace", MIX_APPEND, MIX_REPLACE, !mix);
    if (examples) queue_example(ui, rect(x + 12, y + rh - 5, w - 24, rh), mix, 3);
    y += group + 14;
    if (examples) {
        label(ui, rect(x, y, w, 28), "After the queue ends", STYLE_SMALL_BOLD, t->text_primary, false);
        y += 28;
    }
    surface(ui, rect(x, y, w, 2 * rh), t->surface_content);
    toggle(ui, rect(x + 10, y, w - 20, rh), "Autoplay", AUTOPLAY, st->queue_autoplay);
    int index = source_index(st);
    const char *choice = index >= 0 ? st->queue_autoplay_sources[index].label : st->queue_autoplay_preference;
    const char *source = mzt_arena_printf(ui, "Source   %s", choice[0] ? choice : "Automatic");
    label(ui, rect(x + 10, y + rh, w - 100, rh), mzt_arena_ellipsize(ui, source, w - 100, STYLE_SMALL),
          STYLE_SMALL, t->text_primary, false);
    if (st->queue_autoplay_source_count > 1) {
        button(ui, rect(x + w - 83, y + rh * 1.5f - 13, 32, 26), "‹", PREV_SOURCE, false, false);
        button(ui, rect(x + w - 46, y + rh * 1.5f - 13, 32, 26), "›", NEXT_SOURCE, false, false);
    }
    label(ui, rect(x, y + 2 * rh + 6, w, rh), st->queue_autoplay_reason[0] ? st->queue_autoplay_reason :
          "Changes apply immediately.", STYLE_SMALL, t->text_secondary, false);
}

void mzt_settings_emit(mzt_ui *ui, const mzt_ipc_state *st, float vw, float vh) {
    ui->has_sheet_gframe = false;
    mzt_emit_fill_xywh(ui, ID_SH_ROOT, 0, 0, vw, vh, 0, ui->theme->sheet_scrim, 0U);
    gishur_box b = mzt_settings_frame(ui, vw, vh);
    surface(ui, b, ui->theme->popup_bg);
    label(ui, rect(b.x + 16, b.y, b.width - 70, 43), pages[ui->hub.page].title, STYLE_TITLE, ui->theme->text_primary, false);
    button(ui, rect(b.x + b.width - 40, b.y + 9, 26, 26), "×", CLOSE, false, false);
    if (ui->hub.page == MZT_SETTINGS_APPEARANCE) {
        appearance_tabs(ui, b);
        if (ui->hub.layout_tab) layout_page(ui, b);
        else appearance_page(ui, b);
    } else if (st) queue_page(ui, st, b);
    if (ui->hub.error[0]) {
        gishur_box err = rect(b.x + 12, b.y + b.height - 43, b.width - 24, 37);
        surface(ui, err, ui->theme->surface_content);
        label(ui, err, ui->hub.error, STYLE_SMALL_BOLD, ui->theme->status_warn, true);
    }
}

static void select_page(mzt_ui *ui, int index, mzt_ipc *ipc, SDL_Window *win) {
    mzt_settings_hub *h = &ui->hub;
    bool history = index == MZT_SETTINGS_SCROBBLING &&
                   (SDL_strcasestr(h->query, "history") || SDL_strcasestr(h->query, "listens"));
    bool layout_tab = h->layout_tab;
    if (index == MZT_SETTINGS_APPEARANCE && h->query[0])
        layout_tab = SDL_strcasestr(layout_terms, h->query) && !SDL_strcasestr(pages[index].keywords, h->query);
    h->searching = false;
    h->keyboard = -1;
    h->query[0] = '\0';
    mzt_sync_text_input_mode(ui, win);
    if (index == (int)h->page) {
        if (history) ui->history_modal_subtab = 0;
        if (layout_tab && index == MZT_SETTINGS_APPEARANCE)
            h->skin_count = mzt_ui_list_skins(ui, h->skins, 32);
        h->layout_tab = layout_tab;
        return;
    }
    bool was_history = ui->active_modal == MZT_MODAL_SCROBBLING;
    if (was_history) {
        mzt_ui_commit_scrob_threshold(ui, ipc, win);
        mzt_ui_commit_scrob_inline(ui, ipc, win);
    }
    mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
    mzt_close_all_popups(ui);
    if (was_history) mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    if (pages[index].dialog != MZT_DLG_NONE) {
        mzt_dialogs_open(ui, pages[index].dialog, ipc, win);
    } else if (index == MZT_SETTINGS_SCROBBLING) {
        ui->history_modal_subtab = history ? 0 : 1;
        ui->active_modal = MZT_MODAL_SCROBBLING;
        ui->live_history_dirty = true;
        mzt_ui_sync_history(ui, ipc, mzt_now_ms());
    } else {
        mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win);
    }
    *h = (mzt_settings_hub){.open = true, .page = (mzt_settings_page)index, .layout_tab = layout_tab, .keyboard = -1};
    if (layout_tab && index == MZT_SETTINGS_APPEARANCE)
        h->skin_count = mzt_ui_list_skins(ui, h->skins, 32);
    mzt_sync_text_input_mode(ui, win);
}

static int next_result(const mzt_settings_hub *h, int step) {
    if (h->result < 0 && h->query[0])
        for (int k = 0; k < MZT_SETTINGS_PAGES; ++k)
            if (pages[k].title && !strcasecmp(pages[k].title, h->query)) return k;
    int i = h->result;
    for (int k = 0; k < MZT_SETTINGS_PAGES; ++k) {
        i = (i + MZT_SETTINGS_PAGES + step) % MZT_SETTINGS_PAGES;
        if (matches(i, h->query)) return i;
    }
    return -1;
}

static void set_column(mzt_layout_config *cfg, mzt_col_kind kind, bool visible) {
    int index = mzt_col_table_find_kind(&cfg->track_cols, kind);
    if (index < 0) return;
    cfg->track_cols.cols[index].visible = visible;
    if (kind != MZT_CK_COVER) return;
    if (cfg->tracks_art_mode == MZT_ART_INLINE && visible) cfg->tracks_art_mode = MZT_ART_BOTH;
    else if (cfg->tracks_art_mode == MZT_ART_BOTH && !visible) cfg->tracks_art_mode = MZT_ART_INLINE;
}

static bool switch_skin(mzt_ui *ui, int step) {
    mzt_settings_hub *h = &ui->hub;
    int n = (int)h->skin_count;
    if (n < 2) return false;
    int i = 0;
    while (i < n && strcasecmp(h->skins[i], ui->layout.skin_name)) ++i;
    char saved[64];
    snprintf(saved, sizeof(saved), "%s", ui->layout.skin_name);
    if (mzt_ui_load_skin_name(ui, h->skins[(i + n + step) % n], h->error, sizeof(h->error)) &&
        mzt_ui_persist_workspace_runtime(ui)) return true;
    (void)mzt_ui_load_skin_name(ui, saved, NULL, 0);
    if (!h->error[0]) snprintf(h->error, sizeof(h->error), "Could not save this skin.");
    return false;
}

static bool change_appearance(mzt_ui *ui, int action) {
    const mzt_layout_config saved = ui->layout;
    mzt_layout_config *cfg = &ui->layout;
    switch (action) {
    case SYSTEM: cfg->theme = MZT_THEME_SYSTEM; break;
    case LIGHT: cfg->theme = MZT_THEME_LIGHT; break;
    case DARK: cfg->theme = MZT_THEME_DARK; break;
    case SHORTER: if (cfg->tracks_row_height > 18) --cfg->tracks_row_height; break;
    case TALLER: if (cfg->tracks_row_height < 48) ++cfg->tracks_row_height; break;
    case COVER: set_column(cfg, MZT_CK_COVER, !column_visible(cfg, MZT_CK_COVER)); break;
    case TOP: case BOTTOM: cfg->player_bar_bottom = action == BOTTOM; break;
    case SCROLL: case TRUNCATE: cfg->ti_overflow_scroll = action == SCROLL; break;
    case RESET: {
        mzt_layout_config defaults;
        mzt_layout_apply_preset(&defaults, MZT_PRESET_CLASSIC);
        cfg->theme = defaults.theme;
        cfg->tracks_row_height = defaults.tracks_row_height;
        cfg->player_bar_bottom = defaults.player_bar_bottom;
        cfg->ti_overflow_scroll = defaults.ti_overflow_scroll;
        set_column(cfg, MZT_CK_COVER, column_visible(&defaults, MZT_CK_COVER));
        break;
    }
    case MENU_BAR: cfg->show_menu_bar = !cfg->show_menu_bar; break;
    case TAB_BAR: cfg->show_nav_bar = !cfg->show_nav_bar; break;
    case STATUS_BAR: cfg->show_status_bar = !cfg->show_status_bar; break;
    case ALBUM_COL: set_column(cfg, MZT_CK_ALBUM, !column_visible(cfg, MZT_CK_ALBUM)); break;
    case RATING_COL: set_column(cfg, MZT_CK_RATING, !column_visible(cfg, MZT_CK_RATING)); break;
    case FILES_PLACES: case FILES_COLUMNS: case FILES_COVERS:
        cfg->files_layout = action - FILES_PLACES;
        ui->files_x.reveal_tree = ui->files_x.reveal_columns = ui->files_x.reveal_focus = true;
        break;
    case SKIN_PREV: case SKIN_NEXT: return switch_skin(ui, action == SKIN_NEXT ? 1 : -1);
    case TAB_LEFT: case TAB_RIGHT:
        if (!mzt_layout_move_tab(cfg, ui->view, action == TAB_LEFT ? -1 : 1)) return false;
        break;
    case PRESET_CLASSIC: case PRESET_QUEUE: case PRESET_COMPACT:
        mzt_layout_apply_preset(cfg, (mzt_preset)(action - PRESET_CLASSIC));
        cfg->theme = saved.theme;
        memcpy(cfg->skin_name, saved.skin_name, sizeof(cfg->skin_name));
        break;
    default: return false;
    }
    if (mzt_layout_equals(&saved, cfg)) return true;
    if (!mzt_ui_persist_workspace_runtime(ui)) {
        ui->layout = saved;
        snprintf(ui->hub.error, sizeof(ui->hub.error), "Could not save appearance. Check the workspace folder.");
        return false;
    }
    if (cfg->theme != saved.theme) mzt_ui_set_theme(ui, cfg->theme);
    ui->allow_legacy_overflow = false;
    return true;
}

bool mzt_settings_activate(mzt_ui *ui, int action, mzt_ipc *ipc, SDL_Window *win) {
    mzt_settings_hub *h = &ui->hub;
    if (!mzt_settings_hosted(ui) || action < 0) return false;
    if (action < MZT_SETTINGS_PAGES) {
        if (!pages[action].title) return false;
        select_page(ui, action, ipc, win);
        return true;
    }
    h->error[0] = '\0';
    const mzt_ipc_state *st = ipc ? mzt_ipc_get_state(ipc) : NULL;
    switch (action) {
    case FIND:
        if (h->page == MZT_SETTINGS_SCROBBLING) {
            mzt_ui_commit_scrob_threshold(ui, ipc, win);
            mzt_ui_commit_scrob_inline(ui, ipc, win);
        }
        mzt_dialogs_blur_inputs(ui);
        h->searching = true;
        h->result = (int)h->page;
        h->keyboard = -1;
        mzt_sync_text_input_mode(ui, win);
        break;
    case CLOSE: mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win); break;
    case STYLE_TAB: case LAYOUT_TAB:
        h->layout_tab = action == LAYOUT_TAB;
        if (h->layout_tab) h->skin_count = mzt_ui_list_skins(ui, h->skins, 32);
        h->count = 0;
        break;
    case ITEMS_APPEND: case ITEMS_REPLACE:
        return mzt_ipc_queue_play_config_set(ipc, action == ITEMS_APPEND ? "append" : "replace", NULL);
    case MIX_REPLACE: case MIX_APPEND:
        return mzt_ipc_queue_play_config_set(ipc, NULL, action == MIX_APPEND ? "append" : "replace");
    case AUTOPLAY: return st && mzt_ipc_set_autoplay(ipc, !st->queue_autoplay);
    case PREV_SOURCE: case NEXT_SOURCE: {
        if (!st || !st->queue_autoplay_source_count) return false;
        int n = (int)st->queue_autoplay_source_count;
        int i = (source_index(st) + n + (action == PREV_SOURCE ? -1 : 1)) % n;
        return mzt_ipc_set_autoplay_source(ipc, st->queue_autoplay_sources[i].id);
    }
    default: return change_appearance(ui, action);
    }
    return true;
}

static void finish_find(mzt_ui *ui, SDL_Window *win) {
    ui->hub.query[0] = '\0';
    ui->hub.searching = false;
    mzt_sync_text_input_mode(ui, win);
}

bool mzt_settings_handle(mzt_ui *ui, const SDL_Event *ev, mzt_ipc *ipc, SDL_Window *win) {
    mzt_settings_hub *h = &ui->hub;
    if (!mzt_settings_hosted(ui) || ui->dlg.combo.open ||
        (ui->dlg.active == MZT_DLG_KEYBINDINGS &&
         (ui->dlg.kb_capturing || ui->dlg.kb_find_key_mode || ui->dlg.kb_conflict_idx >= 0)) ||
        ui->hist_dest_popover_open) return false;
    bool custom = h->page == MZT_SETTINGS_APPEARANCE || h->page == MZT_SETTINGS_QUEUE;
    if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        float x = ev->button.x, y = ev->button.y;
        if (ev->button.button == SDL_BUTTON_LEFT) {
            h->keyboard = -1;
            for (int i = 0; i < h->count; ++i) {
                const mzt_settings_hit *a = &h->hits[i];
                if (!mzt_point_in_box(x, y, &a->box)) continue;
                if (!mzt_settings_activate(ui, a->action, ipc, win))
                    mzt_ui_set_notice(ui, "Could not change this setting.");
                return true;
            }
        }
        if (h->searching) finish_find(ui, win);
        if (mzt_point_in_box(x, y, &h->rail)) return true;
        if (custom && ev->button.button == SDL_BUTTON_LEFT && !mzt_point_in_box(x, y, &h->body))
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
        return custom;
    }
    if (h->searching && ev->type == SDL_EVENT_TEXT_INPUT) {
        size_t len = strlen(h->query);
        if (strlen(ev->text.text) < sizeof(h->query) - len) strcpy(h->query + len, ev->text.text);
        h->result = -1;
        h->result = next_result(h, 1);
        return true;
    }
    if (ev->type != SDL_EVENT_KEY_DOWN) return false;
    SDL_Keycode key = ev->key.key;
    int step = (ev->key.mod & SDL_KMOD_SHIFT) ? -1 : 1;
    if ((ev->key.mod & SDL_KMOD_CTRL) && key == SDLK_F)
        return mzt_settings_activate(ui, FIND, ipc, win);
    if ((ev->key.mod & SDL_KMOD_CTRL) && key == SDLK_TAB) {
        finish_find(ui, win);
        h->result = (int)h->page;
        select_page(ui, next_result(h, step), ipc, win);
        return true;
    }
    if (h->searching) {
        if (key == SDLK_ESCAPE || key == SDLK_TAB) finish_find(ui, win);
        else if (key == SDLK_DOWN || key == SDLK_UP) h->result = next_result(h, key == SDLK_UP ? -1 : 1);
        else if (key == SDLK_BACKSPACE && h->query[0]) {
            size_t len = strlen(h->query);
            do { --len; } while (len && ((unsigned char)h->query[len] & 0xc0) == 0x80);
            h->query[len] = '\0';
            h->result = -1;
            h->result = next_result(h, 1);
        } else if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && h->result >= 0) {
            select_page(ui, h->result, ipc, win);
        }
        return key != SDLK_F9;
    }
    if (!custom) return false;
    if (key == SDLK_TAB && h->count) {
        int i = 0;
        while (i < h->count && h->hits[i].action != h->keyboard) ++i;
        if (i == h->count && step > 0) i = -1;
        h->keyboard = h->hits[(i + step + h->count) % h->count].action;
        return true;
    }
    if ((key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE) && h->keyboard >= 0) {
        if (!ev->key.repeat) (void)mzt_settings_activate(ui, h->keyboard, ipc, win);
        return true;
    }
    if (key == SDLK_ESCAPE) {
        mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
        return true;
    }
    return key != SDLK_F9 && key != SDLK_F12 && key != SDLK_COMMA &&
           !(key == SDLK_A && (ev->key.mod & SDL_KMOD_CTRL) && (ev->key.mod & SDL_KMOD_SHIFT));
}
