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

static const category pages[MZT_SETTINGS_PAGES] = {
    {"Appearance", "cover art light dark theme color scheme row height bar position truncate scroll", MZT_IMG_DISC, MZT_DLG_NONE},
    {"Library", "music directories scan exclude sources", MZT_IMG_NAV_LIBRARY, MZT_DLG_SOURCE_DIRS},
    {"Playback", "volume repeat shuffle follow slice skin layout preset sidebar status menu tabs", MZT_IMG_PLAY, MZT_DLG_NONE},
    {"Queue", "add append replace autoplay playlist mixes", MZT_IMG_NAV_QUEUE, MZT_DLG_NONE},
    {"Audio output", "device bit-perfect bit perfect alsa take over release delay", MZT_IMG_VOL_HIGH, MZT_DLG_PLAYBACK_PROFILE},
    {"Resume", "playback startup remember position", MZT_IMG_REPEAT, MZT_DLG_PLAYBACK_RESUME},
    {"Radio", "recommendations taste weights", MZT_IMG_RADIO, MZT_DLG_RADIO_CUSTOM},
    {"Search", "ranking relevance", MZT_IMG_NAV_SEARCH, MZT_DLG_RANKING},
    {"Shortcuts", "keyboard keybindings focus order", MZT_IMG_KEY, MZT_DLG_KEYBINDINGS},
    {"Scrobbling", "history listens scrobblers server address last.fm listenbrainz offline threshold seconds backfill", MZT_IMG_NAV_HISTORY, MZT_DLG_NONE},
    {"Recovery", "directory backup checkpoint restore", MZT_IMG_FOLDER_OUTLINE, MZT_DLG_CHECKPOINT_RESTORE},
    {"Panel order", "library panes arrangement", MZT_IMG_SORT, MZT_DLG_PANEL_ORDER},
    {"Artwork cache", "cover art disk space budget", MZT_IMG_DISC, MZT_DLG_ARTWORK_CACHE},
    {"Audio analysis", "semantic search provider features", MZT_IMG_WAVE, MZT_DLG_AUDIO_ANALYSIS},
    {"Track info", "fields metadata separator alignment spacing", MZT_IMG_MUSIC_NOTE, MZT_DLG_TRACK_INFO_CFG},
};

enum {
    FIND = MZT_SETTINGS_FIND, CLOSE, SYSTEM, LIGHT, DARK, SHORTER, TALLER,
    COVER, TOP, BOTTOM, SCROLL, TRUNCATE, RESET, APPLY, ITEMS_APPEND,
    ITEMS_REPLACE, MIX_APPEND, MIX_REPLACE, AUTOPLAY, PREV_SOURCE, NEXT_SOURCE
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
    h->hits[h->count++] = (mzt_settings_hit){b, text, action, selected};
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

void mzt_settings_begin(mzt_ui *ui) {
    ui->hub = (mzt_settings_hub){.open = true, .page = MZT_SETTINGS_PLAYBACK, .pending = -1, .keyboard = -1};
}

void mzt_settings_open(mzt_ui *ui, SDL_Window *win) {
    mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, win);
    mzt_clear_settings_focus(ui);
    ui->hub.page = MZT_SETTINGS_APPEARANCE;
    ui->hub.initial = ui->hub.draft = appearance(&ui->layout);
    mzt_sync_text_input_mode(ui, win);
}

bool mzt_settings_hosted(const mzt_ui *ui) {
    if (!ui->hub.open) return false;
    if (ui->hub.page == MZT_SETTINGS_SCROBBLING) return ui->active_modal == MZT_MODAL_SCROBBLING;
    mzt_dialog_id owner = pages[ui->hub.page].dialog;
    return owner == MZT_DLG_NONE ? ui->active_sheet == MZT_SHEET_SETTINGS : ui->dlg.active == owner;
}

static bool matches(int page, const char *q) {
    return !q[0] || SDL_strcasestr(pages[page].title, q) || SDL_strcasestr(pages[page].keywords, q);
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
    float row = fminf(41, floorf((body.y + body.height - y - 6 - gap * 2) / MZT_SETTINGS_PAGES));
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
            label(ui, rect(x + 41, y, rw - 49, row), h->pending == i ? "Discard edits?" : pages[i].title,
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

static void appearance_page(mzt_ui *ui, gishur_box b) {
    const mzt_theme *t = ui->theme;
    const mzt_appearance *a = &ui->hub.draft;
    float x = b.x + 16, w = b.width - 32;
    float y = b.y + 43;
    bool short_view = b.height < 510;
    float thumb = fminf(114, fmaxf(54, (b.height - 264) / 3));
    float col = floorf((w - 24) / 3);
    if (!short_view) {
        label(ui, rect(x, y, w, 28), "Color scheme", STYLE_SMALL_BOLD, t->text_primary, false);
        y += 28;
    }
    scheme(ui, rect(x, y, col, thumb), "System", SYSTEM, a->theme == MZT_THEME_SYSTEM);
    scheme(ui, rect(x + col + 12, y, col, thumb), "Light", LIGHT, a->theme == MZT_THEME_LIGHT);
    scheme(ui, rect(x + col * 2 + 24, y, col, thumb), "Dark", DARK, a->theme == MZT_THEME_DARK);
    y += thumb + 6;
    float rh = short_view ? 33 : 46;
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
    y = b.y + b.height - 41;
    button(ui, rect(x, y, 86, 29), "Reset", RESET, false, false);
    button(ui, rect(x + w - 158, y, 74, 29), "Cancel", CLOSE, false, false);
    button(ui, rect(x + w - 80, y, 80, 29), "Apply", APPLY, true, false);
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
    if (ui->hub.page != MZT_SETTINGS_APPEARANCE)
        button(ui, rect(b.x + b.width - 40, b.y + 9, 26, 26), "×", CLOSE, false, false);
    if (ui->hub.page == MZT_SETTINGS_APPEARANCE) appearance_page(ui, b);
    else if (st) queue_page(ui, st, b);
}

static bool dirty(const mzt_ui *ui) {
    const mzt_dialog_state *d = &ui->dlg;
    switch (ui->hub.page) {
    case MZT_SETTINGS_APPEARANCE: {
        const mzt_appearance *a = &ui->hub.initial, *b = &ui->hub.draft;
        return a->theme != b->theme || a->height != b->height || a->bottom != b->bottom ||
               a->cover != b->cover || a->scroll != b->scroll;
    }
    case MZT_SETTINGS_ARTWORK: return d->art_budget_dirty;
    case MZT_SETTINGS_TRACK_INFO: {
        static const char *const align[] = {"top", "center", "bottom"};
        const mzt_layout_config *c = &ui->layout;
        return d->ti_line_spacing_draft != c->ti_line_spacing ||
               d->ti_overflow_scroll_draft != c->ti_overflow_scroll ||
               d->ti_line_justify != c->ti_line_justify || d->ti_item_spacing != c->ti_item_spacing ||
               strcasecmp(d->ti_align_draft, c->ti_align) || strcasecmp(align[d->ti_vert_idx], c->ti_vert_align) ||
               strcmp(p6_text_input_text(&d->inputs[0]), c->ti_separator) ||
               memcmp(d->ti_field_order_draft, c->ti_field_order, sizeof(c->ti_field_order)) ||
               memcmp(d->ti_field_visible_draft, c->ti_field_visible, sizeof(c->ti_field_visible)) ||
               memcmp(d->ti_field_opacity, c->ti_field_opacity, sizeof(c->ti_field_opacity)) ||
               memcmp(d->ti_field_size, c->ti_field_size, sizeof(c->ti_field_size)) ||
               memcmp(d->ti_meta_order, c->ti_meta_order, sizeof(c->ti_meta_order)) ||
               memcmp(d->ti_meta_visible, c->ti_meta_visible, sizeof(c->ti_meta_visible)) ||
               memcmp(d->ti_meta_when, c->ti_meta_when, sizeof(c->ti_meta_when));
    }
    case MZT_SETTINGS_OUTPUT: return d->audio_draft_dirty;
    case MZT_SETTINGS_RADIO: return d->radio_draft_dirty || d->shuffle_draft_dirty;
    case MZT_SETTINGS_RESUME: return d->resume_draft_dirty;
    case MZT_SETTINGS_SEARCH: return d->ranking_draft_dirty;
    case MZT_SETTINGS_KEYS: return memcmp(&d->kb_draft, &ui->kb, sizeof(ui->kb)) != 0;
    case MZT_SETTINGS_PANELS:
        return memcmp(d->panel_order_draft, ui->layout.panel_order, sizeof(d->panel_order_draft)) ||
               d->panel_vis_draft[0] != ui->layout.show_artist_sidebar ||
               d->panel_vis_draft[1] != ui->layout.show_album_grid ||
               d->panel_vis_draft[2] != ui->layout.show_tracks_pane ||
               d->panel_vis_draft[3] != ui->layout.show_right_sidebar;
    default: return false;
    }
}

static void select_page(mzt_ui *ui, int index, mzt_ipc *ipc, SDL_Window *win) {
    mzt_settings_hub *h = &ui->hub;
    bool history = index == MZT_SETTINGS_SCROBBLING &&
                   (SDL_strcasestr(h->query, "history") || SDL_strcasestr(h->query, "listens"));
    h->searching = false;
    h->keyboard = -1;
    h->query[0] = '\0';
    mzt_sync_text_input_mode(ui, win);
    if (index == (int)h->page) {
        if (history) ui->history_modal_subtab = 0;
        h->pending = -1;
        return;
    }
    if (h->pending != index && dirty(ui)) {
        h->pending = index;
        mzt_ui_set_notice(ui, "Select the category again to discard unsaved changes.");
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
        if (index != MZT_SETTINGS_PLAYBACK) mzt_clear_settings_focus(ui);
    }
    *h = (mzt_settings_hub){.open = true, .page = (mzt_settings_page)index, .pending = -1, .keyboard = -1};
    h->initial = h->draft = appearance(&ui->layout);
    mzt_sync_text_input_mode(ui, win);
}

static void apply_appearance(mzt_ui *ui) {
    mzt_appearance a = ui->hub.draft;
    mzt_layout_config *cfg = &ui->layout;
    mzt_ui_set_theme(ui, a.theme);
    cfg->tracks_row_height = a.height;
    ui->bottom_bar_toggle.checked = cfg->player_bar_bottom = a.bottom;
    cfg->ti_overflow_scroll = a.scroll;
    int ci = mzt_col_table_find_kind(&cfg->track_cols, MZT_CK_COVER);
    if (ci >= 0 && a.cover != cfg->track_cols.cols[ci].visible) {
        cfg->track_cols.cols[ci].visible = a.cover;
        if (cfg->tracks_art_mode == MZT_ART_INLINE && a.cover) cfg->tracks_art_mode = MZT_ART_BOTH;
        else if (cfg->tracks_art_mode == MZT_ART_BOTH && !a.cover) cfg->tracks_art_mode = MZT_ART_INLINE;
    }
}

static int next_result(const mzt_settings_hub *h, int step) {
    int i = h->result;
    for (int k = 0; k < MZT_SETTINGS_PAGES; ++k) {
        i = (i + MZT_SETTINGS_PAGES + step) % MZT_SETTINGS_PAGES;
        if (matches(i, h->query)) return i;
    }
    return -1;
}

bool mzt_settings_activate(mzt_ui *ui, int action, mzt_ipc *ipc, SDL_Window *win) {
    mzt_settings_hub *h = &ui->hub;
    if (!mzt_settings_hosted(ui) || action < 0) return false;
    if (action < MZT_SETTINGS_PAGES) {
        select_page(ui, action, ipc, win);
        return true;
    }
    h->pending = -1;
    mzt_appearance *a = &h->draft;
    const mzt_ipc_state *st = ipc ? mzt_ipc_get_state(ipc) : NULL;
    switch (action) {
    case FIND:
        if (h->page == MZT_SETTINGS_SCROBBLING) {
            mzt_ui_commit_scrob_threshold(ui, ipc, win);
            mzt_ui_commit_scrob_inline(ui, ipc, win);
        }
        h->searching = true;
        h->result = (int)h->page;
        h->keyboard = -1;
        mzt_sync_text_input_mode(ui, win);
        break;
    case CLOSE: mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win); break;
    case SYSTEM: a->theme = MZT_THEME_SYSTEM; break;
    case LIGHT: a->theme = MZT_THEME_LIGHT; break;
    case DARK: a->theme = MZT_THEME_DARK; break;
    case SHORTER: if (a->height > 18) --a->height; break;
    case TALLER: if (a->height < 48) ++a->height; break;
    case COVER: a->cover = !a->cover; break;
    case TOP: case BOTTOM: a->bottom = action == BOTTOM; break;
    case SCROLL: case TRUNCATE: a->scroll = action == SCROLL; break;
    case RESET: {
        mzt_layout_config defaults = {0};
        mzt_layout_apply_preset(&defaults, MZT_PRESET_CLASSIC);
        *a = appearance(&defaults);
        break;
    }
    case APPLY:
        apply_appearance(ui);
        if (!mzt_ui_persist_workspace_runtime(ui)) {
            mzt_appearance draft = h->draft;
            h->draft = h->initial;
            apply_appearance(ui);
            h->draft = draft;
            mzt_ui_set_notice(ui, "Could not save the appearance settings.");
            break;
        }
        mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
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
    default: return false;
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
    if (!mzt_settings_hosted(ui) || ui->dlg.kb_capturing || ui->dlg.combo.open ||
        ui->hist_dest_popover_open || ui->repeat_select.expanded || ui->shuffle_select.expanded) return false;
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
        h->pending = -1;
        if (mzt_point_in_box(x, y, &h->rail)) return true;
        if (custom && !mzt_point_in_box(x, y, &h->body)) mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
        return custom;
    }
    if (ev->type == SDL_EVENT_TEXT_INPUT || (ev->type == SDL_EVENT_KEY_DOWN && ev->key.key != SDLK_TAB))
        h->pending = -1;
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
        select_page(ui, ((int)h->page + step + MZT_SETTINGS_PAGES) % MZT_SETTINGS_PAGES, ipc, win);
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
    return key != SDLK_F9 && key != SDLK_F12 && key != SDLK_COMMA;
}
