#include "ui_internal.h"
#include "ui_files.h"
#include "ui_catalogue_cache.h"
#include "p6/p6_utf8.h"
#include "json.h"
#include "sha256.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdalign.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

const p6_select_option MZT_REPEAT_OPTIONS[3] = {
    {"Off", 3U},
    {"All", 3U},
    {"One", 3U},
};
const char *const MZT_REPEAT_MODES[3] = {"off", "all", "one"};

const p6_select_option MZT_SHUFFLE_OPTIONS[4] = {
    {"Off", 3U},
    {"Queue", 5U},
    {"Library", 7U},
    {"Radio", 5U},
};
const char *const MZT_SHUFFLE_MODES[4] = {"off", "queue", "library", "radio"};

const char *const MZT_MENU_ITEMS[10] = {
    "Library", "View", "Queue", "Playlists", "Playback",
    "Radio", "History", "Extensions", "Settings", "Help",
};

/* ==================== Exact 10-Menu Top Bar Definitions (QT_CLASSIC_REFSPEC.md Section 3.1) ==================== */

static const mzt_menu_entry MENU_LIBRARY_ITEMS[] = {
    {"Scan enabled source directories", "F5", false, false, false, MZT_ACT_LIB_SCAN},
    {"Stop scan", NULL, false, false, false, MZT_ACT_LIB_STOP_SCAN},
    {"Force full rescan", NULL, false, false, false, MZT_ACT_LIB_FORCE_RESCAN},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Source directories...", NULL, false, false, false, MZT_ACT_LIB_SOURCE_DIRS},
    {"Link library roots...", NULL, false, false, false, MZT_ACT_LIB_LINK_ROOTS},
    {"Genre curation...", NULL, false, false, false, MZT_ACT_LIB_GENRE_CURATION},
    {"Audio analysis", NULL, false, false, true, MZT_ACT_LIB_AUDIO_ANALYSIS},
    {"Semantic search...", "Ctrl+Shift+F", false, false, false, MZT_ACT_LIB_SEMANTIC_SEARCH},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Checkpoint restore & recovery...", NULL, false, false, false, MZT_ACT_LIB_CHECKPOINTS},
    {"Legacy database adoption...", NULL, false, false, false, MZT_ACT_LIB_LEGACY_ADOPTION},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Show guessed metadata while scanning", NULL, false, true, false, MZT_ACT_LIB_GUESSED_META},
    {"Open library directory...", NULL, false, false, false, MZT_ACT_LIB_OPEN_DIR},
    {"Rating tags", NULL, false, false, true, MZT_ACT_LIB_RATING_TAGS},
    {"Scan power", NULL, false, false, true, MZT_ACT_LIB_SCAN_POWER},
    {"Remove missing tracks...", NULL, false, false, false, MZT_ACT_LIB_REMOVE_MISSING},
    {"MPD source...", NULL, false, false, false, MZT_ACT_LIB_MPD},
};

static const mzt_menu_entry MENU_VIEW_ITEMS[] = {
    {"Show tab bar", NULL, false, true, false, MZT_ACT_VIEW_TAB_BAR},
    {"Customize tabs...", NULL, false, false, false, MZT_ACT_VIEW_CUSTOMIZE_TABS},
    {"Panel order...", NULL, false, false, false, MZT_ACT_VIEW_PANEL_ORDER},
    {"Reset panel order to default", NULL, false, false, false, MZT_ACT_VIEW_RESET_PANEL_ORDER},
    {"Column options...", NULL, false, false, false, MZT_ACT_VIEW_COLUMN_OPTIONS},
    {"Playlist metadata display...", NULL, false, false, false, MZT_ACT_VIEW_PLAYLIST_METADATA},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Show track information pane", NULL, false, true, false, MZT_ACT_VIEW_TRACK_INFO},
    {"Track information panel...", NULL, false, false, false, MZT_ACT_VIEW_TRACK_INFO_PANEL},
    {"Album art resolution...", NULL, false, false, false, MZT_ACT_VIEW_ART_RES},
    {"Artwork cache...", NULL, false, false, false, MZT_ACT_VIEW_ARTWORK_CACHE},
    {"Retry missing artwork", NULL, false, false, false, MZT_ACT_RETRY_ARTWORK},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Separate Art column", NULL, false, true, false, MZT_ACT_VIEW_ART_SEPARATE},
    {"Art inline in Title", NULL, false, true, false, MZT_ACT_VIEW_ART_INLINE},
    {"List unsupported files in explorer", NULL, false, true, false, MZT_ACT_VIEW_UNSUPPORTED_FILES},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Save layout to config...", NULL, false, false, false, MZT_ACT_VIEW_SAVE_LAYOUT},
    {"Save skin to config...", NULL, false, false, false, MZT_ACT_VIEW_SAVE_SKIN},
    {"Reset layout to base", NULL, false, false, false, MZT_ACT_VIEW_RESET_LAYOUT},
    {"Reset all view preferences", NULL, false, false, false, MZT_ACT_VIEW_RESET_ALL},
};

static const mzt_menu_entry MENU_QUEUE_ITEMS[] = {
    {"Show queue", NULL, false, false, false, MZT_ACT_QUEUE_SHOW},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Clear play-next priority", NULL, false, false, false, MZT_ACT_QUEUE_CLEAR_PLAY_NEXT},
    {"Remove duplicates", NULL, false, false, false, MZT_ACT_QUEUE_DEDUPE},
    {"Clear queue", NULL, false, false, false, MZT_ACT_QUEUE_CLEAR},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Save current queue as...", NULL, false, false, false, MZT_ACT_QUEUE_SAVE_AS},
    {"Restore saved queue...", NULL, false, false, false, MZT_ACT_QUEUE_RESTORE},
};

static const mzt_menu_entry MENU_PLAYLISTS_ITEMS[] = {
    {"Show playlists", NULL, false, false, false, MZT_ACT_PL_SHOW},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"New playlist...", NULL, false, false, false, MZT_ACT_PL_NEW},
    {"New service playlist...", NULL, false, false, false, MZT_ACT_PL_REMOTE_CREATE},
    {"Review upstream...", NULL, false, false, false, MZT_ACT_PL_REMOTE_PUSH},
    {"Add song...", NULL, false, false, false, MZT_ACT_PL_ADD_SONG},
    {"Import playlist...", NULL, false, false, false, MZT_ACT_PL_IMPORT},
    {"Import portable data...", NULL, false, false, false, MZT_ACT_PL_IMPORT_PORTABLE},
    {"Export playlist...", NULL, false, false, false, MZT_ACT_PL_EXPORT},
    {"Export listener history (.mhm)...", NULL, false, false, false, MZT_ACT_PL_EXPORT_HISTORY},
    {"Export library bundle (.mlb)...", NULL, false, false, false, MZT_ACT_PL_EXPORT_LIBRARY},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Edit playlist comment...", NULL, false, false, false, MZT_ACT_PL_COMMENT},
    {"Resolve multi-matches (best guess)", NULL, false, false, false, MZT_ACT_PL_RESOLVE_MULTI},
    {"Remove missing tracks", NULL, false, false, false, MZT_ACT_PL_REMOVE_MISSING},
    {"Remove duplicates", NULL, false, false, false, MZT_ACT_PL_DEDUPE},
    {"Undo", NULL, false, false, false, MZT_ACT_PL_UNDO},
    {"Redo", NULL, false, false, false, MZT_ACT_PL_REDO},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Play playlist", NULL, false, false, false, MZT_ACT_PL_PLAY},
    {"Play playlist next", NULL, false, false, false, MZT_ACT_PL_PLAY_NEXT},
    {"Add playlist to queue", NULL, false, false, false, MZT_ACT_PL_ENQUEUE},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Rename playlist", NULL, false, false, false, MZT_ACT_PL_RENAME},
    {"Delete playlist", NULL, false, false, false, MZT_ACT_PL_DELETE},
};

/* Both menus expose the same commands. Only the flat Playback menu needs a prefix. */
#define STOP_AFTER_ITEMS(prefix) \
    {prefix "15 minutes", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_15M}, \
    {prefix "30 minutes", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_30M}, \
    {prefix "1 hour", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_60M}, \
    {prefix "2 hours", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_120M}, \
    {NULL, NULL, true, false, false, MZT_ACT_NONE}, \
    {prefix "Current song", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_1}, \
    {prefix "3 songs", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_3}, \
    {prefix "5 songs", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_5}, \
    {prefix "10 songs", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_10}, \
    {NULL, NULL, true, false, false, MZT_ACT_NONE}, \
    {prefix "Custom…", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_DLG}, \
    {"Cancel Stop after", NULL, false, false, false, MZT_ACT_PB_STOP_AFTER_CANCEL}

static const mzt_menu_entry MENU_STOP_AFTER_ITEMS[] = {STOP_AFTER_ITEMS("")};

static const mzt_menu_entry MENU_PLAYBACK_ITEMS[] = {
    {"Find playing track at source", "", false, false, false, MZT_ACT_PB_FIND_LIBRARY},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Play / Pause", "Space", false, false, false, MZT_ACT_PB_PLAY_PAUSE},
    {"Next", "]", false, false, false, MZT_ACT_PB_NEXT},
    {"Previous", "[", false, false, false, MZT_ACT_PB_PREV},
    {"Stop", NULL, false, false, false, MZT_ACT_PB_STOP},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Output & playback profile...", NULL, false, false, false, MZT_ACT_PB_PROFILE},
    {"Release device", NULL, false, false, false, MZT_ACT_PB_RELEASE_DEVICE},
    {"Playback resume...", NULL, false, false, false, MZT_ACT_PB_RESUME},
    {"Autoplay", NULL, false, true, false, MZT_ACT_PB_AUTOPLAY},
    {"Autoplay source", NULL, false, false, true, MZT_ACT_PB_AUTOPLAY_SOURCE},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    STOP_AFTER_ITEMS("Stop after: "),
};
#undef STOP_AFTER_ITEMS

static const mzt_menu_def *stop_after_entries(bool playback, const mzt_ipc_state *ipc) {
    /* Cancellation is the final row so a status change cannot retarget any earlier row. */
    enum {
        playback_count = sizeof(MENU_PLAYBACK_ITEMS) / sizeof(MENU_PLAYBACK_ITEMS[0]),
        timeline_count = sizeof(MENU_STOP_AFTER_ITEMS) / sizeof(MENU_STOP_AFTER_ITEMS[0])
    };
    static const mzt_menu_def menus[2][2] = {
        {{MENU_STOP_AFTER_ITEMS, timeline_count - 1}, {MENU_STOP_AFTER_ITEMS, timeline_count}},
        {{MENU_PLAYBACK_ITEMS, playback_count - 1}, {MENU_PLAYBACK_ITEMS, playback_count}}
    };
    return &menus[playback][ipc != NULL && ipc->stop_after_active];
}

const mzt_menu_def *mzt_stop_after_menu(const mzt_ipc_state *ipc) {
    return stop_after_entries(false, ipc);
}

const mzt_menu_def *mzt_visible_menu_def(int menu_idx, const mzt_ipc_state *ipc) {
    const mzt_menu_def *menu = mzt_get_menu_def(menu_idx);
    return menu && menu->entries == MENU_PLAYBACK_ITEMS ? stop_after_entries(true, ipc) : menu;
}

static const mzt_menu_entry MENU_RADIO_ITEMS[] = {
    {"Start radio from current track", NULL, false, false, false, MZT_ACT_RADIO_FROM_TRACK},
    {"Start artist radio", NULL, false, false, false, MZT_ACT_RADIO_ARTIST},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Play Rediscovery mix", NULL, false, false, false, MZT_ACT_RADIO_REDISCOVERY},
    {"Play Deep cuts mix", NULL, false, false, false, MZT_ACT_RADIO_DEEPCUTS},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Radio customization...", NULL, false, false, false, MZT_ACT_RADIO_CUSTOMIZE},
    {"Taste profile...", NULL, false, false, false, MZT_ACT_RADIO_TASTE_PROFILE},
    {"Ranking settings...", NULL, false, false, false, MZT_ACT_RADIO_RANKING},
    {"Genre curation...", NULL, false, false, false, MZT_ACT_RADIO_GENRE_CURATION},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Stop radio", NULL, false, false, false, MZT_ACT_RADIO_STOP},
    {"Adventurous (this session)", NULL, false, true, false, MZT_ACT_RADIO_ADVENTUROUS},
};

static const mzt_menu_entry MENU_HISTORY_ITEMS[] = {
    {"Listening history", NULL, false, false, false, MZT_ACT_HIST_LOG},
    {"Manage scrobblers", NULL, false, false, false, MZT_ACT_HIST_SCROBBLERS},
    {"Add scrobbler destination...", NULL, false, false, false, MZT_ACT_HIST_ADD_SCROBBLER},
    {"Backfill listening history", NULL, false, false, false, MZT_ACT_HIST_BACKFILL},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Offline mode (buffer listens locally)", NULL, false, true, false, MZT_ACT_HIST_OFFLINE},
};

static const mzt_menu_entry MENU_EXTENSIONS_ITEMS[] = {
    {"Extensions catalogue", NULL, false, false, false, MZT_ACT_EXT_CATALOGUE},
    {"Manage extensions", "Ctrl+Shift+A", false, false, false, MZT_ACT_EXT_MANAGE},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
};

static const mzt_menu_entry MENU_SETTINGS_ITEMS[] = {
    {"Search ranking...", NULL, false, false, false, MZT_ACT_SET_SEARCH_RANKING},
    {"Keybindings...", NULL, false, false, false, MZT_ACT_SET_KEYBINDINGS},
    {"Artwork cache...", NULL, false, false, false, MZT_ACT_SET_ARTWORK_CACHE},
    {"Recovery & checkpoints...", NULL, false, false, false, MZT_ACT_SET_CHECKPOINTS},
    {"Legacy library adoption...", NULL, false, false, false, MZT_ACT_SET_LEGACY_ADOPTION},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Theme: System (Follow OS)", NULL, false, true, false, MZT_ACT_SET_THEME_SYSTEM},
    {"Theme: Light", NULL, false, true, false, MZT_ACT_SET_THEME_LIGHT},
    {"Theme: Dark", NULL, false, true, false, MZT_ACT_SET_THEME_DARK},
    {"Skin...", NULL, false, false, false, MZT_ACT_SET_SKIN},
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Preferences & layout...", "Ctrl+,", false, false, false, MZT_ACT_SET_PREFS},
    {"Use compact menu", NULL, false, true, false, MZT_ACT_SET_COMPACT_MENU},
#if MUZAITEN_UMBER_DEV_TOOLS
    {NULL, NULL, true, false, false, MZT_ACT_NONE},
    {"Toggle Studio", "F12", false, false, false, MZT_ACT_SET_STUDIO},
    {"Drop Annotation Pin", "F9", false, false, false, MZT_ACT_SET_PIN},
#endif
};

static const mzt_menu_entry MENU_HELP_ITEMS[] = {
    {"Runtime Diagnostics...", NULL, false, false, false, MZT_ACT_HELP_DIAG},
    {"About muzaiten...", NULL, false, false, false, MZT_ACT_HELP_ABOUT},
    {.is_sep = true},
    {.label = "Quit", .action_id = MZT_ACT_HELP_QUIT},
};

static const mzt_menu_def MZT_MENUS[10] = {
    {MENU_LIBRARY_ITEMS,    (int)(sizeof(MENU_LIBRARY_ITEMS) / sizeof(MENU_LIBRARY_ITEMS[0]))},
    {MENU_VIEW_ITEMS,       (int)(sizeof(MENU_VIEW_ITEMS) / sizeof(MENU_VIEW_ITEMS[0]))},
    {MENU_QUEUE_ITEMS,      (int)(sizeof(MENU_QUEUE_ITEMS) / sizeof(MENU_QUEUE_ITEMS[0]))},
    {MENU_PLAYLISTS_ITEMS,  (int)(sizeof(MENU_PLAYLISTS_ITEMS) / sizeof(MENU_PLAYLISTS_ITEMS[0]))},
    {MENU_PLAYBACK_ITEMS,   (int)(sizeof(MENU_PLAYBACK_ITEMS) / sizeof(MENU_PLAYBACK_ITEMS[0]))},
    {MENU_RADIO_ITEMS,      (int)(sizeof(MENU_RADIO_ITEMS) / sizeof(MENU_RADIO_ITEMS[0]))},
    {MENU_HISTORY_ITEMS,    (int)(sizeof(MENU_HISTORY_ITEMS) / sizeof(MENU_HISTORY_ITEMS[0]))},
    {MENU_EXTENSIONS_ITEMS, (int)(sizeof(MENU_EXTENSIONS_ITEMS) / sizeof(MENU_EXTENSIONS_ITEMS[0]))},
    {MENU_SETTINGS_ITEMS,   (int)(sizeof(MENU_SETTINGS_ITEMS) / sizeof(MENU_SETTINGS_ITEMS[0]))},
    {MENU_HELP_ITEMS,       (int)(sizeof(MENU_HELP_ITEMS) / sizeof(MENU_HELP_ITEMS[0]))},
};

static bool push_top_extension_item(mzt_ui *ui, const mzt_ext_info *ext,
                                    const char *id, const char *label, bool invoke, bool needs_input) {
    if (ui->top_extension_count == ui->top_extension_cap) {
        size_t cap = ui->top_extension_cap ? ui->top_extension_cap * 2U : 16U;
        mzt_top_extension_item *items = realloc(ui->top_extension_items, cap * sizeof(*items));
        if (items == NULL) return false;
        ui->top_extension_items = items;
        ui->top_extension_cap = cap;
    }
    mzt_top_extension_item *item = &ui->top_extension_items[ui->top_extension_count++];
    item->invoke = invoke;
    item->needs_input = needs_input;
    cat_copy(item->extension_id, sizeof(item->extension_id), ext->id);
    cat_copy(item->target, sizeof(item->target), id);
    snprintf(item->label, sizeof(item->label), "%s: %s", ext->name[0] ? ext->name : ext->id, label);
    return true;
}

void mzt_build_top_extension_items(mzt_ui *ui, const mzt_ipc_state *st) {
    ui->top_extension_count = 0U;
    if (st == NULL) return;
    for (size_t ei = 0; ei < st->extension_count; ++ei) {
        const mzt_ext_info *ext = &st->extensions[ei];
        if (mzt_ext_can_browse(ext)) {
            if (ext->destination_count == 0 &&
                !push_top_extension_item(ui, ext, "", "Catalogue", false, false)) return;
            for (int di = 0; di < ext->destination_count; ++di) {
                const mzt_ext_dest *dest = &ext->destinations[di];
                if (!push_top_extension_item(ui, ext, dest->id, dest->label, false, false)) return;
            }
        }
        for (int ai = 0; ai < ext->action_count; ++ai) {
            const mzt_ext_action_def *action = &ext->actions[ai];
            if (mzt_ext_action_can_invoke(ext, action) &&
                !push_top_extension_item(ui, ext, action->id, action->label, true, action->needs_input)) return;
        }
    }
}

const mzt_menu_def *mzt_get_menu_def(int menu_idx) {
    if (menu_idx < 0 || menu_idx >= 10) return NULL;
    return &MZT_MENUS[menu_idx];
}

/* ==================== Text Styles & Measurement ==================== */

static inline float ui_sx(const mzt_ui *ui) {
    return (ui != NULL && ui->scale_x > 0.0f) ? ui->scale_x : 1.0f;
}

static inline float ui_sy(const mzt_ui *ui) {
    return (ui != NULL && ui->scale_y > 0.0f) ? ui->scale_y : 1.0f;
}

mzt_text_style mzt_style_info(uint32_t style_id) {
    switch (style_id) {
    case STYLE_HEADING:        return (mzt_text_style){15.0f, 700, 0U};
    case STYLE_TITLE:          return (mzt_text_style){14.0f, 700, 0U};
    case STYLE_BODY:           return (mzt_text_style){13.0f, 400, 0U};
    case STYLE_BODY_MEDIUM:    return (mzt_text_style){13.0f, 500, 0U};
    case STYLE_BODY_BOLD:      return (mzt_text_style){13.0f, 700, 0U};
    case STYLE_SMALL:          return (mzt_text_style){12.0f, 400, 0U};
    case STYLE_SMALL_MEDIUM:   return (mzt_text_style){12.0f, 500, 0U};
    case STYLE_SMALL_SEMIBOLD: return (mzt_text_style){12.0f, 600, 0U};
    case STYLE_SMALL_BOLD:     return (mzt_text_style){12.0f, 700, 0U};
    case STYLE_MONO:           return (mzt_text_style){11.0f, 400, 1U};
    case STYLE_MONO_BOLD:      return (mzt_text_style){11.0f, 700, 1U};
    case STYLE_CAPTION:        return (mzt_text_style){11.0f, 400, 0U};
    case STYLE_CAPTION_BOLD:   return (mzt_text_style){11.0f, 600, 0U};
    case STYLE_METRIC_VAL:     return (mzt_text_style){20.0f, 700, 1U};
    case STYLE_MONOGRAM:       return (mzt_text_style){18.0f, 700, 0U};
    case STYLE_MONOGRAM_LG:    return (mzt_text_style){32.0f, 700, 0U};
    default:                   return (mzt_text_style){13.0f, 400, 0U};
    }
}

/* Skin and layout files accept more than the window can use. The nearest usable size is
 * closer to what the file asks for than the built-in one. */
static float usable_size(float wanted, float lo, float hi, float fallback) {
    if (!isfinite(wanted) || wanted <= 0.0f) return fallback;
    return fminf(fmaxf(wanted, lo), hi);
}

mzt_text_style mzt_style_info_for(const mzt_ui *ui, uint32_t style_id) {
    mzt_text_style st = mzt_style_info(style_id);
    if (ui == NULL) return st;
    if (style_id == STYLE_BODY || style_id == STYLE_BODY_MEDIUM || style_id == STYLE_BODY_BOLD) {
        st.size = fmaxf(8.0f, st.size + usable_size(ui->skin.type.body_size, 8.0f, 24.0f, 12.0f) - 12.0f);
    } else if (style_id == STYLE_SMALL || style_id == STYLE_SMALL_MEDIUM ||
               style_id == STYLE_SMALL_SEMIBOLD || style_id == STYLE_SMALL_BOLD) {
        st.size = fmaxf(8.0f, st.size + usable_size(ui->skin.type.small_size, 8.0f, 24.0f, 11.5f) - 11.5f);
    }
    return st;
}

float mzt_ui_menu_height(const mzt_ui *ui) {
    return usable_size(ui != NULL ? ui->skin.geometry.menu_height : 0.0f, 18.0f, 36.0f, 22.0f);
}

float mzt_ui_nav_height(const mzt_ui *ui) {
    return usable_size(ui != NULL ? ui->skin.geometry.nav_height : 0.0f, 24.0f, 48.0f, 34.0f);
}

float mzt_ui_player_height(const mzt_ui *ui) {
    if (ui == NULL) return 66.0f;
    /* The built-in value leaves the height to the layout. */
    if (ui->skin.geometry.player_height > 0.0f && fabsf(ui->skin.geometry.player_height - 62.0f) > 0.5f) {
        return usable_size(ui->skin.geometry.player_height, 48.0f, 96.0f, 66.0f);
    }
    return usable_size((float)ui->layout.player_bar_height, 48.0f, 96.0f, 66.0f);
}

float mzt_ui_control_radius(const mzt_ui *ui) {
    float r = ui != NULL ? ui->skin.radius.control_r : 4.0f;
    return r >= 0.0f ? fminf(r, 12.0f) : 4.0f;
}

float mzt_ui_card_radius(const mzt_ui *ui) {
    float r = ui != NULL ? ui->skin.radius.card_r : 6.0f;
    return r >= 0.0f ? fminf(r, 16.0f) : 6.0f;
}

gishur_status mzt_gishur_umber_measure(void *user_data, gishur_id node_id,
                                       const gishur_text_spec *text,
                                       const gishur_text_constraint *constraint,
                                       gishur_paragraph_result *out_result) {
    const mzt_ui *ui = (const mzt_ui *)user_data;
    umber *core = ui != NULL ? ui->measure_core : NULL;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    mzt_text_style st = mzt_style_info_for(ui, text->style_id);
    float phys_px = ush_snap_font_px(st.size, sy);
    float wrap = (constraint != NULL && constraint->max_width > 0.0f) ? constraint->max_width : 0.0f;
    float wrap_phys = wrap > 0.0f ? (wrap * sx) : 0.0f;

    umber_extent ext = {0};
    if (core != NULL && text->utf8 != NULL && text->len > 0U) {
        ext = umber_measure(core, text->utf8, text->len, phys_px, st.weight, st.family, wrap_phys, NULL, 0U);
        ext.width /= sx;
        ext.line /= sy;
    } else {
        ext.width = (float)text->len * (st.size * 0.56f);
        ext.line = st.size * 1.35f;
        ext.lines = 1U;
    }
    if (ext.line <= 0.0f) ext.line = st.size * 1.35f;
    float h = ext.line * (float)(ext.lines > 0U ? ext.lines : 1U);
    float w = ext.width;
    if (constraint != NULL && constraint->max_width > 0.0f && w > constraint->max_width) {
        w = constraint->max_width;
    }

    gishur_paragraph_result res = {
        .token = {.handle = node_id.value, .version = 1U, .flags = 0U},
        .width = ceilf(w),
        .height = ceilf(h),
        .first_baseline = ceilf(ext.line * 0.78f),
        .last_baseline = ceilf(h - ext.line * 0.22f),
        .min_content_width = ceilf(st.size * 0.6f),
        .max_content_width = ceilf(ext.width),
        .line_count = ext.lines > 0U ? ext.lines : 1U,
        .flags = 0U,
    };
    *out_result = res;
    return GISHUR_OK;
}

static gishur_rect gishur_snap_with_umber(void *user_data, gishur_rect logical_rect,
                                          float scale_x, float scale_y) {
    (void)user_data;
    umber_rect ur = umber_snap_rect(logical_rect.x, logical_rect.y,
                                    logical_rect.width, logical_rect.height,
                                    scale_x, scale_y);
    return (gishur_rect){ur.x, ur.y, ur.w, ur.h};
}

gishur_hit_config mzt_ui_hit_config(void) {
    gishur_hit_config cfg = gishur_hit_config_default();
    cfg.scale_x = 1.0f;
    cfg.scale_y = 1.0f;
    cfg.snap = gishur_snap_with_umber;
    cfg.snap_user_data = NULL;
    return cfg;
}

gishur_hit_config mzt_ui_hit_config_for(const mzt_ui *ui) {
    gishur_hit_config cfg = gishur_hit_config_default();
    cfg.scale_x = ui_sx(ui);
    cfg.scale_y = ui_sy(ui);
    cfg.snap = gishur_snap_with_umber;
    cfg.snap_user_data = NULL;
    return cfg;
}

const char *mzt_arena_printf(mzt_ui *ui, const char *fmt, ...) {
    if (ui->text_used + 2U >= TEXT_ARENA_CAP) return "";
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(ui->text_arena + ui->text_used, TEXT_ARENA_CAP - ui->text_used, fmt, ap);
    va_end(ap);
    if (n < 0) return "";
    const char *ptr = ui->text_arena + ui->text_used;
    size_t adv = (size_t)n;
    if (ui->text_used + adv + 1U >= TEXT_ARENA_CAP) {
        adv = TEXT_ARENA_CAP - ui->text_used - 1U;
        ui->text_arena[TEXT_ARENA_CAP - 1U] = '\0';
    }
    ui->text_used += adv + 1U;
    return ptr;
}

static uint64_t ui_fnv1a64_bytes(const char *s, size_t len) {
    uint64_t h = UINT64_C(14695981039346656037);
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0U; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static void text_sample_fill(char dst[64], const char *str, size_t len) {
    if (len <= 64U) {
        if (len > 0U) memcpy(dst, str, len);
    } else {
        memcpy(dst, str, 48U);
        memcpy(dst + 48U, str + (len - 16U), 16U);
    }
}

static bool text_sample_match(const char sample[64], const char *str, size_t len) {
    if (len <= 64U) {
        return len == 0U || memcmp(sample, str, len) == 0;
    }
    return memcmp(sample, str, 48U) == 0 && memcmp(sample + 48U, str + (len - 16U), 16U) == 0;
}

static uint32_t float_to_u32_bits(float v) {
    uint32_t bits = 0U;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static void ensure_text_cache_core(mzt_ui *ui) {
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    if (ui->text_cache_core != ui->measure_core ||
        fabsf(ui->text_cache_sx - sx) > 0.0005f ||
        fabsf(ui->text_cache_sy - sy) > 0.0005f) {
        memset(ui->text_measure_cache, 0, sizeof(ui->text_measure_cache));
        memset(ui->text_measure_rr, 0, sizeof(ui->text_measure_rr));
        memset(ui->text_ellipsize_cache, 0, sizeof(ui->text_ellipsize_cache));
        memset(ui->text_ellipsize_rr, 0, sizeof(ui->text_ellipsize_rr));
        memset(ui->text_wrap_cache, 0, sizeof(ui->text_wrap_cache));
        memset(ui->text_wrap_rr, 0, sizeof(ui->text_wrap_rr));
        memset(ui->ascii_adv_cache, 0, sizeof(ui->ascii_adv_cache));
        ui->text_cache_core = ui->measure_core;
        ui->text_cache_sx = sx;
        ui->text_cache_sy = sy;
    }
}

static mzt_text_measure_entry *text_measure_cache_lookup(mzt_ui *ui, uint64_t h, uint32_t style_id,
                                                         uint32_t sbits, const char *str, size_t len,
                                                         uint32_t *out_set) {
    uint32_t set = (uint32_t)((h ^ ((uint64_t)style_id * UINT64_C(0x9e3779b97f4a7c15)) ^
                               ((uint64_t)sbits << 17)) & (uint64_t)MZT_TEXT_MEASURE_CACHE_SET_MASK);
    if (out_set != NULL) *out_set = set;
    mzt_text_measure_entry *base = &ui->text_measure_cache[set * MZT_TEXT_CACHE_WAYS];
    for (uint32_t w = 0U; w < MZT_TEXT_CACHE_WAYS; ++w) {
        mzt_text_measure_entry *e = &base[w];
        if (e->valid && e->hash == h && e->style_id == style_id &&
            e->size_bits == sbits && e->len == (uint32_t)len &&
            text_sample_match(e->sample, str, len)) {
            return e;
        }
    }
    return NULL;
}

static void text_measure_cache_store(mzt_ui *ui, uint32_t set, uint64_t h, uint32_t style_id,
                                     uint32_t sbits, const char *str, size_t len, float logical_w) {
    mzt_text_measure_entry *base = &ui->text_measure_cache[set * MZT_TEXT_CACHE_WAYS];
    uint32_t victim = (uint32_t)(ui->text_measure_rr[set] & (MZT_TEXT_CACHE_WAYS - 1U));
    for (uint32_t w = 0U; w < MZT_TEXT_CACHE_WAYS; ++w) {
        if (!base[w].valid) {
            victim = w;
            break;
        }
    }
    ui->text_measure_rr[set] = (uint8_t)((victim + 1U) & (MZT_TEXT_CACHE_WAYS - 1U));
    mzt_text_measure_entry *e = &base[victim];
    e->hash = h;
    e->style_id = style_id;
    e->size_bits = sbits;
    e->len = (uint32_t)len;
    e->width = logical_w;
    text_sample_fill(e->sample, str, len);
    e->valid = true;
}

static const mzt_ascii_adv_table *ensure_ascii_adv_table(mzt_ui *ui, uint32_t style_id,
                                                         mzt_text_style st, float phys_px,
                                                         uint32_t sbits) {
    if (ui == NULL || ui->measure_core == NULL || style_id >= MZT_ASCII_ADV_STYLE_CAP) return NULL;
    mzt_ascii_adv_table *tbl = &ui->ascii_adv_cache[style_id];
    if (tbl->valid && tbl->size_bits == sbits) return tbl;
    static const char k_ell[4] = "\xe2\x80\xa6";
    umber_extent ell = umber_measure(ui->measure_core, k_ell, 3U, phys_px, st.weight, st.family, 0.0f, NULL, 0U);
    if (ell.width <= 0.0f) return NULL;
    tbl->ellipsis_w = ell.width;
    for (uint32_t i = 0U; i < 95U; ++i) {
        char ch = (char)(32U + i);
        umber_extent ce = umber_measure(ui->measure_core, &ch, 1U, phys_px, st.weight, st.family, 0.0f, NULL, 0U);
        tbl->adv[i] = ce.width > 0.0f ? ce.width : 0.0f;
    }
    tbl->adv[95] = 0.0f;
    tbl->size_bits = sbits;
    tbl->valid = true;
    return tbl;
}

float mzt_measure_text_w_exact(mzt_ui *ui, const char *str, size_t len, uint32_t style_id) {
    if (ui == NULL || str == NULL || len == 0U) return 0.0f;
    mzt_text_style st = mzt_style_info_for(ui, style_id);
    if (ui->measure_core == NULL) {
        return (float)len * st.size * 0.56f;
    }
    ensure_text_cache_core(ui);
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float phys_px = ush_snap_font_px(st.size, sy);
    uint64_t h = ui_fnv1a64_bytes(str, len);
    uint32_t sbits = float_to_u32_bits(phys_px);
    uint32_t set = 0U;
    mzt_text_measure_entry *e = text_measure_cache_lookup(ui, h, style_id, sbits, str, len, &set);
    if (e != NULL) {
        return e->width;
    }
    umber_extent ext = umber_measure(ui->measure_core, str, (uint32_t)len,
                                     phys_px, st.weight, st.family, 0.0f, NULL, 0U);
    float logical_w = ext.width / sx;
    text_measure_cache_store(ui, set, h, style_id, sbits, str, len, logical_w);
    return logical_w;
}

static const char *mzt_arena_copy_bytes_len(mzt_ui *ui, const char *src, size_t len, uint32_t *out_len) {
    if (ui == NULL || src == NULL || len == 0U) {
        if (out_len != NULL) *out_len = 0U;
        return "";
    }
    if (ui->text_used + len + 1U > TEXT_ARENA_CAP) {
        if (ui->text_used + 2U >= TEXT_ARENA_CAP) {
            if (out_len != NULL) *out_len = 0U;
            return "";
        }
        len = TEXT_ARENA_CAP - ui->text_used - 1U;
    }
    char *dst = ui->text_arena + ui->text_used;
    memcpy(dst, src, len);
    dst[len] = '\0';
    ui->text_used += len + 1U;
    if (out_len != NULL) *out_len = (uint32_t)len;
    return dst;
}

static const char *mzt_arena_ellipsize_ex(mzt_ui *ui, const char *src, size_t slen,
                                          float max_w, uint32_t style_id,
                                          uint32_t *out_len, float *out_w) {
    if (out_len != NULL) *out_len = 0U;
    if (out_w != NULL) *out_w = 0.0f;
    if (src == NULL || slen == 0U) return "";
    if (max_w <= 4.0f || ui->measure_core == NULL) {
        const char *cp = mzt_arena_copy_bytes_len(ui, src, slen, out_len);
        if (out_w != NULL) *out_w = mzt_measure_text_w_exact(ui, src, slen, style_id);
        return cp;
    }

    ensure_text_cache_core(ui);
    mzt_text_style st = mzt_style_info_for(ui, style_id);
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float phys_px = ush_snap_font_px(st.size, sy);
    uint64_t h = ui_fnv1a64_bytes(src, slen);
    uint32_t sbits = float_to_u32_bits(phys_px);
    float max_px = max_w * sx;
    int32_t max_w_px = (int32_t)floorf(max_px);

    /* 1. Check 4-way measure cache first (90%+ of visible strings fit without ellipsizing). */
    uint32_t mset = 0U;
    mzt_text_measure_entry *me = text_measure_cache_lookup(ui, h, style_id, sbits, src, slen, &mset);
    if (me != NULL && me->width <= max_w) {
        const char *cp = mzt_arena_copy_bytes_len(ui, src, slen, out_len);
        if (out_w != NULL) *out_w = me->width;
        return cp;
    }

    /* 2. Check 4-way ellipsize cache for warm clipped strings. */
    uint32_t eset = (uint32_t)((h ^ ((uint64_t)style_id * UINT64_C(0x9e3779b97f4a7c15)) ^
                                ((uint64_t)(uint32_t)max_w_px * UINT64_C(0xbf58476d1ce4e5b9)) ^
                                ((uint64_t)sbits << 13)) & (uint64_t)MZT_TEXT_ELLIPSIZE_CACHE_SET_MASK);
    mzt_text_ellipsize_entry *ebase = &ui->text_ellipsize_cache[eset * MZT_TEXT_CACHE_WAYS];
    for (uint32_t w = 0U; w < MZT_TEXT_CACHE_WAYS; ++w) {
        mzt_text_ellipsize_entry *ee = &ebase[w];
        if (ee->valid && ee->hash == h && ee->style_id == style_id &&
            ee->size_bits == sbits && ee->max_w_px == max_w_px &&
            ee->src_len == (uint32_t)slen && text_sample_match(ee->sample, src, slen)) {
            const char *cp = mzt_arena_copy_bytes_len(ui, ee->out_text, (size_t)ee->out_len, out_len);
            if (out_w != NULL) *out_w = ee->out_width;
            return cp;
        }
    }

    /* 3. Cold string: fast ASCII advance-guided single-shape path, falling back to umber_ellipsize. */
    size_t avail = TEXT_ARENA_CAP - ui->text_used;
    if (avail < 16U) return "";
    char *dst = ui->text_arena + ui->text_used;

    bool all_ascii = (slen + 4U < avail);
    for (size_t i = 0U; all_ascii && i < slen; ++i) {
        unsigned char ch = (unsigned char)src[i];
        if (ch < 32U || ch > 126U) all_ascii = false;
    }

    if (all_ascii) {
        const mzt_ascii_adv_table *adv = ensure_ascii_adv_table(ui, style_id, st, phys_px, sbits);
        if (adv != NULL && max_px >= adv->ellipsis_w) {
            float est_px = 0.0f;
            float budget_px = max_px - adv->ellipsis_w;
            size_t est_cut = 0U;
            for (size_t i = 0U; i < slen; ++i) {
                float cw = adv->adv[(unsigned char)src[i] - 32U];
                if (est_px + cw <= budget_px) {
                    est_cut = i + 1U;
                    est_px += cw;
                } else {
                    break;
                }
            }

            umber_extent full_ext = umber_measure(ui->measure_core, src, (uint32_t)slen,
                                                  phys_px, st.weight, st.family, 0.0f, NULL, 0U);
            float full_lw = full_ext.width / sx;
            text_measure_cache_store(ui, mset, h, style_id, sbits, src, slen, full_lw);
            if (full_ext.width <= max_px) {
                const char *cp = mzt_arena_copy_bytes_len(ui, src, slen, out_len);
                if (out_w != NULL) *out_w = full_lw;
                return cp;
            }

            static const char k_ell[3] = {'\xe2', '\x80', '\xa6'};
            size_t cut = est_cut < slen ? est_cut : (slen > 0U ? slen - 1U : 0U);
            if (cut > 0U) memcpy(dst, src, cut);
            memcpy(dst + cut, k_ell, 3U);
            dst[cut + 3U] = '\0';
            umber_extent ext = umber_measure(ui->measure_core, dst, (uint32_t)(cut + 3U),
                                             phys_px, st.weight, st.family, 0.0f, NULL, 0U);
            if (ext.width > max_px) {
                while (cut > 0U && ext.width > max_px) {
                    cut--;
                    memcpy(dst + cut, k_ell, 3U);
                    dst[cut + 3U] = '\0';
                    ext = umber_measure(ui->measure_core, dst, (uint32_t)(cut + 3U),
                                        phys_px, st.weight, st.family, 0.0f, NULL, 0U);
                }
            } else {
                while (cut + 1U < slen) {
                    float next_cw = adv->adv[(unsigned char)src[cut] - 32U];
                    if (ext.width + next_cw * 0.50f > max_px) break;
                    size_t ncut = cut + 1U;
                    dst[cut] = src[cut];
                    memcpy(dst + ncut, k_ell, 3U);
                    dst[ncut + 3U] = '\0';
                    umber_extent next_ext = umber_measure(ui->measure_core, dst, (uint32_t)(ncut + 3U),
                                                          phys_px, st.weight, st.family, 0.0f, NULL, 0U);
                    if (next_ext.width <= max_px) {
                        cut = ncut;
                        ext = next_ext;
                    } else {
                        memcpy(dst + cut, k_ell, 3U);
                        dst[cut + 3U] = '\0';
                        break;
                    }
                }
            }

            size_t len = cut + 3U;
            ui->text_used += len + 1U;
            float ell_w = ext.width / sx;
            if (len < sizeof(ebase[0].out_text)) {
                uint32_t victim = (uint32_t)(ui->text_ellipsize_rr[eset] & (MZT_TEXT_CACHE_WAYS - 1U));
                for (uint32_t w = 0U; w < MZT_TEXT_CACHE_WAYS; ++w) {
                    if (!ebase[w].valid) { victim = w; break; }
                }
                ui->text_ellipsize_rr[eset] = (uint8_t)((victim + 1U) & (MZT_TEXT_CACHE_WAYS - 1U));
                mzt_text_ellipsize_entry *ee = &ebase[victim];
                ee->hash = h;
                ee->style_id = style_id;
                ee->size_bits = sbits;
                ee->max_w_px = max_w_px;
                ee->src_len = (uint32_t)slen;
                ee->out_len = (uint32_t)len;
                ee->out_width = ell_w;
                text_sample_fill(ee->sample, src, slen);
                memcpy(ee->out_text, dst, len + 1U);
                ee->valid = true;
            }
            if (out_len != NULL) *out_len = (uint32_t)len;
            if (out_w != NULL) *out_w = ell_w;
            return dst;
        }
    }

    umber_extent ell_ext = {0};
    if (umber_ellipsize(ui->measure_core, src, (uint32_t)slen, phys_px, st.weight, st.family,
                        max_px, UMBER_ELLIPSIZE_END, dst, avail, &ell_ext)) {
        size_t len = strlen(dst);
        ui->text_used += len + 1U;
        float ell_w = ell_ext.width / sx;
        bool unchanged = (len == slen && memcmp(dst, src, slen) == 0);
        if (unchanged) {
            text_measure_cache_store(ui, mset, h, style_id, sbits, src, slen, ell_w);
        } else if (len < sizeof(ebase[0].out_text)) {
            uint32_t victim = (uint32_t)(ui->text_ellipsize_rr[eset] & (MZT_TEXT_CACHE_WAYS - 1U));
            for (uint32_t w = 0U; w < MZT_TEXT_CACHE_WAYS; ++w) {
                if (!ebase[w].valid) { victim = w; break; }
            }
            ui->text_ellipsize_rr[eset] = (uint8_t)((victim + 1U) & (MZT_TEXT_CACHE_WAYS - 1U));
            mzt_text_ellipsize_entry *ee = &ebase[victim];
            ee->hash = h;
            ee->style_id = style_id;
            ee->size_bits = sbits;
            ee->max_w_px = max_w_px;
            ee->src_len = (uint32_t)slen;
            ee->out_len = (uint32_t)len;
            ee->out_width = ell_w;
            text_sample_fill(ee->sample, src, slen);
            memcpy(ee->out_text, dst, len + 1U);
            ee->valid = true;
        }
        if (out_len != NULL) *out_len = (uint32_t)len;
        if (out_w != NULL) *out_w = ell_w;
        return dst;
    }
    const char *cp = mzt_arena_copy_bytes_len(ui, src, slen, out_len);
    if (out_w != NULL) *out_w = (me != NULL) ? me->width : mzt_measure_text_w_exact(ui, src, slen, style_id);
    return cp;
}

const char *mzt_arena_ellipsize(mzt_ui *ui, const char *src, float max_w, uint32_t style_id) {
    if (src == NULL || src[0] == '\0') return "";
    return mzt_arena_ellipsize_ex(ui, src, strlen(src), max_w, style_id, NULL, NULL);
}

void mzt_format_duration(double sec, char out[32]) {
    if (sec < 0.0 || !isfinite(sec)) sec = 0.0;
    long total = (long)llround(sec);
    long h = total / 3600;
    long m = (total % 3600) / 60;
    long s = total % 60;
    if (h > 0) {
        snprintf(out, 32U, "%ld:%02ld:%02ld", h, m, s);
    } else {
        snprintf(out, 32U, "%ld:%02ld", m, s);
    }
}

double mzt_playback_redraw_ms(double elapsed_sec, double duration_ms, double rate, double seek_px, double frame_ms) {
    double wait = duration_ms > 0.0 && seek_px > 1.0 ? 0.5 * duration_ms / (seek_px * rate) : 250.0;
    /* The label rounds to the nearest second, so it changes at every half second. */
    double label = (floor(elapsed_sec + 0.5) + 0.5 - elapsed_sec) * 1000.0 / rate + 1.0;
    return fmax(frame_ms, fmin(250.0, fmin(wait, label)));
}

void mzt_format_bytes(uint64_t bytes, char out[24]) {
    if (bytes == 0U) {
        out[0] = '\0';
        return;
    }
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        snprintf(out, 24U, "%.1f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        snprintf(out, 24U, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        snprintf(out, 24U, "%.0f KB", (double)bytes / 1024.0);
    } else {
        snprintf(out, 24U, "%llu B", (unsigned long long)bytes);
    }
}

/* ==================== Umber Command Emission Helpers ==================== */

uint16_t mzt_push_clip(mzt_ui *ui, const gishur_box *b) {
    if (ui->clip_count >= MAX_CLIPS || b == NULL) return 0U;
    uint32_t idx = ui->clip_count++;
    umber_snap_clip(b->x, b->y, b->width, b->height, ui_sx(ui), ui_sy(ui), &ui->clips[idx * 4U]);
    return (uint16_t)(idx + 1U);
}

uint16_t mzt_push_clip_intersect(mzt_ui *ui, const gishur_box *b, uint16_t parent_clip) {
    if (ui == NULL || b == NULL) return parent_clip;
    if (ui->clip_count >= MAX_CLIPS) return parent_clip;
    int32_t cur[4];
    umber_snap_clip(b->x, b->y, b->width, b->height, ui_sx(ui), ui_sy(ui), cur);
    if (parent_clip > 0U && (uint32_t)(parent_clip - 1U) < ui->clip_count) {
        const int32_t *p = &ui->clips[(uint32_t)(parent_clip - 1U) * 4U];
        int32_t x0 = cur[0] > p[0] ? cur[0] : p[0];
        int32_t y0 = cur[1] > p[1] ? cur[1] : p[1];
        int32_t x1 = (cur[0] + cur[2]) < (p[0] + p[2]) ? (cur[0] + cur[2]) : (p[0] + p[2]);
        int32_t y1 = (cur[1] + cur[3]) < (p[1] + p[3]) ? (cur[1] + cur[3]) : (p[1] + p[3]);
        cur[0] = x0;
        cur[1] = y0;
        cur[2] = x1 > x0 ? (x1 - x0) : 0;
        cur[3] = y1 > y0 ? (y1 - y0) : 0;
    }
    uint32_t idx = ui->clip_count++;
    ui->clips[idx * 4U + 0U] = cur[0];
    ui->clips[idx * 4U + 1U] = cur[1];
    ui->clips[idx * 4U + 2U] = cur[2];
    ui->clips[idx * 4U + 3U] = cur[3];
    return (uint16_t)(idx + 1U);
}

static void emit_fill_phys(mzt_ui *ui, uint32_t elem, float x, float y, float w, float h,
                           float r_phys, uint32_t col, uint16_t clip) {
    if (ui->cmd_count >= MAX_COMMANDS || w <= 0.0f || h <= 0.0f) return;
    umber_command c;
    memset(&c, 0, sizeof(c));
    c.kind = UMBER_FILL;
    c.clip = clip;
    c.element = elem;
    c.x = x; c.y = y; c.w = w; c.h = h;
    c.radii[0] = c.radii[1] = c.radii[2] = c.radii[3] = r_phys;
    c.colour = col;
    ui->cmds[ui->cmd_count++] = c;
}

static void emit_border_phys(mzt_ui *ui, uint32_t elem, float x, float y, float w, float h,
                             float r_phys, float bw_phys, uint32_t col, uint16_t clip) {
    if (ui->cmd_count >= MAX_COMMANDS || w <= 0.0f || h <= 0.0f || bw_phys <= 0.0f) return;
    umber_command c;
    memset(&c, 0, sizeof(c));
    c.kind = UMBER_BORDER;
    c.clip = clip;
    c.element = elem;
    c.x = x; c.y = y; c.w = w; c.h = h;
    c.radii[0] = c.radii[1] = c.radii[2] = c.radii[3] = r_phys;
    c.colour = col;
    c.p[0] = bw_phys;
    c.p[2] = UMBER_BORDER_FLAT;
    ui->cmds[ui->cmd_count++] = c;
}

void mzt_emit_fill_xywh(void *ctx, uint32_t elem, float x, float y, float w, float h,
                        float r, uint32_t col, uint16_t clip) {
    mzt_ui *ui = (mzt_ui *)ctx;
    if (w <= 0.0f || h <= 0.0f) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float s = fminf(sx, sy);
    emit_fill_phys(ui, elem, x * sx, y * sy, w * sx, h * sy, r * s, col, clip);
}

void mzt_emit_border_xywh(void *ctx, uint32_t elem, float x, float y, float w, float h,
                          float r, float bw, uint32_t col, uint16_t clip) {
    mzt_ui *ui = (mzt_ui *)ctx;
    if (w <= 0.0f || h <= 0.0f || bw <= 0.0f) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float s = fminf(sx, sy);
    emit_border_phys(ui, elem, x * sx, y * sy, w * sx, h * sy, r * s, bw * s, col, clip);
}

void mzt_emit_grad_xywh(void *ctx, uint32_t elem, float x, float y, float w, float h,
                        float r, uint32_t c0, uint32_t c1, float deg, uint16_t clip) {
    mzt_ui *ui = (mzt_ui *)ctx;
    if (ui->cmd_count >= MAX_COMMANDS || w <= 0.0f || h <= 0.0f) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float s = fminf(sx, sy);
    umber_command c;
    memset(&c, 0, sizeof(c));
    c.kind = UMBER_GRADIENT;
    c.clip = clip;
    c.element = elem;
    c.x = x * sx; c.y = y * sy; c.w = w * sx; c.h = h * sy;
    c.radii[0] = c.radii[1] = c.radii[2] = c.radii[3] = r * s;
    c.colour = c0;
    c.colour2 = c1;
    c.p[0] = deg;
    ui->cmds[ui->cmd_count++] = c;
}

void mzt_emit_arc_xywh(void *ctx, uint32_t elem, float x, float y, float w, float h,
                       float bw, float start_turn, float sweep_turn, uint32_t col, uint16_t clip) {
    mzt_ui *ui = (mzt_ui *)ctx;
    if (ui->cmd_count >= MAX_COMMANDS || w <= 0.0f || h <= 0.0f || bw <= 0.0f) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float s = fminf(sx, sy);
    umber_command c;
    memset(&c, 0, sizeof(c));
    c.kind = UMBER_ARC;
    c.clip = clip;
    c.element = elem;
    c.x = x * sx; c.y = y * sy; c.w = w * sx; c.h = h * sy;
    c.colour = col;
    c.p[0] = bw * s;
    c.p[1] = start_turn;
    c.p[2] = sweep_turn;
    ui->cmds[ui->cmd_count++] = c;
}

void mzt_emit_image_xywh(mzt_ui *ui, uint32_t elem, uint32_t slot,
                         float x, float y, float w, float h,
                         float r, uint32_t tint, uint16_t clip) {
    if (ui->cmd_count >= MAX_COMMANDS || slot == 0U || w <= 0.0f || h <= 0.0f) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float s = fminf(sx, sy);
    bool is_ui_icon = ((slot >= 1U && slot <= (uint32_t)MZT_IMG_ALERT &&
                        slot != (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT &&
                        slot != (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK) ||
                       (slot >= (uint32_t)MZT_IMG_STAR_STRIP_TABLE_BASE &&
                        slot <= (uint32_t)MZT_IMG_STAR_STRIP_MAX));
    umber_command c;
    memset(&c, 0, sizeof(c));
    c.kind = UMBER_IMAGE;
    c.clip = clip;
    c.element = elem;
    if (is_ui_icon) {
        c.x = umber_snap_edge(x, sx);
        c.y = umber_snap_edge(y, sy);
        c.w = (float)mzt_icon_phys_px(w, sx);
        c.h = (float)mzt_icon_phys_px(h, sy);
    } else {
        umber_rect sr = umber_snap_rect(x, y, w, h, sx, sy);
        if (sr.w <= 0.0f || sr.h <= 0.0f) return;
        c.x = sr.x;
        c.y = sr.y;
        c.w = sr.w;
        c.h = sr.h;
    }
    c.radii[0] = c.radii[1] = c.radii[2] = c.radii[3] = r * s;
    c.colour = tint;
    c.ref = slot;
    ui->cmds[ui->cmd_count++] = c;
}

void mzt_emit_fill(mzt_ui *ui, uint32_t elem, const gishur_box *b, float r, uint32_t col, uint16_t clip) {
    if (b == NULL) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float s = fminf(sx, sy);
    umber_rect sr = umber_snap_rect(b->x, b->y, b->width, b->height, sx, sy);
    if (sr.w <= 0.0f || sr.h <= 0.0f) return;
    emit_fill_phys(ui, elem, sr.x, sr.y, sr.w, sr.h, r * s, col, clip);
}

void mzt_emit_border(mzt_ui *ui, uint32_t elem, const gishur_box *b, float r,
                     float width, uint32_t col, uint16_t clip) {
    if (b == NULL) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float s = fminf(sx, sy);
    umber_rect sr = umber_snap_rect(b->x, b->y, b->width, b->height, sx, sy);
    if (sr.w <= 0.0f || sr.h <= 0.0f) return;
    emit_border_phys(ui, elem, sr.x, sr.y, sr.w, sr.h, r * s, width * s, col, clip);
}

void mzt_emit_shadow(mzt_ui *ui, uint32_t elem, const gishur_box *b, float r,
                     float blur, float dy, uint32_t col, uint16_t clip) {
    if (ui->cmd_count >= MAX_COMMANDS || b == NULL || b->width <= 0.0f || b->height <= 0.0f) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float s = fminf(sx, sy);
    umber_rect sr = umber_snap_rect(b->x, b->y + dy, b->width, b->height, sx, sy);
    if (sr.w <= 0.0f || sr.h <= 0.0f) return;
    umber_command c;
    memset(&c, 0, sizeof(c));
    c.kind = UMBER_SHADOW;
    c.clip = clip;
    c.element = elem;
    c.x = sr.x; c.y = sr.y; c.w = sr.w; c.h = sr.h;
    c.radii[0] = c.radii[1] = c.radii[2] = c.radii[3] = r * s;
    c.colour = col;
    c.p[0] = blur * s;
    ui->cmds[ui->cmd_count++] = c;
}

void mzt_emit_text_raw(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                       const char *str, uint32_t len, uint32_t style_id, uint32_t col,
                       uint16_t clip) {
    if (ui->cmd_count >= MAX_COMMANDS || b == NULL || str == NULL || len == 0U) return;
    if (b->width <= 1.0f || b->height <= 1.0f) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    mzt_text_style st = mzt_style_info_for(ui, style_id);
    umber_command c;
    memset(&c, 0, sizeof(c));
    c.kind = UMBER_TEXT;
    c.clip = clip;
    c.element = elem;
    c.x = umber_snap_edge(b->x, sx);
    c.y = umber_snap_edge(b->y, sy);
    c.w = b->width * sx;
    c.h = b->height * sy;
    c.colour = col;
    c.p[0] = ush_snap_font_px(st.size, sy);
    c.p[1] = (float)st.weight;
    c.p[2] = 0.0f;
    c.ref = st.family;
    c.length = len;
    c.text = str;
    ui->cmds[ui->cmd_count++] = c;
}

void mzt_emit_text(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                   const char *str, uint32_t style_id, uint32_t col,
                   bool center_x, bool right_x, uint16_t clip) {
    if (ui->cmd_count >= MAX_COMMANDS || b == NULL || str == NULL || str[0] == '\0') return;
    if (b->width <= 1.0f || b->height <= 1.0f) return;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    mzt_text_style st = mzt_style_info_for(ui, style_id);
    uint32_t len = 0U;
    float fitted_w = 0.0f;
    const char *fitted = mzt_arena_ellipsize_ex(ui, str, strlen(str), b->width, style_id, &len, &fitted_w);
    if (fitted == NULL || len == 0U) return;

    float tx = b->x;
    float tw_box = b->width;
    if ((center_x || right_x) && ui->measure_core != NULL) {
        if (center_x && fitted_w < b->width) {
            tx = b->x + floorf((b->width - fitted_w) * 0.5f);
            tw_box = b->width - (tx - b->x) + 4.0f;
        } else if (right_x && fitted_w + 3.0f < b->width) {
            tx = b->x + floorf(b->width - fitted_w - 3.0f);
            tw_box = b->width - (tx - b->x) + 3.0f;
        }
    }

    umber_command c;
    memset(&c, 0, sizeof(c));
    c.kind = UMBER_TEXT;
    c.clip = clip;
    c.element = elem;
    c.x = umber_snap_edge(tx, sx);
    c.y = umber_snap_edge(b->y, sy);
    c.w = tw_box * sx;
    c.h = b->height * sy;
    c.colour = col;
    c.p[0] = ush_snap_font_px(st.size, sy);
    c.p[1] = (float)st.weight;
    c.p[2] = 0.0f;
    c.ref = st.family;
    c.length = len;
    c.text = fitted;
    ui->cmds[ui->cmd_count++] = c;
}

bool mzt_str_assign(char **dst, const char *src) {
    if (dst == NULL) return false;
    const char *s = src != NULL ? src : "";
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1U);
    if (copy == NULL) return false;
    memcpy(copy, s, len + 1U);
    free(*dst);
    *dst = copy;
    return true;
}

const char *mzt_str_or_empty(const char *s) {
    return s != NULL ? s : "";
}

static bool text_geom_hit_cb(void *userdata, const char *text, uint32_t length, float x,
                             umber_text_hit_result *out) {
    const mzt_text_geom_ctx *ctx = (const mzt_text_geom_ctx *)userdata;
    if (ctx == NULL || ctx->ui == NULL || out == NULL) return false;
    float sx = ui_sx(ctx->ui);
    float sy = ui_sy(ctx->ui);
    float phys_px = ush_snap_font_px(ctx->style.size, sy);
    bool ok = false;
    if (ctx->ui->renderer_mut != NULL) {
        ok = mzt_renderer_text_hit(ctx->ui->renderer_mut, text, length,
                                   phys_px, ctx->style.weight, ctx->style.family, x * sx, out);
    } else if (ctx->ui->measure_core != NULL) {
        ok = umber_text_hit(ctx->ui->measure_core, text, length,
                            phys_px, ctx->style.weight, ctx->style.family, x * sx, out);
    }
    if (ok) {
        out->caret_x /= sx;
    }
    return ok;
}

static bool text_geom_caret_cb(void *userdata, const char *text, uint32_t length, uint32_t byte_offset,
                               umber_text_caret_rect *out) {
    const mzt_text_geom_ctx *ctx = (const mzt_text_geom_ctx *)userdata;
    if (ctx == NULL || ctx->ui == NULL || out == NULL) return false;
    float sx = ui_sx(ctx->ui);
    float sy = ui_sy(ctx->ui);
    float phys_px = ush_snap_font_px(ctx->style.size, sy);
    bool ok = false;
    if (ctx->ui->renderer_mut != NULL) {
        ok = mzt_renderer_text_caret(ctx->ui->renderer_mut, text, length,
                                     phys_px, ctx->style.weight, ctx->style.family,
                                     byte_offset, out);
    } else if (ctx->ui->measure_core != NULL) {
        ok = umber_text_caret(ctx->ui->measure_core, text, length,
                              phys_px, ctx->style.weight, ctx->style.family,
                              byte_offset, out);
    }
    if (ok) {
        out->x /= sx;
        out->y /= sy;
        out->height /= sy;
    }
    return ok;
}

static uint32_t text_geom_sel_cb(void *userdata, const char *text, uint32_t length,
                                 uint32_t start_byte, uint32_t end_byte,
                                 umber_text_sel_rect *out_rects, uint32_t capacity) {
    const mzt_text_geom_ctx *ctx = (const mzt_text_geom_ctx *)userdata;
    if (ctx == NULL || ctx->ui == NULL) return 0U;
    float sx = ui_sx(ctx->ui);
    float sy = ui_sy(ctx->ui);
    float phys_px = ush_snap_font_px(ctx->style.size, sy);
    uint32_t n = 0U;
    if (ctx->ui->renderer_mut != NULL) {
        n = mzt_renderer_text_selection_rects(ctx->ui->renderer_mut, text, length,
                                              phys_px, ctx->style.weight, ctx->style.family,
                                              start_byte, end_byte, out_rects, capacity);
    } else if (ctx->ui->measure_core != NULL) {
        n = umber_text_selection_rects(ctx->ui->measure_core, text, length,
                                       phys_px, ctx->style.weight, ctx->style.family,
                                       start_byte, end_byte, out_rects, capacity);
    }
    if (out_rects != NULL) {
        uint32_t lim = n < capacity ? n : capacity;
        for (uint32_t i = 0U; i < lim; ++i) {
            out_rects[i].x /= sx;
            out_rects[i].width /= sx;
            out_rects[i].y /= sy;
            out_rects[i].height /= sy;
        }
    }
    return n;
}

p6_text_geom mzt_make_text_geom(mzt_text_geom_ctx *ctx, mzt_ui *ui, uint32_t style_id) {
    ctx->ui = ui;
    ctx->style = mzt_style_info_for(ui, style_id);
    return (p6_text_geom){
        .hit = text_geom_hit_cb,
        .caret = text_geom_caret_cb,
        .sel_rects = text_geom_sel_cb,
        .userdata = ctx,
    };
}

void mzt_blur_all_text_inputs(mzt_ui *ui) {
    if (ui == NULL) return;
    p6_text_input_set_focused(&ui->search_input, false, 0ULL);
    p6_text_input_set_focused(&ui->ext_search_input, false, 0ULL);
    mzt_ext_search_sync_target(ui, ui->ext_search_open || p6_text_input_text(&ui->ext_search_input)[0] != '\0',
                               mzt_now_ms());
    p6_text_input_set_focused(&ui->ext_install_input, false, 0ULL);
    p6_text_input_set_focused(&ui->ext_signin_text_input, false, 0ULL);
    p6_text_input_set_focused(&ui->ext_prefs_input, false, 0ULL);
    p6_text_input_set_focused(&ui->filter_artists_input, false, 0ULL);
    p6_text_input_set_focused(&ui->filter_albums_input, false, 0ULL);
    p6_text_input_set_focused(&ui->filter_tracks_input, false, 0ULL);
    p6_text_input_set_focused(&ui->psb_input, false, 0ULL);
    if (ui->active_modal == MZT_MODAL_SCROBBLING) {
        p6_text_input_set_focused(&ui->history_modal.inline_input, false, 0ULL);
        p6_text_input_set_focused(&ui->history_modal.thresh_input, false, 0ULL);
    } else {
        p6_text_input_set_focused(&ui->history_view.inline_input, false, 0ULL);
        p6_text_input_set_focused(&ui->history_view.thresh_input, false, 0ULL);
    }
    p6_text_input_set_focused(&ui->modal_text_input, false, 0ULL);
    p6_text_input_set_focused(&ui->add_pl_search_input, false, 0ULL);
    mzt_dialogs_blur_inputs(ui);
    ui->files_x.path_editing = ui->files_x.filter_focused = false;
    ui->lib_active_filter_panel = -1;
}

p6_text_input *mzt_active_text_input(mzt_ui *ui, uint32_t *out_style_id, gishur_box *out_text_box) {
    if (ui == NULL) return NULL;
    if (ui->active_sheet == MZT_SHEET_AUTH) {
        if (ui->ext_mgr_manage_open || ui->ext_mgr_storage_open || ui->ext_mgr_prefs_choice_open >= 0) return NULL;
        if (ui->ext_mgr_install_open && ui->ext_install_input.focused) {
            if (out_style_id != NULL) *out_style_id = STYLE_SMALL;
            if (out_text_box != NULL) *out_text_box = ui->last_ext_install_text_box;
            return &ui->ext_install_input;
        }
        if (ui->ext_signin_text_input.focused) {
            if (out_style_id != NULL) *out_style_id = STYLE_SMALL;
            if (out_text_box != NULL) *out_text_box = ui->last_ext_signin_text_box;
            return &ui->ext_signin_text_input;
        }
        if (ui->ext_mgr_prefs_open && ui->ext_mgr_prefs_focus_field >= 0 && ui->ext_prefs_input.focused) {
            if (out_style_id != NULL) *out_style_id = STYLE_SMALL;
            if (out_text_box != NULL) *out_text_box = ui->last_ext_prefs_text_box;
            return &ui->ext_prefs_input;
        }
        return NULL;
    }
    if (ui->active_sheet != MZT_SHEET_NONE) return NULL;
    if (ui->dlg.active != MZT_DLG_NONE) {
        if (ui->dlg.combo.open) return NULL;
        return mzt_dialogs_active_text_input(ui, out_style_id, out_text_box);
    }
    if (ui->active_modal == MZT_MODAL_TEXT_PROMPT && ui->modal_text_input.focused) {
        if (out_style_id != NULL) *out_style_id = STYLE_SMALL;
        if (out_text_box != NULL) *out_text_box = ui->last_prompt_text_box;
        return &ui->modal_text_input;
    }
    if (ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST && ui->add_pl_search_input.focused) {
        if (out_style_id != NULL) *out_style_id = STYLE_SMALL;
        if (out_text_box != NULL) *out_text_box = ui->last_add_pl_search_text_box;
        return &ui->add_pl_search_input;
    }
    if (!ui->hist_dest_popover_open &&
        (ui->active_modal == MZT_MODAL_SCROBBLING || !mzt_has_any_overlay(ui))) {
        mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
        if (pane != NULL && pane->inline_row >= 0 && pane->inline_input.focused) {
            if (out_style_id != NULL) *out_style_id = pane->inline_field == 0 ? STYLE_SMALL_BOLD : STYLE_SMALL;
            if (out_text_box != NULL) *out_text_box = pane->inline_box;
            return &pane->inline_input;
        }
        if (pane != NULL && pane->thresh_field != MZT_THRESH_NONE && pane->thresh_input.focused) {
            if (out_style_id != NULL) *out_style_id = STYLE_CAPTION;
            if (out_text_box != NULL) *out_text_box = pane->thresh_input_box;
            return &pane->thresh_input;
        }
    }
    if (mzt_has_any_overlay(ui)) return NULL;
    if (ui->psb_open && ui->psb_input.focused) {
        if (out_style_id != NULL) *out_style_id = STYLE_SMALL;
        if (out_text_box != NULL) *out_text_box = ui->last_psb_text_box;
        return &ui->psb_input;
    }
    if (ui->lib_active_filter_panel == 0 && ui->filter_artists_input.focused) {
        if (out_style_id != NULL) *out_style_id = STYLE_CAPTION;
        if (out_text_box != NULL) *out_text_box = ui->last_filter_text_box[0];
        return &ui->filter_artists_input;
    }
    if (ui->lib_active_filter_panel == 1 && ui->filter_albums_input.focused) {
        if (out_style_id != NULL) *out_style_id = STYLE_CAPTION;
        if (out_text_box != NULL) *out_text_box = ui->last_filter_text_box[1];
        return &ui->filter_albums_input;
    }
    if (ui->lib_active_filter_panel == 2 && ui->filter_tracks_input.focused) {
        if (out_style_id != NULL) *out_style_id = STYLE_CAPTION;
        if (out_text_box != NULL) *out_text_box = ui->last_filter_text_box[2];
        return &ui->filter_tracks_input;
    }
    if (ui->ext_search_input.focused && ui->view == MZT_VIEW_EXTENSIONS) {
        if (out_style_id != NULL) *out_style_id = STYLE_SMALL;
        if (out_text_box != NULL) *out_text_box = ui->last_ext_search_text_box;
        return &ui->ext_search_input;
    }
    if (ui->search_input.focused && ui->view == MZT_VIEW_SEARCH) {
        if (out_style_id != NULL) *out_style_id = STYLE_SMALL;
        if (out_text_box != NULL) *out_text_box = ui->last_search_text_box;
        return &ui->search_input;
    }
    return NULL;
}

static uint32_t emit_sel_rects_for_range(mzt_ui *ui, const char *str, uint32_t slen,
                                         const mzt_text_style *st,
                                         uint32_t s_byte, uint32_t e_byte,
                                         umber_text_sel_rect **out_heap,
                                         umber_text_sel_rect stack_rects[16]) {
    *out_heap = NULL;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float phys_px = ush_snap_font_px(st->size, sy);
    uint32_t n = 0U;
    if (ui->renderer_mut != NULL) {
        n = mzt_renderer_text_selection_rects(ui->renderer_mut, str, slen,
                                              phys_px, st->weight, st->family,
                                              s_byte, e_byte, stack_rects, 16U);
        if (n > 16U) {
            umber_text_sel_rect *hp = (umber_text_sel_rect *)malloc((size_t)n * sizeof(*hp));
            if (hp != NULL) {
                n = mzt_renderer_text_selection_rects(ui->renderer_mut, str, slen,
                                                      phys_px, st->weight, st->family,
                                                      s_byte, e_byte, hp, n);
                *out_heap = hp;
            } else {
                n = 16U;
            }
        }
    } else if (ui->measure_core != NULL) {
        n = umber_text_selection_rects(ui->measure_core, str, slen,
                                       phys_px, st->weight, st->family,
                                       s_byte, e_byte, stack_rects, 16U);
        if (n > 16U) {
            umber_text_sel_rect *hp = (umber_text_sel_rect *)malloc((size_t)n * sizeof(*hp));
            if (hp != NULL) {
                n = umber_text_selection_rects(ui->measure_core, str, slen,
                                               phys_px, st->weight, st->family,
                                               s_byte, e_byte, hp, n);
                *out_heap = hp;
            } else {
                n = 16U;
            }
        }
    }
    umber_text_sel_rect *dst = (*out_heap != NULL) ? *out_heap : stack_rects;
    for (uint32_t i = 0U; i < n; ++i) {
        dst[i].x /= sx;
        dst[i].width /= sx;
        dst[i].y /= sy;
        dst[i].height /= sy;
    }
    return n;
}

void mzt_emit_text_input(mzt_ui *ui, uint32_t elem, const gishur_box *box,
                         p6_text_input *ti, const char *placeholder,
                         uint32_t style_id, float pad_l, float pad_r,
                         float radius, uint16_t outer_clip, gishur_box *out_text_box) {
    if (ui == NULL || box == NULL || ti == NULL) return;
    const bool focused = ti->focused && (!mzt_has_any_overlay(ui) ||
        ti == mzt_active_text_input(ui, NULL, NULL));
    const mzt_theme *th = ui->theme;
    mzt_text_style st = mzt_style_info_for(ui, style_id);

    mzt_emit_fill(ui, elem, box, radius, th->input_bg, outer_clip);
    mzt_emit_border(ui, elem, box, radius, focused ? 1.5f : 1.0f,
                    focused ? th->accent : th->btn_border, outer_clip);

    float tw = box->width - pad_l - pad_r;
    if (tw < 4.0f) tw = 4.0f;
    gishur_box tb = {box->x + pad_l, box->y, tw, box->height, gishur_attach_idx_invalid(), 0U};
    if (out_text_box != NULL) *out_text_box = tb;

    mzt_text_geom_ctx gctx;
    p6_text_geom geom = mzt_make_text_geom(&gctx, ui, style_id);
    p6_text_input_ensure_caret_visible(ti, tb.width, &geom);

    uint16_t tclip = mzt_push_clip_intersect(ui, &tb, outer_clip);

    size_t disp_len = 0U;
    size_t pre_s = 0U, pre_e = 0U, caret_b = 0U;
    char *composed = p6_text_input_compose_alloc(ti, &disp_len, &pre_s, &pre_e, &caret_b);
    const char *disp = composed != NULL ? composed : p6_text_input_text(ti);
    if (composed == NULL) {
        disp_len = ti->len;
        caret_b = ti->caret <= ti->len ? ti->caret : ti->len;
    }

    if (disp_len == 0U) {
        if (placeholder != NULL && placeholder[0] != '\0') {
            mzt_emit_text(ui, elem, &tb, placeholder, style_id, th->text_muted, false, false, tclip);
        }
    } else {
        /* Copy display text into frame arena so umber_command borrows stable memory until draw. */
        const char *arena_disp = disp;
        if (ui->text_used + disp_len + 1U <= sizeof(ui->text_arena)) {
            char *dst = ui->text_arena + ui->text_used;
            memcpy(dst, disp, disp_len);
            dst[disp_len] = '\0';
            ui->text_used += disp_len + 1U;
            arena_disp = dst;
        } else {
            arena_disp = mzt_arena_ellipsize(ui, disp, tb.width + ti->scroll_x + 64.0f, style_id);
            disp_len = strlen(arena_disp);
        }

        if (focused && p6_text_input_has_selection(ti) && ti->preedit_len == 0U) {
            size_t ss = 0U, se = 0U;
            p6_text_input_selection_range(ti, &ss, &se);
            if (se > disp_len) se = disp_len;
            if (se > ss) {
                umber_text_sel_rect sbuf[16];
                umber_text_sel_rect *heap_r = NULL;
                uint32_t rc = emit_sel_rects_for_range(ui, arena_disp, (uint32_t)disp_len, &st,
                                                       (uint32_t)ss, (uint32_t)se, &heap_r, sbuf);
                const umber_text_sel_rect *rects = heap_r != NULL ? heap_r : sbuf;
                uint32_t sel_col = th->is_dark ? MZT_RGBA(53, 132, 228, 128) : MZT_RGBA(53, 132, 228, 88);
                float sel_h = st.size + 4.0f;
                if (sel_h > tb.height - 4.0f) sel_h = tb.height - 4.0f;
                if (sel_h < 8.0f) sel_h = tb.height;
                float sel_y = tb.y + floorf((tb.height - sel_h) * 0.5f);
                for (uint32_t ri = 0U; ri < rc; ++ri) {
                    float rx = tb.x + rects[ri].x - ti->scroll_x;
                    float rw = rects[ri].width;
                    if (rw > 0.25f) {
                        mzt_emit_fill_xywh(ui, elem, rx, sel_y, rw, sel_h, 2.0f, sel_col, tclip);
                    }
                }
                free(heap_r);
            }
        }

        umber_text_caret_rect end_cr = {0};
        (void)geom.caret(geom.userdata, arena_disp, (uint32_t)disp_len, (uint32_t)disp_len, &end_cr);
        float draw_w = end_cr.x + 24.0f;
        if (draw_w < tb.width) draw_w = tb.width;
        gishur_box draw_b = {tb.x - ti->scroll_x, tb.y, draw_w, tb.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text_raw(ui, elem, &draw_b, arena_disp, (uint32_t)disp_len, style_id, th->text_primary, tclip);

        /* Underlined IME preedit range */
        if (ti->preedit_len > 0U && pre_e > pre_s && pre_e <= disp_len) {
            umber_text_sel_rect sbuf[16];
            umber_text_sel_rect *heap_r = NULL;
            uint32_t rc = emit_sel_rects_for_range(ui, arena_disp, (uint32_t)disp_len, &st,
                                                   (uint32_t)pre_s, (uint32_t)pre_e, &heap_r, sbuf);
            const umber_text_sel_rect *rects = heap_r != NULL ? heap_r : sbuf;
            float ul_y = tb.y + floorf((tb.height + st.size) * 0.5f) + 1.0f;
            if (ul_y > tb.y + tb.height - 2.0f) ul_y = tb.y + tb.height - 2.0f;
            for (uint32_t ri = 0U; ri < rc; ++ri) {
                float rx = tb.x + rects[ri].x - ti->scroll_x;
                float rw = rects[ri].width;
                if (rw > 0.25f) {
                    mzt_emit_fill_xywh(ui, elem, rx, ul_y, rw, 1.5f, 0.0f, th->accent, tclip);
                }
            }
            free(heap_r);
        }
    }

    if (focused) {
        uint64_t now_u = (uint64_t)mzt_now_ms();
        uint64_t elapsed = (now_u >= ti->caret_reset_ms) ? (now_u - ti->caret_reset_ms) : 0ULL;
        bool blink_on = (ti->caret_reset_ms == 0ULL) || ((elapsed % 1060ULL) < 560ULL);
        if (blink_on) {
            umber_text_caret_rect cr = {0};
            if (disp_len > 0U && caret_b <= disp_len) {
                (void)geom.caret(geom.userdata, disp, (uint32_t)disp_len, (uint32_t)caret_b, &cr);
            }
            float cx = floorf(tb.x + cr.x - ti->scroll_x);
            if (cx < tb.x) cx = tb.x;
            if (cx > tb.x + tb.width - 2.0f) cx = tb.x + tb.width - 2.0f;
            float ch = st.size + 4.0f;
            if (ch > tb.height - 6.0f) ch = tb.height - 6.0f;
            if (ch < 8.0f) ch = tb.height - 2.0f;
            float cy = tb.y + floorf((tb.height - ch) * 0.5f);
            mzt_emit_fill_xywh(ui, elem, cx, cy, 1.5f, ch, 0.5f, th->text_primary, tclip);
        }
    }

    free(composed);
}

/* Inline case-insensitive substring match highlighting via selection-rect backdrops. */
void mzt_emit_highlighted_text(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                               const char *str, const char *query,
                               uint32_t style_normal, uint32_t style_bold,
                               uint32_t col_normal, uint32_t col_match, uint16_t clip) {
    if (str == NULL || str[0] == '\0' || b == NULL) return;
    if (query == NULL || query[0] == '\0') {
        mzt_emit_text(ui, elem, b, str, style_normal, col_normal, false, false, clip);
        return;
    }

    size_t slen = strlen(str);
    size_t qlen = strlen(query);
    mzt_span stack_sp[16];
    mzt_span *heap_sp = NULL;
    mzt_span *sp = stack_sp;
    int sp_count = 0;
    int sp_cap = 16;

    size_t pos = 0U;
    while (pos + qlen <= slen) {
        size_t k = 0U;
        while (k < qlen && tolower((unsigned char)str[pos + k]) == tolower((unsigned char)query[k])) {
            k++;
        }
        if (k == qlen) {
            if (sp_count >= sp_cap) {
                int ncap = sp_cap * 2;
                mzt_span *ns = (mzt_span *)malloc((size_t)ncap * sizeof(*ns));
                if (ns == NULL) break;
                memcpy(ns, sp, (size_t)sp_count * sizeof(*ns));
                free(heap_sp);
                heap_sp = ns;
                sp = ns;
                sp_cap = ncap;
            }
            sp[sp_count].start = (uint32_t)pos;
            sp[sp_count].end = (uint32_t)(pos + qlen);
            sp_count++;
            pos += qlen;
        } else {
            pos++;
        }
    }

    mzt_emit_span_highlighted_text(ui, elem, b, str, sp, sp_count,
                                   style_normal, style_bold, col_normal, col_match, clip);
    free(heap_sp);
}

void mzt_emit_span_highlighted_text(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                    const char *str, const mzt_span *spans, int span_count,
                                    uint32_t style_normal, uint32_t style_bold,
                                    uint32_t col_normal, uint32_t col_match, uint16_t clip) {
    (void)style_bold;
    (void)col_match;
    if (str == NULL || str[0] == '\0' || b == NULL) return;
    if (spans == NULL || span_count <= 0) {
        mzt_emit_text(ui, elem, b, str, style_normal, col_normal, false, false, clip);
        return;
    }

    const char *fitted = mzt_arena_ellipsize(ui, str, b->width, style_normal);
    if (fitted == NULL || fitted[0] == '\0') return;
    uint32_t flen = (uint32_t)strlen(fitted);
    mzt_text_style st = mzt_style_info_for(ui, style_normal);
    const mzt_theme *th = ui->theme;
    uint32_t hi_bg = th->is_dark ? MZT_RGBA(246, 211, 45, 76) : MZT_RGBA(246, 211, 45, 118);

    float bg_h = st.size + 3.0f;
    if (bg_h > b->height) bg_h = b->height;
    float bg_y = b->y + floorf((b->height - bg_h) * 0.5f);
    float max_x = b->x + b->width;

    for (int i = 0; i < span_count; ++i) {
        uint32_t s = spans[i].start;
        uint32_t e = spans[i].end;
        if (s >= flen) continue;
        if (e > flen) e = flen;
        if (e <= s) continue;

        umber_text_sel_rect sbuf[16];
        umber_text_sel_rect *heap_r = NULL;
        uint32_t rc = emit_sel_rects_for_range(ui, fitted, flen, &st, s, e, &heap_r, sbuf);
        const umber_text_sel_rect *rects = heap_r != NULL ? heap_r : sbuf;
        for (uint32_t ri = 0U; ri < rc; ++ri) {
            float rx0 = b->x + rects[ri].x - 1.0f;
            float rx1 = b->x + rects[ri].x + rects[ri].width + 1.0f;
            if (rx0 < b->x) rx0 = b->x;
            if (rx1 > max_x) rx1 = max_x;
            if (rx1 > rx0 + 0.5f) {
                mzt_emit_fill_xywh(ui, elem, rx0, bg_y, rx1 - rx0, bg_h, 2.0f, hi_bg, clip);
            }
        }
        free(heap_r);
    }

    mzt_emit_text_raw(ui, elem, b, fitted, flen, style_normal, col_normal, clip);
}

/* Crisp 5-star row rendered via DPI-exact UMBER_IMAGE textures (0..100 in 10-pt half-star steps).
 * Centers each star inside its star_step slot so total 5-star strip width stays exactly 5 * star_step
 * and every star midpoint aligns 1:1 with its half-star hit boundary. */
void mzt_emit_stars_row(mzt_ui *ui, uint32_t elem, float x, float cy,
                        int rating0to100, float star_step, float star_draw_sz,
                        bool on_accent_sel, bool show_when_unrated, uint16_t clip) {
    if (rating0to100 <= 0 && !show_when_unrated) return;
    const mzt_theme *th = ui->theme;
    uint32_t fill_col = on_accent_sel ? th->text_on_accent : th->star_filled;
    uint32_t empty_col = on_accent_sel ? MZT_RGBA(255, 255, 255, 64) : th->star_empty;
    uint32_t half_slot = on_accent_sel ? MZT_IMG_STAR_HALF_SEL : MZT_IMG_STAR_HALF;
    float top_y = cy - star_draw_sz * 0.5f;
    float pad_x = (star_step > star_draw_sz) ? (star_step - star_draw_sz) * 0.5f : 0.0f;

    /* Fast path: emit 1 pre-composited 5-star strip image instead of 5 separate star commands. */
    if (!on_accent_sel && elem != (uint32_t)ID_PB_RATING_STRIP && ui->icon_bank.theme_uploaded) {
        float sx_scale = ui_sx(ui);
        float sy_scale = ui_sy(ui);
        if (fabsf(sx_scale - sy_scale) < 0.01f &&
            fabsf(star_step - 18.0f) < 0.01f && fabsf(star_draw_sz - 16.0f) < 0.01f) {
            int hs = 0;
            if (rating0to100 >= 10) {
                hs = rating0to100 / 10;
                if (hs > 10) hs = 10;
            }
            int step_px = mzt_icon_phys_px(star_step, sx_scale);
            int sz_px = mzt_icon_phys_px(star_draw_sz, sx_scale);
            float strip_w_logical = (float)(4 * step_px + sz_px) / sx_scale;
            mzt_emit_image_xywh(ui, elem, (uint32_t)MZT_IMG_STAR_STRIP_TABLE_BASE + (uint32_t)hs,
                                x + pad_x, top_y, strip_w_logical, star_draw_sz,
                                0.0f, MZT_RGBA(255, 255, 255, 255), clip);
            return;
        }
    }

    for (int s = 0; s < 5; ++s) {
        float sx = x + (float)s * star_step + pad_x;
        int full_thresh = (s + 1) * 20;
        int half_thresh = s * 20 + 10;
        if (rating0to100 >= full_thresh) {
            mzt_emit_image_xywh(ui, elem, MZT_IMG_STAR_FULL, sx, top_y, star_draw_sz, star_draw_sz,
                                0.0f, fill_col, clip);
        } else if (rating0to100 >= half_thresh) {
            /* Pre-composited clean half star: left filled + right empty, ZERO stray outline */
            mzt_emit_image_xywh(ui, elem, half_slot, sx, top_y, star_draw_sz, star_draw_sz,
                                0.0f, MZT_RGBA(255, 255, 255, 255), clip);
        } else {
            mzt_emit_image_xywh(ui, elem, MZT_IMG_STAR_EMPTY, sx, top_y, star_draw_sz, star_draw_sz,
                                0.0f, empty_col, clip);
        }
    }
}

float mzt_measure_text_w(mzt_ui *ui, const char *str, uint32_t style_id) {
    if (str == NULL || str[0] == '\0') return 0.0f;
    return ceilf(mzt_measure_text_w_exact(ui, str, strlen(str), style_id));
}

bool mzt_wrap_two_lines(mzt_ui *ui, const char *src, size_t slen, float max_w,
                        uint32_t style_id, size_t *out_l1_len, size_t *out_l2_off) {
    if (out_l1_len != NULL) *out_l1_len = slen;
    if (out_l2_off != NULL) *out_l2_off = slen;
    if (ui == NULL || src == NULL || slen == 0U || max_w <= 8.0f || ui->measure_core == NULL) {
        return false;
    }

    ensure_text_cache_core(ui);
    mzt_text_style st = mzt_style_info_for(ui, style_id);
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    float phys_px = ush_snap_font_px(st.size, sy);
    uint64_t h = ui_fnv1a64_bytes(src, slen);
    uint32_t sbits = float_to_u32_bits(phys_px);
    int32_t max_w_px = (int32_t)floorf(max_w * sx);

    uint32_t mset = 0U;
    mzt_text_measure_entry *me = text_measure_cache_lookup(ui, h, style_id, sbits, src, slen, &mset);
    if (me != NULL && me->width <= max_w) {
        return false;
    }

    uint32_t wset = (uint32_t)((h ^ ((uint64_t)style_id * UINT64_C(0x9e3779b97f4a7c15)) ^
                                ((uint64_t)(uint32_t)max_w_px * UINT64_C(0xbf58476d1ce4e5b9)) ^
                                ((uint64_t)sbits << 11)) & (uint64_t)MZT_TEXT_WRAP_CACHE_SET_MASK);
    mzt_text_wrap_entry *wbase = &ui->text_wrap_cache[wset * MZT_TEXT_CACHE_WAYS];
    for (uint32_t w = 0U; w < MZT_TEXT_CACHE_WAYS; ++w) {
        mzt_text_wrap_entry *we = &wbase[w];
        if (we->valid && we->hash == h && we->style_id == style_id &&
            we->size_bits == sbits && we->max_w_px == max_w_px &&
            we->src_len == (uint32_t)slen && text_sample_match(we->sample, src, slen)) {
            if (out_l1_len != NULL) *out_l1_len = (size_t)we->l1_len;
            if (out_l2_off != NULL) *out_l2_off = (size_t)we->l2_off;
            return we->l2_off < we->src_len;
        }
    }

    uint32_t brk = 0U;
    umber_extent ext = umber_measure(ui->measure_core, src, (uint32_t)slen,
                                     phys_px, st.weight, st.family, max_w * sx, &brk, 1U);
    uint32_t l1_len = (uint32_t)slen;
    uint32_t l2_off = (uint32_t)slen;
    if (ext.breaks == 0U || brk == 0U || brk >= (uint32_t)slen) {
        float logical_w = ext.width / sx;
        if (logical_w <= max_w) {
            text_measure_cache_store(ui, mset, h, style_id, sbits, src, slen, logical_w);
        }
    } else {
        l1_len = brk;
        while (l1_len > 0U && src[l1_len - 1U] == ' ') l1_len--;
        l2_off = brk;
        while (l2_off < (uint32_t)slen && src[l2_off] == ' ') l2_off++;
        if (l1_len == 0U || l2_off >= (uint32_t)slen) {
            l1_len = (uint32_t)slen;
            l2_off = (uint32_t)slen;
        }
    }

    uint32_t victim = (uint32_t)(ui->text_wrap_rr[wset] & (MZT_TEXT_CACHE_WAYS - 1U));
    for (uint32_t w = 0U; w < MZT_TEXT_CACHE_WAYS; ++w) {
        if (!wbase[w].valid) { victim = w; break; }
    }
    ui->text_wrap_rr[wset] = (uint8_t)((victim + 1U) & (MZT_TEXT_CACHE_WAYS - 1U));
    mzt_text_wrap_entry *we = &wbase[victim];
    we->hash = h;
    we->style_id = style_id;
    we->size_bits = sbits;
    we->max_w_px = max_w_px;
    we->src_len = (uint32_t)slen;
    we->l1_len = l1_len;
    we->l2_off = l2_off;
    text_sample_fill(we->sample, src, slen);
    we->valid = true;

    if (out_l1_len != NULL) *out_l1_len = (size_t)l1_len;
    if (out_l2_off != NULL) *out_l2_off = (size_t)l2_off;
    return l2_off < (uint32_t)slen;
}

p6_rect mzt_box_to_p6_rect(const gishur_box *b) {
    if (b == NULL) return (p6_rect){0};
    umber_rect sr = umber_snap_rect(b->x, b->y, b->width, b->height, 1.0f, 1.0f);
    return (p6_rect){.x = sr.x, .y = sr.y, .width = sr.w, .height = sr.h};
}

bool mzt_point_in_box(float px, float py, const gishur_box *b) {
    if (b == NULL) return false;
    umber_rect sr = umber_snap_rect(b->x, b->y, b->width, b->height, 1.0f, 1.0f);
    float dpx = 0.0f, dpy = 0.0f;
    umber_logical_to_pixel(px, py, 1.0f, 1.0f, &dpx, &dpy);
    return umber_rect_contains_pixel(sr, dpx, dpy) != 0;
}

bool mzt_point_in_popup(float px, float py, const mzt_popup_rect *p) {
    if (p == NULL || !p->visible) return false;
    return px >= p->x && px <= p->x + p->w && py >= p->y && py <= p->y + p->h;
}

bool mzt_find_box(const gishur_frame *f, uint64_t id, gishur_box *out) {
    return gishur_frame_find_box(f, gishur_id_make(id), NULL, out);
}

void mzt_box_lut_rebuild(mzt_ui *ui, const gishur_frame *f) {
    if (ui == NULL || f == NULL || f->boxes == NULL || f->ids == NULL ||
        f->node_count == 0U || f->node_count > (MZT_BOX_LUT_SIZE / 2U)) {
        if (ui != NULL) ui->box_lut_valid = false;
        return;
    }
    ui->box_lut_cur_gen++;
    if (ui->box_lut_cur_gen == 0U) {
        memset(ui->box_lut_gen, 0, sizeof(ui->box_lut_gen));
        ui->box_lut_cur_gen = 1U;
    }
    uint32_t gen = ui->box_lut_cur_gen;
    for (uint32_t i = 0U; i < f->node_count; ++i) {
        uint64_t key = f->ids[i].value;
        uint32_t slot = (uint32_t)(((key * UINT64_C(11400714819323198485)) >> 53) & (uint64_t)MZT_BOX_LUT_MASK);
        while (ui->box_lut_gen[slot] == gen) {
            if (ui->box_lut_keys[slot] == key) break;
            slot = (slot + 1U) & MZT_BOX_LUT_MASK;
        }
        if (ui->box_lut_gen[slot] != gen) {
            ui->box_lut_gen[slot] = gen;
            ui->box_lut_keys[slot] = key;
            ui->box_lut_idx[slot] = i;
        }
    }
    ui->box_lut_boxes = f->boxes;
    ui->box_lut_seq = f->sequence;
    ui->box_lut_valid = true;
}

bool mzt_find_box_ui(const mzt_ui *ui, const gishur_frame *f, uint64_t id, gishur_box *out) {
    if (f == NULL || f->boxes == NULL) return false;
    if (ui != NULL && ui->box_lut_valid && ui->box_lut_boxes == f->boxes && ui->box_lut_seq == f->sequence) {
        uint32_t gen = ui->box_lut_cur_gen;
        uint32_t slot = (uint32_t)(((id * UINT64_C(11400714819323198485)) >> 53) & (uint64_t)MZT_BOX_LUT_MASK);
        while (ui->box_lut_gen[slot] == gen) {
            if (ui->box_lut_keys[slot] == id) {
                if (out != NULL) *out = f->boxes[ui->box_lut_idx[slot]];
                return true;
            }
            slot = (slot + 1U) & MZT_BOX_LUT_MASK;
        }
        return false;
    }
    return gishur_frame_find_box(f, gishur_id_make(id), NULL, out);
}

gishur_node_idx mzt_push_node(gishur_ctx *ctx, const gishur_decl *d) {
    gishur_node_idx idx = gishur_node_idx_invalid();
    (void)gishur_node_push(ctx, d, &idx);
    return idx;
}

gishur_node_idx mzt_push_text_node(gishur_ctx *ctx, uint64_t id, gishur_node_idx parent,
                                   const char *txt, uint32_t style_id,
                                   gishur_axis_sizing w, gishur_axis_sizing h) {
    gishur_decl d = gishur_decl_default(gishur_id_make(id), parent);
    d.width = w;
    d.height = h;
    if (txt != NULL && txt[0] != '\0') {
        d.flags = GISHUR_DECL_HAS_TEXT;
        d.text.utf8 = txt;
        d.text.len = (uint32_t)strlen(txt);
        d.text.style_id = style_id;
    }
    return mzt_push_node(ctx, &d);
}

void mzt_emit_kv_button_ex(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                           const char *label, bool primary, bool active, bool enabled, bool hov, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    uint32_t bg, bd, fg;
    if (!enabled) {
        bg = th->is_dark ? th->window_base : MZT_RGBA(243, 242, 241, 255);
        bd = th->border_subtle;
        fg = th->text_muted;
    } else {
        bg = primary ? (hov ? th->accent_hover : th->accent)
                     : (active ? th->accent : (hov ? th->btn_hover : th->btn_normal));
        bd = (primary || active) ? th->accent : th->btn_border;
        fg = (primary || active) ? th->text_on_accent : th->text_primary;
    }
    float cr = mzt_ui_control_radius(ui);
    float br = fabsf(cr - 4.0f) > 0.05f ? cr : 5.0f;
    mzt_emit_fill(ui, elem, b, br, bg, clip);
    mzt_emit_border(ui, elem, b, br, 1.0f, bd, clip);
    mzt_emit_text(ui, elem, b, label, (enabled && (primary || active)) ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM,
                  fg, true, false, clip);
}

void mzt_emit_kv_button(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                        const char *label, bool primary, bool active, bool hov, uint16_t clip) {
    mzt_emit_kv_button_ex(ui, elem, b, label, primary, active, true, hov, clip);
}

void mzt_emit_adwaita_switch(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                             bool checked, bool focused, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    float r = b->height * 0.5f;
    uint32_t trk = checked ? th->accent : th->btn_normal;
    uint32_t bd = focused ? th->accent_hover : (checked ? th->accent : th->btn_border);
    mzt_emit_fill(ui, elem, b, r, trk, clip);
    mzt_emit_border(ui, elem, b, r, focused ? 1.75f : 1.0f, bd, clip);
    float ksz = b->height - 6.0f;
    if (ksz < 8.0f) ksz = 8.0f;
    float kx = checked ? (b->x + b->width - ksz - 3.0f) : (b->x + 3.0f);
    mzt_emit_fill_xywh(ui, elem, kx, b->y + 3.0f, ksz, ksz, ksz * 0.5f, th->slider_knob, clip);
    if (!checked && !th->is_dark) {
        mzt_emit_border_xywh(ui, elem, kx, b->y + 3.0f, ksz, ksz, ksz * 0.5f, 1.0f, th->btn_border, clip);
    }
}

void mzt_emit_adwaita_checkbox_row_ex(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                      const char *label, bool checked, bool enabled, bool hov, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    if (enabled && hov) {
        mzt_emit_fill(ui, elem, b, 4.0f, th->row_hover, clip);
    }
    float csz = 14.0f;
    float cx = b->x + 3.0f;
    float cy = floorf(b->y + (b->height - csz) * 0.5f);
    uint32_t box_bg = enabled ? (checked ? th->accent : th->input_bg)
                              : (checked ? th->accent_inactive : th->window_base);
    uint32_t box_bd = enabled ? (checked ? th->accent : th->btn_border) : th->border_subtle;
    uint32_t chk_fg = enabled ? th->text_on_accent : th->text_muted;
    uint32_t txt_fg = enabled ? th->text_primary : th->text_muted;
    mzt_emit_fill_xywh(ui, elem, cx, cy, csz, csz, 3.0f, box_bg, clip);
    mzt_emit_border_xywh(ui, elem, cx, cy, csz, csz, 3.0f, 1.0f, box_bd, clip);
    if (checked) {
        mzt_emit_image_xywh(ui, elem, MZT_IMG_CHECK, cx + 1.0f, cy + 1.0f, 12.0f, 12.0f,
                            0.0f, chk_fg, clip);
    }
    gishur_box tb = {cx + csz + 7.0f, b->y, b->width - (csz + 12.0f), b->height, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &tb, label, STYLE_SMALL_MEDIUM, txt_fg, false, false, clip);
}

void mzt_emit_adwaita_checkbox_row(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                   const char *label, bool checked, bool hov, uint16_t clip) {
    mzt_emit_adwaita_checkbox_row_ex(ui, elem, b, label, checked, true, hov, clip);
}

void mzt_emit_combo_box(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                        const char *label, bool open, bool enabled, bool hov, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    uint32_t bg = !enabled ? (th->is_dark ? th->window_base : MZT_RGBA(243, 242, 241, 255))
                           : (open ? th->input_bg : (hov ? th->btn_hover : th->input_bg));
    uint32_t bd = !enabled ? th->border_subtle : (open ? th->accent : th->btn_border);
    uint32_t fg = enabled ? th->text_primary : th->text_muted;
    uint32_t chev_fg = !enabled ? th->text_muted : (open ? th->accent : th->text_secondary);
    float cr = mzt_ui_control_radius(ui);
    float br = fabsf(cr - 4.0f) > 0.05f ? cr : 4.0f;
    mzt_emit_fill(ui, elem, b, br, bg, clip);
    mzt_emit_border(ui, elem, b, br, (enabled && open) ? 1.5f : 1.0f, bd, clip);
    float lbl_w = b->width > 30.0f ? (b->width - 28.0f) : 4.0f;
    gishur_box tb = {b->x + 8.0f, b->y, lbl_w, b->height, gishur_attach_idx_invalid(), 0U};
    const char *disp = mzt_arena_ellipsize(ui, label != NULL ? label : "", lbl_w, STYLE_SMALL_MEDIUM);
    mzt_emit_text(ui, elem, &tb, disp, STYLE_SMALL_MEDIUM, fg, false, false, clip);
    mzt_emit_image_xywh(ui, elem, open ? MZT_IMG_CHEVRON_UP : MZT_IMG_CHEVRON_DOWN,
                        b->x + b->width - 17.0f, floorf(b->y + (b->height - 11.0f) * 0.5f),
                        11.0f, 11.0f, 0.0f, chev_fg, clip);
}

/* ==================== Files Explorer Traversal ==================== */

static bool path_is_audio_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (dot == NULL) return false;
    return strcasecmp(dot, ".flac") == 0 || strcasecmp(dot, ".wav") == 0 ||
           strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".ogg") == 0 ||
           strcasecmp(dot, ".opus") == 0 || strcasecmp(dot, ".m4a") == 0 ||
           strcasecmp(dot, ".aac") == 0 || strcasecmp(dot, ".wv") == 0;
}

static int cmp_file_entry(const void *a, const void *b) {
    const mzt_file_entry *fa = (const mzt_file_entry *)a;
    const mzt_file_entry *fb = (const mzt_file_entry *)b;
    if (fa->is_dir != fb->is_dir) return fa->is_dir ? -1 : 1;
    return strcasecmp(fa->name, fb->name);
}

bool mzt_ui_ensure_vis_rows(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->vis_row_cap) return true;
    int ncap = ui->vis_row_cap == 0 ? 128 : ui->vis_row_cap * 2;
    while (ncap < need) ncap *= 2;
    mzt_visible_row_meta *nr = (mzt_visible_row_meta *)realloc(ui->vis_rows, (size_t)ncap * sizeof(*nr));
    if (nr == NULL) return false;
    ui->vis_rows = nr;
    ui->vis_row_cap = ncap;
    return true;
}

bool mzt_ui_ensure_vis_facets(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->vis_facet_cap) return true;
    int ncap = ui->vis_facet_cap == 0 ? 128 : ui->vis_facet_cap * 2;
    while (ncap < need) ncap *= 2;
    int *nf = (int *)realloc(ui->vis_facet_indices, (size_t)ncap * sizeof(*nf));
    if (nf == NULL) return false;
    ui->vis_facet_indices = nf;
    ui->vis_facet_cap = ncap;
    return true;
}

bool mzt_ui_ensure_vis_albums(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->vis_album_cap) return true;
    int ncap = ui->vis_album_cap == 0 ? 128 : ui->vis_album_cap * 2;
    while (ncap < need) ncap *= 2;
    int *na = (int *)realloc(ui->vis_album_indices, (size_t)ncap * sizeof(*na));
    if (na == NULL) return false;
    ui->vis_album_indices = na;
    ui->vis_album_cap = ncap;
    return true;
}

bool mzt_ui_ensure_vis_rs_rows(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->vis_rs_row_cap) return true;
    int ncap = ui->vis_rs_row_cap == 0 ? 96 : ui->vis_rs_row_cap * 2;
    while (ncap < need) ncap *= 2;
    mzt_visible_row_meta *nr = (mzt_visible_row_meta *)realloc(ui->vis_rs_rows, (size_t)ncap * sizeof(*nr));
    if (nr == NULL) return false;
    ui->vis_rs_rows = nr;
    ui->vis_rs_row_cap = ncap;
    return true;
}

bool mzt_ui_ensure_files_entries(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->files_entry_cap) return true;
    int ncap = ui->files_entry_cap == 0 ? 128 : ui->files_entry_cap * 2;
    while (ncap < need) ncap *= 2;
    mzt_file_entry *nf = (mzt_file_entry *)realloc(ui->files_entries, (size_t)ncap * sizeof(*nf));
    if (nf == NULL) return false;
    ui->files_entries = nf;
    ui->files_entry_cap = ncap;
    return true;
}

bool mzt_ui_ensure_pl_sb_entries(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->pl_sb_cap) return true;
    int ncap = ui->pl_sb_cap == 0 ? 64 : ui->pl_sb_cap * 2;
    while (ncap < need) ncap *= 2;
    mzt_pl_sb_entry *ne = (mzt_pl_sb_entry *)realloc(ui->pl_sb_entries, (size_t)ncap * sizeof(*ne));
    if (ne == NULL) return false;
    memset(ne + ui->pl_sb_cap, 0, (size_t)(ncap - ui->pl_sb_cap) * sizeof(*ne));
    ui->pl_sb_entries = ne;
    ui->pl_sb_cap = ncap;
    return true;
}

bool mzt_ui_ensure_vis_pl_sb(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->vis_pl_sb_cap) return true;
    int ncap = ui->vis_pl_sb_cap == 0 ? 64 : ui->vis_pl_sb_cap * 2;
    while (ncap < need) ncap *= 2;
    int *nv = (int *)realloc(ui->vis_pl_sb_indices, (size_t)ncap * sizeof(*nv));
    if (nv == NULL) return false;
    ui->vis_pl_sb_indices = nv;
    ui->vis_pl_sb_cap = ncap;
    return true;
}

bool mzt_ui_set_add_pl_items(mzt_ui *ui, const mzt_playlist_add_item *items, int count) {
    if (ui == NULL) return false;
    ui->album_add.count = 0;
    ui->modal_add_pl_path_count = 0;
    ui->modal_add_pl_item_count = 0;
    ui->modal_add_pl_path[0] = '\0';
    ui->modal_add_pl_title[0] = '\0';
    if (items == NULL || count <= 0) return true;
    if (count > ui->modal_add_pl_path_cap) {
        int ncap = ui->modal_add_pl_path_cap == 0 ? 16 : ui->modal_add_pl_path_cap * 2;
        while (ncap < count) ncap *= 2;
        char (*np)[512] = (char (*)[512])realloc(ui->modal_add_pl_paths, (size_t)ncap * sizeof(*np));
        if (np == NULL) return false;
        ui->modal_add_pl_paths = np;
        ui->modal_add_pl_path_cap = ncap;
    }
    if (count > ui->modal_add_pl_item_cap) {
        int ncap = ui->modal_add_pl_item_cap == 0 ? 16 : ui->modal_add_pl_item_cap * 2;
        while (ncap < count) ncap *= 2;
        mzt_playlist_add_item *ni = (mzt_playlist_add_item *)realloc(
            ui->modal_add_pl_items, (size_t)ncap * sizeof(*ni));
        if (ni == NULL) return false;
        ui->modal_add_pl_items = ni;
        ui->modal_add_pl_item_cap = ncap;
    }
    for (int i = 0; i < count; ++i) {
        if (items[i].path[0] == '\0') continue;
        cat_copy(ui->modal_add_pl_paths[ui->modal_add_pl_path_count++], 512U, items[i].path);
        ui->modal_add_pl_items[ui->modal_add_pl_item_count++] = items[i];
    }
    if (ui->modal_add_pl_path_count > 0) {
        cat_copy(ui->modal_add_pl_path, sizeof(ui->modal_add_pl_path), ui->modal_add_pl_paths[0]);
        if (ui->modal_add_pl_items[0].title[0] != '\0') {
            cat_copy(ui->modal_add_pl_title, sizeof(ui->modal_add_pl_title), ui->modal_add_pl_items[0].title);
        }
    }
    return true;
}

bool mzt_ui_set_add_pl_paths(mzt_ui *ui, const char *const *paths, int count) {
    if (ui == NULL) return false;
    ui->album_add.count = 0;
    ui->modal_add_pl_path_count = 0;
    ui->modal_add_pl_item_count = 0;
    ui->modal_add_pl_path[0] = '\0';
    ui->modal_add_pl_title[0] = '\0';
    if (paths == NULL || count <= 0) return true;
    if (count > ui->modal_add_pl_path_cap) {
        int ncap = ui->modal_add_pl_path_cap == 0 ? 16 : ui->modal_add_pl_path_cap * 2;
        while (ncap < count) ncap *= 2;
        char (*np)[512] = (char (*)[512])realloc(ui->modal_add_pl_paths, (size_t)ncap * sizeof(*np));
        if (np == NULL) return false;
        ui->modal_add_pl_paths = np;
        ui->modal_add_pl_path_cap = ncap;
    }
    if (count > ui->modal_add_pl_item_cap) {
        int ncap = ui->modal_add_pl_item_cap == 0 ? 16 : ui->modal_add_pl_item_cap * 2;
        while (ncap < count) ncap *= 2;
        mzt_playlist_add_item *ni = (mzt_playlist_add_item *)realloc(
            ui->modal_add_pl_items, (size_t)ncap * sizeof(*ni));
        if (ni == NULL) return false;
        ui->modal_add_pl_items = ni;
        ui->modal_add_pl_item_cap = ncap;
    }
    for (int i = 0; i < count; ++i) {
        if (paths[i] == NULL || paths[i][0] == '\0') continue;
        cat_copy(ui->modal_add_pl_paths[ui->modal_add_pl_path_count++], 512U, paths[i]);
        mzt_playlist_add_item item = {0};
        cat_copy(item.path, sizeof(item.path), paths[i]);
        item.catalogue_row = -1;
        ui->modal_add_pl_items[ui->modal_add_pl_item_count++] = item;
    }
    if (ui->modal_add_pl_path_count > 0) {
        cat_copy(ui->modal_add_pl_path, sizeof(ui->modal_add_pl_path), ui->modal_add_pl_paths[0]);
    }
    return true;
}

static unsigned char add_pl_ascii_lower(unsigned char c) {
    if (c >= 'A' && c <= 'Z') {
        return (unsigned char)(c - 'A' + 'a');
    }
    return c;
}

static bool add_pl_obs_eligible(const mzt_json *row) {
    if (row == NULL || row->type != MZT_JSON_OBJECT) return false;
    const char *id = mzt_obs_text(row, "id");
    if (id[0] == '\0') return false;
    const char *kind = mzt_obs_text(row, "collection_kind");
    if (strcmp(kind, "generated") == 0) return false;
    return true;
}

static int add_pl_obs_count(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (st == NULL || (ui != NULL && ui->album_add.count > 0U)) return 0;
    const mzt_json *rows = mzt_json_get(st->workflows[MZT_WORKFLOW_OBS_LIST].data, "playlists");
    int count = 0;
    for (size_t i = 0U; i < mzt_json_len(rows); ++i) {
        if (add_pl_obs_eligible(mzt_json_at(rows, i))) count++;
    }
    return count;
}

static const mzt_json *add_pl_obs_at(const mzt_ipc_state *st, int obs_ordinal) {
    if (st == NULL || obs_ordinal < 0) return NULL;
    const mzt_json *rows = mzt_json_get(st->workflows[MZT_WORKFLOW_OBS_LIST].data, "playlists");
    int seen = 0;
    for (size_t i = 0U; i < mzt_json_len(rows); ++i) {
        const mzt_json *row = mzt_json_at(rows, i);
        if (!add_pl_obs_eligible(row)) continue;
        if (seen == obs_ordinal) return row;
        seen++;
    }
    return NULL;
}

static void add_pl_format_obs_origin(const mzt_ipc_state *st, const mzt_json *obs,
                                     char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    if (obs == NULL) return;
    if (mzt_json_bool(mzt_json_get(obs, "independent"), false)) {
        cat_copy(out, cap, "Saved copy (draft)");
        return;
    }
    const char *ext_id = mzt_obs_text(obs, "extension");
    const char *provider = NULL;
    if (st != NULL && ext_id[0] != '\0') {
        for (size_t i = 0U; i < st->extension_count; ++i) {
            if (strcmp(st->extensions[i].id, ext_id) == 0 && st->extensions[i].name[0] != '\0') {
                provider = st->extensions[i].name;
                break;
            }
        }
    }
    if (provider == NULL || provider[0] == '\0') {
        const char *svc = mzt_obs_text(obs, "service");
        provider = svc[0] != '\0' ? svc : "Saved playlist";
    }
    snprintf(out, cap, "%s (draft)", provider);
}

bool mzt_add_pl_is_observed(const mzt_ui *ui, const mzt_ipc_state *st, int idx,
                            const char **out_obs_id, char *out_origin, size_t origin_cap) {
    if (out_obs_id != NULL) *out_obs_id = NULL;
    if (out_origin != NULL && origin_cap > 0U) out_origin[0] = '\0';
    if (!mzt_add_pl_use_live(ui, st) || st == NULL || (ui != NULL && ui->album_add.count > 0U)) {
        return false;
    }
    int local_count = (int)st->playlist_count;
    if (idx < local_count) return false;
    const mzt_json *obs = add_pl_obs_at(st, idx - local_count);
    if (obs == NULL) return false;
    if (out_obs_id != NULL) *out_obs_id = mzt_obs_text(obs, "id");
    add_pl_format_obs_origin(st, obs, out_origin, origin_cap);
    return true;
}

bool mzt_add_pl_use_live(const mzt_ui *ui, const mzt_ipc_state *st) {
    bool live = st != NULL && (st->playlists_loaded || st->playlist_count > 0U || add_pl_obs_count(ui, st) > 0);
    if (ui != NULL && ui->album_add.count && live) {
        live = st->playlists_loaded && st->playlist_list_push == st->playlists_push_rev;
    }
    return live;
}

int mzt_add_pl_total_count(const mzt_ui *ui, const mzt_ipc_state *st, bool *out_live) {
    bool live = mzt_add_pl_use_live(ui, st);
    if (out_live != NULL) {
        *out_live = live;
    }
    if (live) {
        return (int)st->playlist_count + add_pl_obs_count(ui, st);
    }
    return (ui != NULL && ui->album_add.count > 0U) ? 0 : 5;
}

const char *mzt_add_pl_item_name(const mzt_ipc_state *st, bool live, int idx) {
    if (idx < 0) {
        return "";
    }
    if (live) {
        if (st == NULL) {
            return "";
        }
        if ((size_t)idx < st->playlist_count) {
            return st->playlists[idx].name;
        }
        const mzt_json *obs = add_pl_obs_at(st, idx - (int)st->playlist_count);
        return obs != NULL ? mzt_obs_text(obs, "title") : "";
    }
    return mzt_demo_playlist_name(idx);
}

int mzt_add_pl_item_track_count(const mzt_ipc_state *st, bool live, int idx) {
    if (idx < 0) {
        return 0;
    }
    if (live) {
        if (st == NULL) {
            return 0;
        }
        if ((size_t)idx < st->playlist_count) {
            return st->playlists[idx].track_count;
        }
        const mzt_json *obs = add_pl_obs_at(st, idx - (int)st->playlist_count);
        return obs != NULL ? (int)mzt_json_i64(mzt_json_get(obs, "count"), 0) : 0;
    }
    return mzt_demo_playlist_count(idx);
}

bool mzt_add_pl_name_matches(const char *name, const char *query) {
    if (query == NULL) {
        return true;
    }
    while (*query == ' ' || *query == '\t') {
        query++;
    }
    size_t qlen = strlen(query);
    while (qlen > 0U && (query[qlen - 1U] == ' ' || query[qlen - 1U] == '\t')) {
        qlen--;
    }
    if (qlen == 0U) {
        return true;
    }
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(name);
    if (qlen > nlen) {
        return false;
    }
    for (size_t i = 0U; i + qlen <= nlen; ++i) {
        bool match = true;
        for (size_t j = 0U; j < qlen; ++j) {
            if (add_pl_ascii_lower((unsigned char)name[i + j]) !=
                add_pl_ascii_lower((unsigned char)query[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

int mzt_add_pl_visible_count(const mzt_ui *ui, const mzt_ipc_state *st, bool *out_live) {
    bool live = false;
    int total = mzt_add_pl_total_count(ui, st, &live);
    if (out_live != NULL) {
        *out_live = live;
    }
    const char *query = ui != NULL ? p6_text_input_text(&ui->add_pl_search_input) : "";
    int count = 0;
    for (int i = 0; i < total; ++i) {
        if (mzt_add_pl_name_matches(mzt_add_pl_item_name(st, live, i), query)) {
            count++;
        }
    }
    return count;
}

int mzt_add_pl_visible_at(const mzt_ui *ui, const mzt_ipc_state *st, int vis_pos) {
    if (vis_pos < 0) {
        return -1;
    }
    bool live = false;
    int total = mzt_add_pl_total_count(ui, st, &live);
    const char *query = ui != NULL ? p6_text_input_text(&ui->add_pl_search_input) : "";
    int seen = 0;
    for (int i = 0; i < total; ++i) {
        if (!mzt_add_pl_name_matches(mzt_add_pl_item_name(st, live, i), query)) {
            continue;
        }
        if (seen == vis_pos) {
            return i;
        }
        seen++;
    }
    return -1;
}

int mzt_add_pl_visible_pos(const mzt_ui *ui, const mzt_ipc_state *st, int orig_idx) {
    if (orig_idx < 0) {
        return -1;
    }
    bool live = false;
    int total = mzt_add_pl_total_count(ui, st, &live);
    if (orig_idx >= total) {
        return -1;
    }
    const char *query = ui != NULL ? p6_text_input_text(&ui->add_pl_search_input) : "";
    int pos = 0;
    for (int i = 0; i < total; ++i) {
        if (!mzt_add_pl_name_matches(mzt_add_pl_item_name(st, live, i), query)) {
            continue;
        }
        if (i == orig_idx) {
            return pos;
        }
        pos++;
    }
    return -1;
}

void mzt_add_pl_select_index(mzt_ui *ui, const mzt_ipc_state *st, int idx) {
    if (ui == NULL) {
        return;
    }
    bool live = false;
    int total = mzt_add_pl_total_count(ui, st, &live);
    if (idx < 0 || idx >= total) {
        ui->add_pl_selected_idx = -1;
        ui->add_pl_selected_id = 0;
        ui->add_pl_selected_core_id[0] = '\0';
        ui->add_pl_selected_observed_id[0] = '\0';
        return;
    }
    ui->add_pl_selected_idx = idx;
    const char *obs_id = NULL;
    if (live && st != NULL && (size_t)idx < st->playlist_count) {
        ui->add_pl_selected_id = st->playlists[idx].id;
        cat_copy(ui->add_pl_selected_core_id, sizeof(ui->add_pl_selected_core_id),
                 st->playlists[idx].core_id);
        ui->add_pl_selected_observed_id[0] = '\0';
    } else if (live && mzt_add_pl_is_observed(ui, st, idx, &obs_id, NULL, 0U) && obs_id != NULL) {
        ui->add_pl_selected_id = 0;
        ui->add_pl_selected_core_id[0] = '\0';
        cat_copy(ui->add_pl_selected_observed_id, sizeof(ui->add_pl_selected_observed_id), obs_id);
    } else {
        ui->add_pl_selected_id = 0;
        ui->add_pl_selected_core_id[0] = '\0';
        ui->add_pl_selected_observed_id[0] = '\0';
    }
}

int mzt_add_pl_resolve_selected(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL) {
        return -1;
    }
    bool live = false;
    int total = mzt_add_pl_total_count(ui, st, &live);
    const char *query = p6_text_input_text(&ui->add_pl_search_input);
    if (live && st != NULL && ui->add_pl_selected_observed_id[0] != '\0') {
        for (int i = (int)st->playlist_count; i < total; ++i) {
            const char *obs_id = NULL;
            if (!mzt_add_pl_is_observed(ui, st, i, &obs_id, NULL, 0U) || obs_id == NULL) continue;
            if (strcmp(obs_id, ui->add_pl_selected_observed_id) != 0) continue;
            if (mzt_add_pl_name_matches(mzt_add_pl_item_name(st, live, i), query)) {
                ui->add_pl_selected_idx = i;
                return i;
            }
            mzt_add_pl_select_index(ui, st, -1);
            break;
        }
        if (ui->add_pl_selected_observed_id[0] != '\0') return -1;
    }
    if (live && st != NULL && (ui->add_pl_selected_core_id[0] != '\0' || ui->add_pl_selected_id > 0)) {
        int local_count = (int)st->playlist_count;
        for (int i = 0; i < local_count && i < total; ++i) {
            const mzt_playlist_info *pl = &st->playlists[i];
            bool same = ui->add_pl_selected_core_id[0] != '\0'
                ? strcmp(pl->core_id, ui->add_pl_selected_core_id) == 0
                : (pl->core_id[0] == '\0' && pl->id == ui->add_pl_selected_id);
            if (!same) continue;
            if (mzt_add_pl_name_matches(pl->name, query)) {
                ui->add_pl_selected_idx = i;
                return i;
            }
            /* A changed filter can select the first visible result. */
            mzt_add_pl_select_index(ui, st, -1);
            break;
        }
        /* A vanished destination must never select the playlist now occupying its row. */
        if (ui->add_pl_selected_core_id[0] || ui->add_pl_selected_id > 0) return -1;
    }
    if (ui->add_pl_selected_idx >= 0 && ui->add_pl_selected_idx < total &&
        mzt_add_pl_name_matches(mzt_add_pl_item_name(st, live, ui->add_pl_selected_idx), query)) {
        mzt_add_pl_select_index(ui, st, ui->add_pl_selected_idx);
        return ui->add_pl_selected_idx;
    }
    int first = mzt_add_pl_visible_at(ui, st, 0);
    mzt_add_pl_select_index(ui, st, first);
    return first;
}

void mzt_add_pl_reset_state(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL) {
        return;
    }
    mzt_smooth_cancel(&ui->add_pl_smooth);
    ui->add_pl_scroll_y = 0.0;
    p6_text_input_reset(&ui->add_pl_search_input);
    ui->add_pl_selected_idx = -1;
    ui->add_pl_selected_id = 0;
    ui->add_pl_selected_core_id[0] = '\0';
    ui->add_pl_selected_observed_id[0] = '\0';
    (void)mzt_add_pl_resolve_selected(ui, st);
}

bool mzt_add_pl_can_create_new(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui != NULL && ui->album_add.count > 0U) {
        return st != NULL && st->playlist_editions;
    }
    return true;
}

bool mzt_add_pl_has_duplicate_name(const mzt_ipc_state *st, bool live, int idx) {
    if (!live || st == NULL || idx < 0) {
        return false;
    }
    int total = (int)st->playlist_count + add_pl_obs_count(NULL, st);
    if (idx >= total) {
        return false;
    }
    const char *name = mzt_add_pl_item_name(st, live, idx);
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    for (int i = 0; i < total; ++i) {
        if (i != idx && strcasecmp(mzt_add_pl_item_name(st, live, i), name) == 0) {
            return true;
        }
    }
    return false;
}

bool mzt_prompt_is_playlist_action(mzt_prompt_action action) {
    switch (action) {
    case MZT_PROMPT_NEW_PLAYLIST:
    case MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS:
    case MZT_PROMPT_RENAME_PLAYLIST:
    case MZT_PROMPT_SAVE_QUEUE_AS:
    case MZT_PROMPT_FORK_QUEUE:
        return true;
    case MZT_PROMPT_NONE:
    case MZT_PROMPT_EXTENSION_ACTION:
        return false;
    }
    return false;
}

bool mzt_prompt_has_trimmed_text(const mzt_ui *ui) {
    if (ui == NULL) {
        return false;
    }
    const char *raw = p6_text_input_text(&ui->modal_text_input);
    if (raw == NULL) {
        return false;
    }
    while (*raw == ' ' || *raw == '\t') {
        raw++;
    }
    return *raw != '\0';
}

bool mzt_prompt_matches_existing_playlist(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL || st == NULL || st->playlist_count == 0U) {
        return false;
    }
    if (ui->prompt_action != MZT_PROMPT_NEW_PLAYLIST &&
        ui->prompt_action != MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS &&
        ui->prompt_action != MZT_PROMPT_RENAME_PLAYLIST &&
        ui->prompt_action != MZT_PROMPT_FORK_QUEUE) {
        return false;
    }
    const char *s = p6_text_input_text(&ui->modal_text_input);
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0U && (s[len - 1U] == ' ' || s[len - 1U] == '\t')) {
        len--;
    }
    if (len == 0U) {
        return false;
    }
    for (size_t i = 0U; i < st->playlist_count; ++i) {
        const mzt_playlist_info *pl = &st->playlists[i];
        if (ui->prompt_action == MZT_PROMPT_RENAME_PLAYLIST) {
            bool self = ui->prompt_target_pl_core_id[0] != '\0'
                ? strcmp(pl->core_id, ui->prompt_target_pl_core_id) == 0
                : (ui->prompt_target_pl_id > 0 && pl->id == ui->prompt_target_pl_id);
            if (self) {
                continue;
            }
        }
        if (strlen(pl->name) == len && strncasecmp(pl->name, s, len) == 0) {
            return true;
        }
    }
    return false;
}

static void clear_rows(mzt_ui *ui) {
    ush_selection_clear(ui->row_selection);
    ui->selected_row_count = 0;
    ui->selected_row = -1;
    ui->focused_row = -1;
    ui->selection_anchor_row = -1;
}

void mzt_sel_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    clear_rows(ui);
    ui->library_marks.valid = ui->library_marks.missing = false;
}

bool mzt_sel_contains(const mzt_ui *ui, int row) {
    if (ui == NULL || row < 0) return false;
    return ui->selected_row_count == 0 ? ui->selected_row == row
                                      : ush_selection_contains(ui->row_selection, (size_t)row);
}

/* Batch actions consume selection order, including swap-removal on Ctrl-click. */
static bool reserve_selection_order(mzt_ui *ui, int count) {
    if (count <= ui->selected_row_cap) return true;
    int cap = ui->selected_row_cap == 0 ? 32 : ui->selected_row_cap;
    while (cap < count) {
        if (cap > INT_MAX / 2) {
            cap = count;
            break;
        }
        cap *= 2;
    }
    int *rows = realloc(ui->selected_rows, (size_t)cap * sizeof(*rows));
    if (rows == NULL) return false;
    ui->selected_rows = rows;
    ui->selected_row_cap = cap;
    return true;
}

static ush_status click_row(mzt_ui *ui, int row, uint32_t mods) {
    return ush_selection_click(ui->row_selection, (size_t)row, (size_t)INT_MAX + 1U, mods);
}

bool mzt_sel_add(mzt_ui *ui, int row) {
    if (ui == NULL || row < 0) return false;
    if (ush_selection_contains(ui->row_selection, (size_t)row)) return true;
    if (!reserve_selection_order(ui, ui->selected_row_count + 1) ||
        click_row(ui, row, USH_MOD_CTRL) != USH_OK) return false;
    ui->selected_rows[ui->selected_row_count++] = row;
    return true;
}

void mzt_sel_toggle(mzt_ui *ui, int row) {
    if (ui == NULL || row < 0) return;
    if (ui->selected_row_count == 0 && ui->selected_row >= 0 && !mzt_sel_add(ui, ui->selected_row)) return;
    if (ush_selection_contains(ui->row_selection, (size_t)row)) {
        if (click_row(ui, row, USH_MOD_CTRL) != USH_OK) return;
        for (int i = 0; i < ui->selected_row_count; ++i) {
            if (ui->selected_rows[i] == row) {
                ui->selected_rows[i] = ui->selected_rows[--ui->selected_row_count];
                break;
            }
        }
        ui->selected_row = ui->selected_row_count > 0 ? ui->selected_rows[ui->selected_row_count - 1] : -1;
    } else {
        if (!mzt_sel_add(ui, row)) return;
        ui->selected_row = row;
        if (ui->selection_anchor_row < 0) ui->selection_anchor_row = row;
    }
    ui->focused_row = row;
}

static void commit_selection(mzt_ui *ui, int anchor, int target) {
    size_t count;
    const size_t *rows = ush_selection_indices(ui->row_selection, &count);
    for (size_t i = 0; i < count; ++i) ui->selected_rows[i] = (int)rows[i];
    ui->selected_row_count = (int)count;
    ui->selection_anchor_row = anchor;
    ui->focused_row = target;
    ui->selected_row = target;
}

void mzt_sel_set_single(mzt_ui *ui, int row) {
    if (ui == NULL) return;
    if (row < 0) {
        mzt_sel_clear(ui);
        return;
    }
    if (reserve_selection_order(ui, 1) && click_row(ui, row, USH_MOD_NONE) == USH_OK) {
        commit_selection(ui, row, row);
    }
}

void mzt_sel_set_range(mzt_ui *ui, int anchor, int target) {
    if (ui == NULL || target < 0) return;
    if (anchor < 0) anchor = target;
    size_t count = (size_t)(anchor >= target ? anchor - target : target - anchor) + 1U;
    if (count > INT_MAX || !reserve_selection_order(ui, (int)count)) return;

    /* A pair of Ctrl clicks seeds the supplied anchor while preserving membership. */
    size_t current;
    if (!ush_selection_anchor(ui->row_selection, &current) || current != (size_t)anchor) {
        if (click_row(ui, anchor, USH_MOD_CTRL) != USH_OK) return;
        (void)click_row(ui, anchor, USH_MOD_CTRL);
    }
    if (click_row(ui, target, USH_MOD_SHIFT) == USH_OK) commit_selection(ui, anchor, target);
}

void mzt_sel_select_all(mzt_ui *ui, int total_rows) {
    if (ui == NULL || total_rows <= 0) {
        mzt_sel_clear(ui);
        return;
    }
    if (reserve_selection_order(ui, total_rows) &&
        ush_selection_select_all(ui->row_selection, (size_t)total_rows) == USH_OK) {
        commit_selection(ui, 0, total_rows - 1);
    }
}

int mzt_snapshot_group_index(const char *kind) {
    if (kind == NULL || kind[0] == '\0') return 0;
    if (strcasecmp(kind, "saved") == 0 || strcasecmp(kind, "manual") == 0) return 0;
    if (strcasecmp(kind, "backlog") == 0 || strcasecmp(kind, "previous") == 0 ||
        strcasecmp(kind, "regular") == 0 || strcasecmp(kind, "auto") == 0) {
        return 1;
    }
    if (strcasecmp(kind, "radio_backlog") == 0 || strcasecmp(kind, "radio") == 0) return 2;
    if (strstr(kind, "radio") != NULL) return 2;
    if (strstr(kind, "auto") != NULL || strstr(kind, "backlog") != NULL || strstr(kind, "prev") != NULL) {
        return 1;
    }
    return 0;
}

const char *mzt_group_mode_label(const char *group_mode) {
    if (group_mode == NULL || group_mode[0] == '\0' || strcmp(group_mode, "album_artist") == 0) {
        return "Album Artist";
    }
    if (strcmp(group_mode, "album_artist_combined") == 0) return "Album Artist (Combined)";
    if (strcmp(group_mode, "track_artist") == 0 || strcmp(group_mode, "artist") == 0) return "Artist";
    if (strcmp(group_mode, "genre") == 0) return "Genre";
    if (strcmp(group_mode, "label") == 0) return "Label";
    if (strcmp(group_mode, "year") == 0) return "Year";
    if (strcmp(group_mode, "directory") == 0) return "Directory";
    if (strcmp(group_mode, "rating") == 0) return "Rating";
    if (strcmp(group_mode, "unrated") == 0) return "Unrated";
    if (strcmp(group_mode, "composer") == 0) return "Composer";
    return "Album Artist";
}

const char *mzt_album_sort_label(const char *sort_mode) {
    if (sort_mode == NULL || sort_mode[0] == '\0' || strcmp(sort_mode, "year") == 0) return "Year";
    if (strcmp(sort_mode, "title") == 0) return "Title";
    if (strcmp(sort_mode, "artist") == 0) return "Artist";
    if (strcmp(sort_mode, "added") == 0 || strcmp(sort_mode, "recent") == 0) return "Added";
    if (strcmp(sort_mode, "rating") == 0) return "Rating";
    if (strcmp(sort_mode, "plays") == 0) return "Plays";
    if (strcmp(sort_mode, "track_count") == 0 || strcmp(sort_mode, "tracks") == 0) return "Track Count";
    return "Year";
}

bool mzt_ui_ensure_tmp_filtered(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->tmp_filtered_cap) return true;
    int ncap = ui->tmp_filtered_cap == 0 ? 256 : ui->tmp_filtered_cap * 2;
    while (ncap < need) ncap *= 2;
    int *ni = (int *)realloc(ui->tmp_filtered_indices, (size_t)ncap * sizeof(*ni));
    if (ni == NULL) return false;
    ui->tmp_filtered_indices = ni;
    ui->tmp_filtered_cap = ncap;
    return true;
}

void mzt_refresh_files_entries(mzt_ui *ui) {
    if (ui == NULL) return;

    if (!ui->files_freeroam) {
        /* Library Explorer virtual hierarchy */
        ui->files_entry_count = 0;
        if (ui->files_current_path[0] == '\0' || strcmp(ui->files_current_path, "Library") == 0) {
            snprintf(ui->files_current_path, sizeof(ui->files_current_path), "Library");
            if (mzt_ui_ensure_files_entries(ui, 1)) {
                mzt_file_entry *e = &ui->files_entries[ui->files_entry_count++];
                memset(e, 0, sizeof(*e));
                snprintf(e->name, sizeof(e->name), "music");
                snprintf(e->full_path, sizeof(e->full_path), "Library/music");
                e->is_dir = true;
            }
        } else if (strcmp(ui->files_current_path, "Library/music") == 0) {
            /* Show unique album directories from catalog */
            for (int a = 0; a < ui->catalog.album_count; ++a) {
                if (!mzt_ui_ensure_files_entries(ui, ui->files_entry_count + 1)) break;
                mzt_file_entry ent;
                memset(&ent, 0, sizeof(ent));
                snprintf(ent.name, sizeof(ent.name), "%.80s - %.80s (%.15s)",
                         ui->catalog.albums[a].artist, ui->catalog.albums[a].album,
                         ui->catalog.albums[a].year);
                snprintf(ent.full_path, sizeof(ent.full_path), "Library/music/%.240s", ui->catalog.albums[a].album);
                cat_copy(ent.artist, sizeof(ent.artist), ui->catalog.albums[a].artist);
                cat_copy(ent.album, sizeof(ent.album), ui->catalog.albums[a].album);
                ent.rating = ui->catalog.albums[a].avg_rating;
                ent.is_dir = true;
                ui->files_entries[ui->files_entry_count++] = ent;
            }
        } else {
            /* Inside a specific virtual album folder: show its tracks */
            const char *alb = strrchr(ui->files_current_path, '/');
            alb = (alb != NULL) ? alb + 1 : ui->files_current_path;
            for (int i = 0; i < ui->catalog.track_count; ++i) {
                const mzt_cat_track *tr = &ui->catalog.tracks[i];
                if (strcmp(tr->album, alb) != 0) continue;
                if (!mzt_ui_ensure_files_entries(ui, ui->files_entry_count + 1)) break;
                mzt_file_entry ent;
                memset(&ent, 0, sizeof(ent));
                snprintf(ent.name, sizeof(ent.name), "%02d - %.170s.flac", tr->track_number, tr->title);
                cat_copy(ent.full_path, sizeof(ent.full_path), tr->path);
                cat_copy(ent.artist, sizeof(ent.artist), tr->artist);
                cat_copy(ent.album, sizeof(ent.album), tr->album);
                ent.duration_sec = tr->duration_sec;
                ent.rating = tr->rating;
                ent.size_bytes = UINT64_C(28500000) + (uint64_t)(i % 6) * UINT64_C(4200000);
                ent.is_dir = false;
                ent.is_audio = true;
                ui->files_entries[ui->files_entry_count++] = ent;
            }
        }
        cat_copy(ui->files_loaded_dir, sizeof(ui->files_loaded_dir), ui->files_current_path);
        ui->files_loaded_freeroam = false;
        return;
    }

    /* File System Explorer: real POSIX directory traversal */
    if (ui->files_current_path[0] == '\0' || ui->files_current_path[0] != '/') {
        /* Prefer directory of first live track if on disk, otherwise $HOME */
        bool seeded = false;
        if (ui->catalog.track_count > 0 && ui->catalog.tracks[0].path[0] == '/') {
            const char *sl = strrchr(ui->catalog.tracks[0].path, '/');
            if (sl != NULL && sl > ui->catalog.tracks[0].path) {
                size_t dlen = (size_t)(sl - ui->catalog.tracks[0].path);
                if (dlen < sizeof(ui->files_current_path)) {
                    memcpy(ui->files_current_path, ui->catalog.tracks[0].path, dlen);
                    ui->files_current_path[dlen] = '\0';
                    if (access(ui->files_current_path, R_OK) == 0) seeded = true;
                }
            }
        }
        if (!seeded) {
            const char *home = getenv("HOME");
            snprintf(ui->files_current_path, sizeof(ui->files_current_path), "%s",
                     (home != NULL && home[0] == '/') ? home : "/");
        }
    }

    if (ui->files_loaded_freeroam && strcmp(ui->files_loaded_dir, ui->files_current_path) == 0) {
        return;
    }

    ui->files_entry_count = 0;
    DIR *dp = opendir(ui->files_current_path);
    if (dp != NULL) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char full[PATH_MAX];
            int n = snprintf(full, sizeof(full), "%s/%s",
                             strcmp(ui->files_current_path, "/") == 0 ? "" : ui->files_current_path,
                             de->d_name);
            if (n <= 0 || n >= (int)sizeof(full)) continue;
            struct stat st;
            if (lstat(full, &st) != 0 || (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) ||
                access(full, R_OK) != 0) continue;
            bool is_dir = S_ISDIR(st.st_mode);
            bool is_audio = !is_dir && path_is_audio_ext(de->d_name);
            if (!is_dir && !is_audio && !ui->files_show_unsupported) continue;

            if (!mzt_ui_ensure_files_entries(ui, ui->files_entry_count + 1)) break;
            mzt_file_entry *e = &ui->files_entries[ui->files_entry_count++];
            memset(e, 0, sizeof(*e));
            cat_copy(e->name, sizeof(e->name), de->d_name);
            cat_copy(e->full_path, sizeof(e->full_path), full);
            e->is_dir = is_dir;
            e->is_audio = is_audio;
            e->size_bytes = is_dir ? 0ULL : (uint64_t)st.st_size;
            if (is_audio) {
                for (int i = 0; i < ui->catalog.track_count; ++i) {
                    if (strcmp(ui->catalog.tracks[i].path, full) == 0) {
                        cat_copy(e->artist, sizeof(e->artist), ui->catalog.tracks[i].artist);
                        cat_copy(e->album, sizeof(e->album), ui->catalog.tracks[i].album);
                        e->duration_sec = ui->catalog.tracks[i].duration_sec;
                        e->rating = ui->catalog.tracks[i].rating;
                        break;
                    }
                }
            }
        }
        closedir(dp);
        if (ui->files_entry_count > 1) {
            qsort(ui->files_entries, (size_t)ui->files_entry_count, sizeof(ui->files_entries[0]), cmp_file_entry);
        }
    }
    snprintf(ui->files_loaded_dir, sizeof(ui->files_loaded_dir), "%s", ui->files_current_path);
    ui->files_loaded_freeroam = true;
}

static int files_entry_order(const mzt_file_entry *a, const mzt_file_entry *b, const char *field,
                             bool desc, bool reverse_groups) {
    int c = 0;
    if (a->is_dir != b->is_dir) {
        c = a->is_dir ? -1 : 1;
        return reverse_groups ? -c : c;
    }
    if (strcmp(field, "size") == 0) {
        c = (a->size_bytes > b->size_bytes) ? 1 : (a->size_bytes < b->size_bytes ? -1 : 0);
    } else if (strcmp(field, "artist") == 0) {
        c = strcasecmp(a->artist, b->artist);
    } else if (strcmp(field, "album") == 0) {
        c = strcasecmp(a->album, b->album);
    } else if (strcmp(field, "rating") == 0) {
        c = a->rating - b->rating;
    }
    if (c == 0) c = strcasecmp(a->name, b->name);
    if (c == 0) c = strcmp(a->full_path, b->full_path);
    return desc ? -c : c;
}

int *mzt_files_sort_order(const mzt_ui *ui, const mzt_file_entry *rows, int n) {
    const char *sf = ui->layout.files_sort_field[0] ? ui->layout.files_sort_field : "name";
    bool desc = ui->layout.files_sort_desc;
    bool rev_groups = desc && ui->layout.files_sort_reverse_groups;
    int *order = n > 0 ? (int *)malloc((size_t)n * sizeof(*order)) : NULL;
    if (order == NULL) return NULL;
    for (int i = 0; i < n; ++i) order[i] = i;
    for (int gap = n / 2; gap > 0; gap /= 2) {
        for (int i = gap; i < n; ++i) {
            int row = order[i];
            int j = i;
            while (j >= gap && files_entry_order(&rows[order[j - gap]], &rows[row], sf, desc, rev_groups) > 0) {
                order[j] = order[j - gap];
                j -= gap;
            }
            order[j] = row;
        }
    }
    return order;
}

/* Entries are several kilobytes each: sort their indices, then move each row once. */
static void sort_files_entries(mzt_ui *ui) {
    if (ui == NULL || ui->files_entry_count <= 1) return;
    int n = ui->files_entry_count;
    mzt_file_entry *rows = ui->files_entries;
    int *order = mzt_files_sort_order(ui, rows, n);
    if (order == NULL) {
        mzt_ui_set_notice(ui, "Not enough memory to sort this directory");
    } else {
        for (int i = 0; i < n; ++i) {
            if (order[i] == i) continue;
            mzt_file_entry held = rows[i];
            int slot = i;
            while (order[slot] != i) {
                int from = order[slot];
                rows[slot] = rows[from];
                order[slot] = slot;
                slot = from;
            }
            rows[slot] = held;
            order[slot] = slot;
        }
        free(order);
    }
    int kept = 0;
    for (int i = 0; i < n; ++i) {
        const mzt_file_entry *entry = &ui->files_entries[i];
        if (entry->is_dir && kept && ui->files_entries[kept - 1].is_dir &&
            !strcmp(entry->full_path, ui->files_entries[kept - 1].full_path)) continue;
        if (kept != i) ui->files_entries[kept] = *entry;
        ++kept;
    }
    ui->files_entry_count = kept;
}

static int files_find_row(const mzt_ui *ui, const char *path) {
    if (path[0] == '\0') return -1;
    for (int i = 0; i < ui->files_entry_count; ++i) {
        if (strcmp(ui->files_entries[i].full_path, path) == 0) return i;
    }
    return -1;
}

void mzt_files_restore_selection(mzt_ui *ui) {
    if (!ui->files_restore_pending) return;
    int row = files_find_row(ui, ui->files_restore_selection);
    const mzt_ipc_state *st = ui->files_ipc != NULL ? mzt_ipc_get_state(ui->files_ipc) : NULL;
    /* A file to locate may be on a page that has not arrived, or newer than the
     * listing. The listing is read once more before the file counts as missing. */
    if (ui->files_browse_pending && row < 0 && st != NULL && st->conn == MZT_CONN_CONNECTED) {
        const char *dir = ui->files_current_path;
        const bool show = ui->files_show_unsupported;
        if (!st->files_loaded && st->files_read != MZT_READ_ERROR) return;
        const mzt_files_listing *held = mzt_ipc_files_cached(ui->files_ipc, dir, show);
        if (held != NULL && held->checked_at_ms < ui->files_browse_ms) {
            mzt_ipc_files_recheck(ui->files_ipc, dir, show, fmax(mzt_now_ms(), ui->files_browse_ms));
            if (mzt_ipc_files_reading(ui->files_ipc, dir, show)) return;
        }
    }
    ui->files_restore_pending = false;
    const mzt_files_visit *visit = ui->files_restore_from_history
        ? &ui->files_history[ui->files_history_cursor] : &ui->files_refresh;
    if (ui->files_restore_from_history || visit->rechecked) {
        const bool moved = visit->row != row || visit->count != ui->files_entry_count;
        ui->files_x.reveal_focus = row >= 0 && (moved || visit->layout != ui->layout.files_layout);
    }
    ui->files_restore_from_history = false;
    if (ui->files_browse_pending) {
        ui->files_browse_pending = false;
        if (row < 0 || ui->files_entries[row].is_dir) {
            mzt_sel_clear(ui);
            mzt_ui_set_notice(ui, "File unavailable in this listing");
            return;
        }
        ui->files_scroll_y = (double)row * mzt_ui_current_row_height(ui);
        ui->files_x.reveal_focus = true;
        mzt_smooth_cancel(&ui->list_smooth);
    }
    if (!visit->marks_known && row >= 0) mzt_sel_set_single(ui, row);
    for (size_t i = 0; i < visit->marked_count; ++i) {
        int marked = files_find_row(ui, visit->marked[i]);
        if (marked >= 0) (void)mzt_sel_add(ui, marked);
    }
    const int anchor = files_find_row(ui, visit->anchor);
    if (visit == &ui->files_refresh) {
        free(ui->files_refresh.marked);
        ui->files_refresh = (mzt_files_visit){0};
    }
    if (ui->selected_row_count > 0) {
        ui->selected_row = ui->selected_rows[ui->selected_row_count - 1];
        ui->selection_anchor_row = anchor >= 0 ? anchor : ui->selected_rows[0];
    }
    ui->focused_row = row >= 0 ? row : ui->selected_row;
}

void mzt_refresh_files_entries_live(mzt_ui *ui, const mzt_ipc_state *ipc) {
    if (ui == NULL) return;
    if (ipc != NULL && ipc->conn == MZT_CONN_CONNECTED && ipc->protocol_version >= 2) {
        const char *path = ui->files_current_path;
        if (!strncmp(path, "Library", 7U)) path = "";
        /* Rows of this folder that are already in the table outlive a read. */
        const bool held = ui->files_entry_count > 0 && ui->files_rendered_revision != 0 && path[0] &&
                          !strcmp(ui->files_loaded_dir, path);
        /* An absolute folder is read as such whether or not a library root contains it. */
        const bool system = !strcmp(ipc->files_mode, "system") && (path[0] == '/' || ui->files_freeroam);
        const bool library = !strcmp(ipc->files_mode, "library") && !ui->files_freeroam;
        const bool current = (system || library) && (!path[0] || !strcmp(path, ipc->files_directory)) &&
                             ipc->files_show_unsupported == (system && ui->files_show_unsupported) &&
                             !(ui->files_restore_pending && !ui->live_files_list_requested);
        /* The first pages of a long folder show at once, unless a place in it has to be found again. */
        const bool returning = ui->files_restore_from_history && ui->files_history[ui->files_history_cursor].count;
        const bool restoring = ui->files_restore_pending &&
            (returning || ui->files_restore_selection[0] || ui->files_scroll_y > 0.0 || ui->files_browse_pending);
        const bool partial = ipc->files_entry_count > 0 &&
            (held ? ipc->files_entry_count >= (size_t)ui->files_entry_count : !restoring);
        if (!current || !(ipc->files_loaded || partial)) {
            if (held) return;
            ui->files_entry_count = 0;
            ui->files_rendered_revision = 0;
            return;
        }
        if (ui->files_rendered_revision != ipc->files_revision) {
            mzt_files_preserve_selection(ui);
            ui->files_refresh.rechecked = held && ipc->files_loaded && !ui->files_x.filter[0];
            ui->files_entry_count = 0;
            if (!mzt_ui_ensure_files_entries(ui, (int)ipc->files_entry_count)) {
                mzt_ui_set_notice(ui, "Not enough memory to display this directory");
                return;
            }
            if (ipc->files_directory[0]) {
                cat_copy(ui->files_current_path, sizeof(ui->files_current_path), ipc->files_directory);
                cat_copy(ui->live_files_dir_sent, sizeof(ui->live_files_dir_sent), ipc->files_directory);
            }
            ui->files_entry_count = (int)ipc->files_entry_count;
            if (ipc->files_entry_count)
                memcpy(ui->files_entries, ipc->files_entries, ipc->files_entry_count * sizeof(*ipc->files_entries));
            cat_copy(ui->files_loaded_dir, sizeof(ui->files_loaded_dir), ui->files_current_path);
            ui->files_loaded_freeroam = ui->files_freeroam;
            ui->files_rendered_revision = ipc->files_revision;
        } else if (ui->files_sort_desc == ui->layout.files_sort_desc &&
                   ui->files_reverse_groups == ui->layout.files_sort_reverse_groups &&
                   !strcmp(ui->files_sort_field, ui->layout.files_sort_field)) {
            if (!mzt_has_any_overlay(ui)) mzt_files_restore_selection(ui);
            return;
        } else {
            mzt_files_preserve_selection(ui);
        }
    } else {
        ui->files_rendered_revision = 0;
        mzt_refresh_files_entries(ui);
    }
    sort_files_entries(ui);
    ui->files_sort_desc = ui->layout.files_sort_desc;
    ui->files_reverse_groups = ui->layout.files_sort_reverse_groups;
    cat_copy(ui->files_sort_field, sizeof(ui->files_sort_field), ui->layout.files_sort_field);
    if (!mzt_has_any_overlay(ui)) mzt_files_restore_selection(ui);
}

/* ==================== Lifecycle & State Helpers ==================== */

mzt_ui *mzt_ui_create(umber *measure_core) {
    mzt_ui *ui = (mzt_ui *)calloc(1U, sizeof(*ui));
    if (ui == NULL) return NULL;
    if (ush_overlay_stack_open(&ui->overlays) != USH_OK ||
        ush_selection_open(&ui->row_selection) != USH_OK ||
        ush_selection_open(&ui->rs_queue_sel) != USH_OK) goto fail;
    ui->measure_core = measure_core;
    ui->scale_x = 1.0f;
    ui->scale_y = 1.0f;
    ui->text_cache_sx = 1.0f;
    ui->text_cache_sy = 1.0f;
    ui->selected_row = -1;
    ui->focused_row = -1;
    ui->selection_anchor_row = -1;
    ui->lib_active_filter_panel = -1;
    ui->lib_last_panel = 2;
    ui->lib_focus_panel = MZT_LP_TRACKS;
    ui->track_sort_col = -1;
    ui->history_view.inline_row = -1;
    ui->history_modal.inline_row = -1;
    ui->rs_info_hover_field = -1;
    ui->album_cursor_idx = -1;
    ui->album_shift_anchor = -1;
    ui->pl_sb_sel_anchor = -1;
    ui->pl_sb_focus_row = -1;
    ui->pl_sb_press_row = -1;
    ui->window_focused = true;
    mzt_keybinds_init_defaults(&ui->kb);
    ui->row_drag_src_row = -1;
    ui->row_drag_drop_row = -1;
    ui->rs_queue_drag_row = -1;
    ui->rs_queue_drop_row = -1;
    ui->queue_sep_index = -1;
    ui->saved_queue_group_open[0] = false;
    ui->saved_queue_group_open[1] = false;
    ui->saved_queue_group_open[2] = false;
    ui->open_menu_idx = -1;
    ui->compact_picker_hover = -1;
    ui->hover_col_handle = -1;
    ui->drag_col_handle = -1;
    ui->drag_col_reorder_vis = -1;
    ui->drag_tab_view = -1;
    ui->ctx_menu.hover_idx = -1;
    ui->ctx_menu.open_submenu_parent = -1;
    ui->last_nonzero_volume = 76.0;
    ui->sidebar_tab = MZT_SIDEBAR_ARTISTS;
    ui->menu_show_guessed_meta = false;
    snprintf(ui->files_current_path, sizeof(ui->files_current_path), "Library/music");
    cat_copy(ui->files_lib_path, sizeof(ui->files_lib_path), ui->files_current_path);
    mzt_icon_bank_init(&ui->icon_bank);
    mzt_skin_init_defaults(&ui->skin);
    mzt_dialogs_init(ui);
    for (int i = 0; i < 2; ++i) {
        mzt_smooth_init(&ui->history_view.tabs[i].smooth);
        mzt_smooth_init(&ui->history_modal.tabs[i].smooth);
    }
    (void)ush_selection_open(&ui->history_view.selection);
    (void)ush_selection_open(&ui->history_modal.selection);
    mzt_smooth_init(&ui->list_smooth);
    mzt_smooth_init(&ui->facet_smooth);
    mzt_smooth_init(&ui->album_smooth);
    mzt_smooth_init(&ui->rs_queue_smooth);
    mzt_smooth_init(&ui->pl_sb_smooth);
    mzt_smooth_init(&ui->ext_smooth);
    mzt_smooth_init(&ui->ext_mgr_list_smooth);
    mzt_smooth_init(&ui->ext_mgr_detail_smooth);
    mzt_smooth_init(&ui->ext_mgr_prefs_smooth);
    ui->ext_mgr_prefs_focus_field = -1;
    ui->ext_mgr_prefs_choice_open = -1;
    mzt_smooth_init(&ui->add_pl_smooth);
    mzt_smooth_init(&ui->diff_modal_smooth);
    mzt_smooth_init(&ui->files_root_smooth);
    for (int i = 0; i < MZT_POPUP_SCROLL_COUNT; ++i) {
        mzt_smooth_init(&ui->popup_scroll[i].smooth);
    }
    p6_text_input_init(&ui->search_input);
    p6_text_input_init(&ui->ext_search_input);
    p6_text_input_init(&ui->ext_install_input);
    p6_text_input_init(&ui->ext_signin_text_input);
    p6_text_input_init(&ui->ext_prefs_input);
    p6_text_input_init(&ui->filter_artists_input);
    p6_text_input_init(&ui->filter_albums_input);
    p6_text_input_init(&ui->filter_tracks_input);
    p6_text_input_init(&ui->psb_input);
    p6_text_input_init(&ui->history_view.inline_input);
    p6_text_input_init(&ui->history_modal.inline_input);
    p6_text_input_init(&ui->history_view.thresh_input);
    p6_text_input_init(&ui->history_modal.thresh_input);
    p6_text_input_init(&ui->modal_text_input);
    p6_text_input_init(&ui->add_pl_search_input);
    ui->add_pl_selected_idx = -1;

    mzt_layout_apply_preset(&ui->layout, MZT_PRESET_CLASSIC);
    mzt_refresh_active_theme(ui);
    ui->view = ui->layout.default_view;

    (void)mzt_paths_resolve(NULL, &ui->paths);
    mzt_paths_layout_file(&ui->paths, ui->layout_path, sizeof(ui->layout_path));
    mzt_workspace_compute_base_hash(NULL, MZT_PRESET_CLASSIC, ui->base_layout_sha256, NULL);

    gishur_limits lim = gishur_limits_default();
    lim.max_nodes = 8192U;
    lim.max_attachments = 256U;
    lim.max_depth = 32U;
    lim.max_evals = 262144U;
    lim.max_text_calls = 4096U;
    lim.max_cache_entries = 2048U;

    size_t req = gishur_required_memory(&lim);
    size_t align = alignof(max_align_t);
    ui->gishur_mem_raw = (unsigned char *)malloc(req + align);
    if (ui->gishur_mem_raw == NULL) goto fail;
    uintptr_t addr = (uintptr_t)ui->gishur_mem_raw;
    size_t off = (align - (addr % align)) % align;
    gishur_mem_desc mem = {
        .data = ui->gishur_mem_raw + off,
        .size = req,
        .alignment = align,
        .kind = GISHUR_STORAGE_ALLOCATED,
    };
    if (gishur_init(mem, &lim, &ui->gctx) != GISHUR_OK) goto fail;

    gishur_limits slim = gishur_limits_default();
    slim.max_nodes = 512U;
    slim.max_attachments = 32U;
    slim.max_depth = 20U;
    slim.max_evals = 16384U;
    slim.max_text_calls = 512U;
    slim.max_cache_entries = 512U;

    size_t sreq = gishur_required_memory(&slim);
    ui->sheet_gishur_mem_raw = (unsigned char *)malloc(sreq + align);
    if (ui->sheet_gishur_mem_raw == NULL) goto fail;
    uintptr_t saddr = (uintptr_t)ui->sheet_gishur_mem_raw;
    size_t soff = (align - (saddr % align)) % align;
    gishur_mem_desc smem = {
        .data = ui->sheet_gishur_mem_raw + soff,
        .size = sreq,
        .alignment = align,
        .kind = GISHUR_STORAGE_ALLOCATED,
    };
    if (gishur_init(smem, &slim, &ui->sheet_gctx) != GISHUR_OK) goto fail;

    ui->sheet_env_rev = 1U;
    ui->active_sheet = MZT_SHEET_NONE;

    (void)p6_select_init(&ui->repeat_select, ID_SH_REP_TRIG, "Repeat Mode", 11U,
                         MZT_REPEAT_OPTIONS, 3U, 0U);
    (void)p6_select_init(&ui->shuffle_select, ID_SH_SHUF_TRIG, "Shuffle Mode", 12U,
                         MZT_SHUFFLE_OPTIONS, 4U, 0U);

    p6_numeric_config vcfg = {
        .id = ID_SH_VOL_FIELD,
        .label = "Volume (%)",
        .label_len = 10U,
        .initial_value = 80.0,
        .min_value = 0.0,
        .max_value = 100.0,
        .step = 5.0,
        .fine_step = 1.0,
        .coarse_step = 10.0,
        .precision = 0U,
        .is_integer = true,
    };
    (void)p6_numeric_init(&ui->volume_numeric, &vcfg);

    (void)p6_password_init(&ui->auth_password, ID_SH_PW_FIELD, "Service API Token", 17U,
                           ui->auth_token_buf, sizeof(ui->auth_token_buf));
    (void)p6_toggle_init(&ui->auth_reveal_toggle, ID_SH_REVEAL_SW, "Reveal Token", 12U, false);

    (void)ush_selection_open(&ui->ext_sel);
    ui->ext_sel_anchor = -1;
    ui->ext_sel_focus = -1;
    ui->ext_sel_section = -1;

    ui->ext_sort_col = MZT_CK_TRACK;
    ui->ext_sort_desc = false;
    ui->last_synced_volume = -1.0;
    return ui;

fail:
    mzt_ui_destroy(ui);
    return NULL;
}

void mzt_ui_destroy(mzt_ui *ui) {
    if (ui == NULL) return;
    ush_drop_batch_cancel(&ui->drop);
    ush_overlay_stack_close(ui->overlays);
    ush_selection_close(ui->history_view.selection);
    ush_selection_close(ui->history_modal.selection);
    for (int i = 0; i < 2; ++i) {
        mzt_smooth_deinit(&ui->history_view.tabs[i].smooth);
        mzt_smooth_deinit(&ui->history_modal.tabs[i].smooth);
    }
    mzt_smooth_deinit(&ui->list_smooth);
    mzt_smooth_deinit(&ui->facet_smooth);
    mzt_smooth_deinit(&ui->album_smooth);
    mzt_smooth_deinit(&ui->rs_queue_smooth);
    mzt_smooth_deinit(&ui->pl_sb_smooth);
    mzt_smooth_deinit(&ui->ext_smooth);
    mzt_smooth_deinit(&ui->ext_mgr_list_smooth);
    mzt_smooth_deinit(&ui->ext_mgr_detail_smooth);
    mzt_smooth_deinit(&ui->ext_mgr_prefs_smooth);
    mzt_smooth_deinit(&ui->add_pl_smooth);
    mzt_smooth_deinit(&ui->diff_modal_smooth);
    mzt_smooth_deinit(&ui->files_root_smooth);
    for (int i = 0; i < MZT_POPUP_SCROLL_COUNT; ++i) {
        mzt_smooth_deinit(&ui->popup_scroll[i].smooth);
    }
    if (ui->cur_default != NULL) SDL_DestroyCursor(ui->cur_default);
    if (ui->cur_ew != NULL) SDL_DestroyCursor(ui->cur_ew);
    if (ui->cur_ns != NULL) SDL_DestroyCursor(ui->cur_ns);
    if (ui->cur_text != NULL) SDL_DestroyCursor(ui->cur_text);
    p6_text_input_destroy(&ui->search_input);
    p6_text_input_destroy(&ui->ext_search_input);
    p6_text_input_destroy(&ui->ext_install_input);
    p6_text_input_destroy(&ui->ext_signin_text_input);
    p6_text_input_destroy(&ui->ext_prefs_input);
    p6_text_input_destroy(&ui->filter_artists_input);
    p6_text_input_destroy(&ui->filter_albums_input);
    p6_text_input_destroy(&ui->filter_tracks_input);
    p6_text_input_destroy(&ui->psb_input);
    p6_text_input_destroy(&ui->history_view.inline_input);
    p6_text_input_destroy(&ui->history_modal.inline_input);
    p6_text_input_destroy(&ui->history_view.thresh_input);
    p6_text_input_destroy(&ui->history_modal.thresh_input);
    p6_text_input_destroy(&ui->modal_text_input);
    p6_text_input_destroy(&ui->add_pl_search_input);
    free(ui->psb_matches);
    free(ui->album_marked_keys);
    free(ui->track_clipboard);
    free(ui->track_clipboard_items);
    free(ui->playlist_keys);
    free(ui->observed.groups);
    free(ui->observed.next);
    free(ui->tuner_chip_boxes);
    free(ui->pl_sb_sel_rows);
    free(ui->files_refresh.marked);
    for (int i = 0; i < ui->files_dir_mem_count; ++i) {
        free(ui->files_dir_mem[i].marked);
    }
    free(ui->files_dir_mem);
    for (size_t i = 0; i < ui->files_history_count; ++i) free(ui->files_history[i].marked);
    free(ui->files_history);
    mzt_files_explorer_free(&ui->files_x);
    free(ui->history_view.destinations);
    free(ui->history_modal.destinations);
    free(ui->history_view.pending_sel);
    free(ui->history_modal.pending_sel);
    free(ui->hist_hits);
    free(ui->vis_drawer_rows);
    free(ui->tmp_drawer_indices);
    if (ui->renderer_mut != NULL) {
        mzt_renderer_set_cover_rehydrator(ui->renderer_mut, NULL, NULL);
    }
    mzt_icon_bank_destroy(&ui->icon_bank);
    free(ui->tmp_flt_cache_query);
    free(ui->live_search_sent);
    free(ui->live_lib_artist_filter_sent);
    free(ui->live_lib_album_filter_sent);
    free(ui->live_lib_track_filter_sent);
    free(ui->cat_cache_artist_filter);
    free(ui->cat_cache_album_filter);
    free(ui->cat_cache_track_filter);
    mzt_catalog_free(&ui->catalog);
    free(ui->files_entries);
    free(ui->selected_rows);
    free(ui->library_marks.items);
    free(ui->library_marks.paths);
    free(ui->library_marks.rows);
    free(ui->queue_drag);
    free(ui->queue_moved);
    free(ui->queue_frame_keys);
    free(ui->rs_queue_keys);
    free(ui->rs_queue_pending_sel);
    ush_selection_close(ui->row_selection);
    ush_selection_close(ui->rs_queue_sel);
    mzt_queue_cancel_action(ui);
    mzt_rs_queue_cancel_action(ui);
    free(ui->pl_sb_entries);
    free(ui->vis_pl_sb_indices);
    free(ui->album_add.albums);
    free(ui->modal_add_pl_paths);
    free(ui->modal_add_pl_items);
    free(ui->vis_rows);
    free(ui->vis_facet_indices);
    free(ui->vis_album_indices);
    free(ui->vis_rs_rows);
    free(ui->tmp_filtered_indices);
    free(ui->ext_sec_collapsed);
    for (int i = 0; i < ui->ext_sec_scroll_cap; ++i) {
        mzt_smooth_deinit(&ui->ext_sec_scroll[i].smooth);
    }
    free(ui->ext_sec_scroll);
    free(ui->ext_carousels);
    free(ui->ext_hdr_zones);
    ush_selection_close(ui->ext_sel);
    free(ui->ext_item_keys);
    free(ui->ext_vis_order);
    free(ui->ext_vis_order_y);
    free(ui->ext_vis_order_h);
    free(ui->ext_sort_cache_rows);
    free(ui->ext_sort_cache_pos);
    free(ui->ext_sort_cache_sec_off);
    free(ui->ext_sort_cache_sec_cnt);
    free(ui->ext_vis_art);
    for (int i = 0; i < ui->ext_tab_pref_count; ++i) {
        free(ui->ext_tab_prefs[i].order);
        free(ui->ext_tab_prefs[i].hidden);
    }
    free(ui->ext_tab_prefs);
    for (int i = 0; i < ui->ext_shelf_pref_count; ++i) {
        free(ui->ext_shelf_prefs[i].hidden);
    }
    free(ui->ext_shelf_prefs);
    free(ui->ext_disc_shelves);
    free(ui->ext_nav_stack);
    while (ui->ext_histories != NULL) {
        mzt_ext_history *history = ui->ext_histories;
        ui->ext_histories = history->next;
        free(history->visits);
        free(history);
    }
    free(ui->ext_hits);
    free(ui->top_extension_items);
    free(ui->ext_drop_items);
    free(ui->ext_mgr_hits);
    mzt_dialogs_destroy(ui);
    p6_password_deinit(&ui->auth_password);
    p6_secure_zero(ui->auth_token_buf, sizeof(ui->auth_token_buf));
    p6_secure_zero(ui->text_arena, sizeof(ui->text_arena));
    free(ui->sheet_gishur_mem_raw);
    free(ui->gishur_mem_raw);
    free(ui);
}

void mzt_ui_attach_renderer(mzt_ui *ui, mzt_renderer *renderer) {
    if (ui == NULL) return;
    if (ui->renderer_mut != NULL && ui->renderer_mut != renderer) {
        mzt_renderer_set_cover_rehydrator(ui->renderer_mut, NULL, NULL);
    }
    ui->renderer_mut = renderer;
    if (renderer != NULL) {
        mzt_renderer_set_cover_rehydrator(renderer, mzt_icon_bank_rehydrate_cover_rgba, &ui->icon_bank);
        mzt_icon_bank_set_sync_decode(&ui->icon_bank, mzt_renderer_is_offscreen(renderer));
        mzt_icon_bank_sync(&ui->icon_bank, renderer, ui->theme);
    }
}

void mzt_ui_set_demo_mode(mzt_ui *ui, bool demo_mode) {
    if (ui == NULL) return;
    ui->demo_mode = demo_mode;
}

void mzt_ui_set_paths(mzt_ui *ui, const mzt_paths *paths) {
    if (ui == NULL || paths == NULL) return;
    ui->paths = *paths;
    if (!ui->layout_path_explicit) {
        mzt_paths_layout_file(&ui->paths, ui->layout_path, sizeof(ui->layout_path));
    }
    mzt_paths_keybindings_file(&ui->paths, ui->keybinds_path, sizeof(ui->keybinds_path));
    if (!ui->demo_mode && ui->keybinds_path[0] != '\0') {
        char kerr[256] = "";
        if (access(ui->keybinds_path, R_OK) == 0) {
            if (mzt_keybinds_load_file(&ui->kb, ui->keybinds_path, kerr, sizeof(kerr))) {
                ui->kb_legacy_export_checked = true;
            }
        }
    }
    mzt_dialogs_load_keybindings(ui);
    mzt_ext_prefs_load(ui);
}

const char *mzt_effective_group_mode(const mzt_ui *ui) {
    if (ui != NULL && ui->layout.artists_group_by[0] != '\0') {
        return ui->layout.artists_group_by;
    }
    switch (ui != NULL ? ui->sidebar_tab : MZT_SIDEBAR_ARTISTS) {
    case MZT_SIDEBAR_GENRES: return "genre";
    case MZT_SIDEBAR_YEARS:  return "year";
    default:                 return "album_artist";
    }
}

void mzt_ui_set_notice_ex(mzt_ui *ui, const char *msg, bool is_error, bool is_warning, int timeout_ms) {
    if (ui == NULL) return;
    ui->drop_notice = false;
    if (msg == NULL || msg[0] == '\0') {
        ui->status_notice[0] = '\0';
        ui->status_notice_until_ms = 0.0;
        ui->status_notice_is_error = false;
        ui->status_notice_is_warning = false;
        return;
    }
    snprintf(ui->status_notice, sizeof(ui->status_notice), "%s", msg);
    ui->status_notice_is_error = is_error;
    ui->status_notice_is_warning = (!is_error && is_warning);
    int eff_ms = timeout_ms;
    if (is_error) {
        if (eff_ms < 6500) eff_ms = 7500;
        if (eff_ms > 15000) eff_ms = 15000;
    } else if (is_warning) {
        if (eff_ms < 4500) eff_ms = 5500;
        if (eff_ms > 12000) eff_ms = 12000;
    } else {
        if (eff_ms <= 0) eff_ms = 3500;
        if (eff_ms > 10000) eff_ms = 10000;
    }
    ui->status_notice_until_ms = mzt_now_ms() + (double)eff_ms;
}

void mzt_ui_set_notice(mzt_ui *ui, const char *msg) {
    mzt_ui_set_notice_ex(ui, msg, false, false, 3500);
}

bool mzt_ui_persist_workspace_runtime(mzt_ui *ui) {
    if (ui == NULL || ui->workspace_locked) return false;
    ui->layout.compact_menu = ui->menu_compact_menu;
    ui->layout.library_explorer_mode = ui->library_music_explorer;
    ui->layout.files_system_mode = mzt_files_outside_library(ui);
    mzt_layout_sync_cols_from_table(&ui->layout);
    return mzt_workspace_save_runtime(&ui->paths, ui->layout_path, ui->base_layout_sha256,
                                      &ui->layout, NULL, 0U);
}

void mzt_ui_sync_cursor(mzt_ui *ui, int cursor_kind) {
    if (ui == NULL || cursor_kind == ui->active_cursor_kind) return;
    ui->active_cursor_kind = cursor_kind;
    if (cursor_kind == 1) {
        if (ui->cur_ew == NULL) ui->cur_ew = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE);
        if (ui->cur_ew != NULL) SDL_SetCursor(ui->cur_ew);
    } else if (cursor_kind == 2) {
        if (ui->cur_ns == NULL) ui->cur_ns = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NS_RESIZE);
        if (ui->cur_ns != NULL) SDL_SetCursor(ui->cur_ns);
    } else if (cursor_kind == 3) {
        if (ui->cur_text == NULL) ui->cur_text = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT);
        if (ui->cur_text != NULL) SDL_SetCursor(ui->cur_text);
    } else {
        if (ui->cur_default == NULL) ui->cur_default = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
        if (ui->cur_default != NULL) SDL_SetCursor(ui->cur_default);
    }
}

bool mzt_ui_load_skin_name(mzt_ui *ui, const char *name, char *err, size_t err_cap) {
    if (ui == NULL) return false;
    mzt_skin_init_defaults(&ui->skin);
    const char *sn = (name != NULL && name[0] != '\0') ? name : "classic";
    if (!mzt_paths_is_safe_name(sn)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "Invalid skin name");
        snprintf(ui->layout.skin_name, sizeof(ui->layout.skin_name), "%s", ui->skin.name);
        mzt_refresh_active_theme(ui);
        ui->skin_rev++;
        ui->presolve_cache.valid = false;
        ui->gishur_scroll_cache.valid = false;
        if (ui->renderer_mut != NULL) {
            mzt_icon_bank_sync(&ui->icon_bank, ui->renderer_mut, ui->theme);
        }
        return false;
    }
    snprintf(ui->skin.name, sizeof(ui->skin.name), "%s", sn);
    /* The workspace loader can pass layout.skin_name as the input. */
    snprintf(ui->layout.skin_name, sizeof(ui->layout.skin_name), "%s", ui->skin.name);

    char spath[PATH_MAX];
    mzt_paths_skin_file(&ui->paths, sn, spath, sizeof(spath));
    bool loaded = (strcasecmp(sn, "classic") == 0);
    if (spath[0] != '\0' && access(spath, R_OK) == 0) {
        loaded = mzt_skin_load_file(&ui->skin, spath, err, err_cap);
    }
    mzt_refresh_active_theme(ui);
    ui->skin_rev++;
    ui->presolve_cache.valid = false;
    ui->gishur_scroll_cache.valid = false;
    if (ui->renderer_mut != NULL) {
        mzt_icon_bank_sync(&ui->icon_bank, ui->renderer_mut, ui->theme);
    }
    return loaded;
}

size_t mzt_ui_list_skins(const mzt_ui *ui, char (*out_names)[64], size_t max_names) {
    const char *cfg_dir = (ui != NULL && ui->paths.config_dir[0] != '\0') ? ui->paths.config_dir : NULL;
    return mzt_skin_list_available(cfg_dir, out_names, max_names);
}

/* The reason starts with the full path of the file, which would push it out of the notice. */
static void report_refused_file(mzt_ui *ui, const char *kind, const char *reason) {
    fprintf(stderr, "muzaiten-umber: %s file not loaded: %s\n", kind, reason);
    const char *text = reason;
    for (const char *c = reason; *c != '\0' && *c != ':'; ++c) {
        if (*c == '/') text = c + 1;
    }
    snprintf(ui->file_notice, sizeof(ui->file_notice), "%s file not loaded. %s", kind, text);
    mzt_ui_set_notice_ex(ui, ui->file_notice, true, false, 12000);
}

void mzt_ui_load_workspace_and_skin(mzt_ui *ui, const char *explicit_layout_path,
                                    bool has_preset_override, mzt_preset preset_override,
                                    bool update_view, const mzt_session_state *ss) {
    if (ui == NULL) return;
    if (explicit_layout_path != NULL && explicit_layout_path[0] != '\0') {
        mzt_ui_set_layout_path(ui, explicit_layout_path);
    }
    mzt_preset fallback = has_preset_override ? preset_override : MZT_PRESET_CLASSIC;
    mzt_layout_config loaded;
    mzt_workspace_load_result wres = {0};
    char err[256] = "";
    if (mzt_workspace_load(&ui->paths, ui->layout_path, fallback, &loaded, &wres, err, sizeof(err))) {
        memcpy(ui->base_layout_sha256, wres.base_layout_sha256, sizeof(ui->base_layout_sha256));
        ui->workspace_locked = wres.workspace_locked;
        if (has_preset_override && !wres.loaded_base_from_disk && !wres.applied_workspace_state) {
            mzt_layout_apply_preset(&loaded, preset_override);
        }
        mzt_ui_set_layout(ui, &loaded, update_view);
        ui->menu_compact_menu = loaded.compact_menu;
        ui->library_music_explorer = loaded.library_explorer_mode;
        ui->files_freeroam = loaded.files_system_mode;
        if (wres.notice[0] != '\0') {
            mzt_ui_set_notice(ui, wres.notice);
        }
    }
    ui->file_notice[0] = '\0';
    if (err[0] != '\0') report_refused_file(ui, "Layout", err);

    char skin_err[256] = "";
    if (!mzt_ui_load_skin_name(ui, ui->layout.skin_name, skin_err, sizeof(skin_err)) && skin_err[0] != '\0') {
        report_refused_file(ui, "Skin", skin_err);
    }

    /* Declarative layouts own the view modes. A preset-only install can still
     * restore modes recorded by an older client. */
    bool legacy_modes = !has_preset_override && !wres.loaded_base_from_disk && !wres.applied_workspace_state;
    ui->allow_legacy_overflow = legacy_modes && !ui->layout_path_explicit;
    if (ss != NULL && legacy_modes) {
        if (ss->has_library_explorer) ui->library_music_explorer = ss->library_explorer;
        if (ss->has_files_freeroam) ui->files_freeroam = ss->files_freeroam;
    }
    ui->files_show_unsupported = ss && ss->files_show_unsupported;
    if (ss != NULL && ss->has_files_lib_path) {
        cat_copy(ui->files_lib_path, sizeof(ui->files_lib_path), ss->files_lib_path);
    } else if (ui->layout.files_start_dir[0] != '\0' && !ui->files_freeroam) {
        cat_copy(ui->files_lib_path, sizeof(ui->files_lib_path), ui->layout.files_start_dir);
    }
    if (ss != NULL && ss->has_files_freeroam_path) {
        cat_copy(ui->files_freeroam_path, sizeof(ui->files_freeroam_path), ss->files_freeroam_path);
    } else if (ui->layout.files_start_dir[0] == '/') {
        cat_copy(ui->files_freeroam_path, sizeof(ui->files_freeroam_path), ui->layout.files_start_dir);
    }
    char *files_path = ui->files_freeroam ? ui->files_freeroam_path : ui->files_lib_path;
    if (ss != NULL && !ss->has_files_freeroam && !ss->has_files_lib_path && !ss->has_files_freeroam_path &&
        ss->files_current_path[0] != '\0') {
        cat_copy(files_path, PATH_MAX, ss->files_current_path);
    }
    cat_copy(ui->files_current_path, sizeof(ui->files_current_path), files_path);
    ui->files_outside = ui->files_freeroam;

    if (ss == NULL) return;
    if (update_view && !has_preset_override && ss->has_active_view) ui->view = ss->active_view;
    cat_copy(ui->explorer_expanded_album, sizeof(ui->explorer_expanded_album), ss->explorer_expanded_album);
    cat_copy(ui->explorer_expanded_album_key, sizeof(ui->explorer_expanded_album_key), ss->explorer_expanded_album_key);
    cat_copy(ui->selected_facet, sizeof(ui->selected_facet), ss->selected_facet);
    cat_copy(ui->selected_album, sizeof(ui->selected_album), ss->selected_album);
    cat_copy(ui->selected_album_key, sizeof(ui->selected_album_key), ss->selected_album_key);
    ui->selected_playlist = ss->selected_playlist;
    ui->selected_playlist_id = ss->selected_playlist_id;
    cat_copy(ui->selected_playlist_core_id, sizeof(ui->selected_playlist_core_id), ss->selected_playlist_core_id);
    cat_copy(ui->selected_playlist_name, sizeof(ui->selected_playlist_name), ss->selected_playlist_name);
    ui->selected_is_snapshot = ss->selected_is_snapshot;
    cat_copy(ui->selected_snapshot_key, sizeof(ui->selected_snapshot_key), ss->selected_snapshot_key);
    ui->playlist_restore_pending = ss->selected_playlist >= 0 || ss->selected_is_snapshot ||
        ss->selected_playlist_id != 0 || ss->selected_playlist_core_id[0] || ss->selected_playlist_name[0];
    (void)p6_text_input_set_text(&ui->search_input, ss->search_query);
    if (ss->track_sort_col >= -1 && ss->track_sort_col <= MZT_CK_SCROBBLED) {
        ui->track_sort_col = ss->track_sort_col;
        ui->track_sort_desc = ss->track_sort_desc;
    }
    if (ss->lib_focus_panel >= 0 && ss->lib_focus_panel < MZT_LP_COUNT) {
        ui->lib_focus_panel = (mzt_lib_panel_id)ss->lib_focus_panel;
    }
    ui->dlg.analysis_power = ss->analysis_power >= 0 && ss->analysis_power < 3 ? ss->analysis_power : 0;
    memcpy(ui->saved_queue_group_open, ss->saved_queue_group_open, sizeof(ui->saved_queue_group_open));
    for (size_t i = 0U; ss->ext_sec_collapsed[i] != '\0'; ++i) {
        if (ss->ext_sec_collapsed[i] == '1' && !mzt_ext_sec_is_collapsed(ui, (int)i)) {
            mzt_ext_sec_toggle_collapsed(ui, (int)i);
        }
    }
    mzt_queue_page_passive(ui);
    ui->queue_scroll_y = ss->queue_scroll_y;
    ui->library_scroll_y = ss->library_scroll_y;
    ui->search_scroll_y = ss->search_scroll_y;
    ui->facet_scroll_y = ss->facet_scroll_y;
    ui->album_scroll_y = ss->album_scroll_y;
    ui->rs_queue_scroll_y = ss->rs_queue_scroll_y;
    ui->playlist_sidebar_scroll_y = ss->playlist_sidebar_scroll_y;
    ui->files_scroll_y = ss->files_scroll_y;
    ui->ext_scroll_y = ss->ext_scroll_y;
    ui->history_view.tabs[0].y = ss->history_scroll_y[0];
    ui->history_view.tabs[1].y = ss->history_scroll_y[1];
    ui->rs_queue_scroll_restore = ss->rs_queue_scroll_y > 0.0;
    ui->library_scroll_restore = ss->library_scroll_y > 0.0;
    ui->album_scroll_restore = ss->album_scroll_y > 0.0;
    ui->history_scroll_restore = ss->history_scroll_y[0] > 0.0;
    ui->ext_scroll_restore = ss->ext_scroll_y > 0.0;
}

/* Observe durable state at the event-loop boundary so keyboard, pointer, IPC,
 * and smooth-scroll changes all share one debounce deadline. */
void mzt_ui_update_session(mzt_ui *ui, const mzt_window_state *window, double now_ms, bool flush) {
    if (ui == NULL || window == NULL) return;
    mzt_session_state ss;
    memset(&ss, 0, sizeof(ss));
    ss.window = *window;
    ss.active_view = ui->view;
    ss.library_explorer = ui->library_music_explorer;
    cat_copy(ss.explorer_expanded_album, sizeof(ss.explorer_expanded_album), ui->explorer_expanded_album);
    cat_copy(ss.explorer_expanded_album_key, sizeof(ss.explorer_expanded_album_key), ui->explorer_expanded_album_key);
    cat_copy(ss.selected_facet, sizeof(ss.selected_facet), ui->selected_facet);
    cat_copy(ss.selected_album, sizeof(ss.selected_album), ui->selected_album);
    cat_copy(ss.selected_album_key, sizeof(ss.selected_album_key), ui->selected_album_key);
    ss.selected_playlist = ui->selected_playlist;
    ss.selected_playlist_id = ui->selected_playlist_id;
    cat_copy(ss.selected_playlist_core_id, sizeof(ss.selected_playlist_core_id), ui->selected_playlist_core_id);
    cat_copy(ss.selected_playlist_name, sizeof(ss.selected_playlist_name), ui->selected_playlist_name);
    ss.selected_is_snapshot = ui->selected_is_snapshot;
    cat_copy(ss.selected_snapshot_key, sizeof(ss.selected_snapshot_key), ui->selected_snapshot_key);
    const bool files_outside = mzt_files_outside_library(ui);
    ss.files_freeroam = files_outside;
    ss.files_show_unsupported = ui->files_show_unsupported;
    cat_copy(ss.files_current_path, sizeof(ss.files_current_path), ui->files_current_path);
    cat_copy(ss.files_lib_path, sizeof(ss.files_lib_path), files_outside ? ui->files_lib_path : ui->files_current_path);
    cat_copy(ss.files_freeroam_path, sizeof(ss.files_freeroam_path), files_outside ? ui->files_current_path : ui->files_freeroam_path);
    cat_copy(ss.search_query, sizeof(ss.search_query), p6_text_input_text(&ui->search_input));
    ss.track_sort_col = ui->track_sort_col;
    ss.track_sort_desc = ui->track_sort_desc;
    ss.lib_focus_panel = (int)ui->lib_focus_panel;
    ss.analysis_power = ui->dlg.analysis_power;
    memcpy(ss.saved_queue_group_open, ui->saved_queue_group_open, sizeof(ss.saved_queue_group_open));
    size_t folds = (size_t)ui->ext_sec_collapsed_cap;
    if (folds >= sizeof(ss.ext_sec_collapsed)) folds = sizeof(ss.ext_sec_collapsed) - 1U;
    while (folds > 0U && !ui->ext_sec_collapsed[folds - 1U]) --folds;
    for (size_t i = 0U; i < folds; ++i) ss.ext_sec_collapsed[i] = ui->ext_sec_collapsed[i] ? '1' : '0';
    ss.queue_scroll_y = ui->queue_scroll_y;
    ss.library_scroll_y = ui->library_scroll_y;
    ss.search_scroll_y = ui->search_scroll_y;
    ss.facet_scroll_y = ui->facet_scroll_y;
    ss.album_scroll_y = ui->album_scroll_y;
    ss.rs_queue_scroll_y = ui->rs_queue_scroll_y;
    ss.playlist_sidebar_scroll_y = ui->playlist_sidebar_scroll_y;
    ss.files_scroll_y = ui->files_scroll_y;
    ss.ext_scroll_y = ui->ext_scroll_y;
    ss.history_scroll_y[0] = ui->history_view.tabs[0].y;
    ss.history_scroll_y[1] = ui->history_view.tabs[1].y;

    const double debounce_ms = 1800.0;
    if (memcmp(&ss, &ui->session_observed, sizeof(ss)) != 0) {
        memcpy(&ui->session_observed, &ss, sizeof(ss));
        ui->session_dirty = true;
        ui->session_flush_ms = now_ms + debounce_ms;
    }
    if (ui->session_dirty && (flush || now_ms >= ui->session_flush_ms)) {
        ui->session_dirty = !mzt_session_save(&ui->paths, &ss);
        ui->session_flush_ms = now_ms + debounce_ms;
    }
}

/* Saved queues keep their own order. Demo rows lack dates and tie by position. */
static int playlist_rows(const mzt_ui *ui, const mzt_ipc_state *st) {
    return st->conn == MZT_CONN_DEMO ? ui->last_table_total_rows : (int)st->playlist_track_count;
}

int mzt_playlist_source_row(const mzt_ui *ui, const mzt_ipc_state *st, int row) {
    if (ui->selected_is_snapshot || ui->playlist_sort == MZT_PL_SAVED) return row;
    int count = playlist_rows(ui, st);
    if (row < 0 || row >= count) return -1;
    int rank = ui->playlist_sort == MZT_PL_NEWEST ? count - 1 - row : row;
    return st->conn == MZT_CONN_DEMO ? rank : st->playlist_tracks[rank].added_source;
}

int mzt_playlist_display_row(const mzt_ui *ui, const mzt_ipc_state *st, int source) {
    if (ui->selected_is_snapshot || ui->playlist_sort == MZT_PL_SAVED) return source;
    int count = playlist_rows(ui, st);
    if (source < 0 || source >= count) return -1;
    int rank = st->conn == MZT_CONN_DEMO ? source : st->playlist_tracks[source].added_rank;
    return ui->playlist_sort == MZT_PL_NEWEST ? count - 1 - rank : rank;
}

struct playlist_row_key {
    int64_t id;
    char occurrence[128];
    int row;
};

static int playlist_key_cmp(const void *a, const void *b) {
    const struct playlist_row_key *x = a, *y = b;
    if (x->id != y->id) return x->id < y->id ? -1 : 1;
    return strcmp(x->occurrence, y->occurrence);
}

static int playlist_remap(const mzt_ui *ui, int old, const struct playlist_row_key *index, size_t n) {
    if (old < 0 || (size_t)old >= ui->playlist_key_count || !n) return -1;
    const struct playlist_row_key *key = bsearch(&ui->playlist_keys[old], index, n, sizeof(*index), playlist_key_cmp);
    return key ? key->row : -1;
}

/* Rows are display positions. Keep their identities across asynchronous
 * refreshes so a paste, undo or a peer edit cannot retarget existing marks. */
void mzt_playlist_sync_marks(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui->view != MZT_VIEW_PLAYLISTS || ui->selected_is_snapshot ||
        !mzt_playlist_rows_current(ui, st) || !st->playlist_tracks_serial) return;
    const bool refreshed = ui->playlist_key_serial != st->playlist_tracks_serial;
    if (!refreshed && ui->playlist_key_sort == (int)ui->playlist_sort) return;
    const size_t n = st->playlist_track_count;
    const bool restore = refreshed && ui->playlist_keys &&
        ui->playlist_key_id == st->loaded_playlist_id && !strcmp(ui->playlist_key_core, st->loaded_playlist_core_id);
    struct playlist_row_key *rows = n ? calloc(n, sizeof(*rows)) : NULL;
    struct playlist_row_key *index = restore && n ? calloc(n, sizeof(*index)) : NULL;
    if (n && (!rows || (restore && !index))) goto failed;
    for (size_t i = 0; i < n; ++i) {
        const int source = mzt_playlist_source_row(ui, st, (int)i);
        if (source < 0 || (size_t)source >= n) goto failed;
        const mzt_playlist_track *item = &st->playlist_tracks[source];
        if (st->loaded_playlist_core_id[0])
            cat_copy(rows[i].occurrence, sizeof(rows[i].occurrence), item->occurrence_id);
        else rows[i].id = item->item_id;
        rows[i].row = (int)i;
        if (index) index[i] = rows[i];
    }
    if (restore) {
        if (n) qsort(index, n, sizeof(*index), playlist_key_cmp);
        for (size_t i = 1; i < n; ++i)
            if (playlist_key_cmp(&index[i - 1], &index[i]) == 0) goto failed;
        const int count = ui->selected_row_count;
        const int focus = playlist_remap(ui, ui->focused_row, index, n);
        const int selected = playlist_remap(ui, ui->selected_row, index, n);
        const int anchor = playlist_remap(ui, ui->selection_anchor_row, index, n);
        if ((ui->focused_row >= 0 && focus < 0) || (ui->selected_row >= 0 && selected < 0)) goto failed;
        mzt_sel_clear(ui);
        for (int i = 0; i < count; ++i) {
            const int row = playlist_remap(ui, ui->selected_rows[i], index, n);
            if (row < 0 || !mzt_sel_add(ui, row)) goto failed;
        }
        ui->selected_row = selected;
        ui->focused_row = focus;
        ui->selection_anchor_row = anchor;
    }
    free(index);
    free(ui->playlist_keys);
    ui->playlist_keys = rows;
    ui->playlist_key_count = n;
    ui->playlist_key_serial = st->playlist_tracks_serial;
    ui->playlist_key_sort = (int)ui->playlist_sort;
    ui->playlist_key_id = st->loaded_playlist_id;
    cat_copy(ui->playlist_key_core, sizeof(ui->playlist_key_core), st->loaded_playlist_core_id);
    return;
failed:
    free(index);
    free(rows);
    free(ui->playlist_keys);
    ui->playlist_keys = NULL;
    ui->playlist_key_count = 0;
    ui->playlist_key_serial = 0;
    ui->playlist_anchor_lost = true;
    mzt_sel_clear(ui);
}

static const char *library_row_path(const mzt_ui *ui, int row) {
    if (row < 0 || row >= ui->catalog.filtered_count) return "";
    const int track = ui->catalog.filtered_indices[row];
    return track >= 0 && track < ui->catalog.track_count ? ui->catalog.tracks[track].path : "";
}

static bool library_marks_reserve(mzt_library_marks *marks, int rows) {
    const size_t need = (size_t)rows + MZT_MARK_ROLES;
    if (need > marks->cap) {
        mzt_library_mark *items = realloc(marks->items, need * sizeof(*items));
        if (!items) return false;
        marks->items = items;
        marks->cap = need;
    }
    if (rows > marks->row_cap) {
        int *copy = realloc(marks->rows, (size_t)rows * sizeof(*copy));
        if (!copy) return false;
        marks->rows = copy;
        marks->row_cap = rows;
    }
    return true;
}

/* Remember which selection the marks describe, to notice when a listener makes another. */
static bool library_marks_describe(mzt_ui *ui) {
    mzt_library_marks *marks = &ui->library_marks;
    if (!library_marks_reserve(marks, ui->selected_row_count)) return false;
    marks->row_count = ui->selected_row_count;
    if (marks->row_count) memcpy(marks->rows, ui->selected_rows, (size_t)marks->row_count * sizeof(*marks->rows));
    marks->roles[MZT_MARK_SELECTED] = ui->selected_row;
    marks->roles[MZT_MARK_FOCUSED] = ui->focused_row;
    marks->roles[MZT_MARK_ANCHOR] = ui->selection_anchor_row;
    return true;
}

static bool library_marks_current(const mzt_ui *ui) {
    const mzt_library_marks *marks = &ui->library_marks;
    return marks->valid && marks->row_count == ui->selected_row_count &&
           marks->roles[MZT_MARK_SELECTED] == ui->selected_row &&
           marks->roles[MZT_MARK_FOCUSED] == ui->focused_row &&
           marks->roles[MZT_MARK_ANCHOR] == ui->selection_anchor_row &&
           (!marks->row_count ||
            memcmp(marks->rows, ui->selected_rows, (size_t)marks->row_count * sizeof(*marks->rows)) == 0);
}

static bool library_marks_capture(mzt_ui *ui) {
    mzt_library_marks *marks = &ui->library_marks;
    marks->valid = marks->missing = false;
    if (!library_marks_describe(ui)) return false;
    marks->count = 0;
    marks->paths_used = 1;
    for (int i = 0; i < marks->row_count + MZT_MARK_ROLES; ++i) {
        const int row = i < marks->row_count ? marks->rows[i] : marks->roles[i - marks->row_count];
        const char *path = library_row_path(ui, row);
        const size_t size = strlen(path) + 1U;
        if (marks->paths_used + size > marks->paths_cap) {
            const size_t cap = (marks->paths_used + size) * 2U;
            char *paths = realloc(marks->paths, cap);
            if (!paths) return false;
            marks->paths = paths;
            marks->paths_cap = cap;
        }
        marks->paths[0] = '\0';
        mzt_library_mark *mark = &marks->items[marks->count++];
        mark->row = row;
        mark->path = *path ? marks->paths_used : 0U;
        if (*path) {
            memcpy(marks->paths + marks->paths_used, path, size);
            marks->paths_used += size;
        }
    }
    marks->placed = marks->hidden = false;
    marks->valid = true;
    return true;
}

struct library_mark_key {
    const char *path;
    mzt_library_mark *mark;
};

static int library_mark_cmp(const void *a, const void *b) {
    const struct library_mark_key *x = a, *y = b;
    return strcmp(x->path, y->path);
}

static bool library_marks_find(mzt_library_marks *marks, const mzt_ipc_state *st) {
    struct library_mark_key *keys = malloc(marks->count * sizeof(*keys));
    if (!keys) return false;
    size_t n = 0U;
    for (size_t i = 0; i < marks->count; ++i) {
        marks->items[i].row = -1;
        if (marks->items[i].path)
            keys[n++] = (struct library_mark_key){marks->paths + marks->items[i].path, &marks->items[i]};
    }
    if (n) qsort(keys, n, sizeof(*keys), library_mark_cmp);
    for (size_t row = 0; row < st->lib_track_count && row <= INT_MAX; ++row) {
        size_t low = 0U, high = n;
        while (low < high) {
            const size_t mid = low + (high - low) / 2U;
            if (strcmp(keys[mid].path, st->lib_tracks[row].path) < 0) low = mid + 1U;
            else high = mid;
        }
        for (; low < n && keys[low].mark->row < 0 && !strcmp(keys[low].path, st->lib_tracks[row].path); ++low)
            keys[low].mark->row = (int)row;
    }
    free(keys);
    return true;
}

/* Library rows are positions in a table that a scan, a sort, a filter or a new
 * connection replaces. Keep the selection on its songs. Songs that later pages
 * may still bring stay remembered, and songs that left the table are dropped. */
static void library_sync_marks(mzt_ui *ui, const mzt_ipc_state *st) {
    mzt_library_marks *marks = &ui->library_marks;
    if (ui->view != MZT_VIEW_LIBRARY || ui->library_music_explorer || !st || st->conn == MZT_CONN_DEMO) {
        marks->valid = marks->missing = false;
        return;
    }
    if (!library_marks_current(ui) && !library_marks_capture(ui)) goto failed;
    bool any = false;
    for (size_t i = 0; i < marks->count && !any; ++i) any = marks->items[i].path != 0U;
    if (!any) return;
    if (st->conn != MZT_CONN_CONNECTED || !st->hello_done || st->protocol_version < 2) {
        if (!marks->placed) return;
        marks->placed = false;
        marks->hidden = true;
        clear_rows(ui);
        if (!library_marks_describe(ui)) goto failed;
        return;
    }
    if (marks->placed && marks->state_version == st->state_version) return;
    bool moved = false;
    for (size_t i = 0; i < marks->count && !moved; ++i) {
        const mzt_library_mark *mark = &marks->items[i];
        moved = mark->path && (mark->row < 0 || (size_t)mark->row >= st->lib_track_count ||
                               strcmp(st->lib_tracks[mark->row].path, marks->paths + mark->path) != 0);
    }
    marks->placed = true;
    marks->state_version = st->state_version;
    if (!moved && !marks->hidden) return;
    marks->hidden = false;
    if (!library_marks_find(marks, st)) goto failed;

    const bool complete = st->lib_tracks_loaded && !st->lib_tracks_loading &&
                          st->lib_track_count >= (size_t)(st->lib_track_total > 0 ? st->lib_track_total : 0);
    clear_rows(ui);
    marks->missing = false;
    const size_t selected = marks->count - MZT_MARK_ROLES;
    size_t kept = 0U;
    for (size_t i = 0; i < marks->count; ++i) {
        mzt_library_mark mark = marks->items[i];
        if (mark.path && mark.row < 0) {
            if (complete) mark.path = 0U;
            else marks->missing = true;
        }
        if (i < selected) {
            if (!mark.path) continue;
            if (mark.row >= 0 && !mzt_sel_add(ui, mark.row)) goto failed;
        }
        marks->items[kept++] = mark;
    }
    marks->count = kept;
    const mzt_library_mark *roles = &marks->items[kept - MZT_MARK_ROLES];
    ui->selected_row = roles[MZT_MARK_SELECTED].row;
    if (ui->selected_row < 0 && ui->selected_row_count > 0)
        ui->selected_row = ui->selected_rows[ui->selected_row_count - 1];
    ui->focused_row = roles[MZT_MARK_FOCUSED].row >= 0 ? roles[MZT_MARK_FOCUSED].row : ui->selected_row;
    ui->selection_anchor_row = roles[MZT_MARK_ANCHOR].row >= 0 ? roles[MZT_MARK_ANCHOR].row : ui->selected_row;
    if (!library_marks_describe(ui)) goto failed;
    return;
failed:
    mzt_sel_clear(ui);
}

bool mzt_playlist_rows_current(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (!st || ui->selected_playlist < 0) return false;
    if (st->conn == MZT_CONN_DEMO) return true;
    if (st->conn != MZT_CONN_CONNECTED) return false;
    if (ui->selected_is_snapshot) {
        return st->snapshot_tracks_loaded && ui->selected_snapshot_key[0] &&
               strcmp(st->loaded_snapshot_key, ui->selected_snapshot_key) == 0 &&
               (size_t)ui->selected_playlist < st->snapshot_count &&
               strcmp(st->snapshots[ui->selected_playlist].key, ui->selected_snapshot_key) == 0;
    }
    if ((size_t)ui->selected_playlist >= st->playlist_count) return false;
    const mzt_playlist_info *pl = &st->playlists[ui->selected_playlist];
    if (ui->selected_playlist_core_id[0] && strcmp(ui->selected_playlist_core_id, pl->core_id)) return false;
    if (!ui->selected_playlist_core_id[0] && ui->selected_playlist_id && ui->selected_playlist_id != pl->id)
        return false;
    if (st->conn == MZT_CONN_CONNECTED &&
        strcmp(st->loaded_playlist_store_generation, st->store_generation) != 0)
        return false;
    return pl->core_id[0] ? strcmp(pl->core_id, st->loaded_playlist_core_id) == 0
                          : pl->id > 0 && pl->id == st->loaded_playlist_id;
}

bool mzt_playlist_edits_allowed(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (!mzt_playlist_rows_current(ui, st)) return false;
    if (ui->selected_is_snapshot || ui->pl_switch_holding) return false;
    if (st->conn == MZT_CONN_CONNECTED && st->playlist_tracks_stale) return false;
    return true;
}

void mzt_playlist_begin_switch(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, double now_ms) {
    if (ui == NULL) return;
    if (st == NULL || st->conn != MZT_CONN_CONNECTED || ipc == NULL || ui->selected_is_snapshot ||
        ui->selected_playlist < 0 || (size_t)ui->selected_playlist >= st->playlist_count) {
        if (ipc != NULL) mzt_ipc_playlist_cancel_visible_load(ipc);
        ui->library_scroll_y = 0.0;
        mzt_smooth_cancel(&ui->list_smooth);
        ui->pl_reset_scroll_on_load = false;
        ui->pl_switch_since_ms = 0.0;
        ui->pl_switch_target_id = 0;
        ui->pl_switch_target_core_id[0] = '\0';
        return;
    }
    const mzt_playlist_info *pl = &st->playlists[ui->selected_playlist];
    if (mzt_playlist_rows_current(ui, st)) {
        ui->live_playlist_tracks_id_sent = pl->id;
        cat_copy(ui->live_playlist_tracks_core_sent, sizeof(ui->live_playlist_tracks_core_sent), pl->core_id);
        ui->pl_reset_scroll_on_load = false;
        ui->pl_switch_since_ms = 0.0;
        bool basis_ok = (!st->playlist_editions && st->playlist_tracks_revision == 0ULL) ||
                        st->playlist_basis[0] != '\0';
        bool count_ok = pl->track_count < 0 ||
                        (size_t)pl->track_count == st->playlist_track_count;
        bool rev_current = !st->playlist_tracks_stale &&
                           basis_ok && count_ok &&
                           strcmp(st->loaded_playlist_store_generation, st->store_generation) == 0 &&
                           st->playlist_tracks_push == st->playlists_push_rev &&
                           (st->playlist_list_revision == 0ULL ||
                            st->playlist_tracks_revision == st->playlist_list_revision);
        if (rev_current) {
            /* Supersede any older in-flight visible load or unrelated adopted prefetch,
             * and clear any failed retry state left by another playlist. */
            mzt_ipc_playlist_cancel_visible_load(ipc);
        } else {
            mzt_ipc_mark_playlist_tracks_stale(ipc);
            if (!mzt_ipc_playlist_tracks_inflight_current(ipc, pl->id, pl->core_id) &&
                !mzt_ipc_playlist_adopt_prefetch(ipc, pl->id, pl->core_id)) {
                (void)mzt_ipc_fetch_playlist_tracks(ipc, pl->id, pl->core_id, 0, 0);
            }
        }
        return;
    }
    mzt_pl_cache_hit hit = mzt_ipc_playlist_cache_activate(ipc, pl->id, pl->core_id);
    if (hit == MZT_PL_CACHE_CURRENT) {
        ui->live_playlist_tracks_id_sent = pl->id;
        cat_copy(ui->live_playlist_tracks_core_sent, sizeof(ui->live_playlist_tracks_core_sent), pl->core_id);
        ui->library_scroll_y = 0.0;
        mzt_smooth_cancel(&ui->list_smooth);
        ui->pl_reset_scroll_on_load = false;
        ui->pl_switch_since_ms = 0.0;
        ui->pl_switch_target_id = 0;
        ui->pl_switch_target_core_id[0] = '\0';
        return;
    }
    if (hit == MZT_PL_CACHE_STALE) {
        ui->live_playlist_tracks_id_sent = pl->id;
        cat_copy(ui->live_playlist_tracks_core_sent, sizeof(ui->live_playlist_tracks_core_sent), pl->core_id);
        ui->library_scroll_y = 0.0;
        mzt_smooth_cancel(&ui->list_smooth);
        ui->pl_reset_scroll_on_load = false;
        ui->pl_switch_since_ms = 0.0;
        ui->pl_switch_target_id = 0;
        ui->pl_switch_target_core_id[0] = '\0';
        if (!mzt_ipc_playlist_adopt_prefetch(ipc, pl->id, pl->core_id)) {
            (void)mzt_ipc_fetch_playlist_tracks(ipc, pl->id, pl->core_id, 0, 0);
        }
        return;
    }
    /* Uncached switch: hold previous rows inert at pl_hold_scroll_y for up to 100 ms. */
    if (!ui->pl_reset_scroll_on_load) {
        ui->pl_hold_scroll_y = ui->library_scroll_y;
    }
    ui->pl_reset_scroll_on_load = true;
    ui->pl_switch_since_ms = now_ms > 0.0 ? now_ms : (ui->frame_now_ms > 0.0 ? ui->frame_now_ms : mzt_now_ms());
    ui->pl_switch_target_id = pl->id;
    cat_copy(ui->pl_switch_target_core_id, sizeof(ui->pl_switch_target_core_id), pl->core_id);
    mzt_smooth_cancel(&ui->list_smooth);
    ui->live_playlist_tracks_id_sent = pl->id;
    cat_copy(ui->live_playlist_tracks_core_sent, sizeof(ui->live_playlist_tracks_core_sent), pl->core_id);
    if (!mzt_ipc_playlist_adopt_prefetch(ipc, pl->id, pl->core_id)) {
        (void)mzt_ipc_fetch_playlist_tracks(ipc, pl->id, pl->core_id, 0, 0);
    }
}

void mzt_ui_select_playlist(mzt_ui *ui, const mzt_ipc_state *st, int index, const char *snapshot_key) {
    ui->observed.id[0] = ui->observed.revision[0] = '\0';
    ui->presolve_cache.valid = false;
    ui->selected_playlist = index;
    ui->playlist_anchor_lost = false;
    ui->selected_is_snapshot = snapshot_key != NULL;
    cat_copy(ui->selected_snapshot_key, sizeof(ui->selected_snapshot_key), snapshot_key);
    const mzt_playlist_info *pl = snapshot_key == NULL && st != NULL && index >= 0 &&
        (size_t)index < st->playlist_count ? &st->playlists[index] : NULL;
    ui->selected_playlist_id = pl != NULL ? pl->id : 0;
    cat_copy(ui->selected_playlist_core_id, sizeof(ui->selected_playlist_core_id), pl != NULL ? pl->core_id : NULL);
    cat_copy(ui->selected_playlist_name, sizeof(ui->selected_playlist_name), pl != NULL ? pl->name : NULL);
    ui->playlist_restore_pending = false;
}

void mzt_ui_resolve_playlist_selection(mzt_ui *ui, const mzt_ipc_state *st) {
    if (!ui->playlist_restore_pending) return;
    if (ui->selected_is_snapshot) {
        if (!st->snapshots_loaded) return;
        if (ui->selected_snapshot_key[0] != '\0') {
            ui->selected_playlist = -1;
            for (size_t i = 0U; i < st->snapshot_count; ++i) {
                if (strcmp(ui->selected_snapshot_key, st->snapshots[i].key) == 0) {
                    ui->selected_playlist = (int)i;
                    break;
                }
            }
        }
        ui->playlist_restore_pending = false;
        return;
    }
    if (!st->playlists_loaded) return;
    int index = ui->selected_playlist;
    bool has_core_id = ui->selected_playlist_core_id[0] != '\0';
    bool has_name = ui->selected_playlist_name[0] != '\0';
    if (has_core_id || ui->selected_playlist_id != 0 || has_name) {
        index = -1;
        int name_index = -1;
        size_t name_matches = 0U;
        for (size_t i = 0U; i < st->playlist_count; ++i) {
            const mzt_playlist_info *pl = &st->playlists[i];
            if ((has_core_id && strcmp(ui->selected_playlist_core_id, pl->core_id) == 0) ||
                (!has_core_id && ui->selected_playlist_id != 0 && ui->selected_playlist_id == pl->id)) {
                index = (int)i;
                break;
            }
            if (has_name && strcmp(ui->selected_playlist_name, pl->name) == 0) {
                name_index = (int)i;
                ++name_matches;
            }
        }
        if (index < 0 && name_matches == 1U) index = name_index;
    }
    if (index >= 0 && (size_t)index < st->playlist_count) {
        mzt_ui_select_playlist(ui, st, index, NULL);
    } else {
        ui->selected_playlist = -1;
        ui->playlist_restore_pending = false;
    }
}

bool mzt_ui_save_layout_to_config(mzt_ui *ui, char *err, size_t err_cap) {
    if (ui == NULL) return false;
    ui->layout.compact_menu = ui->menu_compact_menu;
    ui->layout.library_explorer_mode = ui->library_music_explorer;
    ui->layout.files_system_mode = mzt_files_outside_library(ui);
    mzt_layout_sync_cols_from_table(&ui->layout);
    char new_sha[65] = "";
    if (!mzt_workspace_save_to_config(&ui->paths, ui->layout_path, &ui->layout, new_sha, err, err_cap)) {
        return false;
    }
    memcpy(ui->base_layout_sha256, new_sha, sizeof(ui->base_layout_sha256));
    ui->workspace_locked = false;
    mzt_ui_set_notice(ui, "Saved layout to config");
    return true;
}

bool mzt_ui_save_skin_to_config(mzt_ui *ui, char *err, size_t err_cap) {
    if (ui == NULL) return false;
    mzt_refresh_active_theme(ui);
    mzt_skin out_skin = ui->skin;
    if (mzt_ui_effective_is_dark(ui)) out_skin.dark = ui->active_theme;
    else out_skin.light = ui->active_theme;

    const char *sn = ui->layout.skin_name[0] ? ui->layout.skin_name : "classic";
    if (!mzt_paths_is_safe_name(sn)) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "Invalid skin name");
        return false;
    }
    char spath[PATH_MAX];
    mzt_paths_skin_file(&ui->paths, sn, spath, sizeof(spath));
    if (spath[0] == '\0') {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "Invalid skin path");
        return false;
    }
    if (!mzt_skin_save_file(&out_skin, spath, err, err_cap)) {
        return false;
    }
    ui->skin = out_skin;
    mzt_ui_set_notice(ui, "Saved skin to config");
    return true;
}

bool mzt_ui_reset_layout_to_base(mzt_ui *ui, char *err, size_t err_cap) {
    if (ui == NULL) return false;
    mzt_layout_config base;
    char sha[65] = "";
    /* Without a layout file the base is a preset, and its hash says which one the window started with. */
    mzt_preset preset = MZT_PRESET_COMPACT;
    while (preset > MZT_PRESET_CLASSIC) {
        mzt_workspace_compute_base_hash(NULL, preset, sha, NULL);
        if (strcmp(sha, ui->base_layout_sha256) == 0) break;
        --preset;
    }
    if (!mzt_workspace_reset_to_base(&ui->paths, ui->layout_path, preset,
                                     &base, sha, err, err_cap)) {
        return false;
    }
    memcpy(ui->base_layout_sha256, sha, sizeof(ui->base_layout_sha256));
    ui->workspace_locked = false;
    mzt_ui_set_layout(ui, &base, false);
    /* The base names a skin too. Without this the next start shows another one. */
    if (strcmp(ui->skin.name, base.skin_name) != 0) (void)mzt_ui_load_skin_name(ui, base.skin_name, NULL, 0U);
    ui->menu_compact_menu = base.compact_menu;
    ui->library_music_explorer = base.library_explorer_mode;
    /* A layout says where Files starts; it never leaves the folder that is open. */
    if (ui->files_freeroam != base.files_system_mode && ui->files_current_path[0] != '/') {
        char *old_path = ui->files_freeroam ? ui->files_freeroam_path : ui->files_lib_path;
        cat_copy(old_path, PATH_MAX, ui->files_current_path);
        ui->files_freeroam = base.files_system_mode;
        cat_copy(ui->files_current_path, sizeof(ui->files_current_path),
                 ui->files_freeroam ? ui->files_freeroam_path : ui->files_lib_path);
    }
    mzt_ui_set_notice(ui, "Reset layout to base");
    return true;
}

static int history_surface(const mzt_ui *ui) {
    if (ui->active_sheet != MZT_SHEET_NONE || ui->dlg.active != MZT_DLG_NONE || ui->diff_modal_open) return 0;
    mzt_modal_kind modal = ui->active_modal == MZT_MODAL_CONFIRM_FORGET
        ? ui->forget_return_modal : ui->active_modal;
    if (modal == MZT_MODAL_SCROBBLING) return 2;
    return modal == MZT_MODAL_NONE && ui->view == MZT_VIEW_HISTORY ? 1 : 0;
}

int mzt_ui_active_history_subtab(const mzt_ui *ui) {
    return history_surface(ui) == 2 ? ui->history_modal_subtab : ui->history_subtab;
}

mzt_history_pane *mzt_ui_active_history_pane(mzt_ui *ui) {
    int surface = history_surface(ui);
    return surface == 2 ? &ui->history_modal : (surface == 1 ? &ui->history_view : NULL);
}

double mzt_menu_reveal(double y, double top, double height, double viewport) {
    return fmax(0.0, fmin(top, fmax(y, top + height - (viewport - 8.0))));
}

void mzt_popup_scroll_reset(mzt_ui *ui, mzt_popup_scroll_id id) {
    mzt_popup_scroll *scroll = &ui->popup_scroll[id];
    mzt_smooth_cancel(&scroll->smooth);
    scroll->y = 0.0;
    scroll->max = 0.0;
}

const mzt_popup_rect *mzt_popup_scroll_viewport(const mzt_ui *ui, mzt_popup_scroll_id id) {
    const mzt_popup_scroll *scroll = &ui->popup_scroll[id];
    switch (id) {
    case MZT_POPUP_SCROLL_CONTEXT_SUB: {
        const mzt_ctx_submenu *sub = mzt_ctx_active_submenu_const(ui, NULL);
        return (sub != NULL && sub->rect.visible) ? &sub->rect : NULL;
    }
    case MZT_POPUP_SCROLL_CONTEXT:
        return ui->ctx_menu.open ? &ui->ctx_menu.rect : NULL;
    case MZT_POPUP_SCROLL_HISTORY_DEST:
        return ui->hist_dest_popover_open ? &ui->popup_hist_dest_rect : NULL;
    case MZT_POPUP_SCROLL_MENU:
        return ui->open_menu_idx >= 0 ? &ui->popup_menu_rect : NULL;
    case MZT_POPUP_SCROLL_COMPACT_MENU:
        return ui->compact_menu_open ? &ui->popup_compact_picker_rect : NULL;
    case MZT_POPUP_SCROLL_EXTENSIONS:
        return ui->ext_dropdown_open ? &ui->popup_ext_rect : NULL;
    case MZT_POPUP_SCROLL_EXT_ACCOUNT:
        return ui->ext_acct_popover_open ? &ui->popup_ext_acct_rect : NULL;
    case MZT_POPUP_SCROLL_EXT_DEST:
        return ui->ext_dest_overflow_open ? &ui->popup_ext_dest_overflow_rect : NULL;
    case MZT_POPUP_SCROLL_GROUP_BY:
        return ui->group_by_dropdown_open ? &ui->popup_group_by_rect : NULL;
    case MZT_POPUP_SCROLL_ALBUM_SORT:
        return ui->album_sort_dropdown_open ? &ui->popup_album_sort_rect : NULL;
    case MZT_POPUP_SCROLL_TRACK_COLUMNS:
        return ui->track_cols_popover_open ? &ui->popup_track_cols_rect : NULL;
    case MZT_POPUP_SCROLL_MODAL_LIST:
        return (int)ui->active_modal == scroll->owner ? &ui->popup_modal_scroll_rect : NULL;
    case MZT_POPUP_SCROLL_COUNT:
        break;
    }
    return NULL;
}

static uint64_t marquee_key(const mzt_ui *ui, mzt_label label, const char *text, uint32_t style) {
    const mzt_text_style font = mzt_style_info_for(ui, style);
    const char *id = label.occurrence ? label.occurrence : "";
    const uint64_t parts[] = {
        label.surface, label.field, label.serial, ui_fnv1a64_bytes(id, strlen(id)),
        ui_fnv1a64_bytes(text, strlen(text)), style, float_to_u32_bits(font.size),
        float_to_u32_bits(ui_sx(ui)), float_to_u32_bits(ui_sy(ui))
    };
    return ui_fnv1a64_bytes((const char *)parts, sizeof(parts));
}

/* Keep this frame's runs at the front. Unclaimed runs expire at frame end,
 * including removed rows, collapsed fields and labels that fit after resize. */
static ush_marquee_run *claim_marquee(mzt_marquees *m, uint64_t key) {
    if (m->seen >= sizeof(m->runs) / sizeof(m->runs[0])) return NULL;
    size_t i = m->seen;
    while (i < m->count && m->runs[i].content_id != key) ++i;
    ush_marquee_run run = i < m->count ? m->runs[i] : (ush_marquee_run){0};
    if (m->seen < m->count && i < sizeof(m->runs) / sizeof(m->runs[0])) {
        m->runs[i] = m->runs[m->seen];
        if (i == m->count) ++m->count;
    }
    m->runs[m->seen] = run;
    return &m->runs[m->seen++];
}

bool mzt_marquee_layout(mzt_ui *ui, mzt_label label, const gishur_box *box, const char *text,
                         uint32_t style, uint16_t *clip, gishur_box copies[2]) {
    mzt_marquees *m = &ui->marquees;
    if (ui->system_reduced_motion || !text || !*text || box->width <= 1 || box->height <= 1 ||
        ui->clip_count >= MAX_CLIPS || ui->cmd_count + 2 > MAX_COMMANDS) return false;

    bool hovered = false, focused = false, tapped = false;
    if (!label.automatic) {
        if ((!m->pointer && !m->focus.keyboard && !m->tapped && !m->tap_id) || mzt_has_any_overlay(ui)) return false;
        const gishur_box *target = label.target ? label.target : box;
        const float x = m->tapped ? m->touch_x : ui->mouse_x;
        const float y = m->tapped ? m->touch_y : ui->mouse_y;
        bool hit = mzt_point_in_box(x, y, target);
        if (hit && *clip) {
            const int32_t *p = &ui->clips[(*clip - 1U) * 4U];
            const float px = x * ui_sx(ui), py = y * ui_sy(ui);
            hit = px >= p[0] && px < p[0] + p[2] && py >= p[1] && py < p[1] + p[3];
        }
        hovered = hit && m->pointer;
        tapped = hit && m->tapped && mzt_point_in_box(x, y, box);
        focused = label.focused && !ui->player_focus && m->focus.keyboard && !mzt_ui_has_focused_text_input(ui);
        if (!hovered && !focused && !tapped && !m->tap_id) return false;
    }

    const uint64_t key = marquee_key(ui, label, text, style);
    if (!label.automatic && !hovered && !focused && !tapped && key != m->tap_id) return false;
    const float width = mzt_measure_text_w(ui, text, style);
    if (width <= box->width) return false;
    const uint16_t viewport = mzt_push_clip_intersect(ui, box, *clip);
    const int32_t *rect = &ui->clips[(viewport - 1U) * 4U];
    if (rect[2] <= 0 || rect[3] <= 0) return false;
    ush_marquee_run *run = claim_marquee(m, key);
    if (run == NULL) return false;
    ush_marquee_config cfg = ush_marquee_config_default();
    cfg.gap_px = fmaxf(24, mzt_measure_text_w(ui, "   ", style));
    if (label.automatic) {
        cfg.start_dwell_sec = 3;
        cfg.end_dwell_sec = 0;
        cfg.velocity_px_per_sec = 100.0f / 3.0f;
        cfg.max_laps = 0;
    } else {
        cfg.start_dwell_sec = 0.6;
        const float chars = fmaxf(1, (float)SDL_utf8strlen(text));
        cfg.velocity_px_per_sec = fmaxf(5.5f * width / chars, (width + cfg.gap_px) / 8);
        cfg.max_laps = 2;
    }
    ush_marquee_sample sample = ush_marquee_update(run, &(ush_marquee_input){
        .config = cfg, .automatic = label.automatic, .content_id = key, .visible_ns = m->now_ns,
        .content_w = width, .viewport_w = box->width, .hovered = hovered, .focused = focused, .tapped = tapped
    });
    if (!sample.active) {
        --m->seen;
        return false;
    }
    if (tapped) m->tap_id = key;
    if (sample.wake == USH_MARQUEE_FRAME) m->frame = true;
    if (sample.wake == USH_MARQUEE_REST) {
        const uint64_t deadline = m->now_ns + sample.wait_ns;
        if (!m->deadline_ns || deadline < m->deadline_ns) m->deadline_ns = deadline;
    }

    *clip = viewport;
    copies[0] = *box;
    copies[0].width = width + 2;
    copies[1] = copies[0];
    copies[0].x += sample.offset_x;
    copies[1].x += sample.wrap_x;
    return true;
}

uint64_t mzt_visible_ns(const mzt_ui *ui) {
    const ush_host *host = mzt_renderer_host(ui->renderer_mut);
    return host != NULL ? ush_host_visible_clock_ns(host) : SDL_GetTicksNS();
}

int mzt_marquee_wait_ms(const mzt_ui *ui, int limit_ms) {
    const uint64_t deadline = ui->marquees.deadline_ns;
    if (!deadline) return limit_ms;
    const uint64_t now = mzt_visible_ns(ui);
    if (now >= deadline) return 0;
    const uint64_t remaining = (deadline - now + 999999U) / 1000000U;
    return remaining < (uint64_t)limit_ms ? (int)remaining : limit_ms;
}

int mzt_skel_wait_ms(const mzt_ui *ui, int limit_ms) {
    if (ui == NULL || ui->skel_deadline_ns == 0ULL) return limit_ms;
    const uint64_t now = mzt_visible_ns(ui);
    if (now >= ui->skel_deadline_ns) return 0;
    const uint64_t remaining = (ui->skel_deadline_ns - now + 999999ULL) / 1000000ULL;
    return remaining < (uint64_t)limit_ms ? (int)remaining : limit_ms;
}

void mzt_ui_set_window_focused(mzt_ui *ui, bool focused) {
    if (ui == NULL) return;
    ui->window_focused = focused;
    if (!focused) mzt_prefetch_cancel_hover(ui);
}

int mzt_prefetch_wait_ms(const mzt_ui *ui, int limit_ms) {
    if (ui == NULL) return limit_ms;
    const uint64_t now = mzt_visible_ns(ui);
    const uint64_t d1 = ui->prefetch.deadline_ns;
    const uint64_t d2 = ui->prefetch_expire_deadline_ns;
    uint64_t deadline = 0ULL;
    if (d1 && d2) deadline = d1 < d2 ? d1 : d2;
    else deadline = d1 ? d1 : d2;
    if (deadline == 0ULL) return limit_ms;
    if (now >= deadline) return 0;
    const uint64_t remaining = (deadline - now + 999999ULL) / 1000000ULL;
    return remaining < (uint64_t)limit_ms ? (int)remaining : limit_ms;
}

static bool prefetch_same_target(mzt_prefetch_kind ak, int64_t aid, const char *acore,
                                 mzt_prefetch_kind bk, int64_t bid, const char *bcore) {
    if (ak != bk) return false;
    if (ak != MZT_PREFETCH_SIDEBAR_PLAYLIST) return true;
    const bool ac = acore != NULL && acore[0] != '\0';
    const bool bc = bcore != NULL && bcore[0] != '\0';
    if (ac || bc) return ac && bc && strcmp(acore, bcore) == 0;
    return aid > 0 && aid == bid;
}

static bool prefetch_gates_blocked(const mzt_ui *ui, const mzt_ipc_state *st,
                                   double now_ms, bool allow_tab_press) {
    if (ui == NULL || st == NULL) return true;
    if (st->conn != MZT_CONN_CONNECTED || !st->hello_done || st->protocol_version < 2) return true;
    if (!ui->window_focused) return true;
    if (mzt_has_any_overlay(ui)) return true;
    if (ui->row_drag_armed || ui->row_drag_active ||
        ui->rs_queue_drag_row >= 0 || ui->rs_queue_drag_active ||
        ui->drag_col_handle >= 0 || ui->drag_col_reorder_active ||
        (!allow_tab_press && ui->drag_tab_active) ||
        ui->drag_splitter != MZT_SPLIT_NONE ||
        ui->seek_dragging ||
        ui->list_sb.dragging || ui->facet_sb.dragging || ui->album_sb.dragging ||
        ui->rs_queue_sb.dragging || ui->pl_sb_sb.dragging || ui->ext_sb.dragging ||
        ui->history_view.tabs[0].sb.dragging || ui->history_view.tabs[1].sb.dragging ||
        ui->history_view.thresh_drag_active) {
        return true;
    }
    if (ush_scroll_is_active(ui->list_smooth.core) ||
        ush_scroll_is_active(ui->facet_smooth.core) ||
        ush_scroll_is_active(ui->album_smooth.core) ||
        ush_scroll_is_active(ui->rs_queue_smooth.core) ||
        ush_scroll_is_active(ui->pl_sb_smooth.core) ||
        ush_scroll_is_active(ui->ext_smooth.core) ||
        ush_scroll_is_active(ui->history_view.tabs[0].smooth.core) ||
        ush_scroll_is_active(ui->history_view.tabs[1].smooth.core)) {
        return true;
    }
    if (ui->last_wheel_ms > 0.0 && (now_ms - ui->last_wheel_ms) < 200.0) {
        return true;
    }
    return false;
}

static bool prefetch_target_is_active_view(const mzt_ui *ui, const mzt_ipc_state *st,
                                           mzt_prefetch_kind kind, int64_t id, const char *core_id) {
    if (ui == NULL) return true;
    switch (kind) {
    case MZT_PREFETCH_NAV_PLAYLISTS:
        return ui->view == MZT_VIEW_PLAYLISTS;
    case MZT_PREFETCH_NAV_HISTORY:
        return ui->view == MZT_VIEW_HISTORY || ui->active_modal == MZT_MODAL_SCROBBLING;
    case MZT_PREFETCH_NAV_FILES:
        return ui->view == MZT_VIEW_FILES;
    case MZT_PREFETCH_NAV_EXTENSIONS:
        return ui->view == MZT_VIEW_EXTENSIONS;
    case MZT_PREFETCH_SIDEBAR_PLAYLIST:
        if (ui->view != MZT_VIEW_PLAYLISTS || ui->selected_is_snapshot || ui->observed.id[0] != '\0') return false;
        if (st != NULL && ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            const mzt_playlist_info *cur = &st->playlists[ui->selected_playlist];
            if (core_id && core_id[0]) return strcmp(cur->core_id, core_id) == 0;
            return id > 0 && cur->core_id[0] == '\0' && cur->id == id;
        }
        return false;
    default:
        return true;
    }
}

void mzt_prefetch_cancel_hover(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->prefetch.target_kind = MZT_PREFETCH_NONE;
    ui->prefetch.target_id = 0;
    ui->prefetch.target_core_id[0] = '\0';
    ui->prefetch.since_ms = 0.0;
    ui->prefetch.deadline_ns = 0ULL;
    ui->prefetch.queued_kind = MZT_PREFETCH_NONE;
    ui->prefetch.queued_id = 0;
    ui->prefetch.queued_core_id[0] = '\0';
}

void mzt_prefetch_update_hover(mzt_ui *ui, const mzt_ipc_state *st, float mx, float my, double now_ms) {
    if (ui == NULL) return;
    if (!ui->has_gframe || prefetch_gates_blocked(ui, st, now_ms, false)) {
        mzt_prefetch_cancel_hover(ui);
        return;
    }
    mzt_prefetch_kind kind = MZT_PREFETCH_NONE;
    int64_t tid = 0;
    char tcore[128] = "";

    /* 1. Top navigation tabs (80 ms delay). Library, Queue, Search do not hover-prefetch. */
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        mzt_view v = ui->layout.tab_order[i];
        if ((unsigned)v >= MZT_NAV_TAB_COUNT || !ui->layout.tab_visible[v]) continue;
        gishur_box tb = {0};
        if (mzt_find_box_ui(ui, &ui->last_gframe, (uint64_t)(ID_NAV_TAB_BASE + (int)v), &tb) &&
            mzt_point_in_box(mx, my, &tb)) {
            if (v == MZT_VIEW_PLAYLISTS) kind = MZT_PREFETCH_NAV_PLAYLISTS;
            else if (v == MZT_VIEW_HISTORY) kind = MZT_PREFETCH_NAV_HISTORY;
            else if (v == MZT_VIEW_FILES) kind = MZT_PREFETCH_NAV_FILES;
            else if (v == MZT_VIEW_EXTENSIONS) kind = MZT_PREFETCH_NAV_EXTENSIONS;
            break;
        }
    }

    /* 2. Playlists sidebar rows (120 ms delay). */
    if (kind == MZT_PREFETCH_NONE && ui->view == MZT_VIEW_PLAYLISTS) {
        gishur_box pl_vp = {0};
        if (mzt_find_box_ui(ui, &ui->last_gframe, ID_PL_SB_VIEWPORT, &pl_vp) &&
            mzt_point_in_box(mx, my, &pl_vp)) {
            for (int slot = 0; slot < ui->vis_pl_sb_count; ++slot) {
                int eidx = ui->vis_pl_sb_indices[slot];
                if (eidx < 0 || eidx >= ui->pl_sb_count) continue;
                const mzt_pl_sb_entry *ent = &ui->pl_sb_entries[eidx];
                if (ent->kind != MZT_PL_SB_PLAYLIST) continue;
                gishur_box rb = {0};
                if (mzt_find_box_ui(ui, &ui->last_gframe, (uint64_t)(ID_PL_SB_ROW_BASE + slot), &rb) &&
                    mzt_point_in_box(mx, my, &rb)) {
                    kind = MZT_PREFETCH_SIDEBAR_PLAYLIST;
                    tid = ent->playlist_id;
                    cat_copy(tcore, sizeof(tcore), ent->key);
                    break;
                }
            }
        }
    }

    if (kind == MZT_PREFETCH_NONE || prefetch_target_is_active_view(ui, st, kind, tid, tcore)) {
        mzt_prefetch_cancel_hover(ui);
        return;
    }

    /* Movement within the same target does NOT restart the debounce timer. */
    if (prefetch_same_target(ui->prefetch.target_kind, ui->prefetch.target_id, ui->prefetch.target_core_id,
                             kind, tid, tcore)) {
        return;
    }

    ui->prefetch.target_kind = kind;
    ui->prefetch.target_id = tid;
    cat_copy(ui->prefetch.target_core_id, sizeof(ui->prefetch.target_core_id), tcore);
    ui->prefetch.since_ms = now_ms;
    double delay_ms = (kind == MZT_PREFETCH_SIDEBAR_PLAYLIST) ? 120.0 : 80.0;
    uint64_t vis_ns = mzt_visible_ns(ui);
    ui->prefetch.deadline_ns = vis_ns + (uint64_t)llround(delay_ms * 1000000.0);
    /* Leaving previous target drops any waiting queued target. */
    ui->prefetch.queued_kind = MZT_PREFETCH_NONE;
    ui->prefetch.queued_id = 0;
    ui->prefetch.queued_core_id[0] = '\0';
}

/* Files browses absolute folders. A path that is not one starts at the first
 * library root, or at home when there is none. False while the roots are unknown. */
static bool files_resolve_folder(mzt_ui *ui, const mzt_ipc_state *st) {
    char *path = ui->files_current_path;
    if (path[0] != '/') {
        const char *start = NULL;
        const char *home = st->files_home_dir[0] == '/' ? st->files_home_dir : NULL;
        if (ui->files_freeroam && home != NULL) {
            start = home;
        } else if (st->files_root_count > 0U) {
            start = st->files_roots[0];
        } else if (st->files_roots_loaded || st->read_failures[MZT_READ_SCOPE_FILES_ROOTS].failed_request != 0ULL) {
            start = home != NULL ? home : getenv("HOME");
        } else {
            return false;
        }
        cat_copy(path, sizeof(ui->files_current_path), start != NULL && start[0] == '/' ? start : "/");
    }
    mzt_files_path_clean(path);
    ui->files_freeroam = true;
    return true;
}

static void files_forget_rows(mzt_ui *ui) {
    if (ui->view == MZT_VIEW_FILES) {
        mzt_sel_clear(ui);
        mzt_ctx_menu_close(ui);
    }
    mzt_files_hits_reset(ui);
    ui->files_entry_count = 0;
    ui->files_rendered_revision = 0U;
    ui->files_loaded_dir[0] = '\0';
    ui->live_files_roots_requested = false;
    ui->live_files_list_requested = false;
}

/* A folder nobody has read yet, or one whose details may have changed. */
static bool files_needs_prefetch(const mzt_ipc *ipc, const char *directory, bool show_unsupported) {
    if (mzt_ipc_files_reading(ipc, directory, show_unsupported)) return false;
    const mzt_files_listing *held = mzt_ipc_files_cached(ipc, directory, show_unsupported);
    return held == NULL || held->checked_at_ms <= 0.0;
}

/* Reads the folders one step away, so opening them needs no wait. */
static void files_prefetch_neighbours(mzt_ui *ui, mzt_ipc *ipc, double now_ms) {
    const char *current = ui->files_current_path;
    const bool show = ui->files_show_unsupported;
    const char *slash = strrchr(current, '/');
    if (slash != NULL && slash[1] != '\0') {
        char parent[PATH_MAX];
        size_t len = slash == current ? 1U : (size_t)(slash - current);
        memcpy(parent, current, len);
        parent[len] = '\0';
        if (files_needs_prefetch(ipc, parent, show)) mzt_ipc_files_want(ipc, parent, show, false, now_ms);
    }
    int row = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    if (row < 0 || row >= ui->files_entry_count || strcmp(ui->files_loaded_dir, current) != 0) return;
    const mzt_file_entry *entry = &ui->files_entries[row];
    if (entry->is_dir && entry->full_path[0] == '/' && files_needs_prefetch(ipc, entry->full_path, show))
        mzt_ipc_files_want(ipc, entry->full_path, show, false, now_ms);
}

static bool prefetch_is_inflight_now(const mzt_ui *ui, const mzt_ipc *ipc, mzt_prefetch_kind kind) {
    if (ipc == NULL) return false;
    switch (kind) {
    case MZT_PREFETCH_NAV_PLAYLISTS:
        return mzt_ipc_playlists_list_inflight(ipc) || mzt_ipc_playlist_prefetch_inflight(ipc, NULL, NULL, 0U);
    case MZT_PREFETCH_SIDEBAR_PLAYLIST:
        return mzt_ipc_playlist_prefetch_inflight(ipc, NULL, NULL, 0U);
    case MZT_PREFETCH_NAV_HISTORY:
        return mzt_ipc_history_prefetch_inflight(ipc);
    case MZT_PREFETCH_NAV_FILES:
        return mzt_ipc_files_reading(ipc, ui->files_current_path, ui->files_show_unsupported);
    case MZT_PREFETCH_NAV_EXTENSIONS:
        return mzt_ipc_ext_status_inflight(ipc);
    default:
        return false;
    }
}

static bool prefetch_dispatch_now(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                  mzt_prefetch_kind kind, int64_t id, const char *core_id,
                                  double now_ms) {
    if (ui == NULL || ipc == NULL || st == NULL) return false;
    if (prefetch_target_is_active_view(ui, st, kind, id, core_id)) return false;

    switch (kind) {
    case MZT_PREFETCH_NAV_PLAYLISTS: {
        bool sent = false;
        if ((!st->playlists_loaded || ui->live_seen_playlists_rev != st->playlists_push_rev) &&
            !mzt_ipc_playlists_list_inflight(ipc)) {
            ui->live_playlists_requested = true;
            ui->live_seen_playlists_rev = st->playlists_push_rev;
            sent = mzt_ipc_fetch_playlists(ipc);
        }
        mzt_ui_resolve_playlist_selection(ui, st);
        if (st->playlists_loaded && !ui->selected_is_snapshot && ui->observed.id[0] == '\0' &&
            ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            const mzt_playlist_info *pl = &st->playlists[ui->selected_playlist];
            int64_t inf_id = 0;
            char inf_core[128] = "";
            bool inf_same = mzt_ipc_playlist_prefetch_inflight(ipc, &inf_id, inf_core, sizeof(inf_core)) &&
                            prefetch_same_target(MZT_PREFETCH_SIDEBAR_PLAYLIST, inf_id, inf_core,
                                                 MZT_PREFETCH_SIDEBAR_PLAYLIST, pl->id, pl->core_id);
            if (!inf_same &&
                mzt_ipc_playlist_cache_status(ipc, pl->id, pl->core_id) != MZT_PL_CACHE_CURRENT) {
                if (mzt_ipc_prefetch_playlist_tracks(ipc, pl->id, pl->core_id)) {
                    sent = true;
                }
            }
        }
        return sent;
    }
    case MZT_PREFETCH_SIDEBAR_PLAYLIST: {
        if (mzt_ipc_playlist_prefetch_adopted(ipc)) return false;
        if (mzt_ipc_playlist_cache_status(ipc, id, core_id) == MZT_PL_CACHE_CURRENT) {
            return false;
        }
        int64_t inf_id = 0;
        char inf_core[128] = "";
        if (mzt_ipc_playlist_prefetch_inflight(ipc, &inf_id, inf_core, sizeof(inf_core)) &&
            prefetch_same_target(MZT_PREFETCH_SIDEBAR_PLAYLIST, inf_id, inf_core,
                                 MZT_PREFETCH_SIDEBAR_PLAYLIST, id, core_id)) {
            return false;
        }
        return mzt_ipc_prefetch_playlist_tracks(ipc, id, core_id);
    }
    case MZT_PREFETCH_NAV_HISTORY: {
        /* Trap #3 guard: never prefetch History while viewing History or Scrobbling modal. */
        if (ui->view == MZT_VIEW_HISTORY || ui->active_modal == MZT_MODAL_SCROBBLING) return false;
        const mzt_history_pane *pane = &ui->history_view;
        const char (*dests)[96] = (const char (*)[96])pane->destinations;
        size_t dcnt = (size_t)pane->destination_count;
        if (mzt_ipc_history_prefetch_current(ipc, dests, dcnt, now_ms)) return false;
        if (mzt_ipc_history_prefetch_inflight(ipc)) return false;
        return mzt_ipc_prefetch_history(ipc, 200, dests, dcnt, now_ms);
    }
    case MZT_PREFETCH_NAV_FILES: {
        bool sent = false;
        if (!st->files_roots_loaded && !ui->live_files_roots_requested &&
            !mzt_ipc_files_roots_inflight(ipc)) {
            ui->live_files_roots_requested = mzt_ipc_fetch_files_roots(ipc);
            sent = ui->live_files_roots_requested;
        }
        if (files_resolve_folder(ui, st) &&
            !mzt_ipc_files_reading(ipc, ui->files_current_path, ui->files_show_unsupported)) {
            mzt_ipc_files_want(ipc, ui->files_current_path, ui->files_show_unsupported, false, now_ms);
            if (mzt_ipc_files_reading(ipc, ui->files_current_path, ui->files_show_unsupported)) sent = true;
        }
        return sent;
    }
    case MZT_PREFETCH_NAV_EXTENSIONS: {
        /* Status list + saved disk view ONLY. Never open live extension routes on hover. */
        bool sent = false;
        if (!st->extensions_loaded || ui->live_seen_ext_rev != st->extensions_push_rev) {
            ui->live_ext_list_requested = true;
            ui->live_seen_ext_rev = st->extensions_push_rev;
            sent = mzt_ipc_fetch_extensions_status(ipc);
        }
        if (st->extensions_loaded && !st->ext_route_open && !st->ext_loading &&
            st->ext_item_count == 0U && !st->ext_has_detail_root) {
            const mzt_ext_info *pick = mzt_pick_browsable_ext(st);
            if (pick != NULL && pick->id[0] != '\0') {
                char conn_id[96] = "";
                int64_t conn_gen = 0;
                if (mzt_ext_active_account_info(st, pick, conn_id, sizeof(conn_id), &conn_gen,
                                                NULL, 0U, NULL, 0U, NULL, 0U, NULL, 0U) &&
                    conn_id[0] != '\0' && conn_gen > 0) {
                    const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest : "home";
                    (void)mzt_ipc_prefetch_ext_saved_view(ipc, &ui->paths, pick->id, conn_id,
                                                          (uint64_t)conn_gen, dst);
                }
            }
        }
        return sent;
    }
    default:
        return false;
    }
}

static void prefetch_dispatch_or_queue(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                       mzt_prefetch_kind kind, int64_t id, const char *core_id,
                                       double now_ms) {
    if (ui == NULL || ipc == NULL || st == NULL || kind == MZT_PREFETCH_NONE) return;
    if (prefetch_target_is_active_view(ui, st, kind, id, core_id)) return;
    if (ui->prefetch.inflight_kind != MZT_PREFETCH_NONE &&
        !prefetch_is_inflight_now(ui, ipc, ui->prefetch.inflight_kind)) {
        ui->prefetch.inflight_kind = MZT_PREFETCH_NONE;
        ui->prefetch.inflight_id = 0;
        ui->prefetch.inflight_core_id[0] = '\0';
    }
    if (ui->prefetch.inflight_kind == MZT_PREFETCH_NONE) {
        int64_t inf_id = 0;
        char inf_core[128] = "";
        bool pl_busy = mzt_ipc_playlist_prefetch_adopted(ipc) ||
                       ((kind == MZT_PREFETCH_SIDEBAR_PLAYLIST || kind == MZT_PREFETCH_NAV_PLAYLISTS) &&
                        mzt_ipc_playlist_prefetch_inflight(ipc, NULL, NULL, 0U));
        if (pl_busy && mzt_ipc_playlist_prefetch_inflight(ipc, &inf_id, inf_core, sizeof(inf_core))) {
            /* Treat an active adopted (or colliding playlist) prefetch as busy so hover queues behind it. */
            ui->prefetch.inflight_kind = MZT_PREFETCH_SIDEBAR_PLAYLIST;
            ui->prefetch.inflight_id = inf_id;
            cat_copy(ui->prefetch.inflight_core_id, sizeof(ui->prefetch.inflight_core_id), inf_core);
        }
    }
    if (ui->prefetch.inflight_kind != MZT_PREFETCH_NONE) {
        if (prefetch_same_target(ui->prefetch.inflight_kind, ui->prefetch.inflight_id,
                                 ui->prefetch.inflight_core_id, kind, id, core_id)) {
            return;
        }
        /* Keep at most one in-flight request and only the latest waiting target. */
        ui->prefetch.queued_kind = kind;
        ui->prefetch.queued_id = id;
        cat_copy(ui->prefetch.queued_core_id, sizeof(ui->prefetch.queued_core_id), core_id);
        return;
    }
    if (prefetch_dispatch_now(ui, ipc, st, kind, id, core_id, now_ms)) {
        ui->prefetch.inflight_kind = kind;
        ui->prefetch.inflight_id = id;
        cat_copy(ui->prefetch.inflight_core_id, sizeof(ui->prefetch.inflight_core_id), core_id);
    }
}

void mzt_prefetch_head_start(mzt_ui *ui, mzt_ipc *ipc, mzt_prefetch_kind kind,
                             int64_t id, const char *core_id, double now_ms) {
    if (ui == NULL || ipc == NULL || kind == MZT_PREFETCH_NONE) return;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (prefetch_gates_blocked(ui, st, now_ms, true)) return;
    ui->prefetch.deadline_ns = 0ULL;
    ui->prefetch.target_kind = kind;
    ui->prefetch.target_id = id;
    cat_copy(ui->prefetch.target_core_id, sizeof(ui->prefetch.target_core_id), core_id);
    prefetch_dispatch_or_queue(ui, ipc, st, kind, id, core_id, now_ms);
}

static void prefetch_sync(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, double now_ms) {
    if (ui == NULL || ipc == NULL || st == NULL) return;
    double next_exp_ms = 0.0;
    (void)mzt_ipc_prefetch_expire(ipc, now_ms, &next_exp_ms);
    if (next_exp_ms > 0.0) {
        uint64_t vis_ns = mzt_visible_ns(ui);
        ui->prefetch_expire_deadline_ns = vis_ns + (uint64_t)llround(next_exp_ms * 1000000.0);
    } else {
        ui->prefetch_expire_deadline_ns = 0ULL;
    }

    if (ui->prefetch.inflight_kind != MZT_PREFETCH_NONE &&
        !prefetch_is_inflight_now(ui, ipc, ui->prefetch.inflight_kind)) {
        ui->prefetch.inflight_kind = MZT_PREFETCH_NONE;
        ui->prefetch.inflight_id = 0;
        ui->prefetch.inflight_core_id[0] = '\0';
        if (ui->prefetch.queued_kind != MZT_PREFETCH_NONE &&
            !prefetch_gates_blocked(ui, st, now_ms, false)) {
            mzt_prefetch_kind qk = ui->prefetch.queued_kind;
            int64_t qid = ui->prefetch.queued_id;
            char qcore[128];
            cat_copy(qcore, sizeof(qcore), ui->prefetch.queued_core_id);
            ui->prefetch.queued_kind = MZT_PREFETCH_NONE;
            ui->prefetch.queued_id = 0;
            ui->prefetch.queued_core_id[0] = '\0';
            prefetch_dispatch_or_queue(ui, ipc, st, qk, qid, qcore, now_ms);
        }
    }

    if (ui->prefetch.target_kind != MZT_PREFETCH_NONE && ui->prefetch.deadline_ns != 0ULL) {
        if (prefetch_gates_blocked(ui, st, now_ms, false)) {
            mzt_prefetch_cancel_hover(ui);
            return;
        }
        uint64_t vis_ns = mzt_visible_ns(ui);
        if (vis_ns >= ui->prefetch.deadline_ns) {
            ui->prefetch.deadline_ns = 0ULL;
            prefetch_dispatch_or_queue(ui, ipc, st, ui->prefetch.target_kind,
                                       ui->prefetch.target_id, ui->prefetch.target_core_id, now_ms);
        }
    }
}

uint8_t mzt_skel_bar_alpha(bool is_dark, bool frozen, double t_ms, float x, float y, float fade) {
    if (fade <= 0.0f) return 0U;
    if (fade > 1.0f) fade = 1.0f;
    const double rest = is_dark ? 20.0 : 18.0;
    const double peak = is_dark ? 34.0 : 30.0;
    double alpha = rest;
    if (!frozen) {
        const double two_pi = 6.28318530717958647692;
        double phase = t_ms / 1800.0 - ((double)x + 0.35 * (double)y) / 1400.0;
        alpha = rest + (peak - rest) * (0.5 - 0.5 * cos(two_pi * phase));
    }
    long a = lround(alpha * (double)fade);
    if (a < 0L) a = 0L;
    if (a > 255L) a = 255L;
    return (uint8_t)a;
}

void mzt_skel_schedule_deadline_ms(mzt_ui *ui, double delay_ms) {
    if (ui == NULL) return;
    if (delay_ms < 1.0) delay_ms = 1.0;
    uint64_t now_ns = ui->marquees.now_ns ? ui->marquees.now_ns : mzt_visible_ns(ui);
    uint64_t target = now_ns + (uint64_t)llround(delay_ms * 1000000.0);
    if (ui->skel_deadline_ns == 0ULL || target < ui->skel_deadline_ns) {
        ui->skel_deadline_ns = target;
    }
}

float mzt_skel_local_fade(mzt_ui *ui, uint64_t wait_key) {
    if (ui == NULL || wait_key == 0ULL) return 0.0f;
    double now_ms = ui->skel_now_ms > 0.0 ? ui->skel_now_ms : ui->frame_now_ms;
    int slot = -1;
    for (int i = 0; i < 4; ++i) {
        if (ui->skel_local_waits[i].key == wait_key) {
            slot = i;
            break;
        }
        if (slot < 0 && ui->skel_local_waits[i].key == 0ULL) {
            slot = i;
        }
    }
    if (slot < 0) slot = 0;
    if (ui->skel_local_waits[slot].key != wait_key) {
        ui->skel_local_waits[slot].key = wait_key;
        ui->skel_local_waits[slot].since_ms = now_ms;
    }
    ui->skel_local_waits[slot].seen = true;
    double elapsed = now_ms - ui->skel_local_waits[slot].since_ms;
    if (elapsed < 0.0) elapsed = 0.0;
    if (elapsed < 100.0) {
        mzt_skel_schedule_deadline_ms(ui, 100.0 - elapsed);
        return 0.0f;
    }
    if (ui->system_reduced_motion) return 1.0f;
    if (elapsed < 220.0) {
        double rem_fade = 220.0 - elapsed;
        mzt_skel_schedule_deadline_ms(ui, rem_fade < 50.0 ? rem_fade : 50.0);
        return (float)((elapsed - 100.0) / 120.0);
    }
    return 1.0f;
}

void mzt_skel_end_frame(mzt_ui *ui, const mzt_ipc_state *ipc) {
    if (ui == NULL) return;
    for (int i = 0; i < 4; ++i) {
        if (!ui->skel_local_waits[i].seen) {
            ui->skel_local_waits[i].key = 0ULL;
            ui->skel_local_waits[i].since_ms = 0.0;
        }
    }
    double now_ms = ui->skel_now_ms > 0.0 ? ui->skel_now_ms : ui->frame_now_ms;
    if (!ui->skel_drawn_this_frame) {
        ui->skel_since_ms = 0.0;
    } else {
        double elapsed_ms = (ui->skel_since_ms > 0.0 && now_ms > ui->skel_since_ms)
            ? (now_ms - ui->skel_since_ms) : 0.0;
        bool frozen = ui->system_reduced_motion || elapsed_ms >= 10000.0;
        if (!frozen) {
            double rem = 10000.0 - elapsed_ms;
            double step = (rem > 0.0 && rem < 50.0) ? rem : 50.0;
            mzt_skel_schedule_deadline_ms(ui, step);
        }
    }
    double radio_since = 0.0;
    if (mzt_ui_radio_start_is_pending(ui, ipc, &radio_since) && radio_since > 0.0) {
        double rel = now_ms - radio_since;
        if (rel < 5000.0) {
            mzt_skel_schedule_deadline_ms(ui, 5000.0 - rel);
        }
    }
}

static double art_active_scroll_y(mzt_ui *ui, double *out_vp_h) {
    double vp_h = 600.0;
    double y = 0.0;
    if (ui->view == MZT_VIEW_LIBRARY && ui->vis_album_count > 0) {
        y = ui->album_scroll_y;
        if (ui->last_album_pane_box.height > 80.0f) vp_h = (double)ui->last_album_pane_box.height;
    } else if (ui->view == MZT_VIEW_EXTENSIONS) {
        y = ui->ext_scroll_y;
        if (ui->last_list_viewport_h > 80.0f) vp_h = (double)ui->last_list_viewport_h;
    } else {
        double *ref = mzt_table_scroll_ref(ui);
        if (ref != NULL) y = *ref;
        if (ui->last_list_viewport_h > 80.0f) vp_h = (double)ui->last_list_viewport_h;
    }
    if (out_vp_h != NULL) *out_vp_h = vp_h;
    return y;
}

void mzt_ui_note_scroll_input(mzt_ui *ui, double dir, double now_ms) {
    if (ui == NULL) return;
    ui->art_scroll_last_move_ms = now_ms;
    ui->art_scroll_force_idle = false;
    if (dir > 0.0) ui->art_scroll_dir = 1.0;
    else if (dir < 0.0) ui->art_scroll_dir = -1.0;
}

void mzt_ui_note_scroll_settled(mzt_ui *ui, double now_ms) {
    if (ui == NULL) return;
    (void)now_ms;
    ui->art_scroll_force_idle = true;
    ui->art_scroll_velocity_vps = 0.0;
    ui->art_sync_dirty = true;
}

static void art_scroll_sample(mzt_ui *ui, double now_ms) {
    if (ui == NULL) return;
    double vp_h = 600.0;
    double cur_y = art_active_scroll_y(ui, &vp_h);
    if (ui->art_scroll_sample_ms <= 0.0 || ui->art_scroll_last_view != (int)ui->view) {
        ui->art_scroll_last_view = (int)ui->view;
        ui->art_scroll_last_y = cur_y;
        ui->art_scroll_sample_ms = now_ms;
        ui->art_scroll_velocity_vps = 0.0;
        if (ui->art_scroll_dir == 0.0) ui->art_scroll_dir = 1.0;
        return;
    }
    double dy = cur_y - ui->art_scroll_last_y;
    double dt_ms = now_ms - ui->art_scroll_sample_ms;
    if (fabs(dy) > 0.5) {
        double dt_s = fmax(dt_ms / 1000.0, 0.008);
        double inst_vps = (dy / fmax(vp_h, 200.0)) / dt_s;
        if (dt_s < 0.15) {
            ui->art_scroll_velocity_vps = ui->art_scroll_velocity_vps * 0.55 + inst_vps * 0.45;
        } else {
            ui->art_scroll_velocity_vps = inst_vps;
        }
        ui->art_scroll_dir = dy > 0.0 ? 1.0 : -1.0;
        ui->art_scroll_last_move_ms = now_ms;
        ui->art_scroll_force_idle = false;
        ui->art_scroll_last_y = cur_y;
        ui->art_scroll_sample_ms = now_ms;
    } else if (dt_ms >= 32.0) {
        if (ui->art_scroll_force_idle || (now_ms - ui->art_scroll_last_move_ms) > 80.0) {
            ui->art_scroll_velocity_vps = 0.0;
        } else {
            ui->art_scroll_velocity_vps *= 0.5;
        }
        ui->art_scroll_sample_ms = now_ms;
    }
}

static int art_scroll_idle_ms(const mzt_ui *ui, double now_ms) {
    if (ui == NULL) return 500;
    if (ui->art_scroll_force_idle) return 500;
    bool dragging = ui->album_sb.dragging || ui->list_sb.dragging ||
                    ui->ext_sb.dragging || ui->rs_queue_sb.dragging;
    if (dragging) return 0;
    bool smooth_moving = ush_scroll_is_active(ui->album_smooth.core) ||
                         ush_scroll_is_active(ui->list_smooth.core) ||
                         ush_scroll_is_active(ui->ext_smooth.core) ||
                         ush_scroll_is_active(ui->rs_queue_smooth.core);
    if (smooth_moving && fabs(ui->art_scroll_velocity_vps) > 0.15) return 0;
    if (ui->art_scroll_last_move_ms <= 0.0) return 500;
    double elapsed = now_ms - ui->art_scroll_last_move_ms;
    if (elapsed < 16.0) return 0;
    if (elapsed > 60000.0) elapsed = 60000.0;
    return (int)elapsed;
}

bool mzt_ui_tick(mzt_ui *ui, double now_ms) {
    if (ui == NULL) return false;
    uint64_t vis_ns = mzt_visible_ns(ui);
    bool dirty = (ui->marquees.deadline_ns && vis_ns >= ui->marquees.deadline_ns) ||
                 (ui->skel_deadline_ns && vis_ns >= ui->skel_deadline_ns) ||
                 (ui->prefetch.deadline_ns && vis_ns >= ui->prefetch.deadline_ns) ||
                 (ui->prefetch_expire_deadline_ns && vis_ns >= ui->prefetch_expire_deadline_ns);
    double *list_ref = mzt_table_scroll_ref(ui);
    mzt_history_pane *history = mzt_ui_active_history_pane(ui);
    if (history != NULL &&
        (ui->active_modal == MZT_MODAL_SCROBBLING ? !ui->hist_dest_popover_open : !mzt_has_any_overlay(ui))) {
        mzt_history_scroll *scroll = &history->tabs[mzt_ui_active_history_subtab(ui)];
        if (mzt_smooth_tick(&scroll->smooth, &scroll->y, scroll->max, now_ms)) dirty = true;
    }
    if (!mzt_has_any_overlay(ui)) {
        if (mzt_smooth_tick(&ui->list_smooth, list_ref, ui->last_list_max_scroll, now_ms)) dirty = true;
        if (mzt_smooth_tick(&ui->facet_smooth, &ui->facet_scroll_y, ui->last_facet_max_scroll, now_ms)) dirty = true;
        if (mzt_smooth_tick(&ui->album_smooth, &ui->album_scroll_y, ui->last_album_max_scroll, now_ms)) dirty = true;
        if (mzt_smooth_tick(&ui->rs_queue_smooth, &ui->rs_queue_scroll_y, ui->last_rs_queue_max_scroll, now_ms)) dirty = true;
        if (mzt_rs_queue_drag_tick(ui, now_ms)) dirty = true;
        if (mzt_smooth_tick(&ui->pl_sb_smooth, &ui->playlist_sidebar_scroll_y, ui->last_playlist_sidebar_max_scroll, now_ms)) dirty = true;
        if (mzt_smooth_tick(&ui->ext_smooth, &ui->ext_scroll_y, ui->last_ext_max_scroll, now_ms)) dirty = true;
    }
    if (ui->active_sheet == MZT_SHEET_AUTH) {
        if (mzt_smooth_tick(&ui->ext_mgr_list_smooth, &ui->ext_mgr_list_scroll_y,
                            ui->ext_mgr_list_max_scroll, now_ms)) dirty = true;
        if (mzt_smooth_tick(&ui->ext_mgr_detail_smooth, &ui->ext_mgr_detail_scroll_y,
                            ui->ext_mgr_detail_max_scroll, now_ms)) dirty = true;
        if (mzt_smooth_tick(&ui->ext_mgr_prefs_smooth, &ui->ext_mgr_prefs_scroll_y,
                            ui->ext_mgr_prefs_max_scroll, now_ms)) dirty = true;
    }
    if (ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST &&
        mzt_smooth_tick(&ui->add_pl_smooth, &ui->add_pl_scroll_y, ui->add_pl_max_scroll, now_ms)) dirty = true;
    if ((ui->active_modal == MZT_MODAL_QUEUE_DIFF || ui->diff_modal_open) &&
        mzt_smooth_tick(&ui->diff_modal_smooth, &ui->diff_modal_scroll_y, ui->diff_modal_max_scroll, now_ms)) dirty = true;
    if (ui->files_root_dropdown_open &&
        mzt_smooth_tick(&ui->files_root_smooth, &ui->files_root_scroll_y, ui->files_root_max_scroll, now_ms)) dirty = true;
    if (ui->view == MZT_VIEW_EXTENSIONS && !mzt_has_any_overlay(ui)) {
        for (int i = 0; i < ui->ext_sec_scroll_cap; ++i) {
            mzt_ext_carousel_scroll *scroll = &ui->ext_sec_scroll[i];
            if (mzt_smooth_tick(&scroll->smooth, &scroll->x, scroll->max, now_ms)) dirty = true;
        }
    }
    for (int i = 0; i < MZT_POPUP_SCROLL_COUNT; ++i) {
        mzt_popup_scroll *scroll = &ui->popup_scroll[i];
        const mzt_popup_rect *vp = mzt_popup_scroll_viewport(ui, (mzt_popup_scroll_id)i);
        if (vp == NULL || !vp->visible) {
            mzt_popup_scroll_reset(ui, (mzt_popup_scroll_id)i);
        } else if (mzt_smooth_tick(&scroll->smooth, &scroll->y, scroll->max, now_ms)) {
            if (i == MZT_POPUP_SCROLL_CONTEXT || i == MZT_POPUP_SCROLL_CONTEXT_SUB) {
                mzt_ctx_menu_update_hover(ui, ui->mouse_x, ui->mouse_y);
            }
            dirty = true;
        }
    }
    if (ui->ctx_menu.open && ui->ctx_menu.sub_grace_until_ms > 0.0 &&
        now_ms >= ui->ctx_menu.sub_grace_until_ms) {
        ui->ctx_menu.sub_grace_until_ms = 0.0;
        if (!ui->context_keyboard) {
            mzt_ctx_menu_update_hover(ui, ui->mouse_x, ui->mouse_y);
            dirty = true;
        }
    }
    if (mzt_dialogs_tick(ui, now_ms)) dirty = true;

    art_scroll_sample(ui, now_ms);

    if (ui->renderer_mut != NULL && mzt_icon_bank_pump_decoded(&ui->icon_bank, ui->renderer_mut, 0)) {
        dirty = true;
    }
    if (ui->art_fade_active) {
        dirty = true;
    }

    bool ext_search_want = ui->ext_search_open || ui->ext_search_input.focused ||
                           p6_text_input_text(&ui->ext_search_input)[0] != '\0';
    mzt_ext_search_sync_target(ui, ext_search_want, now_ms);
    if (ui->ext_search_anim_active) {
        double elapsed = now_ms - ui->ext_search_anim_start_ms;
        const double dur_ms = 180.0;
        if (elapsed <= 0.0) {
            ui->ext_search_anim_t = ui->ext_search_anim_from;
        } else if (elapsed >= dur_ms) {
            ui->ext_search_anim_t = ui->ext_search_anim_target;
            ui->ext_search_anim_active = false;
        } else {
            double u = elapsed / dur_ms;
            double inv = 1.0 - u;
            double eased = 1.0 - inv * inv * inv;
            ui->ext_search_anim_t = ui->ext_search_anim_from +
                (ui->ext_search_anim_target - ui->ext_search_anim_from) * (float)eased;
        }
        dirty = true;
    }

    if (ui->status_notice[0] != '\0' && ui->status_notice_until_ms > 0.0 && now_ms >= ui->status_notice_until_ms) {
        ui->status_notice[0] = '\0';
        ui->status_notice_until_ms = 0.0;
        ui->status_notice_is_error = false;
        ui->status_notice_is_warning = false;
        dirty = true;
    }

    if (ui->catalogue_notice_pending && ui->catalogue_notice_since_ms > 0.0 &&
        (now_ms - ui->catalogue_notice_since_ms) >= 2000.0) {
        dirty = true;
    }

    p6_text_input *active_ti = mzt_active_text_input(ui, NULL, NULL);
    if (active_ti != NULL && active_ti->caret_reset_ms > 0ULL) {
        uint64_t now_u = (uint64_t)now_ms;
        uint64_t elapsed = (now_u >= active_ti->caret_reset_ms) ? (now_u - active_ti->caret_reset_ms) : 0ULL;
        uint64_t phase = (elapsed % 1060ULL) < 560ULL ? 1ULL : 0ULL;
        if (phase != ui->last_caret_blink_phase) {
            ui->last_caret_blink_phase = phase;
            dirty = true;
        }
    }
    return dirty;
}

bool mzt_ui_is_animating(const mzt_ui *ui) {
    return ui && (ui->marquees.frame || mzt_ui_needs_continuous_frames(ui));
}

bool mzt_ui_needs_continuous_frames(const mzt_ui *ui) {
    if (ui == NULL) return false;
    if (ui->art_fade_active) return true;
    if (ui->view == MZT_VIEW_EXTENSIONS && ui->ext_search_anim_active) return true;
    if (ui->view == MZT_VIEW_EXTENSIONS && ui->ext_cache_repaint) return true;
    bool has_overlay = mzt_has_any_overlay(ui);
    int surface = history_surface(ui);
    if (surface != 0) {
        const mzt_history_pane *history = surface == 2 ? &ui->history_modal : &ui->history_view;
        const mzt_history_scroll *scroll = &history->tabs[mzt_ui_active_history_subtab(ui)];
        bool hist_active = (ui->active_modal == MZT_MODAL_SCROBBLING)
            ? !ui->hist_dest_popover_open : !has_overlay;
        if ((hist_active && ush_scroll_is_active(scroll->smooth.core)) || scroll->sb.dragging) return true;
    }
    if (!has_overlay &&
        (ush_scroll_is_active(ui->list_smooth.core) || ush_scroll_is_active(ui->facet_smooth.core) ||
         ush_scroll_is_active(ui->album_smooth.core) || ush_scroll_is_active(ui->rs_queue_smooth.core) ||
         ush_scroll_is_active(ui->pl_sb_smooth.core) || ush_scroll_is_active(ui->ext_smooth.core))) {
        return true;
    }
    if (ush_scroll_is_active(ui->dlg.smooth.core) ||
        (ui->dlg.combo.open && ush_scroll_is_active(ui->dlg.combo.smooth.core)) ||
        (ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST && ush_scroll_is_active(ui->add_pl_smooth.core)) ||
        ((ui->active_modal == MZT_MODAL_QUEUE_DIFF || ui->diff_modal_open) &&
         ush_scroll_is_active(ui->diff_modal_smooth.core)) ||
        (ui->files_root_dropdown_open && ush_scroll_is_active(ui->files_root_smooth.core))) {
        return true;
    }
    if (ui->active_sheet == MZT_SHEET_AUTH &&
        (ush_scroll_is_active(ui->ext_mgr_list_smooth.core) || ush_scroll_is_active(ui->ext_mgr_detail_smooth.core) ||
         ush_scroll_is_active(ui->ext_mgr_prefs_smooth.core))) {
        return true;
    }
    for (int i = 0; i < MZT_POPUP_SCROLL_COUNT; ++i) {
        if (!ush_scroll_is_active(ui->popup_scroll[i].smooth.core)) continue;
        const mzt_popup_rect *vp = mzt_popup_scroll_viewport(ui, (mzt_popup_scroll_id)i);
        if (vp != NULL && vp->visible) return true;
    }
    if (ui->seek_dragging || ui->row_drag_active || ui->row_drag_armed || ui->rs_queue_drag_active ||
        ui->drag_splitter != MZT_SPLIT_NONE || ui->drag_col_handle >= 0 ||
        ui->drag_col_reorder_active || ui->drag_tab_active ||
        ui->list_sb.dragging || ui->facet_sb.dragging || ui->album_sb.dragging ||
        ui->rs_queue_sb.dragging || ui->pl_sb_sb.dragging || ui->ext_sb.dragging ||
        ui->add_pl_sb.dragging || ui->diff_modal_sb.dragging ||
        ui->ext_mgr_list_sb.dragging || ui->ext_mgr_detail_sb.dragging || ui->ext_mgr_prefs_sb.dragging ||
        ui->dlg.sb.dragging || ui->dlg.combo.sb.dragging) {
        return true;
    }
    for (int i = 0; i < ui->ext_sec_scroll_cap; ++i) {
        if (ui->ext_sec_scroll[i].sb.dragging ||
            (!has_overlay && ui->view == MZT_VIEW_EXTENSIONS && ush_scroll_is_active(ui->ext_sec_scroll[i].smooth.core))) {
            return true;
        }
    }
    return false;
}

bool mzt_ui_has_pending_async_work(mzt_ui *ui) {
    if (ui == NULL) return false;
    return mzt_icon_bank_has_pending(&ui->icon_bank) || ui->art_sync_dirty;
}

bool mzt_ui_has_focused_text_input(const mzt_ui *ui) {
    if (ui == NULL) return false;
    /* Cast is safe because mzt_active_text_input only inspects focused flags. */
    return mzt_active_text_input((mzt_ui *)ui, NULL, NULL) != NULL ||
           (mzt_files_text_active(ui) && !mzt_has_any_overlay(ui));
}

bool mzt_ui_text_entry_in_progress(const mzt_ui *ui) {
    if (!mzt_ui_has_focused_text_input(ui)) return false;
    /* The Search page gives its box the keyboard by itself, and its text stays
     * when the page changes. Only a composition would be cut off. */
    return mzt_active_text_input((mzt_ui *)ui, NULL, NULL) != &ui->search_input ||
           ui->search_input.preedit_len > 0U;
}

void mzt_ui_bench_set_scroll(mzt_ui *ui, double main_y, double facet_y, double album_y,
                             double rs_queue_y, double pl_sb_y, double ext_y) {
    if (ui == NULL) return;
    if (ui->view == MZT_VIEW_QUEUE) ui->queue_scroll_y = main_y;
    else if (ui->view == MZT_VIEW_SEARCH) ui->search_scroll_y = main_y;
    else ui->library_scroll_y = main_y;
    ui->facet_scroll_y = facet_y;
    ui->album_scroll_y = album_y;
    ui->rs_queue_scroll_y = rs_queue_y;
    ui->playlist_sidebar_scroll_y = pl_sb_y;
    ui->ext_scroll_y = ext_y;
}

bool mzt_ui_take_studio_toggle_request(mzt_ui *ui) {
    if (ui == NULL || !ui->request_toggle_studio) return false;
    ui->request_toggle_studio = false;
    return true;
}

bool mzt_ui_take_pin_arm_request(mzt_ui *ui) {
    if (ui == NULL || !ui->request_arm_pin) return false;
    ui->request_arm_pin = false;
    return true;
}

void mzt_ctx_sub_close(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_CONTEXT_SUB);
    if (ui->ctx_menu.open_submenu_parent >= 0 &&
        ui->ctx_menu.open_submenu_parent < ui->ctx_menu.count) {
        int sidx = ui->ctx_menu.items[ui->ctx_menu.open_submenu_parent].submenu_idx;
        if (sidx >= 0 && sidx < ui->ctx_menu.submenu_count) {
            ui->ctx_menu.submenus[sidx].hover_idx = -1;
            ui->ctx_menu.submenus[sidx].rect.visible = false;
        }
    }
    ui->ctx_menu.open_submenu_parent = -1;
    ui->ctx_menu.focus_in_submenu = false;
    ui->ctx_menu.sub_grace_until_ms = 0.0;
}

mzt_ctx_submenu *mzt_ctx_active_submenu(mzt_ui *ui, int *out_sub_idx) {
    if (out_sub_idx != NULL) *out_sub_idx = -1;
    if (ui == NULL || !ui->ctx_menu.open) return NULL;
    int pi = ui->ctx_menu.open_submenu_parent;
    if (pi < 0 || pi >= ui->ctx_menu.count) return NULL;
    const mzt_ctx_item *pit = &ui->ctx_menu.items[pi];
    if (!pit->has_submenu || pit->disabled) return NULL;
    int sidx = pit->submenu_idx;
    if (sidx < 0 || sidx >= ui->ctx_menu.submenu_count) return NULL;
    if (out_sub_idx != NULL) *out_sub_idx = sidx;
    return &ui->ctx_menu.submenus[sidx];
}

const mzt_ctx_submenu *mzt_ctx_active_submenu_const(const mzt_ui *ui, int *out_sub_idx) {
    if (out_sub_idx != NULL) *out_sub_idx = -1;
    if (ui == NULL || !ui->ctx_menu.open) return NULL;
    int pi = ui->ctx_menu.open_submenu_parent;
    if (pi < 0 || pi >= ui->ctx_menu.count) return NULL;
    const mzt_ctx_item *pit = &ui->ctx_menu.items[pi];
    if (!pit->has_submenu || pit->disabled) return NULL;
    int sidx = pit->submenu_idx;
    if (sidx < 0 || sidx >= ui->ctx_menu.submenu_count) return NULL;
    if (out_sub_idx != NULL) *out_sub_idx = sidx;
    return &ui->ctx_menu.submenus[sidx];
}

void mzt_ctx_menu_close(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_CONTEXT_SUB);
    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_CONTEXT);
    ui->context_keyboard = false;
    ui->ctx_menu.open = false;
    ui->ctx_menu.is_ext_hub = false;
    ui->ctx_menu.align_right = false;
    ui->ctx_menu.has_hub_account_card = false;
    ui->ctx_menu.count = 0;
    ui->ctx_menu.hover_idx = -1;
    ui->ctx_menu.submenu_count = 0;
    ui->ctx_menu.open_submenu_parent = -1;
    ui->ctx_menu.focus_in_submenu = false;
    ui->ctx_menu.sub_grace_until_ms = 0.0;
    ui->ctx_menu.rect.visible = false;
    for (int i = 0; i < MZT_CTX_MAX_SUBMENUS; ++i) {
        ui->ctx_menu.submenus[i].count = 0;
        ui->ctx_menu.submenus[i].hover_idx = -1;
        ui->ctx_menu.submenus[i].rect.visible = false;
        ui->ctx_menu.submenus[i].is_account_picker = false;
    }
}

float mzt_ctx_menu_top_offset(const mzt_ctx_menu *ctx) {
    if (ctx == NULL || !ctx->is_ext_hub) return 4.0f;
    return 8.0f + (ctx->has_hub_account_card ? 65.0f : 0.0f);
}

float mzt_ctx_menu_item_height(const mzt_ctx_menu *ctx, const mzt_ctx_item *it) {
    if (it == NULL) return 24.0f;
    if (it->is_sep) return 9.0f;
    if (it->is_header) return (ctx != NULL && ctx->is_ext_hub) ? 22.0f : 20.0f;
    return (ctx != NULL && ctx->is_ext_hub) ? 34.0f : 24.0f;
}

float mzt_ctx_sub_top_offset(const mzt_ctx_submenu *sub) {
    return (sub != NULL && sub->is_account_picker) ? 6.0f : 4.0f;
}

float mzt_ctx_sub_item_height(const mzt_ctx_submenu *sub, const mzt_ctx_item *it) {
    if (it == NULL) return 24.0f;
    if (it->is_sep) return 9.0f;
    if (it->is_header) return (sub != NULL && sub->is_account_picker) ? 22.0f : 20.0f;
    if (sub != NULL && sub->is_account_picker) return it->is_account_row ? 38.0f : 32.0f;
    return 24.0f;
}

static void init_context_menu(mzt_ui *ui, float ax, float ay) {
    memset(&ui->ctx_menu, 0, sizeof(ui->ctx_menu));
    ui->ctx_menu.open = true;
    ui->ctx_menu.anchor_x = ax;
    ui->ctx_menu.anchor_y = ay;
    ui->ctx_menu.hover_idx = -1;
    ui->ctx_menu.open_submenu_parent = -1;
    ui->ctx_menu.target_row = -1;
    ui->ctx_menu.target_playlist_idx = -1;
    for (int i = 0; i < MZT_CTX_MAX_SUBMENUS; ++i) {
        ui->ctx_menu.submenus[i].hover_idx = -1;
    }
}

void mzt_ctx_menu_begin(mzt_ui *ui, float ax, float ay) {
    if (ui == NULL) return;
    mzt_close_all_popups(ui);
    init_context_menu(ui, ax, ay);
}

void mzt_ctx_submenu_begin(mzt_ui *ui) {
    if (ui->open_menu_idx < 0) {
        mzt_ctx_menu_begin(ui, ui->mouse_x, ui->mouse_y);
        return;
    }
    mzt_ctx_menu_close(ui);
    init_context_menu(ui, ui->popup_menu_rect.x, ui->popup_menu_rect.y);
}

void mzt_ctx_menu_add_item(mzt_ui *ui, const char *label, const char *shortcut,
                           int action_id, int arg_int, const char *arg_str) {
    if (ui == NULL || ui->ctx_menu.count >= MZT_CTX_MAX_ITEMS || label == NULL) return;
    mzt_ctx_item *it = &ui->ctx_menu.items[ui->ctx_menu.count++];
    memset(it, 0, sizeof(*it));
    it->submenu_idx = -1;
    cat_copy(it->label, sizeof(it->label), label);
    if (shortcut != NULL) cat_copy(it->shortcut, sizeof(it->shortcut), shortcut);
    it->action_id = action_id;
    it->arg_int = arg_int;
    if (arg_str != NULL) cat_copy(it->arg_str, sizeof(it->arg_str), arg_str);
}

void mzt_ctx_menu_add_check(mzt_ui *ui, const char *label, bool checked,
                            int action_id, int arg_int, const char *arg_str) {
    if (ui == NULL || ui->ctx_menu.count >= MZT_CTX_MAX_ITEMS || label == NULL) return;
    mzt_ctx_item *it = &ui->ctx_menu.items[ui->ctx_menu.count++];
    memset(it, 0, sizeof(*it));
    it->submenu_idx = -1;
    cat_copy(it->label, sizeof(it->label), label);
    it->is_check = true;
    it->checked = checked;
    it->action_id = action_id;
    it->arg_int = arg_int;
    if (arg_str != NULL) cat_copy(it->arg_str, sizeof(it->arg_str), arg_str);
}

void mzt_ctx_menu_add_header(mzt_ui *ui, const char *label) {
    if (ui == NULL || ui->ctx_menu.count >= MZT_CTX_MAX_ITEMS || label == NULL) return;
    mzt_ctx_item *it = &ui->ctx_menu.items[ui->ctx_menu.count++];
    memset(it, 0, sizeof(*it));
    it->submenu_idx = -1;
    cat_copy(it->label, sizeof(it->label), label);
    it->is_header = true;
    it->disabled = true;
}

void mzt_ctx_menu_add_sep(mzt_ui *ui) {
    if (ui == NULL || ui->ctx_menu.count >= MZT_CTX_MAX_ITEMS) return;
    if (ui->ctx_menu.count == 0 || ui->ctx_menu.items[ui->ctx_menu.count - 1].is_sep) return;
    mzt_ctx_item *it = &ui->ctx_menu.items[ui->ctx_menu.count++];
    memset(it, 0, sizeof(*it));
    it->submenu_idx = -1;
    it->is_sep = true;
}

int mzt_ctx_add_submenu(mzt_ui *ui, const char *label) {
    if (ui == NULL || label == NULL ||
        ui->ctx_menu.count >= MZT_CTX_MAX_ITEMS ||
        ui->ctx_menu.submenu_count >= MZT_CTX_MAX_SUBMENUS) {
        return -1;
    }
    int sidx = ui->ctx_menu.submenu_count++;
    mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[sidx];
    memset(sub, 0, sizeof(*sub));
    sub->hover_idx = -1;
    mzt_ctx_item *it = &ui->ctx_menu.items[ui->ctx_menu.count++];
    memset(it, 0, sizeof(*it));
    cat_copy(it->label, sizeof(it->label), label);
    it->has_submenu = true;
    it->submenu_idx = sidx;
    return sidx;
}

void mzt_ctx_sub_add_item(mzt_ui *ui, int sub_idx, const char *label, const char *shortcut,
                          int action_id, int arg_int, const char *arg_str) {
    if (ui == NULL || label == NULL || sub_idx < 0 || sub_idx >= ui->ctx_menu.submenu_count) return;
    mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[sub_idx];
    if (sub->count >= MZT_CTX_SUB_MAX_ITEMS) return;
    mzt_ctx_item *it = &sub->items[sub->count++];
    memset(it, 0, sizeof(*it));
    it->submenu_idx = -1;
    cat_copy(it->label, sizeof(it->label), label);
    if (shortcut != NULL) cat_copy(it->shortcut, sizeof(it->shortcut), shortcut);
    it->action_id = action_id;
    it->arg_int = arg_int;
    if (arg_str != NULL) cat_copy(it->arg_str, sizeof(it->arg_str), arg_str);
}

void mzt_ctx_sub_add_check(mzt_ui *ui, int sub_idx, const char *label, bool checked,
                           int action_id, int arg_int, const char *arg_str) {
    if (ui == NULL || label == NULL || sub_idx < 0 || sub_idx >= ui->ctx_menu.submenu_count) return;
    mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[sub_idx];
    if (sub->count >= MZT_CTX_SUB_MAX_ITEMS) return;
    mzt_ctx_item *it = &sub->items[sub->count++];
    memset(it, 0, sizeof(*it));
    it->submenu_idx = -1;
    cat_copy(it->label, sizeof(it->label), label);
    it->is_check = true;
    it->checked = checked;
    it->action_id = action_id;
    it->arg_int = arg_int;
    if (arg_str != NULL) cat_copy(it->arg_str, sizeof(it->arg_str), arg_str);
}

void mzt_ctx_sub_add_header(mzt_ui *ui, int sub_idx, const char *label) {
    if (ui == NULL || label == NULL || sub_idx < 0 || sub_idx >= ui->ctx_menu.submenu_count) return;
    mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[sub_idx];
    if (sub->count >= MZT_CTX_SUB_MAX_ITEMS) return;
    mzt_ctx_item *it = &sub->items[sub->count++];
    memset(it, 0, sizeof(*it));
    it->submenu_idx = -1;
    cat_copy(it->label, sizeof(it->label), label);
    it->is_header = true;
    it->disabled = true;
}

void mzt_ctx_sub_add_sep(mzt_ui *ui, int sub_idx) {
    if (ui == NULL || sub_idx < 0 || sub_idx >= ui->ctx_menu.submenu_count) return;
    mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[sub_idx];
    if (sub->count >= MZT_CTX_SUB_MAX_ITEMS) return;
    if (sub->count == 0 || sub->items[sub->count - 1].is_sep) return;
    mzt_ctx_item *it = &sub->items[sub->count++];
    memset(it, 0, sizeof(*it));
    it->submenu_idx = -1;
    it->is_sep = true;
}

static bool ctx_in_submenu_corridor(const mzt_ctx_menu *ctx, const mzt_ctx_submenu *sub,
                                    float mx, float my, double now_ms) {
    if (ctx == NULL || sub == NULL || !sub->rect.visible) return false;
    if (now_ms >= ctx->sub_grace_until_ms) return false;
    float ox = ctx->sub_grace_origin_x;
    float oy = ctx->sub_grace_origin_y;
    float edge_x = sub->flipped_left ? (sub->rect.x + sub->rect.w) : sub->rect.x;
    if (!sub->flipped_left) {
        if (edge_x <= ox + 1.0f || mx <= ox + 1.0f || mx > edge_x + 4.0f) return false;
    } else {
        if (edge_x >= ox - 1.0f || mx >= ox - 1.0f || mx < edge_x - 4.0f) return false;
    }
    float t = (mx - ox) / (edge_x - ox);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float y_top = oy + t * (sub->rect.y - oy) - 4.0f;
    float y_bot = oy + t * (sub->rect.y + sub->rect.h - oy) + 4.0f;
    if (y_top > y_bot) {
        float tmp = y_top;
        y_top = y_bot;
        y_bot = tmp;
    }
    return my >= y_top && my <= y_bot;
}

void mzt_ctx_menu_update_hover(mzt_ui *ui, float mx, float my) {
    if (ui == NULL || !ui->ctx_menu.open || !ui->ctx_menu.rect.visible) return;
    mzt_ctx_menu *ctx = &ui->ctx_menu;
    double now_ms = mzt_now_ms();
    mzt_ctx_submenu *active_sub = mzt_ctx_active_submenu(ui, NULL);

    /* 1. Pointer inside the currently open child submenu takes priority. */
    if (active_sub != NULL && active_sub->rect.visible &&
        mzt_point_in_popup(mx, my, &active_sub->rect)) {
        ctx->sub_grace_until_ms = 0.0;
        ctx->hover_idx = ctx->open_submenu_parent;
        ctx->focus_in_submenu = false;
        float sx = active_sub->rect.x;
        float sw = active_sub->rect.w;
        float spad = active_sub->is_account_picker ? 6.0f : 4.0f;
        float cy = active_sub->rect.y + mzt_ctx_sub_top_offset(active_sub) -
                   (float)ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT_SUB].y;
        for (int i = 0; i < active_sub->count; ++i) {
            const mzt_ctx_item *it = &active_sub->items[i];
            float ih = mzt_ctx_sub_item_height(active_sub, it);
            if (it->is_sep || it->is_header) { cy += ih; continue; }
            gishur_box ib = {sx + spad, cy, sw - spad * 2.0f, ih, gishur_attach_idx_invalid(), 0U};
            if (mzt_point_in_box(mx, my, &ib)) {
                if (!it->disabled) active_sub->hover_idx = i;
                return;
            }
            cy += ih;
        }
        return;
    }

    /* 2. Pointer outside parent menu rect clears hover. */
    if (!mzt_point_in_popup(mx, my, &ctx->rect)) {
        ctx->hover_idx = -1;
        if (active_sub != NULL) active_sub->hover_idx = -1;
        return;
    }

    /* 3. Pointer inside parent menu rect. */
    float px = ctx->rect.x;
    float max_w = ctx->rect.w;
    float ppad = ctx->is_ext_hub ? 6.0f : 4.0f;
    float cy = ctx->rect.y + mzt_ctx_menu_top_offset(ctx) - (float)ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT].y;
    for (int i = 0; i < ctx->count; ++i) {
        const mzt_ctx_item *it = &ctx->items[i];
        float ih = mzt_ctx_menu_item_height(ctx, it);
        if (it->is_sep || it->is_header) {
            cy += ih;
            continue;
        }
        gishur_box ib = {px + ppad, cy, max_w - ppad * 2.0f, ih, gishur_attach_idx_invalid(), 0U};
        if (mzt_point_in_box(mx, my, &ib)) {
            if (it->disabled) return;
            if (i == ctx->open_submenu_parent) {
                ctx->hover_idx = i;
                ctx->focus_in_submenu = false;
                if (active_sub != NULL) active_sub->hover_idx = -1;
                ctx->sub_grace_origin_x = mx;
                ctx->sub_grace_origin_y = my;
                ctx->sub_grace_until_ms = now_ms + 260.0;
                return;
            }
            if (active_sub != NULL && ctx_in_submenu_corridor(ctx, active_sub, mx, my, now_ms)) {
                return;
            }
            ctx->hover_idx = i;
            ctx->focus_in_submenu = false;
            if (it->has_submenu) {
                if (ctx->open_submenu_parent != i) {
                    mzt_ctx_sub_close(ui);
                    ctx->open_submenu_parent = i;
                }
                ctx->sub_grace_origin_x = mx;
                ctx->sub_grace_origin_y = my;
                ctx->sub_grace_until_ms = now_ms + 260.0;
            } else {
                mzt_ctx_sub_close(ui);
            }
            return;
        }
        cy += ih;
    }
    /* Pointer remains inside ctx_menu.rect (divider, header, or interior padding):
     * preserve the previously hovered actionable item. */
}

bool mzt_ui_is_col_table_responsive_view(mzt_view v) {
    return v == MZT_VIEW_LIBRARY ||
           v == MZT_VIEW_QUEUE ||
           v == MZT_VIEW_PLAYLISTS ||
           v == MZT_VIEW_HISTORY ||
           v == MZT_VIEW_FILES;
}

mzt_col_table *mzt_ui_col_table_for_view(mzt_ui *ui, mzt_view v) {
    if (ui == NULL) return NULL;
    switch (v) {
    case MZT_VIEW_LIBRARY:
        if (ui->layout.track_cols.count <= 0) mzt_col_table_init_tracks(&ui->layout.track_cols);
        return &ui->layout.track_cols;
    case MZT_VIEW_QUEUE:
        if (ui->layout.queue_cols.count <= 0) mzt_col_table_init_queue(&ui->layout.queue_cols);
        return &ui->layout.queue_cols;
    case MZT_VIEW_PLAYLISTS:
        if (ui->layout.playlist_cols.count <= 0) mzt_col_table_init_playlists(&ui->layout.playlist_cols);
        return &ui->layout.playlist_cols;
    case MZT_VIEW_HISTORY:
        if (ui->layout.history_cols.count <= 0) mzt_col_table_init_history(&ui->layout.history_cols);
        return &ui->layout.history_cols;
    case MZT_VIEW_FILES:
        if (ui->layout.files_cols.count <= 0) mzt_col_table_init_files(&ui->layout.files_cols);
        return &ui->layout.files_cols;
    case MZT_VIEW_EXTENSIONS:
        if (ui->layout.ext_track_cols.count <= 0) mzt_col_table_init_ext_tracks(&ui->layout.ext_track_cols);
        return &ui->layout.ext_track_cols;
    default:
        return NULL;
    }
}

void mzt_ui_reset_col_table_for_view(mzt_ui *ui, mzt_view v) {
    if (ui == NULL) return;
    switch (v) {
    case MZT_VIEW_LIBRARY:
        mzt_col_table_init_tracks(&ui->layout.track_cols);
        mzt_layout_sync_cols_from_table(&ui->layout);
        break;
    case MZT_VIEW_QUEUE:
        mzt_col_table_init_queue(&ui->layout.queue_cols);
        break;
    case MZT_VIEW_PLAYLISTS:
        mzt_col_table_init_playlists(&ui->layout.playlist_cols);
        break;
    case MZT_VIEW_HISTORY:
        mzt_col_table_init_history(&ui->layout.history_cols);
        break;
    case MZT_VIEW_FILES:
        mzt_col_table_init_files(&ui->layout.files_cols);
        break;
    case MZT_VIEW_EXTENSIONS:
        mzt_col_table_init_ext_tracks(&ui->layout.ext_track_cols);
        break;
    default:
        break;
    }
}

void mzt_ext_hdr_zones_clear(mzt_ui *ui) {
    if (ui != NULL) ui->ext_hdr_zone_count = 0;
}

bool mzt_ext_hdr_zones_push(mzt_ui *ui, const mzt_ext_hdr_zone *z) {
    if (ui == NULL || z == NULL) return false;
    if (ui->ext_hdr_zone_count >= ui->ext_hdr_zone_cap) {
        int ncap = ui->ext_hdr_zone_cap == 0 ? 8 : ui->ext_hdr_zone_cap * 2;
        mzt_ext_hdr_zone *arr = (mzt_ext_hdr_zone *)realloc(ui->ext_hdr_zones, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return false;
        ui->ext_hdr_zones = arr;
        ui->ext_hdr_zone_cap = ncap;
    }
    ui->ext_hdr_zones[ui->ext_hdr_zone_count++] = *z;
    return true;
}

int mzt_ui_current_row_height(const mzt_ui *ui) {
    if (ui == NULL) return TABLE_ROW_H;
    switch (ui->view) {
    case MZT_VIEW_QUEUE:     return ui->layout.queue_row_height >= 18 ? ui->layout.queue_row_height : 20;
    case MZT_VIEW_PLAYLISTS: return ui->layout.playlists_row_height >= 18 ? ui->layout.playlists_row_height : 20;
    case MZT_VIEW_FILES:     return ui->layout.files_row_height >= 16 ? ui->layout.files_row_height : 18;
    case MZT_VIEW_HISTORY:   return ui->layout.history_row_height >= 18 ? ui->layout.history_row_height : 18;
    default:                 return ui->layout.tracks_row_height >= 18 ? ui->layout.tracks_row_height : 20;
    }
}

int mzt_ui_current_search_card_height(const mzt_ui *ui) {
    int pad = (ui != NULL && ui->layout.search_row_pad >= 6) ? ui->layout.search_row_pad : 16;
    return 58 + pad;
}

void mzt_queue_detect_separator(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL) return;
    if (st == NULL || (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO)) {
        ui->queue_radio_hold_pending = false;
        ui->queue_sep_index = -1;
        ui->queue_sep_hidden = false;
        ui->queue_sep_hidden_run[0] = '\0';
        return;
    }
    if (mzt_queue_radio_start_pending(st)) {
        ui->queue_radio_hold_pending = true;
        ui->queue_radio_last_pending = st->queue_radio_start;
        ui->queue_radio_last_since_ms = st->radio_start_since_ms;
    } else if (ui->queue_radio_hold_pending) {
        if (st->conn != MZT_CONN_CONNECTED || mzt_queue_radio_start_failed(st) ||
            st->queue_total <= 0 || st->queue_slice_revision == st->queue_revision) {
            ui->queue_radio_hold_pending = false;
        }
    }
    bool radio_start_active = mzt_ui_effective_radio_start(ui, st, NULL) != NULL;
    if (st->queue_total <= 0 || (!radio_start_active && st->queue_total <= 1)) {
        ui->queue_sep_index = -1;
        ui->queue_sep_hidden = false;
        ui->queue_sep_hidden_run[0] = '\0';
        return;
    }
    if (st->connection_generation != ui->queue_sep_connection ||
        st->incarnation != ui->queue_sep_incarnation) {
        ui->queue_sep_index = -1;
        ui->queue_sep_hidden = false;
        ui->queue_sep_hidden_run[0] = '\0';
        ui->queue_sep_connection = st->connection_generation;
        ui->queue_sep_incarnation = st->incarnation;
        ui->queue_sep_revision = st->queue_revision;
        ui->queue_sep_total = st->queue_total;
    }
    if (st->queue_generated_start_index > 0 && st->queue_generated_start_index < st->queue_total) {
        ui->queue_sep_index = st->queue_generated_start_index;
        ui->queue_sep_revision = st->queue_revision;
        ui->queue_sep_total = st->queue_total;
    } else if (st->queue_generated_start_known) {
        ui->queue_sep_index = -1;
        ui->queue_sep_revision = st->queue_revision;
        ui->queue_sep_total = st->queue_total;
    } else {
        bool slice_current = (st->conn == MZT_CONN_DEMO) || (st->queue_slice_revision == st->queue_revision);
        if (slice_current) {
            int slice_lo = st->queue_slice_offset;
            int slice_hi = st->queue_slice_offset + (int)st->queue_count;
            int found = -1;
            if (st->queue_items != NULL && st->queue_count > 1U) {
                for (size_t k = 1U; k < st->queue_count; ++k) {
                    bool prev_gen = st->queue_items[k - 1U].is_generated || st->queue_items[k - 1U].is_radio_pick;
                    bool cur_gen = st->queue_items[k].is_generated || st->queue_items[k].is_radio_pick;
                    if (!prev_gen && cur_gen) {
                        int boundary = slice_lo + (int)k;
                        if (boundary > 0 && boundary < st->queue_total) found = boundary;
                        break;
                    }
                }
            }
            if (found < 0 && slice_lo > 0 && st->queue_items != NULL && st->queue_count > 0U &&
                ui->queue_sep_index == slice_lo &&
                (st->queue_items[0].is_generated || st->queue_items[0].is_radio_pick)) {
                found = slice_lo;
            }
            if (found > 0) {
                ui->queue_sep_index = found;
            } else if (slice_lo == 0 && slice_hi >= st->queue_total) {
                ui->queue_sep_index = -1;
            } else if (ui->queue_sep_index > 0) {
                bool covers_boundary = (slice_lo <= ui->queue_sep_index - 1 && slice_hi > ui->queue_sep_index);
                bool all_gen_from_zero = (slice_lo == 0 && st->queue_items != NULL && st->queue_count > 0U &&
                                          (st->queue_items[0].is_generated || st->queue_items[0].is_radio_pick));
                if (covers_boundary || all_gen_from_zero) {
                    ui->queue_sep_index = -1;
                }
            }
            ui->queue_sep_revision = st->queue_revision;
            ui->queue_sep_total = st->queue_total;
        }
    }
    if (radio_start_active) {
        if (ui->queue_sep_index <= 0 || ui->queue_sep_index > st->queue_total) {
            ui->queue_sep_index = st->queue_total;
        }
        ui->queue_sep_hidden = false;
        ui->queue_sep_hidden_run[0] = '\0';
    } else if (ui->queue_sep_index >= st->queue_total) {
        ui->queue_sep_index = -1;
    }

    if (ui->queue_sep_hidden) {
        if (ui->queue_sep_index <= 0 ||
            st->connection_generation != ui->queue_sep_hidden_connection ||
            st->incarnation != ui->queue_sep_hidden_incarnation ||
            strcmp(st->queue_session_id, ui->queue_sep_hidden_session) != 0) {
            ui->queue_sep_hidden = false;
            ui->queue_sep_hidden_run[0] = '\0';
        } else if (st->queue_autoplay_run[0] != '\0' && ui->queue_sep_hidden_run[0] != '\0') {
            if (strcmp(st->queue_autoplay_run, ui->queue_sep_hidden_run) != 0) {
                ui->queue_sep_hidden = false;
                ui->queue_sep_hidden_run[0] = '\0';
            }
        } else if (st->queue_autoplay_run[0] != '\0' && ui->queue_sep_hidden_run[0] == '\0') {
            ui->queue_sep_hidden = false;
            ui->queue_sep_hidden_run[0] = '\0';
        } else {
            int cur_gen_count = st->queue_total - ui->queue_sep_index;
            if (cur_gen_count > ui->queue_sep_hidden_gen_count) {
                ui->queue_sep_hidden = false;
                ui->queue_sep_hidden_run[0] = '\0';
            } else if (cur_gen_count < ui->queue_sep_hidden_gen_count) {
                ui->queue_sep_hidden_gen_count = cur_gen_count;
            }
        }
    }
}

void mzt_ensure_queue_slice_coverage(mzt_ui *ui, mzt_ipc *ipc) {
    if (ui == NULL || ipc == NULL || ui->rs_queue_action != NULL || ui->queue_action != NULL) return;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st == NULL || st->conn != MZT_CONN_CONNECTED || !st->initial_queue_done || st->queue_total <= 0) {
        return;
    }
    if (st->queue_total <= 512) {
        (void)mzt_ipc_queue_window(ipc, 0, st->queue_total);
        return;
    }
    int sep = mzt_queue_sep_row(ui, st);
    if (ui->view == MZT_VIEW_QUEUE) {
        int row_h = mzt_ui_current_row_height(ui);
        float vp_h = ui->last_list_viewport_h > 40.0f ? ui->last_list_viewport_h : 600.0f;
        int vis = (int)ceilf(vp_h / (float)row_h) + 2;
        int first_vis = (int)floor(ui->queue_scroll_y / (double)row_h);
        int first = (sep > 0 && first_vis > sep) ? (first_vis - 1) : first_vis;
        (void)mzt_ipc_queue_window(ipc, first, vis);
    } else if (mzt_right_sidebar_active(&ui->layout, ui->view) && ui->layout.show_right_queue) {
        int rs_row_h = mzt_rs_queue_row_height(ui);
        int vis = ui->rs_queue_vp.height > 0.0f
            ? (int)ceilf(ui->rs_queue_vp.height / (float)rs_row_h) + 2 : 32;
        int first_vis = (int)floor(ui->rs_queue_scroll_y / (double)rs_row_h);
        int first = (sep > 0 && first_vis > sep) ? (first_vis - 1) : first_vis;
        (void)mzt_ipc_queue_window(ipc, first, vis);
    }
}

bool mzt_has_writable_playlist_extension(const mzt_ipc_state *st) {
    if (st == NULL || st->conn != MZT_CONN_CONNECTED) return false;
    for (size_t i = 0U; i < st->extension_count; ++i) {
        const mzt_ext_info *ext = &st->extensions[i];
        if (!ext->enabled || (ext->has_can_invoke_actions && !ext->can_invoke_actions)) continue;
        bool has_write = false;
        for (int g = 0; g < ext->granted_count; ++g) {
            if (strcmp(ext->granted[g], "playlists.write") == 0) { has_write = true; break; }
        }
        if (!has_write) continue;
        const char *active_conn = NULL;
        for (int c = 0; c < ext->connection_count; ++c) {
            if (ext->connections[c].connected && !ext->connections[c].retired &&
                ext->connections[c].generation > 0) {
                active_conn = ext->connections[c].connection;
                break;
            }
        }
        if (active_conn == NULL && !ext->connected) continue;
        bool ready = true;
        for (size_t r = 0U; r < ext->readiness_count; ++r) {
            const mzt_ext_readiness *rd = &ext->readiness[r];
            if (strcmp(rd->capability, "playlists.write") != 0) continue;
            if (rd->connection[0] != '\0' && active_conn != NULL &&
                strcmp(rd->connection, active_conn) != 0) continue;
            if (strcmp(rd->state, "ready") != 0) { ready = false; break; }
        }
        if (ready) return true;
    }
    return false;
}

const mzt_ext_info *mzt_pick_browsable_ext(const mzt_ipc_state *st) {
    if (st == NULL || st->extension_count == 0U) return NULL;
    if (st->ext_active_id[0] != '\0') {
        for (size_t i = 0U; i < st->extension_count; ++i) {
            if (strcmp(st->extensions[i].id, st->ext_active_id) == 0 &&
                mzt_ext_can_browse(&st->extensions[i])) {
                return &st->extensions[i];
            }
        }
    }
    for (size_t i = 0U; i < st->extension_count; ++i) {
        if (mzt_ext_can_browse(&st->extensions[i])) {
            return &st->extensions[i];
        }
    }
    return NULL;
}

static const mzt_playlist_info *selected_regular_playlist(const mzt_ui *ui, const mzt_ipc_state *ipc) {
    if (ui == NULL || ipc == NULL || ui->selected_is_snapshot ||
        ui->selected_playlist < 0 || (size_t)ui->selected_playlist >= ipc->playlist_count) {
        return NULL;
    }
    return &ipc->playlists[ui->selected_playlist];
}

static int selected_regular_playlist_track_count(const mzt_ipc_state *ipc, const mzt_playlist_info *pl) {
    if (pl == NULL) return 0;
    int count = pl->track_count;
    if (ipc != NULL) {
        bool loaded_matches = (pl->core_id[0] != '\0' && strcmp(ipc->loaded_playlist_core_id, pl->core_id) == 0) ||
                              (pl->id != 0 && ipc->loaded_playlist_id == pl->id);
        if (loaded_matches && (int)ipc->playlist_track_count > count) {
            count = (int)ipc->playlist_track_count;
        }
    }
    return count;
}

bool mzt_menu_action_enabled(const mzt_ui *ui, const mzt_ipc_state *ipc, mzt_menu_action action_id) {
    switch (action_id) {
    case MZT_ACT_RETRY_ARTWORK:
        return ipc && ipc->conn == MZT_CONN_CONNECTED && !ipc->art_sync_unsupported;
    case MZT_ACT_LIB_STOP_SCAN:
        return ipc != NULL && ipc->scan_running;
    case MZT_ACT_LIB_SCAN:
    case MZT_ACT_LIB_FORCE_RESCAN:
        return ipc != NULL && !ipc->scan_running &&
               (!ipc->lib_roots_loaded || ipc->lib_root_count > 0U);
    case MZT_ACT_RADIO_STOP:
        return ipc != NULL && (ipc->radio_active || ipc->radio_loading);
    case MZT_ACT_RADIO_FROM_TRACK:
        return mzt_ipc_has_active_track(ipc);
    case MZT_ACT_RADIO_ARTIST:
        return ipc != NULL && ipc->current_artist[0] != '\0';
    case MZT_ACT_PB_STOP:
        return ipc != NULL &&
               (ipc->is_playing || strcasecmp(ipc->playback_state, "Paused") == 0 ||
                mzt_ipc_has_active_track(ipc));
    case MZT_ACT_PB_PLAY_PAUSE:
    case MZT_ACT_PB_NEXT:
    case MZT_ACT_PB_PREV:
        return ipc != NULL && (ipc->queue_total > 0 || mzt_ipc_has_active_track(ipc));
    case MZT_ACT_PB_FIND_LIBRARY:
        return mzt_ipc_has_active_track(ipc);
    case MZT_ACT_PB_RELEASE_DEVICE:
        return ipc != NULL && (!ipc->audio_profile.loaded || ipc->audio_profile.can_release_output_device);
    case MZT_ACT_QUEUE_CLEAR:
    case MZT_ACT_QUEUE_SAVE_AS:
        return ipc != NULL && ipc->queue_total > 0;
    case MZT_ACT_QUEUE_DEDUPE:
        return ipc != NULL && ipc->queue_total >= 2;
    case MZT_ACT_QUEUE_CLEAR_PLAY_NEXT:
        return ipc != NULL && ipc->queue_total > 0 &&
               (!ipc->play_next_boundary_known || ipc->play_next_insert_index > ipc->current_index + 1);
    case MZT_ACT_QUEUE_RESTORE:
        return ipc == NULL || !ipc->snapshots_loaded || ipc->snapshot_count > 0U;
    case MZT_ACT_PL_EXPORT:
        if (ui != NULL && ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0] != '\0') return true;
        return selected_regular_playlist(ui, ipc) != NULL;
    case MZT_ACT_PL_PLAY:
        if (ui != NULL && ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0] != '\0') return true;
        {
            const mzt_playlist_info *pl = selected_regular_playlist(ui, ipc);
            return pl != NULL && selected_regular_playlist_track_count(ipc, pl) > 0;
        }
    case MZT_ACT_PL_PLAY_NEXT:
    case MZT_ACT_PL_ENQUEUE: {
        const mzt_playlist_info *pl = selected_regular_playlist(ui, ipc);
        return pl != NULL && selected_regular_playlist_track_count(ipc, pl) > 0;
    }
    case MZT_ACT_PL_RESOLVE_MULTI:
    case MZT_ACT_PL_REMOVE_MISSING: {
        const mzt_playlist_info *pl = selected_regular_playlist(ui, ipc);
        if (ipc != NULL && ipc->playlist_tracks_stale && mzt_playlist_rows_current(ui, ipc)) return false;
        if (ui != NULL && ui->pl_switch_holding) return false;
        return pl != NULL && selected_regular_playlist_track_count(ipc, pl) > 0;
    }
    case MZT_ACT_PL_DEDUPE: {
        const mzt_playlist_info *pl = selected_regular_playlist(ui, ipc);
        if (ipc != NULL && ipc->playlist_tracks_stale && mzt_playlist_rows_current(ui, ipc)) return false;
        if (ui != NULL && ui->pl_switch_holding) return false;
        return pl != NULL && selected_regular_playlist_track_count(ipc, pl) >= 2;
    }
    case MZT_ACT_PL_REMOTE_CREATE:
        return mzt_has_writable_playlist_extension(ipc);
    case MZT_ACT_PL_REMOTE_PUSH:
        return mzt_has_writable_playlist_extension(ipc) &&
               (selected_regular_playlist(ui, ipc) != NULL ||
                (ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0] != '\0'));
    case MZT_ACT_PL_ADD_SONG:
    case MZT_ACT_PL_COMMENT:
    case MZT_ACT_PL_UNDO:
    case MZT_ACT_PL_REDO:
    case MZT_ACT_PL_RENAME:
    case MZT_ACT_PL_DELETE:
        if (ipc != NULL && ipc->playlist_tracks_stale && mzt_playlist_rows_current(ui, ipc)) return false;
        if (ui != NULL && ui->pl_switch_holding) return false;
        return selected_regular_playlist(ui, ipc) != NULL;
    case MZT_ACT_HIST_BACKFILL:
        return ipc != NULL && !ipc->scrobbler_backfill.running && !ipc->backfill_running &&
               (!ipc->scrobblers_loaded || ipc->scrobbler_count > 0U);
    case MZT_ACT_EXT_CATALOGUE:
        return ipc == NULL || !ipc->extensions_loaded || mzt_pick_browsable_ext(ipc) != NULL;
    default:
        return true;
    }
}

bool mzt_files_can_navigate_up(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL) return false;
    const char *current = ui->files_current_path;
    if (current[0] == '\0' || strcmp(current, "/") == 0 || strcmp(current, "Library") == 0) {
        return false;
    }
    if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->files_loaded &&
        strcmp(st->files_directory, current) == 0 &&
        strcmp(st->files_parent_directory, current) == 0) {
        return false;
    }
    return true;
}

int mzt_ext_find_dest_index(const mzt_ext_info *ext, const char *dest_id) {
    if (ext == NULL || dest_id == NULL || dest_id[0] == '\0') return -1;
    for (int i = 0; i < ext->destination_count; ++i) {
        if (strcasecmp(ext->destinations[i].id, dest_id) == 0) return i;
    }
    return -1;
}

bool mzt_ext_has_catalogue_action(const mzt_ext_info *ext, const char *action_id) {
    if (ext == NULL || action_id == NULL || action_id[0] == '\0') return false;
    for (int i = 0; i < ext->action_count; ++i) {
        if (strcmp(ext->actions[i].id, action_id) == 0 && ext->actions[i].has_catalogue) {
            return true;
        }
    }
    return false;
}

bool mzt_ext_item_is_browsable(const mzt_ext_item *it) {
    if (it == NULL || it->key[0] == '\0') return false;
    return strcasecmp(it->kind, "release") == 0 ||
           strcasecmp(it->kind, "release_group") == 0 ||
           strcasecmp(it->kind, "album") == 0 ||
           strcasecmp(it->kind, "artist") == 0 ||
           strcasecmp(it->kind, "playlist") == 0 ||
           strcasecmp(it->kind, "genre") == 0 ||
           strcasecmp(it->kind, "work") == 0 ||
           strcasecmp(it->kind, "link") == 0 ||
           (!it->playable && strcasecmp(it->kind, "track") != 0 && strcasecmp(it->kind, "recording") != 0);
}

bool mzt_ext_item_is_playable_collection(const mzt_ext_item *it) {
    if (it == NULL || it->display_identity[0]) return false;
    return strcasecmp(it->kind, "playlist") == 0 ||
           strcasecmp(it->kind, "release") == 0 ||
           strcasecmp(it->kind, "release_group") == 0 ||
           strcasecmp(it->kind, "album") == 0;
}

bool mzt_ext_item_is_track_like(const mzt_ext_item *it) {
    if (it == NULL) return false;
    return strcasecmp(it->kind, "track") == 0 || strcasecmp(it->kind, "recording") == 0;
}

void mzt_ext_format_media_uri(const char *ext_id, const char *delivering_key, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    if (ext_id == NULL || ext_id[0] == '\0' || delivering_key == NULL || delivering_key[0] == '\0') return;
    int n = snprintf(out, cap, "muzaiten-ext:%s/", ext_id);
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return;
    }
    size_t pos = (size_t)n;
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)delivering_key; *p != '\0'; ++p) {
        unsigned char c = *p;
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
        if (unreserved) {
            if (pos + 1U >= cap) break;
            out[pos++] = (char)c;
        } else {
            if (pos + 3U >= cap) break;
            out[pos++] = '%';
            out[pos++] = hex[(c >> 4U) & 0x0FU];
            out[pos++] = hex[c & 0x0FU];
        }
    }
    out[pos] = '\0';
}

/* NUL framing keeps arbitrary provider fields distinct. Hash the complete
 * tuple before copying it into the bounded IPC and presentation keys. */
static void artwork_identity(char out[384], const char *const *fields, size_t count) {
    uint8_t bytes[4096];
    size_t used = 0;
    out[0] = '\0';
    for (size_t i = 0; i < count; ++i) {
        const char *value = fields[i] ? fields[i] : "";
        size_t n = strlen(value) + 1U;
        if (n > sizeof(bytes) - used) return;
        memcpy(bytes + used, value, n);
        used += n;
    }
    memcpy(out, "art:", 4);
    mzt_sha256_hex(bytes, used, out + 4);
}

void mzt_ext_format_art_key(const mzt_ipc_state *st, const mzt_ext_item *it, char out[384]) {
    out[0] = '\0';
    if (!st || !it || !*st->ext_active_id || !*it->artwork_ref) return;
    /* A handle can stand in for a missing subject only inside its route. */
    bool stable = *it->key || *it->recording_id || *it->release_id || *it->display_identity;
    if (!stable && (!*it->artwork_handle || !*st->ext_route_id)) return;
    char generation[24];
    snprintf(generation, sizeof(generation), "%llu",
             (unsigned long long)st->ext_page_session.connection_generation);
    const char *fields[] = {"catalogue", st->ext_active_id, st->ext_connection_id, generation, st->ext_route_id,
                            it->kind, it->service, it->item_type, it->key, it->delivering_key,
                            it->recording_id, it->release_id, it->display_identity,
                            stable ? "" : it->artwork_handle, it->artwork_ref, it->artwork_sha256};
    artwork_identity(out, fields, sizeof(fields) / sizeof(*fields));
}

void mzt_format_track_art_key(const char *raw, const char *ext, const char *connection,
                              const char *ref, const char *sha, const char *path,
                              const char *listing, const char *recording, const char *release,
                              char out[384]) {
    out[0] = '\0';
    if (!*path && !*listing && !*recording && !*release) return;
    if (!*ext && !*connection && !*ref && !*sha && !*raw && !*listing && !*release) {
        if (!*path) {
            snprintf(out, 384, "core:%s", recording);
            return;
        }
        if (!*recording && *path == '/' && strlen(path) < sizeof(((mzt_art_entry *)0)->key)) {
            cat_copy(out, 384, path);
            return;
        }
    }
    const char *fields[] = {"track", ext, connection, path, listing, recording, release, raw, ref, sha};
    artwork_identity(out, fields, sizeof(fields) / sizeof(*fields));
}

void mzt_format_album_art_key(const mzt_cat_album *album, char out[384]) {
    const char *fields[] = {"album", album->release_id, album->selection_key,
                            album->representative_dir, album->sample_path, album->artwork_token};
    artwork_identity(out, fields, sizeof(fields) / sizeof(*fields));
}

void mzt_ext_format_avatar_key(const char *ext_id, const char *conn_id,
                               const char *ref, const char *sha256, char out[384]) {
    out[0] = '\0';
    if (!ext_id || !*ext_id || !ref || !*ref) return;
    const char *fields[] = {"avatar", ext_id, conn_id ? conn_id : "", ref, sha256 ? sha256 : ""};
    artwork_identity(out, fields, sizeof(fields) / sizeof(*fields));
}

bool mzt_ext_supports_accounts(const mzt_ext_info *ext, const mzt_ipc_state *st) {
    if (ext == NULL) return false;
    if (ext->sign_in_available || ext->connection_count > 0 ||
        ext->account_label[0] != '\0' || ext->account_handle[0] != '\0' ||
        ext->account_avatar_ref[0] != '\0') {
        return true;
    }
    for (int i = 0; i < ext->granted_count; ++i) {
        if (strcmp(ext->granted[i], "connections") == 0 ||
            strcmp(ext->granted[i], "accounts") == 0) {
            return true;
        }
    }
    if (st != NULL && st->ext_account_count > 0U &&
        (st->ext_accounts_ext_id[0] == '\0' || strcmp(st->ext_accounts_ext_id, ext->id) == 0)) {
        return true;
    }
    return false;
}

mzt_ext_acct_btn_mode mzt_ext_acct_button_mode(const mzt_ui *ui, const mzt_ipc_state *st, const mzt_ext_info *ext) {
    (void)ui;
    if (ext == NULL || !mzt_ext_supports_accounts(ext, st)) return MZT_EXT_ACCT_BTN_HIDDEN;
    bool needs_signin = (strcasecmp(ext->state, "needs-sign-in") == 0 ||
                         strcasecmp(ext->state, "needs_sign_in") == 0);
    if (needs_signin) return MZT_EXT_ACCT_BTN_SIGN_IN;
    bool has_live_conn = false;
    for (int i = 0; i < ext->connection_count; ++i) {
        if (ext->connections[i].connected && !ext->connections[i].retired) {
            has_live_conn = true;
            break;
        }
    }
    bool has_accounts = (st != NULL && st->ext_account_count > 0U &&
                         (st->ext_accounts_ext_id[0] == '\0' || strcmp(st->ext_accounts_ext_id, ext->id) == 0));
    if (has_live_conn || has_accounts || ext->account_label[0] != '\0' ||
        ext->account_handle[0] != '\0' || ext->account_avatar_ref[0] != '\0') {
        return MZT_EXT_ACCT_BTN_AVATAR;
    }
    if (ext->sign_in_available) return MZT_EXT_ACCT_BTN_SIGN_IN;
    return MZT_EXT_ACCT_BTN_HIDDEN;
}

bool mzt_ext_active_account_info(const mzt_ipc_state *st, const mzt_ext_info *ext,
                                 char *conn_out, size_t conn_sz, int64_t *gen_out,
                                 char *label_out, size_t label_sz,
                                 char *handle_out, size_t handle_sz,
                                 char *ref_out, size_t ref_sz,
                                 char *sha_out, size_t sha_sz) {
    if (conn_out && conn_sz > 0U) conn_out[0] = '\0';
    if (gen_out) *gen_out = 0;
    if (label_out && label_sz > 0U) label_out[0] = '\0';
    if (handle_out && handle_sz > 0U) handle_out[0] = '\0';
    if (ref_out && ref_sz > 0U) ref_out[0] = '\0';
    if (sha_out && sha_sz > 0U) sha_out[0] = '\0';
    if (ext == NULL) return false;

    const char *cid = "";
    int64_t cgen = 0;
    const char *lbl = ext->account_label;
    const char *hdl = ext->account_handle;
    const char *ref = ext->account_avatar_ref;
    const char *sha = ext->account_avatar_sha256;

    for (int i = 0; i < ext->connection_count; ++i) {
        if (ext->connections[i].connected && !ext->connections[i].retired) {
            cid = ext->connections[i].connection;
            cgen = ext->connections[i].generation;
            if (ext->connections[i].account_label[0] != '\0') lbl = ext->connections[i].account_label;
            if (ext->connections[i].account_handle[0] != '\0') hdl = ext->connections[i].account_handle;
            if (ext->connections[i].account_avatar_ref[0] != '\0') {
                ref = ext->connections[i].account_avatar_ref;
                sha = ext->connections[i].account_avatar_sha256;
            }
            break;
        }
    }
    if (st != NULL) {
        if (cid[0] == '\0' && strcmp(st->ext_active_id, ext->id) == 0 && st->ext_connection_id[0] != '\0') {
            cid = st->ext_connection_id;
            cgen = (int64_t)st->ext_page_session.connection_generation;
        }
        bool accts_match = (st->ext_accounts_ext_id[0] == '\0' || strcmp(st->ext_accounts_ext_id, ext->id) == 0);
        if (accts_match) {
            for (size_t i = 0U; i < st->ext_account_count; ++i) {
                if (!st->ext_accounts[i].active) continue;
                if (st->ext_accounts[i].label[0] != '\0') lbl = st->ext_accounts[i].label;
                if (st->ext_accounts[i].handle[0] != '\0') hdl = st->ext_accounts[i].handle;
                if (ref[0] == '\0' && st->ext_accounts[i].avatar_ref[0] != '\0') {
                    ref = st->ext_accounts[i].avatar_ref;
                    sha = st->ext_accounts[i].avatar_sha256;
                }
                break;
            }
        }
        if (ref[0] == '\0' && st->ext_active_avatar_ref[0] != '\0' &&
            (st->ext_active_id[0] == '\0' || strcmp(st->ext_active_id, ext->id) == 0)) {
            ref = st->ext_active_avatar_ref;
            sha = st->ext_active_avatar_sha256;
        }
    }

    if (conn_out && conn_sz > 0U) cat_copy(conn_out, conn_sz, cid);
    if (gen_out) *gen_out = cgen;
    if (label_out && label_sz > 0U) cat_copy(label_out, label_sz, lbl ? lbl : "");
    if (handle_out && handle_sz > 0U) cat_copy(handle_out, handle_sz, hdl ? hdl : "");
    if (ref_out && ref_sz > 0U) cat_copy(ref_out, ref_sz, ref ? ref : "");
    if (sha_out && sha_sz > 0U) cat_copy(sha_out, sha_sz, sha ? sha : "");
    return (cid[0] != '\0' || (lbl && lbl[0] != '\0') || (hdl && hdl[0] != '\0') || (ref && ref[0] != '\0'));
}

void mzt_account_initials(const char *label, const char *handle, char out[4]) {
    out[0] = '\0';
    const char *src = (label != NULL && label[0] != '\0') ? label : ((handle != NULL && handle[0] != '\0') ? handle : "");
    if (src[0] == '\0') return;
    while (*src == '@' || *src == ' ' || *src == '\t') ++src;
    char first = '\0';
    char second = '\0';
    bool in_word = false;
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0'; ++p) {
        bool alnum = ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9'));
        if (alnum) {
            if (!in_word) {
                char up = (*p >= 'a' && *p <= 'z') ? (char)(*p - 'a' + 'A') : (char)*p;
                if (first == '\0') first = up;
                else second = up;
                in_word = true;
            }
        } else if (*p == ' ' || *p == '\t' || *p == '-' || *p == '_' || *p == '.') {
            in_word = false;
        }
    }
    if (first != '\0') {
        out[0] = first;
        if (second != '\0') {
            out[1] = second;
            out[2] = '\0';
        } else {
            out[1] = '\0';
        }
    }
}

void mzt_ext_nav_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->ext_nav_count = 0;
}

bool mzt_ext_nav_push(mzt_ui *ui, const mzt_ext_nav_entry *entry) {
    if (ui == NULL || entry == NULL) return false;
    if (ui->ext_nav_count > 0) {
        const mzt_ext_nav_entry *top = &ui->ext_nav_stack[ui->ext_nav_count - 1];
        if (top->is_detail == entry->is_detail &&
            strcmp(top->service, entry->service) == 0 &&
            strcmp(top->item_type, entry->item_type) == 0 &&
            strcmp(top->key, entry->key) == 0 &&
            strcasecmp(top->kind, entry->kind) == 0 &&
            strcmp(top->title, entry->title) == 0) {
            return true;
        }
    }
    if (ui->ext_nav_count >= ui->ext_nav_cap) {
        int ncap = ui->ext_nav_cap == 0 ? 8 : ui->ext_nav_cap * 2;
        mzt_ext_nav_entry *arr = (mzt_ext_nav_entry *)realloc(ui->ext_nav_stack, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return false;
        ui->ext_nav_stack = arr;
        ui->ext_nav_cap = ncap;
    }
    ui->ext_nav_stack[ui->ext_nav_count++] = *entry;
    return true;
}

static mzt_ext_history *ext_history_for(mzt_ui *ui, const char *extension) {
    for (mzt_ext_history *h = ui->ext_histories; h != NULL; h = h->next) {
        if (strcmp(h->extension_id, extension) == 0) return h;
    }
    mzt_ext_history *h = calloc(1U, sizeof(*h));
    if (h == NULL) return NULL;
    cat_copy(h->extension_id, sizeof(h->extension_id), extension);
    h->next = ui->ext_histories;
    ui->ext_histories = h;
    return h;
}

static void ext_save_visit_scroll(mzt_ui *ui) {
    mzt_ext_history *h = ui->ext_history;
    if (h != NULL && h->count > 0U && !ui->ext_visit_pending && !ui->ext_visit_restoring) {
        h->visits[h->cursor].scroll_y = ui->ext_scroll_y;
    }
}

static bool ext_append_visit(mzt_ext_history *h, const mzt_ext_visit *visit) {
    size_t next = h->count == 0U ? 0U : h->cursor + 1U;
    if (next >= h->capacity) {
        size_t cap = h->capacity == 0U ? 8U : h->capacity * 2U;
        mzt_ext_visit *visits = realloc(h->visits, cap * sizeof(*visits));
        if (visits == NULL) return false;
        h->visits = visits;
        h->capacity = cap;
    }
    h->visits[next] = *visit;
    h->visits[next].entry.visit_index = next;
    h->cursor = next;
    h->count = next + 1U;
    return true;
}

static mzt_ext_visit ext_base_visit(const char *extension, int destination_index,
                                    const char *destination, const char *query) {
    mzt_ext_visit visit = {.parent = SIZE_MAX, .destination_index = destination_index};
    visit.entry.is_search = query != NULL && query[0] != '\0';
    cat_copy(visit.entry.extension_id, sizeof(visit.entry.extension_id), extension);
    cat_copy(visit.entry.destination, sizeof(visit.entry.destination),
             destination != NULL && destination[0] != '\0' ? destination : "home");
    cat_copy(visit.entry.query, sizeof(visit.entry.query), query);
    return visit;
}

static void ext_sync_visit(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st) {
    mzt_ext_history *h = ui->ext_history;
    if (h == NULL || h->count == 0U || st->conn != MZT_CONN_CONNECTED || st->ext_loading) return;
    if (st->ext_route_closed_err && ui->live_ext_retry_rev == st->extensions_push_rev) return;
    const mzt_ext_visit *visit = &h->visits[h->cursor];
    const mzt_ext_nav_entry *entry = &visit->entry;
    if (!st->ext_route_open || strcmp(st->ext_active_id, h->extension_id) != 0) {
        if (h->extension_id[0] == '\0') return;
        cat_copy(ui->live_ext_opened_id, sizeof(ui->live_ext_opened_id), h->extension_id);
        ui->live_ext_retry_rev = st->extensions_push_rev;
        bool quiet_reopen = !st->ext_route_open && !st->ext_route_closed_err &&
                            strcmp(st->ext_active_id, h->extension_id) == 0 &&
                            !st->ext_cached && (st->ext_item_count > 0U || st->ext_has_detail_root) &&
                            st->ext_route_reopen_attempts < 1;
        if (quiet_reopen && mzt_ipc_ext_catalogue_reopen(ipc)) {
            return;
        }
        ui->ext_visit_pending = true;
        ui->ext_visit_restoring = true;
        (void)mzt_ipc_ext_catalogue_open(ipc, h->extension_id, entry->destination);
        (void)mzt_ipc_ext_accounts_list(ipc, h->extension_id);
        return;
    }
    if (!ui->ext_visit_pending) {
        if (ui->ext_visit_restoring) ui->ext_scroll_y = visit->scroll_y;
        ui->ext_visit_restoring = false;
        return;
    }
    cat_copy(ui->live_ext_dest_sent, sizeof(ui->live_ext_dest_sent), entry->destination);
    ui->live_ext_subtab_sent = ui->ext_subtab;
    if ((entry->is_detail || entry->is_search) && strcmp(st->ext_destination, entry->destination) != 0) {
        (void)mzt_ipc_ext_catalogue_browse(ipc, entry->destination, NULL);
        return;
    }
    if (entry->is_detail) {
        if (entry->observed_account[0] &&
            (st->ext_cached || !st->ext_session_route[0] || strcmp(st->ext_route_id, st->ext_session_route) ||
             strcmp(entry->extension_id, st->ext_page_session.extension_id) ||
             strcmp(entry->observed_account, st->ext_page_session.connection_id) ||
             strcmp(entry->observed_account, st->ext_connection_id))) {
            ui->ext_visit_pending = ui->ext_visit_restoring = false;
            mzt_ui_set_notice(ui, "Switch to the playlist account in Extensions and try again.");
            mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
            return;
        }
        ui->ext_visit_pending = !mzt_ipc_ext_catalogue_detail(ipc, entry->service, entry->item_type,
                                                              entry->key, entry->kind);
    } else if (entry->is_search) {
        ui->ext_visit_pending = !mzt_ipc_ext_catalogue_search(ipc, entry->query, NULL);
    } else if (strcmp(st->ext_destination, entry->destination) != 0 ||
               st->ext_in_detail || st->ext_search_active_query[0] != '\0') {
        ui->ext_visit_pending = !mzt_ipc_ext_catalogue_browse(ipc, entry->destination, NULL);
    } else {
        ui->ext_visit_pending = false;
        ui->ext_visit_restoring = false;
        ui->ext_scroll_y = visit->scroll_y;
    }
}

static void ext_show_visit(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, bool request) {
    mzt_ext_history *h = ui->ext_history;
    const mzt_ext_visit *visit = &h->visits[h->cursor];
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    ui->ext_subtab = visit->destination_index;
    cat_copy(ui->ext_active_dest, sizeof(ui->ext_active_dest), visit->entry.destination);
    (void)p6_text_input_set_text(&ui->ext_search_input, visit->entry.query);
    if (visit->entry.query[0] != '\0') ui->ext_search_open = true;
    mzt_ext_search_sync_target(ui, ui->ext_search_open || ui->ext_search_input.focused || visit->entry.query[0] != '\0',
                               mzt_now_ms());
    ui->ext_scroll_y = visit->scroll_y;
    mzt_smooth_cancel(&ui->ext_smooth);
    mzt_ext_cancel_carousel_scrolls(ui);
    mzt_ext_sel_clear(ui);
    ui->ext_sort_col = MZT_CK_TRACK;
    ui->ext_sort_desc = false;
    ui->ext_page_ticket = 0;
    ush_paging_reset(&ui->ext_paging, 0);
    for (int i = 0; i < ui->ext_sec_scroll_cap; ++i)
        ush_paging_reset(&ui->ext_sec_scroll[i].paging, 0);

    mzt_ext_nav_clear(ui);
    for (size_t i = h->cursor; i != SIZE_MAX && h->visits[i].entry.is_detail; i = h->visits[i].parent) {
        if (!mzt_ext_nav_push(ui, &h->visits[i].entry)) break;
    }
    for (int i = 0, j = ui->ext_nav_count - 1; i < j; ++i, --j) {
        mzt_ext_nav_entry swap = ui->ext_nav_stack[i];
        ui->ext_nav_stack[i] = ui->ext_nav_stack[j];
        ui->ext_nav_stack[j] = swap;
    }

    ui->ext_visit_pending = request && st != NULL && st->conn == MZT_CONN_CONNECTED;
    ui->ext_visit_restoring = ui->ext_visit_pending;
    if (ui->ext_visit_pending) ext_sync_visit(ui, ipc, st);
}

static mzt_ext_history *ext_current_history(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui->ext_history != NULL) return ui->ext_history;
    const char *id = st != NULL && st->ext_active_id[0] != '\0'
        ? st->ext_active_id : ui->live_ext_opened_id;
    mzt_ext_history *h = ext_history_for(ui, id);
    if (h == NULL) return NULL;
    if (h->count == 0U) {
        const char *dest = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest
            : (st != NULL ? st->ext_destination : "home");
        mzt_ext_visit base = ext_base_visit(id, ui->ext_subtab, dest,
                                            st != NULL ? st->ext_search_active_query : NULL);
        base.scroll_y = ui->ext_scroll_y;
        if (!ext_append_visit(h, &base)) return NULL;
    }
    ui->ext_history = h;
    return h;
}

void mzt_ext_visit_destination(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                               const char *extension, int dest_index, const char *dest, bool resume) {
    if (ui->ext_history == NULL && ui->view == MZT_VIEW_EXTENSIONS) (void)ext_current_history(ui, st);
    ext_save_visit_scroll(ui);
    mzt_ext_history *h = ext_history_for(ui, extension);
    if (h == NULL) return;
    mzt_ext_visit visit = ext_base_visit(extension, dest_index, dest, NULL);
    if (!resume || h->count == 0U) {
        const mzt_ext_nav_entry *current = h->count > 0U ? &h->visits[h->cursor].entry : NULL;
        if (current == NULL || current->is_detail || current->is_search ||
            strcmp(current->destination, visit.entry.destination) != 0) {
            if (!ext_append_visit(h, &visit)) return;
        }
    }
    ui->ext_history = h;
    ext_show_visit(ui, ipc, st, true);
}

void mzt_ext_visit_search(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, const char *query) {
    mzt_ext_history *h = ext_current_history(ui, st);
    if (h == NULL) return;
    ext_save_visit_scroll(ui);
    const mzt_ext_visit *current = &h->visits[h->cursor];
    mzt_ext_visit visit = ext_base_visit(h->extension_id, current->destination_index,
                                         current->entry.destination, query);
    if (current->entry.is_detail || strcmp(current->entry.query, visit.entry.query) != 0) {
        if (!ext_append_visit(h, &visit)) return;
    }
    ext_show_visit(ui, ipc, st, true);
}

void mzt_ext_visit_detail(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, const mzt_ext_item *item) {
    if (item->key[0] == '\0') return;
    mzt_ext_history *h = ext_current_history(ui, st);
    if (h == NULL) return;
    const mzt_ext_visit *current = &h->visits[h->cursor];
    if (current->entry.is_detail && strcmp(current->entry.service, item->service) == 0 &&
        strcmp(current->entry.item_type, item->item_type) == 0 && strcmp(current->entry.key, item->key) == 0) return;
    ext_save_visit_scroll(ui);
    mzt_ext_visit visit = *current;
    visit.parent = h->cursor;
    visit.scroll_y = 0.0;
    visit.entry.is_detail = true;
    cat_copy(visit.entry.service, sizeof(visit.entry.service), item->service);
    cat_copy(visit.entry.item_type, sizeof(visit.entry.item_type), item->item_type);
    cat_copy(visit.entry.key, sizeof(visit.entry.key), item->key);
    cat_copy(visit.entry.kind, sizeof(visit.entry.kind), item->kind);
    cat_copy(visit.entry.title, sizeof(visit.entry.title), item->title);
    cat_copy(visit.entry.artist, sizeof(visit.entry.artist),
             item->artist[0] != '\0' ? item->artist : item->artist_name);
    cat_copy(visit.entry.artwork_ref, sizeof(visit.entry.artwork_ref), item->artwork_ref);
    cat_copy(visit.entry.artwork_sha256, sizeof(visit.entry.artwork_sha256), item->artwork_sha256);
    cat_copy(visit.entry.artwork_handle, sizeof(visit.entry.artwork_handle), item->artwork_handle);
    cat_copy(visit.entry.recording_id, sizeof(visit.entry.recording_id), item->recording_id);
    cat_copy(visit.entry.release_id, sizeof(visit.entry.release_id), item->release_id);
    mzt_ext_format_art_key(st, item, visit.entry.artwork_key);
    visit.entry.has_preview = true;
    if (ext_append_visit(h, &visit)) ext_show_visit(ui, ipc, st, true);
}

void mzt_ext_visit_step(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, bool forward) {
    mzt_ext_history *h = ui->ext_history;
    if (h == NULL || h->count == 0U ||
        (forward ? h->cursor + 1U >= h->count : h->cursor == 0U)) return;
    ext_save_visit_scroll(ui);
    h->cursor = forward ? h->cursor + 1U : h->cursor - 1U;
    ext_show_visit(ui, ipc, st, true);
}

void mzt_ext_visit_crumb(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, int crumb) {
    mzt_ext_history *h = ui->ext_history;
    if (h == NULL || h->count == 0U) return;
    size_t index = h->cursor;
    if (crumb < 0) {
        while (h->visits[index].parent != SIZE_MAX) index = h->visits[index].parent;
    } else if (crumb < ui->ext_nav_count) {
        index = ui->ext_nav_stack[crumb].visit_index;
    }
    if (index == h->cursor || index >= h->count) return;
    ext_save_visit_scroll(ui);
    mzt_ext_visit ancestor = h->visits[index];
    if (ext_append_visit(h, &ancestor)) ext_show_visit(ui, ipc, st, true);
}

bool mzt_ext_sec_is_collapsed(const mzt_ui *ui, int sec_idx) {
    if (ui == NULL || sec_idx < 0 || sec_idx >= ui->ext_sec_collapsed_cap || ui->ext_sec_collapsed == NULL) {
        return false;
    }
    return ui->ext_sec_collapsed[sec_idx];
}

void mzt_ext_sec_toggle_collapsed(mzt_ui *ui, int sec_idx) {
    if (ui == NULL || sec_idx < 0) return;
    if (sec_idx >= ui->ext_sec_collapsed_cap) {
        int ncap = ui->ext_sec_collapsed_cap == 0 ? 16 : ui->ext_sec_collapsed_cap;
        while (ncap <= sec_idx) ncap *= 2;
        bool *arr = (bool *)realloc(ui->ext_sec_collapsed, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return;
        memset(arr + ui->ext_sec_collapsed_cap, 0, (size_t)(ncap - ui->ext_sec_collapsed_cap) * sizeof(*arr));
        ui->ext_sec_collapsed = arr;
        ui->ext_sec_collapsed_cap = ncap;
    }
    ui->ext_sec_collapsed[sec_idx] = !ui->ext_sec_collapsed[sec_idx];
    if (ui->ext_sec_collapsed[sec_idx] && sec_idx < ui->ext_sec_scroll_cap) {
        mzt_ext_carousel_scroll *scroll = &ui->ext_sec_scroll[sec_idx];
        mzt_smooth_cancel(&scroll->smooth);
        (void)mzt_overlay_sb_h_mouse_up(&scroll->sb);
    }
}

double mzt_ext_sec_get_scroll_x(const mzt_ui *ui, int sec_idx) {
    if (ui == NULL || sec_idx < 0 || sec_idx >= ui->ext_sec_scroll_cap) return 0.0;
    return ui->ext_sec_scroll[sec_idx].x;
}

double mzt_ext_sec_get_max_scroll_x(const mzt_ui *ui, int sec_idx) {
    if (ui == NULL || sec_idx < 0 || sec_idx >= ui->ext_sec_scroll_cap) return 0.0;
    return ui->ext_sec_scroll[sec_idx].max;
}

void mzt_ext_sec_set_scroll_x(mzt_ui *ui, int sec_idx, double scroll_x, double max_scroll_x) {
    if (ui == NULL || sec_idx < 0) return;
    if (sec_idx >= ui->ext_sec_scroll_cap) {
        int ncap = ui->ext_sec_scroll_cap == 0 ? 16 : ui->ext_sec_scroll_cap;
        while (ncap <= sec_idx) ncap *= 2;
        mzt_ext_carousel_scroll *sections = realloc(ui->ext_sec_scroll, (size_t)ncap * sizeof(*sections));
        if (sections == NULL) return;
        memset(sections + ui->ext_sec_scroll_cap, 0,
               (size_t)(ncap - ui->ext_sec_scroll_cap) * sizeof(*sections));
        ui->ext_sec_scroll = sections;
        ui->ext_sec_scroll_cap = ncap;
    }
    mzt_ext_carousel_scroll *scroll = &ui->ext_sec_scroll[sec_idx];
    double max = fmax(0.0, max_scroll_x);
    if (max != scroll->max || scroll_x != scroll->x) mzt_smooth_cancel(&scroll->smooth);
    scroll->max = max;
    scroll->x = fmin(max, fmax(0.0, scroll_x));
}

mzt_overlay_scrollbar *mzt_ext_sec_get_sb(mzt_ui *ui, int sec_idx) {
    if (ui == NULL || sec_idx < 0 || sec_idx >= ui->ext_sec_scroll_cap) return NULL;
    return &ui->ext_sec_scroll[sec_idx].sb;
}

void mzt_ext_carousel_scroll_by(mzt_ui *ui, int sec_idx, double delta_px, bool immediate, double now_ms) {
    if (sec_idx < 0 || sec_idx >= ui->ext_sec_scroll_cap) return;
    mzt_ext_carousel_scroll *scroll = &ui->ext_sec_scroll[sec_idx];
    if (scroll->sb.dragging || scroll->max <= 0.0) return;
    if (scroll->smooth.core == NULL) mzt_smooth_init(&scroll->smooth);
    (void)mzt_smooth_apply_wheel(&scroll->smooth, &scroll->x, delta_px,
                                 immediate || ui->system_reduced_motion, scroll->max, now_ms);
}

static int size_t_cmp(const void *a, const void *b) {
    size_t x = *(const size_t *)a;
    size_t y = *(const size_t *)b;
    return (x > y) - (x < y);
}

void mzt_ush_selection_restore(ush_selection *sel, const size_t *rows, size_t count,
                               size_t total, int anchor, int focus) {
    if (sel == NULL) return;
    ush_selection_clear(sel);
    if (rows == NULL || count == 0U || total == 0U) return;
    size_t *sorted = (size_t *)malloc(count * sizeof(*sorted));
    if (sorted == NULL) return;
    size_t n = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (rows[i] < total) sorted[n++] = rows[i];
    }
    if (n == 0U) {
        free(sorted);
        return;
    }
    qsort(sorted, n, sizeof(*sorted), size_t_cmp);
    size_t uniq = 0U;
    for (size_t i = 0U; i < n; ++i) {
        if (uniq == 0U || sorted[i] != sorted[uniq - 1U]) sorted[uniq++] = sorted[i];
    }
    bool contiguous = (sorted[uniq - 1U] - sorted[0] + 1U == uniq);
    if (contiguous && anchor >= 0 && focus >= 0 &&
        (((size_t)anchor == sorted[0] && (size_t)focus == sorted[uniq - 1U]) ||
         ((size_t)anchor == sorted[uniq - 1U] && (size_t)focus == sorted[0]))) {
        (void)ush_selection_click(sel, (size_t)anchor, total, USH_MOD_NONE);
        if (focus != anchor) {
            (void)ush_selection_click(sel, (size_t)focus, total, USH_MOD_SHIFT);
        }
        free(sorted);
        return;
    }
    bool focus_in_set = false;
    for (size_t i = 0U; i < uniq; ++i) {
        if (focus >= 0 && sorted[i] == (size_t)focus) {
            focus_in_set = true;
            continue;
        }
        (void)ush_selection_click(sel, sorted[i], total, USH_MOD_CTRL);
    }
    if (focus_in_set) {
        (void)ush_selection_click(sel, (size_t)focus, total, USH_MOD_CTRL);
    }
    free(sorted);
}

struct mzt_ext_sel_key {
    char identity[65];
    char occurrence[513];
    char key[513];
    char title[192];
    char artist[192];
    int identity_ordinal;
    int key_ordinal;
};

static int ext_match_sel_key(const struct mzt_ext_sel_key *old_k,
                             const struct mzt_ext_sel_key *new_keys, size_t new_n,
                             bool *claimed, bool consume) {
    if (old_k == NULL || new_keys == NULL || new_n == 0U) return -1;
    /* 1. Exact occurrence_key match (preferred for playlists with duplicates). */
    if (old_k->occurrence[0] != '\0') {
        int fallback = -1;
        for (size_t i = 0U; i < new_n; ++i) {
            if (claimed != NULL && claimed[i]) continue;
            if (strcmp(new_keys[i].occurrence, old_k->occurrence) != 0) continue;
            if (new_keys[i].identity_ordinal == old_k->identity_ordinal) {
                if (consume && claimed != NULL) claimed[i] = true;
                return (int)i;
            }
            if (fallback < 0) fallback = (int)i;
        }
        if (fallback >= 0) {
            if (consume && claimed != NULL) claimed[fallback] = true;
            return fallback;
        }
    }
    /* 2. Stable catalogue identity (matches across disk-cached -> live and live -> live). */
    if (old_k->identity[0] != '\0') {
        int fallback = -1;
        for (size_t i = 0U; i < new_n; ++i) {
            if (claimed != NULL && claimed[i]) continue;
            if (strcmp(new_keys[i].identity, old_k->identity) != 0) continue;
            if (new_keys[i].identity_ordinal == old_k->identity_ordinal) {
                if (consume && claimed != NULL) claimed[i] = true;
                return (int)i;
            }
            if (fallback < 0) fallback = (int)i;
        }
        if (fallback >= 0) {
            if (consume && claimed != NULL) claimed[fallback] = true;
            return fallback;
        }
    }
    /* 3. Item key fallback when occurrence_key changed across a live refresh. */
    if (old_k->key[0] != '\0') {
        int fallback = -1;
        for (size_t i = 0U; i < new_n; ++i) {
            if (claimed != NULL && claimed[i]) continue;
            if (strcmp(new_keys[i].key, old_k->key) != 0) continue;
            if (new_keys[i].key_ordinal == old_k->key_ordinal) {
                if (consume && claimed != NULL) claimed[i] = true;
                return (int)i;
            }
            if (fallback < 0) fallback = (int)i;
        }
        if (fallback >= 0) {
            if (consume && claimed != NULL) claimed[fallback] = true;
            return fallback;
        }
    }
    /* 4. Title + artist fallback for keyless rows. */
    if (old_k->title[0] != '\0') {
        for (size_t i = 0U; i < new_n; ++i) {
            if (claimed != NULL && claimed[i]) continue;
            if (strcmp(new_keys[i].title, old_k->title) == 0 &&
                strcmp(new_keys[i].artist, old_k->artist) == 0) {
                if (consume && claimed != NULL) claimed[i] = true;
                return (int)i;
            }
        }
    }
    return -1;
}

/* Numbers rows with the same key or identity from 0 in row order. */
static bool ext_number_repeats(struct mzt_ext_sel_key *keys, size_t count, bool by_key) {
    size_t cap = 16U;
    while (cap / 2U < count) cap *= 2U;
    size_t *latest = (size_t *)calloc(cap, sizeof(*latest)); /* Row + 1 of the last equal text. */
    if (latest == NULL) return false;
    for (size_t i = 0U; i < count; ++i) {
        const char *text = by_key ? keys[i].key : keys[i].identity;
        if (text[0] == '\0') continue;
        uint64_t hash = ui_fnv1a64_bytes(text, strlen(text));
        size_t slot = (size_t)(hash ^ (hash >> 32)) & (cap - 1U);
        while (latest[slot] != 0U) {
            const struct mzt_ext_sel_key *other = &keys[latest[slot] - 1U];
            if (strcmp(by_key ? other->key : other->identity, text) == 0) {
                if (by_key) keys[i].key_ordinal = other->key_ordinal + 1;
                else keys[i].identity_ordinal = other->identity_ordinal + 1;
                break;
            }
            slot = (slot + 1U) & (cap - 1U);
        }
        latest[slot] = i + 1U;
    }
    free(latest);
    return true;
}

void mzt_ext_sync_selection(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL || st == NULL || ui->ext_sel == NULL) return;
    if (ui->ext_item_keys_rev == st->ext_items_rev &&
        ui->ext_item_keys_content == st->ext_content_id) {
        return;
    }
    const size_t new_n = st->ext_item_count;
    struct mzt_ext_sel_key *new_keys = new_n > 0U
        ? (struct mzt_ext_sel_key *)calloc(new_n, sizeof(*new_keys))
        : NULL;
    if (new_n > 0U && new_keys == NULL) return;

    for (size_t i = 0U; i < new_n; ++i) {
        const mzt_ext_item *it = &st->ext_items[i];
        mzt_catalogue_identity(it, new_keys[i].identity);
        cat_copy(new_keys[i].occurrence, sizeof(new_keys[i].occurrence), it->occurrence_key);
        cat_copy(new_keys[i].key, sizeof(new_keys[i].key), it->key);
        cat_copy(new_keys[i].title, sizeof(new_keys[i].title), it->title);
        cat_copy(new_keys[i].artist, sizeof(new_keys[i].artist), it->artist);
    }
    if (!ext_number_repeats(new_keys, new_n, false) || !ext_number_repeats(new_keys, new_n, true)) {
        free(new_keys);
        return;
    }

    bool same_view = (ui->ext_item_keys != NULL &&
                      ui->ext_item_keys_content == st->ext_content_id &&
                      st->ext_content_id != 0ULL);
    if (same_view) {
        size_t old_sel_n = 0U;
        const size_t *old_sel_ptr = ush_selection_indices(ui->ext_sel, &old_sel_n);
        int old_focus = mzt_ext_sel_focus(ui);
        int old_anchor = mzt_ext_sel_anchor(ui);
        if (old_sel_n > 0U || old_focus >= 0 || old_anchor >= 0) {
            size_t *old_rows = old_sel_n > 0U ? (size_t *)malloc(old_sel_n * sizeof(*old_rows)) : NULL;
            size_t *new_rows = old_sel_n > 0U ? (size_t *)malloc(old_sel_n * sizeof(*new_rows)) : NULL;
            bool *claimed = new_n > 0U ? (bool *)calloc(new_n, sizeof(*claimed)) : NULL;
            if ((old_sel_n == 0U || (old_rows != NULL && new_rows != NULL)) &&
                (new_n == 0U || claimed != NULL)) {
                if (old_sel_n > 0U) memcpy(old_rows, old_sel_ptr, old_sel_n * sizeof(*old_rows));
                size_t kept = 0U;
                int new_focus = -1;
                int new_anchor = -1;
                for (size_t i = 0U; i < old_sel_n; ++i) {
                    size_t orow = old_rows[i];
                    if (orow >= ui->ext_item_keys_count) continue;
                    int nrow = ext_match_sel_key(&ui->ext_item_keys[orow], new_keys, new_n, claimed, true);
                    if (nrow >= 0) {
                        new_rows[kept++] = (size_t)nrow;
                        if ((int)orow == old_focus) new_focus = nrow;
                        if ((int)orow == old_anchor) new_anchor = nrow;
                    }
                }
                if (new_focus < 0 && old_focus >= 0 && (size_t)old_focus < ui->ext_item_keys_count) {
                    new_focus = ext_match_sel_key(&ui->ext_item_keys[old_focus], new_keys, new_n, NULL, false);
                }
                if (new_anchor < 0 && old_anchor >= 0 && (size_t)old_anchor < ui->ext_item_keys_count) {
                    new_anchor = ext_match_sel_key(&ui->ext_item_keys[old_anchor], new_keys, new_n, NULL, false);
                }
                if (new_focus < 0 && kept > 0U) new_focus = (int)new_rows[0];
                if (new_anchor < 0) new_anchor = new_focus;
                mzt_ush_selection_restore(ui->ext_sel, new_rows, kept, new_n, new_anchor, new_focus);
                ui->ext_sel_anchor = kept > 0U ? new_anchor : -1;
                ui->ext_sel_focus = kept > 0U ? new_focus : -1;
            }
            free(old_rows);
            free(new_rows);
            free(claimed);
        }
    }

    free(ui->ext_item_keys);
    ui->ext_item_keys = new_keys;
    ui->ext_item_keys_count = new_n;
    ui->ext_item_keys_rev = st->ext_items_rev;
    ui->ext_item_keys_content = st->ext_content_id;
}

/* Measure actual layout on both sides of the refresh, including sort, folds
 * and grid wrapping. Repeated identities use their visual occurrence. */
void mzt_ext_cache_layout(mzt_ui *ui, const mzt_ipc_state *st) {
    ui->ext_cache_repaint = false;
    mzt_ext_sync_selection(ui, st);
    bool have_keys = ui->ext_item_keys && ui->ext_item_keys_count == st->ext_item_count &&
                     ui->ext_item_keys_rev == st->ext_items_rev && ui->ext_item_keys_content == st->ext_content_id;
    if (st->ext_cached || st->ext_saved_tail) {
        ui->ext_cache_content = st->ext_content_id;
        ui->ext_cache_anchor[0] = 0;
        if (ui->ext_scroll_y <= 0.0) return;
        double bottom = ui->ext_scroll_y + ui->ext_last_vp_h;
        int pos = ui->ext_vis_order_count - 1;
        while (pos >= 0 && ui->ext_vis_order_y[pos] >= bottom) --pos;
        if (pos < 0 || (size_t)ui->ext_vis_order[pos] >= st->ext_item_count) return;
        mzt_catalogue_identity(&st->ext_items[ui->ext_vis_order[pos]], ui->ext_cache_anchor);
        ui->ext_cache_offset = ui->ext_vis_order_y[pos] - ui->ext_scroll_y;
        ui->ext_cache_ordinal = 0;
        for (int i = 0; i < pos; ++i) {
            size_t row = (size_t)ui->ext_vis_order[i];
            if (row >= st->ext_item_count) continue;
            const char *id = have_keys ? ui->ext_item_keys[row].identity : st->ext_items[row].display_identity;
            if (!strcmp(id, ui->ext_cache_anchor)) ++ui->ext_cache_ordinal;
        }
        return;
    }
    if (!ui->ext_cache_content || ui->ext_cache_content != st->ext_content_id) return;
    ui->ext_cache_content = 0;
    if (!ui->ext_cache_anchor[0]) return;
    for (int i = 0; i < ui->ext_vis_order_count; ++i) {
        size_t row = (size_t)ui->ext_vis_order[i];
        if (row >= st->ext_item_count) continue;
        char identity[65];
        if (!have_keys) mzt_catalogue_identity(&st->ext_items[row], identity);
        const char *id = have_keys ? ui->ext_item_keys[row].identity : identity;
        if (strcmp(id, ui->ext_cache_anchor) || ui->ext_cache_ordinal-- > 0) continue;
        double y = fmin(ui->last_ext_max_scroll, fmax(0.0, ui->ext_vis_order_y[i] - ui->ext_cache_offset));
        ui->ext_cache_repaint = fabs(y - ui->ext_scroll_y) > 0.01;
        ui->ext_scroll_y = y;
        break;
    }
}

static bool ext_is_tier_a_browse(const mzt_ipc_state *st) {
    if (st == NULL || st->ext_in_detail || st->ext_search_active_query[0] != '\0') return false;
    return strcasecmp(st->ext_destination, "home") == 0 ||
           strcasecmp(st->ext_destination, "explore") == 0;
}

void mzt_ext_search_sync_target(mzt_ui *ui, bool open, double now_ms) {
    if (ui == NULL) return;
    float tgt = open ? 1.0f : 0.0f;
    if (ui->system_reduced_motion) {
        ui->ext_search_anim_t = tgt;
        ui->ext_search_anim_from = tgt;
        ui->ext_search_anim_target = tgt;
        ui->ext_search_anim_start_ms = now_ms;
        ui->ext_search_anim_active = false;
        return;
    }
    if (ui->ext_search_anim_active && fabsf(ui->ext_search_anim_target - tgt) < 0.001f) {
        return;
    }
    if (!ui->ext_search_anim_active && fabsf(ui->ext_search_anim_t - tgt) < 0.001f) {
        ui->ext_search_anim_target = tgt;
        return;
    }
    ui->ext_search_anim_from = ui->ext_search_anim_t;
    ui->ext_search_anim_target = tgt;
    ui->ext_search_anim_start_ms = now_ms;
    ui->ext_search_anim_active = true;
}

float mzt_ext_search_pill_width(const mzt_ui *ui) {
    const float collapsed_w = 28.0f;
    const float expanded_w = 220.0f;
    if (ui == NULL) return collapsed_w;
    float t = ui->ext_search_anim_t;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return floorf(collapsed_w + (expanded_w - collapsed_w) * t + 0.5f);
}

const char *mzt_ext_refresh_label(const mzt_ipc_state *st, char *buf, size_t size) {
    (void)buf;
    (void)size;
    if (!st->ext_cached && !st->ext_saved_tail) return NULL;
    bool failed = st->ext_detail_load_failed && !st->ext_loading;
    if (!mzt_ext_is_finite_detail(st)) {
        if (st->ext_saved_tail) return st->ext_loading ? "Refreshing..." : "Saved view";
        if (st->ext_loading) return "Refreshing saved view...";
        return st->ext_cached_complete ? "Saved view" : "Partial saved view";
    }
    if (failed && st->ext_cached) return "Saved view only";
    if (failed) return "Refresh failed";
    return "Refreshing...";
}

const char *mzt_ext_page_label(const mzt_ipc_state *st, const mzt_ext_section *shelf) {
    bool loading = st->ext_loading && !st->ext_quiet_refresh;
    if (shelf != NULL) {
        if (loading) return "Loading more...";
        if (shelf->load_failed) return "Retry";
        return "Load more...";
    }
    if (loading) {
        if (st->ext_in_detail && st->ext_detail_dynamic) return "Adding recommended tracks...";
        if (!st->ext_in_detail) return "Loading next page...";
        return "Loading more tracks...";
    }
    if (st->ext_cursor_expired) return "Refresh";
    if (st->ext_detail_load_failed) return "Retry";
    if (st->ext_in_detail && st->ext_detail_dynamic) return "Add recommended tracks";
    if (!st->ext_in_detail) return "Load next page";
    return "Load more tracks";
}

static ush_paging *ext_page_control(mzt_ui *ui, int section) {
    return section < 0 ? &ui->ext_paging : &ui->ext_sec_scroll[section].paging;
}

static const char *ext_cursor(const mzt_ipc_state *st, int section) {
    if (section < 0) return st->ext_has_more ? st->ext_next_cursor : "";
    if ((size_t)section >= st->ext_section_count || !st->ext_sections[section].has_more) return "";
    return st->ext_sections[section].next_cursor;
}

static ush_paging_input ext_page_geometry(mzt_ui *ui, const mzt_ipc_state *st, int section,
                                           double velocity, bool manual) {
    const mzt_ext_carousel_scroll *shelf = section < 0 ? NULL : &ui->ext_sec_scroll[section];
    const mzt_smooth_scroller *smooth = shelf ? &shelf->smooth : &ui->ext_smooth;
    double remaining = shelf ? shelf->max - shelf->x : ui->last_ext_real_max_scroll - ui->ext_scroll_y;
    double pending = smooth->core ? ush_scroll_pending_distance(smooth->core) : 0.0;
    bool failed = shelf ? (size_t)section >= st->ext_section_count || st->ext_sections[section].load_failed
                        : st->ext_detail_load_failed;
    bool automatic = !st->ext_detail_dynamic && !failed &&
        (!st->ext_in_detail || !strcmp(st->ext_collection_kind, "finite"));
    bool finite_detail = section < 0 && mzt_ext_is_finite_detail(st);
    return (ush_paging_input){
        .content_id = st->ext_content_id,
        .remaining_px = fmax(0.0, remaining - fmax(0.0, pending)),
        .viewport_px = shelf ? shelf->viewport : ui->ext_last_vp_h,
        .velocity_px_per_sec = velocity,
        .has_more = (manual || automatic) && ext_cursor(st, section)[0] != '\0',
        .lead_viewports = finite_detail ? 1.75 : 0.0,
        .max_lead_viewports = finite_detail ? 3.75 : 0.0,
    };
}

static void ext_page_dispatch(mzt_ui *ui, mzt_ipc *ipc, int section, uint64_t ticket,
                              const ush_paging_input *geometry) {
    if (!ticket) return;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!mzt_ipc_ext_catalogue_more(ipc, section)) {
        (void)ush_paging_settle(ext_page_control(ui, section), geometry, ticket, false);
        mzt_ui_set_notice(ui, "Could not load more. Try again.");
        return;
    }
    if (geometry->content_id != st->ext_content_id) {
        /* An expired cursor restarts from the first page on explicit Refresh. */
        ush_paging_reset(ext_page_control(ui, section), st->ext_content_id);
        mzt_ext_sel_clear(ui);
        ui->ext_scroll_y = 0.0;
        mzt_smooth_cancel(&ui->ext_smooth);
        return;
    }
    ui->ext_page_section = section;
    ui->ext_page_ticket = ticket;
    ui->ext_page_start_count = st->ext_item_count;
    ui->ext_page_measured = false;
}

static void ext_page_pause(mzt_ui *ui) {
    if (!ui->ext_page_ticket) return;
    ush_paging *control = ext_page_control(ui, ui->ext_page_section);
    ush_paging_input input = {.content_id = control->content_id};
    (void)ush_paging_update(control, &input, USH_PAGING_PASSIVE);
}

void mzt_ext_page_input(mzt_ui *ui, mzt_ipc *ipc, int section, double delta, bool manual) {
    const mzt_ipc_state *st = ipc ? mzt_ipc_get_state(ipc) : NULL;
    if (st && (st->ext_cached || (manual && st->ext_saved_tail && st->ext_detail_load_failed))) {
        if (manual && section < 0 && st->ext_detail_load_failed && !st->ext_loading
            && ui->view == MZT_VIEW_EXTENSIONS && !ui->ext_visit_pending && !mzt_has_any_overlay(ui)) {
            if (st->ext_route_open) {
                (void)mzt_ipc_ext_catalogue_more(ipc, -1);
            } else if (st->ext_active_id[0] != '\0') {
                (void)mzt_ipc_ext_catalogue_open(ipc, st->ext_active_id, st->ext_destination);
            }
        }
        return;
    }
    if (!st || !st->ext_route_open || ui->view != MZT_VIEW_EXTENSIONS ||
        ui->ext_visit_pending || ui->ext_visit_restoring || ui->ext_scroll_restore ||
        ui->ext_paging.content_id != st->ext_content_id || mzt_has_any_overlay(ui) ||
        (!manual && delta == 0.0)) return;
    if (ui->ext_page_ticket && (manual || section != ui->ext_page_section)) ext_page_pause(ui);
    if (manual && ui->ext_page_measured) mzt_ext_page_sync(ui, ipc);
    if ((st->ext_loading && !ui->ext_page_ticket) || (ui->ext_page_ticket && section != ui->ext_page_section)) return;
    if (section >= ui->ext_sec_scroll_cap) {
        if (!manual || (size_t)section >= st->ext_section_count) return;
        mzt_ext_sec_set_scroll_x(ui, section, 0.0, 0.0);
        if (section >= ui->ext_sec_scroll_cap) return;
    }
    double now = mzt_now_ms();
    double elapsed = now - ui->ext_input_ms;
    double velocity = ui->ext_input_ms > 0 && ui->ext_input_section == section &&
        elapsed > 0 && elapsed <= 250.0 && delta > 0 ? 1000.0 * delta / elapsed : 0.0;
    ui->ext_input_ms = delta > 0 ? now : 0;
    ui->ext_input_section = section;
    ush_paging_input input = ext_page_geometry(ui, st, section, velocity, manual);
    ush_paging_event event = manual ? USH_PAGING_MANUAL :
        delta > 0.0 ? USH_PAGING_TOWARD_END : USH_PAGING_REVERSE;
    uint64_t ticket = ush_paging_update(ext_page_control(ui, section), &input, event);
    ext_page_dispatch(ui, ipc, section, ticket, &input);
}

/* A successful append needs the new extent before the one permitted follow-up. */
void mzt_ext_page_layout(mzt_ui *ui, const mzt_ipc_state *st, const gishur_box *viewport) {
    if (ui->ext_paging.content_id != st->ext_content_id || !st->ext_route_open) {
        ui->ext_page_ticket = 0;
        ui->ext_input_ms = 0;
        if (!st->ext_route_open) ui->ext_eager_content_id = 0;
        ush_paging_reset(&ui->ext_paging, st->ext_content_id);
        for (int i = 0; i < ui->ext_sec_scroll_cap; ++i)
            ush_paging_reset(&ui->ext_sec_scroll[i].paging, st->ext_content_id);
    }
    if (ui->ext_page_width != viewport->width || ui->ext_page_height != viewport->height ||
        ui->ext_visit_restoring || ui->ext_scroll_restore || mzt_has_any_overlay(ui)) ext_page_pause(ui);
    ui->ext_page_width = viewport->width;
    ui->ext_page_height = viewport->height;
    ui->ext_page_measured = ui->ext_page_ticket && !st->ext_loading;
}

void mzt_ext_page_sync(mzt_ui *ui, mzt_ipc *ipc) {
    const mzt_ipc_state *st = ipc ? mzt_ipc_get_state(ipc) : NULL;
    if (!st) return;
    if (ui->ext_page_ticket && ui->ext_page_measured) {
        if (ui->ext_paging.content_id != st->ext_content_id || st->ext_loading) return;
        int section = ui->ext_page_section;
        if (ui->view != MZT_VIEW_EXTENSIONS || ui->ext_visit_pending || ui->ext_visit_restoring ||
            mzt_has_any_overlay(ui) || !st->ext_route_open || st->ext_cached ||
            (section >= 0 && mzt_ext_sec_is_collapsed(ui, section))) ext_page_pause(ui);
        ush_paging_input input = ext_page_geometry(ui, st, section, 0.0, false);
        bool progress = st->ext_item_count > ui->ext_page_start_count;
        uint64_t next = ush_paging_settle(ext_page_control(ui, section), &input, ui->ext_page_ticket, progress);
        ui->ext_page_ticket = 0;
        ext_page_dispatch(ui, ipc, section, next, &input);
        return;
    }
    if (ui->ext_page_ticket) return;
    /* Tier A: bounded short browse feeds (Home, Explore) eagerly fetch at most one follow-up page. */
    if (ext_is_tier_a_browse(st) &&
        st->ext_content_id != 0ULL &&
        ui->ext_eager_content_id != st->ext_content_id &&
        ui->ext_paging.content_id == st->ext_content_id &&
        ui->view == MZT_VIEW_EXTENSIONS &&
        !ui->ext_visit_pending && !ui->ext_visit_restoring && !ui->ext_scroll_restore &&
        !mzt_has_any_overlay(ui) &&
        st->ext_route_open && !st->ext_cached &&
        st->ext_has_more && st->ext_next_cursor[0] != '\0' &&
        !st->ext_loading && !st->ext_detail_load_failed && !st->ext_cursor_expired) {
        ui->ext_eager_content_id = st->ext_content_id;
        (void)mzt_ipc_ext_catalogue_more(ipc, -1);
    }
}

void mzt_ext_cancel_carousel_scrolls(mzt_ui *ui) {
    for (int i = 0; i < ui->ext_sec_scroll_cap; ++i) {
        mzt_ext_carousel_scroll *scroll = &ui->ext_sec_scroll[i];
        mzt_smooth_cancel(&scroll->smooth);
        (void)mzt_overlay_sb_h_mouse_up(&scroll->sb);
    }
}

void mzt_ext_carousels_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->ext_carousel_count = 0;
}

bool mzt_ext_carousels_push(mzt_ui *ui, int sec_idx, const gishur_box *rect) {
    if (ui == NULL || rect == NULL) return false;
    if (ui->ext_carousel_count >= ui->ext_carousel_cap) {
        int ncap = ui->ext_carousel_cap == 0 ? 8 : ui->ext_carousel_cap * 2;
        mzt_ext_carousel_zone *arr = (mzt_ext_carousel_zone *)realloc(ui->ext_carousels, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return false;
        ui->ext_carousels = arr;
        ui->ext_carousel_cap = ncap;
    }
    ui->ext_carousels[ui->ext_carousel_count++] = (mzt_ext_carousel_zone){
        .sec_idx = sec_idx,
        .rect = *rect,
    };
    return true;
}

int mzt_ext_carousel_at(const mzt_ui *ui, float mx, float my) {
    if (ui == NULL || ui->ext_carousels == NULL) return -1;
    for (int i = ui->ext_carousel_count - 1; i >= 0; --i) {
        if (mzt_point_in_box(mx, my, &ui->ext_carousels[i].rect)) {
            return ui->ext_carousels[i].sec_idx;
        }
    }
    return -1;
}

void mzt_ext_vis_art_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->ext_vis_art_count = 0;
}

bool mzt_ext_vis_art_push(mzt_ui *ui, int item_index, int size_px, bool is_detail) {
    if (ui == NULL) return false;
    for (int i = 0; i < ui->ext_vis_art_count; ++i) {
        if (ui->ext_vis_art[i].item_index == item_index &&
            ui->ext_vis_art[i].size_px == size_px &&
            ui->ext_vis_art[i].is_detail == is_detail) {
            return true;
        }
    }
    if (ui->ext_vis_art_count >= ui->ext_vis_art_cap) {
        int ncap = ui->ext_vis_art_cap == 0 ? 32 : ui->ext_vis_art_cap * 2;
        mzt_ext_vis_art *arr = (mzt_ext_vis_art *)realloc(ui->ext_vis_art, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return false;
        ui->ext_vis_art = arr;
        ui->ext_vis_art_cap = ncap;
    }
    ui->ext_vis_art[ui->ext_vis_art_count++] = (mzt_ext_vis_art){
        .item_index = item_index,
        .size_px = size_px,
        .is_detail = is_detail,
    };
    return true;
}

void mzt_ext_vis_order_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->ext_vis_order_count = 0;
}

bool mzt_ext_vis_order_push(mzt_ui *ui, int item_index, float content_y, float item_h) {
    if (ui == NULL || item_index < 0) return false;
    if (ui->ext_vis_order_count >= ui->ext_vis_order_cap) {
        int ncap = ui->ext_vis_order_cap == 0 ? 64 : ui->ext_vis_order_cap * 2;
        int *oi = (int *)malloc((size_t)ncap * sizeof(*oi));
        float *oy = (float *)malloc((size_t)ncap * sizeof(*oy));
        float *oh = (float *)malloc((size_t)ncap * sizeof(*oh));
        if (oi == NULL || oy == NULL || oh == NULL) {
            free(oi);
            free(oy);
            free(oh);
            return false;
        }
        if (ui->ext_vis_order_count > 0) {
            size_t cnt = (size_t)ui->ext_vis_order_count;
            memcpy(oi, ui->ext_vis_order, cnt * sizeof(*oi));
            memcpy(oy, ui->ext_vis_order_y, cnt * sizeof(*oy));
            memcpy(oh, ui->ext_vis_order_h, cnt * sizeof(*oh));
        }
        free(ui->ext_vis_order);
        free(ui->ext_vis_order_y);
        free(ui->ext_vis_order_h);
        ui->ext_vis_order = oi;
        ui->ext_vis_order_y = oy;
        ui->ext_vis_order_h = oh;
        ui->ext_vis_order_cap = ncap;
    }
    int idx = ui->ext_vis_order_count++;
    ui->ext_vis_order[idx] = item_index;
    ui->ext_vis_order_y[idx] = content_y;
    ui->ext_vis_order_h[idx] = item_h;
    return true;
}

void mzt_ext_sel_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    if (ui->ext_sel != NULL) ush_selection_clear(ui->ext_sel);
    ui->ext_sel_anchor = -1;
    ui->ext_sel_focus = -1;
}

bool mzt_ext_sel_contains(const mzt_ui *ui, int row) {
    if (ui == NULL || ui->ext_sel == NULL || row < 0) return false;
    return ush_selection_contains(ui->ext_sel, (size_t)row);
}

size_t mzt_ext_sel_count(const mzt_ui *ui) {
    if (ui == NULL || ui->ext_sel == NULL) return 0U;
    return ush_selection_count(ui->ext_sel);
}

int mzt_ext_sel_focus(const mzt_ui *ui) {
    if (ui == NULL) return -1;
    if (ui->ext_sel_focus >= 0) return ui->ext_sel_focus;
    size_t f = 0U;
    if (ui->ext_sel != NULL && ush_selection_focus(ui->ext_sel, &f)) return (int)f;
    return -1;
}

int mzt_ext_sel_anchor(const mzt_ui *ui) {
    if (ui == NULL) return -1;
    if (ui->ext_sel_anchor >= 0) return ui->ext_sel_anchor;
    size_t a = 0U;
    if (ui->ext_sel != NULL && ush_selection_anchor(ui->ext_sel, &a)) return (int)a;
    return -1;
}

void mzt_ext_sel_set_single(mzt_ui *ui, int row, size_t total_items) {
    if (ui == NULL || ui->ext_sel == NULL) return;
    if (row < 0) {
        mzt_ext_sel_clear(ui);
        return;
    }
    size_t cap = total_items > (size_t)row ? total_items : (size_t)row + 1U;
    (void)ush_selection_click(ui->ext_sel, (size_t)row, cap, USH_MOD_NONE);
    ui->ext_sel_anchor = row;
    ui->ext_sel_focus = row;
}

void mzt_ext_sel_range_visual(mzt_ui *ui, int anchor_row, int target_row, size_t total_items, bool additive) {
    if (ui == NULL || ui->ext_sel == NULL || target_row < 0) return;
    if (anchor_row < 0) anchor_row = target_row;
    size_t cap = total_items;
    if ((size_t)anchor_row >= cap) cap = (size_t)anchor_row + 1U;
    if ((size_t)target_row >= cap) cap = (size_t)target_row + 1U;

    size_t *saved = NULL;
    size_t saved_n = 0U;
    if (additive) {
        const size_t *cur = ush_selection_indices(ui->ext_sel, &saved_n);
        if (cur != NULL && saved_n > 0U) {
            saved = (size_t *)malloc(saved_n * sizeof(*saved));
            if (saved != NULL) memcpy(saved, cur, saved_n * sizeof(*saved));
            else saved_n = 0U;
        }
    }

    int pos_a = -1, pos_b = -1;
    for (int i = 0; i < ui->ext_vis_order_count; ++i) {
        if (ui->ext_vis_order[i] == anchor_row && pos_a < 0) pos_a = i;
        if (ui->ext_vis_order[i] == target_row && pos_b < 0) pos_b = i;
    }

    ush_selection_clear(ui->ext_sel);
    if (saved != NULL) {
        for (size_t i = 0U; i < saved_n; ++i) {
            size_t need = saved[i] >= cap ? saved[i] + 1U : cap;
            if (!ush_selection_contains(ui->ext_sel, saved[i])) {
                (void)ush_selection_click(ui->ext_sel, saved[i], need, USH_MOD_CTRL);
            }
        }
        free(saved);
    }

    if (pos_a >= 0 && pos_b >= 0) {
        int lo = pos_a < pos_b ? pos_a : pos_b;
        int hi = pos_a < pos_b ? pos_b : pos_a;
        for (int p = lo; p <= hi; ++p) {
            int r = ui->ext_vis_order[p];
            if (r < 0) continue;
            size_t need = (size_t)r >= cap ? (size_t)r + 1U : cap;
            if (!ush_selection_contains(ui->ext_sel, (size_t)r)) {
                (void)ush_selection_click(ui->ext_sel, (size_t)r, need, USH_MOD_CTRL);
            }
        }
    } else {
        int lo = anchor_row < target_row ? anchor_row : target_row;
        int hi = anchor_row < target_row ? target_row : anchor_row;
        for (int r = lo; r <= hi; ++r) {
            size_t need = (size_t)r >= cap ? (size_t)r + 1U : cap;
            if (!ush_selection_contains(ui->ext_sel, (size_t)r)) {
                (void)ush_selection_click(ui->ext_sel, (size_t)r, need, USH_MOD_CTRL);
            }
        }
    }
    ui->ext_sel_anchor = anchor_row;
    ui->ext_sel_focus = target_row;
}

void mzt_ext_sel_click(mzt_ui *ui, int row, size_t total_items, bool shift, bool ctrl) {
    if (ui == NULL || ui->ext_sel == NULL || row < 0) return;
    size_t cap = total_items > (size_t)row ? total_items : (size_t)row + 1U;
    if (shift) {
        int anchor = mzt_ext_sel_anchor(ui);
        if (anchor < 0) anchor = row;
        mzt_ext_sel_range_visual(ui, anchor, row, cap, ctrl);
    } else if (ctrl) {
        (void)ush_selection_click(ui->ext_sel, (size_t)row, cap, USH_MOD_CTRL);
        ui->ext_sel_anchor = row;
        ui->ext_sel_focus = row;
    } else {
        mzt_ext_sel_set_single(ui, row, cap);
    }
}

void mzt_ext_sel_select_rows(mzt_ui *ui, const int *rows, size_t count, size_t total_items) {
    if (ui == NULL || ui->ext_sel == NULL) return;
    ush_selection_clear(ui->ext_sel);
    if (rows == NULL || count == 0U) {
        ui->ext_sel_anchor = -1;
        ui->ext_sel_focus = -1;
        return;
    }
    size_t cap = total_items;
    for (size_t i = 0U; i < count; ++i) {
        if (rows[i] >= 0 && (size_t)rows[i] >= cap) cap = (size_t)rows[i] + 1U;
    }
    int first = -1, last = -1;
    for (size_t i = 0U; i < count; ++i) {
        if (rows[i] < 0) continue;
        if (first < 0) first = rows[i];
        last = rows[i];
        if (!ush_selection_contains(ui->ext_sel, (size_t)rows[i])) {
            (void)ush_selection_click(ui->ext_sel, (size_t)rows[i], cap, USH_MOD_CTRL);
        }
    }
    ui->ext_sel_anchor = first;
    ui->ext_sel_focus = last;
}

size_t mzt_ext_sel_copy_rows(const mzt_ui *ui, int *out_rows, size_t cap) {
    if (ui == NULL || ui->ext_sel == NULL) return 0U;
    size_t n = 0U;
    const size_t *idx = ush_selection_indices(ui->ext_sel, &n);
    if (idx == NULL || n == 0U) return 0U;
    if (out_rows == NULL || cap == 0U) return n;
    size_t w = 0U;
    for (size_t i = 0U; i < n && w < cap; ++i) {
        out_rows[w++] = (int)idx[i];
    }
    return w;
}

void mzt_ext_disc_shelves_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->ext_disc_shelf_count = 0;
}

bool mzt_ext_disc_shelves_push(mzt_ui *ui, const char *key, const char *title) {
    if (ui == NULL || key == NULL || key[0] == '\0') return false;
    for (int i = 0; i < ui->ext_disc_shelf_count; ++i) {
        if (strcmp(ui->ext_disc_shelves[i].key, key) == 0) return true;
    }
    if (ui->ext_disc_shelf_count >= ui->ext_disc_shelf_cap) {
        int ncap = ui->ext_disc_shelf_cap == 0 ? 16 : ui->ext_disc_shelf_cap * 2;
        mzt_ext_discovered_shelf *arr = (mzt_ext_discovered_shelf *)realloc(
            ui->ext_disc_shelves, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return false;
        ui->ext_disc_shelves = arr;
        ui->ext_disc_shelf_cap = ncap;
    }
    mzt_ext_discovered_shelf *d = &ui->ext_disc_shelves[ui->ext_disc_shelf_count++];
    cat_copy(d->key, sizeof(d->key), key);
    cat_copy(d->title, sizeof(d->title), (title != NULL && title[0] != '\0') ? title : key);
    return true;
}

void mzt_ext_normalize_shelf_key(const char *heading, int fallback_idx, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    if (heading != NULL) {
        const char *s = heading;
        while (*s != '\0' && isspace((unsigned char)*s)) s++;
        size_t len = strlen(s);
        while (len > 0U && isspace((unsigned char)s[len - 1U])) len--;
        if (len > 0U) {
            if (len >= cap) len = cap - 1U;
            for (size_t i = 0U; i < len; ++i) {
                out[i] = (char)tolower((unsigned char)s[i]);
            }
            out[len] = '\0';
            return;
        }
    }
    snprintf(out, cap, "section-%d", fallback_idx);
}

static mzt_ext_shelf_pref *ext_find_shelf_pref(mzt_ui *ui, const char *page_key, bool create) {
    if (ui == NULL || page_key == NULL || page_key[0] == '\0') return NULL;
    for (int i = 0; i < ui->ext_shelf_pref_count; ++i) {
        if (strcmp(ui->ext_shelf_prefs[i].page_key, page_key) == 0) return &ui->ext_shelf_prefs[i];
    }
    if (!create) return NULL;
    if (ui->ext_shelf_pref_count >= ui->ext_shelf_pref_cap) {
        int ncap = ui->ext_shelf_pref_cap == 0 ? 8 : ui->ext_shelf_pref_cap * 2;
        mzt_ext_shelf_pref *arr = (mzt_ext_shelf_pref *)realloc(ui->ext_shelf_prefs, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return NULL;
        ui->ext_shelf_prefs = arr;
        ui->ext_shelf_pref_cap = ncap;
    }
    mzt_ext_shelf_pref *p = &ui->ext_shelf_prefs[ui->ext_shelf_pref_count++];
    memset(p, 0, sizeof(*p));
    cat_copy(p->page_key, sizeof(p->page_key), page_key);
    return p;
}

static mzt_ext_tab_pref *ext_find_tab_pref(mzt_ui *ui, const char *ext_id, bool create) {
    if (ui == NULL || ext_id == NULL || ext_id[0] == '\0') return NULL;
    for (int i = 0; i < ui->ext_tab_pref_count; ++i) {
        if (strcmp(ui->ext_tab_prefs[i].ext_id, ext_id) == 0) return &ui->ext_tab_prefs[i];
    }
    if (!create) return NULL;
    if (ui->ext_tab_pref_count >= ui->ext_tab_pref_cap) {
        int ncap = ui->ext_tab_pref_cap == 0 ? 8 : ui->ext_tab_pref_cap * 2;
        mzt_ext_tab_pref *arr = (mzt_ext_tab_pref *)realloc(ui->ext_tab_prefs, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return NULL;
        ui->ext_tab_prefs = arr;
        ui->ext_tab_pref_cap = ncap;
    }
    mzt_ext_tab_pref *p = &ui->ext_tab_prefs[ui->ext_tab_pref_count++];
    memset(p, 0, sizeof(*p));
    cat_copy(p->ext_id, sizeof(p->ext_id), ext_id);
    return p;
}

static void ext_format_page_key(const char *ext_id, const char *dest_id, char out[160]) {
    const char *e = (ext_id != NULL && ext_id[0] != '\0') ? ext_id : "demo";
    const char *d = (dest_id != NULL && dest_id[0] != '\0') ? dest_id : "home";
    snprintf(out, 160U, "%s:%s", e, d);
}

bool mzt_ext_shelf_is_hidden(const mzt_ui *ui, const char *ext_id, const char *dest_id, const char *shelf_key) {
    if (ui == NULL || shelf_key == NULL || shelf_key[0] == '\0') return false;
    char pkey[160];
    ext_format_page_key(ext_id, dest_id, pkey);
    for (int i = 0; i < ui->ext_shelf_pref_count; ++i) {
        if (strcmp(ui->ext_shelf_prefs[i].page_key, pkey) != 0) continue;
        for (int j = 0; j < ui->ext_shelf_prefs[i].hidden_count; ++j) {
            if (strcmp(ui->ext_shelf_prefs[i].hidden[j], shelf_key) == 0) return true;
        }
        return false;
    }
    return false;
}

void mzt_ext_shelf_set_hidden(mzt_ui *ui, const char *ext_id, const char *dest_id, const char *shelf_key, bool hidden) {
    if (ui == NULL || shelf_key == NULL || shelf_key[0] == '\0') return;
    char pkey[160];
    ext_format_page_key(ext_id, dest_id, pkey);
    mzt_ext_shelf_pref *p = ext_find_shelf_pref(ui, pkey, hidden);
    if (p == NULL) return;
    int found = -1;
    for (int i = 0; i < p->hidden_count; ++i) {
        if (strcmp(p->hidden[i], shelf_key) == 0) { found = i; break; }
    }
    if (hidden) {
        if (found < 0) {
            if (p->hidden_count >= p->hidden_cap) {
                int ncap = p->hidden_cap == 0 ? 8 : p->hidden_cap * 2;
                char (*arr)[128] = (char (*)[128])realloc(p->hidden, (size_t)ncap * sizeof(*arr));
                if (arr == NULL) return;
                p->hidden = arr;
                p->hidden_cap = ncap;
            }
            cat_copy(p->hidden[p->hidden_count++], 128U, shelf_key);
        }
    } else if (found >= 0) {
        for (int i = found; i + 1 < p->hidden_count; ++i) {
            memcpy(p->hidden[i], p->hidden[i + 1], 128U);
        }
        p->hidden_count--;
    }
    mzt_ext_prefs_save(ui);
}

void mzt_ext_shelves_show_all(mzt_ui *ui, const char *ext_id, const char *dest_id) {
    if (ui == NULL) return;
    char pkey[160];
    ext_format_page_key(ext_id, dest_id, pkey);
    mzt_ext_shelf_pref *p = ext_find_shelf_pref(ui, pkey, false);
    if (p != NULL) {
        p->hidden_count = 0;
        mzt_ext_prefs_save(ui);
    }
}

bool mzt_ext_dest_is_hidden(const mzt_ui *ui, const char *ext_id, const char *dest_id) {
    if (ui == NULL || dest_id == NULL || dest_id[0] == '\0') return false;
    const char *eid = (ext_id != NULL && ext_id[0] != '\0') ? ext_id : "demo";
    for (int i = 0; i < ui->ext_tab_pref_count; ++i) {
        if (strcmp(ui->ext_tab_prefs[i].ext_id, eid) != 0) continue;
        for (int j = 0; j < ui->ext_tab_prefs[i].hidden_count; ++j) {
            if (strcasecmp(ui->ext_tab_prefs[i].hidden[j], dest_id) == 0) return true;
        }
        return false;
    }
    return false;
}

void mzt_ext_dest_set_hidden(mzt_ui *ui, const char *ext_id, const char *dest_id, bool hidden) {
    if (ui == NULL || dest_id == NULL || dest_id[0] == '\0') return;
    const char *eid = (ext_id != NULL && ext_id[0] != '\0') ? ext_id : "demo";
    mzt_ext_tab_pref *p = ext_find_tab_pref(ui, eid, hidden);
    if (p == NULL) return;
    int found = -1;
    for (int i = 0; i < p->hidden_count; ++i) {
        if (strcasecmp(p->hidden[i], dest_id) == 0) { found = i; break; }
    }
    if (hidden) {
        if (found < 0) {
            if (p->hidden_count >= p->hidden_cap) {
                int ncap = p->hidden_cap == 0 ? 8 : p->hidden_cap * 2;
                char (*arr)[64] = (char (*)[64])realloc(p->hidden, (size_t)ncap * sizeof(*arr));
                if (arr == NULL) return;
                p->hidden = arr;
                p->hidden_cap = ncap;
            }
            cat_copy(p->hidden[p->hidden_count++], 64U, dest_id);
        }
    } else if (found >= 0) {
        for (int i = found; i + 1 < p->hidden_count; ++i) {
            memcpy(p->hidden[i], p->hidden[i + 1], 64U);
        }
        p->hidden_count--;
    }
    mzt_ext_prefs_save(ui);
}

static const char *demo_dest_id_at(int i) {
    static const char *const ids[7] = {
        "home", "mixes", "explore", "library", "playlists", "liked", "history"
    };
    return (i >= 0 && i < 7) ? ids[i] : "";
}

int mzt_ext_build_ordered_dests(const mzt_ui *ui, const mzt_ext_info *ext, int *out_indices, int cap, bool include_hidden) {
    if (out_indices == NULL || cap <= 0) return 0;
    int total = (ext != NULL && ext->destination_count > 0) ? ext->destination_count : 7;
    const char *eid = (ext != NULL && ext->id[0] != '\0') ? ext->id : "demo";

    const mzt_ext_tab_pref *pref = NULL;
    if (ui != NULL) {
        for (int i = 0; i < ui->ext_tab_pref_count; ++i) {
            if (strcmp(ui->ext_tab_prefs[i].ext_id, eid) == 0) { pref = &ui->ext_tab_prefs[i]; break; }
        }
    }

    int raw[64];
    int raw_n = 0;
    bool used[64];
    memset(used, 0, sizeof(used));
    int lim = total < 64 ? total : 64;

    if (pref != NULL) {
        for (int oi = 0; oi < pref->order_count; ++oi) {
            for (int di = 0; di < lim; ++di) {
                if (used[di]) continue;
                const char *did = (ext != NULL && ext->destination_count > 0) ? ext->destinations[di].id : demo_dest_id_at(di);
                if (strcasecmp(pref->order[oi], did) == 0) {
                    used[di] = true;
                    raw[raw_n++] = di;
                    break;
                }
            }
        }
    }
    for (int di = 0; di < lim; ++di) {
        if (!used[di]) raw[raw_n++] = di;
    }

    int out_n = 0;
    for (int i = 0; i < raw_n && out_n < cap; ++i) {
        int di = raw[i];
        const char *did = (ext != NULL && ext->destination_count > 0) ? ext->destinations[di].id : demo_dest_id_at(di);
        if (!include_hidden && mzt_ext_dest_is_hidden(ui, eid, did)) continue;
        out_indices[out_n++] = di;
    }
    if (!include_hidden && out_n == 0) {
        /* Keep at least all tabs visible if user hid everything. */
        for (int i = 0; i < raw_n && out_n < cap; ++i) out_indices[out_n++] = raw[i];
    }
    return out_n;
}

void mzt_ext_dest_move(mzt_ui *ui, const mzt_ext_info *ext, const char *dest_id, int delta) {
    if (ui == NULL || dest_id == NULL || dest_id[0] == '\0' || delta == 0) return;
    const char *eid = (ext != NULL && ext->id[0] != '\0') ? ext->id : "demo";
    int ord[64];
    int n = mzt_ext_build_ordered_dests(ui, ext, ord, 64, true);
    int pos = -1;
    for (int i = 0; i < n; ++i) {
        const char *did = (ext != NULL && ext->destination_count > 0) ? ext->destinations[ord[i]].id : demo_dest_id_at(ord[i]);
        if (strcasecmp(did, dest_id) == 0) { pos = i; break; }
    }
    int target = pos + delta;
    if (pos < 0 || target < 0 || target >= n) return;
    int tmp = ord[pos];
    ord[pos] = ord[target];
    ord[target] = tmp;

    mzt_ext_tab_pref *p = ext_find_tab_pref(ui, eid, true);
    if (p == NULL) return;
    if (n > p->order_cap) {
        char (*arr)[64] = (char (*)[64])realloc(p->order, (size_t)n * sizeof(*arr));
        if (arr == NULL) return;
        p->order = arr;
        p->order_cap = n;
    }
    p->order_count = n;
    for (int i = 0; i < n; ++i) {
        const char *did = (ext != NULL && ext->destination_count > 0) ? ext->destinations[ord[i]].id : demo_dest_id_at(ord[i]);
        cat_copy(p->order[i], 64U, did);
    }
    mzt_ext_prefs_save(ui);
}

void mzt_ext_dest_reset(mzt_ui *ui, const char *ext_id) {
    if (ui == NULL) return;
    const char *eid = (ext_id != NULL && ext_id[0] != '\0') ? ext_id : "demo";
    mzt_ext_tab_pref *p = ext_find_tab_pref(ui, eid, false);
    if (p != NULL) {
        p->order_count = 0;
        p->hidden_count = 0;
        mzt_ext_prefs_save(ui);
    }
}

static void ext_prefs_file_path(const mzt_ui *ui, char out[PATH_MAX]) {
    out[0] = '\0';
    if (ui == NULL || ui->paths.state_dir[0] == '\0') return;
    char sdir[PATH_MAX];
    mzt_paths_state_dir_umber(&ui->paths, sdir, sizeof(sdir));
    if (sdir[0] == '\0') return;
    int nw = snprintf(out, PATH_MAX, "%s/extensions_prefs.json", sdir);
    if (nw < 0 || (size_t)nw >= PATH_MAX) out[0] = '\0';
}

void mzt_ext_prefs_load(mzt_ui *ui) {
    if (ui == NULL) return;
    char path[PATH_MAX];
    ext_prefs_file_path(ui, path);
    if (path[0] == '\0') return;
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return; }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 262144L) { fclose(fp); return; }
    rewind(fp);
    char *buf = (char *)malloc((size_t)sz + 1U);
    if (buf == NULL) { fclose(fp); return; }
    size_t rd = fread(buf, 1U, (size_t)sz, fp);
    fclose(fp);
    buf[rd] = '\0';

    mzt_json *root = mzt_json_parse(buf, rd);
    free(buf);
    if (root == NULL || root->type != MZT_JSON_OBJECT) {
        mzt_json_free(root);
        return;
    }

    const mzt_json *tabs = mzt_json_get(root, "tabs");
    if (tabs != NULL && tabs->type == MZT_JSON_OBJECT) {
        for (size_t i = 0U; i < tabs->u.obj.len; ++i) {
            const char *eid = tabs->u.obj.entries[i].key;
            const mzt_json *entry = tabs->u.obj.entries[i].val;
            if (eid == NULL || entry == NULL || entry->type != MZT_JSON_OBJECT) continue;
            mzt_ext_tab_pref *p = ext_find_tab_pref(ui, eid, true);
            if (p == NULL) continue;
            const mzt_json *ord = mzt_json_get(entry, "order");
            if (ord != NULL && ord->type == MZT_JSON_ARRAY) {
                size_t n = mzt_json_len(ord);
                if (n > 0U) {
                    char (*arr)[64] = (char (*)[64])realloc(p->order, n * sizeof(*arr));
                    if (arr != NULL) {
                        p->order = arr;
                        p->order_cap = (int)n;
                        p->order_count = 0;
                        for (size_t k = 0U; k < n; ++k) {
                            const char *s = mzt_json_str(mzt_json_at(ord, k), "");
                            if (s[0] != '\0') cat_copy(p->order[p->order_count++], 64U, s);
                        }
                    }
                }
            }
            const mzt_json *hid = mzt_json_get(entry, "hidden");
            if (hid != NULL && hid->type == MZT_JSON_ARRAY) {
                size_t n = mzt_json_len(hid);
                if (n > 0U) {
                    char (*arr)[64] = (char (*)[64])realloc(p->hidden, n * sizeof(*arr));
                    if (arr != NULL) {
                        p->hidden = arr;
                        p->hidden_cap = (int)n;
                        p->hidden_count = 0;
                        for (size_t k = 0U; k < n; ++k) {
                            const char *s = mzt_json_str(mzt_json_at(hid, k), "");
                            if (s[0] != '\0') cat_copy(p->hidden[p->hidden_count++], 64U, s);
                        }
                    }
                }
            }
        }
    }

    const mzt_json *shelves = mzt_json_get(root, "hidden_shelves");
    if (shelves != NULL && shelves->type == MZT_JSON_OBJECT) {
        for (size_t i = 0U; i < shelves->u.obj.len; ++i) {
            const char *pkey = shelves->u.obj.entries[i].key;
            const mzt_json *arrj = shelves->u.obj.entries[i].val;
            if (pkey == NULL || arrj == NULL || arrj->type != MZT_JSON_ARRAY) continue;
            size_t n = mzt_json_len(arrj);
            if (n == 0U) continue;
            mzt_ext_shelf_pref *p = ext_find_shelf_pref(ui, pkey, true);
            if (p == NULL) continue;
            char (*arr)[128] = (char (*)[128])realloc(p->hidden, n * sizeof(*arr));
            if (arr != NULL) {
                p->hidden = arr;
                p->hidden_cap = (int)n;
                p->hidden_count = 0;
                for (size_t k = 0U; k < n; ++k) {
                    const char *s = mzt_json_str(mzt_json_at(arrj, k), "");
                    if (s[0] != '\0') cat_copy(p->hidden[p->hidden_count++], 128U, s);
                }
            }
        }
    }
    mzt_json_free(root);
}

void mzt_ext_prefs_save(const mzt_ui *ui) {
    if (ui == NULL || ui->paths.state_dir[0] == '\0') return;
    char sdir[PATH_MAX];
    mzt_paths_state_dir_umber(&ui->paths, sdir, sizeof(sdir));
    if (sdir[0] == '\0') return;
    if (!mzt_paths_mkdir_p(sdir, 0700)) return;
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/extensions_prefs.json", sdir);
    if (n < 0 || (size_t)n >= sizeof(path)) return;
    char *text = NULL;
    size_t len = 0U;
    FILE *fp = open_memstream(&text, &len);
    if (fp == NULL) return;

    char qbuf[512];
    fputs("{\"tabs\":{", fp);
    bool first_tab = true;
    for (int i = 0; i < ui->ext_tab_pref_count; ++i) {
        const mzt_ext_tab_pref *p = &ui->ext_tab_prefs[i];
        if (p->order_count == 0 && p->hidden_count == 0) continue;
        if (mzt_json_quote(p->ext_id, qbuf, sizeof(qbuf)) == 0U) continue;
        fprintf(fp, "%s%s:{\"order\":[", first_tab ? "" : ",", qbuf);
        first_tab = false;
        for (int k = 0; k < p->order_count; ++k) {
            if (mzt_json_quote(p->order[k], qbuf, sizeof(qbuf)) > 0U) {
                fprintf(fp, "%s%s", k == 0 ? "" : ",", qbuf);
            }
        }
        fputs("],\"hidden\":[", fp);
        for (int k = 0; k < p->hidden_count; ++k) {
            if (mzt_json_quote(p->hidden[k], qbuf, sizeof(qbuf)) > 0U) {
                fprintf(fp, "%s%s", k == 0 ? "" : ",", qbuf);
            }
        }
        fputs("]}", fp);
    }
    fputs("},\"hidden_shelves\":{", fp);
    bool first_sh = true;
    for (int i = 0; i < ui->ext_shelf_pref_count; ++i) {
        const mzt_ext_shelf_pref *p = &ui->ext_shelf_prefs[i];
        if (p->hidden_count == 0) continue;
        if (mzt_json_quote(p->page_key, qbuf, sizeof(qbuf)) == 0U) continue;
        fprintf(fp, "%s%s:[", first_sh ? "" : ",", qbuf);
        first_sh = false;
        for (int k = 0; k < p->hidden_count; ++k) {
            if (mzt_json_quote(p->hidden[k], qbuf, sizeof(qbuf)) > 0U) {
                fprintf(fp, "%s%s", k == 0 ? "" : ",", qbuf);
            }
        }
        fputs("]", fp);
    }
    fputs("}}\n", fp);
    bool complete = ferror(fp) == 0;
    if (fclose(fp) == 0 && complete) (void)ush_file_write_atomic(path, text, len);
    free(text);
}

void mzt_ext_hits_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->ext_hit_count = 0;
}

bool mzt_ext_hits_push(mzt_ui *ui, mzt_ext_hit_kind kind, const gishur_box *rect, int index, int aux) {
    if (ui == NULL || rect == NULL) return false;
    if (ui->ext_hit_count >= ui->ext_hit_cap) {
        int ncap = ui->ext_hit_cap == 0 ? 64 : ui->ext_hit_cap * 2;
        mzt_ext_hit *arr = (mzt_ext_hit *)realloc(ui->ext_hits, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return false;
        ui->ext_hits = arr;
        ui->ext_hit_cap = ncap;
    }
    ui->ext_hits[ui->ext_hit_count++] = (mzt_ext_hit){
        .kind = kind,
        .rect = *rect,
        .index = index,
        .aux = aux,
    };
    return true;
}

const mzt_ext_hit *mzt_ext_hit_at(const mzt_ui *ui, float mx, float my) {
    if (ui == NULL || ui->ext_hits == NULL) return NULL;
    for (int i = ui->ext_hit_count - 1; i >= 0; --i) {
        if (mzt_point_in_box(mx, my, &ui->ext_hits[i].rect)) {
            return &ui->ext_hits[i];
        }
    }
    return NULL;
}

void mzt_ext_drop_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->ext_drop_count = 0;
}

bool mzt_ext_drop_push(mzt_ui *ui, const mzt_ext_drop_item *item) {
    if (ui == NULL || item == NULL) return false;
    if (ui->ext_drop_count >= ui->ext_drop_cap) {
        int ncap = ui->ext_drop_cap == 0 ? 16 : ui->ext_drop_cap * 2;
        mzt_ext_drop_item *arr = (mzt_ext_drop_item *)realloc(ui->ext_drop_items, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return false;
        ui->ext_drop_items = arr;
        ui->ext_drop_cap = ncap;
    }
    ui->ext_drop_items[ui->ext_drop_count++] = *item;
    return true;
}

void mzt_ext_mgr_hits_clear(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->ext_mgr_hit_count = 0;
}

bool mzt_ext_mgr_hits_push(mzt_ui *ui, mzt_ext_mgr_hit_kind kind, const gishur_box *rect,
                           int ext_index, int aux_index) {
    if (ui == NULL || rect == NULL) return false;
    if (ui->ext_mgr_hit_count >= ui->ext_mgr_hit_cap) {
        int ncap = ui->ext_mgr_hit_cap == 0 ? 64 : ui->ext_mgr_hit_cap * 2;
        mzt_ext_mgr_hit *arr = (mzt_ext_mgr_hit *)realloc(ui->ext_mgr_hits, (size_t)ncap * sizeof(*arr));
        if (arr == NULL) return false;
        ui->ext_mgr_hits = arr;
        ui->ext_mgr_hit_cap = ncap;
    }
    ui->ext_mgr_hits[ui->ext_mgr_hit_count++] = (mzt_ext_mgr_hit){
        .kind = kind,
        .rect = *rect,
        .ext_index = ext_index,
        .aux_index = aux_index,
    };
    return true;
}

const mzt_ext_mgr_hit *mzt_ext_mgr_hit_at(const mzt_ui *ui, float mx, float my) {
    if (ui == NULL || ui->ext_mgr_hits == NULL) return NULL;
    for (int i = ui->ext_mgr_hit_count - 1; i >= 0; --i) {
        if (mzt_point_in_box(mx, my, &ui->ext_mgr_hits[i].rect)) {
            return &ui->ext_mgr_hits[i];
        }
    }
    return NULL;
}

static const char *resolve_ext_dest_id(const mzt_ext_info *ext, int subtab) {
    if (ext != NULL && ext->destination_count > 0) {
        int idx = subtab;
        if (idx < 0 || idx >= ext->destination_count) idx = 0;
        if (ext->destinations[idx].id[0] != '\0') return ext->destinations[idx].id;
    }
    static const char *const fallback[3] = {"home", "library", "playlists"};
    int idx = (subtab >= 0 && subtab < 3) ? subtab : 0;
    return fallback[idx];
}

static void sync_art_local_with_damage(mzt_ipc *ipc, const mzt_ipc_state *st, const char *rk,
                                       const char *dir, const char *path, int art_res,
                                       double now_ms, bool ext_ready_changed, int *art_budget) {
    if (*art_budget <= 0 || rk == NULL || rk[0] == '\0') return;
    if ((dir == NULL || dir[0] == '\0') && (path == NULL || path[0] == '\0')) return;
    int req_tier = mzt_artwork_canonical_tier(art_res > 0 ? art_res : 256, false);
    const mzt_art_entry *e = mzt_ipc_artwork_entry(st, rk);
    if (e != NULL && e->status == MZT_ART_READY && e->path[0] != '\0') {
        errno = 0;
        if (access(e->path, F_OK) != 0 && errno == ENOENT) {
            (void)mzt_ipc_artwork_handle_enoent(ipc, e->path);
            e = mzt_ipc_artwork_entry(st, rk);
        }
    }
    if (e == NULL || (e->status == MZT_ART_NONE && !e->needs_recheck)) {
        if (mzt_ipc_artwork_resolve_local_ex(ipc, rk, dir, path, req_tier, false)) {
            (*art_budget)--;
        }
        return;
    }
    if (e->status == MZT_ART_READY && !e->needs_recheck &&
        e->delivered_tier > 0 && e->delivered_tier < req_tier && e->requested_tier < req_tier) {
        if (mzt_ipc_artwork_resolve_local_ex(ipc, rk, dir, path, req_tier, false)) {
            (*art_budget)--;
        }
        return;
    }
    if (mzt_ipc_artwork_needs_recheck(e, now_ms, ext_ready_changed)) {
        if (mzt_ipc_artwork_resolve_local_ex(ipc, rk, dir, path, req_tier, true)) {
            (*art_budget)--;
        }
    }
}

static void sync_art_ext_cat_with_damage(mzt_ipc *ipc, const mzt_ipc_state *st, const char *rk,
                                         const char *ext_id, const char *conn_id,
                                         const char *art_ref, const char *sha256,
                                         const char *route_id, const char *art_handle,
                                         bool is_detail, uint64_t serial, int art_res,
                                         double now_ms, bool ext_ready_changed, int *art_budget) {
    if (*art_budget <= 0 || rk == NULL || rk[0] == '\0' ||
        ext_id == NULL || ext_id[0] == '\0' || art_ref == NULL || art_ref[0] == '\0') {
        return;
    }
    int req_tier = mzt_artwork_canonical_tier(art_res > 0 ? art_res : 256, false);
    const mzt_art_entry *e = mzt_ipc_artwork_entry(st, rk);
    if (e != NULL && e->status == MZT_ART_READY && e->path[0] != '\0') {
        errno = 0;
        if (access(e->path, F_OK) != 0 && errno == ENOENT) {
            (void)mzt_ipc_artwork_handle_enoent(ipc, e->path);
            e = mzt_ipc_artwork_entry(st, rk);
        }
    }
    if (e == NULL || (e->status == MZT_ART_NONE && !e->needs_recheck)) {
        if (mzt_ipc_artwork_resolve_extension_cat(ipc, rk, ext_id, conn_id, art_ref, sha256,
                                                  route_id, art_handle, is_detail, serial,
                                                  req_tier, false)) {
            (*art_budget)--;
        }
        return;
    }
    if (e->status == MZT_ART_READY && !e->needs_recheck &&
        e->delivered_tier > 0 && e->delivered_tier < req_tier && e->requested_tier < req_tier) {
        if (mzt_ipc_artwork_resolve_extension_cat(ipc, rk, ext_id, conn_id, art_ref, sha256,
                                                  route_id, art_handle, is_detail, serial,
                                                  req_tier, false)) {
            (*art_budget)--;
        }
        return;
    }
    if (mzt_ipc_artwork_needs_recheck(e, now_ms, ext_ready_changed)) {
        if (mzt_ipc_artwork_resolve_extension_cat(ipc, rk, ext_id, conn_id, art_ref, sha256,
                                                  route_id, art_handle, is_detail, serial,
                                                  req_tier, true)) {
            (*art_budget)--;
        }
    }
}

static void sync_art_ext_with_damage(mzt_ipc *ipc, const mzt_ipc_state *st, const char *rk,
                                     const char *ext_id, const char *conn_id,
                                     const char *art_ref, const char *sha256, int art_res,
                                     double now_ms, bool ext_ready_changed, int *art_budget) {
    sync_art_ext_cat_with_damage(ipc, st, rk, ext_id, conn_id, art_ref, sha256,
                                 NULL, NULL, false, 0ULL, art_res,
                                 now_ms, ext_ready_changed, art_budget);
}

static void sync_art_visible_row(mzt_ipc *ipc, const mzt_ipc_state *st, const mzt_visible_row_meta *rm,
                                 int art_res, double now_ms, bool ext_ready_changed, int *art_budget) {
    if (*art_budget <= 0 || rm == NULL || rm->is_dir || rm->is_separator || rm->is_skeleton || !rm->renders_artwork) return;
    char rk[384];
    cat_copy(rk, sizeof(rk), rm->artwork_key);
    if (!*rk) mzt_format_track_art_key("", rm->ext_id, rm->ext_connection_id, rm->ext_artwork_ref,
                                       rm->ext_artwork_sha256, rm->path, rm->listing_id,
                                       rm->recording_id, rm->release_id, rk);
    if (rk[0] == '\0') return;
    if (rm->ext_id[0] != '\0' && rm->ext_artwork_ref[0] != '\0') {
        sync_art_ext_with_damage(ipc, st, rk, rm->ext_id, rm->ext_connection_id,
                                 rm->ext_artwork_ref, rm->ext_artwork_sha256,
                                 art_res, now_ms, ext_ready_changed, art_budget);
    } else if (rm->path[0] == '/') {
        char pdir[512];
        if (rm->parent_dir[0] != '\0') {
            cat_copy(pdir, sizeof(pdir), rm->parent_dir);
        } else {
            const char *sl = strrchr(rm->path, '/');
            if (sl != NULL && sl > rm->path) {
                size_t dlen = (size_t)(sl - rm->path);
                if (dlen >= sizeof(pdir)) dlen = sizeof(pdir) - 1U;
                memcpy(pdir, rm->path, dlen);
                pdir[dlen] = '\0';
            } else {
                pdir[0] = '\0';
            }
        }
        sync_art_local_with_damage(ipc, st, rk, pdir, rm->path, art_res, now_ms, ext_ready_changed, art_budget);
    }
}

typedef mzt_art_sync_set art_sync_set;

static uint64_t art_sync_fnv1a64_bytes(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0U; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static uint64_t art_sync_fnv1a64_str(uint64_t h, const char *s) {
    if (s == NULL) return h;
    return art_sync_fnv1a64_bytes(h, s, strlen(s) + 1U);
}

static bool ext_item_prefers_release(const mzt_ext_item *it) {
    if (it == NULL) return false;
    return strcasecmp(it->kind, "release") == 0 ||
           strcasecmp(it->kind, "release_group") == 0 ||
           strcasecmp(it->kind, "album") == 0;
}

static bool art_sync_entry_is_resident(const mzt_ipc_state *st, const mzt_art_entry *e,
                                       mzt_art_sync_source source, int tier, bool force_check) {
    bool resident = (e != NULL && e->status == MZT_ART_READY && !e->needs_recheck &&
                     e->path[0] != '\0' && (e->delivered_tier >= tier || e->delivered_tier <= 0) &&
                     !force_check);
    if (source == MZT_ART_SRC_CURRENT && st->current_artwork_path[0] == '\0') {
        resident = false;
    }
    return resident;
}

static void art_sync_fill_str(const char **dst, const char *cand) {
    if ((*dst == NULL || (*dst)[0] == '\0') && cand != NULL && cand[0] != '\0') {
        *dst = cand;
    }
}

static const char *art_fallback_kind_name(uint8_t kind) {
    switch ((mzt_art_fallback_kind)kind) {
    case MZT_FALLBACK_REAL: return "real";
    case MZT_FALLBACK_THUMBHASH: return "thumbhash";
    case MZT_FALLBACK_VINYL: return "vinyl";
    case MZT_FALLBACK_NONE:
    default: return "none";
    }
}

static bool art_extract_ext_id_from_uri(const char *uri, char *out, size_t out_cap) {
    if (out == NULL || out_cap == 0U) return false;
    out[0] = '\0';
    if (uri == NULL || strncmp(uri, "muzaiten-ext:", 13U) != 0) return false;
    const char *p = uri + 13U;
    while (*p == '/') p++;
    const char *end = p;
    while (*end != '\0' && *end != '/' && *end != '?' && *end != '#') end++;
    size_t len = (size_t)(end - p);
    if (len == 0U) return false;
    if (len >= out_cap) len = out_cap - 1U;
    memcpy(out, p, len);
    out[len] = '\0';
    return true;
}

static const char *art_sync_intern_ext_id(art_sync_set *set, const char *ext_id, const char *media_uri) {
    if (ext_id != NULL && ext_id[0] != '\0') return ext_id;
    if (set == NULL || media_uri == NULL || strncmp(media_uri, "muzaiten-ext:", 13U) != 0) return NULL;
    char parsed[96];
    if (!art_extract_ext_id_from_uri(media_uri, parsed, sizeof(parsed))) return NULL;
    for (size_t i = 0U; i < set->ext_id_pool_count; ++i) {
        if (strcmp(set->ext_id_pool[i], parsed) == 0) return set->ext_id_pool[i];
    }
    if (set->ext_id_pool_count < (size_t)MZT_ART_SYNC_MAX_ITEMS) {
        char *slot = set->ext_id_pool[set->ext_id_pool_count++];
        cat_copy(slot, sizeof(set->ext_id_pool[0]), parsed);
        return slot;
    }
    return NULL;
}

static void art_telemetry_note_skip(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                    const char *key, uint8_t reason_code, const char *reason_str) {
    if (ui == NULL || ipc == NULL || !mzt_ipc_telemetry_active(st)) return;
    const char *k = (key != NULL) ? key : "";
    uint64_t h = art_sync_fnv1a64_str(UINT64_C(14695981039346656037), k);
    if (h == 0ULL) h = 1ULL;
    size_t idx = (size_t)(h & 127U);
    mzt_art_telemetry_slot *slot = &ui->art_skip_seen[idx];
    if (slot->key_hash == h && slot->state == reason_code) return;
    slot->key_hash = h;
    slot->state = reason_code;
    mzt_ipc_telemetry_sync_skip(ipc, k, reason_str);
}

static void art_telemetry_clear_skip(mzt_ui *ui, const char *key) {
    if (ui == NULL || key == NULL || key[0] == '\0') return;
    uint64_t h = art_sync_fnv1a64_str(UINT64_C(14695981039346656037), key);
    if (h == 0ULL) h = 1ULL;
    size_t idx = (size_t)(h & 127U);
    if (ui->art_skip_seen[idx].key_hash == h) {
        ui->art_skip_seen[idx].key_hash = 0ULL;
        ui->art_skip_seen[idx].state = 0U;
    }
}

static void art_telemetry_check_fallback_rows(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                              const mzt_visible_row_meta *rows, int count,
                                              const char *surface) {
    if (ui == NULL || ipc == NULL || !mzt_ipc_telemetry_active(st) || rows == NULL || count <= 0) return;
    for (int i = 0; i < count; ++i) {
        const mzt_visible_row_meta *rm = &rows[i];
        if (rm->is_dir || rm->is_separator || rm->is_skeleton || !rm->renders_artwork || rm->fallback_kind == MZT_FALLBACK_NONE) {
            continue;
        }
        const char *k = rm->artwork_key[0] != '\0' ? rm->artwork_key
                      : (rm->path[0] != '\0' ? rm->path : rm->title);
        if (k == NULL || k[0] == '\0') continue;
        uint64_t h = art_sync_fnv1a64_str(UINT64_C(14695981039346656037), surface);
        h = art_sync_fnv1a64_str(h, k);
        if (h == 0ULL) h = 1ULL;
        size_t base = (size_t)(h & 255U);
        mzt_art_telemetry_slot *slot = &ui->art_fallback_seen[base];
        for (size_t probe = 0U; probe < 4U; ++probe) {
            mzt_art_telemetry_slot *cand = &ui->art_fallback_seen[(base + probe) & 255U];
            if (cand->key_hash == h || cand->key_hash == 0ULL) {
                slot = cand;
                break;
            }
        }
        uint8_t prev = (slot->key_hash == h) ? slot->state : (uint8_t)MZT_FALLBACK_NONE;
        if (prev != rm->fallback_kind) {
            slot->key_hash = h;
            slot->state = rm->fallback_kind;
            mzt_ipc_telemetry_fallback_change(ipc, k, art_fallback_kind_name(prev),
                                              art_fallback_kind_name(rm->fallback_kind),
                                              rm->global_index, surface);
        }
    }
}

static void art_sync_add_internal(mzt_art_sync_set *set, const mzt_ipc_state *st, const mzt_art_sync_item *cand,
                                  double now_ms, bool ext_ready_changed, mzt_ui *tel_ui, mzt_ipc *tel_ipc) {
    if (set == NULL || st == NULL || cand == NULL || cand->key[0] == '\0') return;
    int tier = mzt_artwork_canonical_tier(cand->tier > 0 ? cand->tier : 256,
                                          cand->source == MZT_ART_SRC_CURRENT);
    for (size_t i = 0U; i < set->count; ++i) {
        if (strcmp(set->items[i].key, cand->key) == 0) {
            mzt_art_sync_item *dst = &set->items[i];
            if (tier > dst->tier) dst->tier = tier;
            if (cand->priority < dst->priority) dst->priority = cand->priority;
            if (cand->source == MZT_ART_SRC_CURRENT) {
                dst->source = MZT_ART_SRC_CURRENT;
            } else if (dst->source != MZT_ART_SRC_CURRENT && cand->source == MZT_ART_SRC_EXTENSION &&
                       ((cand->extension_id != NULL && cand->extension_id[0] != '\0') ||
                        (cand->media_uri != NULL && strncmp(cand->media_uri, "muzaiten-ext:", 13U) == 0))) {
                dst->source = MZT_ART_SRC_EXTENSION;
            }
            if (cand->force_check) dst->force_check = true;
            art_sync_fill_str(&dst->file_path, cand->file_path);
            art_sync_fill_str(&dst->directory, cand->directory);
            art_sync_fill_str(&dst->recording_id, cand->recording_id);
            art_sync_fill_str(&dst->release_id, cand->release_id);
            art_sync_fill_str(&dst->listing_id, cand->listing_id);
            art_sync_fill_str(&dst->media_uri, cand->media_uri);
            art_sync_fill_str(&dst->extension_id, cand->extension_id);
            art_sync_fill_str(&dst->connection_id, cand->connection_id);
            art_sync_fill_str(&dst->artwork_ref, cand->artwork_ref);
            art_sync_fill_str(&dst->artwork_sha256, cand->artwork_sha256);
            art_sync_fill_str(&dst->route_id, cand->route_id);
            art_sync_fill_str(&dst->artwork_handle, cand->artwork_handle);
            if (cand->prefer_release) dst->prefer_release = true;
            if (cand->detail) dst->detail = true;
            if (cand->account_avatar) dst->account_avatar = true;
            if (dst->serial == 0ULL && cand->serial > 0ULL) dst->serial = cand->serial;

            const mzt_art_entry *e = mzt_ipc_artwork_entry(st, dst->key);
            bool resident = dst->resident && art_sync_entry_is_resident(st, e, dst->source, dst->tier, dst->force_check);
            if (!resident && e && (e->needs_recheck || (e->status != MZT_ART_READY &&
                mzt_ipc_artwork_needs_recheck(e, now_ms, ext_ready_changed)))) {
                dst->force_check = true;
            }
            dst->resident = resident;
            return;
        }
    }
    if (set->count >= (size_t)MZT_ART_SYNC_MAX_ITEMS) {
        art_telemetry_note_skip(tel_ui, tel_ipc, st, cand->key, 5U, "cap_reached");
        return;
    }

    const mzt_art_entry *e = mzt_ipc_artwork_entry(st, cand->key);
    bool visible = cand->priority != MZT_ART_PRIO_PREFETCH;
    bool force = cand->force_check || (visible && tel_ui && tel_ui->art_retry_visible && e &&
                 (e->status == MZT_ART_DEFINITIVE_MISS || e->status == MZT_ART_TRANSIENT_MISS));
    /* Validate on entry to the viewport, including a prefetched hit or a
     * previous negative. An unchanged viewport does no filesystem polling. */
    bool revalidate = e && cand->serial && cand->serial != e->catalogue_serial;
    if (tel_ui && visible && cand->source == MZT_ART_SRC_LOCAL &&
        (cand->file_path || cand->directory) && set->local_count < MZT_ART_SYNC_MAX_ITEMS) {
        uint64_t id = art_sync_fnv1a64_str(UINT64_C(14695981039346656037), cand->key);
        set->local_visible[set->local_count++] = id;
        size_t i = 0;
        while (i < tel_ui->art_local_count && tel_ui->art_local_visible[i] != id) ++i;
        if (i == tel_ui->art_local_count && e && e->local_source &&
            (e->status == MZT_ART_READY || e->status == MZT_ART_DEFINITIVE_MISS))
            revalidate = true;
    }
    if (e != NULL && !force && !revalidate) {
        if (e->status == MZT_ART_NONE && !ext_ready_changed &&
            e->next_retry_ms > 0.0 && now_ms < e->next_retry_ms) {
            return;
        }
        if (e->status == MZT_ART_DEFINITIVE_MISS && !e->needs_recheck) {
            art_telemetry_note_skip(tel_ui, tel_ipc, st, cand->key, 3U, "definitive_miss");
            return;
        }
        if (e->status == MZT_ART_TRANSIENT_MISS &&
            !mzt_ipc_artwork_needs_recheck(e, now_ms, ext_ready_changed)) {
            art_telemetry_note_skip(tel_ui, tel_ipc, st, cand->key, 4U, "transient_backoff");
            return;
        }
    }
    bool resident = !revalidate && art_sync_entry_is_resident(st, e, cand->source, tier, force);
    if (!resident && e != NULL && (e->needs_recheck || (e->status != MZT_ART_READY &&
        mzt_ipc_artwork_needs_recheck(e, now_ms, ext_ready_changed)))) {
        force = true;
    }
    mzt_art_sync_item out = *cand;
    out.tier = tier;
    out.resident = resident;
    out.force_check = force;
    set->items[set->count++] = out;
    if (tel_ui != NULL && mzt_ipc_telemetry_active(st)) {
        art_telemetry_clear_skip(tel_ui, out.key);
    }
}

void mzt_art_sync_add(mzt_art_sync_set *set, const mzt_ipc_state *st, const mzt_art_sync_item *cand,
                      double now_ms, bool ext_ready_changed) {
    art_sync_add_internal(set, st, cand, now_ms, ext_ready_changed, NULL, NULL);
}

uint64_t mzt_art_sync_hash(const mzt_art_sync_set *set, int idle_ms) {
    uint64_t h = UINT64_C(14695981039346656037);
    uint8_t moving_bit = (idle_ms == 0) ? 1U : 0U;
    h = art_sync_fnv1a64_bytes(h, &moving_bit, sizeof(moving_bit));
    size_t count = set != NULL ? set->count : 0U;
    h = art_sync_fnv1a64_bytes(h, &count, sizeof(count));
    for (size_t i = 0U; i < count; ++i) {
        const mzt_art_sync_item *it = &set->items[i];
        h = art_sync_fnv1a64_str(h, it->key);
        h = art_sync_fnv1a64_str(h, it->recording_id);
        h = art_sync_fnv1a64_str(h, it->release_id);
        h = art_sync_fnv1a64_str(h, it->listing_id);
        h = art_sync_fnv1a64_str(h, it->media_uri);
        h = art_sync_fnv1a64_str(h, it->extension_id);
        h = art_sync_fnv1a64_str(h, it->connection_id);
        h = art_sync_fnv1a64_str(h, it->artwork_ref);
        h = art_sync_fnv1a64_str(h, it->artwork_sha256);
        h = art_sync_fnv1a64_str(h, it->route_id);
        h = art_sync_fnv1a64_str(h, it->artwork_handle);
        h = art_sync_fnv1a64_bytes(h, &it->serial, sizeof(it->serial));
        h = art_sync_fnv1a64_bytes(h, &it->detail, sizeof(it->detail));
        uint32_t meta = ((uint32_t)it->tier & 0xFFFFU) |
                        (((uint32_t)it->priority & 0xFU) << 16) |
                        (it->prefer_release ? (1U << 22) : 0U);
        h = art_sync_fnv1a64_bytes(h, &meta, sizeof(meta));
    }
    return h;
}

static void art_sync_add(art_sync_set *set, const mzt_ipc_state *st, const mzt_art_sync_item *cand,
                         double now_ms, bool ext_ready_changed, mzt_ui *tel_ui, mzt_ipc *tel_ipc) {
    art_sync_add_internal(set, st, cand, now_ms, ext_ready_changed, tel_ui, tel_ipc);
}

static void art_sync_add_local(art_sync_set *set, const mzt_ipc_state *st, const char *rk,
                               const char *dir, const char *file_path,
                               const char *recording_id, const char *release_id, bool prefer_release,
                               int tier, mzt_art_sync_priority prio, double now_ms, bool ext_ready_changed,
                               mzt_ui *tel_ui, mzt_ipc *tel_ipc) {
    if (rk == NULL || rk[0] == '\0') return;
    bool has_fs = (dir != NULL && dir[0] != '\0') || (file_path != NULL && file_path[0] != '\0');
    bool has_core = (recording_id != NULL && recording_id[0] != '\0') ||
                    (release_id != NULL && release_id[0] != '\0');
    if (!has_fs && !has_core) {
        art_telemetry_note_skip(tel_ui, tel_ipc, st, rk, 2U, "no_source");
        return;
    }
    mzt_art_sync_item it;
    memset(&it, 0, sizeof(it));
    cat_copy(it.key, sizeof(it.key), rk);
    it.source = MZT_ART_SRC_LOCAL;
    it.priority = prio;
    it.tier = tier;
    it.file_path = (file_path != NULL && file_path[0] != '\0') ? file_path : NULL;
    it.directory = (dir != NULL && dir[0] != '\0') ? dir : NULL;
    it.recording_id = (recording_id != NULL && recording_id[0] != '\0') ? recording_id : NULL;
    it.release_id = (release_id != NULL && release_id[0] != '\0') ? release_id : NULL;
    it.prefer_release = prefer_release;
    art_sync_add(set, st, &it, now_ms, ext_ready_changed, tel_ui, tel_ipc);
}

static void art_sync_add_ext(art_sync_set *set, const mzt_ipc_state *st, const char *rk,
                             const char *ext_id, const char *conn_id,
                             const char *art_ref, const char *sha256,
                             const char *route_id, const char *art_handle,
                             const char *media_uri, const char *listing_id,
                             const char *recording_id, const char *release_id, bool prefer_release,
                             bool is_detail, uint64_t serial, int tier,
                             mzt_art_sync_priority prio, double now_ms, bool ext_ready_changed,
                             mzt_ui *tel_ui, mzt_ipc *tel_ipc) {
    if (rk == NULL || rk[0] == '\0') return;
    const char *eff_ext = art_sync_intern_ext_id(set, ext_id, media_uri);
    bool has_ext = (eff_ext != NULL && eff_ext[0] != '\0');
    bool has_ref = (art_ref != NULL && art_ref[0] != '\0');
    bool has_uri = (media_uri != NULL && media_uri[0] != '\0');
    bool has_listing = (listing_id != NULL && listing_id[0] != '\0');
    bool has_core = (recording_id != NULL && recording_id[0] != '\0') ||
                    (release_id != NULL && release_id[0] != '\0');
    if ((!has_ext && !has_uri) || (!has_ref && !has_uri && !has_listing && !has_core)) {
        art_telemetry_note_skip(tel_ui, tel_ipc, st, rk, 2U, "no_source");
        return;
    }
    mzt_art_sync_item it;
    memset(&it, 0, sizeof(it));
    cat_copy(it.key, sizeof(it.key), rk);
    it.source = MZT_ART_SRC_EXTENSION;
    it.priority = prio;
    it.tier = tier;
    it.extension_id = has_ext ? eff_ext : NULL;
    it.connection_id = (conn_id != NULL && conn_id[0] != '\0') ? conn_id : NULL;
    it.artwork_ref = has_ref ? art_ref : "";
    it.artwork_sha256 = (sha256 != NULL && sha256[0] != '\0') ? sha256 : NULL;
    it.route_id = (route_id != NULL && route_id[0] != '\0') ? route_id : NULL;
    it.artwork_handle = (art_handle != NULL && art_handle[0] != '\0') ? art_handle : NULL;
    it.media_uri = has_uri ? media_uri : NULL;
    it.listing_id = has_listing ? listing_id : NULL;
    it.recording_id = (recording_id != NULL && recording_id[0] != '\0') ? recording_id : NULL;
    it.release_id = (release_id != NULL && release_id[0] != '\0') ? release_id : NULL;
    it.prefer_release = prefer_release;
    it.detail = is_detail;
    it.serial = serial;
    art_sync_add(set, st, &it, now_ms, ext_ready_changed, tel_ui, tel_ipc);
}

static void art_sync_add_row_internal(art_sync_set *set, const mzt_ipc_state *st, const mzt_visible_row_meta *rm,
                                      int tier, mzt_art_sync_priority prio, double now_ms, bool ext_ready_changed,
                                      mzt_ui *tel_ui, mzt_ipc *tel_ipc) {
    if (rm == NULL || rm->is_dir || rm->is_separator || rm->is_skeleton || !rm->renders_artwork) return;
    char rk[384];
    cat_copy(rk, sizeof(rk), rm->artwork_key);
    if (!*rk) mzt_format_track_art_key("", rm->ext_id, rm->ext_connection_id, rm->ext_artwork_ref,
                                       rm->ext_artwork_sha256, rm->path, rm->listing_id,
                                       rm->recording_id, rm->release_id, rk);
    if (rk[0] == '\0') {
        art_telemetry_note_skip(tel_ui, tel_ipc, st, rm->title[0] != '\0' ? rm->title : "", 1U, "empty_key");
        return;
    }
    bool is_ext_uri = (strncmp(rm->path, "muzaiten-ext:", 13U) == 0);
    if (is_ext_uri || rm->ext_id[0] != '\0') {
        art_sync_add_ext(set, st, rk, rm->ext_id, rm->ext_connection_id,
                         rm->ext_artwork_ref, rm->ext_artwork_sha256,
                         NULL, NULL, rm->path, rm->listing_id,
                         rm->recording_id, rm->release_id, false,
                         false, 0ULL, tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
    } else if (rm->path[0] == '/') {
        art_sync_add_local(set, st, rk, rm->parent_dir[0] != '\0' ? rm->parent_dir : NULL,
                           rm->path, rm->recording_id, rm->release_id, false,
                           tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
    } else if (rm->recording_id[0] != '\0' || rm->release_id[0] != '\0') {
        art_sync_add_local(set, st, rk, NULL, NULL, rm->recording_id, rm->release_id, false,
                           tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
    } else {
        art_telemetry_note_skip(tel_ui, tel_ipc, st, rk, 2U, "no_source");
    }
}

void mzt_art_sync_add_row(mzt_art_sync_set *set, const mzt_ipc_state *st, const mzt_visible_row_meta *rm,
                          int tier, mzt_art_sync_priority prio, double now_ms, bool ext_ready_changed) {
    art_sync_add_row_internal(set, st, rm, tier, prio, now_ms, ext_ready_changed, NULL, NULL);
}

static void art_sync_add_mzt_track(art_sync_set *set, const mzt_ipc_state *st, const mzt_track *tr,
                                   const char *override_recording_id,
                                   int tier, mzt_art_sync_priority prio, double now_ms, bool ext_ready_changed,
                                   mzt_ui *tel_ui, mzt_ipc *tel_ipc) {
    if (tr == NULL) return;
    const char *rec_id = (override_recording_id != NULL && override_recording_id[0] != '\0')
        ? override_recording_id : tr->recording_id;
    char rk[384];
    mzt_format_track_art_key(tr->artwork_key, tr->ext_id, tr->ext_connection_id,
                             tr->ext_artwork_ref, tr->ext_artwork_sha256, tr->path,
                             tr->listing_id, rec_id, tr->release_id, rk);
    if (rk[0] == '\0') return;
    bool is_ext_uri = (strncmp(tr->path, "muzaiten-ext:", 13U) == 0);
    if (is_ext_uri || tr->ext_id[0] != '\0') {
        art_sync_add_ext(set, st, rk, tr->ext_id, tr->ext_connection_id,
                         tr->ext_artwork_ref, tr->ext_artwork_sha256,
                         NULL, NULL, tr->path, tr->listing_id,
                         rec_id, tr->release_id, false,
                         false, 0ULL, tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
    } else if (tr->path[0] == '/') {
        art_sync_add_local(set, st, rk, tr->parent_dir[0] != '\0' ? tr->parent_dir : NULL,
                           tr->path, rec_id, tr->release_id, false,
                           tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
    } else if (rec_id[0] != '\0' || tr->release_id[0] != '\0') {
        art_sync_add_local(set, st, rk, NULL, NULL, rec_id, tr->release_id, false,
                           tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
    }
}

static void art_sync_add_cat_track(art_sync_set *set, const mzt_ipc_state *st, const mzt_cat_track *tr,
                                   int tier, mzt_art_sync_priority prio, double now_ms, bool ext_ready_changed,
                                   mzt_ui *tel_ui, mzt_ipc *tel_ipc) {
    if (tr == NULL) return;
    char rk[384];
    mzt_format_track_art_key(tr->artwork_key, tr->ext_id, tr->ext_connection_id,
                             tr->ext_artwork_ref, tr->ext_artwork_sha256, tr->path,
                             tr->listing_id, tr->recording_id, tr->release_id, rk);
    if (rk[0] == '\0') return;
    bool is_ext_uri = (strncmp(tr->path, "muzaiten-ext:", 13U) == 0);
    if (is_ext_uri || tr->ext_id[0] != '\0') {
        art_sync_add_ext(set, st, rk, tr->ext_id, tr->ext_connection_id,
                         tr->ext_artwork_ref, tr->ext_artwork_sha256,
                         NULL, NULL, tr->path, tr->listing_id,
                         tr->recording_id, tr->release_id, false,
                         false, 0ULL, tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
    } else if (tr->path[0] == '/') {
        art_sync_add_local(set, st, rk, tr->parent_dir[0] != '\0' ? tr->parent_dir : NULL,
                           tr->path, tr->recording_id, tr->release_id, false,
                           tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
    } else if (tr->recording_id[0] != '\0' || tr->release_id[0] != '\0') {
        art_sync_add_local(set, st, rk, NULL, NULL, tr->recording_id, tr->release_id, false,
                           tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
    }
}

static void art_sync_add_album(art_sync_set *set, const mzt_ipc_state *st, const mzt_cat_album *al,
                               int tier, mzt_art_sync_priority prio, double now_ms, bool ext_ready_changed,
                               mzt_ui *tel_ui, mzt_ipc *tel_ipc) {
    if (al == NULL) return;
    char rk[384];
    mzt_format_album_art_key(al, rk);
    art_sync_add_local(set, st, rk, al->representative_dir, al->sample_path,
                       NULL, al->release_id, true,
                       tier, prio, now_ms, ext_ready_changed, tel_ui, tel_ipc);
}

static int center_out_idx(int step, int count) {
    int mid = count / 2;
    if (step == 0) return mid;
    return (step & 1) ? (mid - (step + 1) / 2) : (mid + step / 2);
}

static void art_sync_prefetch_table_index(art_sync_set *set, mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                          int gidx, int row_art_tier, double now_ms, bool ext_ready_changed,
                                          mzt_track **obs_tracks, size_t *obs_count) {
    if (gidx < 0) return;
    if (ui->view == MZT_VIEW_QUEUE) {
        int local = gidx - st->queue_slice_offset;
        if (local >= 0 && (size_t)local < st->queue_count) {
            art_sync_add_mzt_track(set, st, &st->queue_items[local], NULL, row_art_tier,
                                   MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
        }
    } else if (ui->view == MZT_VIEW_PLAYLISTS) {
        if (ui->observed.id[0]) {
            const mzt_json *items = mzt_json_get(mzt_observed_record(ui, st), "items");
            if ((size_t)gidx < mzt_json_len(items) && obs_tracks != NULL && obs_count != NULL &&
                *obs_count < (size_t)MZT_ART_SYNC_MAX_ITEMS) {
                if (*obs_tracks == NULL) {
                    *obs_tracks = calloc((size_t)MZT_ART_SYNC_MAX_ITEMS, sizeof(**obs_tracks));
                    if (*obs_tracks == NULL) return;
                }
                /* Keep parsed track storage alive until mzt_ipc_artwork_sync finishes,
                 * because art_sync_set retains pointers into its string fields. */
                mzt_track *saved_track = &(*obs_tracks)[(*obs_count)++];
                mzt_observed_track(mzt_json_at(items, (size_t)gidx), saved_track);
                art_sync_add_mzt_track(set, st, saved_track, NULL, row_art_tier,
                                       MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
            }
        } else if (ui->selected_is_snapshot) {
            if ((size_t)gidx < st->snapshot_track_count) {
                art_sync_add_mzt_track(set, st, &st->snapshot_tracks[gidx], NULL, row_art_tier,
                                       MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
            }
        } else if ((size_t)gidx < st->playlist_track_count) {
            int src_idx = mzt_playlist_source_row(ui, st, gidx);
            if (src_idx >= 0 && (size_t)src_idx < st->playlist_track_count) {
                art_sync_add_mzt_track(set, st, &st->playlist_tracks[src_idx].track,
                                       st->playlist_tracks[src_idx].recording_id, row_art_tier,
                                       MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
            }
        }
    } else if (ui->view == MZT_VIEW_SEARCH) {
        if ((size_t)gidx < st->search_hit_count) {
            art_sync_add_mzt_track(set, st, &st->search_hits[gidx].track, NULL, row_art_tier,
                                   MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
        }
    } else if (ui->view == MZT_VIEW_LIBRARY) {
        if (gidx < ui->catalog.track_count) {
            art_sync_add_cat_track(set, st, &ui->catalog.tracks[gidx], row_art_tier,
                                   MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
        }
    }
}

static void art_sync_add_ext_avatar(art_sync_set *set, const mzt_ipc_state *st,
                                    const char *rk, const char *ext_id, const char *conn_id,
                                    const char *art_ref, const char *sha256, int tier,
                                    double now_ms, bool ext_ready_changed,
                                    mzt_ui *tel_ui, mzt_ipc *tel_ipc) {
    if (rk == NULL || rk[0] == '\0' || ext_id == NULL || ext_id[0] == '\0' ||
        art_ref == NULL || art_ref[0] == '\0') {
        return;
    }
    mzt_art_sync_item it;
    memset(&it, 0, sizeof(it));
    cat_copy(it.key, sizeof(it.key), rk);
    it.source = MZT_ART_SRC_EXTENSION;
    it.priority = MZT_ART_PRIO_VIEWPORT;
    it.tier = tier;
    it.extension_id = ext_id;
    it.connection_id = (conn_id != NULL && conn_id[0] != '\0') ? conn_id : NULL;
    it.artwork_ref = art_ref;
    it.artwork_sha256 = (sha256 != NULL && sha256[0] != '\0') ? sha256 : NULL;
    it.account_avatar = true;
    art_sync_add(set, st, &it, now_ms, ext_ready_changed, tel_ui, tel_ipc);
}

static void sync_desired_artwork_set(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                     int current_art_tier, int album_art_tier, int row_art_tier,
                                     double now_ms, bool ext_ready_changed, bool enoent_popped) {
    art_scroll_sample(ui, now_ms);
    int idle_ms = art_scroll_idle_ms(ui, now_ms);

    art_sync_set set;
    memset(&set, 0, sizeof(set));
    mzt_track *obs_prefetch_tracks = NULL;
    size_t obs_prefetch_count = 0U;
    char active_av_conn[96] = "";
    char active_av_ref[256] = "";
    char active_av_sha[96] = "";

    /* Emit opt-in Tier A fallback transitions (zero cost when telemetry disabled). */
    if (mzt_ipc_telemetry_active(st)) {
        art_telemetry_check_fallback_rows(ui, ipc, st, ui->vis_rows, ui->vis_row_count, "main");
        art_telemetry_check_fallback_rows(ui, ipc, st, ui->vis_rs_rows, ui->vis_rs_row_count, "rs_queue");
        art_telemetry_check_fallback_rows(ui, ipc, st, ui->vis_drawer_rows, ui->vis_drawer_row_count, "drawer");
    }

    bool cur_changed = false;
    /* P0 (critical): Active playing track artwork */
    if (mzt_ipc_has_active_track(st)) {
        cur_changed = !ui->live_art_current_requested ||
                      ui->live_art_current_gen_sent != st->current_track_gen;
        const char *ckey = "__current__";
        bool force = st->current_artwork_needs_recheck;
        mzt_art_sync_item cur_it;
        memset(&cur_it, 0, sizeof(cur_it));
        cat_copy(cur_it.key, sizeof(cur_it.key), ckey);
        cur_it.source = MZT_ART_SRC_CURRENT;
        cur_it.priority = MZT_ART_PRIO_CRITICAL;
        cur_it.tier = current_art_tier;
        cur_it.force_check = force;
        cur_it.recording_id = st->current_recording_id[0] != '\0' ? st->current_recording_id : NULL;
        cur_it.release_id = st->current_release_id[0] != '\0' ? st->current_release_id : NULL;
        cur_it.listing_id = st->current_listing_id[0] != '\0' ? st->current_listing_id : NULL;
        cur_it.media_uri = st->current_path[0] != '\0' ? st->current_path : NULL;
        cur_it.prefer_release = false;
        art_sync_add(&set, st, &cur_it, now_ms, ext_ready_changed, ui, ipc);
    }

    /* P1 (viewport, center-out): Library album grid & Music Explorer drawer */
    if (ui->view == MZT_VIEW_LIBRARY) {
        int alb_n = ui->vis_album_count > 0 ? ui->vis_album_count
                  : (ui->catalog.album_count < 24 ? ui->catalog.album_count : 24);
        for (int step = 0; step < alb_n && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++step) {
            int pos = center_out_idx(step, alb_n);
            if (pos < 0 || pos >= alb_n) continue;
            int aidx = ui->vis_album_count > 0 ? ui->vis_album_indices[pos] : pos;
            if (aidx < 0 || aidx >= ui->catalog.album_count) continue;
            art_sync_add_album(&set, st, &ui->catalog.albums[aidx], album_art_tier,
                               MZT_ART_PRIO_VIEWPORT, now_ms, ext_ready_changed, ui, ipc);
        }
        for (int step = 0; step < ui->vis_drawer_row_count && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++step) {
            int pos = center_out_idx(step, ui->vis_drawer_row_count);
            if (pos < 0 || pos >= ui->vis_drawer_row_count) continue;
            art_sync_add_row_internal(&set, st, &ui->vis_drawer_rows[pos], row_art_tier,
                                      MZT_ART_PRIO_VIEWPORT, now_ms, ext_ready_changed, ui, ipc);
        }
    }

    /* P1 (viewport, center-out): Visible main-table rows */
    bool main_renders_art = false;
    for (int step = 0; step < ui->vis_row_count && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++step) {
        int pos = center_out_idx(step, ui->vis_row_count);
        if (pos < 0 || pos >= ui->vis_row_count) continue;
        if (ui->vis_rows[pos].renders_artwork) main_renders_art = true;
        art_sync_add_row_internal(&set, st, &ui->vis_rows[pos], row_art_tier,
                                  MZT_ART_PRIO_VIEWPORT, now_ms, ext_ready_changed, ui, ipc);
    }

    /* P1 (viewport, center-out): Visible Right-Sidebar queue rows */
    const int rs_row_art_tier = 64;
    bool rs_renders_art = false;
    for (int step = 0; step < ui->vis_rs_row_count && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++step) {
        int pos = center_out_idx(step, ui->vis_rs_row_count);
        if (pos < 0 || pos >= ui->vis_rs_row_count) continue;
        if (ui->vis_rs_rows[pos].renders_artwork) rs_renders_art = true;
        art_sync_add_row_internal(&set, st, &ui->vis_rs_rows[pos], rs_row_art_tier,
                                  MZT_ART_PRIO_VIEWPORT, now_ms, ext_ready_changed, ui, ipc);
    }

    /* P1 (viewport): Active Extension account avatar and open account-picker avatars */
    if (ui->view == MZT_VIEW_EXTENSIONS && st->conn == MZT_CONN_CONNECTED) {
        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
        if (aext != NULL && mzt_ext_acct_button_mode(ui, st, aext) == MZT_EXT_ACCT_BTN_AVATAR) {
            (void)mzt_ext_active_account_info(st, aext,
                                              active_av_conn, sizeof(active_av_conn), NULL,
                                              NULL, 0U, NULL, 0U,
                                              active_av_ref, sizeof(active_av_ref),
                                              active_av_sha, sizeof(active_av_sha));
            if (active_av_ref[0] != '\0' && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS) {
                char rk[384];
                mzt_ext_format_avatar_key(aext->id, active_av_conn, active_av_ref, active_av_sha, rk);
                art_sync_add_ext_avatar(&set, st, rk, aext->id, active_av_conn,
                                        active_av_ref, active_av_sha, 128,
                                        now_ms, ext_ready_changed, ui, ipc);
            }
            if ((ui->ext_acct_popover_open || (ui->ctx_menu.open && ui->ctx_menu.is_ext_hub)) &&
                (st->ext_accounts_ext_id[0] == '\0' || strcmp(st->ext_accounts_ext_id, aext->id) == 0)) {
                for (size_t ai = 0U; ai < st->ext_account_count && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++ai) {
                    const mzt_ext_account *acc = &st->ext_accounts[ai];
                    if (acc->avatar_ref[0] == '\0') continue;
                    char rk[384];
                    mzt_ext_format_avatar_key(aext->id, active_av_conn, acc->avatar_ref, acc->avatar_sha256, rk);
                    art_sync_add_ext_avatar(&set, st, rk, aext->id, active_av_conn,
                                            acc->avatar_ref, acc->avatar_sha256, 128,
                                            now_ms, ext_ready_changed, ui, ipc);
                }
            }
        }
    }

    /* P1 (viewport, center-out): Visible Extension catalogue hero & cards/rows */
    if (ui->view == MZT_VIEW_EXTENSIONS && st->ext_route_open && st->ext_active_id[0] != '\0') {
        if (st->ext_in_detail && st->ext_has_detail_root &&
            st->ext_detail_root.artwork_ref[0] != '\0' && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS) {
            char rk[384];
            mzt_ext_format_art_key(st, &st->ext_detail_root, rk);
            art_sync_add_ext(&set, st, rk, st->ext_active_id, st->ext_connection_id,
                             st->ext_detail_root.artwork_ref, st->ext_detail_root.artwork_sha256,
                             st->ext_route_id, st->ext_detail_root.artwork_handle,
                             NULL, NULL,
                             st->ext_detail_root.recording_id, st->ext_detail_root.release_id,
                             ext_item_prefers_release(&st->ext_detail_root),
                             true, st->ext_detail_serial, 512,
                             MZT_ART_PRIO_VIEWPORT, now_ms, ext_ready_changed, ui, ipc);
        }
        for (int step = 0; step < ui->ext_vis_art_count && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++step) {
            int pos = center_out_idx(step, ui->ext_vis_art_count);
            if (pos < 0 || pos >= ui->ext_vis_art_count) continue;
            const mzt_ext_vis_art *va = &ui->ext_vis_art[pos];
            if (va->item_index < 0 || (size_t)va->item_index >= st->ext_item_count) continue;
            const mzt_ext_item *it = &st->ext_items[va->item_index];
            if (it->artwork_ref[0] == '\0') continue;
            int sz = mzt_artwork_canonical_tier(va->size_px > 0 ? va->size_px : 256, false);
            char rk[384];
            mzt_ext_format_art_key(st, it, rk);
            uint64_t ser = va->is_detail ? st->ext_detail_serial : st->ext_page_serial;
            art_sync_add_ext(&set, st, rk, st->ext_active_id, st->ext_connection_id,
                             it->artwork_ref, it->artwork_sha256,
                             st->ext_route_id, it->artwork_handle,
                             NULL, NULL,
                             it->recording_id, it->release_id, ext_item_prefers_release(it),
                             va->is_detail, ser, sz,
                             MZT_ART_PRIO_VIEWPORT, now_ms, ext_ready_changed, ui, ipc);
        }
    }

    /* P2 (prefetch): Directional overscan (+1 viewport ahead, +0.25 behind) ONLY when |v| < 1.5 vp/s */
    if (fabs(ui->art_scroll_velocity_vps) < 1.5 && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS) {
        bool forward = (ui->art_scroll_dir >= 0.0);

        if (ui->view == MZT_VIEW_LIBRARY && ui->vis_album_count > 0 && ui->catalog.album_count > 0) {
            int min_a = ui->vis_album_indices[0];
            int max_a = ui->vis_album_indices[0];
            for (int i = 1; i < ui->vis_album_count; ++i) {
                if (ui->vis_album_indices[i] < min_a) min_a = ui->vis_album_indices[i];
                if (ui->vis_album_indices[i] > max_a) max_a = ui->vis_album_indices[i];
            }
            int ahead = ui->vis_album_count;
            int behind = (ui->vis_album_count + 3) / 4;
            int first_dir = forward ? 1 : -1;
            for (int pass = 0; pass < 2 && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++pass) {
                int dir = (pass == 0) ? first_dir : -first_dir;
                int span = (pass == 0) ? ahead : behind;
                int start = (dir > 0) ? (max_a + 1) : (min_a - 1);
                for (int k = 0; k < span && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++k) {
                    int idx = start + dir * k;
                    if (idx < 0 || idx >= ui->catalog.album_count) break;
                    art_sync_add_album(&set, st, &ui->catalog.albums[idx], album_art_tier,
                                       MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
                }
            }
        }

        if (main_renders_art && ui->vis_row_count > 0 && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS) {
            int min_g = -1;
            int max_g = -1;
            for (int i = 0; i < ui->vis_row_count; ++i) {
                const mzt_visible_row_meta *rm = &ui->vis_rows[i];
                if (rm->is_skeleton || rm->is_separator || rm->global_index < 0) continue;
                if (min_g < 0 || rm->global_index < min_g) min_g = rm->global_index;
                if (max_g < 0 || rm->global_index > max_g) max_g = rm->global_index;
            }
            if (min_g >= 0 && max_g >= 0) {
                int ahead = ui->vis_row_count;
                int behind = (ui->vis_row_count + 3) / 4;
                int first_dir = forward ? 1 : -1;
                for (int pass = 0; pass < 2 && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++pass) {
                    int dir = (pass == 0) ? first_dir : -first_dir;
                    int span = (pass == 0) ? ahead : behind;
                    int start = (dir > 0) ? (max_g + 1) : (min_g - 1);
                    for (int k = 0; k < span && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++k) {
                        int gidx = start + dir * k;
                        if (gidx < 0) break;
                        art_sync_prefetch_table_index(&set, ui, ipc, st, gidx, row_art_tier, now_ms, ext_ready_changed,
                                                      &obs_prefetch_tracks, &obs_prefetch_count);
                    }
                }
            }
        }

        if (rs_renders_art && ui->vis_rs_row_count > 0 && st->queue_count > 0U &&
            set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS) {
            int min_g = -1;
            int max_g = -1;
            for (int i = 0; i < ui->vis_rs_row_count; ++i) {
                const mzt_visible_row_meta *rm = &ui->vis_rs_rows[i];
                if (rm->is_skeleton || rm->is_separator || rm->global_index < 0) continue;
                if (min_g < 0 || rm->global_index < min_g) min_g = rm->global_index;
                if (max_g < 0 || rm->global_index > max_g) max_g = rm->global_index;
            }
            if (min_g >= 0 && max_g >= 0) {
                int ahead = ui->vis_rs_row_count;
                int behind = (ui->vis_rs_row_count + 3) / 4;
                for (int k = 0; k < ahead && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++k) {
                    int local = (max_g + 1 + k) - st->queue_slice_offset;
                    if (local < 0 || (size_t)local >= st->queue_count) break;
                    art_sync_add_mzt_track(&set, st, &st->queue_items[local], NULL, rs_row_art_tier,
                                           MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
                }
                for (int k = 0; k < behind && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++k) {
                    int local = (min_g - 1 - k) - st->queue_slice_offset;
                    if (local < 0 || (size_t)local >= st->queue_count) break;
                    art_sync_add_mzt_track(&set, st, &st->queue_items[local], NULL, rs_row_art_tier,
                                           MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
                }
            }
        }

        if (ui->view == MZT_VIEW_EXTENSIONS && st->ext_route_open && st->ext_active_id[0] != '\0' &&
            ui->ext_vis_art_count > 0 && st->ext_item_count > 0U &&
            set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS) {
            int min_i = 0;
            int max_i = 0;
            int def_sz = 0;
            bool is_det = st->ext_in_detail;
            int vis_items = 0;
            for (int i = 0; i < ui->ext_vis_art_count; ++i) {
                const mzt_ext_vis_art *va = &ui->ext_vis_art[i];
                if (va->item_index < 0) continue;
                if (vis_items == 0) {
                    min_i = max_i = va->item_index;
                    def_sz = va->size_px;
                    is_det = va->is_detail;
                } else {
                    if (va->item_index < min_i) min_i = va->item_index;
                    if (va->item_index > max_i) max_i = va->item_index;
                    if (def_sz <= 0 && va->size_px > 0) def_sz = va->size_px;
                }
                vis_items++;
            }
            if (vis_items > 0) {
                if (def_sz <= 0) def_sz = is_det ? row_art_tier : 256;
                int ahead = vis_items;
                int behind = (vis_items + 3) / 4;
                int sz = mzt_artwork_canonical_tier(def_sz, false);
                uint64_t ser = is_det ? st->ext_detail_serial : st->ext_page_serial;
                int first_dir = forward ? 1 : -1;
                for (int pass = 0; pass < 2 && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++pass) {
                    int dir = (pass == 0) ? first_dir : -first_dir;
                    int span = (pass == 0) ? ahead : behind;
                    int start = (dir > 0) ? (max_i + 1) : (min_i - 1);
                    for (int k = 0; k < span && set.count < (size_t)MZT_ART_SYNC_MAX_ITEMS; ++k) {
                        int idx = start + dir * k;
                        if (idx < 0 || (size_t)idx >= st->ext_item_count) break;
                        const mzt_ext_item *it = &st->ext_items[idx];
                        if (it->artwork_ref[0] == '\0') continue;
                        char rk[384];
                        mzt_ext_format_art_key(st, it, rk);
                        art_sync_add_ext(&set, st, rk, st->ext_active_id, st->ext_connection_id,
                                         it->artwork_ref, it->artwork_sha256,
                                         st->ext_route_id, it->artwork_handle,
                                         NULL, NULL,
                                         it->recording_id, it->release_id, ext_item_prefers_release(it),
                                         is_det, ser, sz,
                                         MZT_ART_PRIO_PREFETCH, now_ms, ext_ready_changed, ui, ipc);
                    }
                }
            }
        }
    }

    if (set.count == 0U && ui->art_sync_last_sent_ms <= 0.0) {
        ui->art_retry_visible = false;
        ui->art_sync_dirty = false;
        free(obs_prefetch_tracks);
        return;
    }

    /* Hash desired set + settled state to throttle artwork-sync at 50 ms with trailing edge. */
    uint64_t h = mzt_art_sync_hash(&set, idle_ms);
    h = art_sync_fnv1a64_bytes(h, set.local_visible, set.local_count * sizeof(uint64_t));

    bool has_unrequested = false;
    bool has_force_check = false;
    for (size_t i = 0U; i < set.count; ++i) {
        const mzt_art_sync_item *it = &set.items[i];
        if (it->force_check) {
            has_force_check = true;
            break;
        }
        if (it->resident) continue;
        const mzt_art_entry *e = mzt_ipc_artwork_entry(st, it->key);
        if (e == NULL ||
            (e->status == MZT_ART_NONE &&
             (e->next_retry_ms <= 0.0 || now_ms >= e->next_retry_ms || ext_ready_changed)) ||
            (e->status == MZT_ART_PENDING && e->sync_epoch != st->art_sync_epoch) ||
            (e->status == MZT_ART_READY && e->delivered_tier < it->tier && e->requested_tier < it->tier) ||
            (e->status == MZT_ART_PENDING && e->requested_tier < it->tier)) {
            has_unrequested = true;
            break;
        }
    }

    if (h != ui->art_sync_last_hash || (ui->art_sync_last_was_moving && idle_ms > 0) ||
        ext_ready_changed || enoent_popped || cur_changed || has_unrequested || has_force_check) {
        ui->art_sync_dirty = true;
    }

    bool throttle_ok = (ui->art_sync_last_sent_ms <= 0.0) ||
                       ((now_ms - ui->art_sync_last_sent_ms) >= 50.0) ||
                       ui->art_scroll_force_idle || cur_changed;
    if (ui->art_sync_dirty && throttle_ok) {
        mzt_art_sync_item send_items[MZT_ART_SYNC_MAX_ITEMS];
        size_t send_count = 0U;
        for (size_t i = 0U; i < set.count; ++i) {
            const mzt_art_sync_item *it = &set.items[i];
            if (it->priority == MZT_ART_PRIO_PREFETCH && it->resident && !it->force_check) {
                continue;
            }
            if (mzt_ipc_telemetry_active(st) && it->force_check) {
                const mzt_art_entry *pe = mzt_ipc_artwork_entry(st, it->key);
                if (pe != NULL && pe->status == MZT_ART_PENDING && pe->pending_since_ms > 0.0 &&
                    (now_ms - pe->pending_since_ms) >= MZT_ART_PENDING_DEADLINE_MS) {
                    mzt_ipc_telemetry_pending_timeout(ipc, it->key,
                                                      (int64_t)(now_ms - pe->pending_since_ms),
                                                      it->tier);
                }
            }
            send_items[send_count++] = *it;
        }
        if (mzt_ipc_artwork_sync(ipc, idle_ms, send_items, send_count)) {
            ui->art_retry_visible = false;
            ui->art_local_count = set.local_count;
            memcpy(ui->art_local_visible, set.local_visible, set.local_count * sizeof(uint64_t));
            ui->art_sync_last_hash = h;
            ui->art_sync_last_sent_ms = now_ms;
            ui->art_sync_dirty = false;
            ui->art_sync_last_was_moving = (idle_ms == 0);
            ui->art_scroll_force_idle = false;
            if (mzt_ipc_has_active_track(st)) {
                ui->live_art_current_requested = true;
                ui->live_art_current_gen_sent = st->current_track_gen;
            }
            if (ext_ready_changed) {
                ui->live_seen_ext_ready_gen = st->ext_ready_gen;
            }
        }
    }
    free(obs_prefetch_tracks);
}

static void clear_history_pending_sel(mzt_history_pane *pane) {
    if (pane == NULL) return;
    free(pane->pending_sel);
    pane->pending_sel = NULL;
    pane->pending_sel_count = 0U;
    pane->pending_sel_rows = 0U;
    pane->has_pending_anchor = false;
    pane->has_pending_focus = false;
    pane->pending_sel_serial = 0;
    pane->pending_sel_active = false;
}

static bool history_row_key_valid(const mzt_history_row *row) {
    return row != NULL && (row->listen_id[0] != '\0' || row->id > 0);
}

static mzt_history_sel_key history_row_make_key(const mzt_history_row *row) {
    mzt_history_sel_key k = {0};
    k.id = row->id;
    cat_copy(k.listen_id, sizeof(k.listen_id), row->listen_id);
    return k;
}

static bool history_row_matches_key(const mzt_history_row *row, const mzt_history_sel_key *key) {
    if (row == NULL || key == NULL) return false;
    if (key->listen_id[0] != '\0') return strcmp(row->listen_id, key->listen_id) == 0;
    if (key->id > 0) return row->id == key->id;
    return false;
}

static void capture_history_pending_sel(mzt_history_pane *pane, const mzt_ipc_state *st) {
    clear_history_pending_sel(pane);
    if (pane == NULL || pane->selection == NULL || st == NULL ||
        !st->history_loaded || st->history_count == 0U) {
        return;
    }
    size_t sel_n = 0U;
    const size_t *sel = ush_selection_indices(pane->selection, &sel_n);
    if (sel != NULL && sel_n > 0U) {
        pane->pending_sel = (mzt_history_sel_key *)calloc(sel_n, sizeof(*pane->pending_sel));
        if (pane->pending_sel != NULL) {
            for (size_t i = 0U; i < sel_n; ++i) {
                if (sel[i] < st->history_count && history_row_key_valid(&st->history_rows[sel[i]])) {
                    pane->pending_sel[pane->pending_sel_count++] =
                        history_row_make_key(&st->history_rows[sel[i]]);
                    /* New listens push the row down a little. */
                    if (sel[i] + 25U > pane->pending_sel_rows) pane->pending_sel_rows = sel[i] + 25U;
                }
            }
        }
    }
    size_t idx = 0U;
    if (ush_selection_anchor(pane->selection, &idx) && idx < st->history_count &&
        history_row_key_valid(&st->history_rows[idx])) {
        pane->pending_anchor = history_row_make_key(&st->history_rows[idx]);
        pane->has_pending_anchor = true;
    }
    if (ush_selection_focus(pane->selection, &idx) && idx < st->history_count &&
        history_row_key_valid(&st->history_rows[idx])) {
        pane->pending_focus = history_row_make_key(&st->history_rows[idx]);
        pane->has_pending_focus = true;
    }
    pane->pending_sel_active = (pane->pending_sel_count > 0U);
}

void mzt_history_apply_pending_selection(mzt_history_pane *pane, const mzt_ipc_state *st) {
    if (pane == NULL || !pane->pending_sel_active || st == NULL) return;
    if (st->history_read == MZT_READ_ERROR) {
        clear_history_pending_sel(pane);
        return;
    }
    if (st->history_read != MZT_READ_READY || !st->history_loaded) return;
    if (st->history_query_serial != pane->pending_sel_serial) {
        clear_history_pending_sel(pane);
        return;
    }
    if (ush_selection_count(pane->selection) > 0U) {
        clear_history_pending_sel(pane);
        return;
    }
    if (st->history_has_more && st->history_count < pane->pending_sel_rows) return;
    size_t *matched = pane->pending_sel_count > 0U
        ? (size_t *)malloc(pane->pending_sel_count * sizeof(*matched))
        : NULL;
    size_t kept = 0U;
    int new_anchor = -1;
    int new_focus = -1;
    if (matched != NULL) {
        for (size_t i = 0U; i < pane->pending_sel_count; ++i) {
            for (size_t r = 0U; r < st->history_count; ++r) {
                if (history_row_matches_key(&st->history_rows[r], &pane->pending_sel[i])) {
                    matched[kept++] = r;
                    break;
                }
            }
        }
    }
    if (pane->has_pending_anchor) {
        for (size_t r = 0U; r < st->history_count; ++r) {
            if (history_row_matches_key(&st->history_rows[r], &pane->pending_anchor)) {
                new_anchor = (int)r;
                break;
            }
        }
    }
    if (pane->has_pending_focus) {
        for (size_t r = 0U; r < st->history_count; ++r) {
            if (history_row_matches_key(&st->history_rows[r], &pane->pending_focus)) {
                new_focus = (int)r;
                break;
            }
        }
    }
    if (kept > 0U) {
        if (new_focus < 0) new_focus = (int)matched[0];
        if (new_anchor < 0) new_anchor = new_focus;
        mzt_ush_selection_restore(pane->selection, matched, kept, st->history_count, new_anchor, new_focus);
    }
    free(matched);
    clear_history_pending_sel(pane);
}

static void reset_history_pane(mzt_history_pane *pane) {
    clear_history_pending_sel(pane);
    ush_selection_clear(pane->selection);
    pane->tabs[0].y = 0.0;
    mzt_smooth_cancel(&pane->tabs[0].smooth);
    (void)mzt_overlay_sb_mouse_up(&pane->tabs[0].sb);
}

void mzt_ui_sync_history(mzt_ui *ui, mzt_ipc *ipc, double now_ms) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int surface = history_surface(ui);
    if (surface == 0 || st == NULL || st->conn != MZT_CONN_CONNECTED ||
        !st->hello_done || st->protocol_version < 2) {
        if (ui->view != MZT_VIEW_HISTORY && ui->active_modal != MZT_MODAL_SCROBBLING) {
            ui->live_history_surface = 0;
        }
        return;
    }

    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    const char (*destinations)[96] = (const char (*)[96])pane->destinations;
    size_t dest_count = (size_t)pane->destination_count;
    bool reload = ui->live_history_surface != surface || ui->live_history_dirty ||
        ui->live_history_subtab != mzt_ui_active_history_subtab(ui) ||
        ui->live_history_connection != st->connection_generation;
    if (reload || ui->live_seen_scrobble_rev != st->scrobble_push_rev) {
        ui->live_history_surface = surface;
        ui->live_history_subtab = mzt_ui_active_history_subtab(ui);
        ui->live_history_connection = st->connection_generation;
        ui->live_seen_scrobble_rev = st->scrobble_push_rev;
        ui->live_history_dirty = false;
        bool skip_history_fetch = false;
        if (reload) {
            if (pane == &ui->history_view && ui->history_scroll_restore) {
                clear_history_pending_sel(pane);
                ush_selection_clear(pane->selection);
            } else {
                reset_history_pane(pane);
            }
            /* Trap #2: adopt a fresh or in-flight History prefetch without duplicate fetch. */
            if (surface == 1) {
                mzt_prefetch_adopt adopted = mzt_ipc_adopt_history_prefetch(ipc, destinations, dest_count, now_ms);
                if (adopted != MZT_PREFETCH_ADOPT_MISS) {
                    skip_history_fetch = true;
                }
            }
        } else {
            /* In-place refresh on live scrobble updates: keep scroll position
             * and remap selection by listen ID once the refreshed rows arrive. */
            if (!pane->pending_sel_active || ush_selection_count(pane->selection) > 0U)
                capture_history_pending_sel(pane, st);
            ush_selection_clear(pane->selection);
            /* Only the first page comes back at once. Hold the place until the others follow. */
            if (pane == &ui->history_view && st->history_count > 200U) ui->history_scroll_restore = true;
        }
        if (!skip_history_fetch) {
            (void)mzt_ipc_fetch_history(ipc, 0, 200, "", destinations, dest_count);
            if (!reload && pane->pending_sel_active) {
                pane->pending_sel_serial = st->history_query_serial;
            }
        }
        (void)mzt_ipc_fetch_history_stats(ipc);
        if (reload || st->scrobblers_requested_rev != st->scrobble_push_rev)
            (void)mzt_ipc_fetch_scrobblers(ipc);
        return;
    }

    mzt_history_apply_pending_selection(pane, st);

    if (mzt_ui_active_history_subtab(ui) == 1 && st->scrobbler_backfill.running &&
        now_ms - ui->live_ext_signin_poll_ms >= 1200.0) {
        ui->live_ext_signin_poll_ms = now_ms;
        (void)mzt_ipc_fetch_scrobblers(ipc);
    }

    if (mzt_ui_active_history_subtab(ui) == 0 && st->history_read == MZT_READ_READY && st->history_has_more &&
        pane->drawn_query_serial == st->history_query_serial && ui->active_modal != MZT_MODAL_CONFIRM_FORGET) {
        const mzt_history_scroll *scroll = &pane->tabs[0];
        int row_height = ui->layout.history_row_height >= 18 ? ui->layout.history_row_height : 20;
        double end = (scroll->y + (double)scroll->viewport.height) / (double)row_height;
        bool wanted = end + 24.0 >= (double)st->history_count ||
            (pane->pending_sel_active && st->history_count < pane->pending_sel_rows);
        if (scroll->viewport.height > 0.0f && st->history_count > 0U && wanted) {
            (void)mzt_ipc_fetch_history(ipc, (int)st->history_count, 200, "", destinations, dest_count);
        }
    }
}

#include "ui_observed.inc"

void mzt_ui_sync_live_ipc(mzt_ui *ui, mzt_ipc *ipc, double now_ms) {
    if (ui == NULL || ipc == NULL) return;
    ui->files_ipc = ipc;
    mzt_ui_sync_history(ui, ipc, now_ms);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    library_sync_marks(ui, st);
    if (st != NULL && ui->seen_scrobbler_address != st->scrobbler_address_serial && ui->dlg.active == MZT_DLG_NONE) {
        ui->seen_scrobbler_address = st->scrobbler_address_serial;
        mzt_dialogs_confirm(ui, MZT_CONFIRM_UNENCRYPTED_SCROBBLER, NULL, ipc, NULL);
        cat_copy(ui->dlg.confirm_scrobbler.id, sizeof(ui->dlg.confirm_scrobbler.id), st->scrobbler_address_id);
        cat_copy(ui->dlg.confirm_scrobbler.endpoint, sizeof(ui->dlg.confirm_scrobbler.endpoint), st->scrobbler_address);
    }
    mzt_queue_page_sync(ui, ipc);
    if (!mzt_has_any_overlay(ui)) {
        mzt_queue_step_action(ui, ipc, now_ms);
        mzt_rs_queue_sync(ui, st);
        mzt_rs_queue_step_action(ui, ipc, now_ms);
    }
    if (st == NULL || st->conn != MZT_CONN_CONNECTED || !st->hello_done || st->protocol_version < 2) {
        return;
    }

    if (ui->observed_saved_rev != st->observed_saved_rev) {
        ui->observed_saved_rev = st->observed_saved_rev;
        ++ui->observed.refresh;
    }
    observed_sync(ui, ipc, st);
    if (ui->ext_cache_connection != st->connection_generation) {
        ui->ext_cache_connection = st->connection_generation;
        ui->art_local_count = 0;
        ui->art_sync_last_hash = 0;
        ui->live_art_current_requested = false;
        ui->live_ext_opened_id[0] = 0;
        ui->live_ext_list_requested = false;
        /* Requests died with the old connection, and events sent in between were missed. */
        ui->live_lib_init_requested = false;
        ui->live_radio_init_requested = false;
        (void)mzt_str_assign(&ui->live_search_sent, "");
        ui->live_playlists_requested = false;
        ui->live_seen_playlist_list_rev = 0ULL;
        cat_copy(ui->live_store_generation, sizeof(ui->live_store_generation), st->store_generation);
        ui->live_playlist_tracks_id_sent = -1;
        ui->live_playlist_tracks_core_sent[0] = '\0';
        ui->live_snapshot_key_sent[0] = '\0';
        ui->pl_connect_prefetch_conn = 0ULL;
        ui->pl_reset_scroll_on_load = false;
        ui->pl_switch_since_ms = 0.0;
        ui->prefetch = (mzt_prefetch_state){0};
        ui->prefetch_expire_deadline_ns = 0ULL;
    }
    if (st->store_generation[0] != '\0' &&
        strcmp(ui->live_store_generation, st->store_generation) != 0) {
        bool switched_store = (ui->live_store_generation[0] != '\0');
        cat_copy(ui->live_store_generation, sizeof(ui->live_store_generation), st->store_generation);
        if (switched_store) {
            ui->live_playlists_requested = false;
            ui->live_seen_playlist_list_rev = 0ULL;
            ui->live_playlist_tracks_id_sent = -1;
            ui->live_playlist_tracks_core_sent[0] = '\0';
            ui->live_snapshot_key_sent[0] = '\0';
            ui->pl_connect_prefetch_conn = 0ULL;
            ui->pl_reset_scroll_on_load = false;
            ui->pl_switch_since_ms = 0.0;
            ui->prefetch = (mzt_prefetch_state){0};
            ui->prefetch_expire_deadline_ns = 0ULL;
        }
    }
    if (st->store_generation[0] != '\0' && strcmp(ui->files_store_generation, st->store_generation) != 0) {
        /* Folders and roots of another library, whichever connection it came over. */
        if (ui->files_store_generation[0] != '\0') files_forget_rows(ui);
        cat_copy(ui->files_store_generation, sizeof(ui->files_store_generation), st->store_generation);
    }
    if (st->files_roots_loaded && ui->files_current_path[0] == '/') ui->files_outside = mzt_files_outside_library(ui);
    if (st->ext_cached && ui->ext_visit_pending && ui->ext_history && ui->ext_history->count) {
        const mzt_ext_nav_entry *entry = &ui->ext_history->visits[ui->ext_history->cursor].entry;
        if (!entry->is_detail && !entry->is_search && !st->ext_in_detail && !st->ext_search_active_query[0] &&
            !strcmp(entry->destination, st->ext_destination) && !strcmp(entry->extension_id, st->ext_active_id))
            ui->ext_visit_pending = false;
    }
    if (st->ext_cached && !ui->ext_visit_pending) ui->ext_visit_restoring = false;
    mzt_ipc_catalogue_tick(ipc, &ui->paths, now_ms,
        ui->view == MZT_VIEW_EXTENSIONS && !ui->ext_visit_pending && !ui->ext_page_ticket &&
        !mzt_has_any_overlay(ui) && SDL_GetKeyboardFocus() != NULL);
    const mzt_menu_def *menu = mzt_get_menu_def(ui->open_menu_idx);
    if (menu && menu->entries == MENU_HISTORY_ITEMS && st->scrobblers_read == MZT_READ_IDLE &&
        !st->scrobblers_offline_known) (void)mzt_ipc_fetch_scrobblers(ipc);

    if (st->scan_power[0]) ui->menu_show_guessed_meta = st->scan_show_placeholders;
    if (ui->dlg.active == MZT_DLG_MPD_CONFIG && ui->dlg.mpd_seen_rev != st->mpd_import_rev) {
        ui->dlg.mpd_seen_rev = st->mpd_import_rev;
        (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_MPD, "library-mpd", "{}");
    }
    if (ui->dlg.active == MZT_DLG_AUDIO_ANALYSIS && ui->dlg.semantic_seen_rev != st->semantic_model_rev) {
        ui->dlg.semantic_seen_rev = st->semantic_model_rev;
        (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_SEMANTIC_CONFIG, "analysis-semantic-config", "{}");
    }
    if (ui->dlg.active == MZT_DLG_TASTE_PROFILE && ui->dlg.taste_radio_rev != st->radio_push_rev) {
        if (mzt_ipc_taste_profile_status(ipc)) ui->dlg.taste_radio_rev = st->radio_push_rev;
    }
    if (ui->dlg.active == MZT_DLG_AUDIO_ANALYSIS && ui->dlg.analysis_seen_rev != st->analysis_push_rev) {
        if (mzt_ipc_analysis_status(ipc)) ui->dlg.analysis_seen_rev = st->analysis_push_rev;
    }
    if (ui->dlg.active == MZT_DLG_CHECKPOINT_RESTORE && mzt_ipc_checkpoints_behind(st)) (void)mzt_ipc_checkpoints_list(ipc);
    /* Mark stale GPU cover textures whenever artwork_updated invalidation pushes arrive,
     * draining every queued path from the bounded ring so bursts never wipe the cache. */
    if (ui->live_seen_art_inval_rev != st->artwork_invalidation_rev) {
        uint64_t delta = st->artwork_invalidation_rev - ui->live_seen_art_inval_rev;
        if (delta > 64ULL) {
            mzt_icon_bank_invalidate_png(&ui->icon_bank, NULL);
        } else {
            for (uint64_t rev = ui->live_seen_art_inval_rev + 1ULL;
                 rev <= st->artwork_invalidation_rev; ++rev) {
                uint64_t slot = rev % 64ULL;
                const char *p = st->art_inval_ring[slot];
                if (st->art_inval_is_global[slot]) {
                    mzt_icon_bank_invalidate_png(&ui->icon_bank, NULL);
                } else if (p[0] != '\0') {
                    mzt_icon_bank_invalidate_png(&ui->icon_bank, p);
                }
            }
        }
        ui->live_seen_art_inval_rev = st->artwork_invalidation_rev;
    }

    if (st->queue_autoplay_known) {
        ui->autoplay_enabled = st->queue_autoplay;
    }
    ui->queue_live_mirror = st->queue_live_mirror;
    if (st->radio_active && (ui->radio_reason_connection != st->connection_generation ||
        ui->radio_reason_rev != st->radio_push_rev || ui->radio_reason_queue_rev != st->queue_slice_revision)) {
        if (mzt_ipc_fetch_radio_reasons(ipc)) {
            ui->radio_reason_connection = st->connection_generation;
            ui->radio_reason_rev = st->radio_push_rev;
            ui->radio_reason_queue_rev = st->queue_slice_revision;
        }
    }
    if (ui->view == MZT_VIEW_QUEUE && st->queue_is_playlist_sourced && !st->queue_observed_id[0] && !ui->diff_modal_open) {
        const char *source = st->queue_source_core_id[0] != '\0' ? st->queue_source_core_id : st->queue_source_name;
        if (ui->diff_connection != st->connection_generation || ui->diff_queue_rev != st->queue_revision ||
            ui->diff_playlists_rev != st->playlists_push_rev || ui->diff_current_index != st->current_index ||
            ui->diff_play_next_end != st->play_next_insert_index || strcmp(ui->diff_source_key, source) != 0 ||
            st->diff_include_ephemeral) {
            if (mzt_ipc_fetch_queue_playlist_diff(ipc, false)) {
                ui->diff_connection = st->connection_generation;
                ui->diff_queue_rev = st->queue_revision;
                ui->diff_playlists_rev = st->playlists_push_rev;
                ui->diff_current_index = st->current_index;
                ui->diff_play_next_end = st->play_next_insert_index;
                cat_copy(ui->diff_source_key, sizeof(ui->diff_source_key), source);
            }
        }
    }

    /* 0a. One-time non-destructive Qt state.sqlite keybindings/view migration into keybindings.dsl. */
    if (!ui->demo_mode && !ui->kb_legacy_export_checked && ui->keybinds_path[0] != '\0') {
        if (access(ui->keybinds_path, R_OK) == 0) {
            ui->kb_legacy_export_checked = true;
        } else if (!st->legacy_settings_requested) {
            (void)mzt_ipc_fetch_ui_legacy_settings(ipc);
        } else if (st->legacy_settings_loaded) {
            ui->kb_legacy_export_checked = true;
            if (st->legacy_settings_json != NULL && st->legacy_settings_json[0] != '\0') {
                mzt_legacy_view_prefs vp;
                memset(&vp, 0, sizeof(vp));
                if (mzt_keybinds_migrate_legacy_json(&ui->kb, st->legacy_settings_json, &vp)) {
                    mzt_ui_apply_legacy_view_prefs(ui, &vp);
                    mzt_ui_persist_workspace_runtime(ui);
                    ui->kb_migrated_from_legacy = true;
                }
            }
            mzt_ui_save_keybinds(ui);
        }
    }

    /* 0. Keep queue window covered for smooth glides, click-jumps, resizes, and restored scroll. */
    mzt_ensure_queue_slice_coverage(ui, ipc);

    mzt_sync_track_source(ui, st);

    /* 1. Keep Library facets, albums, and tracks synchronized with runtime IPC v2. */
    const char *gmode = mzt_effective_group_mode(ui);
    const char *asort = ui->layout.albums_sort[0] ? ui->layout.albums_sort : "year";
    const char *adir = ui->layout.albums_sort_desc ? "desc" : "asc";
    float ui_scale = fmaxf(ui->scale_x > 0.0f ? ui->scale_x : 1.0f,
                           ui->scale_y > 0.0f ? ui->scale_y : 1.0f);
    float album_art_cfg = (float)(ui->layout.albums_art_size >= 96 && ui->layout.albums_art_size <= 260
                                  ? ui->layout.albums_art_size : 176);
    int album_art_tier = mzt_artwork_canonical_tier((int)ceilf(album_art_cfg * ui_scale), false);
    if (album_art_tier < 128) album_art_tier = 128;
    int row_art_tier = 64;
    if (ui->view == MZT_VIEW_SEARCH) {
        float search_row_h = (float)mzt_ui_current_search_card_height(ui);
        float search_art_s = floorf(fminf(64.0f, fmaxf(48.0f, search_row_h - 14.0f)));
        row_art_tier = mzt_artwork_canonical_tier((int)ceilf(search_art_s * ui_scale), false);
    }
    int current_phys = 0;
    gishur_box rs_art_box = {0};
    if (ui->layout.show_right_album_art && ui->last_gframe.boxes != NULL &&
        mzt_find_box(&ui->last_gframe, ID_RS_ART_BOX, &rs_art_box)) {
        float side = fminf(rs_art_box.width, rs_art_box.height);
        if (side < 64.0f) side = 64.0f;
        current_phys = (int)ceilf(side * ui_scale);
    } else if (ui->layout.show_right_album_art) {
        float approx = ui->layout.right_sidebar_width > 0.0f
            ? (ui->layout.right_sidebar_width - 24.0f) : 256.0f;
        if (approx < 64.0f) approx = 64.0f;
        current_phys = (int)ceilf(approx * ui_scale);
    } else {
        current_phys = (int)ceilf(48.0f * ui_scale);
    }
    if (ui->layout.show_right_album_art && ui->layout.album_art_resolution > 512 &&
        ui->layout.album_art_resolution > current_phys) {
        current_phys = ui->layout.album_art_resolution;
    }
    int current_art_tier = mzt_artwork_canonical_tier(current_phys, true);
    const char *facet_key = ui->selected_facet;
    /* The lists hold names cut to their own label size, and the runtime needs the whole one. */
    const size_t facet_len = strlen(facet_key);
    const bool facet_cut = facet_len + 1U == sizeof(ui->catalog.facets->label);
    const mzt_lib_artist *facet = NULL;
    for (size_t i = 0; facet_len > 0U && i < st->lib_artist_count; ++i) {
        const mzt_lib_artist *artist = &st->lib_artists[i];
        if (artist->selection_key[0] == '\0' || strncmp(artist->name, ui->selected_facet, facet_len) != 0) continue;
        if (artist->name[facet_len] == '\0') {
            facet = artist;
            break;
        }
        if (facet_cut && facet == NULL) facet = artist;
    }
    if (facet != NULL) facet_key = facet->selection_key;
    const char *album_key = ui->selected_album_key[0] != '\0' ? ui->selected_album_key : ui->selected_album;
    if (ui->selected_album_key[0] == '\0' && album_key[0] != '\0') {
        for (size_t i = 0; i < st->lib_album_count; ++i) {
            const mzt_lib_album *album = &st->lib_albums[i];
            if (strcmp(album->title, ui->selected_album) == 0 &&
                (ui->selected_facet[0] == '\0' || strcmp(gmode, "album_artist") != 0 ||
                 strcmp(album->album_artist, ui->selected_facet) == 0) &&
                album->selection_key[0] != '\0') {
                album_key = album->selection_key;
                break;
            }
        }
    }

    const char *art_flt = p6_text_input_text(&ui->filter_artists_input);
    const char *alb_flt = p6_text_input_text(&ui->filter_albums_input);
    const char *trk_flt = p6_text_input_text(&ui->filter_tracks_input);

    bool lib_filter_ready = !ui->lib_filter_dirty || (now_ms - ui->lib_filter_dirty_ms >= 60.0);
    if (ui->lib_filter_dirty && lib_filter_ready) {
        ui->lib_filter_dirty = false;
    }
    bool group_changed = strcmp(ui->live_lib_group_mode_sent, gmode) != 0;
    bool sort_changed = strcmp(ui->live_lib_album_sort_sent, asort) != 0 ||
                        ui->live_lib_album_sort_desc_sent != ui->layout.albums_sort_desc ||
                        ui->live_lib_album_rev_groups_sent != ui->layout.albums_reverse_groups;
    const char *tsort = "album_track";
    if (ui->track_sort_col == COL_KIND_INDEX) tsort = "track";
    else if (ui->track_sort_col == COL_KIND_TITLE) tsort = "title";
    else if (ui->track_sort_col == COL_KIND_ARTIST) tsort = "artist";
    else if (ui->track_sort_col == COL_KIND_ALBUM) tsort = "album";
    else if (ui->track_sort_col == COL_KIND_DURATION) tsort = "duration";
    else if (ui->track_sort_col == COL_KIND_YEAR || ui->track_sort_col == COL_KIND_DATE) tsort = "year";
    else if (ui->track_sort_col == COL_KIND_RATING) tsort = "rating";
    const char *tdir = ui->track_sort_desc ? "desc" : "asc";
    bool track_sort_changed = strcmp(ui->live_lib_track_sort_sent, tsort) != 0 ||
                              ui->live_lib_track_sort_desc_sent != ui->track_sort_desc;
    bool art_flt_changed = lib_filter_ready && strcmp(mzt_str_or_empty(ui->live_lib_artist_filter_sent), art_flt) != 0;
    bool alb_flt_changed = lib_filter_ready && strcmp(mzt_str_or_empty(ui->live_lib_album_filter_sent), alb_flt) != 0;
    bool trk_flt_changed = lib_filter_ready && strcmp(mzt_str_or_empty(ui->live_lib_track_filter_sent), trk_flt) != 0;

    bool lib_user_nav_changed = !ui->live_lib_init_requested ||
                                ui->live_lib_tab_sent != ui->sidebar_tab ||
                                group_changed;
    bool lib_rev_changed = ui->live_seen_lib_rev != st->library_push_rev;
    bool lib_inflight = st->lib_tracks_loading || st->lib_artists_loading || st->lib_albums_loading;
    if (ui->live_lib_was_inflight && !lib_inflight) {
        ui->live_lib_last_refresh_ms = now_ms;
    }
    if (ui->live_lib_was_scan_running && !st->scan_running) {
        ui->live_lib_last_refresh_ms = 0.0;
    }
    ui->live_lib_was_inflight = lib_inflight;
    ui->live_lib_was_scan_running = st->scan_running;
    bool lib_scan_debounced = st->scan_running &&
                              ui->live_lib_last_refresh_ms > 0.0 &&
                              now_ms >= ui->live_lib_last_refresh_ms &&
                              (now_ms - ui->live_lib_last_refresh_ms) < 10000.0;
    bool need_lib_full = lib_user_nav_changed ||
                         (ui->view == MZT_VIEW_LIBRARY && lib_rev_changed && !lib_inflight && !lib_scan_debounced);
    bool facet_changed = strcmp(ui->live_lib_facet_sent, facet_key) != 0;
    bool album_changed = strcmp(ui->live_lib_album_sent, album_key) != 0;
    int album_init_limit = (facet_key[0] != '\0') ? 0 : 512;
    int track_init_limit = (facet_key[0] != '\0' || album_key[0] != '\0') ? 0 : 512;

    if (need_lib_full) {
        ui->live_lib_init_requested = true;
        ui->live_seen_lib_rev = st->library_push_rev;
        ui->live_lib_tab_sent = ui->sidebar_tab;
        cat_copy(ui->live_lib_group_mode_sent, sizeof(ui->live_lib_group_mode_sent), gmode);
        cat_copy(ui->live_lib_album_sort_sent, sizeof(ui->live_lib_album_sort_sent), asort);
        ui->live_lib_album_sort_desc_sent = ui->layout.albums_sort_desc;
        ui->live_lib_album_rev_groups_sent = ui->layout.albums_reverse_groups;
        cat_copy(ui->live_lib_track_sort_sent, sizeof(ui->live_lib_track_sort_sent), tsort);
        ui->live_lib_track_sort_desc_sent = ui->track_sort_desc;
        (void)mzt_str_assign(&ui->live_lib_artist_filter_sent, art_flt);
        (void)mzt_str_assign(&ui->live_lib_album_filter_sent, alb_flt);
        (void)mzt_str_assign(&ui->live_lib_track_filter_sent, trk_flt);
        ui->live_lib_artist_req_off = 0;
        ui->live_lib_album_req_off = 0;
        ui->live_lib_track_req_off = 0;
        cat_copy(ui->live_lib_facet_sent, sizeof(ui->live_lib_facet_sent), facet_key);
        cat_copy(ui->live_lib_album_sent, sizeof(ui->live_lib_album_sent), album_key);
        /* Populate the initial table before the artist and album lists. */
        (void)mzt_ipc_fetch_library_tracks(ipc, gmode, facet_key, album_key, trk_flt, tsort, tdir, 0, track_init_limit);
        (void)mzt_ipc_fetch_library_artists(ipc, gmode, art_flt, "name", "asc", 0, 0);
        (void)mzt_ipc_fetch_library_albums_ex(ipc, gmode, facet_key, alb_flt, asort, adir,
                                              ui->layout.albums_reverse_groups, 0, album_init_limit);
        ui->live_lib_was_inflight = st->lib_tracks_loading || st->lib_artists_loading || st->lib_albums_loading;
    } else if (art_flt_changed) {
        ui->live_lib_artist_req_off = 0;
        (void)mzt_str_assign(&ui->live_lib_artist_filter_sent, art_flt);
        (void)mzt_ipc_fetch_library_artists(ipc, gmode, art_flt, "name", "asc", 0, 0);
    } else if (facet_changed) {
        ui->live_lib_album_req_off = 0;
        ui->live_lib_track_req_off = 0;
        cat_copy(ui->live_lib_facet_sent, sizeof(ui->live_lib_facet_sent), facet_key);
        cat_copy(ui->live_lib_album_sent, sizeof(ui->live_lib_album_sent), album_key);
        cat_copy(ui->live_lib_album_sort_sent, sizeof(ui->live_lib_album_sort_sent), asort);
        ui->live_lib_album_sort_desc_sent = ui->layout.albums_sort_desc;
        ui->live_lib_album_rev_groups_sent = ui->layout.albums_reverse_groups;
        cat_copy(ui->live_lib_track_sort_sent, sizeof(ui->live_lib_track_sort_sent), tsort);
        ui->live_lib_track_sort_desc_sent = ui->track_sort_desc;
        (void)mzt_str_assign(&ui->live_lib_album_filter_sent, alb_flt);
        (void)mzt_str_assign(&ui->live_lib_track_filter_sent, trk_flt);
        (void)mzt_ipc_fetch_library_albums_ex(ipc, gmode, facet_key, alb_flt, asort, adir,
                                              ui->layout.albums_reverse_groups, 0, album_init_limit);
        (void)mzt_ipc_fetch_library_tracks(ipc, gmode, facet_key, album_key, trk_flt, tsort, tdir, 0, track_init_limit);
    } else if (sort_changed || alb_flt_changed) {
        ui->live_lib_album_req_off = 0;
        cat_copy(ui->live_lib_album_sort_sent, sizeof(ui->live_lib_album_sort_sent), asort);
        ui->live_lib_album_sort_desc_sent = ui->layout.albums_sort_desc;
        ui->live_lib_album_rev_groups_sent = ui->layout.albums_reverse_groups;
        (void)mzt_str_assign(&ui->live_lib_album_filter_sent, alb_flt);
        (void)mzt_ipc_fetch_library_albums_ex(ipc, gmode, facet_key, alb_flt, asort, adir,
                                              ui->layout.albums_reverse_groups, 0, album_init_limit);
    } else if (album_changed || trk_flt_changed || track_sort_changed) {
        ui->live_lib_track_req_off = 0;
        cat_copy(ui->live_lib_album_sent, sizeof(ui->live_lib_album_sent), album_key);
        cat_copy(ui->live_lib_track_sort_sent, sizeof(ui->live_lib_track_sort_sent), tsort);
        ui->live_lib_track_sort_desc_sent = ui->track_sort_desc;
        (void)mzt_str_assign(&ui->live_lib_track_filter_sent, trk_flt);
        (void)mzt_ipc_fetch_library_tracks(ipc, gmode, facet_key, album_key, trk_flt, tsort, tdir, 0, track_init_limit);
    } else if (ui->view == MZT_VIEW_LIBRARY) {
        if (!st->lib_artists_loading && st->lib_artist_count > 0U &&
            (int)st->lib_artist_count < st->lib_artist_total &&
            ui->vis_facet_count > 0) {
            int last_f = ui->vis_facet_indices[ui->vis_facet_count - 1];
            int next_off = (int)st->lib_artist_count;
            if (last_f >= next_off - 24 && ui->live_lib_artist_req_off != next_off) {
                ui->live_lib_artist_req_off = next_off;
                (void)mzt_ipc_fetch_library_artists(ipc, gmode, art_flt, "name", "asc", next_off, 0);
            }
        }
        if (!st->lib_albums_loading && st->lib_album_count > 0U &&
            (int)st->lib_album_count < st->lib_album_total &&
            ui->vis_album_count > 0) {
            int last_a = ui->vis_album_indices[ui->vis_album_count - 1];
            int next_off = (int)st->lib_album_count;
            if (last_a >= next_off - 24 && ui->live_lib_album_req_off != next_off) {
                ui->live_lib_album_req_off = next_off;
                (void)mzt_ipc_fetch_library_albums_ex(ipc, gmode, facet_key, alb_flt, asort, adir,
                                                      ui->layout.albums_reverse_groups, next_off, 512);
            }
        }
        if (!st->lib_tracks_loading && st->lib_track_count > 0U &&
            (int)st->lib_track_count < st->lib_track_total &&
            ui->vis_row_count > 0) {
            /* A selected song that moved past the loaded rows is looked for in the next pages. */
            const bool seek = ui->library_marks.missing;
            int last_t = seek ? INT_MAX : -1;
            for (int i = ui->vis_row_count - 1; i >= 0 && !seek; --i) {
                if (!ui->vis_rows[i].is_skeleton && !ui->vis_rows[i].is_separator && ui->vis_rows[i].global_index >= 0) {
                    last_t = ui->vis_rows[i].global_index;
                    break;
                }
            }
            int next_off = (int)st->lib_track_count;
            if (last_t >= next_off - 48 && ui->live_lib_track_req_off != next_off) {
                ui->live_lib_track_req_off = next_off;
                (void)mzt_ipc_fetch_library_tracks(ipc, gmode, facet_key, album_key, trk_flt,
                                                   tsort, tdir, next_off, 512);
            }
        }
    }

    if (!ui->live_radio_init_requested) {
        ui->live_radio_init_requested = true;
        (void)mzt_ipc_radio_status(ipc);
    }

    mzt_ipc_ensure_active_details(ipc);

    /* 2. Drain evicted-file ENOENT notifications; legacy per-item fallback only if artwork-sync unsupported. */
    bool enoent_popped = false;
    {
        char evicted_path[PATH_MAX];
        while (mzt_icon_bank_pop_enoent(&ui->icon_bank, evicted_path)) {
            enoent_popped = true;
            if (mzt_ipc_artwork_handle_enoent(ipc, evicted_path) && st->current_artwork_path[0] == '\0') {
                ui->live_art_current_damage_checked = false;
            }
        }
    }
    bool ext_ready_changed = (ui->live_seen_ext_ready_gen != st->ext_ready_gen);
    int art_budget = 24;

    if (st->art_sync_unsupported) {
        ui->art_retry_visible = false;
        ui->art_sync_dirty = false;
        /* Legacy fallback for runtimes without artwork-sync */
        if (mzt_ipc_has_active_track(st)) {
            bool cur_changed = !ui->live_art_current_requested ||
                               ui->live_art_current_gen_sent != st->current_track_gen;
            if (cur_changed) ui->live_art_current_damage_checked = false;
            const char *ckey = "__current__";
            if (st->current_artwork_path[0] != '\0') {
                errno = 0;
                if (access(st->current_artwork_path, F_OK) != 0 && errno == ENOENT) {
                    (void)mzt_ipc_artwork_handle_enoent(ipc, st->current_artwork_path);
                    ui->live_art_current_damage_checked = false;
                }
            }
            const mzt_art_entry *ce = mzt_ipc_artwork_entry(st, ckey);
            bool miss = st->current_artwork_path[0] == '\0';
            bool damaged = !miss && !ui->live_art_current_damage_checked &&
                           access(st->current_artwork_path, R_OK) != 0;
            bool need_tier_upgrade = !miss && ce != NULL && ce->status == MZT_ART_READY &&
                                     !ce->needs_recheck && ce->delivered_tier > 0 &&
                                     ce->delivered_tier < current_art_tier &&
                                     ce->requested_tier < current_art_tier;
            bool force = st->current_artwork_needs_recheck || damaged ||
                         mzt_ipc_artwork_needs_recheck(ce, now_ms, ext_ready_changed);
            if ((force || need_tier_upgrade || (miss && (cur_changed || ce == NULL || ce->status == MZT_ART_NONE))) &&
                mzt_ipc_artwork_resolve_current_ex(ipc, current_art_tier, force)) {
                ui->live_art_current_requested = true;
                ui->live_art_current_gen_sent = st->current_track_gen;
                ui->live_art_current_damage_checked = damaged;
            }
        }
        if (ui->view == MZT_VIEW_LIBRARY && art_budget > 0) {
            int alb_n = ui->vis_album_count > 0 ? ui->vis_album_count
                      : (ui->catalog.album_count < 24 ? ui->catalog.album_count : 24);
            for (int i = 0; i < alb_n && art_budget > 0; ++i) {
                int aidx = ui->vis_album_count > 0 ? ui->vis_album_indices[i] : i;
                if (aidx < 0 || aidx >= ui->catalog.album_count) continue;
                const mzt_cat_album *al = &ui->catalog.albums[aidx];
                char rk[384];
                mzt_format_album_art_key(al, rk);
                sync_art_local_with_damage(ipc, st, rk, al->representative_dir, al->sample_path,
                                           album_art_tier, now_ms, ext_ready_changed, &art_budget);
            }
            for (int i = 0; i < ui->vis_drawer_row_count && art_budget > 0; ++i) {
                sync_art_visible_row(ipc, st, &ui->vis_drawer_rows[i], row_art_tier,
                                     now_ms, ext_ready_changed, &art_budget);
            }
        }
        for (int i = 0; i < ui->vis_row_count && art_budget > 0; ++i) {
            sync_art_visible_row(ipc, st, &ui->vis_rows[i], row_art_tier, now_ms, ext_ready_changed, &art_budget);
        }
        for (int i = 0; i < ui->vis_rs_row_count && art_budget > 0; ++i) {
            sync_art_visible_row(ipc, st, &ui->vis_rs_rows[i], 64, now_ms, ext_ready_changed, &art_budget);
        }
    }

    /* 3. Debounced live Search v2 (60 ms typing debounce, uncapped scroll-append pagination). */
    if (ui->view == MZT_VIEW_SEARCH) {
        (void)mzt_ipc_search_status(ipc);
        if (ui->live_search_ranking_rev != st->search_ranking_rev) {
            ui->live_search_ranking_rev = st->search_ranking_rev;
            if (p6_text_input_text(&ui->search_input)[0] != '\0') {
                ui->live_search_dirty = true;
                ui->live_search_dirty_ms = 0.0;
            }
        }
        const char *sq = p6_text_input_text(&ui->search_input);
        bool query_changed = strcmp(mzt_str_or_empty(ui->live_search_sent), sq) != 0 ||
                             ui->live_search_fuzzy_sent != ui->live_search_fuzzy;
        if (ui->live_search_dirty && (now_ms - ui->live_search_dirty_ms >= 60.0)) {
            ui->live_search_dirty = false;
            (void)mzt_str_assign(&ui->live_search_sent, sq);
            ui->live_search_fuzzy_sent = ui->live_search_fuzzy;
            ui->live_search_req_off = 0;
            (void)mzt_ipc_search_v2(ipc, sq, ui->live_search_fuzzy, 0, 200);
        } else if (!ui->live_search_dirty && sq[0] != '\0' && query_changed) {
            (void)mzt_str_assign(&ui->live_search_sent, sq);
            ui->live_search_fuzzy_sent = ui->live_search_fuzzy;
            ui->live_search_req_off = 0;
            (void)mzt_ipc_search_v2(ipc, sq, ui->live_search_fuzzy, 0, 200);
        } else if (!ui->live_search_dirty && !st->search_pending && st->search_has_more &&
                   sq[0] != '\0' && ui->vis_row_count > 0) {
            int last_r = -1;
            for (int i = ui->vis_row_count - 1; i >= 0; --i) {
                if (!ui->vis_rows[i].is_skeleton && !ui->vis_rows[i].is_separator && ui->vis_rows[i].global_index >= 0) {
                    last_r = ui->vis_rows[i].global_index;
                    break;
                }
            }
            int next_off = (int)st->search_hit_count;
            if (last_r >= next_off - 24 && ui->live_search_req_off != next_off) {
                ui->live_search_req_off = next_off;
                (void)mzt_ipc_search_v2(ipc, sq, ui->live_search_fuzzy, next_off, 200);
            }
        }
    }

    /* 4. Live Playlists & Queue Snapshots (connect-time prefetch outside MZT_VIEW_PLAYLISTS). */
    if (!ui->live_playlists_requested || ui->live_seen_playlists_rev != st->playlists_push_rev) {
        bool rev_changed = ui->live_playlists_requested &&
                           ui->live_seen_playlists_rev != st->playlists_push_rev;
        ui->live_playlists_requested = true;
        ui->live_seen_playlists_rev = st->playlists_push_rev;
        ui->live_playlist_tracks_id_sent = -1;
        ui->live_playlist_tracks_core_sent[0] = '\0';
        ui->live_snapshot_key_sent[0] = '\0';
        if (rev_changed || !mzt_ipc_playlists_list_inflight(ipc)) {
            (void)mzt_ipc_fetch_playlists(ipc);
        }
    }
    mzt_ui_resolve_playlist_selection(ui, st);
    if (ui->view == MZT_VIEW_PLAYLISTS) {
        if (ui->selected_is_snapshot) {
            const char *skey = ui->selected_snapshot_key;
            if (skey[0] == '\0' && st->snapshots_loaded && ui->selected_playlist >= 0 &&
                (size_t)ui->selected_playlist < st->snapshot_count) {
                skey = st->snapshots[ui->selected_playlist].key;
            }
            if (st->snapshots_loaded && skey[0] != '\0') {
                if (strcmp(ui->live_snapshot_key_sent, skey) != 0) {
                    cat_copy(ui->live_snapshot_key_sent, sizeof(ui->live_snapshot_key_sent), skey);
                    (void)mzt_ipc_fetch_queue_snapshot_tracks(ipc, skey, 0, 0);
                }
            }
        } else if (st->playlists_loaded && st->playlist_count > 0U &&
                   ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            if (st->playlist_list_revision != 0ULL &&
                ui->live_seen_playlist_list_rev != st->playlist_list_revision) {
                ui->live_seen_playlist_list_rev = st->playlist_list_revision;
                ui->live_playlist_tracks_id_sent = -1;
                ui->live_playlist_tracks_core_sent[0] = '\0';
            }
            const mzt_playlist_info *pl = &st->playlists[ui->selected_playlist];
            if (mzt_playlist_rows_current(ui, st) && ui->pl_reset_scroll_on_load) {
                ui->library_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->list_smooth);
                ui->pl_reset_scroll_on_load = false;
                ui->pl_switch_since_ms = 0.0;
            }
            bool diff = (pl->id != ui->live_playlist_tracks_id_sent) ||
                        (strcmp(pl->core_id, ui->live_playlist_tracks_core_sent) != 0);
            if (diff) {
                mzt_playlist_begin_switch(ui, ipc, st, now_ms);
            }
        }
    } else if (st->playlists_loaded && st->playlist_count > 0U && !ui->selected_is_snapshot &&
               ui->observed.id[0] == '\0' &&
               ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
        /* Connect-time prefetch of tracks for the restored/remembered playlist selection. */
        const mzt_playlist_info *pl = &st->playlists[ui->selected_playlist];
        bool already_sent = (ui->pl_connect_prefetch_conn == st->connection_generation &&
                             ui->pl_connect_prefetch_rev == st->playlists_push_rev &&
                             ui->pl_connect_prefetch_id == pl->id &&
                             strcmp(ui->pl_connect_prefetch_core_id, pl->core_id) == 0);
        if (!already_sent && mzt_ipc_playlist_cache_status(ipc, pl->id, pl->core_id) != MZT_PL_CACHE_CURRENT) {
            int64_t inf_id = 0;
            char inf_core[128] = "";
            bool inf_same = mzt_ipc_playlist_prefetch_inflight(ipc, &inf_id, inf_core, sizeof(inf_core)) &&
                            prefetch_same_target(MZT_PREFETCH_SIDEBAR_PLAYLIST, inf_id, inf_core,
                                                 MZT_PREFETCH_SIDEBAR_PLAYLIST, pl->id, pl->core_id);
            if (!inf_same && !mzt_ipc_playlist_prefetch_inflight(ipc, NULL, NULL, 0U)) {
                if (mzt_ipc_prefetch_playlist_tracks(ipc, pl->id, pl->core_id)) {
                    ui->pl_connect_prefetch_conn = st->connection_generation;
                    ui->pl_connect_prefetch_rev = st->playlists_push_rev;
                    ui->pl_connect_prefetch_id = pl->id;
                    cat_copy(ui->pl_connect_prefetch_core_id, sizeof(ui->pl_connect_prefetch_core_id),
                             pl->core_id);
                }
            }
        }
    }

    /* 5. Live Files (Library & System modes). */
    if (ui->view != MZT_VIEW_FILES) {
        ui->live_files_active = false;
    } else {
        bool entering_files = !ui->live_files_active;
        ui->live_files_active = true;
        if (st->files_request_generation != st->connection_generation) {
            if (!mzt_ipc_files_roots_inflight(ipc)) ui->live_files_roots_requested = false;
            ui->live_files_list_requested = false;
        }
        if (!ui->live_files_roots_requested && !st->files_roots_loaded &&
            !mzt_ipc_files_roots_inflight(ipc))
            ui->live_files_roots_requested = mzt_ipc_fetch_files_roots(ipc);
        else if (st->files_roots_loaded || mzt_ipc_files_roots_inflight(ipc))
            ui->live_files_roots_requested = true;
        const bool show = ui->files_show_unsupported;
        if (files_resolve_folder(ui, st)) {
            const char *dir = ui->files_current_path;
            const bool opened = entering_files || !ui->live_files_list_requested ||
                                st->files_show_unsupported != show || strcmp(ui->live_files_dir_sent, dir);
            if (mzt_ipc_files_show(ipc, dir, show)) {
                const bool reading = mzt_ipc_files_reading(ipc, dir, show);
                const mzt_files_listing *held = mzt_ipc_files_cached(ipc, dir, show);
                if (opened || (!reading && (held == NULL || held->checked_at_ms <= 0.0 ||
                                            (!held->complete && !held->failed))))
                    mzt_ipc_files_want(ipc, dir, show, true, now_ms);
                ui->live_files_list_requested = true;
                cat_copy(ui->live_files_dir_sent, sizeof(ui->live_files_dir_sent), dir);
                if (st->files_read == MZT_READ_READY && !mzt_ipc_files_reading(ipc, dir, show))
                    files_prefetch_neighbours(ui, ipc, now_ms);
            } else {
                mzt_ui_set_notice(ui, "Could not request the directory listing");
            }
        }
    }

    /* 5b. Debounced hover prefetch & 30 s buffer expiry. */
    prefetch_sync(ui, ipc, st, now_ms);

    /* 6. Live History & Scrobblers. */
    if (st->scrobbler_pending_auth_url[0] != '\0') {
        char aurl[512];
        mzt_ipc_scrobbler_take_auth_url(ipc, aurl, sizeof(aurl));
        if (aurl[0] != '\0') (void)SDL_OpenURL(aurl);
    }
    if (ui->live_seen_track_link_seq != st->ext_track_link_seq && !mzt_has_any_overlay(ui)) {
        ui->live_seen_track_link_seq = st->ext_track_link_seq;
        const mzt_ext_info *extension = mzt_pick_browsable_ext(st);
        int dest = extension != NULL && strcmp(extension->id, st->ext_active_id) == 0
            ? mzt_ext_find_dest_index(extension, st->ext_destination) : -1;
        mzt_ext_history *history = ext_history_for(ui, st->ext_active_id);
        if (history != NULL && st->ext_has_detail_root) {
            ext_save_visit_scroll(ui);
            mzt_ext_visit base = ext_base_visit(st->ext_active_id, dest >= 0 ? dest : 0,
                                               st->ext_destination, NULL);
            if (history->count == 0U ||
                strcmp(history->visits[history->cursor].entry.destination, base.entry.destination) != 0) {
                if (!ext_append_visit(history, &base)) return;
            }
            mzt_ext_visit detail = base;
            detail.parent = history->cursor;
            detail.entry.is_detail = true;
            const mzt_ext_item *root = &st->ext_detail_root;
            cat_copy(detail.entry.service, sizeof(detail.entry.service), root->service);
            cat_copy(detail.entry.item_type, sizeof(detail.entry.item_type), root->item_type);
            cat_copy(detail.entry.key, sizeof(detail.entry.key), root->key);
            cat_copy(detail.entry.kind, sizeof(detail.entry.kind), root->kind);
            cat_copy(detail.entry.title, sizeof(detail.entry.title), st->ext_detail_title);
            if (ext_append_visit(history, &detail)) {
                ui->ext_history = history;
                ext_show_visit(ui, ipc, st, false);
            }
        }
        cat_copy(ui->live_ext_opened_id, sizeof(ui->live_ext_opened_id), st->ext_active_id);
        cat_copy(ui->live_ext_dest_sent, sizeof(ui->live_ext_dest_sent), st->ext_destination);
        ui->live_ext_subtab_sent = ui->ext_subtab;
        (void)mzt_ipc_ext_accounts_list(ipc, st->ext_active_id);
    }

    /* 7. Live Extensions Catalogue, Dropdown & Extensions Manager sync (wakes lazy-stopped extensions on demand). */
    if (ui->view == MZT_VIEW_EXTENSIONS || ui->active_sheet == MZT_SHEET_AUTH || ui->ext_dropdown_open) {
        bool need_ext_status = (!st->extensions_loaded && !ui->live_ext_list_requested) ||
                               (ui->active_sheet == MZT_SHEET_AUTH && !ui->live_ext_list_requested) ||
                               (ui->live_seen_ext_rev != st->extensions_push_rev);
        if (need_ext_status) {
            ui->live_ext_list_requested = true;
            ui->live_seen_ext_rev = st->extensions_push_rev;
            (void)mzt_ipc_fetch_extensions_status(ipc);
        } else if (st->extensions_loaded) {
            ui->live_ext_list_requested = true;
        }
    }
    if (ui->active_sheet == MZT_SHEET_AUTH || ui->dlg.active == MZT_DLG_SCROBBLE_CREDS) {
        if (!ui->live_ext_vault_requested || ui->live_seen_vault_ext_rev != st->extensions_push_rev ||
            ui->live_vault_connection != st->connection_generation) {
            ui->live_ext_vault_requested = mzt_ipc_ext_vault_status(ipc);
            ui->live_seen_vault_ext_rev = st->extensions_push_rev;
            ui->live_vault_connection = st->connection_generation;
        }
        if (st->ext_signin.pending_launch_url[0] != '\0') {
            char lurl[512];
            mzt_ipc_ext_signin_take_launch_url(ipc, lurl, sizeof(lurl));
            if (lurl[0] != '\0') (void)SDL_OpenURL(lurl);
        }
        if (st->ext_signin.active && st->ext_signin.extension_id[0] != '\0' &&
            now_ms - ui->live_ext_signin_poll_ms >= 1200.0) {
            ui->live_ext_signin_poll_ms = now_ms;
            (void)mzt_ipc_ext_signin_view(ipc, st->ext_signin.extension_id, st->ext_signin.owner);
        }
        if (st->extensions_loaded && st->extension_count > 0U) {
            int sel_idx = ui->ext_mgr_selected;
            if (sel_idx < 0 || (size_t)sel_idx >= st->extension_count) sel_idx = 0;
            const mzt_ext_info *sel = &st->extensions[sel_idx];
            if (sel->id[0] != '\0') {
                if (sel->has_settings_known && !sel->has_settings) {
                    if (st->ext_settings.extension_id[0] != '\0' || ui->live_ext_settings_id[0] != '\0') {
                        mzt_ipc_ext_settings_clear(ipc);
                        ui->live_ext_settings_id[0] = '\0';
                        mzt_ext_mgr_prefs_reset_ui(ui);
                    }
                } else {
                    bool ext_changed = strcmp(ui->live_ext_settings_id, sel->id) != 0;
                    bool conn_changed = ui->live_ext_settings_conn != st->connection_generation;
                    bool rev_changed = ui->live_seen_ext_settings_rev != st->extensions_push_rev &&
                                       !st->ext_settings.saving &&
                                       (!ui->ext_mgr_prefs_open ||
                                        (!ui->ext_mgr_prefs_dirty && ui->ext_mgr_prefs_focus_field < 0));
                    if (ext_changed || conn_changed || rev_changed) {
                        cat_copy(ui->live_ext_settings_id, sizeof(ui->live_ext_settings_id), sel->id);
                        ui->live_ext_settings_conn = st->connection_generation;
                        ui->live_seen_ext_settings_rev = st->extensions_push_rev;
                        if (ext_changed) mzt_ext_mgr_prefs_reset_ui(ui);
                        (void)mzt_ipc_ext_settings_get(ipc, sel->id);
                    }
                }
            }
        } else if (ui->live_ext_settings_id[0] != '\0') {
            ui->live_ext_settings_id[0] = '\0';
            mzt_ipc_ext_settings_clear(ipc);
            mzt_ext_mgr_prefs_reset_ui(ui);
        }
    }
    if (ui->view == MZT_VIEW_EXTENSIONS) {
        if (!st->ext_route_open && !st->ext_loading && ui->live_ext_opened_id[0] != '\0') {
            ui->live_ext_opened_id[0] = '\0';
            if (st->ext_route_closed_err) ui->live_ext_retry_rev = st->extensions_push_rev;
        }

        const mzt_ext_info *pick = mzt_pick_browsable_ext(st);
        bool can_open = (!st->ext_route_closed_err) || (st->extensions_push_rev != ui->live_ext_retry_rev);
        if (ui->ext_history != NULL) {
            ext_sync_visit(ui, ipc, st);
        } else if (st->extensions_loaded && !st->ext_route_open && !st->ext_loading &&
            ui->live_ext_opened_id[0] == '\0' && pick != NULL && can_open) {
            cat_copy(ui->live_ext_opened_id, sizeof(ui->live_ext_opened_id), pick->id);
            ui->live_ext_retry_rev = st->extensions_push_rev;
            bool quiet_reopen = !st->ext_route_closed_err &&
                                strcmp(st->ext_active_id, pick->id) == 0 &&
                                !st->ext_cached &&
                                (st->ext_item_count > 0U || st->ext_has_detail_root) &&
                                st->ext_route_reopen_attempts < 1;
            if (!quiet_reopen || !mzt_ipc_ext_catalogue_reopen(ipc)) {
                const char *dst = (ui->ext_active_dest[0] != '\0')
                    ? ui->ext_active_dest
                    : resolve_ext_dest_id(pick, ui->ext_subtab);
                int didx = mzt_ext_find_dest_index(pick, dst);
                if (didx >= 0) ui->ext_subtab = didx;
                cat_copy(ui->ext_active_dest, sizeof(ui->ext_active_dest), dst);
                cat_copy(ui->live_ext_dest_sent, sizeof(ui->live_ext_dest_sent), dst);
                ui->live_ext_subtab_sent = ui->ext_subtab;
                if (!ui->ext_scroll_restore) ui->ext_scroll_y = 0.0;
                mzt_ext_nav_clear(ui);
                (void)mzt_ipc_ext_catalogue_open(ipc, pick->id, dst);
                {
                    char pconn[96] = "";
                    int64_t pgen = 0;
                    (void)mzt_ext_active_account_info(st, pick, pconn, sizeof(pconn), &pgen,
                                                      NULL, 0U, NULL, 0U, NULL, 0U, NULL, 0U);
                    cat_copy(ui->live_ext_avatar_probe_ext, sizeof(ui->live_ext_avatar_probe_ext), pick->id);
                    cat_copy(ui->live_ext_avatar_probe_conn, sizeof(ui->live_ext_avatar_probe_conn), pconn);
                    ui->live_ext_avatar_probe_gen = pgen;
                    ui->live_ext_avatar_probe_ipc_gen = st->connection_generation;
                }
                (void)mzt_ipc_ext_accounts_list(ipc, pick->id);
            }
        } else if (st->ext_route_open && !st->ext_loading && pick != NULL) {
            bool dest_changed = (ui->ext_active_dest[0] != '\0' &&
                                 strcmp(ui->live_ext_dest_sent, ui->ext_active_dest) != 0);
            bool subtab_changed = (ui->live_ext_subtab_sent != ui->ext_subtab);
            if (dest_changed || subtab_changed) {
                const char *dst = dest_changed
                    ? ui->ext_active_dest
                    : resolve_ext_dest_id(pick, ui->ext_subtab);
                int didx = mzt_ext_find_dest_index(pick, dst);
                if (didx >= 0) ui->ext_subtab = didx;
                cat_copy(ui->ext_active_dest, sizeof(ui->ext_active_dest), dst);
                cat_copy(ui->live_ext_dest_sent, sizeof(ui->live_ext_dest_sent), dst);
                ui->live_ext_subtab_sent = ui->ext_subtab;
                ui->ext_scroll_y = 0.0;
                mzt_ext_nav_clear(ui);
                (void)mzt_ipc_ext_catalogue_browse(ipc, dst, NULL);
            }
        }

        /* One-shot accounts.list fetch per connection generation when authenticated extension lacks account_avatar. */
        if (st->extensions_loaded && pick != NULL &&
            mzt_ext_acct_button_mode(ui, st, pick) == MZT_EXT_ACCT_BTN_AVATAR) {
            char pconn[96] = "";
            char pref[256] = "";
            int64_t pgen = 0;
            (void)mzt_ext_active_account_info(st, pick, pconn, sizeof(pconn), &pgen,
                                              NULL, 0U, NULL, 0U, pref, sizeof(pref), NULL, 0U);
            if (pref[0] == '\0') {
                bool probed = (strcmp(ui->live_ext_avatar_probe_ext, pick->id) == 0 &&
                               strcmp(ui->live_ext_avatar_probe_conn, pconn) == 0 &&
                               ui->live_ext_avatar_probe_gen == pgen &&
                               ui->live_ext_avatar_probe_ipc_gen == st->connection_generation);
                if (!probed) {
                    cat_copy(ui->live_ext_avatar_probe_ext, sizeof(ui->live_ext_avatar_probe_ext), pick->id);
                    cat_copy(ui->live_ext_avatar_probe_conn, sizeof(ui->live_ext_avatar_probe_conn), pconn);
                    ui->live_ext_avatar_probe_gen = pgen;
                    ui->live_ext_avatar_probe_ipc_gen = st->connection_generation;
                    (void)mzt_ipc_ext_accounts_list(ipc, pick->id);
                }
            }
        }

        if (st->ext_route_open && st->ext_active_id[0] != '\0') {
            if (st->art_sync_unsupported) {
                if (st->ext_in_detail && st->ext_has_detail_root &&
                    st->ext_detail_root.artwork_ref[0] != '\0' && art_budget > 0) {
                    char rk[384];
                    mzt_ext_format_art_key(st, &st->ext_detail_root, rk);
                    sync_art_ext_cat_with_damage(ipc, st, rk, st->ext_active_id, st->ext_connection_id,
                                                 st->ext_detail_root.artwork_ref, st->ext_detail_root.artwork_sha256,
                                                 st->ext_route_id, st->ext_detail_root.artwork_handle,
                                                 true, st->ext_detail_serial, 512,
                                                 now_ms, ext_ready_changed, &art_budget);
                }
                for (int vi = 0; vi < ui->ext_vis_art_count && art_budget > 0; ++vi) {
                    const mzt_ext_vis_art *va = &ui->ext_vis_art[vi];
                    if (va->item_index < 0) continue;
                    if ((size_t)va->item_index >= st->ext_item_count) continue;
                    const mzt_ext_item *it = &st->ext_items[va->item_index];
                    if (it->artwork_ref[0] == '\0') continue;
                    int sz = mzt_artwork_canonical_tier(va->size_px > 0 ? va->size_px : 256, false);
                    char rk[384];
                    mzt_ext_format_art_key(st, it, rk);
                    uint64_t ser = va->is_detail ? st->ext_detail_serial : st->ext_page_serial;
                    sync_art_ext_cat_with_damage(ipc, st, rk, st->ext_active_id, st->ext_connection_id,
                                                 it->artwork_ref, it->artwork_sha256,
                                                 st->ext_route_id, it->artwork_handle,
                                                 va->is_detail, ser, sz,
                                                 now_ms, ext_ready_changed, &art_budget);
                }
            }
            mzt_ext_page_sync(ui, ipc);
        }
    }

    /* 8. Unified desired-set artwork-sync dispatch (P0 current, P1 center-out viewport, P2 directional prefetch). */
    if (ui->ctx_menu.open && ui->ctx_menu.is_ext_hub && ui->ctx_menu.hub_accounts_rev != st->ext_accounts_rev) {
        mzt_ext_hub_sync_accounts_submenu(ui, st);
    }
    if (!st->art_sync_unsupported) {
        bool hub_acct_open = ui->ext_acct_popover_open || (ui->ctx_menu.open && ui->ctx_menu.is_ext_hub);
        bool acct_popover_changed = (hub_acct_open != ui->prev_ext_acct_popover_open);
        ui->prev_ext_acct_popover_open = hub_acct_open;
        bool acct_list_changed = (hub_acct_open && ui->seen_ext_accounts_rev != st->ext_accounts_rev);
        if (hub_acct_open) ui->seen_ext_accounts_rev = st->ext_accounts_rev;
        if ((acct_popover_changed && hub_acct_open) || acct_list_changed) {
            ui->art_sync_dirty = true;
        }
        bool transient_menu_open = (ui->open_menu_idx >= 0 || ui->compact_menu_open ||
                                    ui->ctx_menu.open || ui->ext_dropdown_open ||
                                    ui->ext_acct_popover_open || ui->ext_dest_overflow_open ||
                                    ui->volume_popover_open || ui->heart_menu_open ||
                                    ui->files_root_dropdown_open || ui->hist_dest_popover_open);
        bool cur_art_changed = mzt_ipc_has_active_track(st) &&
            (!ui->live_art_current_requested || ui->live_art_current_gen_sent != st->current_track_gen ||
             st->current_artwork_needs_recheck);
        if (!transient_menu_open || ext_ready_changed || enoent_popped ||
            ui->art_retry_visible || ui->art_sync_dirty || cur_art_changed) {
            sync_desired_artwork_set(ui, ipc, st, current_art_tier, album_art_tier, row_art_tier,
                                     now_ms, ext_ready_changed, enoent_popped);
        }
    } else if (ext_ready_changed && art_budget > 0) {
        ui->live_seen_ext_ready_gen = st->ext_ready_gen;
    }
}

bool mzt_ui_overlay_active(const mzt_ui *ui) {
    return mzt_has_any_overlay(ui);
}

void mzt_overlay_remember_focus(mzt_ui *ui) {
    if (ui->overlay_opener_input != NULL || mzt_has_any_overlay(ui)) return;
    ui->overlay_opener_input = mzt_active_text_input(ui, NULL, NULL);
    ui->overlay_opener_view = ui->view;
    ui->overlay_opener_filter = ui->lib_active_filter_panel;
}

static size_t overlay_layers(const mzt_ui *ui, ush_overlay_layer layers[24]) {
    /* Project the visible layers in paint order. The controls keep their own
     * interaction state, including the rules for clicks on their backdrops. */
    const mzt_popup_rect empty = {0};
    gishur_box sb = {0};
    if (ui->active_sheet != MZT_SHEET_NONE && ui->has_sheet_gframe) {
        (void)mzt_find_box(&ui->last_sheet_gframe, ID_SH_CARD, &sb);
    }
    mzt_popup_rect sheet = {sb.x, sb.y, sb.width, sb.height, sb.width > 0.0f};
    const gishur_box *db = &ui->dlg.card_rect;
    const gishur_box *dc = &ui->dlg.combo.rect;
    mzt_popup_rect dialog = {db->x, db->y, db->width, db->height, db->width > 0.0f};
    mzt_popup_rect dialog_combo = {dc->x, dc->y, dc->width, dc->height, dc->width > 0.0f};
    size_t n = 0U;
#define LAYER(when, layer_id, type, rect) \
    if (when) { \
        const mzt_popup_rect r = (rect); \
        layers[n] = (ush_overlay_layer){ \
            .id = (uint64_t)(layer_id), .kind = (type), \
            .opener_id = n == 0U && ui->overlay_opener_input != NULL ? 1U : 0U, \
            .bounds = {r.x, r.y, r.visible ? r.w : 0.0f, r.visible ? r.h : 0.0f}, \
            .blocks_input = true, .suppress_background_hover = true, .trap_focus = true \
        }; \
        ++n; \
    }
    LAYER(ui->compact_menu_open, MZT_OVERLAY_COMPACT_MENU, USH_OVERLAY_MENU, ui->popup_compact_picker_rect)
    LAYER(ui->open_menu_idx >= 0, MZT_OVERLAY_MENU, USH_OVERLAY_MENU, ui->popup_menu_rect)
    LAYER(ui->ext_dropdown_open, MZT_OVERLAY_EXTENSIONS, USH_OVERLAY_MENU, ui->popup_ext_rect)
    LAYER(ui->ext_acct_popover_open, MZT_OVERLAY_EXT_ACCOUNT, USH_OVERLAY_POPOVER, ui->popup_ext_acct_rect)
    LAYER(ui->ext_dest_overflow_open, MZT_OVERLAY_EXT_DEST, USH_OVERLAY_MENU, ui->popup_ext_dest_overflow_rect)
    LAYER(ui->volume_popover_open, MZT_OVERLAY_VOLUME, USH_OVERLAY_POPOVER, ui->popup_vol_rect)
    LAYER(ui->heart_menu_open, MZT_OVERLAY_HEART, USH_OVERLAY_MENU, ui->popup_heart_rect)
    LAYER(ui->group_by_dropdown_open, MZT_OVERLAY_GROUP_BY, USH_OVERLAY_POPOVER, ui->popup_group_by_rect)
    LAYER(ui->album_sort_dropdown_open, MZT_OVERLAY_ALBUM_SORT, USH_OVERLAY_POPOVER, ui->popup_album_sort_rect)
    LAYER(ui->track_cols_popover_open, MZT_OVERLAY_TRACK_COLUMNS, USH_OVERLAY_POPOVER, ui->popup_track_cols_rect)
    LAYER(ui->files_root_dropdown_open, MZT_OVERLAY_FILES_ROOT, USH_OVERLAY_MENU, ui->popup_files_root_rect)
    LAYER(ui->diff_modal_open && ui->active_modal == MZT_MODAL_NONE,
          MZT_OVERLAY_QUEUE_DIFF, USH_OVERLAY_MODAL, ui->popup_modal_rect)
    LAYER(ui->active_modal == MZT_MODAL_CONFIRM_FORGET && ui->forget_return_modal != MZT_MODAL_NONE,
          MZT_OVERLAY_MODAL_BASE + ui->forget_return_modal, USH_OVERLAY_MODAL, empty)
    LAYER(ui->active_modal != MZT_MODAL_NONE, MZT_OVERLAY_MODAL_BASE + ui->active_modal, USH_OVERLAY_MODAL, ui->popup_modal_rect)
    LAYER(ui->hist_dest_popover_open, MZT_OVERLAY_HISTORY_DEST, USH_OVERLAY_POPOVER, ui->popup_hist_dest_rect)
    LAYER(ui->ctx_menu.open, MZT_OVERLAY_CONTEXT, USH_OVERLAY_MENU, ui->ctx_menu.rect)
    LAYER(ui->dlg.active != MZT_DLG_NONE, MZT_OVERLAY_DIALOG_BASE + ui->dlg.active, USH_OVERLAY_MODAL, dialog)
    LAYER(ui->dlg.active != MZT_DLG_NONE && ui->dlg.combo.open, MZT_OVERLAY_DIALOG_COMBO, USH_OVERLAY_POPOVER, dialog_combo)
    LAYER(ui->active_sheet != MZT_SHEET_NONE, MZT_OVERLAY_SHEET_BASE + ui->active_sheet, USH_OVERLAY_MODAL, sheet)
    LAYER(ui->active_sheet == MZT_SHEET_AUTH &&
          (ui->ext_mgr_manage_open || ui->ext_mgr_storage_open || ui->ext_mgr_prefs_choice_open >= 0),
          MZT_OVERLAY_EXT_MANAGER_MENU, USH_OVERLAY_MENU, empty)
    LAYER(ui->tray_prompt_until, MZT_OVERLAY_TRAY_PROMPT, USH_OVERLAY_MODAL, ui->tray_card)
#undef LAYER

    return n;
}

uint64_t mzt_visible_overlay(const mzt_ui *ui) {
    ush_overlay_layer layers[24];
    size_t n = overlay_layers(ui, layers);
    return n ? layers[n - 1].id : 0;
}

uint64_t mzt_sync_overlays(mzt_ui *ui, SDL_Window *win) {
    size_t count = ush_overlay_stack_count(ui->overlays);
    if (count == 0U && !mzt_has_any_overlay(ui)) {
        ui->overlay_opener_input = NULL;
        return 0U;
    }
    ush_overlay_layer layers[24];
    size_t n = overlay_layers(ui, layers);
    size_t keep = 0U;
    while (keep < count && keep < n) {
        ush_overlay_layer old;
        if (!ush_overlay_stack_get(ui->overlays, keep, &old) || old.id != layers[keep].id) break;
        (void)ush_overlay_stack_set_bounds(ui->overlays, old.id, layers[keep].bounds);
        ++keep;
    }
    ush_overlay_dismissal dismissed = {0};
    for (size_t i = count; i > keep; --i) (void)ush_overlay_stack_pop(ui->overlays, &dismissed);
    if (n != 0U && count == 0U) {
        ui->menu_opener_keyboard = layers[0].kind == USH_OVERLAY_MENU && ui->marquees.focus.keyboard;
        /* Suspend the player while the overlay owns input. Host cancellation
         * outside this transition also clears the suspended focus. */
        uint64_t player = ui->player_focus;
        mzt_ui_cancel_interaction(ui, win);
        ui->player_focus = player;
        ui->list_sb.hovered = false;
        ui->facet_sb.hovered = false;
        ui->album_sb.hovered = false;
        ui->pl_sb_sb.hovered = false;
        ui->rs_queue_sb.hovered = false;
        ui->ext_sb.hovered = false;
        for (int i = 0; i < ui->ext_sec_scroll_cap; ++i) ui->ext_sec_scroll[i].sb.hovered = false;
        ext_page_pause(ui);
        mzt_ext_cancel_carousel_scrolls(ui);
        mzt_smooth_cancel(&ui->list_smooth);
        mzt_smooth_cancel(&ui->facet_smooth);
        mzt_smooth_cancel(&ui->album_smooth);
        mzt_smooth_cancel(&ui->pl_sb_smooth);
        mzt_smooth_cancel(&ui->rs_queue_smooth);
        mzt_smooth_cancel(&ui->ext_smooth);
    }
    if (n == 0U) {
        if (ui->menu_opener_keyboard && ui->view == ui->overlay_opener_view)
            ush_focus_modality_on_key(&ui->marquees.focus);
        ui->menu_opener_keyboard = false;
        ui->menu_cursor.owner = 0;
        p6_text_input *opener = ui->overlay_opener_input;
        if (dismissed.opener_id != 0U && opener != NULL && ui->view == ui->overlay_opener_view &&
            (opener != &ui->psb_input || ui->psb_open) && mzt_active_text_input(ui, NULL, NULL) == NULL) {
            ui->lib_active_filter_panel = ui->overlay_opener_filter;
            p6_text_input_set_focused(opener, true, (uint64_t)mzt_now_ms());
        }
        ui->overlay_opener_input = NULL;
    }
    for (size_t i = keep; i < n; ++i) {
        if (ush_overlay_stack_push(ui->overlays, &layers[i]) != USH_OK) break;
    }
    if (keep != count || keep != n) mzt_sync_text_input_mode(ui, win);
    return ush_overlay_stack_focus_trap(ui->overlays);
}

void mzt_close_all_popups(mzt_ui *ui) {
    if (ui == NULL) return;
    if (ui->active_sheet != MZT_SHEET_SETTINGS) ui->hub.open = false;
    for (int i = 0; i < MZT_POPUP_SCROLL_COUNT; ++i) mzt_popup_scroll_reset(ui, (mzt_popup_scroll_id)i);
    ui->open_menu_idx = -1;
    ui->menu_cursor.owner = 0;
    ui->compact_menu_open = false;
    ui->compact_picker_hover = -1;
    ui->popup_compact_picker_rect.visible = false;
    ui->ext_dropdown_open = false;
    ui->ext_acct_popover_open = false;
    ui->ext_dest_overflow_open = false;
    ui->volume_popover_open = false;
    ui->heart_menu_open = false;
    ui->group_by_dropdown_open = false;
    ui->album_sort_dropdown_open = false;
    ui->track_cols_popover_open = false;
    ui->hist_dest_popover_open = false;
    ui->files_root_dropdown_open = false;
    mzt_smooth_cancel(&ui->files_root_smooth);
    ui->diff_modal_open = false;
    ui->history_modal.inline_row = -1;
    p6_text_input_set_focused(&ui->history_modal.inline_input, false, 0ULL);
    ui->history_modal.thresh_field = MZT_THRESH_NONE;
    ui->history_modal.thresh_drag_armed = false;
    ui->history_modal.thresh_drag_active = false;
    ui->history_modal.thresh_drag_field = MZT_THRESH_NONE;
    ui->history_modal.thresh_wheel_accum = 0.0;
    ui->history_modal.thresh_wheel_field = MZT_THRESH_NONE;
    p6_text_input_set_focused(&ui->history_modal.thresh_input, false, 0ULL);
    if (ui->active_modal == MZT_MODAL_TEXT_PROMPT) {
        p6_text_input_set_focused(&ui->modal_text_input, false, 0ULL);
        ui->prompt_action = MZT_PROMPT_NONE;
    }
    if (ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST) {
        p6_text_input_set_focused(&ui->add_pl_search_input, false, 0ULL);
    }
    ui->active_modal = MZT_MODAL_NONE;
    mzt_ui_cancel_modal_sb_drags(ui);
    if (ui->dlg.active != MZT_DLG_NONE) {
        mzt_dialogs_close(ui, NULL);
    }
    mzt_ctx_menu_close(ui);
}

void mzt_ui_cancel_modal_sb_drags(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_smooth_cancel(&ui->popup_scroll[MZT_POPUP_SCROLL_MODAL_LIST].smooth);
    if (ui->active_modal == MZT_MODAL_NONE) mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_MODAL_LIST);
    mzt_smooth_cancel(&ui->add_pl_smooth);
    mzt_smooth_cancel(&ui->diff_modal_smooth);
    mzt_smooth_cancel(&ui->ext_mgr_list_smooth);
    mzt_smooth_cancel(&ui->ext_mgr_detail_smooth);
    mzt_smooth_cancel(&ui->ext_mgr_prefs_smooth);
    for (int i = 0; i < 2; ++i) mzt_smooth_cancel(&ui->history_modal.tabs[i].smooth);
    mzt_overlay_scrollbar *sbs[] = {
        &ui->add_pl_sb,
        &ui->diff_modal_sb,
        &ui->dlg.sb,
        &ui->dlg.combo.sb,
        &ui->ext_mgr_list_sb,
        &ui->ext_mgr_detail_sb,
        &ui->ext_mgr_prefs_sb,
        &ui->history_modal.tabs[0].sb,
        &ui->history_modal.tabs[1].sb,
    };
    for (size_t i = 0U; i < sizeof(sbs) / sizeof(sbs[0]); ++i) {
        sbs[i]->dragging = false;
        sbs[i]->hovered = false;
    }
}

static uint32_t theme_slot_read(const mzt_theme *th, mzt_theme_color_slot slot) {
    if (th == NULL) return 0U;
    switch (slot) {
    case MZT_TCOL_ACCENT:          return th->accent;
    case MZT_TCOL_WINDOW_BASE:     return th->window_base;
    case MZT_TCOL_SURFACE_CONTENT: return th->surface_content;
    case MZT_TCOL_ROW_SELECTED:    return th->row_selected;
    case MZT_TCOL_SEEK_FILL:       return th->seek_fill;
    default:                       return 0U;
    }
}

static void theme_slot_write(mzt_theme *th, mzt_theme_color_slot slot, uint32_t rgba) {
    if (th == NULL) return;
    switch (slot) {
    case MZT_TCOL_ACCENT:
        th->accent = rgba;
        th->accent_hover = rgba;
        th->accent_pressed = rgba;
        th->folder_blue = rgba;
        break;
    case MZT_TCOL_WINDOW_BASE:
        th->window_base = rgba;
        th->status_bg = rgba;
        th->chrome_elev = rgba;
        break;
    case MZT_TCOL_SURFACE_CONTENT:
        th->surface_content = rgba;
        th->input_bg = rgba;
        break;
    case MZT_TCOL_ROW_SELECTED:
        th->row_selected = rgba;
        th->album_card_selected = rgba;
        break;
    case MZT_TCOL_SEEK_FILL:
        th->seek_fill = rgba;
        break;
    default:
        break;
    }
}

void mzt_refresh_active_theme(mzt_ui *ui) {
    if (ui == NULL) return;
    const mzt_theme *base = mzt_ui_effective_is_dark(ui) ? &ui->skin.dark : &ui->skin.light;
    ui->active_theme = *base;
    if (!ui->theme_compare_base) {
        for (int i = 0; i < (int)MZT_TCOL_COUNT; ++i) {
            if (ui->theme_ov_enabled[i]) {
                theme_slot_write(&ui->active_theme, (mzt_theme_color_slot)i, ui->theme_ov_rgba[i]);
            }
        }
    }
    ui->theme = &ui->active_theme;

    /* Propagate skin motion parameters to smooth scrollers. */
    double fr = ui->skin.motion.scroll_friction > 0.1 ? ui->skin.motion.scroll_friction : USH_SCROLL_FRICTION_PER_SEC;
    double st = ui->skin.motion.scroll_stop_sec > 0.01 ? ui->skin.motion.scroll_stop_sec : USH_SCROLL_STOP_SEC;
    ush_scroll_set_physics(ui->list_smooth.core, fr, st);
    ush_scroll_set_physics(ui->facet_smooth.core, fr, st);
    ush_scroll_set_physics(ui->album_smooth.core, fr, st);
    ush_scroll_set_physics(ui->rs_queue_smooth.core, fr, st);
}

void mzt_ui_apply_preset(mzt_ui *ui, mzt_preset preset, bool update_view) {
    if (ui == NULL) return;
    ui->allow_legacy_overflow = false;
    mzt_theme_id keep_theme = ui->layout.theme;
    char keep_skin[sizeof(ui->layout.skin_name)];
    memcpy(keep_skin, ui->layout.skin_name, sizeof(keep_skin));
    mzt_layout_apply_preset(&ui->layout, preset);
    ui->layout.theme = keep_theme;
    if (keep_skin[0] != '\0') memcpy(ui->layout.skin_name, keep_skin, sizeof(keep_skin));
    mzt_refresh_active_theme(ui);
    if (update_view) {
        mzt_ui_set_view(ui, ui->layout.default_view);
    }
}

void mzt_ui_set_layout(mzt_ui *ui, const mzt_layout_config *cfg, bool update_view) {
    if (ui == NULL || cfg == NULL) return;
    ui->layout = *cfg;
    ui->allow_legacy_overflow = false;
    mzt_refresh_active_theme(ui);
    if (update_view) {
        mzt_ui_set_view(ui, ui->layout.default_view);
    }
}

const mzt_layout_config *mzt_ui_get_layout(const mzt_ui *ui) {
    return ui != NULL ? &ui->layout : NULL;
}

void mzt_ui_set_layout_path(mzt_ui *ui, const char *path) {
    if (ui == NULL || path == NULL) return;
    snprintf(ui->layout_path, sizeof(ui->layout_path), "%s", path);
    ui->layout_path_explicit = (path[0] != '\0');
}

const char *mzt_ui_get_layout_path(const mzt_ui *ui) {
    return ui != NULL ? ui->layout_path : "";
}

void mzt_ui_set_theme(mzt_ui *ui, mzt_theme_id theme) {
    if (ui == NULL) return;
    ui->layout.theme = theme;
    mzt_refresh_active_theme(ui);
    if (ui->renderer_mut != NULL) {
        mzt_icon_bank_sync(&ui->icon_bank, ui->renderer_mut, ui->theme);
    }
}

mzt_theme_id mzt_ui_get_theme(const mzt_ui *ui) {
    return ui != NULL ? ui->layout.theme : MZT_THEME_LIGHT;
}

bool mzt_ui_effective_is_dark(const mzt_ui *ui) {
    if (ui == NULL) return false;
    if (ui->layout.theme == MZT_THEME_DARK) return true;
    if (ui->layout.theme == MZT_THEME_SYSTEM) return ui->system_dark;
    return false;
}

void mzt_ui_set_system_dark(mzt_ui *ui, bool is_dark) {
    if (ui == NULL) return;
    bool prev = ui->system_dark;
    ui->system_dark = is_dark;
    if (ui->layout.theme == MZT_THEME_SYSTEM && prev != is_dark) {
        mzt_refresh_active_theme(ui);
        if (ui->renderer_mut != NULL) {
            mzt_icon_bank_sync(&ui->icon_bank, ui->renderer_mut, ui->theme);
        }
    } else if (ui->layout.theme == MZT_THEME_SYSTEM && ui->theme != NULL && ui->theme->is_dark != is_dark) {
        mzt_refresh_active_theme(ui);
        if (ui->renderer_mut != NULL) {
            mzt_icon_bank_sync(&ui->icon_bank, ui->renderer_mut, ui->theme);
        }
    }
}

void mzt_ui_set_portal_appearance(mzt_ui *ui, const ush_portal_appearance *appearance) {
    if (ui == NULL || appearance == NULL || !appearance->initial_read_done) return;
    bool reduced_motion = appearance->has_reduced_motion && appearance->reduced_motion;
    if (reduced_motion && !ui->system_reduced_motion) {
        ui->marquees.frame = false;
        ui->marquees.deadline_ns = 0;
        ui->marquees.count = 0;
        ui->marquees.tap_id = 0;
        mzt_smooth_scroller *scrollers[] = {
            &ui->list_smooth, &ui->facet_smooth, &ui->album_smooth, &ui->rs_queue_smooth,
            &ui->pl_sb_smooth, &ui->ext_smooth, &ui->ext_mgr_list_smooth, &ui->ext_mgr_detail_smooth,
            &ui->ext_mgr_prefs_smooth,
            &ui->add_pl_smooth, &ui->diff_modal_smooth, &ui->files_root_smooth,
            &ui->dlg.smooth, &ui->dlg.combo.smooth,
            &ui->history_view.tabs[0].smooth, &ui->history_view.tabs[1].smooth,
            &ui->history_modal.tabs[0].smooth, &ui->history_modal.tabs[1].smooth,
        };
        for (size_t i = 0U; i < sizeof(scrollers) / sizeof(scrollers[0]); ++i) {
            mzt_smooth_cancel(scrollers[i]);
        }
        for (int i = 0; i < MZT_POPUP_SCROLL_COUNT; ++i) mzt_smooth_cancel(&ui->popup_scroll[i].smooth);
        for (int i = 0; i < ui->ext_sec_scroll_cap; ++i) mzt_smooth_cancel(&ui->ext_sec_scroll[i].smooth);
    }
    ui->system_reduced_motion = reduced_motion;
    ui->system_reduced_transparency = appearance->has_reduced_transparency && appearance->reduced_transparency;
    if (appearance->color_scheme != USH_COLOR_SCHEME_UNKNOWN) {
        mzt_ui_set_system_dark(ui, appearance->color_scheme == USH_COLOR_SCHEME_DARK);
    }
}

uint32_t mzt_ui_get_base_theme_color(const mzt_ui *ui, mzt_theme_color_slot slot) {
    const mzt_theme *base = (ui != NULL)
        ? (mzt_ui_effective_is_dark(ui) ? &ui->skin.dark : &ui->skin.light)
        : mzt_theme_get(MZT_THEME_LIGHT);
    return theme_slot_read(base, slot);
}

uint32_t mzt_ui_get_theme_color_for_mode(const mzt_ui *ui, mzt_theme_color_slot slot, bool is_dark) {
    if (ui == NULL || (int)slot < 0 || slot >= MZT_TCOL_COUNT) return 0U;
    if (!ui->theme_compare_base && ui->theme_ov_enabled[slot] &&
        mzt_ui_effective_is_dark(ui) == is_dark) {
        return ui->theme_ov_rgba[slot];
    }
    const mzt_theme *th = is_dark ? &ui->skin.dark : &ui->skin.light;
    return theme_slot_read(th, slot);
}

const mzt_skin *mzt_ui_get_skin(const mzt_ui *ui) {
    return ui != NULL ? &ui->skin : NULL;
}

void mzt_ui_set_skin(mzt_ui *ui, const mzt_skin *skin) {
    if (ui == NULL || skin == NULL) return;
    ui->skin = *skin;
    ui->presolve_cache.valid = false;
    ui->text_cache_core = NULL;
    mzt_refresh_active_theme(ui);
    if (ui->renderer_mut != NULL) {
        mzt_icon_bank_sync(&ui->icon_bank, ui->renderer_mut, ui->theme);
    }
}

uint32_t mzt_ui_get_theme_color(const mzt_ui *ui, mzt_theme_color_slot slot) {
    if (ui == NULL || (int)slot < 0 || slot >= MZT_TCOL_COUNT) return 0U;
    if (!ui->theme_compare_base && ui->theme_ov_enabled[slot]) {
        return ui->theme_ov_rgba[slot];
    }
    return theme_slot_read(ui->theme != NULL ? ui->theme
                                             : mzt_theme_get(mzt_ui_effective_is_dark(ui) ? MZT_THEME_DARK : MZT_THEME_LIGHT),
                           slot);
}

void mzt_ui_set_theme_color_override(mzt_ui *ui, mzt_theme_color_slot slot, bool enabled, uint32_t rgba) {
    if (ui == NULL || (int)slot < 0 || slot >= MZT_TCOL_COUNT) return;
    ui->theme_ov_enabled[slot] = enabled;
    ui->theme_ov_rgba[slot] = rgba;
    mzt_refresh_active_theme(ui);
}

bool mzt_ui_has_theme_color_override(const mzt_ui *ui, mzt_theme_color_slot slot) {
    if (ui == NULL || (int)slot < 0 || slot >= MZT_TCOL_COUNT) return false;
    return ui->theme_ov_enabled[slot];
}

void mzt_ui_clear_theme_overrides(mzt_ui *ui) {
    if (ui == NULL) return;
    memset(ui->theme_ov_enabled, 0, sizeof(ui->theme_ov_enabled));
    memset(ui->theme_ov_rgba, 0, sizeof(ui->theme_ov_rgba));
    mzt_refresh_active_theme(ui);
}

void mzt_ui_set_theme_compare_base(mzt_ui *ui, bool compare_base) {
    if (ui == NULL) return;
    ui->theme_compare_base = compare_base;
    mzt_refresh_active_theme(ui);
}

void mzt_ui_offset_frame(mzt_ui *ui, umber_frame *frame, float dx, float dy) {
    if (ui == NULL || frame == NULL) return;
    if (fabsf(dx) < 0.01f && fabsf(dy) < 0.01f) return;
    float pdx = umber_snap_edge(dx, ui_sx(ui));
    float pdy = umber_snap_edge(dy, ui_sy(ui));
    int32_t idx = (int32_t)lroundf(pdx);
    int32_t idy = (int32_t)lroundf(pdy);
    for (uint32_t i = 0U; i < ui->cmd_count; ++i) {
        ui->cmds[i].x += pdx;
        ui->cmds[i].y += pdy;
    }
    for (uint32_t i = 0U; i < ui->clip_count; ++i) {
        ui->clips[i * 4U + 0U] += idx;
        ui->clips[i * 4U + 1U] += idy;
    }
    frame->commands = ui->cmds;
    frame->clips = ui->clips;
}

void mzt_ui_set_view(mzt_ui *ui, mzt_view view) {
    if (ui == NULL || ui->view == view) return;
    mzt_queue_page_passive(ui);
    ui->last_queue_load_more_box = ui->last_rs_load_more_box = (gishur_box){0};
    ui->locate_serial = 0;
    ui->locate_loading = false;
    ush_drop_batch_cancel(&ui->drop);
    ui->player_focus = 0;
    ui->marquees.focus = (ush_focus_modality){0};
    ui->marquees.tapped = ui->marquees.touch_down = false;
    ui->marquees.tap_id = 0;
    mzt_smooth_cancel(&ui->list_smooth);
    mzt_smooth_cancel(&ui->facet_smooth);
    mzt_smooth_cancel(&ui->album_smooth);
    mzt_smooth_cancel(&ui->pl_sb_smooth);
    mzt_smooth_cancel(&ui->ext_smooth);
    ext_page_pause(ui);
    mzt_ext_cancel_carousel_scrolls(ui);
    for (int i = 0; i < 2; ++i) mzt_smooth_cancel(&ui->history_view.tabs[i].smooth);
    if (ui->view == MZT_VIEW_HISTORY) {
        ui->history_view.thresh_field = MZT_THRESH_NONE;
        ui->history_view.thresh_drag_armed = false;
        ui->history_view.thresh_drag_active = false;
        ui->history_view.thresh_drag_field = MZT_THRESH_NONE;
        ui->history_view.thresh_wheel_accum = 0.0;
        ui->history_view.thresh_wheel_field = MZT_THRESH_NONE;
        p6_text_input_set_focused(&ui->history_view.thresh_input, false, 0ULL);
    }
    mzt_kb_cancel_chord(&ui->kb);
    ui->row_drag_armed = ui->row_drag_active = false;
    ui->files_x.path_editing = ui->files_x.filter_focused = false;
    if (ui->view == MZT_VIEW_QUEUE || view == MZT_VIEW_QUEUE) {
        ui->queue_frame_valid = ui->queue_focus_lost = false;
        mzt_queue_cancel_action(ui);
        free(ui->queue_drag);
        free(ui->queue_moved);
        ui->queue_drag = ui->queue_moved = NULL;
        mzt_sel_clear(ui);
    }
    if (view == MZT_VIEW_PLAYLISTS) {
        ++ui->observed.refresh;
        ui->playlist_items_focused = false;
        mzt_sel_clear(ui);
    }
    if (ui->view == MZT_VIEW_EXTENSIONS && view != MZT_VIEW_EXTENSIONS &&
        p6_text_input_text(&ui->ext_search_input)[0] == '\0') {
        ui->ext_search_open = false;
        mzt_ext_search_sync_target(ui, false, mzt_now_ms());
    }
    if (ui->view == MZT_VIEW_SEARCH) p6_text_input_set_focused(&ui->search_input, false, 0ULL);
    ui->view = view;
    if (view == MZT_VIEW_SEARCH) mzt_search_take_keyboard(ui);
    ui->text_entry_changed = true;
}

void mzt_search_take_keyboard(mzt_ui *ui) {
    /* An overlay keeps the keyboard and gives it back when it closes. */
    if (!mzt_has_any_overlay(ui)) mzt_blur_all_text_inputs(ui);
    p6_text_input_set_focused(&ui->search_input, true, (uint64_t)mzt_now_ms());
    ui->text_entry_changed = true;
}

mzt_view mzt_ui_get_view(const mzt_ui *ui) {
    return ui != NULL ? ui->view : MZT_VIEW_LIBRARY;
}

void mzt_ui_set_search_query(mzt_ui *ui, const char *query) {
    if (ui == NULL) return;
    (void)p6_text_input_set_text(&ui->search_input, query != NULL ? query : "");
}

void mzt_ui_set_submode(mzt_ui *ui, const char *submode) {
    if (ui == NULL || submode == NULL) return;
    if (strcasecmp(submode, "explorer") == 0) {
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        ui->library_music_explorer = true;
        snprintf(ui->explorer_expanded_album, sizeof(ui->explorer_expanded_album), "Kind of Blue");
    } else if (strcasecmp(submode, "panels") == 0) {
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        ui->library_music_explorer = false;
    } else if (strcasecmp(submode, "freeroam") == 0) {
        mzt_ui_set_view(ui, MZT_VIEW_FILES);
        ui->files_freeroam = true;
        ui->files_current_path[0] = '\0';
    } else if (strcasecmp(submode, "scrobblers") == 0) {
        mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
        ui->history_subtab = 1;
    } else if (strcasecmp(submode, "history-log") == 0) {
        mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
        ui->history_subtab = 0;
    }
}

void mzt_ui_set_open_menu(mzt_ui *ui, int menu_idx) {
    if (ui == NULL) return;
    mzt_close_all_popups(ui);
    if (menu_idx >= 0 && menu_idx < 10) {
        ui->open_menu_idx = menu_idx;
    }
}

void mzt_ui_set_open_popover(mzt_ui *ui, const char *popover_name) {
    if (ui == NULL || popover_name == NULL) return;
    mzt_close_all_popups(ui);
    if (strcasecmp(popover_name, "volume") == 0) ui->volume_popover_open = true;
    else if (strcasecmp(popover_name, "heart") == 0) ui->heart_menu_open = true;
    else if (strcasecmp(popover_name, "ext") == 0) ui->ext_dropdown_open = true;
}

void mzt_ui_post_draw_scrub(mzt_ui *ui) {
    if (ui == NULL) return;
    if (ui->text_arena_has_revealed_secret) {
        p6_secure_zero(ui->text_arena, sizeof(ui->text_arena));
        ui->text_used = 0U;
        ui->text_arena_has_revealed_secret = false;
    }
}

bool mzt_backing_buffer_is_zeroed(const mzt_ui *ui) {
    if (ui == NULL) return true;
    for (size_t i = 0U; i < sizeof(ui->auth_token_buf); ++i) {
        if (ui->auth_token_buf[i] != '\0') return false;
    }
    return true;
}

void mzt_sync_text_input_mode(mzt_ui *ui, SDL_Window *win) {
    if (win == NULL || ui == NULL) return;
    bool need_text = false;
    gishur_box active_box = {0};
    uint32_t active_style = STYLE_SMALL;
    p6_text_input *active_ti = NULL;
    if (mzt_settings_hosted(ui) && ui->hub.searching) {
        need_text = true;
    } else if (ui->active_sheet == MZT_SHEET_AUTH && !ui->ext_mgr_manage_open && !ui->ext_mgr_storage_open &&
        ui->ext_mgr_prefs_choice_open < 0 && ui->auth_password.focused) {
        need_text = true;
    } else if (mzt_dialogs_has_password_focus(ui)) {
        need_text = true;
    } else {
        active_ti = mzt_active_text_input(ui, &active_style, &active_box);
        need_text = active_ti != NULL || (mzt_files_text_active(ui) && !mzt_has_any_overlay(ui));
    }
    if (need_text) {
        SDL_StartTextInput(win);
        if (active_ti != NULL && active_box.width > 1.0f && active_box.height > 1.0f) {
            SDL_Rect area = {
                .x = (int)lroundf(active_box.x),
                .y = (int)lroundf(active_box.y),
                .w = (int)lroundf(active_box.width),
                .h = (int)lroundf(active_box.height),
            };
            int cursor_off = 0;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, active_style);
            umber_text_caret_rect cr = {0};
            if (geom.caret(geom.userdata, p6_text_input_text(active_ti), (uint32_t)active_ti->len,
                           (uint32_t)active_ti->caret, &cr)) {
                cursor_off = (int)lroundf(cr.x - active_ti->scroll_x);
                if (cursor_off < 0) cursor_off = 0;
                if (cursor_off > area.w) cursor_off = area.w;
            }
            (void)SDL_SetTextInputArea(win, &area, cursor_off);
        }
    } else {
        SDL_StopTextInput(win);
    }
}

void mzt_scrub_auth_sheet_secret(mzt_ui *ui, bool clear_notice) {
    if (ui == NULL) return;
    p6_password_clear(&ui->auth_password);
    p6_secure_zero(ui->auth_token_buf, sizeof(ui->auth_token_buf));
    ui->auth_reveal_toggle.checked = false;
    p6_password_set_reveal(&ui->auth_password, false);
    if (ui->text_arena_has_revealed_secret) {
        p6_secure_zero(ui->text_arena, sizeof(ui->text_arena));
        ui->text_used = 0U;
        ui->text_arena_has_revealed_secret = false;
    }
    if (clear_notice) {
        ui->auth_notice[0] = '\0';
        ui->auth_notice_is_error = false;
    }
}

void mzt_ui_set_sheet(mzt_ui *ui, mzt_sheet sheet, SDL_Window *win) {
    if (ui == NULL) return;
    if (sheet != MZT_SHEET_NONE) {
        mzt_overlay_remember_focus(ui);
        mzt_close_all_popups(ui);
    }
    if (ui->active_sheet != sheet) mzt_ui_cancel_modal_sb_drags(ui);
    if (ui->active_sheet == MZT_SHEET_AUTH && sheet != MZT_SHEET_AUTH) {
        p6_password_set_focused(&ui->auth_password, false);
        mzt_scrub_auth_sheet_secret(ui, true);
    }
    ui->picker_epoch++;
    ui->ext_disable_target[0] = '\0';
    ui->report_confirm[0] = ui->report_focus[0] = '\0';
    ui->hub.open = false;
    ui->active_sheet = sheet;
    if (sheet == MZT_SHEET_SETTINGS) mzt_settings_begin(ui);
    if (sheet != MZT_SHEET_NONE) {
        mzt_blur_all_text_inputs(ui);
    }
    if (sheet == MZT_SHEET_AUTH) {
        p6_password_set_focused(&ui->auth_password, true);
        p6_toggle_set_focused(&ui->auth_reveal_toggle, false);
        ui->auth_submitted = false;
        ui->auth_notice[0] = '\0';
        ui->auth_notice_is_error = false;
        ui->ext_mgr_show_retired = false;
        ui->ext_mgr_vault_expanded = false;
        ui->ext_mgr_manage_open = false;
        ui->ext_mgr_storage_open = false;
        ui->ext_mgr_install_open = false;
        p6_text_input_set_focused(&ui->ext_install_input, false, 0ULL);
        p6_text_input_reset(&ui->ext_install_input);
        ui->ext_mgr_popup_hover = -1;
        ui->live_ext_vault_requested = false;
        ui->live_ext_list_requested = false;
        ui->live_ext_settings_id[0] = '\0';
        mzt_ext_mgr_prefs_reset_ui(ui);
        mzt_sync_text_input_mode(ui, win);
    } else {
        ui->ext_mgr_manage_open = false;
        ui->ext_mgr_storage_open = false;
        ui->ext_mgr_install_open = false;
        p6_text_input_set_focused(&ui->ext_install_input, false, 0ULL);
        p6_text_input_reset(&ui->ext_install_input);
        ui->ext_mgr_vault_expanded = false;
        ui->live_ext_settings_id[0] = '\0';
        mzt_ext_mgr_prefs_reset_ui(ui);
        mzt_sync_text_input_mode(ui, win);
    }
}

bool mzt_ext_mgr_has_declared_prefs(const mzt_ipc_state *st, const mzt_ext_info *sel) {
    if (st == NULL || sel == NULL || sel->id[0] == '\0') return false;
    if (!st->ext_settings.loaded) return false;
    if (strcmp(st->ext_settings.extension_id, sel->id) != 0) return false;
    return st->ext_settings.field_count > 0;
}

void mzt_ext_mgr_prefs_reset_ui(mzt_ui *ui) {
    if (ui == NULL) return;
    ui->ext_mgr_prefs_open = false;
    ui->ext_mgr_prefs_dirty = false;
    ui->ext_mgr_prefs_focus_edited = false;
    ui->ext_mgr_prefs_inflight_reset = false;
    ui->ext_mgr_prefs_inflight_mask = 0U;
    ui->ext_mgr_prefs_inflight_text_mask = 0U;
    ui->ext_mgr_prefs_ext_id[0] = '\0';
    ui->ext_mgr_prefs_synced_serial = 0ULL;
    ui->ext_mgr_prefs_field_count = 0;
    ui->ext_mgr_prefs_focus_field = -1;
    ui->ext_mgr_prefs_choice_open = -1;
    ui->ext_mgr_prefs_choice_scroll_y = 0.0;
    ui->ext_mgr_prefs_choice_max_scroll = 0.0;
    ui->ext_mgr_prefs_notice[0] = '\0';
    ui->ext_mgr_prefs_notice_is_error = false;
    ui->ext_mgr_prefs_scroll_y = 0.0;
    ui->ext_mgr_prefs_max_scroll = 0.0;
    mzt_smooth_cancel(&ui->ext_mgr_prefs_smooth);
    p6_text_input_set_focused(&ui->ext_prefs_input, false, 0ULL);
    p6_text_input_reset(&ui->ext_prefs_input);
}

bool mzt_ext_mgr_prefs_validate_field(mzt_ui *ui, const mzt_ipc_state *st, int idx) {
    if (ui == NULL || st == NULL || idx < 0 || idx >= st->ext_settings.field_count ||
        idx >= ui->ext_mgr_prefs_field_count) {
        return false;
    }
    const mzt_ext_setting_field *f = &st->ext_settings.fields[idx];
    mzt_ext_pref_draft_val *dv = &ui->ext_mgr_prefs_draft[idx];
    dv->err[0] = '\0';
    if (f->type == MZT_EXT_SETTING_BOOL) return true;
    if (f->type == MZT_EXT_SETTING_CHOICE) {
        if (dv->choice_idx < 0 || dv->choice_idx >= f->option_count) {
            cat_copy(dv->err, sizeof(dv->err), "Select a valid option.");
            return false;
        }
        return true;
    }
    if (f->type == MZT_EXT_SETTING_INT) {
        return mzt_ext_settings_validate_int_str(f, dv->text, NULL, dv->err, sizeof(dv->err));
    }
    if (f->type == MZT_EXT_SETTING_TEXT) {
        return mzt_ext_settings_validate_text(f, dv->text, dv->err, sizeof(dv->err));
    }
    cat_copy(dv->err, sizeof(dv->err), "Unsupported preference type.");
    return false;
}

void mzt_ext_mgr_prefs_recompute_dirty(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL || st == NULL || !st->ext_settings.loaded ||
        strcmp(st->ext_settings.extension_id, ui->ext_mgr_prefs_ext_id) != 0 ||
        st->ext_settings.field_count != ui->ext_mgr_prefs_field_count) {
        if (ui != NULL) ui->ext_mgr_prefs_dirty = false;
        return;
    }
    bool dirty = false;
    for (int i = 0; i < st->ext_settings.field_count; ++i) {
        const mzt_ext_setting_field *f = &st->ext_settings.fields[i];
        const mzt_ext_setting_value *sv = &st->ext_settings.values[i];
        const mzt_ext_pref_draft_val *dv = &ui->ext_mgr_prefs_draft[i];
        if (f->type == MZT_EXT_SETTING_BOOL) {
            if (dv->b != sv->b) { dirty = true; break; }
        } else if (f->type == MZT_EXT_SETTING_CHOICE) {
            int cur = mzt_ext_settings_find_choice(f, sv->s);
            if (dv->choice_idx != cur) { dirty = true; break; }
        } else if (f->type == MZT_EXT_SETTING_INT) {
            int64_t parsed = 0;
            if (!mzt_ext_settings_validate_int_str(f, dv->text, &parsed, NULL, 0U) || parsed != sv->i) {
                dirty = true; break;
            }
        } else if (f->type == MZT_EXT_SETTING_TEXT) {
            if (strcmp(dv->text, sv->s) != 0) { dirty = true; break; }
        }
    }
    ui->ext_mgr_prefs_dirty = dirty;
}

static void ext_mgr_prefs_load_field_from_value(mzt_ext_pref_draft_val *dv,
                                                const mzt_ext_setting_field *f,
                                                const mzt_ext_setting_value *v) {
    memset(dv, 0, sizeof(*dv));
    cat_copy(dv->key, sizeof(dv->key), f->key);
    dv->type = f->type;
    if (f->type == MZT_EXT_SETTING_BOOL) {
        dv->b = v->b;
    } else if (f->type == MZT_EXT_SETTING_CHOICE) {
        int ci = mzt_ext_settings_find_choice(f, v->s);
        dv->choice_idx = ci >= 0 ? ci : 0;
    } else if (f->type == MZT_EXT_SETTING_INT) {
        snprintf(dv->text, sizeof(dv->text), "%lld", (long long)v->i);
    } else if (f->type == MZT_EXT_SETTING_TEXT) {
        cat_copy(dv->text, sizeof(dv->text), v->s);
    }
}

static void ext_mgr_prefs_apply_write_error(mzt_ui *ui, const mzt_ipc_state *st, const mzt_ext_info *sel) {
    const mzt_ext_settings_state *es = &st->ext_settings;
    const char *fallback = es->last_was_reset
        ? "Could not reset extension preferences."
        : "Could not save extension preferences.";
    cat_copy(ui->ext_mgr_prefs_notice, sizeof(ui->ext_mgr_prefs_notice),
             es->error[0] != '\0' ? es->error : fallback);
    ui->ext_mgr_prefs_notice_is_error = true;

    if (!es->last_was_reset && strcmp(ui->ext_mgr_prefs_ext_id, sel->id) == 0) {
        int fc = es->field_count;
        if (fc > ui->ext_mgr_prefs_field_count) fc = ui->ext_mgr_prefs_field_count;
        for (int i = 0; i < fc; ++i) {
            uint32_t bit = UINT32_C(1) << (unsigned)i;
            if ((ui->ext_mgr_prefs_inflight_mask & bit) == 0U) continue;
            mzt_ext_pref_draft_val *dv = &ui->ext_mgr_prefs_draft[i];
            if ((ui->ext_mgr_prefs_inflight_text_mask & bit) != 0U) {
                if (dv->err[0] == '\0') {
                    cat_copy(dv->err, sizeof(dv->err), ui->ext_mgr_prefs_notice);
                }
            } else if (!(ui->ext_mgr_prefs_focus_field == i && ui->ext_prefs_input.focused &&
                         ui->ext_mgr_prefs_focus_edited)) {
                ext_mgr_prefs_load_field_from_value(dv, &es->fields[i], &es->values[i]);
                if (ui->ext_mgr_prefs_focus_field == i && ui->ext_prefs_input.focused) {
                    (void)p6_text_input_set_text(&ui->ext_prefs_input, dv->text);
                }
            }
        }
    }
    ui->ext_mgr_prefs_inflight_mask = 0U;
    ui->ext_mgr_prefs_inflight_text_mask = 0U;
    ui->ext_mgr_prefs_inflight_reset = false;
    mzt_ext_mgr_prefs_recompute_dirty(ui, st);
}

void mzt_ext_mgr_prefs_sync_draft(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL) return;
    if (st == NULL || st->extension_count == 0U) {
        if (ui->ext_mgr_prefs_open || ui->ext_mgr_prefs_field_count > 0 || ui->ext_mgr_prefs_ext_id[0] != '\0') {
            mzt_ext_mgr_prefs_reset_ui(ui);
        }
        return;
    }
    int sel_idx = ui->ext_mgr_selected;
    if (sel_idx < 0 || (size_t)sel_idx >= st->extension_count) sel_idx = 0;
    const mzt_ext_info *sel = &st->extensions[sel_idx];
    const mzt_ext_settings_state *es = &st->ext_settings;

    if (es->has_error && strcmp(es->extension_id, sel->id) == 0) {
        if (ui->ext_mgr_prefs_synced_serial != es->serial) {
            ui->ext_mgr_prefs_synced_serial = es->serial;
            if (es->from_write && es->loaded) {
                ext_mgr_prefs_apply_write_error(ui, st, sel);
            } else if (!es->loaded) {
                mzt_ext_mgr_prefs_reset_ui(ui);
                ui->ext_mgr_prefs_synced_serial = es->serial;
            }
        }
        return;
    }

    if (es->loaded && strcmp(es->extension_id, sel->id) == 0) {
        bool ext_changed = strcmp(ui->ext_mgr_prefs_ext_id, sel->id) != 0;
        bool serial_changed = ui->ext_mgr_prefs_synced_serial != es->serial;
        if (ext_changed || (serial_changed && (!ui->ext_mgr_prefs_dirty || es->from_write))) {
            bool is_reset = !ext_changed && es->from_write && es->last_was_reset;
            uint32_t inflight_mask = ext_changed ? 0U : ui->ext_mgr_prefs_inflight_mask;
            int prev_count = ext_changed ? 0 : ui->ext_mgr_prefs_field_count;
            if (ext_changed) mzt_ext_mgr_prefs_reset_ui(ui);
            cat_copy(ui->ext_mgr_prefs_ext_id, sizeof(ui->ext_mgr_prefs_ext_id), sel->id);
            ui->ext_mgr_prefs_synced_serial = es->serial;
            ui->ext_mgr_prefs_field_count = es->field_count;
            for (int i = 0; i < es->field_count; ++i) {
                const mzt_ext_setting_field *f = &es->fields[i];
                const mzt_ext_setting_value *v = &es->values[i];
                mzt_ext_pref_draft_val *dv = &ui->ext_mgr_prefs_draft[i];
                bool same_slot = (!ext_changed && i < prev_count &&
                                  strcmp(dv->key, f->key) == 0 && dv->type == f->type);
                uint32_t bit = UINT32_C(1) << (unsigned)i;
                bool keep_typing = (same_slot && !is_reset && ui->ext_mgr_prefs_focus_field == i &&
                                    ui->ext_prefs_input.focused && ui->ext_mgr_prefs_focus_edited);
                bool keep_err = (same_slot && !is_reset && dv->err[0] != '\0' && (inflight_mask & bit) == 0U);
                if (keep_typing || keep_err) continue;
                ext_mgr_prefs_load_field_from_value(dv, f, v);
            }
            if (es->from_write) {
                ui->ext_mgr_prefs_inflight_mask = 0U;
                ui->ext_mgr_prefs_inflight_text_mask = 0U;
                ui->ext_mgr_prefs_inflight_reset = false;
            }
            if (ui->ext_mgr_prefs_choice_open >= es->field_count) ui->ext_mgr_prefs_choice_open = -1;
            if (ui->ext_mgr_prefs_focus_field >= 0) {
                int ff = ui->ext_mgr_prefs_focus_field;
                if (is_reset || ff >= es->field_count ||
                    (es->fields[ff].type != MZT_EXT_SETTING_INT && es->fields[ff].type != MZT_EXT_SETTING_TEXT)) {
                    ui->ext_mgr_prefs_focus_field = -1;
                    ui->ext_mgr_prefs_focus_edited = false;
                    p6_text_input_set_focused(&ui->ext_prefs_input, false, 0ULL);
                    p6_text_input_reset(&ui->ext_prefs_input);
                } else if (!ui->ext_mgr_prefs_focus_edited) {
                    (void)p6_text_input_set_text(&ui->ext_prefs_input, ui->ext_mgr_prefs_draft[ff].text);
                }
            }
            mzt_ext_mgr_prefs_recompute_dirty(ui, st);
            if (es->field_count == 0) {
                ui->ext_mgr_prefs_open = false;
                ui->ext_mgr_prefs_choice_open = -1;
            }
            if (!ext_changed && serial_changed && es->from_write) {
                const char *msg = es->last_was_reset
                    ? (es->restart_required
                        ? "Preferences reset to defaults. Restart the extension helper to apply."
                        : "Preferences reset to defaults.")
                    : (es->restart_required
                        ? "Preferences saved. Restart the extension helper to apply."
                        : "Preferences saved.");
                cat_copy(ui->ext_mgr_prefs_notice, sizeof(ui->ext_mgr_prefs_notice), msg);
                ui->ext_mgr_prefs_notice_is_error = false;
            }
        }
    } else if (ui->ext_mgr_prefs_ext_id[0] != '\0' && strcmp(ui->ext_mgr_prefs_ext_id, sel->id) != 0) {
        mzt_ext_mgr_prefs_reset_ui(ui);
    }
}

mzt_sheet mzt_ui_get_sheet(const mzt_ui *ui) {
    return ui != NULL ? ui->active_sheet : MZT_SHEET_NONE;
}

static uint32_t find_mode_index(const char *const *modes, uint32_t count, const char *mode) {
    if (mode == NULL || mode[0] == '\0') return 0U;
    for (uint32_t i = 0U; i < count; ++i) {
        if (strcasecmp(modes[i], mode) == 0) return i;
    }
    return 0U;
}

void mzt_sync_ipc_to_settings(mzt_ui *ui, const mzt_ipc_state *ipc) {
    if (ui == NULL || ipc == NULL) return;
    if (ipc->conn != MZT_CONN_CONNECTED && ipc->conn != MZT_CONN_DEMO) return;
    bool first = !ui->initial_ipc_synced;

    if (first || fabs(ipc->volume_percent - ui->last_synced_volume) > 0.25) {
        if (!ui->volume_numeric.editing) {
            (void)p6_numeric_set_value(&ui->volume_numeric, ipc->volume_percent);
        }
        ui->last_synced_volume = ipc->volume_percent;
    }
    if (ipc->repeat_mode[0] != '\0' &&
        (first || strcasecmp(ipc->repeat_mode, ui->last_synced_repeat) != 0)) {
        uint32_t idx = find_mode_index(MZT_REPEAT_MODES, 3U, ipc->repeat_mode);
        if (!ui->repeat_select.expanded) {
            ui->repeat_select.selected_index = idx;
            ui->repeat_select.highlighted_index = idx;
        }
        snprintf(ui->last_synced_repeat, sizeof(ui->last_synced_repeat), "%s", ipc->repeat_mode);
    }
    if (ipc->shuffle_mode[0] != '\0' &&
        (first || strcasecmp(ipc->shuffle_mode, ui->last_synced_shuffle) != 0)) {
        uint32_t idx = find_mode_index(MZT_SHUFFLE_MODES, 4U, ipc->shuffle_mode);
        if (!ui->shuffle_select.expanded) {
            ui->shuffle_select.selected_index = idx;
            ui->shuffle_select.highlighted_index = idx;
        }
        snprintf(ui->last_synced_shuffle, sizeof(ui->last_synced_shuffle), "%s", ipc->shuffle_mode);
    }
    if (ipc->notice_seq != ui->seen_ipc_notice_seq) {
        ui->seen_ipc_notice_seq = ipc->notice_seq;
        bool suppress_radio_toast =
            strcmp(ipc->notice_code, "extension-radio-started") == 0 &&
            mzt_ui_is_queue_visible(ui);
        if (ipc->notice_text[0] != '\0' && !suppress_radio_toast) {
            mzt_ui_set_notice_ex(ui, ipc->notice_text, ipc->notice_is_error,
                                 ipc->notice_is_warning, ipc->notice_timeout_ms);
        }
    }
    if (first) {
        ui->initial_ipc_synced = true;
        /* The connecting notice has replaced this one since startup. */
        if (ui->file_notice[0] != '\0') mzt_ui_set_notice_ex(ui, ui->file_notice, true, false, 12000);
    }
}

void mzt_ui_apply_sheet_demo_state(mzt_ui *ui, mzt_sheet sheet, mzt_ipc *ipc) {
    if (ui == NULL) return;
    if (ipc != NULL) {
        mzt_sync_ipc_to_settings(ui, mzt_ipc_get_state(ipc));
    }
    mzt_ui_set_sheet(ui, sheet, NULL);
    if (sheet == MZT_SHEET_AUTH) {
        if (ipc != NULL) {
            const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
            ui->live_ext_list_requested = mzt_ipc_fetch_extensions_status(ipc);
            ui->live_ext_vault_requested = mzt_ipc_ext_vault_status(ipc);
            if (st != NULL) {
                ui->live_seen_ext_rev = st->extensions_push_rev;
                ui->live_seen_vault_ext_rev = st->extensions_push_rev;
                ui->live_vault_connection = st->connection_generation;
            }
        }
        mzt_scrub_auth_sheet_secret(ui, true);
        ui->ext_mgr_vault_expanded = true;
        static const char demo_tok[] = "demo-service-token-masked";
        (void)p6_password_insert_utf8(&ui->auth_password, demo_tok, sizeof(demo_tok) - 1U);
        p6_password_set_focused(&ui->auth_password, true);
        p6_password_set_reveal(&ui->auth_password, false);
        ui->auth_reveal_toggle.checked = false;
        snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                 "Protected field: clipboard export disabled; wiped on close.");
        ui->auth_notice_is_error = false;
    }
}

bool mzt_ui_is_valid_dialog_name(const char *name) {
    mzt_dialog_id id = MZT_DLG_NONE;
    return mzt_dialog_from_name(name, &id);
}

bool mzt_ui_open_dialog_by_name(mzt_ui *ui, const char *name, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || name == NULL || name[0] == '\0') return false;
    mzt_dialog_id id = MZT_DLG_NONE;
    if (!mzt_dialog_from_name(name, &id)) return false;
    mzt_dialogs_open(ui, id, ipc, win);
    return true;
}

/* ==================== Active Columns & Shell Pre-Solve ==================== */

bool mzt_right_sidebar_active(const mzt_layout_config *cfg, mzt_view view) {
    if (cfg == NULL || !cfg->show_right_sidebar) return false;
    if (view == MZT_VIEW_LIBRARY) {
        return cfg->show_right_queue || cfg->show_right_track_info || cfg->show_right_album_art;
    }
    if (view == MZT_VIEW_QUEUE) {
        return cfg->preset == MZT_PRESET_QUEUE_FOCUS &&
               (cfg->show_right_track_info || cfg->show_right_album_art);
    }
    return false;
}

static mzt_active_col_spec active_col_for_spec(const mzt_col_spec *c) {
    int ck = COL_KIND_TITLE;
    const char *def_lbl = "Title";
    bool def_right = false;
    switch (c->kind) {
    case MZT_CK_TRACK:     ck = COL_KIND_INDEX;     def_lbl = "Track";     def_right = true;  break;
    case MZT_CK_COVER:     ck = COL_KIND_ART;       def_lbl = "Art";       def_right = false; break;
    case MZT_CK_TITLE:     ck = COL_KIND_TITLE;     def_lbl = "Title";     def_right = false; break;
    case MZT_CK_ALBUM:     ck = COL_KIND_ALBUM;     def_lbl = "Album";     def_right = false; break;
    case MZT_CK_ARTIST:    ck = COL_KIND_ARTIST;    def_lbl = "Artist";    def_right = false; break;
    case MZT_CK_DURATION:  ck = COL_KIND_DURATION;  def_lbl = "Duration";  def_right = true;  break;
    case MZT_CK_YEAR:      ck = COL_KIND_YEAR;      def_lbl = "Year";      def_right = true;  break;
    case MZT_CK_DATE:      ck = COL_KIND_DATE;      def_lbl = "Date";      def_right = true;  break;
    case MZT_CK_RATING:    ck = COL_KIND_RATING;    def_lbl = "Rating";    def_right = false; break;
    case MZT_CK_SIZE:      ck = COL_KIND_SIZE;      def_lbl = "Size";      def_right = true;  break;
    case MZT_CK_LISTENED:  ck = COL_KIND_LISTENED;  def_lbl = "Listened";  def_right = false; break;
    case MZT_CK_SCROBBLED: ck = COL_KIND_SCROBBLED; def_lbl = "Scrobbled"; def_right = false; break;
    default: break;
    }
    return (mzt_active_col_spec){
        ck,
        c->label[0] != '\0' ? c->label : def_lbl,
        c->right_align || def_right
    };
}

void mzt_build_active_columns(mzt_ui *ui) {
    if (ui == NULL) return;
    if (ui->layout.track_cols.count <= 0) mzt_col_table_init_tracks(&ui->layout.track_cols);
    if (ui->layout.queue_cols.count <= 0) mzt_col_table_init_queue(&ui->layout.queue_cols);
    if (ui->layout.playlist_cols.count <= 0) mzt_col_table_init_playlists(&ui->layout.playlist_cols);
    if (ui->layout.history_cols.count <= 0) mzt_col_table_init_history(&ui->layout.history_cols);
    if (ui->layout.files_cols.count <= 0) mzt_col_table_init_files(&ui->layout.files_cols);
    mzt_layout_sync_table_from_legacy_cols(&ui->layout);

    const mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, ui->view);
    if (tbl == NULL) tbl = &ui->layout.track_cols;
    mzt_art_mode art_mode = (ui->view == MZT_VIEW_LIBRARY || ui->view == MZT_VIEW_QUEUE || ui->view == MZT_VIEW_PLAYLISTS)
        ? ui->layout.tracks_art_mode : MZT_ART_SEPARATE;

    int n = 0;
    ui->rating_col_slot = -1;
    for (int i = 0; i < tbl->count && n < MAX_ACTIVE_COLS; ++i) {
        const mzt_col_spec *c = &tbl->cols[i];
        if (!c->visible) continue;
        if (c->kind == MZT_CK_COVER && art_mode == MZT_ART_INLINE) continue;
        if (c->kind == MZT_CK_RATING) ui->rating_col_slot = n;
        ui->active_cols[n++] = active_col_for_spec(c);
    }
    ui->active_col_count = n;
}

void mzt_solve_table_columns(mzt_ui *ui, float table_w, float out_w[MAX_ACTIVE_COLS]) {
    if (ui == NULL) return;
    float avail = table_w - 16.0f;
    if (avail < 220.0f) avail = 220.0f;

    mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, ui->view);
    if (tbl != NULL && mzt_ui_is_col_table_responsive_view(ui->view)) {
        mzt_art_mode art_mode = (ui->view == MZT_VIEW_LIBRARY || ui->view == MZT_VIEW_QUEUE || ui->view == MZT_VIEW_PLAYLISTS)
            ? ui->layout.tracks_art_mode : MZT_ART_SEPARATE;
        mzt_columns_solve(tbl, art_mode, avail, 6.0f, &ui->last_solved_cols);
        int n = 0;
        ui->rating_col_slot = -1;
        for (int i = 0; i < ui->last_solved_cols.count && n < MAX_ACTIVE_COLS; ++i) {
            int tbl_idx = ui->last_solved_cols.col_indices[i];
            if (tbl_idx < 0 || tbl_idx >= tbl->count) continue;
            const mzt_col_spec *cs = &tbl->cols[tbl_idx];
            if (cs->kind == MZT_CK_RATING) ui->rating_col_slot = n;
            ui->active_cols[n] = active_col_for_spec(cs);
            out_w[n] = ui->last_solved_cols.widths[i];
            ui->last_col_w[n] = out_w[n];
            n++;
        }
        ui->active_col_count = n;
        return;
    }

    gishur_track_spec tracks[MAX_ACTIVE_COLS];
    int n = ui->active_col_count;
    if (n <= 0) return;
    for (int i = 0; i < n; ++i) {
        int ck = ui->active_cols[i].col_kind;
        memset(&tracks[i], 0, sizeof(tracks[i]));
        tracks[i].flags = GISHUR_TRACK_VISIBLE;
        switch (ck) {
        case COL_KIND_ART:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = 36.0f;
            break;
        case COL_KIND_INDEX:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = (ui->view == MZT_VIEW_LIBRARY) ? 48.0f : 40.0f;
            break;
        case COL_KIND_TITLE:
            tracks[i].kind = GISHUR_TRACK_GROW;
            tracks[i].min_size = 120.0f;
            tracks[i].weight = (ui->view == MZT_VIEW_FILES) ? 3.2f : 2.6f;
            break;
        case COL_KIND_ARTIST:
            tracks[i].kind = GISHUR_TRACK_GROW;
            tracks[i].min_size = 84.0f;
            tracks[i].weight = 1.55f;
            break;
        case COL_KIND_ALBUM:
            tracks[i].kind = GISHUR_TRACK_GROW;
            tracks[i].min_size = 84.0f;
            tracks[i].weight = 1.75f;
            break;
        case COL_KIND_DURATION:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = 64.0f;
            break;
        case COL_KIND_YEAR:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = 54.0f;
            break;
        case COL_KIND_DATE:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = 96.0f;
            break;
        case COL_KIND_RATING:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = 104.0f;
            break;
        case COL_KIND_SIZE:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = 74.0f;
            break;
        case COL_KIND_LISTENED:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = 138.0f;
            break;
        case COL_KIND_SCROBBLED:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = 106.0f;
            break;
        default:
            tracks[i].kind = GISHUR_TRACK_FIXED;
            tracks[i].preferred_size = 60.0f;
            break;
        }
    }
    if (avail < 260.0f) avail = 260.0f;
    (void)gishur_tracks_solve_weighted(tracks, (uint32_t)n, avail, 6.0f, out_w);
    for (int i = 0; i < n; ++i) {
        ui->last_col_w[i] = out_w[i];
    }
}

void mzt_compute_center_split_heights(const mzt_layout_config *cfg, float avail_h,
                                      float *out_alb_h, float *out_trk_h) {
    float min0 = (cfg != NULL && cfg->center_split_mins[0] > 0.0f) ? cfg->center_split_mins[0] : 140.0f;
    float min1 = (cfg != NULL && cfg->center_split_mins[1] > 0.0f) ? cfg->center_split_mins[1] : 140.0f;
    float w0 = (cfg != NULL && cfg->center_split_sizes[0] > 0.0f) ? cfg->center_split_sizes[0] : 540.0f;
    float w1 = (cfg != NULL && cfg->center_split_sizes[1] > 0.0f) ? cfg->center_split_sizes[1] : 430.0f;
    if (avail_h < 2.0f) avail_h = 2.0f;

    float h0 = 0.0f;
    float h1 = 0.0f;
    if (avail_h <= min0 + min1) {
        h0 = floorf(avail_h * (min0 / (min0 + min1)) + 0.5f);
        if (h0 < 1.0f) h0 = 1.0f;
        if (h0 > avail_h - 1.0f) h0 = avail_h - 1.0f;
        h1 = avail_h - h0;
    } else {
        float sum_w = w0 + w1;
        h0 = floorf(avail_h * (w0 / sum_w) + 0.5f);
        if (h0 < min0) h0 = min0;
        if (h0 > avail_h - min1) h0 = avail_h - min1;
        h1 = avail_h - h0;
    }
    if (out_alb_h != NULL) *out_alb_h = h0;
    if (out_trk_h != NULL) *out_trk_h = h1;
}

void mzt_compute_right_split_heights(const mzt_layout_config *cfg, float avail_h, float out_h[3]) {
    out_h[0] = 0.0f;
    out_h[1] = 0.0f;
    out_h[2] = 0.0f;
    if (cfg == NULL) return;
    if (avail_h < 1.0f) avail_h = 1.0f;

    bool vis[3] = {
        cfg->show_right_queue,
        cfg->show_right_track_info,
        cfg->show_right_album_art,
    };
    float mins[3] = {
        cfg->right_split_mins[0] > 0.0f ? cfg->right_split_mins[0] : 60.0f,
        cfg->right_split_mins[1] > 0.0f ? cfg->right_split_mins[1] : 48.0f,
        cfg->right_split_mins[2] > 0.0f ? cfg->right_split_mins[2] : 120.0f,
    };
    float weights[3] = {
        cfg->right_split_sizes[0] > 0.0f ? cfg->right_split_sizes[0] : 519.0f,
        cfg->right_split_sizes[1] > 0.0f ? cfg->right_split_sizes[1] : 152.0f,
        cfg->right_split_sizes[2] > 0.0f ? cfg->right_split_sizes[2] : 286.0f,
    };

    int nvis = 0;
    int last_vis = -1;
    float sum_min = 0.0f;
    float sum_w = 0.0f;
    for (int i = 0; i < 3; ++i) {
        if (!vis[i]) continue;
        nvis++;
        last_vis = i;
        sum_min += mins[i];
        sum_w += weights[i];
    }
    if (nvis == 0) return;
    if (nvis == 1) {
        out_h[last_vis] = avail_h;
        return;
    }

    if (avail_h <= sum_min) {
        float used = 0.0f;
        for (int i = 0; i < 3; ++i) {
            if (!vis[i]) continue;
            if (i == last_vis) {
                out_h[i] = avail_h - used;
            } else {
                out_h[i] = floorf(avail_h * (mins[i] / sum_min) + 0.5f);
                if (out_h[i] < 1.0f) out_h[i] = 1.0f;
                used += out_h[i];
            }
        }
        return;
    }

    float used = 0.0f;
    for (int i = 0; i < 3; ++i) {
        if (!vis[i]) continue;
        float h = floorf(avail_h * (weights[i] / sum_w) + 0.5f);
        if (h < mins[i]) h = mins[i];
        out_h[i] = h;
        used += h;
    }

    float diff = avail_h - used;
    if (diff < 0.0f) {
        float excess = -diff;
        for (int pass = 0; pass < 3 && excess > 0.5f; ++pass) {
            float slack_sum = 0.0f;
            for (int i = 0; i < 3; ++i) {
                if (vis[i] && out_h[i] > mins[i]) slack_sum += (out_h[i] - mins[i]);
            }
            if (slack_sum <= 0.5f) break;
            for (int i = 0; i < 3 && excess > 0.5f; ++i) {
                if (!vis[i] || out_h[i] <= mins[i]) continue;
                float slack = out_h[i] - mins[i];
                float take = floorf(excess * (slack / slack_sum) + 0.5f);
                if (take < 1.0f) take = 1.0f;
                if (take > slack) take = slack;
                if (take > excess) take = excess;
                out_h[i] -= take;
                excess -= take;
            }
        }
    } else if (diff > 0.0f) {
        out_h[last_vis] += diff;
    }
}

void mzt_presolve_shell_metrics(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh, mzt_shell_metrics *m) {
    const bool show_status = mzt_ipc_has_active_job(ipc);
    const bool live_playlists = (ipc != NULL && ipc->conn == MZT_CONN_CONNECTED && ipc->protocol_version >= 2);
    const bool ext_in_detail = (ipc != NULL && ipc->ext_in_detail);
    const bool tuner_visible = (ui->view == MZT_VIEW_QUEUE && ipc != NULL &&
                                ipc->radio_tuner_active && !ipc->radio_tuner_dismissed);
    const bool files_hints = (ui->view == MZT_VIEW_FILES && ui->kb.explorer_show_hints);

    const float cur_menu_h = mzt_ui_menu_height(ui);
    const float cur_nav_h = mzt_ui_nav_height(ui);
    const float cur_pb_h = mzt_ui_player_height(ui);
    const float cur_small_px = mzt_style_info_for(ui, STYLE_SMALL).size;

    const mzt_presolve_cache *pc = &ui->presolve_cache;
    const bool files_note = mzt_files_has_note(ui);
    if (!ui->psb_open && !tuner_visible && !files_hints && !files_note &&
        pc->valid &&
        pc->skin_rev == ui->skin_rev &&
        pc->menu_h == cur_menu_h &&
        pc->nav_h == cur_nav_h &&
        pc->pb_h == cur_pb_h &&
        pc->small_px == cur_small_px &&
        pc->vw == vw && pc->vh == vh &&
        pc->view == ui->view &&
        pc->sheet == ui->active_sheet &&
        pc->has_active_job == show_status &&
        pc->live_playlists == live_playlists &&
        pc->queue_synced_banner == ui->queue_synced_banner &&
        pc->library_music_explorer == ui->library_music_explorer &&
        pc->history_subtab == ui->history_subtab &&
        pc->ext_in_detail == ext_in_detail &&
        memcmp(&pc->layout, &ui->layout, sizeof(ui->layout)) == 0) {
        *m = pc->metrics;
        return;
    }

    m->artist_list_h = 400.0f;
    ui->gishur_scroll_cache.valid = false;
    m->album_w = 560.0f;
    m->album_h = 280.0f;
    m->table_w = 640.0f;
    m->table_h = 300.0f;
    m->rs_queue_h = 240.0f;

    const mzt_layout_config *cfg = &ui->layout;
    float menu_h = mzt_ui_menu_height(ui);
    float nav_h = mzt_ui_nav_height(ui);
    float pb_h = mzt_ui_player_height(ui);
    float body_h = vh
                 - (cfg->show_menu_bar ? menu_h : 0.0f)
                 - pb_h
                 - (cfg->show_nav_bar ? nav_h : 0.0f)
                 - (show_status ? 24.0f : 0.0f);
    if (body_h < 120.0f) body_h = 120.0f;
    gishur_solve_config scfg = {
        .viewport_width = vw,
        .viewport_height = vh,
        .env_rev = gishur_rev_make(ui->env_rev),
        .mode_flags = GISHUR_MODE_CORE | GISHUR_MODE_TRACKS | GISHUR_MODE_SLIVER,
        .text_host = {.measure = mzt_gishur_umber_measure, .user_data = ui},
    };
    if (gishur_frame_begin(ui->gctx, &scfg) != GISHUR_OK) return;

    gishur_decl root = gishur_decl_default(gishur_id_make(ID_ROOT), gishur_node_idx_invalid());
    root.axis = GISHUR_AXIS_VERTICAL;
    root.cross_align = GISHUR_ALIGN_STRETCH;
    root.width = gishur_size_fixed(vw);
    root.height = gishur_size_fixed(vh);
    gishur_node_idx n_root = mzt_push_node(ui->gctx, &root);

    if (cfg->show_menu_bar) {
        gishur_decl mb = gishur_decl_default(gishur_id_make(ID_MENU_STRIP), n_root);
        mb.width = gishur_size_grow(0.0f, 0.0f);
        mb.height = gishur_size_fixed(menu_h);
        mzt_push_node(ui->gctx, &mb);
    }
    if (!cfg->player_bar_bottom) {
        gishur_decl pb = gishur_decl_default(gishur_id_make(ID_PLAYER_BAR), n_root);
        pb.width = gishur_size_grow(0.0f, 0.0f);
        pb.height = gishur_size_fixed(pb_h);
        mzt_push_node(ui->gctx, &pb);
    }
    if (cfg->show_nav_bar) {
        gishur_decl nb = gishur_decl_default(gishur_id_make(ID_NAV_BAR), n_root);
        nb.width = gishur_size_grow(0.0f, 0.0f);
        nb.height = gishur_size_fixed(nav_h);
        mzt_push_node(ui->gctx, &nb);
    }

    gishur_decl body = gishur_decl_default(gishur_id_make(ID_BODY), n_root);
    body.axis = GISHUR_AXIS_HORIZONTAL;
    body.cross_align = GISHUR_ALIGN_STRETCH;
    body.width = gishur_size_grow(0.0f, 0.0f);
    body.height = gishur_size_grow(0.0f, 0.0f);
    gishur_node_idx n_body = mzt_push_node(ui->gctx, &body);

    if (ui->view == MZT_VIEW_LIBRARY && cfg->show_artist_sidebar) {
        gishur_decl as = gishur_decl_default(gishur_id_make(ID_ARTIST_SIDEBAR), n_body);
        as.axis = GISHUR_AXIS_VERTICAL;
        as.cross_align = GISHUR_ALIGN_STRETCH;
        as.width = gishur_size_fixed(cfg->artist_sidebar_width);
        as.height = gishur_size_grow(0.0f, 0.0f);
        gishur_node_idx n_as = mzt_push_node(ui->gctx, &as);

        gishur_decl asv = gishur_decl_default(gishur_id_make(ID_AS_VIEWPORT), n_as);
        asv.width = gishur_size_grow(0.0f, 0.0f);
        asv.height = gishur_size_grow(0.0f, 0.0f);
        mzt_push_node(ui->gctx, &asv);
        if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_ARTISTS) {
            gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_as);
            psb.width = gishur_size_grow(0.0f, 0.0f);
            psb.height = gishur_size_fixed(28.0f);
            mzt_push_node(ui->gctx, &psb);
        }
    } else if (ui->view == MZT_VIEW_PLAYLISTS) {
        float pl_w = (float)(cfg->playlists_split_sizes[0] >= 180 ? cfg->playlists_split_sizes[0] : 269);
        if (pl_w > vw - 360.0f) pl_w = vw - 360.0f;
        if (pl_w < 180.0f) pl_w = 180.0f;
        gishur_decl ss = gishur_decl_default(gishur_id_make(ID_SEC_SIDEBAR), n_body);
        ss.width = gishur_size_fixed(pl_w);
        ss.height = gishur_size_grow(0.0f, 0.0f);
        mzt_push_node(ui->gctx, &ss);
    }

    gishur_decl cp = gishur_decl_default(gishur_id_make(ID_CENTER_PANE), n_body);
    cp.axis = GISHUR_AXIS_VERTICAL;
    cp.cross_align = GISHUR_ALIGN_STRETCH;
    cp.width = gishur_size_grow(200.0f, 0.0f);
    cp.height = gishur_size_grow(0.0f, 0.0f);
    gishur_node_idx n_cp = mzt_push_node(ui->gctx, &cp);

    if (ui->view == MZT_VIEW_LIBRARY) {
        if (ui->library_music_explorer) {
            gishur_decl ap = gishur_decl_default(gishur_id_make(ID_ALBUM_PANE), n_cp);
            ap.axis = GISHUR_AXIS_VERTICAL;
            ap.cross_align = GISHUR_ALIGN_STRETCH;
            ap.width = gishur_size_grow(0.0f, 0.0f);
            ap.height = gishur_size_grow(120.0f, 0.0f);
            gishur_node_idx n_ap = mzt_push_node(ui->gctx, &ap);

            gishur_decl ag = gishur_decl_default(gishur_id_make(ID_ALBUM_GRID), n_ap);
            ag.width = gishur_size_grow(0.0f, 0.0f);
            ag.height = gishur_size_grow(0.0f, 0.0f);
            mzt_push_node(ui->gctx, &ag);
            if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_ALBUMS) {
                gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_ap);
                psb.width = gishur_size_grow(0.0f, 0.0f);
                psb.height = gishur_size_fixed(28.0f);
                mzt_push_node(ui->gctx, &psb);
            }
        } else {
            float h_alb = 0.0f;
            float h_trk = body_h;
            if (cfg->show_album_grid) {
                mzt_compute_center_split_heights(cfg, body_h, &h_alb, &h_trk);
                gishur_decl ap = gishur_decl_default(gishur_id_make(ID_ALBUM_PANE), n_cp);
                ap.axis = GISHUR_AXIS_VERTICAL;
                ap.cross_align = GISHUR_ALIGN_STRETCH;
                ap.width = gishur_size_grow(0.0f, 0.0f);
                ap.height = gishur_size_fixed(h_alb);
                gishur_node_idx n_ap = mzt_push_node(ui->gctx, &ap);

                gishur_decl ag = gishur_decl_default(gishur_id_make(ID_ALBUM_GRID), n_ap);
                ag.width = gishur_size_grow(0.0f, 0.0f);
                ag.height = gishur_size_grow(0.0f, 0.0f);
                mzt_push_node(ui->gctx, &ag);
                if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_ALBUMS) {
                    gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_ap);
                    psb.width = gishur_size_grow(0.0f, 0.0f);
                    psb.height = gishur_size_fixed(28.0f);
                    mzt_push_node(ui->gctx, &psb);
                }
            }
            gishur_decl tp = gishur_decl_default(gishur_id_make(ID_TABLE_PANE), n_cp);
            tp.axis = GISHUR_AXIS_VERTICAL;
            tp.cross_align = GISHUR_ALIGN_STRETCH;
            tp.width = gishur_size_grow(0.0f, 0.0f);
            tp.height = cfg->show_album_grid ? gishur_size_fixed(h_trk) : gishur_size_grow(0.0f, 0.0f);
            gishur_node_idx n_tp = mzt_push_node(ui->gctx, &tp);

            gishur_decl th = gishur_decl_default(gishur_id_make(ID_TABLE_HEADER), n_tp);
            th.width = gishur_size_grow(0.0f, 0.0f);
            th.height = gishur_size_fixed(22.0f);
            mzt_push_node(ui->gctx, &th);

            gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_tp);
            lvp.width = gishur_size_grow(0.0f, 0.0f);
            lvp.height = gishur_size_grow(0.0f, 0.0f);
            mzt_push_node(ui->gctx, &lvp);
            if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_TRACKS) {
                gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_tp);
                psb.width = gishur_size_grow(0.0f, 0.0f);
                psb.height = gishur_size_fixed(28.0f);
                mzt_push_node(ui->gctx, &psb);
            }
        }
    } else if (ui->view == MZT_VIEW_SEARCH) {
        gishur_decl tb = gishur_decl_default(gishur_id_make(ID_VIEW_TOOLBAR), n_cp);
        tb.width = gishur_size_grow(0.0f, 0.0f);
        tb.height = gishur_size_fixed(40.0f);
        mzt_push_node(ui->gctx, &tb);

        gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_cp);
        lvp.width = gishur_size_grow(0.0f, 0.0f);
        lvp.height = gishur_size_grow(0.0f, 0.0f);
        mzt_push_node(ui->gctx, &lvp);
    } else if (ui->view == MZT_VIEW_HISTORY) {
        gishur_decl st = gishur_decl_default(gishur_id_make(ID_HIST_SUBTABS), n_cp);
        st.width = gishur_size_grow(0.0f, 0.0f);
        st.height = gishur_size_fixed(32.0f);
        mzt_push_node(ui->gctx, &st);

        if (ui->history_subtab == 0) {
            gishur_decl tb = gishur_decl_default(gishur_id_make(ID_VIEW_TOOLBAR), n_cp);
            tb.width = gishur_size_grow(0.0f, 0.0f);
            tb.height = gishur_size_fixed(36.0f);
            mzt_push_node(ui->gctx, &tb);

            gishur_decl th = gishur_decl_default(gishur_id_make(ID_TABLE_HEADER), n_cp);
            th.width = gishur_size_grow(0.0f, 0.0f);
            th.height = gishur_size_fixed(22.0f);
            mzt_push_node(ui->gctx, &th);
        }

        gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_cp);
        lvp.width = gishur_size_grow(0.0f, 0.0f);
        lvp.height = gishur_size_grow(0.0f, 0.0f);
        mzt_push_node(ui->gctx, &lvp);

        gishur_decl hf = gishur_decl_default(gishur_id_make(ID_HIST_FOOTER), n_cp);
        hf.width = gishur_size_grow(0.0f, 0.0f);
        hf.height = gishur_size_fixed(40.0f);
        mzt_push_node(ui->gctx, &hf);
    } else if (ui->view == MZT_VIEW_EXTENSIONS) {
        gishur_decl sh = gishur_decl_default(gishur_id_make(ID_EXT_SUBHDR), n_cp);
        sh.width = gishur_size_grow(0.0f, 0.0f);
        sh.height = gishur_size_fixed(40.0f);
        mzt_push_node(ui->gctx, &sh);

        gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_cp);
        lvp.width = gishur_size_grow(0.0f, 0.0f);
        lvp.height = gishur_size_grow(0.0f, 0.0f);
        mzt_push_node(ui->gctx, &lvp);
    } else {
        bool show_tb = (ui->view == MZT_VIEW_FILES) ||
                       (ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0]) ||
                       (ui->view == MZT_VIEW_DIAGNOSTICS) ||
                       (ui->view == MZT_VIEW_QUEUE && ui->queue_synced_banner);
        if (show_tb) {
            gishur_decl tb = gishur_decl_default(gishur_id_make(ID_VIEW_TOOLBAR), n_cp);
            tb.width = gishur_size_grow(0.0f, 0.0f);
            tb.height = gishur_size_fixed(ui->view == MZT_VIEW_PLAYLISTS ? 62.0f : 34.0f);
            mzt_push_node(ui->gctx, &tb);
        }
        if (tuner_visible) {
            gishur_decl rt = gishur_decl_default(gishur_id_make(ID_QUEUE_RADIO_TUNER), n_cp);
            rt.width = gishur_size_grow(0.0f, 0.0f);
            rt.height = gishur_size_fixed(32.0f);
            mzt_push_node(ui->gctx, &rt);
        }
        if (files_note) {
            gishur_decl fn = gishur_decl_default(gishur_id_make(ID_FILES_NOTE), n_cp);
            fn.width = gishur_size_grow(0.0f, 0.0f);
            fn.height = gishur_size_fixed((float)MZT_FILES_NOTE_H);
            mzt_push_node(ui->gctx, &fn);
        }
        gishur_decl th = gishur_decl_default(gishur_id_make(ID_TABLE_HEADER), n_cp);
        th.width = gishur_size_grow(0.0f, 0.0f);
        th.height = gishur_size_fixed(22.0f);
        mzt_push_node(ui->gctx, &th);

        gishur_decl lvp = gishur_decl_default(gishur_id_make(ID_LIST_VIEWPORT), n_cp);
        lvp.width = gishur_size_grow(0.0f, 0.0f);
        lvp.height = gishur_size_grow(0.0f, 0.0f);
        mzt_push_node(ui->gctx, &lvp);

        if (ui->psb_open &&
            ((ui->view == MZT_VIEW_QUEUE && ui->psb_target == MZT_PSB_QUEUE) ||
             (ui->view == MZT_VIEW_PLAYLISTS && ui->psb_target == MZT_PSB_PLAYLISTS) ||
             (ui->view == MZT_VIEW_FILES && ui->psb_target == MZT_PSB_FILES))) {
            gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_cp);
            psb.width = gishur_size_grow(0.0f, 0.0f);
            psb.height = gishur_size_fixed(28.0f);
            mzt_push_node(ui->gctx, &psb);
        }

        if (files_hints) {
            gishur_decl fh = gishur_decl_default(gishur_id_make(ID_FILES_HINT_BAR), n_cp);
            fh.width = gishur_size_grow(0.0f, 0.0f);
            fh.height = gishur_size_fixed(24.0f);
            mzt_push_node(ui->gctx, &fh);
        }

    }

    if (mzt_right_sidebar_active(cfg, ui->view)) {
        gishur_decl rs = gishur_decl_default(gishur_id_make(ID_RIGHT_SIDEBAR), n_body);
        rs.axis = GISHUR_AXIS_VERTICAL;
        rs.cross_align = GISHUR_ALIGN_STRETCH;
        rs.width = gishur_size_fixed(cfg->right_sidebar_width);
        rs.height = gishur_size_grow(0.0f, 0.0f);
        gishur_node_idx n_rs = mzt_push_node(ui->gctx, &rs);

        float rh[3] = {0.0f, 0.0f, 0.0f};
        mzt_compute_right_split_heights(cfg, body_h, rh);

        if (cfg->show_right_queue) {
            gishur_decl rq = gishur_decl_default(gishur_id_make(ID_RS_QUEUE_PANE), n_rs);
            rq.axis = GISHUR_AXIS_VERTICAL;
            rq.cross_align = GISHUR_ALIGN_STRETCH;
            rq.width = gishur_size_grow(0.0f, 0.0f);
            rq.height = gishur_size_fixed(rh[0]);
            gishur_node_idx n_rq = mzt_push_node(ui->gctx, &rq);

            gishur_decl rqh = gishur_decl_default(gishur_id_make(ID_RS_QUEUE_HDR), n_rq);
            rqh.width = gishur_size_grow(0.0f, 0.0f);
            rqh.height = gishur_size_fixed(22.0f);
            mzt_push_node(ui->gctx, &rqh);

            gishur_decl rql = gishur_decl_default(gishur_id_make(ID_RS_QUEUE_LIST), n_rq);
            rql.width = gishur_size_grow(0.0f, 0.0f);
            rql.height = gishur_size_grow(0.0f, 0.0f);
            mzt_push_node(ui->gctx, &rql);
            if (ui->psb_open && ui->psb_target == MZT_PSB_LIB_QUEUE) {
                gishur_decl psb = gishur_decl_default(gishur_id_make(ID_PANEL_SEARCH_BAR), n_rq);
                psb.width = gishur_size_grow(0.0f, 0.0f);
                psb.height = gishur_size_fixed(26.0f);
                mzt_push_node(ui->gctx, &psb);
            }
        }
        if (cfg->show_right_track_info) {
            gishur_decl ri = gishur_decl_default(gishur_id_make(ID_RS_INFO_PANE), n_rs);
            ri.width = gishur_size_grow(0.0f, 0.0f);
            ri.height = gishur_size_fixed(rh[1]);
            mzt_push_node(ui->gctx, &ri);
        }
        if (cfg->show_right_album_art) {
            gishur_decl ra = gishur_decl_default(gishur_id_make(ID_RS_ART_PANE), n_rs);
            ra.width = gishur_size_grow(0.0f, 0.0f);
            ra.height = gishur_size_fixed(rh[2]);
            mzt_push_node(ui->gctx, &ra);
        }
    }

    if (cfg->player_bar_bottom) {
        gishur_decl pb = gishur_decl_default(gishur_id_make(ID_PLAYER_BAR), n_root);
        pb.width = gishur_size_grow(0.0f, 0.0f);
        pb.height = gishur_size_fixed(pb_h);
        mzt_push_node(ui->gctx, &pb);
    }
    if (show_status) {
        gishur_decl sb = gishur_decl_default(gishur_id_make(ID_STATUS_BAR), n_root);
        sb.width = gishur_size_grow(0.0f, 0.0f);
        sb.height = gishur_size_fixed(24.0f);
        mzt_push_node(ui->gctx, &sb);
    }

    gishur_frame tmp = {0};
    if (gishur_frame_commit(ui->gctx, &tmp) == GISHUR_OK) {
        gishur_box b = {0};
        if (mzt_find_box(&tmp, ID_AS_VIEWPORT, &b) && b.height > 20.0f) m->artist_list_h = b.height;
        if (mzt_find_box(&tmp, ID_ALBUM_GRID, &b)) {
            if (b.width > 100.0f) m->album_w = b.width;
            if (b.height > 60.0f) m->album_h = b.height;
        } else if (mzt_find_box(&tmp, ID_ALBUM_PANE, &b)) {
            if (b.width > 100.0f) m->album_w = b.width;
            if (b.height > 60.0f) m->album_h = b.height;
        }
        if (mzt_find_box(&tmp, ID_LIST_VIEWPORT, &b)) {
            if (b.width > 120.0f) m->table_w = b.width;
            m->table_h = fmaxf(0.0f, b.height);
        }
        if (mzt_find_box(&tmp, ID_RS_QUEUE_LIST, &b)) {
            m->rs_queue_h = fmaxf(0.0f, b.height);
        }
        ui->presolve_cache.valid = !ui->psb_open && !tuner_visible && !files_hints && !files_note;
        ui->presolve_cache.skin_rev = ui->skin_rev;
        ui->presolve_cache.menu_h = cur_menu_h;
        ui->presolve_cache.nav_h = cur_nav_h;
        ui->presolve_cache.pb_h = cur_pb_h;
        ui->presolve_cache.small_px = cur_small_px;
        ui->presolve_cache.vw = vw;
        ui->presolve_cache.vh = vh;
        ui->presolve_cache.view = ui->view;
        ui->presolve_cache.sheet = ui->active_sheet;
        ui->presolve_cache.has_active_job = show_status;
        ui->presolve_cache.live_playlists = live_playlists;
        ui->presolve_cache.queue_synced_banner = ui->queue_synced_banner;
        ui->presolve_cache.library_music_explorer = ui->library_music_explorer;
        ui->presolve_cache.history_subtab = ui->history_subtab;
        ui->presolve_cache.ext_in_detail = ext_in_detail;
        ui->presolve_cache.layout = ui->layout;
        ui->presolve_cache.metrics = *m;
    }
}

mzt_active_track_labels mzt_get_active_track_labels(const mzt_ipc_state *st) {
    if (!mzt_ipc_has_active_track(st)) return (mzt_active_track_labels){"", "", ""};
    const mzt_track *tr = st->active_details.loaded ? &st->active_details.track : NULL;
    return (mzt_active_track_labels){
        st->current_title[0] ? st->current_title : (tr != NULL ? tr->title : ""),
        st->current_artist[0] ? st->current_artist : (tr != NULL ? tr->artist : ""),
        st->current_album[0] ? st->current_album : (tr != NULL ? tr->album : ""),
    };
}

const mzt_cat_track *mzt_resolve_active_track_cached(mzt_ui *ui, const mzt_ipc_state *ipc) {
    if (ui == NULL) return NULL;
    const char *cpath = (ipc != NULL) ? ipc->current_path : "";
    const char *ctitle = (ipc != NULL) ? ipc->current_title : "";
    if (ui->active_tr_cache_valid &&
        ui->active_tr_cache_cat_gen == ui->catalog_build_gen &&
        strcmp(ui->active_tr_cache_path, cpath) == 0 &&
        strcmp(ui->active_tr_cache_title, ctitle) == 0) {
        int idx = ui->active_tr_cache_index;
        if (idx >= 0 && idx < ui->catalog.track_count) {
            return &ui->catalog.tracks[idx];
        }
        if (ui->selected_row >= 0 && ui->selected_row < ui->catalog.track_count) {
            return &ui->catalog.tracks[ui->selected_row];
        }
        if (ui->catalog.track_count > 2) return &ui->catalog.tracks[2];
        if (ui->catalog.track_count > 0) return &ui->catalog.tracks[0];
        return NULL;
    }
    int found = -1;
    if (cpath[0] != '\0') {
        for (int i = 0; i < ui->catalog.track_count; ++i) {
            if (strcmp(ui->catalog.tracks[i].path, cpath) == 0) {
                found = i;
                break;
            }
        }
    }
    if (found < 0 && ctitle[0] != '\0') {
        for (int i = 0; i < ui->catalog.track_count; ++i) {
            if (strcmp(ui->catalog.tracks[i].title, ctitle) == 0) {
                found = i;
                break;
            }
        }
    }
    ui->active_tr_cache_valid = true;
    ui->active_tr_cache_cat_gen = ui->catalog_build_gen;
    cat_copy(ui->active_tr_cache_path, sizeof(ui->active_tr_cache_path), cpath);
    cat_copy(ui->active_tr_cache_title, sizeof(ui->active_tr_cache_title), ctitle);
    ui->active_tr_cache_index = found;
    if (found >= 0) return &ui->catalog.tracks[found];
    if (ui->selected_row >= 0 && ui->selected_row < ui->catalog.track_count) {
        return &ui->catalog.tracks[ui->selected_row];
    }
    if (ui->catalog.track_count > 2) return &ui->catalog.tracks[2];
    if (ui->catalog.track_count > 0) return &ui->catalog.tracks[0];
    return NULL;
}

const mzt_cat_track *mzt_resolve_active_track(const mzt_ui *ui, const mzt_ipc_state *ipc) {
    if (ipc != NULL && ipc->current_path[0] != '\0') {
        for (int i = 0; i < ui->catalog.track_count; ++i) {
            if (strcmp(ui->catalog.tracks[i].path, ipc->current_path) == 0) {
                return &ui->catalog.tracks[i];
            }
        }
    }
    if (ipc != NULL && ipc->current_title[0] != '\0') {
        for (int i = 0; i < ui->catalog.track_count; ++i) {
            if (strcmp(ui->catalog.tracks[i].title, ipc->current_title) == 0) {
                return &ui->catalog.tracks[i];
            }
        }
    }
    if (ui->selected_row >= 0 && ui->selected_row < ui->catalog.track_count) {
        return &ui->catalog.tracks[ui->selected_row];
    }
    if (ui->catalog.track_count > 2) return &ui->catalog.tracks[2];
    if (ui->catalog.track_count > 0) return &ui->catalog.tracks[0];
    return NULL;
}

/* ==================== Shared Pointer Precision & Inspector Naming ==================== */

bool mzt_ui_hit_test_node(const mzt_ui *ui, float px, float py,
                          uint64_t *out_id, gishur_rect *out_rect) {
    if (ui == NULL) return false;
    float sx = ui_sx(ui);
    float sy = ui_sy(ui);
    gishur_hit_config hcfg = mzt_ui_hit_config_for(ui);
    gishur_hit_result hr = {0};
    float dpx = 0.0f, dpy = 0.0f;
    umber_logical_to_pixel(px, py, sx, sy, &dpx, &dpy);

    if (ui->active_sheet != MZT_SHEET_NONE && ui->has_sheet_gframe &&
        gishur_ctx_hit_test(ui->sheet_gctx, dpx, dpy, &hcfg, &hr)) {
        if (out_id != NULL) *out_id = hr.id.value;
        if (out_rect != NULL) {
            out_rect->x = hr.visible_rect.x / sx;
            out_rect->y = hr.visible_rect.y / sy;
            out_rect->width = hr.visible_rect.width / sx;
            out_rect->height = hr.visible_rect.height / sy;
        }
        return true;
    }
    if (ui->active_sheet != MZT_SHEET_NONE) return false;
    if (ui->view == MZT_VIEW_LIBRARY && ui->library_music_explorer) {
        for (int i = 0; i < ui->vis_drawer_row_count; ++i) {
            gishur_rect r = ui->vis_drawer_rows[i].hit_rect;
            if (px < r.x || px >= r.x + r.width || py < r.y || py >= r.y + r.height) continue;
            if (out_id != NULL) *out_id = ID_EXPLORER_ROW_BASE + (uint64_t)i;
            if (out_rect != NULL) *out_rect = r;
            return true;
        }
    }
    if (ui->has_gframe && gishur_ctx_hit_test(ui->gctx, dpx, dpy, &hcfg, &hr)) {
        if (out_id != NULL) *out_id = hr.id.value;
        if (out_rect != NULL) {
            out_rect->x = hr.visible_rect.x / sx;
            out_rect->y = hr.visible_rect.y / sy;
            out_rect->width = hr.visible_rect.width / sx;
            out_rect->height = hr.visible_rect.height / sy;
        }
        return true;
    }
    return false;
}

bool mzt_player_control_box(const mzt_ui *ui, const mzt_ipc_state *st, uint64_t id, gishur_box *box) {
    if (!ui->has_gframe || !st || (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO)) return false;
    bool active = mzt_ipc_has_active_track(st);
    switch (id) {
    case ID_BTN_PREV: case ID_BTN_PLAY: case ID_BTN_NEXT:
        if (!active && st->queue_total <= 0 && !st->queue_count) return false;
        break;
    case ID_SEEK_TRACK:
        if (!active || !isfinite(st->duration_sec) || st->duration_sec <= 0 ||
            st->duration_sec >= (double)INT64_MAX / 1000.0) return false;
        break;
    case ID_PB_FAV_BTN: case ID_PB_DISLIKE_BTN:
        if (!active || !mzt_ui_is_personal_provider_active(st)) return false;
        if (id == ID_PB_DISLIKE_BTN && ui->track_preference >= 0) return false;
        break;
    case ID_BTN_VOL_ICON:
        if (!mzt_ui_shows_player_volume(st)) return false;
        break;
    case ID_PB_STOP_AFTER:
        if (!st->stop_after_active) return false;
        break;
    case ID_BTN_RADIO_IND:
        if (!st->radio_active && ui->shuffle_select.selected_index != 3U) return false;
        break;
    case ID_BTN_AUTOPLAY:
        if (!ui->autoplay_enabled) return false;
        break;
    default: break;
    }
    return mzt_find_box_ui(ui, &ui->last_gframe, id, box) &&
           box->width > 1 && box->height > 1 && box->x >= 0 && box->y >= 0 &&
           box->x + box->width <= ui->last_vw && box->y + box->height <= ui->last_vh;
}

bool mzt_ui_find_node_box(const mzt_ui *ui, uint64_t id, gishur_box *out_box) {
    if (ui == NULL || out_box == NULL || id == 0ULL) return false;
    if (ui->active_sheet != MZT_SHEET_NONE && ui->has_sheet_gframe &&
        mzt_find_box(&ui->last_sheet_gframe, id, out_box)) {
        return true;
    }
    if (ui->has_gframe && mzt_find_box_ui(ui, &ui->last_gframe, id, out_box)) {
        return true;
    }
    return false;
}

const gishur_frame *mzt_ui_gishur_frame(const mzt_ui *ui) {
    if (ui == NULL) return NULL;
    if (ui->active_sheet != MZT_SHEET_NONE && ui->has_sheet_gframe) {
        return &ui->last_sheet_gframe;
    }
    return ui->has_gframe ? &ui->last_gframe : NULL;
}

int mzt_ui_node_ancestry(const mzt_ui *ui, uint64_t node_id, uint64_t *out_ids, int max_ids) {
    if (ui == NULL || out_ids == NULL || max_ids <= 0 || node_id == 0ULL) return 0;
    const gishur_frame *gf = mzt_ui_gishur_frame(ui);
    if (gf == NULL || gf->boxes == NULL || gf->ids == NULL || gf->node_count == 0U) return 0;

    int target_idx = -1;
    for (uint32_t i = 0U; i < gf->node_count; ++i) {
        if (gf->ids[i].value == node_id) {
            target_idx = (int)i;
            break;
        }
    }
    if (target_idx < 0) return 0;

    /* Walk preceding enclosing boxes in pre-order gishur frame from root down to target. */
    uint64_t rev[32];
    int nrev = 0;
    int cur = target_idx;
    while (cur >= 0 && nrev < 32) {
        rev[nrev++] = gf->ids[cur].value;
        const gishur_box *cb = &gf->boxes[cur];
        int parent = -1;
        float best_area = 1e30f;
        for (int j = cur - 1; j >= 0; --j) {
            const gishur_box *pb = &gf->boxes[j];
            if (pb->width <= 0.0f || pb->height <= 0.0f) continue;
            if (pb->x <= cb->x + 0.5f && pb->y <= cb->y + 0.5f &&
                pb->x + pb->width >= cb->x + cb->width - 0.5f &&
                pb->y + pb->height >= cb->y + cb->height - 0.5f) {
                float area = pb->width * pb->height;
                if (area <= best_area) {
                    best_area = area;
                    parent = j;
                }
            }
        }
        cur = parent;
    }

    int out_n = nrev < max_ids ? nrev : max_ids;
    /* Keep root .. target (if more than max_ids, keep tail including target). */
    int skip = nrev - out_n;
    for (int i = 0; i < out_n; ++i) {
        out_ids[i] = rev[nrev - 1 - skip - i];
    }
    return out_n;
}

size_t mzt_ui_node_label(uint64_t id, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return 0U;
    const char *s = NULL;
    if (id >= ID_MENU_ITEM_BASE && id < ID_MENU_ITEM_BASE + 10U) {
        return (size_t)snprintf(out, cap, "menu.%s", MZT_MENU_ITEMS[id - ID_MENU_ITEM_BASE]);
    }
    if (id >= ID_NAV_TAB_BASE && id < ID_NAV_TAB_BASE + MZT_NAV_TAB_COUNT) {
        return (size_t)snprintf(out, cap, "nav.%s", mzt_view_name((mzt_view)(id - ID_NAV_TAB_BASE)));
    }
    if (id >= ID_AS_ROW_BASE && id < ID_AS_ROW_BASE + 2000U) {
        return (size_t)snprintf(out, cap, "artist.row[%llu]", (unsigned long long)(id - ID_AS_ROW_BASE));
    }
    if (id >= ID_ALBUM_TILE_BASE && id < ID_ALBUM_TILE_BASE + 2000U) {
        return (size_t)snprintf(out, cap, "album.tile[%llu]", (unsigned long long)(id - ID_ALBUM_TILE_BASE));
    }
    if (id >= ID_TH_BASE && id < ID_TH_BASE + 10U) {
        return (size_t)snprintf(out, cap, "table.col[%llu]", (unsigned long long)(id - ID_TH_BASE));
    }
    if (id >= ID_RS_QUEUE_ROW_BASE && id < ID_RS_QUEUE_ROW_BASE + 2000U) {
        return (size_t)snprintf(out, cap, "right.queue[%llu]", (unsigned long long)(id - ID_RS_QUEUE_ROW_BASE));
    }
    if (id >= ID_PL_SB_ROW_BASE && id < ID_PL_SB_ROW_BASE + 2000U) {
        return (size_t)snprintf(out, cap, "playlists.sidebar[%llu]", (unsigned long long)(id - ID_PL_SB_ROW_BASE));
    }
    if (id >= ID_SCROB_ROW_BASE && id < ID_SCROB_ROW_BASE + 2000U) {
        return (size_t)snprintf(out, cap, "scrobblers.row[%llu]", (unsigned long long)((id - ID_SCROB_ROW_BASE) / 10U));
    }
    if (id >= ID_ROW_BASE && id < ID_ROW_BASE + 1000ULL * 16ULL) {
        uint64_t off = id - ID_ROW_BASE;
        uint64_t slot = off / 16ULL;
        uint64_t col = off % 16ULL;
        if (col == 0ULL) return (size_t)snprintf(out, cap, "table.row[%llu]", (unsigned long long)slot);
        return (size_t)snprintf(out, cap, "table.cell[%llu,%llu]",
                                (unsigned long long)slot, (unsigned long long)(col - 1ULL));
    }
    switch (id) {
    case ID_ROOT:            s = "root"; break;
    case ID_MENU_STRIP:      s = "menu.bar"; break;
    case ID_PLAYER_BAR:      s = "player.bar"; break;
    case ID_PB_MINI_ART:     s = "player.mini_art"; break;
    case ID_BTN_PREV:        s = "player.prev"; break;
    case ID_BTN_PLAY:        s = "player.play"; break;
    case ID_BTN_NEXT:        s = "player.next"; break;
    case ID_PB_TITLE_GRP:    s = "player.meta"; break;
    case ID_PB_RATING_STRIP: s = "player.rating"; break;
    case ID_PB_FAV_BTN:      s = "player.favorite"; break;
    case ID_PB_DISLIKE_BTN:  s = "player.dislike"; break;
    case ID_PB_DETAILS_BTN:  s = "player.details"; break;
    case ID_SEEK_TRACK:      s = "player.seek"; break;
    case ID_BTN_VOL_ICON:    s = "player.volume"; break;
    case ID_BTN_REPEAT:      s = "player.repeat"; break;
    case ID_BTN_SHUFFLE:     s = "player.shuffle"; break;
    case ID_BTN_RADIO_IND:   s = "player.radio"; break;
    case ID_BTN_AUTOPLAY:    s = "player.autoplay"; break;
    case ID_NAV_BAR:         s = "nav.bar"; break;
    case ID_ARTIST_SIDEBAR:  s = "library.artists"; break;
    case ID_ALBUM_PANE:      s = "library.albums"; break;
    case ID_EXPLORER_DRAWER: s = "library.explorer_drawer"; break;
    case ID_TABLE_PANE:      s = "table.pane"; break;
    case ID_TABLE_HEADER:    s = "table.header"; break;
    case ID_LIST_VIEWPORT:   s = "table.viewport"; break;
    case ID_QUEUE_FOOTER:    s = "queue.footer"; break;
    case ID_BTN_LOAD_MORE:   s = "queue.load_more"; break;
    case ID_CHK_AUTOPLAY:    s = "queue.autoplay"; break;
    case ID_RIGHT_SIDEBAR:   s = "right.sidebar"; break;
    case ID_RS_QUEUE_PANE:   s = "right.queue"; break;
    case ID_RS_INFO_PANE:    s = "right.info"; break;
    case ID_RS_ART_BOX:      s = "right.artwork"; break;
    case ID_STATUS_BAR:      s = "status.bar"; break;
    case ID_TOAST_BUBBLE:    s = "toast.bubble"; break;
    case ID_SEEK_PREVIEW_PILL: s = "player.seek_preview"; break;
    case ID_AS_GROUP_BTN:    s = "library.group_by"; break;
    case ID_AS_FILTER_BOX:   s = "library.artist_filter"; break;
    case ID_ALBUM_FILTER_BOX: s = "library.album_filter"; break;
    case ID_ALBUM_SORT_BTN:  s = "library.album_sort"; break;
    case ID_ALBUM_SORT_DIR_BTN: s = "library.album_sort_dir"; break;
    case ID_TRACK_FILTER_BOX: s = "library.track_filter"; break;
    case ID_SEARCH_BOX:      s = "search.input"; break;
    case ID_SEARCH_FUZZY_BTN: s = "search.fuzzy"; break;
    case ID_EXT_SEARCH_BOX:  s = "extensions.search"; break;
    case ID_FILES_ROOT_BTN:  s = "files.toolbar"; break;
    case ID_FILES_SIDE:      s = "files.folders"; break;
    case ID_FILES_CANVAS:    s = "files.canvas"; break;
    case ID_FILES_PREVIEW:   s = "files.preview"; break;
    case ID_PL_SB_VIEWPORT:  s = "playlists.sidebar_viewport"; break;
    case ID_PL_REMOTE_REVIEW: s = "playlists.remote_review"; break;
    case ID_PL_REMOTE_CREATE: s = "playlists.remote_create"; break;
    case ID_OBS_PLAY: s = "playlists.play"; break;
    case ID_OBS_EXPORT: s = "playlists.export_mzt"; break;
    case ID_OBS_OPEN: s = "playlists.open_online"; break;
    case ID_OBS_EDIT: s = "playlists.edit"; break;
    case ID_OBS_OLDER: s = "playlists.older"; break;
    case ID_OBS_NEWER: s = "playlists.newer"; break;
    case ID_OBS_CURRENT: s = "playlists.current"; break;
    case ID_OBS_RECOVER: s = "playlists.recover"; break;
    case ID_AS_CORNER_BTN:   s = "library.artists_corner"; break;
    case ID_ALBUM_CORNER_BTN: s = "library.albums_corner"; break;
    case ID_TRACK_CORNER_BTN: s = "library.tracks_corner"; break;
    case ID_PANEL_SEARCH_BAR: s = "panel.search_bar"; break;
    case ID_PB_STOP_AFTER:   s = "player.stop_after"; break;
    case ID_NAV_EXT_ATTENTION: s = "nav.ext_attention"; break;
    case ID_QUEUE_RADIO_TUNER: s = "queue.radio_tuner"; break;
    case ID_RS_QUEUE_LOAD_MORE: s = "right.queue_load_more"; break;
    case ID_FILES_HINT_BAR:  s = "files.hint_bar"; break;
    case ID_FILES_NOTE:      s = "files.note"; break;
    case ID_SH_ROOT:         s = "sheet.backdrop"; break;
    case ID_SH_CARD:         s = "sheet.card"; break;
    case ID_SH_HDR:          s = "sheet.header"; break;
    case ID_SH_TITLE:        s = "sheet.title"; break;
    case ID_SH_CLOSE:        s = "sheet.close"; break;
    case ID_SH_SUBTITLE:     s = "sheet.subtitle"; break;
    default: return (size_t)snprintf(out, cap, "node#%llu", (unsigned long long)id);
    }
    return (size_t)snprintf(out, cap, "%s", s);
}

enum {
    MZT_PIN_SETTINGS_BASE = 19000000,
    MZT_PIN_DLG_ID_BASE = 20000000,
    MZT_PIN_DLG_ID_STRIDE = 1000000,
    MZT_PIN_DLG_PART_BACKDROP = 0,
    MZT_PIN_DLG_PART_CARD = 1,
    MZT_PIN_DLG_PART_COMBO = 2,
    MZT_PIN_DLG_PART_HIT_BASE = 10,
    MZT_PIN_DLG_PART_HIT_SPAN = 990000,

    MZT_PIN_MODAL_ID_BASE = 60000000,
    MZT_PIN_MODAL_ID_STRIDE = 1000,
    MZT_PIN_MODAL_PART_BACKDROP = 0,
    MZT_PIN_MODAL_PART_CARD = 1,
};

static const char *pin_dialog_slug(mzt_dialog_id id) {
    switch (id) {
    case MZT_DLG_SOURCE_DIRS:         return "source-dirs";
    case MZT_DLG_PLAYBACK_PROFILE:    return "playback-profile";
    case MZT_DLG_TRACK_PROPERTIES:    return "track-properties";
    case MZT_DLG_STOP_AFTER:          return "stop-after";
    case MZT_DLG_ARTWORK_CACHE:       return "artwork-cache";
    case MZT_DLG_RADIO_CUSTOM:        return "radio-custom";
    case MZT_DLG_TASTE_PROFILE:       return "taste-profile";
    case MZT_DLG_RANKING:             return "ranking";
    case MZT_DLG_GENRE_CURATION:      return "genre-curation";
    case MZT_DLG_AUDIO_ANALYSIS:      return "audio-analysis";
    case MZT_DLG_SEMANTIC_SEARCH:     return "semantic-search";
    case MZT_DLG_CHECKPOINT_RESTORE:  return "checkpoint-restore";
    case MZT_DLG_LEGACY_ADOPTION:     return "legacy-adoption";
    case MZT_DLG_LIBRARY_UPGRADE:     return "library-upgrade";
    case MZT_DLG_LINK_ROOTS:          return "link-roots";
    case MZT_DLG_KEYBINDINGS:         return "keybindings";
    case MZT_DLG_PLAYLIST_IMPORT:     return "playlist-import";
    case MZT_DLG_PANEL_ORDER:         return "panel-order";
    case MZT_DLG_COLUMN_OPTIONS:      return "column-options";
    case MZT_DLG_PLAYBACK_RESUME:     return "playback-resume";
    case MZT_DLG_SCROBBLE_CREDS:      return "scrobble-creds";
    case MZT_DLG_TRACK_INFO_CFG:      return "track-info";
    case MZT_DLG_PLAYLIST_ADD:        return "playlist-add";
    case MZT_DLG_PLAYLIST_ACTION:     return "playlist-action";
    case MZT_DLG_RATING_REVIEW:       return "rating-review";
    case MZT_DLG_DUPLICATE_COPIES:    return "duplicate-copies";
    case MZT_DLG_SAVED_QUEUE_CHOOSER: return "saved-queue";
    case MZT_DLG_CONFIRM_ACTION:      return "confirm-action";
    case MZT_DLG_ANNOTATION_CONFLICT: return "annotation-conflict";
    case MZT_DLG_MPD_CONFIG:          return "mpd-config";
    case MZT_DLG_EXTENSION_WORKFLOW:  return "extension-workflow";
    case MZT_DLG_REMOTE_PUSH:         return "remote-push";
    case MZT_DLG_ANNOTATION_DETAILS:  return "annotation-details";
    case MZT_DLG_PLAYLIST_METADATA:   return "playlist-metadata";
    case MZT_DLG_OBSERVED_EDIT:       return "observed-edit";
    case MZT_DLG_NONE:
    case MZT_DLG_COUNT:
        break;
    }
    return "dialog";
}

static const char *pin_modal_slug(mzt_modal_kind kind) {
    switch (kind) {
    case MZT_MODAL_CUSTOMIZE_TABS:        return "customize-tabs";
    case MZT_MODAL_ART_RES:               return "art-resolution";
    case MZT_MODAL_ABOUT:                 return "about";
    case MZT_MODAL_ADD_TO_PLAYLIST:       return "add-to-playlist";
    case MZT_MODAL_QUEUE_DIFF:            return "queue-diff";
    case MZT_MODAL_HISTORY_STATS:         return "history-stats";
    case MZT_MODAL_TEXT_PROMPT:           return "text-prompt";
    case MZT_MODAL_EXT_CUSTOMIZE_TABS:    return "ext-customize-tabs";
    case MZT_MODAL_EXT_CUSTOMIZE_SHELVES: return "ext-customize-shelves";
    case MZT_MODAL_SCROBBLING:            return "scrobbling";
    case MZT_MODAL_CONFIRM_FORGET:        return "confirm-forget";
    case MZT_MODAL_SKIN_PICKER:           return "skin-picker";
    case MZT_MODAL_NONE:
        break;
    }
    return "modal";
}

static uint32_t pin_fnv1a_u32(uint32_t h, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        h ^= (v >> (i * 8)) & 0xFFU;
        h *= UINT32_C(16777619);
    }
    return h;
}

static uint64_t pin_dialog_hit_id(mzt_dialog_id dlg_id, const mzt_dlg_hit *hit) {
    uint32_t h = UINT32_C(2166136261);
    h = pin_fnv1a_u32(h, (uint32_t)hit->control);
    h = pin_fnv1a_u32(h, (uint32_t)hit->action_id);
    h = pin_fnv1a_u32(h, (uint32_t)hit->index);
    h = pin_fnv1a_u32(h, (uint32_t)hit->aux);
    for (size_t i = 0U; hit->label[i] != '\0'; ++i) {
        h ^= (unsigned char)hit->label[i];
        h *= UINT32_C(16777619);
    }
    uint64_t base = (uint64_t)MZT_PIN_DLG_ID_BASE + (uint64_t)dlg_id * (uint64_t)MZT_PIN_DLG_ID_STRIDE;
    return base + (uint64_t)MZT_PIN_DLG_PART_HIT_BASE + (uint64_t)(h % (uint32_t)MZT_PIN_DLG_PART_HIT_SPAN);
}

static mzt_modal_kind pin_active_modal(const mzt_ui *ui) {
    if (ui->active_modal != MZT_MODAL_NONE) {
        return ui->active_modal;
    }
    return ui->diff_modal_open ? MZT_MODAL_QUEUE_DIFF : MZT_MODAL_NONE;
}

bool mzt_ui_surface_is_sensitive(const mzt_ui *ui) {
    if (ui == NULL) {
        return false;
    }
    if (ui->active_sheet == MZT_SHEET_AUTH ||
        (ui->active_modal == MZT_MODAL_TEXT_PROMPT && ui->prompt_action == MZT_PROMPT_EXTENSION_ACTION)) {
        return true;
    }
    if (ui->dlg.active == MZT_DLG_SCROBBLE_CREDS ||
        ui->dlg.active == MZT_DLG_MPD_CONFIG ||
        (ui->dlg.active == MZT_DLG_EXTENSION_WORKFLOW && ui->dlg.extension_workflow == 2)) {
        return true;
    }
    if (ui->text_arena_has_revealed_secret) {
        return true;
    }
    if (ui->auth_password.focused || ui->auth_password.byte_len > 0U ||
        !mzt_backing_buffer_is_zeroed(ui)) {
        return true;
    }
    if (mzt_dialogs_has_password_focus(ui) || !mzt_dialogs_secret_is_zeroed(ui)) {
        return true;
    }
    return false;
}

bool mzt_ui_is_capturing_keybind(const mzt_ui *ui) {
    return ui != NULL && ui->dlg.active == MZT_DLG_KEYBINDINGS && ui->dlg.kb_capturing;
}

void mzt_ui_sync_text_input(mzt_ui *ui, SDL_Window *win) {
    mzt_sync_text_input_mode(ui, win);
}

void mzt_ui_apply_text_entry(mzt_ui *ui, SDL_Window *win) {
    if (ui == NULL || win == NULL || !ui->text_entry_changed) return;
    ui->text_entry_changed = false;
    mzt_sync_text_input_mode(ui, win);
}

size_t mzt_ui_pin_surface_name(const mzt_ui *ui, char *out, size_t cap) {
    if (out == NULL || cap == 0U) {
        return 0U;
    }
    if (ui == NULL) {
        return (size_t)snprintf(out, cap, "library");
    }
    if (mzt_settings_hosted(ui) && ui->hub.page == MZT_SETTINGS_APPEARANCE)
        return (size_t)snprintf(out, cap, "settings.appearance");
    if (mzt_settings_hosted(ui) && ui->hub.page == MZT_SETTINGS_QUEUE)
        return (size_t)snprintf(out, cap, "settings.queue");
    if (ui->active_sheet == MZT_SHEET_SETTINGS) {
        return (size_t)snprintf(out, cap, "settings");
    }
    if (ui->active_sheet == MZT_SHEET_AUTH) {
        return (size_t)snprintf(out, cap, "auth");
    }
    if (ui->dlg.active != MZT_DLG_NONE) {
        return (size_t)snprintf(out, cap, "dialog.%s", pin_dialog_slug(ui->dlg.active));
    }
    mzt_modal_kind mk = pin_active_modal(ui);
    if (mk != MZT_MODAL_NONE) {
        return (size_t)snprintf(out, cap, "modal.%s", pin_modal_slug(mk));
    }
    return (size_t)snprintf(out, cap, "%s", mzt_view_name(ui->view));
}

static bool pin_hit_test_dialog(const mzt_ui *ui, float px, float py,
                                uint64_t *out_id, gishur_rect *out_rect,
                                char *out_label, size_t label_cap) {
    const mzt_dialog_state *d = &ui->dlg;
    const char *slug = pin_dialog_slug(d->active);
    uint64_t base = (uint64_t)MZT_PIN_DLG_ID_BASE + (uint64_t)d->active * (uint64_t)MZT_PIN_DLG_ID_STRIDE;

    if (d->combo.open && mzt_point_in_box(px, py, &d->combo.rect)) {
        if (out_id != NULL) *out_id = base + (uint64_t)MZT_PIN_DLG_PART_COMBO;
        if (out_rect != NULL) {
            *out_rect = (gishur_rect){
                .x = d->combo.rect.x, .y = d->combo.rect.y,
                .width = d->combo.rect.width, .height = d->combo.rect.height,
            };
        }
        if (out_label != NULL && label_cap > 0U) {
            (void)snprintf(out_label, label_cap, "dialog.%s.combo", slug);
        }
        return true;
    }
    for (int i = d->hit_count; i-- > 0;) {
        const mzt_dlg_hit *h = &d->hits[i];
        if (!mzt_point_in_box(px, py, &h->rect)) {
            continue;
        }
        if (out_id != NULL) *out_id = pin_dialog_hit_id(d->active, h);
        if (out_rect != NULL) {
            *out_rect = (gishur_rect){
                .x = h->rect.x, .y = h->rect.y,
                .width = h->rect.width, .height = h->rect.height,
            };
        }
        if (out_label != NULL && label_cap > 0U) {
            const char *ctl = h->label[0] != '\0' ? h->label : "control";
            (void)snprintf(out_label, label_cap, "dialog.%s.%s", slug, ctl);
        }
        return true;
    }
    if (d->card_rect.width > 1.0f && d->card_rect.height > 1.0f &&
        mzt_point_in_box(px, py, &d->card_rect)) {
        if (out_id != NULL) *out_id = base + (uint64_t)MZT_PIN_DLG_PART_CARD;
        if (out_rect != NULL) {
            *out_rect = (gishur_rect){
                .x = d->card_rect.x, .y = d->card_rect.y,
                .width = d->card_rect.width, .height = d->card_rect.height,
            };
        }
        if (out_label != NULL && label_cap > 0U) {
            (void)snprintf(out_label, label_cap, "dialog.%s.card", slug);
        }
        return true;
    }
    float vw = ui->last_vw > 1.0f ? ui->last_vw : 1280.0f;
    float vh = ui->last_vh > 1.0f ? ui->last_vh : 720.0f;
    if (out_id != NULL) *out_id = base + (uint64_t)MZT_PIN_DLG_PART_BACKDROP;
    if (out_rect != NULL) {
        *out_rect = (gishur_rect){.x = 0.0f, .y = 0.0f, .width = vw, .height = vh};
    }
    if (out_label != NULL && label_cap > 0U) {
        (void)snprintf(out_label, label_cap, "dialog.%s.backdrop", slug);
    }
    return true;
}

bool mzt_ui_pin_hit_test(const mzt_ui *ui, float px, float py,
                         uint64_t *out_id, gishur_rect *out_rect,
                         char *out_label, size_t label_cap) {
    if (ui == NULL || mzt_ui_surface_is_sensitive(ui)) {
        return false;
    }
    if (mzt_settings_hosted(ui)) {
        for (int k = 0; k < ui->hub.count; ++k) {
            const mzt_settings_hit *target = &ui->hub.hits[k];
            if (!mzt_point_in_box(px, py, &target->box)) continue;
            if (out_id) *out_id = (uint64_t)MZT_PIN_SETTINGS_BASE + (uint64_t)target->action;
            if (out_label && label_cap) (void)snprintf(out_label, label_cap, "settings.%s", target->label);
            if (out_rect) *out_rect = (gishur_rect){target->box.x, target->box.y, target->box.width, target->box.height};
            return true;
        }
        if (ui->active_sheet == MZT_SHEET_SETTINGS) {
            const gishur_box b = ui->hub.body;
            if (!mzt_point_in_box(px, py, &b)) return false;
            if (out_id) *out_id = ID_SH_CARD;
            if (out_label && label_cap) (void)snprintf(out_label, label_cap, "settings.card");
            if (out_rect) *out_rect = (gishur_rect){b.x, b.y, b.width, b.height};
            return true;
        }
    }
    if (ui->active_sheet != MZT_SHEET_NONE) {
        uint64_t nid = 0ULL;
        if (!mzt_ui_hit_test_node(ui, px, py, &nid, out_rect)) {
            return false;
        }
        if (out_id != NULL) *out_id = nid;
        if (out_label != NULL && label_cap > 0U) {
            (void)mzt_ui_node_label(nid, out_label, label_cap);
        }
        return true;
    }
    if (ui->dlg.active != MZT_DLG_NONE) {
        return pin_hit_test_dialog(ui, px, py, out_id, out_rect, out_label, label_cap);
    }
    mzt_modal_kind mk = pin_active_modal(ui);
    if (mk != MZT_MODAL_NONE) {
        const char *slug = pin_modal_slug(mk);
        uint64_t base = (uint64_t)MZT_PIN_MODAL_ID_BASE + (uint64_t)mk * (uint64_t)MZT_PIN_MODAL_ID_STRIDE;
        if (ui->popup_modal_rect.visible && mzt_point_in_popup(px, py, &ui->popup_modal_rect)) {
            if (out_id != NULL) *out_id = base + (uint64_t)MZT_PIN_MODAL_PART_CARD;
            if (out_rect != NULL) {
                *out_rect = (gishur_rect){
                    .x = ui->popup_modal_rect.x, .y = ui->popup_modal_rect.y,
                    .width = ui->popup_modal_rect.w, .height = ui->popup_modal_rect.h,
                };
            }
            if (out_label != NULL && label_cap > 0U) {
                (void)snprintf(out_label, label_cap, "modal.%s.card", slug);
            }
            return true;
        }
        float vw = ui->last_vw > 1.0f ? ui->last_vw : 1280.0f;
        float vh = ui->last_vh > 1.0f ? ui->last_vh : 720.0f;
        if (out_id != NULL) *out_id = base + (uint64_t)MZT_PIN_MODAL_PART_BACKDROP;
        if (out_rect != NULL) {
            *out_rect = (gishur_rect){.x = 0.0f, .y = 0.0f, .width = vw, .height = vh};
        }
        if (out_label != NULL && label_cap > 0U) {
            (void)snprintf(out_label, label_cap, "modal.%s.backdrop", slug);
        }
        return true;
    }
    uint64_t nid = 0ULL;
    if (!mzt_ui_hit_test_node(ui, px, py, &nid, out_rect)) {
        return false;
    }
    if (out_id != NULL) *out_id = nid;
    if (out_label != NULL && label_cap > 0U) {
        (void)mzt_ui_node_label(nid, out_label, label_cap);
    }
    return true;
}

bool mzt_ui_pin_find_box(const mzt_ui *ui, uint64_t id, gishur_box *out_box) {
    if (ui == NULL || out_box == NULL || id == 0ULL || mzt_ui_surface_is_sensitive(ui)) {
        return false;
    }
    if (mzt_settings_hosted(ui)) {
        for (int k = 0; k < ui->hub.count; ++k) {
            const mzt_settings_hit *target = &ui->hub.hits[k];
            if (id != (uint64_t)MZT_PIN_SETTINGS_BASE + (uint64_t)target->action) continue;
            *out_box = target->box;
            return true;
        }
        if (ui->active_sheet == MZT_SHEET_SETTINGS) {
            *out_box = ui->hub.body;
            return id == ID_SH_CARD;
        }
    }
    if (ui->active_sheet != MZT_SHEET_NONE) {
        return ui->has_sheet_gframe && mzt_find_box(&ui->last_sheet_gframe, id, out_box);
    }
    if (ui->dlg.active != MZT_DLG_NONE) {
        const mzt_dialog_state *d = &ui->dlg;
        uint64_t base = (uint64_t)MZT_PIN_DLG_ID_BASE + (uint64_t)d->active * (uint64_t)MZT_PIN_DLG_ID_STRIDE;
        if (id < base || id >= base + (uint64_t)MZT_PIN_DLG_ID_STRIDE) {
            return false;
        }
        uint64_t part = id - base;
        if (part == (uint64_t)MZT_PIN_DLG_PART_BACKDROP) {
            float vw = ui->last_vw > 1.0f ? ui->last_vw : 1280.0f;
            float vh = ui->last_vh > 1.0f ? ui->last_vh : 720.0f;
            *out_box = (gishur_box){
                .x = 0.0f, .y = 0.0f, .width = vw, .height = vh,
                .attach = gishur_attach_idx_invalid(), .flags = 0U,
            };
            return true;
        }
        if (part == (uint64_t)MZT_PIN_DLG_PART_CARD) {
            if (d->card_rect.width <= 1.0f || d->card_rect.height <= 1.0f) {
                return false;
            }
            *out_box = d->card_rect;
            return true;
        }
        if (part == (uint64_t)MZT_PIN_DLG_PART_COMBO) {
            if (!d->combo.open || d->combo.rect.width <= 1.0f || d->combo.rect.height <= 1.0f) {
                return false;
            }
            *out_box = d->combo.rect;
            return true;
        }
        for (int i = 0; i < d->hit_count; ++i) {
            if (pin_dialog_hit_id(d->active, &d->hits[i]) == id) {
                *out_box = d->hits[i].rect;
                return true;
            }
        }
        return false;
    }
    mzt_modal_kind mk = pin_active_modal(ui);
    if (mk != MZT_MODAL_NONE) {
        uint64_t base = (uint64_t)MZT_PIN_MODAL_ID_BASE + (uint64_t)mk * (uint64_t)MZT_PIN_MODAL_ID_STRIDE;
        if (id == base + (uint64_t)MZT_PIN_MODAL_PART_CARD) {
            if (!ui->popup_modal_rect.visible ||
                ui->popup_modal_rect.w <= 1.0f || ui->popup_modal_rect.h <= 1.0f) {
                return false;
            }
            *out_box = (gishur_box){
                .x = ui->popup_modal_rect.x, .y = ui->popup_modal_rect.y,
                .width = ui->popup_modal_rect.w, .height = ui->popup_modal_rect.h,
                .attach = gishur_attach_idx_invalid(), .flags = 0U,
            };
            return true;
        }
        if (id == base + (uint64_t)MZT_PIN_MODAL_PART_BACKDROP) {
            float vw = ui->last_vw > 1.0f ? ui->last_vw : 1280.0f;
            float vh = ui->last_vh > 1.0f ? ui->last_vh : 720.0f;
            *out_box = (gishur_box){
                .x = 0.0f, .y = 0.0f, .width = vw, .height = vh,
                .attach = gishur_attach_idx_invalid(), .flags = 0U,
            };
            return true;
        }
        return false;
    }
    return mzt_ui_find_node_box(ui, id, out_box);
}

/* ==================== Slice C Dynamic Helpers ==================== */

bool mzt_ui_ensure_vis_drawer_rows(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->vis_drawer_row_cap) return true;
    int ncap = ui->vis_drawer_row_cap == 0 ? 32 : ui->vis_drawer_row_cap * 2;
    while (ncap < need) ncap *= 2;
    mzt_visible_row_meta *nr = (mzt_visible_row_meta *)realloc(ui->vis_drawer_rows, (size_t)ncap * sizeof(*nr));
    if (nr == NULL) return false;
    ui->vis_drawer_rows = nr;
    ui->vis_drawer_row_cap = ncap;
    return true;
}

bool mzt_ui_ensure_tmp_drawer(mzt_ui *ui, int need) {
    if (ui == NULL || need <= ui->tmp_drawer_cap) return true;
    int ncap = ui->tmp_drawer_cap == 0 ? 64 : ui->tmp_drawer_cap * 2;
    while (ncap < need) ncap *= 2;
    int *ni = (int *)realloc(ui->tmp_drawer_indices, (size_t)ncap * sizeof(*ni));
    if (ni == NULL) return false;
    ui->tmp_drawer_indices = ni;
    ui->tmp_drawer_cap = ncap;
    return true;
}

void mzt_hist_hits_clear(mzt_ui *ui) {
    if (ui != NULL) ui->hist_hit_count = 0;
}

bool mzt_hist_hits_push(mzt_ui *ui, mzt_hist_hit_kind kind, const gishur_box *rect, int index, int aux) {
    if (ui == NULL || rect == NULL) return false;
    if (ui->hist_hit_count >= ui->hist_hit_cap) {
        int ncap = ui->hist_hit_cap == 0 ? 64 : ui->hist_hit_cap * 2;
        mzt_hist_hit *nh = (mzt_hist_hit *)realloc(ui->hist_hits, (size_t)ncap * sizeof(*nh));
        if (nh == NULL) return false;
        ui->hist_hits = nh;
        ui->hist_hit_cap = ncap;
    }
    mzt_hist_hit *h = &ui->hist_hits[ui->hist_hit_count++];
    h->control = kind;
    h->kind = kind;
    h->rect = *rect;
    h->index = index;
    h->aux = aux;
    return true;
}

const mzt_hist_hit *mzt_hist_hit_at(const mzt_ui *ui, float mx, float my) {
    if (ui == NULL) return NULL;
    for (int i = ui->hist_hit_count - 1; i >= 0; --i) {
        if (ui->hist_hits[i].kind != MZT_HHIT_NONE && mzt_point_in_box(mx, my, &ui->hist_hits[i].rect)) {
            return &ui->hist_hits[i];
        }
    }
    return NULL;
}

static const char *album_mark_key(const mzt_cat_album *album) {
    return album->selection_key[0] ? album->selection_key : album->album;
}

static int album_mark_index(const mzt_ui *ui, const mzt_cat_album *album) {
    if (!ui || !album) return -1;
    const char *key = album_mark_key(album);
    const char *artist = album->empty_album_artist ? "" : album->artist;
    for (int i = 0; i < ui->album_marked_count; ++i) {
        const struct mzt_album_mark *mark = &ui->album_marked_keys[i];
        if (!strcmp(mark->key, key) && !strcmp(mark->artist, artist)) return i;
    }
    return -1;
}

bool mzt_album_is_marked(const mzt_ui *ui, const mzt_cat_album *album) {
    return album_mark_index(ui, album) >= 0;
}

void mzt_album_mark_clear(mzt_ui *ui) {
    if (ui != NULL) ui->album_marked_count = 0;
}

bool mzt_album_mark_add(mzt_ui *ui, const mzt_cat_album *album) {
    if (!ui || !album || !*album_mark_key(album)) return false;
    if (mzt_album_is_marked(ui, album)) return true;
    if (ui->album_marked_count >= ui->album_marked_cap) {
        int ncap = ui->album_marked_cap == 0 ? 16 : ui->album_marked_cap * 2;
        struct mzt_album_mark *nk = realloc(ui->album_marked_keys, (size_t)ncap * sizeof(*nk));
        if (nk == NULL) return false;
        ui->album_marked_keys = nk;
        ui->album_marked_cap = ncap;
    }
    struct mzt_album_mark *mark = &ui->album_marked_keys[ui->album_marked_count++];
    *mark = (struct mzt_album_mark){0};
    cat_copy(mark->key, sizeof(mark->key), album_mark_key(album));
    cat_copy(mark->artist, sizeof(mark->artist), album->empty_album_artist ? "" : album->artist);
    mark->identified = album->selection_key[0] && !album->invalid_playlist_key;
    mark->revision = album->library_revision;
    mark->connection = album->connection_generation;
    return true;
}

void mzt_album_mark_remove(mzt_ui *ui, const mzt_cat_album *album) {
    const int i = album_mark_index(ui, album);
    if (i < 0) return;
    --ui->album_marked_count;
    if (i < ui->album_marked_count) {
        memmove(&ui->album_marked_keys[i], &ui->album_marked_keys[i + 1],
                (size_t)(ui->album_marked_count - i) * sizeof(ui->album_marked_keys[0]));
    }
}

void mzt_album_mark_toggle(mzt_ui *ui, const mzt_cat_album *album) {
    if (mzt_album_is_marked(ui, album)) mzt_album_mark_remove(ui, album);
    else (void)mzt_album_mark_add(ui, album);
}

void mzt_album_mark_all(mzt_ui *ui) {
    if (!ui) return;
    mzt_album_mark_clear(ui);
    for (int i = 0; i < ui->catalog.album_count; ++i) {
        (void)mzt_album_mark_add(ui, &ui->catalog.albums[i]);
    }
}

void mzt_clipboard_set_paths(mzt_ui *ui, const char *const *paths, int count) {
    if (ui == NULL) return;
    ui->track_clipboard_count = 0;
    free(ui->track_clipboard_items);
    ui->track_clipboard_items = NULL;
    if (paths == NULL || count <= 0) return;
    if (count > ui->track_clipboard_cap) {
        int ncap = count < 16 ? 16 : count * 2;
        char (*np)[512] = (char (*)[512])realloc(ui->track_clipboard, (size_t)ncap * sizeof(*np));
        if (np == NULL) return;
        ui->track_clipboard = np;
        ui->track_clipboard_cap = ncap;
    }
    for (int i = 0; i < count; ++i) {
        if (paths[i] != NULL && paths[i][0] != '\0') {
            cat_copy(ui->track_clipboard[ui->track_clipboard_count++], 512U, paths[i]);
        }
    }
}

mzt_files_visit *mzt_files_dir_memory(mzt_ui *ui, const char *dir, bool create) {
    if (!dir[0]) {
        return NULL;
    }
    for (int i = 0; i < ui->files_dir_mem_count; ++i) {
        if (!strcmp(ui->files_dir_mem[i].directory, dir)) {
            return &ui->files_dir_mem[i];
        }
    }
    if (!create) {
        return NULL;
    }
    if (ui->files_dir_mem_count >= ui->files_dir_mem_cap) {
        int cap = ui->files_dir_mem_cap == 0 ? 16 : ui->files_dir_mem_cap * 2;
        mzt_files_visit *grown = realloc(ui->files_dir_mem, (size_t)cap * sizeof(*grown));
        if (!grown) {
            return NULL;
        }
        ui->files_dir_mem = grown;
        ui->files_dir_mem_cap = cap;
    }
    mzt_files_visit *entry = &ui->files_dir_mem[ui->files_dir_mem_count++];
    *entry = (mzt_files_visit){0};
    cat_copy(entry->directory, sizeof(entry->directory), dir);
    return entry;
}

void mzt_pl_sb_sel_clear(mzt_ui *ui) {
    if (!ui) return;
    for (int i = 0; i < ui->pl_sb_sel_count; ++i)
        ui->pl_sb_entries[ui->pl_sb_sel_rows[i]].selected = false;
    ui->pl_sb_sel_count = 0;
}

bool mzt_pl_sb_sel_contains(const mzt_ui *ui, int row) {
    return ui && row >= 0 && row < ui->pl_sb_count && ui->pl_sb_entries[row].selected;
}

static void pl_sb_sel_add_one(mzt_ui *ui, int row) {
    if (ui == NULL || row < 0 || mzt_pl_sb_sel_contains(ui, row)) return;
    if (ui->pl_sb_sel_count >= ui->pl_sb_sel_cap) {
        int ncap = ui->pl_sb_sel_cap == 0 ? 16 : ui->pl_sb_sel_cap * 2;
        int *nr = (int *)realloc(ui->pl_sb_sel_rows, (size_t)ncap * sizeof(*nr));
        if (nr == NULL) return;
        ui->pl_sb_sel_rows = nr;
        ui->pl_sb_sel_cap = ncap;
    }
    ui->pl_sb_sel_rows[ui->pl_sb_sel_count++] = row;
    ui->pl_sb_entries[row].selected = true;
}

bool mzt_pl_sb_selectable(const mzt_pl_sb_entry *entry) {
    return entry->kind == MZT_PL_SB_PLAYLIST || entry->kind == MZT_PL_SB_SNAPSHOT;
}

void mzt_pl_sb_sel_click(mzt_ui *ui, int row, bool shift, bool ctrl) {
    if (ui == NULL || row < 0 || row >= ui->pl_sb_count || !mzt_pl_sb_selectable(&ui->pl_sb_entries[row])) return;
    if (shift && ui->pl_sb_sel_anchor >= 0) {
        if (!ctrl) mzt_pl_sb_sel_clear(ui);
        int lo = ui->pl_sb_sel_anchor < row ? ui->pl_sb_sel_anchor : row;
        int hi = ui->pl_sb_sel_anchor > row ? ui->pl_sb_sel_anchor : row;
        for (int r = lo; r <= hi; ++r) {
            if (r < ui->pl_sb_count && mzt_pl_sb_selectable(&ui->pl_sb_entries[r])) {
                pl_sb_sel_add_one(ui, r);
            }
        }
    } else if (ctrl) {
        if (mzt_pl_sb_sel_contains(ui, row)) {
            for (int i = 0; i < ui->pl_sb_sel_count; ++i) {
                if (ui->pl_sb_sel_rows[i] == row) {
                    if (i + 1 < ui->pl_sb_sel_count) {
                        memmove(&ui->pl_sb_sel_rows[i], &ui->pl_sb_sel_rows[i + 1],
                                (size_t)(ui->pl_sb_sel_count - i - 1) * sizeof(int));
                    }
                    ui->pl_sb_sel_count--;
                    ui->pl_sb_entries[row].selected = false;
                    break;
                }
            }
        } else {
            pl_sb_sel_add_one(ui, row);
        }
        ui->pl_sb_sel_anchor = row;
    } else {
        mzt_pl_sb_sel_clear(ui);
        pl_sb_sel_add_one(ui, row);
        ui->pl_sb_sel_anchor = row;
    }
    ui->pl_sb_focus_row = row;
}

bool mzt_hist_dest_current(mzt_ui *ui, const mzt_ipc_state *st) {
    const mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    return pane && st && mzt_ui_active_history_subtab(ui) == 0 && st->scrobblers_loaded &&
        st->scrobblers_read == MZT_READ_READY && pane->drawn_scrobblers_revision == st->scrobblers_revision &&
        (st->conn == MZT_CONN_DEMO || (st->conn == MZT_CONN_CONNECTED && st->protocol_version >= 2 &&
         ui->live_history_connection == st->connection_generation &&
         ui->live_seen_scrobble_rev == st->scrobble_push_rev));
}

static void history_backlog(mzt_ui *ui, const mzt_ipc_state *st, mzt_ipc *ipc, bool retry) {
    if (st && st->backlog_pending) return;
    bool sent = false;
    if (ipc && st == mzt_ipc_get_state(ipc) && mzt_hist_dest_current(ui, st) && !st->scrobbler_removal_pending) {
        const mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
        /* Resolve the entire explicit selection, including IDs missing from the latest rows. */
        size_t n = pane->destination_count ? (size_t)pane->destination_count : st->scrobbler_count;
        const char **ids = n ? calloc(n, sizeof(*ids)) : NULL;
        if (ids) {
            for (size_t i = 0; i < n; ++i)
                ids[i] = pane->destination_count ? pane->destinations[i] : st->scrobblers[i].id;
            sent = retry ? mzt_ipc_scrobbler_retry_pending(ipc, ids, n)
                         : mzt_ipc_scrobbler_clear_backlog(ipc, ids, n);
            free(ids);
        }
    }
    if (!sent) mzt_ui_set_notice_ex(ui, "Could not send the backlog request. Check the destinations and refresh.", true, false, 5000);
}

bool mzt_hist_dest_is_selected(const mzt_ui *ui, const char *dest_id) {
    if (ui == NULL || dest_id == NULL || dest_id[0] == '\0') return false;
    const mzt_history_pane *pane = history_surface(ui) == 2 ? &ui->history_modal : &ui->history_view;
    if (pane->destination_count == 0) return true;
    for (int i = 0; i < pane->destination_count; ++i) {
        if (strcmp(pane->destinations[i], dest_id) == 0) return true;
    }
    return false;
}

void mzt_hist_dest_clear(mzt_ui *ui) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL) return;
    pane->destination_count = 0;
    ui->live_history_dirty = true;
}

void mzt_hist_dest_toggle(mzt_ui *ui, const char *dest_id) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL || dest_id == NULL || dest_id[0] == '\0') return;
    for (int i = 0; i < pane->destination_count; ++i) {
        if (strcmp(pane->destinations[i], dest_id) == 0) {
            --pane->destination_count;
            if (i < pane->destination_count) {
                memmove(&pane->destinations[i], &pane->destinations[i + 1],
                        (size_t)(pane->destination_count - i) * sizeof(pane->destinations[0]));
            }
            ui->live_history_dirty = true;
            return;
        }
    }
    if (pane->destination_count >= pane->destination_cap) {
        int cap = pane->destination_cap == 0 ? 8 : pane->destination_cap * 2;
        char (*destinations)[96] = realloc(pane->destinations, (size_t)cap * sizeof(*destinations));
        if (destinations == NULL) return;
        pane->destinations = destinations;
        pane->destination_cap = cap;
    }
    cat_copy(pane->destinations[pane->destination_count++], 96U, dest_id);
    ui->live_history_dirty = true;
}

static bool psb_text_matches(const char *haystack, const char *needle, bool fuzzy) {
    if (needle == NULL || needle[0] == '\0') return true;
    if (haystack == NULL || haystack[0] == '\0') return false;
    if (!fuzzy) return str_contains_ci(haystack, needle);
    const unsigned char *h = (const unsigned char *)haystack;
    const unsigned char *n = (const unsigned char *)needle;
    while (*n != '\0') {
        unsigned char nc = (unsigned char)tolower(*n);
        if (isspace(nc)) { n++; continue; }
        while (*h != '\0' && (unsigned char)tolower(*h) != nc) h++;
        if (*h == '\0') return false;
        h++;
        n++;
    }
    return true;
}

static bool psb_push_match(mzt_ui *ui, int idx) {
    if (ui->psb_match_count >= ui->psb_match_cap) {
        int ncap = ui->psb_match_cap == 0 ? 64 : ui->psb_match_cap * 2;
        int *nm = (int *)realloc(ui->psb_matches, (size_t)ncap * sizeof(*nm));
        if (nm == NULL) return false;
        ui->psb_matches = nm;
        ui->psb_match_cap = ncap;
    }
    ui->psb_matches[ui->psb_match_count++] = idx;
    return true;
}

void mzt_psb_open(mzt_ui *ui, mzt_psb_target target, SDL_Window *win) {
    if (ui == NULL || target == MZT_PSB_NONE) return;
    mzt_close_all_popups(ui);
    mzt_blur_all_text_inputs(ui);
    mzt_kb_cancel_chord(&ui->kb);
    if (target == MZT_PSB_PLAYLISTS) ui->playlist_items_focused = true;
    bool switching = (ui->psb_target != target);
    ui->psb_open = true;
    ui->psb_target = target;
    if (switching) {
        const char *seed = "";
        if (target == MZT_PSB_LIB_ARTISTS) seed = p6_text_input_text(&ui->filter_artists_input);
        else if (target == MZT_PSB_LIB_ALBUMS) seed = p6_text_input_text(&ui->filter_albums_input);
        else if (target == MZT_PSB_LIB_TRACKS) seed = p6_text_input_text(&ui->filter_tracks_input);
        (void)p6_text_input_set_text(&ui->psb_input, seed);
    }
    p6_text_input_set_focused(&ui->psb_input, true, (uint64_t)SDL_GetTicks());
    ui->psb_last_gen = 0ULL;
    mzt_sync_text_input_mode(ui, win);
}

void mzt_psb_close(mzt_ui *ui, SDL_Window *win) {
    if (ui == NULL || !ui->psb_open) return;
    mzt_kb_cancel_chord(&ui->kb);
    if (ui->psb_target == MZT_PSB_LIB_ARTISTS) {
        p6_text_input_clear(&ui->filter_artists_input);
        ui->lib_filter_dirty = true;
        ui->lib_filter_dirty_ms = mzt_now_ms();
    } else if (ui->psb_target == MZT_PSB_LIB_ALBUMS) {
        p6_text_input_clear(&ui->filter_albums_input);
        ui->lib_filter_dirty = true;
        ui->lib_filter_dirty_ms = mzt_now_ms();
    } else if (ui->psb_target == MZT_PSB_LIB_TRACKS) {
        p6_text_input_clear(&ui->filter_tracks_input);
        ui->lib_filter_dirty = true;
        ui->lib_filter_dirty_ms = mzt_now_ms();
    }
    ui->psb_open = false;
    ui->psb_match_count = 0;
    ui->psb_match_cursor = 0;
    ui->psb_last_query[0] = '\0';
    p6_text_input_clear(&ui->psb_input);
    p6_text_input_set_focused(&ui->psb_input, false, 0ULL);
    mzt_sync_text_input_mode(ui, win);
}

void mzt_psb_recompute_matches(mzt_ui *ui, const mzt_ipc_state *ipc) {
    if (ui == NULL || !ui->psb_open) return;
    const char *q = p6_text_input_text(&ui->psb_input);
    if (ui->psb_target == MZT_PSB_LIB_ARTISTS) {
        if (strcmp(p6_text_input_text(&ui->filter_artists_input), q) != 0) {
            (void)p6_text_input_set_text(&ui->filter_artists_input, q);
            ui->lib_filter_dirty = true;
            ui->lib_filter_dirty_ms = mzt_now_ms();
        }
    } else if (ui->psb_target == MZT_PSB_LIB_ALBUMS) {
        if (strcmp(p6_text_input_text(&ui->filter_albums_input), q) != 0) {
            (void)p6_text_input_set_text(&ui->filter_albums_input, q);
            ui->lib_filter_dirty = true;
            ui->lib_filter_dirty_ms = mzt_now_ms();
        }
    } else if (ui->psb_target == MZT_PSB_LIB_TRACKS) {
        if (strcmp(p6_text_input_text(&ui->filter_tracks_input), q) != 0) {
            (void)p6_text_input_set_text(&ui->filter_tracks_input, q);
            ui->lib_filter_dirty = true;
            ui->lib_filter_dirty_ms = mzt_now_ms();
        }
    }

    ui->psb_match_count = 0;
    ui->psb_total_rows = 0;
    bool has_q = (q != NULL && q[0] != '\0');
    bool fz = ui->psb_fuzzy;

    switch (ui->psb_target) {
    case MZT_PSB_LIB_ARTISTS:
        ui->psb_total_rows = ui->catalog.facet_count;
        for (int i = 0; i < ui->catalog.facet_count; ++i) {
            if (!has_q || psb_text_matches(ui->catalog.facets[i].label, q, fz)) {
                (void)psb_push_match(ui, i);
            }
        }
        break;
    case MZT_PSB_LIB_ALBUMS:
        ui->psb_total_rows = ui->catalog.album_count;
        for (int i = 0; i < ui->catalog.album_count; ++i) {
            if (!has_q ||
                psb_text_matches(ui->catalog.albums[i].album, q, fz) ||
                psb_text_matches(ui->catalog.albums[i].artist, q, fz) ||
                psb_text_matches(ui->catalog.albums[i].year, q, fz)) {
                (void)psb_push_match(ui, i);
            }
        }
        break;
    case MZT_PSB_LIB_TRACKS:
        ui->psb_total_rows = ui->catalog.filtered_count;
        for (int i = 0; i < ui->catalog.filtered_count; ++i) {
            const mzt_cat_track *tr = &ui->catalog.tracks[ui->catalog.filtered_indices[i]];
            if (!has_q ||
                psb_text_matches(tr->title, q, fz) ||
                psb_text_matches(tr->artist, q, fz) ||
                psb_text_matches(tr->album, q, fz)) {
                (void)psb_push_match(ui, i);
            }
        }
        break;
    case MZT_PSB_LIB_QUEUE:
    case MZT_PSB_QUEUE:
        if (ipc != NULL) {
            ui->psb_total_rows = (int)ipc->queue_count;
            for (size_t i = 0U; i < ipc->queue_count; ++i) {
                const mzt_track *tr = &ipc->queue_items[i];
                if (!has_q ||
                    psb_text_matches(tr->title, q, fz) ||
                    psb_text_matches(tr->artist, q, fz) ||
                    psb_text_matches(tr->album, q, fz)) {
                    (void)psb_push_match(ui, tr->index >= 0 ? tr->index : (int)i);
                }
            }
        }
        break;
    case MZT_PSB_PLAYLISTS:
        if (ui->observed.id[0]) {
            const mzt_json *items = mzt_json_get(mzt_observed_record(ui, ipc), "items");
            ui->psb_total_rows = (int)mzt_json_len(items);
            for (int i = 0; i < ui->psb_total_rows; ++i) {
                const mzt_json *r = mzt_json_at(items, (size_t)i);
                if (!has_q || psb_text_matches(mzt_obs_text(r, "title"), q, fz) ||
                    psb_text_matches(mzt_obs_text(r, "artist"), q, fz) ||
                    psb_text_matches(mzt_obs_text(mzt_json_get(r, "release"), "title"), q, fz))
                    (void)psb_push_match(ui, i);
            }
            break;
        }
        if (ipc != NULL && ipc->conn == MZT_CONN_CONNECTED && ipc->protocol_version >= 2) {
            if (!mzt_playlist_rows_current(ui, ipc)) break;
            if (ui->selected_is_snapshot) {
                ui->psb_total_rows = (int)ipc->snapshot_track_count;
                for (size_t i = 0U; i < ipc->snapshot_track_count; ++i) {
                    const mzt_track *tr = &ipc->snapshot_tracks[i];
                    if (!has_q || psb_text_matches(tr->title, q, fz) ||
                        psb_text_matches(tr->artist, q, fz) || psb_text_matches(tr->album, q, fz)) {
                        (void)psb_push_match(ui, (int)i);
                    }
                }
            } else {
                ui->psb_total_rows = (int)ipc->playlist_track_count;
                for (size_t i = 0U; i < ipc->playlist_track_count; ++i) {
                    int row = mzt_playlist_source_row(ui, ipc, (int)i);
                    const mzt_track *tr = &ipc->playlist_tracks[row].track;
                    if (!has_q || psb_text_matches(tr->title, q, fz) ||
                        psb_text_matches(tr->artist, q, fz) || psb_text_matches(tr->album, q, fz)) {
                        (void)psb_push_match(ui, (int)i);
                    }
                }
            }
        } else {
            ui->psb_total_rows = ui->catalog.track_count;
            for (int i = 0; i < ui->catalog.track_count; ++i) {
                const mzt_cat_track *tr = &ui->catalog.tracks[i];
                if (!has_q || psb_text_matches(tr->title, q, fz) ||
                    psb_text_matches(tr->artist, q, fz) || psb_text_matches(tr->album, q, fz)) {
                    (void)psb_push_match(ui, i);
                }
            }
        }
        break;
    case MZT_PSB_FILES:
        ui->psb_total_rows = ui->files_entry_count;
        for (int i = 0; i < ui->files_entry_count; ++i) {
            const mzt_file_entry *fe = &ui->files_entries[i];
            if (!has_q || psb_text_matches(fe->name, q, fz) ||
                psb_text_matches(fe->artist, q, fz) || psb_text_matches(fe->album, q, fz)) {
                (void)psb_push_match(ui, i);
            }
        }
        break;
    default:
        break;
    }

    if (ui->psb_match_count == 0) {
        ui->psb_match_cursor = 0;
    } else if (ui->psb_match_cursor >= ui->psb_match_count || ui->psb_match_cursor < 0) {
        ui->psb_match_cursor = 0;
    }
    cat_copy(ui->psb_last_query, sizeof(ui->psb_last_query), q != NULL ? q : "");
}

void mzt_psb_step_match(mzt_ui *ui, const mzt_ipc_state *ipc, int delta) {
    if (ui == NULL || !ui->psb_open) return;
    mzt_psb_recompute_matches(ui, ipc);
    if (ui->psb_match_count <= 0) return;
    if (delta != 0) {
        ui->psb_match_cursor = (ui->psb_match_cursor + delta) % ui->psb_match_count;
        if (ui->psb_match_cursor < 0) ui->psb_match_cursor += ui->psb_match_count;
    }
    int row = ui->psb_matches[ui->psb_match_cursor];
    if (ui->psb_target == MZT_PSB_LIB_ARTISTS) {
        if (row >= 0 && row < ui->catalog.facet_count) {
            cat_copy(ui->selected_facet, sizeof(ui->selected_facet), ui->catalog.facets[row].label);
            double target_y = (double)row * (double)ui->layout.artists_row_height;
            if (target_y > ui->last_facet_max_scroll) target_y = ui->last_facet_max_scroll;
            ui->facet_scroll_y = target_y;
            mzt_smooth_cancel(&ui->facet_smooth);
        }
    } else if (ui->psb_target == MZT_PSB_LIB_ALBUMS) {
        if (row >= 0 && row < ui->catalog.album_count) {
            ui->album_cursor_idx = row;
            cat_copy(ui->selected_album, sizeof(ui->selected_album), ui->catalog.albums[row].album);
            cat_copy(ui->selected_album_key, sizeof(ui->selected_album_key),
                     ui->catalog.albums[row].selection_key[0] ? ui->catalog.albums[row].selection_key
                                                              : ui->catalog.albums[row].album);
        }
    } else if (ui->psb_target == MZT_PSB_LIB_QUEUE) {
        double target_y = (double)row * (double)ui->layout.rs_queue_row_height;
        if (target_y > ui->last_rs_queue_max_scroll) target_y = ui->last_rs_queue_max_scroll;
        mzt_queue_page_passive(ui);
        ui->rs_queue_scroll_y = target_y;
        mzt_smooth_cancel(&ui->rs_queue_smooth);
    } else {
        mzt_sel_set_single(ui, row);
        double rh = (double)mzt_ui_current_row_height(ui);
        double target_y = (double)row * rh - (double)ui->last_list_viewport_h * 0.35;
        if (target_y < 0.0) target_y = 0.0;
        if (target_y > ui->last_list_max_scroll) target_y = ui->last_list_max_scroll;
        if (ui->view == MZT_VIEW_QUEUE) {
            mzt_queue_page_passive(ui);
        }
        *mzt_table_scroll_ref(ui) = target_y;
        mzt_smooth_cancel(&ui->list_smooth);
        if (ui->view == MZT_VIEW_FILES) ui->files_x.reveal_focus = true;
    }
}

bool mzt_ui_is_personal_provider_active(const mzt_ipc_state *ipc) {
    if (ipc == NULL) return false;
    if (ipc->current_is_personal || ipc->current_ext_id[0] != '\0' || ipc->current_preference[0] != '\0') {
        return true;
    }
    for (size_t i = 0U; i < ipc->extension_count; ++i) {
        const mzt_ext_info *e = &ipc->extensions[i];
        if (e->enabled && e->connected && e->can_invoke_actions) {
            return true;
        }
    }
    return false;
}

const mzt_ext_info *mzt_find_attention_extension(const mzt_ipc_state *ipc, char *out_label, size_t cap) {
    if (out_label != NULL && cap > 0U) out_label[0] = '\0';
    if (ipc == NULL) return NULL;
    for (size_t i = 0U; i < ipc->extension_count; ++i) {
        const mzt_ext_info *e = &ipc->extensions[i];
        const char *name = e->name[0] ? e->name : e->id;
        if (strcmp(e->state, "needs_approval") == 0) {
            if (out_label != NULL && cap > 0U) snprintf(out_label, cap, "Approval needed: %s", name);
            return e;
        }
        if (e->update_available || strcmp(e->state, "needs_update") == 0) {
            if (out_label != NULL && cap > 0U) snprintf(out_label, cap, "Update ready: %s", name);
            return e;
        }
        if (e->enabled && !e->connected && e->sign_in_available) {
            if (out_label != NULL && cap > 0U) snprintf(out_label, cap, "Sign in required: %s", name);
            return e;
        }
    }
    return NULL;
}

void mzt_ui_save_keybinds(mzt_ui *ui) {
    if (ui == NULL || ui->demo_mode || ui->keybinds_path[0] == '\0') return;
    char kerr[256] = "";
    (void)mzt_keybinds_save_file(&ui->kb, ui->keybinds_path, kerr, sizeof(kerr));
}

void mzt_ui_apply_legacy_view_prefs(mzt_ui *ui, const mzt_legacy_view_prefs *prefs) {
    if (ui == NULL || prefs == NULL) return;
    if (ui->allow_legacy_overflow && prefs->has_ti_overflow_scroll) {
        ui->layout.ti_overflow_scroll = prefs->ti_overflow_scroll;
        ui->allow_legacy_overflow = false;
    }
    if (prefs->has_artists_group_by) {
        cat_copy(ui->layout.artists_group_by, sizeof(ui->layout.artists_group_by), prefs->artists_group_by);
    }
    if (prefs->has_artists_show_counts) ui->layout.artists_show_counts = prefs->artists_show_counts;
    if (prefs->has_artists_row_height && prefs->artists_row_height >= 18 && prefs->artists_row_height <= 40) {
        ui->layout.artists_row_height = prefs->artists_row_height;
    }
    if (prefs->has_albums_sort) {
        cat_copy(ui->layout.albums_sort, sizeof(ui->layout.albums_sort), prefs->albums_sort);
    }
    if (prefs->has_albums_sort_desc) ui->layout.albums_sort_desc = prefs->albums_sort_desc;
    if (prefs->has_albums_reverse_groups) ui->layout.albums_reverse_groups = prefs->albums_reverse_groups;
    if (prefs->has_albums_text_align) {
        cat_copy(ui->layout.albums_text_align, sizeof(ui->layout.albums_text_align), prefs->albums_text_align);
    }
    if (prefs->has_albums_art_size && prefs->albums_art_size >= 96 && prefs->albums_art_size <= 260) {
        ui->layout.albums_art_size = prefs->albums_art_size;
    }
    if (prefs->has_files_start_dir) {
        cat_copy(ui->layout.files_start_dir, sizeof(ui->layout.files_start_dir), prefs->files_start_dir);
    }
    if (prefs->has_files_sort_field) {
        cat_copy(ui->layout.files_sort_field, sizeof(ui->layout.files_sort_field), prefs->files_sort_field);
    }
    if (prefs->has_files_sort_desc) ui->layout.files_sort_desc = prefs->files_sort_desc;
    if (prefs->has_files_sort_reverse_groups) ui->layout.files_sort_reverse_groups = prefs->files_sort_reverse_groups;
    if (prefs->has_compact_menu) {
        ui->layout.compact_menu = prefs->compact_menu;
        ui->menu_compact_menu = prefs->compact_menu;
    }
    if (prefs->has_show_tab_bar) ui->layout.show_nav_bar = prefs->show_tab_bar;
    if (prefs->has_autoplay) ui->autoplay_enabled = prefs->autoplay;
}

static void close_scrob_inline(mzt_history_pane *pane) {
    pane->inline_row = -1;
    pane->inline_box = (gishur_box){0};
    p6_text_input_set_focused(&pane->inline_input, false, 0ULL);
}

void mzt_ui_cancel_scrob_inline(mzt_ui *ui, SDL_Window *win) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane != NULL && pane->inline_row >= 0) {
        close_scrob_inline(pane);
        if (win != NULL) mzt_sync_text_input_mode(ui, win);
    }
}

static const char *inline_value(const mzt_scrobbler_dest *dest, int field) {
    if (field == 0) return dest->name;
    return dest->endpoint[0] ? dest->endpoint : dest->api_root;
}

bool mzt_scrobbler_is_builtin(const mzt_scrobbler_dest *dest) {
    return dest != NULL &&
           (dest->reserved || strcmp(dest->id, "lastfm") == 0 || strcmp(dest->id, "listenbrainz") == 0);
}

bool mzt_scrobbler_inline_editable(const mzt_scrobbler_dest *dest) {
    return dest != NULL && !mzt_scrobbler_is_builtin(dest) && strcmp(dest->health, "busy") != 0;
}

bool mzt_ui_sync_scrob_inline(mzt_ui *ui, mzt_history_pane *pane, const mzt_ipc_state *st) {
    if (pane->inline_row < 0) return false;
    const mzt_scrobbler_dest *dest = mzt_scrobbler_target(st, pane->inline_id);
    /* A skipped snapshot can conceal deletion and reuse of the ID. */
    if (!mzt_scrobbler_inline_editable(dest) || st->connection_generation != pane->inline_connection ||
        (st->conn != MZT_CONN_DEMO && ui->live_seen_scrobble_rev != st->scrobble_push_rev) ||
        st->scrobblers_revision - pane->inline_revision > 1 ||
        strcmp(dest->kind, pane->inline_kind) != 0 ||
        strcmp(inline_value(dest, pane->inline_field), pane->inline_original) != 0) {
        close_scrob_inline(pane);
        mzt_ui_set_notice_ex(ui, "Edit cancelled. Check the scrobbler and try again.", true, false, 5000);
        return false;
    }
    pane->inline_revision = st->scrobblers_revision;
    pane->inline_row = (int)(dest - st->scrobblers);
    return true;
}

void mzt_ui_commit_scrob_inline(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL || pane->inline_row < 0) return;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (!mzt_ui_sync_scrob_inline(ui, pane, st)) {
        if (win != NULL) mzt_sync_text_input_mode(ui, win);
        return;
    }
    const char *start = p6_text_input_text(&pane->inline_input);
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') ++start;
    size_t len = strlen(start);
    while (len > 0U && (start[len - 1U] == ' ' || start[len - 1U] == '\t' ||
                        start[len - 1U] == '\r' || start[len - 1U] == '\n')) {
        --len;
    }
    bool name = pane->inline_field == 0;
    if (len == 0U) {
        mzt_ui_set_notice_ex(ui, "A scrobbler name or URL cannot be blank.", true, false, 5000);
    } else if (len >= sizeof(pane->inline_original) ||
               p6_utf8_validate_single_line(start, len) != P6_OK) {
        mzt_ui_set_notice_ex(ui, "Enter a single-line scrobbler name or URL of at most 255 characters.", true, false, 5000);
    } else {
        char trimmed[sizeof(pane->inline_original)];
        memcpy(trimmed, start, len);
        trimmed[len] = '\0';
        if (strcmp(trimmed, pane->inline_original) != 0 &&
            !mzt_ipc_scrobbler_credentials_set_ex(ipc, pane->inline_id, name ? trimmed : NULL,
                                                   NULL, name ? NULL : trimmed, NULL)) {
            mzt_ui_set_notice_ex(ui, "Could not send the scrobbler edit.", true, false, 5000);
        }
        if (!name) {
            cat_copy(ui->scrob_draft_id, sizeof(ui->scrob_draft_id), pane->inline_id);
            cat_copy(ui->scrob_draft, sizeof(ui->scrob_draft), trimmed);
        }
    }
    mzt_ui_cancel_scrob_inline(ui, win);
}

static void open_scrob_inline(mzt_ui *ui, mzt_history_pane *pane, const mzt_ipc_state *st, int row, int field) {
    const mzt_scrobbler_dest *dest = &st->scrobblers[row];
    mzt_blur_all_text_inputs(ui);
    pane->inline_row = row;
    pane->inline_field = field;
    pane->inline_connection = st->connection_generation;
    pane->inline_revision = st->scrobblers_revision;
    cat_copy(pane->inline_id, sizeof(pane->inline_id), dest->id);
    cat_copy(pane->inline_kind, sizeof(pane->inline_kind), dest->kind);
    cat_copy(pane->inline_original, sizeof(pane->inline_original), inline_value(dest, field));
    (void)p6_text_input_set_text(&pane->inline_input, pane->inline_original);
    p6_text_input_set_focused(&pane->inline_input, true, (uint64_t)SDL_GetTicks());
}

void mzt_ui_reopen_scrob_address(mzt_ui *ui, const mzt_ipc_state *st, const char *id) {
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    if (pane == NULL || pane->inline_row >= 0 || mzt_ui_active_history_subtab(ui) != 1 || st == NULL ||
        st->conn != MZT_CONN_CONNECTED || !st->scrobblers_loaded || strcmp(ui->scrob_draft_id, id) != 0) return;
    /* The rows stay listed during a refresh, and an open edit is checked after it. */
    for (size_t i = 0; i < st->scrobbler_count; ++i) {
        if (strcmp(st->scrobblers[i].id, id) != 0 || !mzt_scrobbler_inline_editable(&st->scrobblers[i])) continue;
        open_scrob_inline(ui, pane, st, (int)i, 1);
        (void)p6_text_input_set_text(&pane->inline_input, ui->scrob_draft);
        return;
    }
}

static int thresh_clamp(int val, int lo, int hi) {
    if (val < lo) {
        return lo;
    }
    if (val > hi) {
        return hi;
    }
    return val;
}

int mzt_scrob_threshold_percent(const mzt_ipc_state *st) {
    if (st == NULL || st->scrobble_percent <= 0) {
        return MZT_SCROB_THRESH_PCT_DEFAULT;
    }
    return thresh_clamp(st->scrobble_percent, MZT_SCROB_THRESH_PCT_MIN, MZT_SCROB_THRESH_PCT_MAX);
}

int mzt_scrob_threshold_seconds(const mzt_ipc_state *st) {
    if (st == NULL || st->scrobble_min_secs <= 0) {
        return MZT_SCROB_THRESH_SECS_DEFAULT;
    }
    return thresh_clamp(st->scrobble_min_secs, MZT_SCROB_THRESH_SECS_MIN, MZT_SCROB_THRESH_SECS_MAX);
}

static bool scrob_threshold_editable(const mzt_ipc_state *st) {
    if (st == NULL || st->scrobble_threshold_unsupported) {
        return false;
    }
    if (st->conn == MZT_CONN_DEMO) {
        return true;
    }
    return st->conn == MZT_CONN_CONNECTED && st->protocol_version >= 2 &&
           st->scrobblers_read == MZT_READ_READY;
}

static bool scrob_threshold_frame_current(const mzt_ui *ui, const mzt_history_pane *pane,
                                          const mzt_ipc_state *st) {
    if (ui == NULL || pane == NULL || !scrob_threshold_editable(st) ||
        mzt_ui_active_history_subtab(ui) != 1) {
        return false;
    }
    if (pane->drawn_scrobblers_revision != st->scrobblers_revision) {
        return false;
    }
    if (st->conn != MZT_CONN_DEMO && ui->live_seen_scrobble_rev != st->scrobble_push_rev) {
        return false;
    }
    return true;
}

static void close_scrob_threshold_edit(mzt_history_pane *pane) {
    pane->thresh_field = MZT_THRESH_NONE;
    pane->thresh_box = (gishur_box){0};
    pane->thresh_input_box = (gishur_box){0};
    p6_text_input_set_focused(&pane->thresh_input, false, 0ULL);
}

static void close_scrob_threshold_drag(mzt_history_pane *pane) {
    pane->thresh_drag_armed = false;
    pane->thresh_drag_active = false;
    pane->thresh_drag_field = MZT_THRESH_NONE;
}

static bool parse_scrob_threshold_int(const char *text, int min_val, int max_val, int *out_val) {
    if (text == NULL || out_val == NULL) {
        return false;
    }
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') {
        ++text;
    }
    const char *end = text + strlen(text);
    while (end > text && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
        --end;
    }
    if (text == end) {
        return false;
    }
    int acc = 0;
    bool overflow = false;
    for (const char *p = text; p < end; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        int digit = *p - '0';
        if (acc > (max_val - digit) / 10) {
            overflow = true;
        } else {
            acc = acc * 10 + digit;
        }
    }
    if (overflow || acc < min_val || acc > max_val) {
        return false;
    }
    *out_val = acc;
    return true;
}

bool mzt_ui_sync_scrob_threshold(mzt_ui *ui, mzt_history_pane *pane, const mzt_ipc_state *st) {
    if (ui == NULL || pane == NULL) {
        return false;
    }
    if (pane->thresh_field == MZT_THRESH_NONE && !pane->thresh_drag_armed) {
        return false;
    }
    if (!scrob_threshold_editable(st) || mzt_ui_active_history_subtab(ui) != 1 ||
        st->connection_generation != pane->thresh_connection ||
        (st->conn != MZT_CONN_DEMO && ui->live_seen_scrobble_rev != st->scrobble_push_rev)) {
        close_scrob_threshold_edit(pane);
        close_scrob_threshold_drag(pane);
        pane->thresh_wheel_accum = 0.0;
        pane->thresh_wheel_field = MZT_THRESH_NONE;
        mzt_ui_set_notice_ex(ui, "Threshold edit cancelled. Check scrobbler settings and try again.",
                             true, false, 5000);
        return false;
    }
    int cur_pct = mzt_scrob_threshold_percent(st);
    int cur_secs = mzt_scrob_threshold_seconds(st);
    if (cur_pct != pane->thresh_orig_percent || cur_secs != pane->thresh_orig_seconds) {
        close_scrob_threshold_edit(pane);
        close_scrob_threshold_drag(pane);
        pane->thresh_wheel_accum = 0.0;
        pane->thresh_wheel_field = MZT_THRESH_NONE;
        mzt_ui_set_notice_ex(ui, "Threshold changed externally. Review the current values and try again.",
                             true, false, 5000);
        return false;
    }
    pane->thresh_revision = st->scrobblers_revision;
    pane->thresh_push_rev = st->scrobble_push_rev;
    return true;
}

void mzt_ui_cancel_scrob_threshold(mzt_ui *ui, SDL_Window *win) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL) {
        return;
    }
    bool had_edit = (pane->thresh_field != MZT_THRESH_NONE || pane->thresh_input.focused);
    bool had_drag = pane->thresh_drag_armed;
    if (had_edit) {
        close_scrob_threshold_edit(pane);
        if (win != NULL) {
            mzt_sync_text_input_mode(ui, win);
        }
    }
    if (had_drag) {
        close_scrob_threshold_drag(pane);
        if (win != NULL) {
            (void)SDL_CaptureMouse(false);
        }
        mzt_ui_sync_cursor(ui, 0);
    }
}

void mzt_ui_cancel_scrob_threshold_drag(mzt_ui *ui, SDL_Window *win) {
    if (ui == NULL) {
        return;
    }
    bool had_drag = ui->history_view.thresh_drag_armed || ui->history_modal.thresh_drag_armed;
    close_scrob_threshold_drag(&ui->history_view);
    close_scrob_threshold_drag(&ui->history_modal);
    ui->history_view.thresh_wheel_accum = 0.0;
    ui->history_view.thresh_wheel_field = MZT_THRESH_NONE;
    ui->history_modal.thresh_wheel_accum = 0.0;
    ui->history_modal.thresh_wheel_field = MZT_THRESH_NONE;
    if (had_drag) {
        if (win != NULL) {
            (void)SDL_CaptureMouse(false);
        }
        mzt_ui_sync_cursor(ui, 0);
    }
}

typedef enum scrob_thresh_commit_outcome {
    THRESH_COMMIT_NONE = 0,
    THRESH_COMMIT_UNCHANGED,
    THRESH_COMMIT_SENT_DEMO,
    THRESH_COMMIT_SENT_LIVE,
    THRESH_COMMIT_ERROR,
} scrob_thresh_commit_outcome;

static scrob_thresh_commit_outcome commit_scrob_threshold_internal(mzt_ui *ui, mzt_ipc *ipc,
                                                                   SDL_Window *win) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL || pane->thresh_field == MZT_THRESH_NONE) {
        return THRESH_COMMIT_NONE;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (!mzt_ui_sync_scrob_threshold(ui, pane, st)) {
        if (win != NULL) {
            mzt_sync_text_input_mode(ui, win);
        }
        return THRESH_COMMIT_ERROR;
    }
    bool is_pct = pane->thresh_field == MZT_THRESH_PERCENT;
    int lo = is_pct ? MZT_SCROB_THRESH_PCT_MIN : MZT_SCROB_THRESH_SECS_MIN;
    int hi = is_pct ? MZT_SCROB_THRESH_PCT_MAX : MZT_SCROB_THRESH_SECS_MAX;
    int parsed = 0;
    const char *raw = p6_text_input_text(&pane->thresh_input);
    if (!parse_scrob_threshold_int(raw, lo, hi, &parsed)) {
        mzt_ui_set_notice_ex(ui,
                             is_pct ? "Enter a whole percentage from 1 to 100."
                                    : "Enter whole seconds from 1 to 3600.",
                             true, false, 5000);
        mzt_ui_cancel_scrob_threshold(ui, win);
        return THRESH_COMMIT_ERROR;
    }
    int next_pct = is_pct ? parsed : pane->thresh_orig_percent;
    int next_secs = is_pct ? pane->thresh_orig_seconds : parsed;
    bool changed = (next_pct != pane->thresh_orig_percent || next_secs != pane->thresh_orig_seconds);
    bool is_demo = (st != NULL && st->conn == MZT_CONN_DEMO);
    mzt_ui_cancel_scrob_threshold(ui, win);
    if (!changed) {
        return THRESH_COMMIT_UNCHANGED;
    }
    if (ipc == NULL || !mzt_ipc_scrobblers_set_threshold(ipc, next_pct, next_secs)) {
        mzt_ui_set_notice_ex(ui, "Could not send the threshold update.", true, false, 5000);
        return THRESH_COMMIT_ERROR;
    }
    return is_demo ? THRESH_COMMIT_SENT_DEMO : THRESH_COMMIT_SENT_LIVE;
}

void mzt_ui_commit_scrob_threshold(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    (void)commit_scrob_threshold_internal(ui, ipc, win);
}

bool mzt_ui_begin_scrob_threshold_edit(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win,
                                       mzt_scrob_thresh_field field) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL || (field != MZT_THRESH_PERCENT && field != MZT_THRESH_SECONDS)) {
        return false;
    }
    if (pane->thresh_field == field && pane->thresh_input.focused) {
        return true;
    }
    if (pane->inline_row >= 0) {
        mzt_ui_commit_scrob_inline(ui, ipc, win);
    }
    if (pane->thresh_field != MZT_THRESH_NONE) {
        if (commit_scrob_threshold_internal(ui, ipc, win) == THRESH_COMMIT_SENT_LIVE) {
            return false;
        }
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (!scrob_threshold_frame_current(ui, pane, st)) {
        mzt_ui_set_notice_ex(ui, "Scrobblers changed. Check the threshold and try again.",
                             true, false, 5000);
        return false;
    }
    mzt_blur_all_text_inputs(ui);
    ui->player_focus = 0;
    pane->thresh_field = field;
    pane->thresh_connection = st->connection_generation;
    pane->thresh_revision = st->scrobblers_revision;
    pane->thresh_push_rev = st->scrobble_push_rev;
    pane->thresh_orig_percent = mzt_scrob_threshold_percent(st);
    pane->thresh_orig_seconds = mzt_scrob_threshold_seconds(st);
    pane->thresh_box = (field == MZT_THRESH_PERCENT) ? pane->thresh_pct_box : pane->thresh_secs_box;
    char num_buf[16];
    snprintf(num_buf, sizeof(num_buf), "%d",
             field == MZT_THRESH_PERCENT ? pane->thresh_orig_percent : pane->thresh_orig_seconds);
    (void)p6_text_input_set_text(&pane->thresh_input, num_buf);
    p6_text_input_select_all(&pane->thresh_input);
    p6_text_input_set_focused(&pane->thresh_input, true, (uint64_t)mzt_now_ms());
    if (win != NULL) {
        mzt_sync_text_input_mode(ui, win);
    }
    return true;
}

static void step_scrob_threshold_draft(mzt_history_pane *pane, int delta) {
    bool is_pct = pane->thresh_field == MZT_THRESH_PERCENT;
    int lo = is_pct ? MZT_SCROB_THRESH_PCT_MIN : MZT_SCROB_THRESH_SECS_MIN;
    int hi = is_pct ? MZT_SCROB_THRESH_PCT_MAX : MZT_SCROB_THRESH_SECS_MAX;
    int cur = is_pct ? pane->thresh_orig_percent : pane->thresh_orig_seconds;
    (void)parse_scrob_threshold_int(p6_text_input_text(&pane->thresh_input), lo, hi, &cur);
    int next = thresh_clamp(cur + delta, lo, hi);
    char num_buf[16];
    snprintf(num_buf, sizeof(num_buf), "%d", next);
    (void)p6_text_input_set_text(&pane->thresh_input, num_buf);
    p6_text_input_select_all(&pane->thresh_input);
}

bool mzt_ui_handle_scrob_threshold_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win,
                                       SDL_Keycode key, SDL_Keymod mod) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL || pane->thresh_field == MZT_THRESH_NONE || !pane->thresh_input.focused) {
        return false;
    }
    if (key == SDLK_ESCAPE) {
        if (pane->thresh_input.preedit_len > 0U) {
            p6_text_input_clear_preedit(&pane->thresh_input);
        } else {
            mzt_ui_cancel_scrob_threshold(ui, win);
        }
        return true;
    }
    if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
        mzt_ui_commit_scrob_threshold(ui, ipc, win);
        return true;
    }
    if (key == SDLK_TAB) {
        mzt_scrob_thresh_field prev_field = pane->thresh_field;
        bool shift = (mod & SDL_KMOD_SHIFT) != 0;
        scrob_thresh_commit_outcome out = commit_scrob_threshold_internal(ui, ipc, win);
        if (out == THRESH_COMMIT_UNCHANGED || out == THRESH_COMMIT_SENT_DEMO) {
            if (!shift && prev_field == MZT_THRESH_PERCENT) {
                (void)mzt_ui_begin_scrob_threshold_edit(ui, ipc, win, MZT_THRESH_SECONDS);
            } else if (shift && prev_field == MZT_THRESH_SECONDS) {
                (void)mzt_ui_begin_scrob_threshold_edit(ui, ipc, win, MZT_THRESH_PERCENT);
            }
        }
        return true;
    }
    if (key == SDLK_UP || key == SDLK_DOWN || key == SDLK_PAGEUP || key == SDLK_PAGEDOWN) {
        int step = (key == SDLK_PAGEUP || key == SDLK_PAGEDOWN || (mod & SDL_KMOD_SHIFT) != 0) ? 10 : 1;
        int dir = (key == SDLK_UP || key == SDLK_PAGEUP) ? 1 : -1;
        step_scrob_threshold_draft(pane, dir * step);
        return true;
    }
    mzt_text_geom_ctx gctx;
    p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_CAPTION);
    float vw_in = pane->thresh_input_box.width > 1.0f ? pane->thresh_input_box.width : 48.0f;
    bool changed = false;
    (void)p6_text_input_handle_key(&pane->thresh_input, key, mod,
                                   (uint64_t)mzt_now_ms(), vw_in, &geom, &changed);
    if (win != NULL) {
        mzt_sync_text_input_mode(ui, win);
    }
    return true;
}

bool mzt_ui_handle_scrob_threshold_motion(mzt_ui *ui, const mzt_ipc_state *st,
                                          SDL_Window *win, float mx, bool lmb_held) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL || !pane->thresh_drag_armed) {
        return false;
    }
    if (!lmb_held) {
        mzt_ui_cancel_scrob_threshold_drag(ui, win);
        return false;
    }
    if (!mzt_ui_sync_scrob_threshold(ui, pane, st)) {
        if (win != NULL) {
            (void)SDL_CaptureMouse(false);
        }
        mzt_ui_sync_cursor(ui, 0);
        return true;
    }
    float dx = mx - pane->thresh_drag_start_x;
    if (!pane->thresh_drag_active && fabsf(dx) >= 4.0f) {
        pane->thresh_drag_active = true;
    }
    if (pane->thresh_drag_active) {
        bool is_pct = pane->thresh_drag_field == MZT_THRESH_PERCENT;
        bool fine = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
        float px_per_unit = fine ? 4.0f : 2.0f;
        float units = dx / px_per_unit;
        if (units < -4000.0f) {
            units = -4000.0f;
        } else if (units > 4000.0f) {
            units = 4000.0f;
        }
        int delta = (int)lroundf(units);
        int lo = is_pct ? MZT_SCROB_THRESH_PCT_MIN : MZT_SCROB_THRESH_SECS_MIN;
        int hi = is_pct ? MZT_SCROB_THRESH_PCT_MAX : MZT_SCROB_THRESH_SECS_MAX;
        pane->thresh_drag_preview = thresh_clamp(pane->thresh_drag_start_val + delta, lo, hi);
        mzt_ui_sync_cursor(ui, 1);
    }
    return true;
}

bool mzt_ui_handle_scrob_threshold_mouse_up(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL || !pane->thresh_drag_armed) {
        return false;
    }
    if (win != NULL) {
        (void)SDL_CaptureMouse(false);
    }
    mzt_ui_sync_cursor(ui, 0);
    bool was_active = pane->thresh_drag_active;
    mzt_scrob_thresh_field field = pane->thresh_drag_field;
    int preview = pane->thresh_drag_preview;
    int start_val = pane->thresh_drag_start_val;
    int orig_pct = pane->thresh_orig_percent;
    int orig_secs = pane->thresh_orig_seconds;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (!mzt_ui_sync_scrob_threshold(ui, pane, st)) {
        return true;
    }
    close_scrob_threshold_drag(pane);
    if (!was_active) {
        (void)mzt_ui_begin_scrob_threshold_edit(ui, ipc, win, field);
        return true;
    }
    if (preview != start_val) {
        int next_pct = (field == MZT_THRESH_PERCENT) ? preview : orig_pct;
        int next_secs = (field == MZT_THRESH_SECONDS) ? preview : orig_secs;
        if (ipc == NULL || !mzt_ipc_scrobblers_set_threshold(ipc, next_pct, next_secs)) {
            mzt_ui_set_notice_ex(ui, "Could not send the threshold update.", true, false, 5000);
        }
    }
    return true;
}

bool mzt_ui_handle_scrob_threshold_wheel(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win,
                                         float mx, float my, float wheel_y) {
    mzt_history_pane *pane = ui != NULL ? mzt_ui_active_history_pane(ui) : NULL;
    if (pane == NULL || mzt_ui_active_history_subtab(ui) != 1) {
        return false;
    }
    mzt_scrob_thresh_field field = MZT_THRESH_NONE;
    if (pane->thresh_pct_box.width > 0.0f && mzt_point_in_box(mx, my, &pane->thresh_pct_box)) {
        field = MZT_THRESH_PERCENT;
    } else if (pane->thresh_secs_box.width > 0.0f && mzt_point_in_box(mx, my, &pane->thresh_secs_box)) {
        field = MZT_THRESH_SECONDS;
    } else {
        return false;
    }
    if (pane->thresh_drag_armed || !pane->thresh_editable || !isfinite(wheel_y)) {
        return true;
    }
    if (pane->thresh_wheel_field != field) {
        pane->thresh_wheel_field = field;
        pane->thresh_wheel_accum = 0.0;
    }
    pane->thresh_wheel_accum += (double)wheel_y;
    double adjusted = pane->thresh_wheel_accum + (pane->thresh_wheel_accum >= 0.0 ? 1e-6 : -1e-6);
    if (adjusted < -4000.0) {
        adjusted = -4000.0;
    } else if (adjusted > 4000.0) {
        adjusted = 4000.0;
    }
    int steps = (int)trunc(adjusted);
    if (steps == 0) {
        return true;
    }
    pane->thresh_wheel_accum -= (double)steps;
    if (fabs(pane->thresh_wheel_accum) < 1e-5) {
        pane->thresh_wheel_accum = 0.0;
    }
    if (pane->thresh_field == field && pane->thresh_input.focused) {
        step_scrob_threshold_draft(pane, steps);
        return true;
    }
    if (pane->thresh_field != MZT_THRESH_NONE) {
        scrob_thresh_commit_outcome out = commit_scrob_threshold_internal(ui, ipc, win);
        if (out == THRESH_COMMIT_SENT_LIVE || out == THRESH_COMMIT_ERROR) {
            return true;
        }
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (!scrob_threshold_frame_current(ui, pane, st)) {
        pane->thresh_wheel_accum = 0.0;
        mzt_ui_set_notice_ex(ui, "Scrobblers changed. Check the threshold and try again.",
                             true, false, 5000);
        return true;
    }
    if (pane->inline_row >= 0) {
        mzt_ui_commit_scrob_inline(ui, ipc, win);
    }
    int cur_pct = mzt_scrob_threshold_percent(st);
    int cur_secs = mzt_scrob_threshold_seconds(st);
    mzt_ipc_scrobble_wheel_target(ipc, &cur_pct, &cur_secs);
    int next_pct = (field == MZT_THRESH_PERCENT)
        ? thresh_clamp(cur_pct + steps, MZT_SCROB_THRESH_PCT_MIN, MZT_SCROB_THRESH_PCT_MAX)
        : cur_pct;
    int next_secs = (field == MZT_THRESH_SECONDS)
        ? thresh_clamp(cur_secs + steps, MZT_SCROB_THRESH_SECS_MIN, MZT_SCROB_THRESH_SECS_MAX)
        : cur_secs;
    if (next_pct != cur_pct || next_secs != cur_secs) {
        if (ipc == NULL || !mzt_ipc_scrobblers_set_threshold(ipc, next_pct, next_secs)) {
            mzt_ui_set_notice_ex(ui, "Could not send the threshold update.", true, false, 5000);
        }
    }
    return true;
}

bool mzt_history_rows_current(const mzt_ui *ui, const mzt_history_pane *pane, const mzt_ipc_state *st) {
    return pane != NULL && st != NULL && st->conn == MZT_CONN_CONNECTED && st->history_loaded &&
        !ui->live_history_dirty && mzt_ui_active_history_subtab(ui) == 0 &&
        ui->live_history_surface == history_surface(ui) && ui->live_history_subtab == 0 &&
        ui->live_history_connection == st->connection_generation &&
        ui->live_seen_scrobble_rev == st->scrobble_push_rev &&
        pane->drawn_query_serial == st->history_query_serial;
}

bool mzt_ui_handle_history_selection_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Keycode key, SDL_Keymod mod) {
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    if (pane == NULL) return false;

    bool select_all = key == SDLK_A && (mod & SDL_KMOD_CTRL) != 0;
    bool play = key == SDLK_RETURN || key == SDLK_KP_ENTER;
    bool navigate = key == SDLK_UP || key == SDLK_DOWN || key == SDLK_HOME || key == SDLK_END ||
                    key == SDLK_PAGEUP || key == SDLK_PAGEDOWN;
    if (mzt_ui_active_history_subtab(ui) != 0) return select_all || play || navigate;
    if (!select_all && !play && !navigate) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!mzt_history_rows_current(ui, pane, st) || st->history_count == 0U) return true;

    size_t focus = 0U;
    bool has_focus = ush_selection_focus(pane->selection, &focus);
    if (play) {
        if (ui->active_modal == MZT_MODAL_NONE && focus < st->history_count) {
            const mzt_track *track = &st->history_rows[focus].track;
            if (track->path[0] != '\0') (void)mzt_ipc_play_file(ipc, track->path);
        }
        return true;
    }
    if (select_all) {
        (void)ush_selection_select_all(pane->selection, st->history_count);
        return true;
    }

    mzt_history_scroll *scroll = &pane->tabs[0];
    int row_height = ui->layout.history_row_height >= 18 ? ui->layout.history_row_height : 20;
    int page = (int)fmax(1.0, floor((double)scroll->viewport.height / (double)row_height));
    int target = (int)focus;
    switch (key) {
    case SDLK_HOME: target = 0; break;
    case SDLK_END: target = (int)st->history_count - 1; break;
    case SDLK_DOWN: target += has_focus ? 1 : 0; break;
    case SDLK_UP: target--; break;
    case SDLK_PAGEDOWN: target += has_focus ? page : page - 1; break;
    case SDLK_PAGEUP: target -= page; break;
    default: break;
    }
    if (target < 0) target = 0;
    if ((size_t)target >= st->history_count) target = (int)st->history_count - 1;
    uint32_t mods = (mod & SDL_KMOD_SHIFT) != 0 ? USH_MOD_SHIFT : USH_MOD_NONE;
    if (ush_selection_click(pane->selection, (size_t)target, st->history_count, mods) == USH_OK) {
        double top = (double)target * (double)row_height;
        scroll->y = fmin(fmax(scroll->y, top + (double)row_height - (double)scroll->viewport.height), top);
        mzt_smooth_cancel(&scroll->smooth);
    }
    return true;
}

static void history_scrobble_selected(mzt_ui *ui, mzt_history_pane *pane, const mzt_ipc_state *st, mzt_ipc *ipc) {
    size_t n = 0U;
    const size_t *rows = mzt_history_rows_current(ui, pane, st) ? ush_selection_indices(pane->selection, &n) : NULL;
    if (n == 0U) {
        mzt_ui_set_notice(ui, "Select one or more loaded listens to scrobble.");
        return;
    }

    if (st->backlog_pending) return;
    if (!mzt_hist_dest_current(ui, st) || st->scrobbler_removal_pending || st->scrobbler_toggles_pending ||
        st->history_read != MZT_READ_READY || strcmp(st->history_generation, st->store_generation)) {
        mzt_ui_set_notice_ex(ui, "Refresh History before queuing listens.", true, false, 5000);
        return;
    }

    if (st->history_requires_upgrade && st->history_generation[0]) {
        mzt_ui_set_notice_ex(ui, "Update the runtime before queuing local listens.", true, false, 5000);
        return;
    }
    size_t count = pane->destination_count ? (size_t)pane->destination_count : st->scrobbler_count;
    const char **destinations = count ? calloc(count, sizeof(*destinations)) : NULL;
    size_t enabled = 0;
    for (size_t i = 0; destinations && i < count; ++i) {
        const char *id = pane->destination_count ? pane->destinations[i] : st->scrobblers[i].id;
        const mzt_scrobbler_dest *dest = mzt_scrobbler_target(st, id);
        if (!dest) {
            free(destinations);
            mzt_ui_set_notice_ex(ui, "Check the selected destinations and refresh.", true, false, 5000);
            return;
        }
        if (dest->enabled) destinations[enabled++] = id;
    }
    if (count && !destinations) {
        mzt_ui_set_notice_ex(ui, "Could not prepare selected listens.", true, false, 5000);
    } else if (!enabled) {
        mzt_ui_set_notice(ui, "Choose an enabled scrobble destination.");
    } else if (!mzt_ipc_history_scrobble_selected(ipc, rows, n, destinations, enabled)) {
        mzt_ui_set_notice_ex(ui, "Could not queue the selection. Choose only local listens and refresh.", true, false, 5000);
    }
    free(destinations);
}

void mzt_ui_finish_history_forget(mzt_ui *ui, mzt_ipc *ipc, bool confirm) {
    if (confirm) {
        const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
        const mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
        const mzt_history_row *row = NULL;
        if (mzt_history_rows_current(ui, pane, st) &&
            ui->forget_connection_generation == st->connection_generation &&
            ui->forget_query_serial == st->history_query_serial) {
            for (size_t i = 0; i < st->history_count; ++i) {
                if (st->history_rows[i].id == ui->forget_target_id) {
                    row = &st->history_rows[i];
                    break;
                }
            }
        }
        if (row == NULL) {
            mzt_ui_set_notice(ui, "The selected listen is no longer loaded. Select it again.");
        } else if (!mzt_ipc_history_forget_behavior(ipc, row, ui->forget_include_imported)) {
            mzt_ui_set_notice_ex(ui, "Could not send the forget request.", true, false, 5000);
        }
    }
    ui->forget_target_id = 0;
    ui->active_modal = ui->forget_return_modal;
    mzt_ui_cancel_modal_sb_drags(ui);
}

bool mzt_ui_handle_history_hit(mzt_ui *ui, const mzt_hist_hit *hit, const mzt_ipc_state *st,
                               mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || hit == NULL) return false;
    mzt_history_pane *pane = mzt_ui_active_history_pane(ui);
    if (hit->kind >= MZT_HHIT_SCROB_TOGGLE && hit->kind <= MZT_HHIT_SCROB_REMOVE) {
        if (pane == NULL || st == NULL || mzt_ui_active_history_subtab(ui) != 1 ||
            hit->index < 0 || (size_t)hit->index >= st->scrobbler_count ||
            pane->drawn_scrobblers_revision != st->scrobblers_revision ||
            (st->conn != MZT_CONN_DEMO && ui->live_seen_scrobble_rev != st->scrobble_push_rev) ||
            !mzt_scrobbler_target(st, st->scrobblers[hit->index].id)) {
            mzt_ui_set_notice_ex(ui, "Scrobblers changed. Check the server and try again.", true, false, 5000);
            return true;
        }
    }
    if (hit->kind == MZT_HHIT_SCROB_TEST || hit->kind == MZT_HHIT_SCROB_TOGGLE ||
        hit->kind == MZT_HHIT_SCROB_CREDENTIAL_ACTION || hit->kind == MZT_HHIT_SCROB_OFFLINE) {
        mzt_ui_commit_scrob_inline(ui, ipc, win);
    }
    if (hit->kind != MZT_HHIT_SCROB_THRESH_PCT && hit->kind != MZT_HHIT_SCROB_THRESH_SECS) {
        if (hit->kind == MZT_HHIT_SCROB_REMOVE) {
            mzt_ui_cancel_scrob_threshold(ui, win);
        } else if (pane != NULL && pane->thresh_field != MZT_THRESH_NONE) {
            mzt_ui_commit_scrob_threshold(ui, ipc, win);
        }
    }
    switch (hit->kind) {
    case MZT_HHIT_TAB_LOG:
    case MZT_HHIT_TAB_SCROB:
        mzt_ui_commit_scrob_inline(ui, ipc, win);
        if (pane != NULL) mzt_smooth_cancel(&pane->tabs[mzt_ui_active_history_subtab(ui)].smooth);
        int tab = hit->kind == MZT_HHIT_TAB_LOG ? 0 : 1;
        if (pane == &ui->history_modal) ui->history_modal_subtab = tab;
        else ui->history_subtab = tab;
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_HISTORY_DEST);
        ui->hist_dest_popover_open = false;
        mzt_ui_sync_history(ui, ipc, mzt_now_ms());
        return true;
    case MZT_HHIT_DEST_BTN:
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_HISTORY_DEST);
        ui->hist_dest_popover_open = !ui->hist_dest_popover_open;
        if (ui->hist_dest_popover_open) {
            ui->popup_hist_dest_rect.x = hit->rect.x;
            ui->popup_hist_dest_rect.y = hit->rect.y + hit->rect.height + 4.0f;
            ui->popup_hist_dest_rect.visible = true;
        }
        return true;
    case MZT_HHIT_ROW:
        if (mzt_history_rows_current(ui, pane, st) && hit->index >= 0) {
            SDL_Keymod mod = SDL_GetModState();
            uint32_t mods = 0U;
            if ((mod & SDL_KMOD_SHIFT) != 0) mods |= USH_MOD_SHIFT;
            if ((mod & SDL_KMOD_CTRL) != 0) mods |= USH_MOD_CTRL;
            (void)ush_selection_click(pane->selection, (size_t)hit->index, st->history_count, mods);
        }
        return true;
    case MZT_HHIT_BTN_SCROBBLE_SEL:
        history_scrobble_selected(ui, pane, st, ipc);
        return true;
    case MZT_HHIT_BTN_FORGET: {
        size_t index = 0U;
        if (mzt_history_rows_current(ui, pane, st) && ush_selection_count(pane->selection) == 1U &&
            ush_selection_focus(pane->selection, &index) && index < st->history_count &&
            ush_selection_contains(pane->selection, index) && st->history_rows[index].id > 0 &&
            st->history_rows[index].track.path[0] != '\0') {
            const mzt_history_row *row = &st->history_rows[index];
            ui->forget_target_id = row->id;
            ui->forget_include_imported = false;
            ui->forget_query_serial = st->history_query_serial;
            ui->forget_connection_generation = st->connection_generation;
            ui->forget_return_modal = ui->active_modal;
            cat_copy(ui->forget_target_title, sizeof(ui->forget_target_title), row->track.title);
            cat_copy(ui->forget_target_artist, sizeof(ui->forget_target_artist), row->track.artist);
            ui->active_modal = MZT_MODAL_CONFIRM_FORGET;
        } else {
            mzt_ui_set_notice(ui, "Select one loaded listen with a track path.");
        }
        return true;
    }
    case MZT_HHIT_BTN_RETRY:
    case MZT_HHIT_BTN_CLEAR_BACKLOG:
        history_backlog(ui, st, ipc, hit->kind == MZT_HHIT_BTN_RETRY);
        return true;
    case MZT_HHIT_BTN_REFRESH:
        ui->live_history_dirty = true;
        mzt_ui_sync_history(ui, ipc, mzt_now_ms());
        return true;
    case MZT_HHIT_SCROB_TOGGLE:
        (void)mzt_ipc_toggle_scrobbler(ipc, st->scrobblers[hit->index].id);
        return true;
    case MZT_HHIT_SCROB_NAME:
    case MZT_HHIT_SCROB_URL:
        if (mzt_scrobbler_inline_editable(&st->scrobblers[hit->index])) {
            int field = hit->kind == MZT_HHIT_SCROB_NAME ? 0 : 1;
            if (pane->inline_row == hit->index && pane->inline_field == field) {
                p6_text_input_set_focused(&pane->inline_input, true, (uint64_t)SDL_GetTicks());
                if (pane->inline_box.width > 1.0f) {
                    mzt_text_geom_ctx gctx;
                    p6_text_geom geom = mzt_make_text_geom(&gctx, ui, field == 0 ? STYLE_SMALL_BOLD : STYLE_SMALL);
                    bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                    (void)p6_text_input_mouse_down(&pane->inline_input, ui->mouse_x - pane->inline_box.x,
                                                   pane->inline_box.width, shift, (uint64_t)mzt_now_ms(), &geom);
                }
                mzt_sync_text_input_mode(ui, win);
                return true;
            }
            mzt_ui_commit_scrob_inline(ui, ipc, win);
            open_scrob_inline(ui, pane, st, hit->index, field);
            pane->inline_box = hit->rect;
            mzt_sync_text_input_mode(ui, win);
        }
        return true;
    case MZT_HHIT_SCROB_TEST:
        if (ipc != NULL && st != NULL && hit->index >= 0 && (size_t)hit->index < st->scrobbler_count) {
            (void)mzt_ipc_scrobbler_test(ipc, st->scrobblers[hit->index].id);
        }
        return true;
    case MZT_HHIT_SCROB_CREDENTIAL_ACTION:
        if (st != NULL && hit->index >= 0 && (size_t)hit->index < st->scrobbler_count) {
            const mzt_scrobbler_dest *dest = &st->scrobblers[hit->index];
            char id[580], args[700];
            if (!mzt_json_quote(dest->id, id, sizeof(id))) return true;
            snprintf(args, sizeof(args), "{\"action\":\"%s\",\"id\":%s,\"backend\":\"%s\"}",
                hit->aux ? "adopt" : "resume", id, st->ext_vault.unlocked ? "passphrase" : "keyring");
            (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "scrobbler-credential-action", args);
        }
        return true;
    case MZT_HHIT_SCROB_CREDS:
        if (st != NULL && hit->index >= 0 && (size_t)hit->index < st->scrobbler_count) {
            mzt_ui_commit_scrob_inline(ui, ipc, win);
            mzt_dialogs_open_scrobble_creds(ui, &st->scrobblers[hit->index], ipc, win);
        }
        return true;
    case MZT_HHIT_SCROB_REMOVE:
        if (ipc == NULL) return true;
        if (mzt_scrobbler_removal_target(st, st->scrobblers[hit->index].id) != NULL) {
            mzt_ui_cancel_scrob_inline(ui, win);
            mzt_dialogs_confirm(ui, MZT_CONFIRM_REMOVE_SCROBBLER, NULL, ipc, win);
            ui->dlg.confirm_scrobbler = st->scrobblers[hit->index];
        }
        return true;
    case MZT_HHIT_SCROB_ADD:
        mzt_ui_commit_scrob_inline(ui, ipc, win);
        mzt_dialogs_open_scrobble_creds(ui, NULL, ipc, win);
        return true;
    case MZT_HHIT_SCROB_OFFLINE:
        (void)mzt_ipc_toggle_scrobbler(ipc, NULL);
        return true;
    case MZT_HHIT_SCROB_LASTFM_API: {
        const mzt_scrobbler_dest *lfm = NULL;
        if (st != NULL) {
            for (size_t i = 0U; i < st->scrobbler_count; ++i) {
                if (strcmp(st->scrobblers[i].kind, "lastfm") == 0 ||
                    strcmp(st->scrobblers[i].id, "lastfm") == 0) {
                    lfm = &st->scrobblers[i];
                    break;
                }
            }
        }
        mzt_ui_commit_scrob_inline(ui, ipc, win);
        mzt_dialogs_open_scrobble_creds(ui, lfm, ipc, win);
        return true;
    }
    case MZT_HHIT_BF_SVC:
        ui->scrobbler_backfill_svc_idx = (ui->scrobbler_backfill_svc_idx + 1) % 2;
        return true;
    case MZT_HHIT_BF_START:
        if (ipc != NULL) {
            (void)mzt_ipc_scrobbler_backfill_start(ipc, ui->scrobbler_backfill_svc_idx == 0 ? "listenbrainz" : "lastfm");
        }
        return true;
    case MZT_HHIT_BF_CANCEL:
        if (ipc != NULL) (void)mzt_ipc_scrobbler_backfill_cancel(ipc);
        return true;
    case MZT_HHIT_BF_RESET:
        if (ipc != NULL) {
            (void)mzt_ipc_scrobbler_backfill_reset(ipc, ui->scrobbler_backfill_svc_idx == 0 ? "listenbrainz" : "lastfm");
        }
        return true;
    case MZT_HHIT_SCROB_THRESH_PCT:
    case MZT_HHIT_SCROB_THRESH_SECS: {
        mzt_scrob_thresh_field field = (hit->kind == MZT_HHIT_SCROB_THRESH_PCT)
            ? MZT_THRESH_PERCENT : MZT_THRESH_SECONDS;
        if (pane == NULL) {
            return true;
        }
        if (pane->thresh_field == field && pane->thresh_input.focused) {
            if (pane->thresh_input_box.width > 1.0f) {
                bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_CAPTION);
                (void)p6_text_input_mouse_down(&pane->thresh_input, ui->mouse_x - pane->thresh_input_box.x,
                                               pane->thresh_input_box.width, shift,
                                               (uint64_t)mzt_now_ms(), &geom);
            }
            if (win != NULL) {
                mzt_sync_text_input_mode(ui, win);
            }
            return true;
        }
        if (pane->inline_row >= 0) {
            mzt_ui_commit_scrob_inline(ui, ipc, win);
        }
        if (pane->thresh_field != MZT_THRESH_NONE) {
            if (commit_scrob_threshold_internal(ui, ipc, win) == THRESH_COMMIT_SENT_LIVE) {
                return true;
            }
        }
        if (!scrob_threshold_frame_current(ui, pane, st)) {
            mzt_ui_set_notice_ex(ui, "Scrobblers changed. Check the threshold and try again.",
                                 true, false, 5000);
            return true;
        }
        pane->thresh_connection = st->connection_generation;
        pane->thresh_revision = st->scrobblers_revision;
        pane->thresh_push_rev = st->scrobble_push_rev;
        pane->thresh_orig_percent = mzt_scrob_threshold_percent(st);
        pane->thresh_orig_seconds = mzt_scrob_threshold_seconds(st);
        pane->thresh_drag_armed = true;
        pane->thresh_drag_active = false;
        pane->thresh_drag_field = field;
        pane->thresh_drag_start_x = ui->mouse_x;
        pane->thresh_drag_start_y = ui->mouse_y;
        pane->thresh_drag_start_val = (field == MZT_THRESH_PERCENT)
            ? pane->thresh_orig_percent : pane->thresh_orig_seconds;
        pane->thresh_drag_preview = pane->thresh_drag_start_val;
        if (win != NULL) {
            (void)SDL_CaptureMouse(true);
        }
        return true;
    }
    default:
        return false;
    }
}
