#include "ui_internal.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Dialog action IDs stored in dynamic hit entries (mzt_dlg_hit.action_id). */
enum {
    DACT_NONE = 0,

    /* 1. Source Directories */
    DACT_SRC_ADD,
    DACT_SRC_REMOVE,
    DACT_SRC_SCAN,
    DACT_SRC_FORCE_RESCAN,
    DACT_SRC_CANCEL_SCAN,

    /* 2. Playback Profile */
    DACT_AUDIO_MODE_SHARED,
    DACT_AUDIO_MODE_BITPERFECT,
    DACT_AUDIO_SINK_SEL,
    DACT_AUDIO_SHARED_EP_SEL,
    DACT_AUDIO_SHARED_FALLBACK,
    DACT_AUDIO_SW_VOL,
    DACT_AUDIO_ALLOW_RESAMPLE,
    DACT_AUDIO_RELEASE_ON_PAUSE,
    DACT_AUDIO_DIRECT_DEV_SEL,
    DACT_AUDIO_DIRECT_TAKEOVER,
    DACT_AUDIO_AUTO_RELEASE,
    DACT_AUDIO_AUTO_REL_DEC,
    DACT_AUDIO_AUTO_REL_INC,
    DACT_AUDIO_READAHEAD_DEC,
    DACT_AUDIO_READAHEAD_INC,
    DACT_AUDIO_DEV_SEL,
    DACT_AUDIO_EXCLUSIVE,
    DACT_AUDIO_GAPLESS,
    DACT_AUDIO_RG_CYCLE,
    DACT_AUDIO_PREAMP_DEC,
    DACT_AUDIO_PREAMP_INC,
    DACT_AUDIO_BUF_DEC,
    DACT_AUDIO_BUF_INC,
    DACT_AUDIO_XFADE_DEC,
    DACT_AUDIO_XFADE_INC,
    DACT_AUDIO_RESAMPLE_CYCLE,
    DACT_AUDIO_APPLY,

    /* 3. Track Properties */
    DACT_PROPS_STAR_RATE,
    DACT_PROPS_STAR_CLEAR,
    DACT_PROPS_FLAG_SKIP,
    DACT_PROPS_FLAG_NEVER_RADIO,
    DACT_PROPS_FLAG_FAVORITE,
    DACT_PROPS_FLAG_NO_LEARN,

    /* 4. Stop After */
    DACT_STOP_MODE,
    DACT_STOP_COUNT_DEC,
    DACT_STOP_COUNT_INC,

    /* 5. Artwork Cache */
    DACT_ART_BUDGET_DEC,
    DACT_ART_BUDGET_INC,
    DACT_ART_BUDGET_AUTO,
    DACT_ART_BUDGET_SAVE,
    DACT_ART_CLEAR,

    /* 6. Radio Customization */
    DACT_RADIO_PROF_SEL,
    DACT_RADIO_EXPL_DEC,
    DACT_RADIO_EXPL_INC,
    DACT_RADIO_BATCH_DEC,
    DACT_RADIO_BATCH_INC,
    DACT_RADIO_REFILL_DEC,
    DACT_RADIO_REFILL_INC,
    DACT_RADIO_ANCHOR_CYCLE,
    DACT_RADIO_ADVENTUROUS,
    DACT_RADIO_SAVE,
    DACT_RADIO_START,
    DACT_RADIO_REFRESH,
    DACT_RADIO_STOP,

    /* 7. Taste Profile */
    DACT_TASTE_TAB,
    DACT_TASTE_EXCL_KIND,
    DACT_TASTE_EXCL_ADD,
    DACT_TASTE_EXCL_REMOVE,

    /* 8. Ranking Settings */
    DACT_RANK_DEC,
    DACT_RANK_INC,
    DACT_RANK_APPLY,
    DACT_RANK_RESET,

    /* 9. Genre Curation */
    DACT_GENRE_SELECT,
    DACT_GENRE_HIDE_TOGGLE,
    DACT_GENRE_ALIAS_APPLY,
    DACT_GENRE_RESET,

    /* 10. Audio Analysis */
    DACT_ANALYSIS_START,
    DACT_ANALYSIS_FORCE,
    DACT_ANALYSIS_CANCEL,

    /* 11. Semantic Search */
    DACT_SEMANTIC_RUN,
    DACT_SEMANTIC_PLAY,
    DACT_SEMANTIC_ENQUEUE,

    /* 12. Checkpoint Restore & Recovery Folder */
    DACT_CKPT_SAVE_FOLDER,
    DACT_CKPT_RESTORE,

    /* 13. Legacy Adoption */
    DACT_LEGACY_RATINGS,
    DACT_LEGACY_PLAYLISTS,
    DACT_LEGACY_RUN,

    /* 14. Link Roots */
    DACT_LINK_APPLY,

    /* 15. Keybindings */
    DACT_KB_TAB,
    DACT_KB_PROFILE,
    DACT_KB_SHOW_HINTS,
    DACT_KB_FOCUS_TOGGLE,
    DACT_KB_FOCUS_UP,
    DACT_KB_FOCUS_DOWN,
    DACT_KB_REBIND,
    DACT_KB_UNBIND,
    DACT_KB_RESET_ACTION,
    DACT_KB_RESET_ALL,

    /* 16. Import Playlist */
    DACT_PL_IMPORT_RUN,

    /* 17. Panel Order */
    DACT_PANEL_UP,
    DACT_PANEL_DOWN,
    DACT_PANEL_TOGGLE,
    DACT_PANEL_RESET,

    /* 18. Column Options */
    DACT_COL_TABLE_TAB,
    DACT_COL_TOGGLE,
    DACT_COL_UP,
    DACT_COL_DOWN,
    DACT_COL_WIDTH_DEC,
    DACT_COL_WIDTH_INC,
    DACT_COL_PRIO_CYCLE,
    DACT_COL_ART_SEP,
    DACT_COL_ART_INLINE,
    DACT_COL_RESET,

    /* 19. Playback Resume */
    DACT_RESUME_APPLY,
    DACT_RESUME_DISMISS,

    /* 20. Scrobbler Credentials / Add Destination */
    DACT_SCROB_KIND_SEL,
    DACT_SCROB_REVEAL,
    DACT_SCROB_LASTFM_AUTH,
    DACT_SCROB_SUBMIT,

    /* 21. Configure Track Information */
    DACT_TI_ALIGN,
    DACT_TI_SPACING_DEC,
    DACT_TI_SPACING_INC,
    DACT_TI_OVERFLOW,
    DACT_TI_FIELD_TOGGLE,
    DACT_TI_FIELD_UP,
    DACT_TI_FIELD_DOWN,
    DACT_TI_RESET,
};

/* Synthetic element IDs for dialog draw commands. */
enum {
    ID_DLG_SCRIM = 90000,
    ID_DLG_CARD,
    ID_DLG_HDR,
    ID_DLG_CLOSE,
    ID_DLG_BODY,
    ID_DLG_FOOTER,
    ID_DLG_ITEM_BASE = 90100,
};

static const char *const RG_MODES[3] = {"off", "track", "album"};
static const int RESAMPLE_RATES[6] = {0, 44100, 48000, 88200, 96000, 192000};
static const char *const ANCHOR_MODES[4] = {"seed", "artist", "taste", "queue"};
static const char *const ANCHOR_LABELS[4] = {"Seed Track", "Artist", "Taste Profile", "Queue Context"};
static const char *const SCROB_KINDS[3] = {"listenbrainz", "maloja", "custom"};
static const char *const SCROB_KIND_LABELS[3] = {"ListenBrainz", "Maloja", "Custom / Koito"};
static const char *const SCROB_KIND_DEFAULTS[3] = {
    "https://api.listenbrainz.org/1",
    "https://maloja.local/apis/mlj_1",
    "https://koito.local/apis/listenbrainz/1",
};
static const char *const TASTE_EXCL_KINDS[3] = {"artist", "genre", "track"};
static const char *const PANEL_NAMES[4] = {"Artists", "Albums", "Tracks", "Right Sidebar"};
static const char *const COL_TABLE_NAMES[4] = {"Tracks", "Queue", "Playlists", "Search"};

static double dlg_now_ms(void) {
    return (double)SDL_GetTicks();
}

static p6_key_event dlg_sdl_to_p6_key(SDL_Keycode key, SDL_Keymod mod) {
    p6_key_event ev = {P6_KEY_NONE, P6_MOD_NONE};
    if ((mod & SDL_KMOD_SHIFT) != 0) ev.mods |= P6_MOD_SHIFT;
    if ((mod & SDL_KMOD_CTRL) != 0) ev.mods |= P6_MOD_CTRL;
    if ((mod & SDL_KMOD_ALT) != 0) ev.mods |= P6_MOD_ALT;
    if ((mod & SDL_KMOD_GUI) != 0) ev.mods |= P6_MOD_SUPER;
    switch (key) {
    case SDLK_BACKSPACE: ev.key = P6_KEY_BACKSPACE; break;
    case SDLK_DELETE:    ev.key = P6_KEY_DELETE; break;
    case SDLK_LEFT:      ev.key = P6_KEY_LEFT; break;
    case SDLK_RIGHT:     ev.key = P6_KEY_RIGHT; break;
    case SDLK_HOME:      ev.key = P6_KEY_HOME; break;
    case SDLK_END:       ev.key = P6_KEY_END; break;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:  ev.key = P6_KEY_ENTER; break;
    case SDLK_ESCAPE:    ev.key = P6_KEY_ESCAPE; break;
    case SDLK_TAB:       ev.key = P6_KEY_TAB; break;
    case SDLK_A:         ev.key = P6_KEY_A; break;
    case SDLK_C:         ev.key = P6_KEY_C; break;
    case SDLK_X:         ev.key = P6_KEY_X; break;
    case SDLK_V:         ev.key = P6_KEY_V; break;
    default: break;
    }
    return ev;
}

static void dlg_hits_clear(mzt_dialog_state *d) {
    d->hit_count = 0;
}

static bool dlg_hits_push(mzt_dialog_state *d, mzt_dlg_hit_kind kind, const gishur_box *rect,
                          int action_id, int index, int aux) {
    if (d == NULL || rect == NULL) return false;
    if (d->hit_count >= d->hit_cap) {
        int ncap = d->hit_cap == 0 ? 64 : d->hit_cap * 2;
        mzt_dlg_hit *nh = (mzt_dlg_hit *)realloc(d->hits, (size_t)ncap * sizeof(*nh));
        if (nh == NULL) return false;
        d->hits = nh;
        d->hit_cap = ncap;
    }
    mzt_dlg_hit *h = &d->hits[d->hit_count++];
    h->kind = kind;
    h->rect = *rect;
    h->action_id = action_id;
    h->index = index;
    h->aux = aux;
    return true;
}

/* Clips a hit rect inside body_rect so scrolled-off controls never accept clicks outside the viewport. */
static bool dlg_hits_push_clipped(mzt_dialog_state *d, mzt_dlg_hit_kind kind, const gishur_box *rect,
                                  int action_id, int index, int aux) {
    if (d == NULL || rect == NULL) return false;
    float x0 = rect->x > d->body_rect.x ? rect->x : d->body_rect.x;
    float y0 = rect->y > d->body_rect.y ? rect->y : d->body_rect.y;
    float x1 = (rect->x + rect->width) < (d->body_rect.x + d->body_rect.width)
        ? (rect->x + rect->width) : (d->body_rect.x + d->body_rect.width);
    float y1 = (rect->y + rect->height) < (d->body_rect.y + d->body_rect.height)
        ? (rect->y + rect->height) : (d->body_rect.y + d->body_rect.height);
    if (x1 <= x0 + 1.0f || y1 <= y0 + 1.0f) return false;
    gishur_box clipped = {x0, y0, x1 - x0, y1 - y0, gishur_attach_idx_invalid(), 0U};
    return dlg_hits_push(d, kind, &clipped, action_id, index, aux);
}

static bool dlg_kb_push(mzt_dialog_state *d, const char *action_id, const char *label,
                        const char *category, SDL_Keycode key, SDL_Keymod mod) {
    if (d->keybind_count >= d->keybind_cap) {
        size_t ncap = d->keybind_cap == 0U ? 32U : d->keybind_cap * 2U;
        mzt_keybinding *nk = (mzt_keybinding *)realloc(d->keybinds, ncap * sizeof(*nk));
        if (nk == NULL) return false;
        d->keybinds = nk;
        d->keybind_cap = ncap;
    }
    mzt_keybinding *kb = &d->keybinds[d->keybind_count++];
    memset(kb, 0, sizeof(*kb));
    cat_copy(kb->action_id, sizeof(kb->action_id), action_id);
    cat_copy(kb->label, sizeof(kb->label), label);
    cat_copy(kb->category, sizeof(kb->category), category);
    kb->key = key;
    kb->mod = mod;
    kb->default_key = key;
    kb->default_mod = mod;
    return true;
}

static void dlg_populate_default_keybindings(mzt_dialog_state *d) {
    d->keybind_count = 0U;
    (void)dlg_kb_push(d, "playback.play_pause", "Play / Pause", "Playback", SDLK_SPACE, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "playback.next", "Next Track", "Playback", SDLK_RIGHTBRACKET, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "playback.prev", "Previous Track", "Playback", SDLK_LEFTBRACKET, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "playback.repeat", "Cycle Repeat Mode", "Playback", SDLK_R, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "playback.shuffle", "Cycle Shuffle Mode", "Playback", SDLK_S, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "playback.find_library", "Find Current Track in Library", "Playback", SDLK_O, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "track.properties", "Track Properties", "Track", SDLK_RETURN, SDL_KMOD_ALT);
    (void)dlg_kb_push(d, "track.play_next", "Queue Selected Track Next", "Queue", SDLK_N, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "queue.undo", "Undo Queue Edit", "Queue", SDLK_Z, SDL_KMOD_CTRL);
    (void)dlg_kb_push(d, "queue.redo", "Redo Queue Edit", "Queue", SDLK_Z, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
    (void)dlg_kb_push(d, "library.scan", "Scan Library Sources", "Library", SDLK_F5, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "search.focus", "Focus Search / Filter", "Navigation", SDLK_F, SDL_KMOD_CTRL);
    (void)dlg_kb_push(d, "search.semantic", "Open Semantic Search", "Tools", SDLK_F, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
    (void)dlg_kb_push(d, "view.queue", "Show Queue View", "Navigation", SDLK_1, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "view.library", "Show Library View", "Navigation", SDLK_2, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "view.playlists", "Show Playlists View", "Navigation", SDLK_3, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "view.search", "Show Search View", "Navigation", SDLK_4, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "view.files", "Show Files View", "Navigation", SDLK_5, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "view.history", "Show History View", "Navigation", SDLK_6, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "view.extensions", "Show Extensions View", "Navigation", SDLK_7, SDL_KMOD_NONE);
    (void)dlg_kb_push(d, "app.preferences", "Open Preferences", "Settings", SDLK_COMMA, SDL_KMOD_CTRL);
    (void)dlg_kb_push(d, "app.extensions", "Manage Extensions", "Settings", SDLK_A, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
    (void)dlg_kb_push(d, "app.theme", "Toggle Light / Dark Theme", "Settings", SDLK_T, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
}

static SDL_Keymod normalize_kb_mod(SDL_Keymod mod) {
    SDL_Keymod m = SDL_KMOD_NONE;
    if ((mod & SDL_KMOD_CTRL) != 0) m |= SDL_KMOD_CTRL;
    if ((mod & SDL_KMOD_ALT) != 0) m |= SDL_KMOD_ALT;
    if ((mod & SDL_KMOD_SHIFT) != 0) m |= SDL_KMOD_SHIFT;
    if ((mod & SDL_KMOD_GUI) != 0) m |= SDL_KMOD_GUI;
    return m;
}

void mzt_dialogs_format_shortcut(SDL_Keycode key, SDL_Keymod mod, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    if (key == SDLK_UNKNOWN) {
        cat_copy(out, cap, "Unbound");
        return;
    }
    SDL_Keymod m = normalize_kb_mod(mod);
    char buf[96] = "";
    size_t pos = 0U;
    if ((m & SDL_KMOD_CTRL) != 0) pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "Ctrl+");
    if ((m & SDL_KMOD_ALT) != 0 && pos < sizeof(buf)) pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "Alt+");
    if ((m & SDL_KMOD_SHIFT) != 0 && pos < sizeof(buf)) pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "Shift+");
    if ((m & SDL_KMOD_GUI) != 0 && pos < sizeof(buf)) pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "Super+");
    const char *kname = SDL_GetKeyName(key);
    if (kname == NULL || kname[0] == '\0') kname = "Key";
    if (pos < sizeof(buf)) (void)snprintf(buf + pos, sizeof(buf) - pos, "%s", kname);
    cat_copy(out, cap, buf);
}

void mzt_dialogs_load_keybindings(mzt_ui *ui) {
    if (ui == NULL || ui->demo_mode) return;
    if (ui->keybinds_path[0] == '\0') {
        mzt_paths_keybindings_file(&ui->paths, ui->keybinds_path, sizeof(ui->keybinds_path));
    }
    if (ui->keybinds_path[0] == '\0') return;
    char err[256] = "";
    (void)mzt_keybinds_load_file(&ui->kb, ui->keybinds_path, err, sizeof(err));
}

void mzt_dialogs_save_keybindings(const mzt_ui *ui) {
    if (ui == NULL || ui->demo_mode) return;
    if (ui->keybinds_path[0] == '\0') return;
    char err[256] = "";
    (void)mzt_keybinds_save_file(&ui->kb, ui->keybinds_path, err, sizeof(err));
}

void mzt_dialogs_reset_keybindings(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_keybinds_init_defaults(&ui->kb);
    dlg_populate_default_keybindings(&ui->dlg);
    ui->dlg.rebinding_idx = -1;
    ui->dlg.kb_capturing = false;
    mzt_dialogs_save_keybindings(ui);
}

const char *mzt_dialogs_match_keybinding(const mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod) {
    if (ui == NULL || key == SDLK_UNKNOWN) return NULL;
    SDL_Keymod nm = normalize_kb_mod(mod);
    for (size_t i = 0U; i < ui->dlg.keybind_count; ++i) {
        if (ui->dlg.keybinds[i].key == key &&
            normalize_kb_mod(ui->dlg.keybinds[i].mod) == nm) {
            return ui->dlg.keybinds[i].action_id;
        }
    }
    return NULL;
}

void mzt_dialogs_init(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_dialog_state *d = &ui->dlg;
    memset(d, 0, sizeof(*d));
    d->active = MZT_DLG_NONE;
    d->rebinding_idx = -1;
    d->stop_after_count = 1;
    d->art_budget_mib = 256;
    d->radio_exploration = 40;
    d->radio_batch_size = 20;
    d->radio_refill_threshold = 5;
    d->audio_gapless = true;
    d->audio_buffer_ms = 200;
    d->legacy_adopt_ratings = true;
    d->legacy_adopt_playlists = true;
    mzt_smooth_init(&d->smooth);
    for (int i = 0; i < 3; ++i) p6_text_input_init(&d->inputs[i]);
    (void)p6_password_init(&d->scrob_token_pw, ID_DLG_ITEM_BASE + 900U,
                           "API Token / Secret", 18U,
                           d->scrob_token_buf, sizeof(d->scrob_token_buf));
    dlg_populate_default_keybindings(d);
}

void mzt_dialogs_scrub_secret(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_dialog_state *d = &ui->dlg;
    p6_password_clear(&d->scrob_token_pw);
    p6_password_set_reveal(&d->scrob_token_pw, false);
    p6_password_set_focused(&d->scrob_token_pw, false);
    p6_secure_zero(d->scrob_token_buf, sizeof(d->scrob_token_buf));
    d->scrob_token_reveal = false;
    if (ui->text_arena_has_revealed_secret) {
        p6_secure_zero(ui->text_arena, sizeof(ui->text_arena));
        ui->text_used = 0U;
        ui->text_arena_has_revealed_secret = false;
    }
}

bool mzt_dialogs_secret_is_zeroed(const mzt_ui *ui) {
    if (ui == NULL) return true;
    for (size_t i = 0U; i < sizeof(ui->dlg.scrob_token_buf); ++i) {
        if (ui->dlg.scrob_token_buf[i] != '\0') return false;
    }
    return ui->dlg.scrob_token_pw.byte_len == 0U;
}

void mzt_dialogs_destroy(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_dialogs_scrub_secret(ui);
    p6_password_deinit(&ui->dlg.scrob_token_pw);
    for (int i = 0; i < 3; ++i) p6_text_input_destroy(&ui->dlg.inputs[i]);
    free(ui->dlg.hits);
    ui->dlg.hits = NULL;
    ui->dlg.hit_count = 0;
    ui->dlg.hit_cap = 0;
    free(ui->dlg.ranking_draft);
    ui->dlg.ranking_draft = NULL;
    ui->dlg.ranking_draft_count = 0U;
    ui->dlg.ranking_draft_cap = 0U;
    free(ui->dlg.keybinds);
    ui->dlg.keybinds = NULL;
    ui->dlg.keybind_count = 0U;
    ui->dlg.keybind_cap = 0U;
}

void mzt_dialogs_blur_inputs(mzt_ui *ui) {
    if (ui == NULL) return;
    for (int i = 0; i < 3; ++i) {
        p6_text_input_set_focused(&ui->dlg.inputs[i], false, 0ULL);
    }
    p6_password_set_focused(&ui->dlg.scrob_token_pw, false);
}

static void dlg_focus_input(mzt_ui *ui, int idx, SDL_Window *win) {
    mzt_dialogs_blur_inputs(ui);
    if (idx >= 0 && idx < 3) {
        p6_text_input_set_focused(&ui->dlg.inputs[idx], true, (uint64_t)dlg_now_ms());
    } else if (idx == 99) {
        p6_password_set_focused(&ui->dlg.scrob_token_pw, true);
    }
    mzt_sync_text_input_mode(ui, win);
}

const char *mzt_dialog_title(mzt_dialog_id id) {
    switch (id) {
    case MZT_DLG_SOURCE_DIRS:        return "Source Directories";
    case MZT_DLG_PLAYBACK_PROFILE:   return "Output & Playback Profile";
    case MZT_DLG_TRACK_PROPERTIES:   return "Track Properties";
    case MZT_DLG_STOP_AFTER:         return "Stop After";
    case MZT_DLG_ARTWORK_CACHE:      return "Artwork Cache";
    case MZT_DLG_RADIO_CUSTOM:       return "Radio Customization";
    case MZT_DLG_TASTE_PROFILE:      return "Taste Profile";
    case MZT_DLG_RANKING:            return "Ranking Settings";
    case MZT_DLG_GENRE_CURATION:     return "Genre Curation";
    case MZT_DLG_AUDIO_ANALYSIS:     return "Audio Analysis";
    case MZT_DLG_SEMANTIC_SEARCH:    return "Semantic Search";
    case MZT_DLG_CHECKPOINT_RESTORE: return "Checkpoint Restore & Recovery Folder";
    case MZT_DLG_LEGACY_ADOPTION:    return "Legacy Database Adoption";
    case MZT_DLG_LINK_ROOTS:         return "Link Library Roots";
    case MZT_DLG_KEYBINDINGS:        return "Keybindings";
    case MZT_DLG_PLAYLIST_IMPORT:    return "Import Playlist";
    case MZT_DLG_PANEL_ORDER:        return "Panel Order";
    case MZT_DLG_COLUMN_OPTIONS:     return "Responsive Column Options";
    case MZT_DLG_PLAYBACK_RESUME:    return "Playback Resume";
    case MZT_DLG_SCROBBLE_CREDS:     return "Scrobbler Destination & Credentials";
    case MZT_DLG_TRACK_INFO_CFG:     return "Configure Track Information";
    default:                         return "";
    }
}

void mzt_dialogs_close(mzt_ui *ui, SDL_Window *win) {
    if (ui == NULL) return;
    mzt_dialogs_scrub_secret(ui);
    mzt_dialogs_blur_inputs(ui);
    ui->dlg.active = MZT_DLG_NONE;
    ui->dlg.rebinding_idx = -1;
    ui->dlg.kb_capturing = false;
    ui->dlg.kb_capture_chord_first = false;
    ui->dlg.scroll_y = 0.0;
    ui->dlg.max_scroll = 0.0;
    ui->dlg.notice[0] = '\0';
    ui->dlg.notice_is_error = false;
    dlg_hits_clear(&ui->dlg);
    mzt_smooth_cancel(&ui->dlg.smooth);
    mzt_ui_cancel_modal_sb_drags(ui);
    mzt_sync_text_input_mode(ui, win);
}

static const char *const SHARED_SINK_KEYS[4] = {"auto", "pipewire", "pulse", "alsa"};
static const char *const SHARED_SINK_LABELS[4] = {"Auto", "PipeWire", "PulseAudio", "ALSA"};

static void dlg_sync_drafts_from_ipc(mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (d == NULL || st == NULL) return;
    if (d->active == MZT_DLG_PLAYBACK_PROFILE && st->audio_profile.loaded && !d->audio_draft_dirty) {
        const mzt_audio_profile *ap = &st->audio_profile;
        cat_copy(d->audio_device_id, sizeof(d->audio_device_id), ap->device_id);
        d->audio_exclusive = ap->exclusive_mode;
        d->audio_shared_sink_idx = 0;
        for (int i = 0; i < 4; ++i) {
            if (strcasecmp(ap->shared_sink, SHARED_SINK_KEYS[i]) == 0) {
                d->audio_shared_sink_idx = i;
                break;
            }
        }
        cat_copy(d->audio_shared_endpoint, sizeof(d->audio_shared_endpoint), ap->shared_endpoint);
        d->audio_shared_fallback = ap->shared_endpoint_fallback;
        d->audio_software_volume = ap->shared_software_volume;
        d->audio_allow_resample = ap->shared_allow_resample;
        d->audio_release_on_pause = ap->shared_release_sink_on_pause;
        if (ap->direct_device_id[0] != '\0') {
            cat_copy(d->audio_direct_device, sizeof(d->audio_direct_device), ap->direct_device_id);
        } else if (ap->direct_device[0] != '\0') {
            cat_copy(d->audio_direct_device, sizeof(d->audio_direct_device), ap->direct_device);
        } else {
            d->audio_direct_device[0] = '\0';
            for (size_t i = 0U; i < ap->device_count; ++i) {
                if (ap->devices[i].is_direct) {
                    cat_copy(d->audio_direct_device, sizeof(d->audio_direct_device), ap->devices[i].id);
                    break;
                }
            }
        }
        d->audio_auto_release = ap->auto_release_exclusive;
        d->audio_auto_release_sec = ap->auto_release_timeout_sec >= 1 ? ap->auto_release_timeout_sec : 15;
        d->audio_read_ahead_mb = ap->read_ahead_mb >= 0 ? ap->read_ahead_mb : 0;
        d->audio_gapless = ap->gapless;
        d->audio_rg_idx = 0;
        for (int i = 0; i < 3; ++i) {
            if (strcasecmp(ap->replaygain_mode, RG_MODES[i]) == 0) d->audio_rg_idx = i;
        }
        d->audio_preamp_db = ap->preamp_db;
        d->audio_buffer_ms = ap->buffer_ms > 0 ? ap->buffer_ms : 200;
        d->audio_crossfade_ms = ap->crossfade_ms >= 0 ? ap->crossfade_ms : 0;
        d->audio_resample_rate = ap->resample_rate >= 0 ? ap->resample_rate : 0;
    }
    if (d->active == MZT_DLG_ARTWORK_CACHE && st->artwork_cache.loaded && !d->art_budget_dirty) {
        int64_t b = st->artwork_cache.user_budget_bytes > 0 ? st->artwork_cache.user_budget_bytes
                                                            : st->artwork_cache.budget_bytes;
        d->art_budget_mib = (int)(b / (1024LL * 1024LL));
    }
    if (d->active == MZT_DLG_RADIO_CUSTOM && st->radio_cfg.loaded && !d->radio_draft_dirty) {
        d->radio_exploration = st->radio_cfg.exploration;
        d->radio_batch_size = st->radio_cfg.batch_size > 0 ? st->radio_cfg.batch_size : 20;
        d->radio_refill_threshold = st->radio_cfg.refill_threshold > 0 ? st->radio_cfg.refill_threshold : 5;
        d->radio_anchor_idx = 0;
        for (int i = 0; i < 4; ++i) {
            if (strcasecmp(st->radio_cfg.anchor_mode, ANCHOR_MODES[i]) == 0) d->radio_anchor_idx = i;
        }
        d->radio_adventurous = st->radio_cfg.adventurous;
    }
    if (d->active == MZT_DLG_RANKING && st->ranking_loaded && !d->ranking_draft_dirty) {
        if (st->ranking_weight_count > d->ranking_draft_cap) {
            size_t ncap = st->ranking_weight_count < 16U ? 16U : st->ranking_weight_count;
            double *nd = (double *)realloc(d->ranking_draft, ncap * sizeof(*nd));
            if (nd != NULL) {
                d->ranking_draft = nd;
                d->ranking_draft_cap = ncap;
            }
        }
        d->ranking_draft_count = 0U;
        for (size_t i = 0U; i < st->ranking_weight_count && i < d->ranking_draft_cap; ++i) {
            d->ranking_draft[d->ranking_draft_count++] = st->ranking_weights[i].value;
        }
    }
    if (d->active == MZT_DLG_CHECKPOINT_RESTORE && st->checkpoints_loaded &&
        d->inputs[0].len == 0U && st->recovery_folder[0] != '\0') {
        (void)p6_text_input_set_text(&d->inputs[0], st->recovery_folder);
    }
}

void mzt_dialogs_open(mzt_ui *ui, mzt_dialog_id id, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || id <= MZT_DLG_NONE || id >= MZT_DLG_COUNT) return;
    mzt_close_all_popups(ui);
    if (ui->active_sheet != MZT_SHEET_NONE) {
        mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
    }
    mzt_blur_all_text_inputs(ui);
    mzt_dialogs_scrub_secret(ui);
    mzt_dialogs_blur_inputs(ui);

    mzt_dialog_state *d = &ui->dlg;
    d->active = id;
    d->scroll_y = 0.0;
    d->max_scroll = 0.0;
    d->notice[0] = '\0';
    d->notice_is_error = false;
    d->rebinding_idx = -1;
    d->audio_draft_dirty = false;
    d->art_budget_dirty = false;
    d->radio_draft_dirty = false;
    d->ranking_draft_dirty = false;
    mzt_smooth_cancel(&d->smooth);
    dlg_hits_clear(d);
    for (int i = 0; i < 3; ++i) (void)p6_text_input_clear(&d->inputs[i]);

    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;

    switch (id) {
    case MZT_DLG_SOURCE_DIRS:
        if (ipc != NULL) (void)mzt_ipc_library_roots_list(ipc);
        dlg_focus_input(ui, 0, win);
        break;
    case MZT_DLG_PLAYBACK_PROFILE:
        if (ipc != NULL) (void)mzt_ipc_audio_profile_status(ipc);
        break;
    case MZT_DLG_TRACK_PROPERTIES:
        if (d->props_path[0] == '\0' && st != NULL && st->current_path[0] != '\0') {
            cat_copy(d->props_path, sizeof(d->props_path), st->current_path);
            cat_copy(d->props_conn_id, sizeof(d->props_conn_id), st->current_ext_connection_id);
        }
        if (ipc != NULL && d->props_path[0] != '\0') {
            (void)mzt_ipc_fetch_track_details_ex(ipc, d->props_path, d->props_conn_id[0] ? d->props_conn_id : NULL);
            (void)mzt_ipc_track_flags_get(ipc, d->props_path);
        }
        break;
    case MZT_DLG_STOP_AFTER:
        if (st != NULL && st->stop_after_tracks > 0) d->stop_after_count = st->stop_after_tracks;
        else if (d->stop_after_count < 1) d->stop_after_count = 1;
        if (ipc != NULL) (void)mzt_ipc_stop_after_status(ipc);
        break;
    case MZT_DLG_ARTWORK_CACHE:
        if (ipc != NULL) (void)mzt_ipc_artwork_cache_status(ipc);
        break;
    case MZT_DLG_RADIO_CUSTOM:
        if (ipc != NULL) {
            (void)mzt_ipc_radio_profiles_list(ipc);
            (void)mzt_ipc_radio_status(ipc);
        }
        break;
    case MZT_DLG_TASTE_PROFILE:
        d->taste_tab = 0;
        if (ipc != NULL) (void)mzt_ipc_taste_profile_status(ipc);
        break;
    case MZT_DLG_RANKING:
        if (ipc != NULL) (void)mzt_ipc_ranking_config_get(ipc);
        break;
    case MZT_DLG_GENRE_CURATION:
        d->selected_genre_idx = 0;
        if (ipc != NULL) (void)mzt_ipc_genre_curation_status(ipc);
        break;
    case MZT_DLG_AUDIO_ANALYSIS:
        if (ipc != NULL) (void)mzt_ipc_analysis_status(ipc);
        break;
    case MZT_DLG_SEMANTIC_SEARCH:
        if (ipc != NULL) (void)mzt_ipc_semantic_search_status(ipc);
        if (st != NULL && st->semantic.query[0] != '\0') {
            (void)p6_text_input_set_text(&d->inputs[0], st->semantic.query);
        }
        dlg_focus_input(ui, 0, win);
        break;
    case MZT_DLG_CHECKPOINT_RESTORE:
        if (ipc != NULL) (void)mzt_ipc_checkpoints_list(ipc);
        if (st != NULL && st->recovery_folder[0] != '\0') {
            (void)p6_text_input_set_text(&d->inputs[0], st->recovery_folder);
        }
        break;
    case MZT_DLG_LEGACY_ADOPTION:
        if (ipc != NULL) (void)mzt_ipc_legacy_adoption_status(ipc);
        break;
    case MZT_DLG_LINK_ROOTS:
        if (ipc != NULL) (void)mzt_ipc_library_link_roots_list(ipc);
        dlg_focus_input(ui, 0, win);
        break;
    case MZT_DLG_KEYBINDINGS:
        d->kb_capturing = false;
        d->kb_capture_chord_first = false;
        d->rebinding_idx = -1;
        break;
    case MZT_DLG_TRACK_INFO_CFG:
        break;
    case MZT_DLG_PLAYLIST_IMPORT:
        dlg_focus_input(ui, 0, win);
        break;
    case MZT_DLG_PANEL_ORDER:
        break;
    case MZT_DLG_COLUMN_OPTIONS:
        break;
    case MZT_DLG_PLAYBACK_RESUME:
        if (ipc != NULL) (void)mzt_ipc_playback_resume_status(ipc);
        break;
    case MZT_DLG_SCROBBLE_CREDS:
        d->scrob_edit_mode = false;
        d->scrob_edit_id[0] = '\0';
        d->scrob_kind_idx = 0;
        (void)p6_text_input_set_text(&d->inputs[1], SCROB_KIND_DEFAULTS[0]);
        dlg_focus_input(ui, 0, win);
        break;
    default:
        break;
    }

    if (st != NULL) dlg_sync_drafts_from_ipc(d, st);
    mzt_sync_text_input_mode(ui, win);
}

void mzt_dialogs_open_track_properties_ex(mzt_ui *ui, const char *path, const char *conn_id,
                                          mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL) return;
    ui->dlg.props_path[0] = '\0';
    ui->dlg.props_conn_id[0] = '\0';
    if (path != NULL && path[0] != '\0') {
        cat_copy(ui->dlg.props_path, sizeof(ui->dlg.props_path), path);
    }
    if (conn_id != NULL && conn_id[0] != '\0') {
        cat_copy(ui->dlg.props_conn_id, sizeof(ui->dlg.props_conn_id), conn_id);
    }
    mzt_dialogs_open(ui, MZT_DLG_TRACK_PROPERTIES, ipc, win);
}

void mzt_dialogs_open_track_properties(mzt_ui *ui, const char *path, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialogs_open_track_properties_ex(ui, path, NULL, ipc, win);
}

void mzt_dialogs_open_scrobble_creds(mzt_ui *ui, const mzt_scrobbler_dest *edit_dest,
                                     mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL) return;
    mzt_dialogs_open(ui, MZT_DLG_SCROBBLE_CREDS, ipc, win);
    mzt_dialog_state *d = &ui->dlg;
    if (edit_dest != NULL && edit_dest->id[0] != '\0') {
        d->scrob_edit_mode = true;
        cat_copy(d->scrob_edit_id, sizeof(d->scrob_edit_id), edit_dest->id);
        d->scrob_kind_idx = 0;
        for (int i = 0; i < 3; ++i) {
            if (strcasecmp(edit_dest->kind, SCROB_KINDS[i]) == 0 ||
                strcasecmp(edit_dest->type, SCROB_KINDS[i]) == 0) {
                d->scrob_kind_idx = i;
            }
        }
        (void)p6_text_input_set_text(&d->inputs[0], edit_dest->name);
        (void)p6_text_input_set_text(&d->inputs[1],
                                     edit_dest->endpoint[0] ? edit_dest->endpoint : edit_dest->api_root);
        (void)p6_text_input_set_text(&d->inputs[2], edit_dest->username);
        dlg_focus_input(ui, 99, win); /* focus protected token field */
    }
}

bool mzt_dialogs_tick(mzt_ui *ui, double now_ms) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    return mzt_smooth_tick(&ui->dlg.smooth, &ui->dlg.scroll_y, ui->dlg.max_scroll, now_ms);
}

p6_text_input *mzt_dialogs_active_text_input(mzt_ui *ui, uint32_t *out_style_id, gishur_box *out_text_box) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return NULL;
    for (int i = 0; i < 3; ++i) {
        if (ui->dlg.inputs[i].focused) {
            if (out_style_id != NULL) *out_style_id = STYLE_SMALL;
            if (out_text_box != NULL) *out_text_box = ui->dlg.input_boxes[i];
            return &ui->dlg.inputs[i];
        }
    }
    return NULL;
}

bool mzt_dialogs_has_password_focus(const mzt_ui *ui) {
    if (ui == NULL || ui->dlg.active != MZT_DLG_SCROBBLE_CREDS) return false;
    return ui->dlg.scrob_token_pw.focused;
}

/* ==================== Shared Drawing Primitives Inside Dialogs ==================== */

static void dlg_emit_section_hdr(mzt_ui *ui, uint32_t elem, float x, float y, float w,
                                 const char *title, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    gishur_box lb = {x, y, w, 18.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &lb, title, STYLE_SMALL_BOLD, th->text_secondary, false, false, clip);
    mzt_emit_fill_xywh(ui, elem, x, y + 19.0f, w, 1.0f, 0.0f, th->hairline_dark, clip);
}

static void dlg_emit_kv_row(mzt_ui *ui, uint32_t elem, float x, float y, float w,
                            const char *key, const char *val, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    float kw = 136.0f;
    gishur_box kb = {x, y, kw, 20.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box vb = {x + kw + 8.0f, y, w > kw + 8.0f ? w - kw - 8.0f : 40.0f, 20.0f,
                     gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &kb, key, STYLE_SMALL_BOLD, th->text_secondary, false, false, clip);
    mzt_emit_text(ui, elem, &vb, (val != NULL && val[0] != '\0') ? val : "-",
                  STYLE_SMALL, th->text_primary, false, false, clip);
}

static void dlg_emit_btn(mzt_ui *ui, uint32_t elem, const gishur_box *b, const char *label,
                         bool primary, bool active, uint16_t clip,
                         int action_id, int index, int aux, bool in_body) {
    bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, b);
    mzt_emit_kv_button(ui, elem, b, label, primary, active, hov, clip);
    if (in_body) (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_BTN, b, action_id, index, aux);
    else (void)dlg_hits_push(&ui->dlg, MZT_DHIT_BTN, b, action_id, index, aux);
}

static void dlg_emit_switch_row(mzt_ui *ui, uint32_t elem, float x, float y, float w,
                                const char *label, bool checked, uint16_t clip,
                                int action_id, int index) {
    const mzt_theme *th = ui->theme;
    gishur_box row = {x, y, w, 26.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box lb = {x, y, w - 46.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box sw = {x + w - 38.0f, y + 3.0f, 36.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &lb, label, STYLE_SMALL, th->text_primary, false, false, clip);
    mzt_emit_adwaita_switch(ui, elem, &sw, checked, false, clip);
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_TOGGLE, &row, action_id, index, 0);
}

static void dlg_emit_stepper_row(mzt_ui *ui, uint32_t elem, float x, float y, float w,
                                 const char *label, const char *val_str, uint16_t clip,
                                 int dec_action, int inc_action, int idx) {
    const mzt_theme *th = ui->theme;
    gishur_box lb = {x, y, w - 168.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box b_dec = {x + w - 160.0f, y, 28.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box b_val = {x + w - 128.0f, y, 94.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box b_inc = {x + w - 30.0f, y, 28.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &lb, label, STYLE_SMALL, th->text_primary, false, false, clip);
    dlg_emit_btn(ui, elem, &b_dec, "-", false, false, clip, dec_action, idx, -1, true);
    mzt_emit_fill(ui, elem, &b_val, 4.0f, th->input_bg, clip);
    mzt_emit_border(ui, elem, &b_val, 4.0f, 1.0f, th->btn_border, clip);
    mzt_emit_text(ui, elem, &b_val, val_str, STYLE_MONO, th->text_primary, true, false, clip);
    dlg_emit_btn(ui, elem, &b_inc, "+", false, false, clip, inc_action, idx, 1, true);
}

static void dlg_emit_input_field(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                 int slot, const char *placeholder, uint16_t clip) {
    mzt_emit_text_input(ui, elem, b, &ui->dlg.inputs[slot], placeholder,
                        STYLE_SMALL, 8.0f, 8.0f, 4.0f, clip, &ui->dlg.input_boxes[slot]);
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_TEXT_INPUT, b, DACT_NONE, slot, 0);
}

static void dlg_emit_password_field(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                    const char *placeholder, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    bool foc = d->scrob_token_pw.focused;
    mzt_emit_fill(ui, elem, b, 4.0f, th->input_bg, clip);
    mzt_emit_border(ui, elem, b, 4.0f, foc ? 1.5f : 1.0f,
                    foc ? th->accent : th->btn_border, clip);
    gishur_box tb = {b->x + 8.0f, b->y, b->width - 16.0f, b->height, gishur_attach_idx_invalid(), 0U};
    if (d->scrob_token_pw.byte_len == 0U) {
        mzt_emit_text(ui, elem, &tb, placeholder, STYLE_SMALL, th->text_muted, false, false, clip);
    } else if (d->scrob_token_pw.reveal) {
        char tmp[sizeof(d->scrob_token_buf) + 1U];
        size_t n = d->scrob_token_pw.byte_len;
        if (n > sizeof(d->scrob_token_buf)) n = sizeof(d->scrob_token_buf);
        memcpy(tmp, d->scrob_token_buf, n);
        tmp[n] = '\0';
        const char *arena_copy = mzt_arena_printf(ui, "%s", tmp);
        p6_secure_zero(tmp, sizeof(tmp));
        ui->text_arena_has_revealed_secret = true;
        mzt_emit_text(ui, elem, &tb, arena_copy, STYLE_MONO, th->text_primary, false, false, clip);
    } else {
        char masked[384];
        size_t mlen = 0U;
        if (p6_password_format_masked(&d->scrob_token_pw, masked, sizeof(masked), &mlen) == P6_OK) {
            mzt_emit_text(ui, elem, &tb, masked, STYLE_BODY, th->text_primary, false, false, clip);
        }
    }
    if (foc) {
        float cx = tb.x + 2.0f;
        if (d->scrob_token_pw.byte_len > 0U) {
            uint32_t gcnt = p6_password_grapheme_count(&d->scrob_token_pw);
            cx += (float)gcnt * 7.2f;
            if (cx > tb.x + tb.width - 2.0f) cx = tb.x + tb.width - 2.0f;
        }
        mzt_emit_fill_xywh(ui, elem, cx, b->y + 5.0f, 1.5f, b->height - 10.0f, 0.0f, th->accent, clip);
    }
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_PW_INPUT, b, DACT_NONE, 0, 0);
}

/* ==================== Dialog Frame Builder (All 20 Dialogs) ==================== */

void mzt_dialogs_emit(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return;
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    dlg_hits_clear(d);
    if (ipc != NULL) dlg_sync_drafts_from_ipc(d, ipc);

    /* Scrim backdrop */
    gishur_box scrim = {0.0f, 0.0f, vw, vh, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_DLG_SCRIM, &scrim, 0.0f, MZT_RGBA(0, 0, 0, 92), 0U);

    /* Choose balanced modal dimensions per dialog, strictly clamped inside viewport */
    float want_w = 620.0f;
    float want_h = 480.0f;
    switch (d->active) {
    case MZT_DLG_STOP_AFTER:
    case MZT_DLG_ARTWORK_CACHE:
    case MZT_DLG_PLAYBACK_RESUME:
    case MZT_DLG_LEGACY_ADOPTION:
    case MZT_DLG_PLAYLIST_IMPORT:
    case MZT_DLG_PANEL_ORDER:
        want_w = 540.0f; want_h = 390.0f; break;
    case MZT_DLG_SCROBBLE_CREDS:
        want_w = 560.0f; want_h = 430.0f; break;
    case MZT_DLG_PLAYBACK_PROFILE:
        want_w = 780.0f; want_h = 520.0f; break;
    case MZT_DLG_TRACK_PROPERTIES:
    case MZT_DLG_TASTE_PROFILE:
    case MZT_DLG_GENRE_CURATION:
    case MZT_DLG_SEMANTIC_SEARCH:
    case MZT_DLG_KEYBINDINGS:
    case MZT_DLG_COLUMN_OPTIONS:
        want_w = 680.0f; want_h = 520.0f; break;
    default:
        want_w = 620.0f; want_h = 480.0f; break;
    }

    float max_w = vw > 64.0f ? (vw - 40.0f) : vw;
    float max_h = vh > 64.0f ? (vh - 40.0f) : vh;
    float cw = want_w < max_w ? want_w : max_w;
    float ch = want_h < max_h ? want_h : max_h;
    if (cw < 320.0f) cw = vw > 320.0f ? 320.0f : vw;
    if (ch < 240.0f) ch = vh > 240.0f ? 240.0f : vh;
    float cx = floorf((vw - cw) * 0.5f);
    float cy = floorf((vh - ch) * 0.5f);
    if (cx < 0.0f) cx = 0.0f;
    if (cy < 0.0f) cy = 0.0f;

    d->card_rect = (gishur_box){cx, cy, cw, ch, gishur_attach_idx_invalid(), 0U};
    mzt_emit_shadow(ui, ID_DLG_CARD, &d->card_rect, 8.0f, 18.0f, 6.0f, MZT_RGBA(0, 0, 0, 88), 0U);
    mzt_emit_fill(ui, ID_DLG_CARD, &d->card_rect, 8.0f, th->surface_content, 0U);
    mzt_emit_border(ui, ID_DLG_CARD, &d->card_rect, 8.0f, 1.0f, th->hairline_dark, 0U);

    /* Header (44px) */
    const float hdr_h = 44.0f;
    const float ftr_h = 46.0f;
    gishur_box hdr_box = {cx, cy, cw, hdr_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, ID_DLG_HDR, &hdr_box, 8.0f, th->window_base, 0U);
    mzt_emit_fill_xywh(ui, ID_DLG_HDR, cx, cy + hdr_h - 1.0f, cw, 1.0f, 0.0f, th->hairline_dark, 0U);
    gishur_box title_box = {cx + 16.0f, cy + 8.0f, cw - 88.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_DLG_HDR, &title_box, mzt_dialog_title(d->active),
                  STYLE_HEADING, th->text_primary, false, false, 0U);

    gishur_box close_btn = {cx + cw - 72.0f, cy + 9.0f, 58.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
    bool close_hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &close_btn);
    mzt_emit_kv_button(ui, ID_DLG_CLOSE, &close_btn, "Close", false, false, close_hov, 0U);
    (void)dlg_hits_push(d, MZT_DHIT_CLOSE, &close_btn, DACT_NONE, 0, 0);

    /* Scrollable clipped body */
    float bx = cx + 16.0f;
    float by = cy + hdr_h + 10.0f;
    float bw = cw - 32.0f;
    float bh = ch - hdr_h - ftr_h - 20.0f;
    if (bh < 60.0f) bh = 60.0f;
    d->body_rect = (gishur_box){bx, by, bw, bh, gishur_attach_idx_invalid(), 0U};
    uint16_t bclip = mzt_push_clip(ui, &d->body_rect);

    float y = by - (float)d->scroll_y;
    float start_y = y;
    uint32_t elem = ID_DLG_ITEM_BASE;

    /* Footer box (drawn after body, actions populated per dialog) */
    gishur_box ftr_box = {cx, cy + ch - ftr_h, cw, ftr_h, gishur_attach_idx_invalid(), 0U};

    switch (d->active) {
    case MZT_DLG_SOURCE_DIRS: {
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Configured Music Folders", bclip);
        y += 26.0f;
        if (ipc == NULL || ipc->lib_root_count == 0U) {
            gishur_box emp = {bx, y, bw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp, "No source directories configured yet.",
                          STYLE_SMALL, th->text_muted, false, false, bclip);
            y += 28.0f;
        } else {
            for (size_t i = 0U; i < ipc->lib_root_count; ++i) {
                const mzt_library_root *r = &ipc->lib_roots[i];
                gishur_box rb = {bx, y, bw, 32.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 4.0f, (i % 2U == 1U) ? th->row_alt : th->window_base, bclip);
                gishur_box pb = {bx + 10.0f, y + 3.0f, bw - 96.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem, &pb, r->path[0] ? r->path : r->name, STYLE_MONO, th->text_primary, false, false, bclip);
                gishur_box rmb = {bx + bw - 78.0f, y + 3.0f, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                dlg_emit_btn(ui, elem++, &rmb, "Remove", false, false, bclip, DACT_SRC_REMOVE, (int)i, 0, true);
                y += 36.0f;
            }
        }
        y += 8.0f;
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Add Directory Path", bclip);
        y += 26.0f;
        gishur_box inb = {bx, y, bw - 88.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &inb, 0, "/path/to/music/folder", bclip);
        gishur_box addb = {bx + bw - 80.0f, y, 80.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &addb, "Add", true, false, bclip, DACT_SRC_ADD, 0, 0, true);
        y += 38.0f;
        if (ipc != NULL && ipc->scan_running) {
            gishur_box sb = {bx, y, bw, 22.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &sb,
                          ipc->scan_text[0] ? ipc->scan_text : "Scanning library...",
                          STYLE_SMALL_BOLD, th->accent, false, false, bclip);
            y += 26.0f;
        }
        break;
    }

    case MZT_DLG_PLAYBACK_PROFILE: {
        const mzt_audio_profile *ap = (ipc != NULL) ? &ipc->audio_profile : NULL;
        bool bp_active = d->audio_exclusive;
        bool sh_active = !bp_active;
        bool side_by_side = (bw >= 560.0f);
        float gap = 12.0f;
        float col_w = side_by_side ? floorf((bw - gap) * 0.5f) : bw;
        float sx0 = bx;
        float px0 = side_by_side ? (bx + col_w + gap) : bx;

        /* Count shared endpoints & direct devices */
        int shared_indices[32];
        int shared_cnt = 0;
        int direct_indices[32];
        int direct_cnt = 0;
        if (ap != NULL) {
            for (size_t i = 0U; i < ap->device_count; ++i) {
                if (ap->devices[i].is_direct) {
                    if (direct_cnt < 32) direct_indices[direct_cnt++] = (int)i;
                } else {
                    if (shared_cnt < 32) shared_indices[shared_cnt++] = (int)i;
                }
            }
        }
        int show_sh = shared_cnt > 0 ? (shared_cnt > 5 ? 5 : shared_cnt) : 1;
        int show_dir = direct_cnt > 0 ? (direct_cnt > 5 ? 5 : direct_cnt) : 1;
        float sh_card_h = 34.0f + 22.0f + 28.0f + 22.0f + (float)show_sh * 26.0f + 8.0f + 4.0f * 26.0f + 12.0f;
        float bp_card_h = 34.0f + 22.0f + (float)show_dir * 26.0f + 10.0f + 48.0f + 34.0f + 12.0f;
        float cards_h = side_by_side ? (sh_card_h > bp_card_h ? sh_card_h : bp_card_h) : sh_card_h;

        /* --- Left Card: Shared (mutually exclusive checkable mode card) --- */
        {
            gishur_box card = {sx0, y, col_w, cards_h, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, elem, &card, 6.0f, th->window_base, bclip);
            mzt_emit_border(ui, elem++, &card, 6.0f, sh_active ? 1.5f : 1.0f,
                            sh_active ? th->accent : th->border_subtle, bclip);

            float cy_l = y + 8.0f;
            float ix = sx0 + 10.0f;
            float iw = col_w - 20.0f;
            gishur_box hdr_chk = {ix, cy_l, iw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_adwaita_checkbox_row(ui, elem++, &hdr_chk, "Shared", sh_active,
                                          mzt_point_in_box(ui->mouse_x, ui->mouse_y, &hdr_chk), bclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &hdr_chk, DACT_AUDIO_MODE_SHARED, 0, 0);
            cy_l += 28.0f;
            mzt_emit_fill_xywh(ui, elem++, sx0 + 8.0f, cy_l, col_w - 16.0f, 1.0f, 0.0f, th->hairline_dark, bclip);
            cy_l += 8.0f;

            uint32_t lbl_col = sh_active ? th->text_primary : th->text_muted;
            gishur_box tlbl = {ix, cy_l, iw, 16.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &tlbl, "Transport", STYLE_CAPTION,
                          sh_active ? th->text_secondary : th->text_muted, false, false, bclip);
            cy_l += 18.0f;

            float sb_gap = 4.0f;
            float sb_w = floorf((iw - sb_gap * 3.0f) / 4.0f);
            for (int si = 0; si < 4; ++si) {
                gishur_box sb = {ix + (float)si * (sb_w + sb_gap), cy_l, sb_w, 24.0f,
                                 gishur_attach_idx_invalid(), 0U};
                bool ssel = (d->audio_shared_sink_idx == si);
                dlg_emit_btn(ui, elem++, &sb, SHARED_SINK_LABELS[si], false, ssel && sh_active,
                             bclip, DACT_AUDIO_SINK_SEL, si, 0, true);
            }
            cy_l += 30.0f;

            bool transport_routes = (ap == NULL || ap->endpoints_supported) && (d->audio_shared_sink_idx != 3);
            gishur_box olbl = {ix, cy_l, iw, 16.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &olbl, transport_routes ? "Output" : "Output (system managed for ALSA)",
                          STYLE_CAPTION, sh_active ? th->text_secondary : th->text_muted, false, false, bclip);
            cy_l += 18.0f;

            if (shared_cnt == 0) {
                gishur_box rb = {ix, cy_l, iw, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 4.0f, sh_active ? th->row_selected : th->surface_content, bclip);
                if (sh_active) mzt_emit_border(ui, elem, &rb, 4.0f, 1.0f, th->accent, bclip);
                gishur_box tb = {ix + 8.0f, cy_l, iw - 16.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &tb, "System managed", STYLE_SMALL_BOLD, lbl_col, false, false, bclip);
                cy_l += 26.0f;
            } else {
                for (int si = 0; si < show_sh; ++si) {
                    const mzt_audio_device *dev = &ap->devices[shared_indices[si]];
                    bool is_sys = dev->is_default || strcmp(dev->id, "default") == 0;
                    bool sel = is_sys
                        ? (d->audio_shared_endpoint[0] == '\0' || strcmp(d->audio_shared_endpoint, "default") == 0)
                        : (strcmp(d->audio_shared_endpoint, dev->id) == 0);
                    gishur_box rb = {ix, cy_l, iw, 24.0f, gishur_attach_idx_invalid(), 0U};
                    bool hov = sh_active && transport_routes && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
                    uint32_t rbg = (sel && sh_active) ? th->row_selected : (hov ? th->row_hover : th->surface_content);
                    mzt_emit_fill(ui, elem, &rb, 4.0f, rbg, bclip);
                    if (sel && sh_active) mzt_emit_border(ui, elem, &rb, 4.0f, 1.0f, th->accent, bclip);
                    const char *dlbl = is_sys ? "System managed" : dev->name;
                    gishur_box tb = {ix + 8.0f, cy_l, iw - 16.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem++, &tb, dlbl, (sel && sh_active) ? STYLE_SMALL_BOLD : STYLE_SMALL,
                                  (sh_active && transport_routes) ? th->text_primary : th->text_muted,
                                  false, false, bclip);
                    if (transport_routes) {
                        (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &rb, DACT_AUDIO_SHARED_EP_SEL, shared_indices[si], 0);
                    }
                    cy_l += 26.0f;
                }
            }
            cy_l += 6.0f;

            bool has_named_ep = transport_routes && d->audio_shared_endpoint[0] != '\0' &&
                                strcmp(d->audio_shared_endpoint, "default") != 0;
            const struct {
                const char *lbl;
                bool val;
                int act;
                bool enabled;
            } sh_chks[4] = {
                {"Play through the system output while it is missing", d->audio_shared_fallback, DACT_AUDIO_SHARED_FALLBACK, sh_active && has_named_ep},
                {"App controls volume", d->audio_software_volume, DACT_AUDIO_SW_VOL, sh_active},
                {"Allow resampling", d->audio_allow_resample, DACT_AUDIO_ALLOW_RESAMPLE, sh_active},
                {"Release output device on pause", d->audio_release_on_pause, DACT_AUDIO_RELEASE_ON_PAUSE, sh_active},
            };
            for (int ci = 0; ci < 4; ++ci) {
                gishur_box cb = {ix, cy_l, iw, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_adwaita_checkbox_row(ui, elem++, &cb, sh_chks[ci].lbl, sh_chks[ci].val,
                                              sh_chks[ci].enabled && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb), bclip);
                if (sh_chks[ci].enabled) {
                    (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &cb, sh_chks[ci].act, 0, 0);
                }
                cy_l += 26.0f;
            }
        }

        if (!side_by_side) {
            y += cards_h + 10.0f;
            cards_h = bp_card_h;
        }

        /* --- Right Card: Bit-perfect (mutually exclusive checkable mode card) --- */
        {
            gishur_box card = {px0, y, col_w, cards_h, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, elem, &card, 6.0f, th->window_base, bclip);
            mzt_emit_border(ui, elem++, &card, 6.0f, bp_active ? 1.5f : 1.0f,
                            bp_active ? th->accent : th->border_subtle, bclip);

            float cy_r = y + 8.0f;
            float ix = px0 + 10.0f;
            float iw = col_w - 20.0f;
            gishur_box hdr_chk = {ix, cy_r, iw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_adwaita_checkbox_row(ui, elem++, &hdr_chk, "Bit-perfect", bp_active,
                                          mzt_point_in_box(ui->mouse_x, ui->mouse_y, &hdr_chk), bclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &hdr_chk, DACT_AUDIO_MODE_BITPERFECT, 0, 0);
            cy_r += 28.0f;
            mzt_emit_fill_xywh(ui, elem++, px0 + 8.0f, cy_r, col_w - 16.0f, 1.0f, 0.0f, th->hairline_dark, bclip);
            cy_r += 8.0f;

            gishur_box dlbl = {ix, cy_r, iw, 16.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &dlbl, "Device (ALSA direct / hw:N)", STYLE_CAPTION,
                          bp_active ? th->text_secondary : th->text_muted, false, false, bclip);
            cy_r += 18.0f;

            const mzt_audio_device *sel_direct = NULL;
            if (direct_cnt == 0) {
                gishur_box emp = {ix, cy_r, iw, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &emp, "No direct ALSA devices detected.", STYLE_SMALL,
                              th->text_muted, false, false, bclip);
                cy_r += 26.0f;
            } else {
                for (int di = 0; di < show_dir; ++di) {
                    const mzt_audio_device *dev = &ap->devices[direct_indices[di]];
                    bool sel = (d->audio_direct_device[0] != '\0' &&
                                (strcmp(d->audio_direct_device, dev->id) == 0 ||
                                 (dev->hw_path[0] != '\0' && strcmp(d->audio_direct_device, dev->hw_path) == 0))) ||
                               (d->audio_direct_device[0] == '\0' && di == 0);
                    if (sel) sel_direct = dev;
                    gishur_box rb = {ix, cy_r, iw, 24.0f, gishur_attach_idx_invalid(), 0U};
                    bool hov = bp_active && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
                    uint32_t rbg = (sel && bp_active) ? th->row_selected : (hov ? th->row_hover : th->surface_content);
                    mzt_emit_fill(ui, elem, &rb, 4.0f, rbg, bclip);
                    if (sel && bp_active) mzt_emit_border(ui, elem, &rb, 4.0f, 1.0f, th->accent, bclip);
                    const char *dtext = NULL;
                    if (dev->hw_path[0] != '\0') {
                        dtext = dev->held_by_pipewire
                            ? mzt_arena_printf(ui, "%s (%s) (busy)", dev->name, dev->hw_path)
                            : mzt_arena_printf(ui, "%s (%s)", dev->name, dev->hw_path);
                    } else {
                        dtext = dev->held_by_pipewire
                            ? mzt_arena_printf(ui, "%s (busy)", dev->name)
                            : dev->name;
                    }
                    uint32_t dcol = !bp_active ? th->text_muted : (dev->held_by_pipewire ? th->err_text : th->text_primary);
                    gishur_box tb = {ix + 8.0f, cy_r, iw - 16.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem++, &tb, dtext, (sel && bp_active) ? STYLE_SMALL_BOLD : STYLE_SMALL,
                                  dcol, false, false, bclip);
                    (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &rb, DACT_AUDIO_DIRECT_DEV_SEL, direct_indices[di], 0);
                    cy_r += 26.0f;
                }
            }
            cy_r += 8.0f;

            /* Live device status + one-click Take over / Release button */
            {
                const char *st_txt = "PipeWire does not manage this device.";
                uint32_t st_col = th->text_muted;
                bool show_act = false;
                bool act_enabled = false;
                const char *act_lbl = "Take over";
                if (sel_direct != NULL && (ap == NULL || ap->tooling_available)) {
                    show_act = true;
                    if (sel_direct->held_by_pipewire) {
                        st_txt = "Busy: PipeWire holds this device; take over for direct output.";
                        st_col = bp_active ? th->err_text : th->text_muted;
                        act_lbl = "Take over";
                        act_enabled = bp_active;
                    } else {
                        st_txt = "Free for direct (bit-perfect) playback.";
                        st_col = bp_active ? th->ok_text : th->text_muted;
                        act_lbl = "Release";
                        act_enabled = true; /* Release stays clickable even in Shared mode */
                    }
                }
                float btn_w = show_act ? 84.0f : 0.0f;
                gishur_box sb = {ix, cy_r, iw - (show_act ? (btn_w + 8.0f) : 0.0f), 36.0f,
                                 gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &sb, st_txt, STYLE_CAPTION, st_col, false, false, bclip);
                if (show_act) {
                    gishur_box ab = {ix + iw - btn_w, cy_r + 4.0f, btn_w, 26.0f, gishur_attach_idx_invalid(), 0U};
                    if (act_enabled) {
                        dlg_emit_btn(ui, elem++, &ab, act_lbl, sel_direct->held_by_pipewire && bp_active,
                                     false, bclip, DACT_AUDIO_DIRECT_TAKEOVER, sel_direct->held_by_pipewire ? 1 : 0, 0, true);
                    } else {
                        mzt_emit_fill(ui, elem, &ab, 4.0f, th->surface_content, bclip);
                        mzt_emit_border(ui, elem, &ab, 4.0f, 1.0f, th->border_subtle, bclip);
                        mzt_emit_text(ui, elem++, &ab, act_lbl, STYLE_SMALL, th->text_muted, true, false, bclip);
                    }
                }
                cy_r += 44.0f;
            }

            /* Auto-release exclusive device after [N s] */
            {
                float step_w = 108.0f;
                gishur_box cb = {ix, cy_r, iw - step_w - 6.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_adwaita_checkbox_row(ui, elem++, &cb, "Auto-release after", d->audio_auto_release,
                                              bp_active && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cb), bclip);
                if (bp_active) {
                    (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &cb, DACT_AUDIO_AUTO_RELEASE, 0, 0);
                }
                float sx = ix + iw - step_w;
                gishur_box bm = {sx, cy_r, 24.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                gishur_box bv = {sx + 26.0f, cy_r, 56.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                gishur_box bp = {sx + 84.0f, cy_r, 24.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                bool step_en = bp_active && d->audio_auto_release;
                if (step_en) {
                    dlg_emit_btn(ui, elem, &bm, "-", false, false, bclip, DACT_AUDIO_AUTO_REL_DEC, 0, 0, true);
                    dlg_emit_btn(ui, elem, &bp, "+", false, false, bclip, DACT_AUDIO_AUTO_REL_INC, 0, 0, true);
                } else {
                    mzt_emit_fill(ui, elem, &bm, 4.0f, th->surface_content, bclip);
                    mzt_emit_border(ui, elem, &bm, 4.0f, 1.0f, th->border_subtle, bclip);
                    mzt_emit_text(ui, elem, &bm, "-", STYLE_SMALL, th->text_muted, true, false, bclip);
                    mzt_emit_fill(ui, elem, &bp, 4.0f, th->surface_content, bclip);
                    mzt_emit_border(ui, elem, &bp, 4.0f, 1.0f, th->border_subtle, bclip);
                    mzt_emit_text(ui, elem, &bp, "+", STYLE_SMALL, th->text_muted, true, false, bclip);
                }
                mzt_emit_fill(ui, elem, &bv, 4.0f, th->input_bg, bclip);
                mzt_emit_border(ui, elem, &bv, 4.0f, 1.0f, th->border_subtle, bclip);
                mzt_emit_text(ui, elem++, &bv, mzt_arena_printf(ui, "%d s", d->audio_auto_release_sec),
                              STYLE_MONO, step_en ? th->text_primary : th->text_muted, true, false, bclip);
                cy_r += 32.0f;
            }
        }

        y += cards_h + 10.0f;

        /* Live current output status line across both modes */
        {
            const char *live_st = (ap != NULL && ap->output_status_text[0] != '\0')
                ? ap->output_status_text
                : (bp_active ? "Playing directly to an ALSA device."
                             : "Using system audio output.");
            gishur_box osb = {bx, y, bw, 22.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &osb, live_st, STYLE_CAPTION, th->text_secondary, false, false, bclip);
            y += 26.0f;
        }

        /* Cross-mode Disk read-ahead (Off / 16..1024 MB, step 16) */
        const char *ra_lbl = d->audio_read_ahead_mb <= 0
            ? "Off"
            : mzt_arena_printf(ui, "%d MB", d->audio_read_ahead_mb);
        dlg_emit_stepper_row(ui, elem++, bx, y, bw, "Disk read-ahead (OS page cache)",
                             ra_lbl, bclip, DACT_AUDIO_READAHEAD_DEC, DACT_AUDIO_READAHEAD_INC, 0);
        y += 32.0f;
        break;
    }

    case MZT_DLG_TRACK_PROPERTIES: {
        const mzt_track_details *td = (ipc != NULL && ipc->track_details.loaded) ? &ipc->track_details : NULL;
        const mzt_track *tr = td != NULL ? &td->track : NULL;
        const char *title = (tr != NULL && tr->title[0]) ? tr->title : (ipc != NULL ? ipc->current_title : "");
        const char *artist = (tr != NULL && tr->artist[0]) ? tr->artist : (ipc != NULL ? ipc->current_artist : "");
        const char *album = (tr != NULL && tr->album[0]) ? tr->album : (ipc != NULL ? ipc->current_album : "");
        const char *albart = (tr != NULL && tr->album_artist[0]) ? tr->album_artist : artist;
        const char *path = (td != NULL && td->path[0]) ? td->path : d->props_path;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Metadata Tags", bclip);
        y += 24.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Title", title, bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Artist", artist, bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Album", album, bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Album Artist", albart, bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Composer", td != NULL ? td->composer : "", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Genre", td != NULL ? td->genres : "", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Date", tr != NULL ? tr->date : "", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Track / Disc",
                        tr != NULL ? mzt_arena_printf(ui, "Track %d, Disc %d", tr->track_number, tr->disc_number) : "-", bclip);
        y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Comment", td != NULL ? td->comment : "", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "File Path", path, bclip); y += 26.0f;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Audio Specifications", bclip);
        y += 24.0f;
        char dur_s[32] = "-";
        if (tr != NULL && tr->duration_sec > 0.01) mzt_format_duration(tr->duration_sec, dur_s);
        char sz_s[24] = "-";
        if (td != NULL && td->file_size > 0) mzt_format_bytes((uint64_t)td->file_size, sz_s);
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Codec", (tr != NULL && tr->codec[0]) ? tr->codec : "-", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Bitrate",
                        (tr != NULL && tr->bitrate_kbps > 0) ? mzt_arena_printf(ui, "%d kbps", tr->bitrate_kbps) : "-", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Sample Rate",
                        (tr != NULL && tr->sample_rate_hz > 0) ? mzt_arena_printf(ui, "%d Hz", tr->sample_rate_hz) : "-", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Bit Depth / Channels",
                        mzt_arena_printf(ui, "%d-bit / %d ch", tr != NULL ? tr->bit_depth : 0, td != NULL ? td->channels : 0), bclip);
        y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Duration / File Size",
                        mzt_arena_printf(ui, "%s / %s", dur_s, sz_s), bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Play Count",
                        mzt_arena_printf(ui, "%d", td != NULL ? td->play_count : 0), bclip); y += 28.0f;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Rating & Track Flags", bclip);
        y += 26.0f;
        {
            int cur_r = (td != NULL && td->effective_rating >= 0) ? td->effective_rating
                      : (ipc != NULL ? ipc->current_rating : -1);
            gishur_box rl = {bx, y, 110.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &rl, "User Rating", STYLE_SMALL_BOLD, th->text_secondary, false, false, bclip);
            gishur_box sb = {bx + 118.0f, y, 120.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_stars_row(ui, elem, sb.x + 4.0f, sb.y + 12.0f, cur_r, 22.0f, 19.0f, false, true, bclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_STARS, &sb, DACT_PROPS_STAR_RATE, 0, 0);
            gishur_box clb = {bx + 250.0f, y, 92.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &clb, "Clear Rating", false, false, bclip, DACT_PROPS_STAR_CLEAR, 0, 0, true);
            y += 30.0f;
        }
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Skip this track automatically", td != NULL && td->skip, bclip, DACT_PROPS_FLAG_SKIP, 0);
        y += 28.0f;
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Never play on radio", td != NULL && td->never_radio, bclip, DACT_PROPS_FLAG_NEVER_RADIO, 0);
        y += 28.0f;
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Favorite track", td != NULL && td->favorite, bclip, DACT_PROPS_FLAG_FAVORITE, 0);
        y += 28.0f;
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Do not learn from this track", td != NULL && td->no_learn, bclip, DACT_PROPS_FLAG_NO_LEARN, 0);
        y += 30.0f;

        if (td != NULL && td->tag_count > 0U) {
            dlg_emit_section_hdr(ui, elem++, bx, y, bw, "All File Tags", bclip);
            y += 24.0f;
            for (size_t i = 0U; i < td->tag_count; ++i) {
                dlg_emit_kv_row(ui, elem++, bx, y, bw, td->tags[i].key, td->tags[i].value, bclip);
                y += 21.0f;
            }
        }
        break;
    }

    case MZT_DLG_STOP_AFTER: {
        const char *cur_mode = (ipc != NULL && ipc->stop_after_mode[0] != '\0') ? ipc->stop_after_mode : "off";
        static const struct { const char *id; const char *label; } modes[5] = {
            {"off", "Off (continue normal playback)"},
            {"current", "Stop after current track"},
            {"count", "Stop after N tracks"},
            {"album", "Stop after current album"},
            {"end", "Stop at end of queue"},
        };
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Stop Playback Condition", bclip);
        y += 26.0f;
        for (int i = 0; i < 5; ++i) {
            bool active = (strcasecmp(cur_mode, modes[i].id) == 0);
            gishur_box rb = {bx, y, bw, 32.0f, gishur_attach_idx_invalid(), 0U};
            bool hov = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
            mzt_emit_fill(ui, elem, &rb, 5.0f, active ? th->row_selected : (hov ? th->row_hover : th->window_base), bclip);
            if (active) mzt_emit_border(ui, elem, &rb, 5.0f, 1.0f, th->accent, bclip);
            gishur_box tb = {bx + 12.0f, y, bw - 24.0f, 32.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &tb,
                          mzt_arena_printf(ui, "%s %s", active ? "[x]" : "[ ]", modes[i].label),
                          active ? STYLE_SMALL_BOLD : STYLE_SMALL, th->text_primary, false, false, bclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &rb, DACT_STOP_MODE, i, 0);
            y += 38.0f;
        }
        y += 6.0f;
        dlg_emit_stepper_row(ui, elem++, bx, y, bw, "Track count for 'After N Tracks'",
                             mzt_arena_printf(ui, "%d track%s", d->stop_after_count, d->stop_after_count == 1 ? "" : "s"),
                             bclip, DACT_STOP_COUNT_DEC, DACT_STOP_COUNT_INC, 0);
        y += 34.0f;
        break;
    }

    case MZT_DLG_ARTWORK_CACHE: {
        const mzt_artwork_cache_info *ac = ipc != NULL ? &ipc->artwork_cache : NULL;
        char disk_s[24] = "0 B", pay_s[24] = "0 B", bud_s[24] = "Auto";
        if (ac != NULL) {
            mzt_format_bytes((uint64_t)(ac->disk_bytes > 0 ? ac->disk_bytes : 0), disk_s);
            mzt_format_bytes((uint64_t)(ac->payload_bytes > 0 ? ac->payload_bytes : 0), pay_s);
            if (ac->budget_bytes > 0) mzt_format_bytes((uint64_t)ac->budget_bytes, bud_s);
        }
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Cache Usage", bclip);
        y += 24.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Disk Usage", disk_s, bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Payload Bytes", pay_s, bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Cached Covers",
                        mzt_arena_printf(ui, "%d entries", ac != NULL ? ac->entry_count : 0), bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Active Budget", bud_s, bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Cache Directory",
                        (ac != NULL && ac->cache_dir[0]) ? ac->cache_dir : "Managed by runtime", bclip); y += 30.0f;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Budget Configuration", bclip);
        y += 26.0f;
        dlg_emit_stepper_row(ui, elem++, bx, y, bw, "Budget (MiB, 0 = Automatic)",
                             d->art_budget_mib > 0 ? mzt_arena_printf(ui, "%d MiB", d->art_budget_mib) : "Automatic (0)",
                             bclip, DACT_ART_BUDGET_DEC, DACT_ART_BUDGET_INC, 0);
        y += 34.0f;
        gishur_box autob = {bx, y, 128.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &autob, "Set Automatic", false, d->art_budget_mib == 0, bclip, DACT_ART_BUDGET_AUTO, 0, 0, true);
        y += 34.0f;
        break;
    }

    case MZT_DLG_RADIO_CUSTOM: {
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Radio Profiles", bclip);
        y += 26.0f;
        if (ipc == NULL || ipc->radio_cfg.profile_count == 0U) {
            gishur_box emp = {bx, y, bw, 22.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp, "Default radio profile active.", STYLE_SMALL, th->text_muted, false, false, bclip);
            y += 26.0f;
        } else {
            float px = bx;
            for (size_t i = 0U; i < ipc->radio_cfg.profile_count; ++i) {
                const mzt_radio_profile *rp = &ipc->radio_cfg.profiles[i];
                bool act = rp->active || (strcmp(ipc->radio_cfg.active_profile, rp->name) == 0);
                float pw = mzt_measure_text_w(ui, rp->name, STYLE_SMALL) + 24.0f;
                if (pw < 76.0f) pw = 76.0f;
                if (px + pw > bx + bw && px > bx) { px = bx; y += 32.0f; }
                gishur_box pb = {px, y, pw, 26.0f, gishur_attach_idx_invalid(), 0U};
                dlg_emit_btn(ui, elem++, &pb, rp->name, act, act, bclip, DACT_RADIO_PROF_SEL, (int)i, 0, true);
                px += pw + 8.0f;
            }
            y += 34.0f;
        }
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Session Tuning", bclip);
        y += 26.0f;
        dlg_emit_stepper_row(ui, elem++, bx, y, bw, "Exploration (0 to 100)",
                             mzt_arena_printf(ui, "%d%%", d->radio_exploration), bclip,
                             DACT_RADIO_EXPL_DEC, DACT_RADIO_EXPL_INC, 0);
        y += 30.0f;
        /* Visual exploration bar */
        mzt_emit_fill_xywh(ui, elem, bx, y, bw, 6.0f, 3.0f, th->slider_trough, bclip);
        mzt_emit_fill_xywh(ui, elem++, bx, y, bw * ((float)d->radio_exploration / 100.0f), 6.0f, 3.0f, th->accent, bclip);
        y += 16.0f;
        dlg_emit_stepper_row(ui, elem++, bx, y, bw, "Batch size (tracks added per refill)",
                             mzt_arena_printf(ui, "%d tracks", d->radio_batch_size), bclip,
                             DACT_RADIO_BATCH_DEC, DACT_RADIO_BATCH_INC, 0);
        y += 32.0f;
        dlg_emit_stepper_row(ui, elem++, bx, y, bw, "Refill threshold (remaining tracks)",
                             mzt_arena_printf(ui, "%d tracks", d->radio_refill_threshold), bclip,
                             DACT_RADIO_REFILL_DEC, DACT_RADIO_REFILL_INC, 0);
        y += 32.0f;
        {
            gishur_box lb = {bx, y, bw - 168.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box ab = {bx + bw - 160.0f, y, 160.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &lb, "Anchor mode", STYLE_SMALL, th->text_primary, false, false, bclip);
            dlg_emit_btn(ui, elem++, &ab, ANCHOR_LABELS[d->radio_anchor_idx % 4], false, false, bclip, DACT_RADIO_ANCHOR_CYCLE, 0, 0, true);
            y += 32.0f;
        }
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Adventurous picks", d->radio_adventurous, bclip, DACT_RADIO_ADVENTUROUS, 0);
        y += 34.0f;
        break;
    }

    case MZT_DLG_TASTE_PROFILE: {
        const mzt_taste_profile *tp = ipc != NULL ? &ipc->taste_profile : NULL;
        gishur_box sum = {bx, y, bw, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &sum,
                      mzt_arena_printf(ui, "Total recorded listens: %d", tp != NULL ? tp->total_listens : 0),
                      STYLE_BODY_BOLD, th->text_primary, false, false, bclip);
        y += 28.0f;

        static const char *const ttabs[4] = {"Top Artists", "Top Genres", "Top Tracks", "Exclusions"};
        float tx = bx;
        for (int i = 0; i < 4; ++i) {
            float tw = (bw - 24.0f) * 0.25f;
            gishur_box tb = {tx, y, tw, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &tb, ttabs[i], d->taste_tab == i, d->taste_tab == i, bclip, DACT_TASTE_TAB, i, 0, true);
            tx += tw + 8.0f;
        }
        y += 36.0f;

        if (d->taste_tab < 3) {
            const mzt_taste_item *items = NULL;
            size_t cnt = 0U;
            if (tp != NULL) {
                if (d->taste_tab == 0) { items = tp->top_artists; cnt = tp->top_artist_count; }
                else if (d->taste_tab == 1) { items = tp->top_genres; cnt = tp->top_genre_count; }
                else { items = tp->top_tracks; cnt = tp->top_track_count; }
            }
            if (cnt == 0U) {
                gishur_box emp = {bx, y, bw, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &emp, "No taste profile entries available yet.",
                              STYLE_SMALL, th->text_muted, false, false, bclip);
                y += 28.0f;
            } else {
                for (size_t i = 0U; i < cnt; ++i) {
                    const mzt_taste_item *ti = &items[i];
                    gishur_box rb = {bx, y, bw, 32.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_fill(ui, elem, &rb, 4.0f, (i % 2U == 1U) ? th->row_alt : th->window_base, bclip);
                    const char *lbl = ti->subtitle[0]
                        ? mzt_arena_printf(ui, "%zu. %s - %s", i + 1U, ti->name, ti->subtitle)
                        : mzt_arena_printf(ui, "%zu. %s", i + 1U, ti->name);
                    gishur_box nb = {bx + 8.0f, y + 2.0f, bw - 200.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem, &nb, lbl, STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
                    double aff = ti->affinity;
                    if (aff < 0.0) aff = 0.0;
                    if (aff > 1.0) aff = 1.0;
                    mzt_emit_fill_xywh(ui, elem, bx + 8.0f, y + 22.0f, bw - 200.0f, 5.0f, 2.5f, th->slider_trough, bclip);
                    mzt_emit_fill_xywh(ui, elem, bx + 8.0f, y + 22.0f, (bw - 200.0f) * (float)aff, 5.0f, 2.5f, th->accent, bclip);
                    gishur_box cb = {bx + bw - 184.0f, y + 4.0f, 176.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem++, &cb,
                                  mzt_arena_printf(ui, "%d plays (%.0f%%)", ti->play_count, aff * 100.0),
                                  STYLE_CAPTION, th->text_secondary, false, true, bclip);
                    y += 36.0f;
                }
            }
        } else {
            gishur_box kb = {bx, y, 86.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &kb, TASTE_EXCL_KINDS[d->taste_excl_kind % 3], false, false, bclip, DACT_TASTE_EXCL_KIND, 0, 0, true);
            gishur_box inb = {bx + 94.0f, y, bw - 182.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_input_field(ui, elem++, &inb, 0, "Artist, genre, or track to exclude...", bclip);
            gishur_box addb = {bx + bw - 80.0f, y, 80.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &addb, "Exclude", true, false, bclip, DACT_TASTE_EXCL_ADD, 0, 0, true);
            y += 36.0f;
            if (tp == NULL || tp->exclusion_count == 0U) {
                gishur_box emp = {bx, y, bw, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &emp, "No exclusions configured.", STYLE_SMALL, th->text_muted, false, false, bclip);
                y += 26.0f;
            } else {
                for (size_t i = 0U; i < tp->exclusion_count; ++i) {
                    const mzt_taste_exclusion *ex = &tp->exclusions[i];
                    gishur_box rb = {bx, y, bw, 30.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_fill(ui, elem, &rb, 4.0f, (i % 2U == 1U) ? th->row_alt : th->window_base, bclip);
                    gishur_box tb = {bx + 10.0f, y + 2.0f, bw - 96.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem, &tb, mzt_arena_printf(ui, "[%s] %s", ex->kind, ex->value),
                                  STYLE_SMALL, th->text_primary, false, false, bclip);
                    gishur_box rmb = {bx + bw - 78.0f, y + 2.0f, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                    dlg_emit_btn(ui, elem++, &rmb, "Remove", false, false, bclip, DACT_TASTE_EXCL_REMOVE, (int)i, 0, true);
                    y += 34.0f;
                }
            }
        }
        break;
    }

    case MZT_DLG_RANKING: {
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Recommendation & Search Ranking Weights", bclip);
        y += 26.0f;
        if (ipc == NULL || ipc->ranking_weight_count == 0U) {
            gishur_box emp = {bx, y, bw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp, "Loading ranking weights...", STYLE_SMALL, th->text_muted, false, false, bclip);
            y += 28.0f;
        } else {
            for (size_t i = 0U; i < ipc->ranking_weight_count; ++i) {
                const mzt_ranking_weight *w = &ipc->ranking_weights[i];
                double val = (i < d->ranking_draft_count) ? d->ranking_draft[i] : w->value;
                double span = w->max_val - w->min_val;
                double frac = span > 1e-6 ? (val - w->min_val) / span : 0.0;
                if (frac < 0.0) frac = 0.0;
                if (frac > 1.0) frac = 1.0;

                dlg_emit_stepper_row(ui, elem++, bx, y, bw,
                                     w->label[0] ? w->label : w->key,
                                     mzt_arena_printf(ui, "%.2f", val), bclip,
                                     DACT_RANK_DEC, DACT_RANK_INC, (int)i);
                y += 28.0f;
                mzt_emit_fill_xywh(ui, elem, bx, y, bw - 168.0f, 5.0f, 2.5f, th->slider_trough, bclip);
                mzt_emit_fill_xywh(ui, elem++, bx, y, (bw - 168.0f) * (float)frac, 5.0f, 2.5f, th->accent, bclip);
                y += 14.0f;
            }
        }
        break;
    }

    case MZT_DLG_GENRE_CURATION: {
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Alias Selected Genre", bclip);
        y += 26.0f;
        const char *sel_genre = (ipc != NULL && d->selected_genre_idx >= 0 &&
                                 (size_t)d->selected_genre_idx < ipc->genre_count)
            ? ipc->genres[d->selected_genre_idx].name : "(select a genre below)";
        gishur_box gl = {bx, y, 160.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &gl, sel_genre, STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
        gishur_box inb = {bx + 166.0f, y, bw - 266.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &inb, 0, "Canonical target genre...", bclip);
        gishur_box ab = {bx + bw - 92.0f, y, 92.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &ab, "Set Alias", true, false, bclip, DACT_GENRE_ALIAS_APPLY, 0, 0, true);
        y += 38.0f;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Library Genres", bclip);
        y += 24.0f;
        if (ipc == NULL || ipc->genre_count == 0U) {
            gishur_box emp = {bx, y, bw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp, "No genres found in library.", STYLE_SMALL, th->text_muted, false, false, bclip);
            y += 28.0f;
        } else {
            for (size_t i = 0U; i < ipc->genre_count; ++i) {
                const mzt_genre_entry *ge = &ipc->genres[i];
                bool sel = (d->selected_genre_idx == (int)i);
                gishur_box rb = {bx, y, bw, 30.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 4.0f, sel ? th->row_selected : ((i % 2U == 1U) ? th->row_alt : th->window_base), bclip);
                const char *txt = ge->canonical[0]
                    ? mzt_arena_printf(ui, "%s -> %s (%d tracks)", ge->name, ge->canonical, ge->track_count)
                    : mzt_arena_printf(ui, "%s (%d tracks)", ge->name, ge->track_count);
                gishur_box tb = {bx + 8.0f, y + 2.0f, bw - 96.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem, &tb, txt, sel ? STYLE_SMALL_BOLD : STYLE_SMALL,
                              ge->hidden ? th->text_muted : th->text_primary, false, false, bclip);
                (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &tb, DACT_GENRE_SELECT, (int)i, 0);
                gishur_box hb = {bx + bw - 82.0f, y + 2.0f, 74.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                dlg_emit_btn(ui, elem++, &hb, ge->hidden ? "Unhide" : "Hide", false, ge->hidden, bclip,
                             DACT_GENRE_HIDE_TOGGLE, (int)i, 0, true);
                y += 34.0f;
            }
        }
        break;
    }

    case MZT_DLG_AUDIO_ANALYSIS: {
        const mzt_analysis_status *as = ipc != NULL ? &ipc->analysis_status : NULL;
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Audio Feature Analysis Status", bclip);
        y += 26.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Provider",
                        (as != NULL && as->provider[0]) ? as->provider : "Unavailable", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Availability",
                        (as != NULL && as->available) ? "Available" : "Not configured", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "State",
                        (as != NULL && as->running) ? "Running" : "Idle", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Analyzed / Total",
                        mzt_arena_printf(ui, "%d / %d tracks", as != NULL ? as->analyzed : 0, as != NULL ? as->total : 0), bclip);
        y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Pending / Failed",
                        mzt_arena_printf(ui, "%d pending, %d failed", as != NULL ? as->pending : 0, as != NULL ? as->failed : 0), bclip);
        y += 26.0f;
        double prog = as != NULL ? as->progress : 0.0;
        if (prog < 0.0) prog = 0.0;
        if (prog > 1.0) prog = 1.0;
        mzt_emit_fill_xywh(ui, elem, bx, y, bw, 10.0f, 5.0f, th->slider_trough, bclip);
        mzt_emit_fill_xywh(ui, elem++, bx, y, bw * (float)prog, 10.0f, 5.0f, th->accent, bclip);
        y += 18.0f;
        if (as != NULL && as->message[0] != '\0') {
            gishur_box mb = {bx, y, bw, 22.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &mb, as->message, STYLE_SMALL, th->text_secondary, false, false, bclip);
            y += 26.0f;
        }
        break;
    }

    case MZT_DLG_SEMANTIC_SEARCH: {
        const mzt_semantic_state *sm = ipc != NULL ? &ipc->semantic : NULL;
        gishur_box inb = {bx, y, bw - 98.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &inb, 0, "Describe a mood, texture, or style (e.g. warm late-night piano jazz)...", bclip);
        gishur_box sb = {bx + bw - 90.0f, y, 90.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &sb, (sm != NULL && sm->searching) ? "Searching..." : "Search",
                     true, false, bclip, DACT_SEMANTIC_RUN, 0, 0, true);
        y += 34.0f;
        gishur_box stline = {bx, y, bw, 20.0f, gishur_attach_idx_invalid(), 0U};
        const char *stxt = (sm != NULL && sm->available)
            ? mzt_arena_printf(ui, "Provider: %s | Indexed tracks: %d | Matches: %zu",
                               sm->provider[0] ? sm->provider : "ready", sm->indexed_tracks, sm->result_count)
            : ((sm != NULL && sm->message[0]) ? sm->message : "Semantic search provider not ready.");
        mzt_emit_text(ui, elem++, &stline, stxt, STYLE_CAPTION, th->text_secondary, false, false, bclip);
        y += 24.0f;
        if (sm != NULL && sm->result_count > 0U) {
            for (size_t i = 0U; i < sm->result_count; ++i) {
                const mzt_semantic_hit *sh = &sm->results[i];
                gishur_box rb = {bx, y, bw, 40.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 4.0f, (i % 2U == 1U) ? th->row_alt : th->window_base, bclip);
                gishur_box tb = {bx + 8.0f, y + 3.0f, bw - 210.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
                gishur_box ab = {bx + 8.0f, y + 20.0f, bw - 210.0f, 16.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem, &tb, sh->track.title, STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
                mzt_emit_text(ui, elem, &ab, mzt_arena_printf(ui, "%s | %s", sh->track.artist, sh->track.album),
                              STYLE_CAPTION, th->text_secondary, false, false, bclip);
                gishur_box scb = {bx + bw - 196.0f, y + 8.0f, 52.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem, &scb, mzt_arena_printf(ui, "%.0f%%", sh->similarity * 100.0),
                              STYLE_MONO_BOLD, th->accent, false, true, bclip);
                gishur_box pbtn = {bx + bw - 138.0f, y + 7.0f, 56.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                gishur_box ebtn = {bx + bw - 76.0f, y + 7.0f, 68.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                dlg_emit_btn(ui, elem, &pbtn, "Play", true, false, bclip, DACT_SEMANTIC_PLAY, (int)i, 0, true);
                dlg_emit_btn(ui, elem++, &ebtn, "Enqueue", false, false, bclip, DACT_SEMANTIC_ENQUEUE, (int)i, 0, true);
                y += 44.0f;
            }
        } else {
            gishur_box emp = {bx, y, bw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp, "Enter a query and press Enter or click Search.",
                          STYLE_SMALL, th->text_muted, false, false, bclip);
            y += 28.0f;
        }
        break;
    }

    case MZT_DLG_CHECKPOINT_RESTORE: {
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Recovery Folder", bclip);
        y += 26.0f;
        gishur_box inb = {bx, y, bw - 108.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &inb, 0, "/path/to/recovery/folder", bclip);
        gishur_box sb = {bx + bw - 100.0f, y, 100.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &sb, "Save Folder", true, false, bclip, DACT_CKPT_SAVE_FOLDER, 0, 0, true);
        y += 38.0f;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Available Checkpoints", bclip);
        y += 26.0f;
        if (ipc == NULL || ipc->checkpoint_count == 0U) {
            gishur_box emp = {bx, y, bw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp, "No recovery checkpoints found.", STYLE_SMALL, th->text_muted, false, false, bclip);
            y += 28.0f;
        } else {
            for (size_t i = 0U; i < ipc->checkpoint_count; ++i) {
                const mzt_checkpoint_entry *ce = &ipc->checkpoints[i];
                char sz[24] = "0 B";
                mzt_format_bytes((uint64_t)(ce->size_bytes > 0 ? ce->size_bytes : 0), sz);
                gishur_box rb = {bx, y, bw, 38.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 4.0f, (i % 2U == 1U) ? th->row_alt : th->window_base, bclip);
                gishur_box l1 = {bx + 8.0f, y + 3.0f, bw - 104.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
                gishur_box l2 = {bx + 8.0f, y + 20.0f, bw - 104.0f, 16.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem, &l1, ce->timestamp[0] ? ce->timestamp : ce->id,
                              STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
                mzt_emit_text(ui, elem, &l2,
                              mzt_arena_printf(ui, "%d tracks | %d playlists | %s", ce->track_count, ce->playlist_count, sz),
                              STYLE_CAPTION, th->text_secondary, false, false, bclip);
                gishur_box rbtn = {bx + bw - 88.0f, y + 6.0f, 80.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                dlg_emit_btn(ui, elem++, &rbtn, "Restore", false, false, bclip, DACT_CKPT_RESTORE, (int)i, 0, true);
                y += 42.0f;
            }
        }
        break;
    }

    case MZT_DLG_LEGACY_ADOPTION: {
        const mzt_legacy_adoption *la = ipc != NULL ? &ipc->legacy_adoption : NULL;
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Detected Legacy Database", bclip);
        y += 26.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Status",
                        (la != NULL && la->detected) ? "Detected" : "Not found", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Database Path",
                        (la != NULL && la->legacy_path[0]) ? la->legacy_path : "-", bclip); y += 22.0f;
        dlg_emit_kv_row(ui, elem++, bx, y, bw, "Contents",
                        mzt_arena_printf(ui, "%d tracks, %d ratings, %d playlists",
                                         la != NULL ? la->track_count : 0,
                                         la != NULL ? la->rating_count : 0,
                                         la != NULL ? la->playlist_count : 0), bclip);
        y += 28.0f;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Adoption Options", bclip);
        y += 26.0f;
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Adopt track and album ratings", d->legacy_adopt_ratings, bclip, DACT_LEGACY_RATINGS, 0);
        y += 30.0f;
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Adopt legacy playlists", d->legacy_adopt_playlists, bclip, DACT_LEGACY_PLAYLISTS, 0);
        y += 32.0f;
        if (la != NULL && la->message[0] != '\0') {
            gishur_box mb = {bx, y, bw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &mb, la->message, STYLE_SMALL_BOLD, th->accent, false, false, bclip);
            y += 26.0f;
        }
        break;
    }

    case MZT_DLG_LINK_ROOTS: {
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Relocate Library Path Prefix", bclip);
        y += 26.0f;
        gishur_box l1 = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &l1, "Old root prefix:", STYLE_SMALL, th->text_secondary, false, false, bclip);
        y += 20.0f;
        gishur_box in0 = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &in0, 0, "/old/music/path", bclip);
        y += 34.0f;
        gishur_box l2 = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &l2, "New root prefix:", STYLE_SMALL, th->text_secondary, false, false, bclip);
        y += 20.0f;
        gishur_box in1 = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &in1, 1, "/new/music/path", bclip);
        y += 38.0f;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Existing Root Links", bclip);
        y += 24.0f;
        if (ipc == NULL || ipc->link_root_count == 0U) {
            gishur_box emp = {bx, y, bw, 22.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp, "No active root links.", STYLE_SMALL, th->text_muted, false, false, bclip);
            y += 26.0f;
        } else {
            for (size_t i = 0U; i < ipc->link_root_count; ++i) {
                const mzt_link_root *lr = &ipc->link_roots[i];
                gishur_box rb = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 4.0f, (i % 2U == 1U) ? th->row_alt : th->window_base, bclip);
                gishur_box tb = {bx + 8.0f, y + 2.0f, bw - 16.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &tb,
                              mzt_arena_printf(ui, "%s -> %s (%d tracks)", lr->old_prefix, lr->new_prefix, lr->affected_tracks),
                              STYLE_MONO, th->text_primary, false, false, bclip);
                y += 32.0f;
            }
        }
        break;
    }

    case MZT_DLG_KEYBINDINGS: {
        static const char *const KB_TABS[7] = {
            "Navigation", "Queue", "Library", "File explorer", "Search", "Playlists", "Global"
        };
        float tab_x = bx;
        float tab_w = (bw - 24.0f) / 7.0f;
        for (int t = 0; t < 7; ++t) {
            gishur_box tb = {tab_x, y, tab_w, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &tb, KB_TABS[t], d->kb_tab == t, d->kb_tab == t, bclip,
                         DACT_KB_TAB, t, 0, true);
            tab_x += tab_w + 4.0f;
        }
        y += 34.0f;

        if (d->kb_tab >= 0 && d->kb_tab < MZT_KB_SCOPE_COUNT) {
            mzt_kb_scope sc = (mzt_kb_scope)d->kb_tab;

            /* Profile selector row */
            const char *pnames[8];
            const char *plabels[8];
            int pcnt = mzt_kb_scope_profiles(sc, pnames, plabels, 8);
            if (pcnt > 0) {
                gishur_box plbl = {bx, y + 3.0f, 70.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &plbl, "Profile:", STYLE_SMALL_BOLD, th->text_secondary, false, false, bclip);
                float px = bx + 74.0f;
                for (int p = 0; p < pcnt; ++p) {
                    bool act = (strcmp(ui->kb.scopes[sc].profile, pnames[p]) == 0);
                    float pw = 112.0f;
                    gishur_box pb = {px, y, pw, 26.0f, gishur_attach_idx_invalid(), 0U};
                    dlg_emit_btn(ui, elem++, &pb, plabels[p], act, act, bclip, DACT_KB_PROFILE, (int)sc, p, true);
                    px += pw + 6.0f;
                }
                y += 32.0f;
            }

            if (sc == MZT_KB_SCOPE_EXPLORER) {
                dlg_emit_switch_row(ui, elem++, bx, y, bw, "Show key hints below the file explorer",
                                    ui->kb.explorer_show_hints, bclip, DACT_KB_SHOW_HINTS, 0);
                y += 34.0f;
            } else if (sc == MZT_KB_SCOPE_LIBRARY) {
                dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Panel Focus Order (h / l)", bclip);
                y += 24.0f;
                for (int pid = 0; pid < MZT_LP_COUNT; ++pid) {
                    mzt_lib_panel_id lp = (mzt_lib_panel_id)pid;
                    bool inc = mzt_kb_focus_order_contains(&ui->kb, lp);
                    int ord_pos = -1;
                    for (int k = 0; k < ui->kb.focus_order_count; ++k) {
                        if (ui->kb.focus_order[k] == lp) { ord_pos = k; break; }
                    }
                    gishur_box fb = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_fill(ui, elem, &fb, 4.0f, (pid % 2 == 1) ? th->row_alt : th->window_base, bclip);
                    gishur_box fl = {bx + 8.0f, y + 3.0f, bw - 230.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                    const char *ftxt = ord_pos >= 0
                        ? mzt_arena_printf(ui, "%d. %s", ord_pos + 1, mzt_lib_panel_label(lp))
                        : mzt_arena_printf(ui, "-  %s (skipped)", mzt_lib_panel_label(lp));
                    mzt_emit_text(ui, elem, &fl, ftxt, STYLE_SMALL, inc ? th->text_primary : th->text_muted, false, false, bclip);
                    gishur_box bt = {bx + bw - 208.0f, y + 2.0f, 76.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                    gishur_box bu = {bx + bw - 126.0f, y + 2.0f, 58.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                    gishur_box bd = {bx + bw - 62.0f, y + 2.0f, 58.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                    dlg_emit_btn(ui, elem, &bt, inc ? "Included" : "Skipped", inc, inc, bclip, DACT_KB_FOCUS_TOGGLE, pid, 0, true);
                    dlg_emit_btn(ui, elem, &bu, "Up", false, false, bclip, DACT_KB_FOCUS_UP, pid, 0, true);
                    dlg_emit_btn(ui, elem++, &bd, "Down", false, false, bclip, DACT_KB_FOCUS_DOWN, pid, 0, true);
                    y += 30.0f;
                }
                y += 8.0f;
            }

            gishur_box tip = {bx, y, bw, 20.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &tip,
                          d->kb_capturing ? "Press the new key combination now (Esc cancels)..."
                                          : "Click a shortcut to rebind. Saved to keybindings.dsl.",
                          STYLE_CAPTION, d->kb_capturing ? th->accent : th->text_secondary, false, false, bclip);
            y += 24.0f;

            int acnt = 0;
            const mzt_kb_action_def *defs = mzt_kb_scope_actions(sc, &acnt);
            const char *last_grp = "";
            for (int i = 0; i < acnt; ++i) {
                if (defs[i].group != NULL && strcmp(defs[i].group, last_grp) != 0) {
                    last_grp = defs[i].group;
                    dlg_emit_section_hdr(ui, elem++, bx, y, bw, last_grp, bclip);
                    y += 22.0f;
                }
                bool capturing = (d->kb_capturing && d->rebinding_idx == i);
                bool custom = mzt_kb_action_is_customized(&ui->kb, sc, defs[i].id);
                gishur_box rb = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 4.0f, capturing ? th->row_selected : ((i % 2 == 1) ? th->row_alt : th->window_base), bclip);
                gishur_box lb = {bx + 8.0f, y + 3.0f, bw - 280.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem, &lb, defs[i].label, custom ? STYLE_SMALL_BOLD : STYLE_SMALL,
                              capturing ? th->text_on_accent : th->text_primary, false, false, bclip);
                char sc_txt[128];
                if (capturing) cat_copy(sc_txt, sizeof(sc_txt), "Press key...");
                else mzt_kb_format_action_keys(&ui->kb, sc, defs[i].id, sc_txt, sizeof(sc_txt));
                gishur_box b_key = {bx + bw - 264.0f, y + 2.0f, 152.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                gishur_box b_clr = {bx + bw - 106.0f, y + 2.0f, 48.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                gishur_box b_rst = {bx + bw - 54.0f, y + 2.0f, 50.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                dlg_emit_btn(ui, elem, &b_key, sc_txt, capturing, capturing, bclip, DACT_KB_REBIND, i, 0, true);
                dlg_emit_btn(ui, elem, &b_clr, "Clear", false, false, bclip, DACT_KB_UNBIND, i, 0, true);
                dlg_emit_btn(ui, elem++, &b_rst, "Reset", false, custom, bclip, DACT_KB_RESET_ACTION, i, 0, true);
                y += 30.0f;
            }
        } else {
            /* Read-only reference tables: Search (4), Playlists (5), Global (6) */
            int rcnt = 0;
            const mzt_kb_ref_row *rows = NULL;
            if (d->kb_tab == 4) rows = mzt_kb_search_reference(&rcnt);
            else if (d->kb_tab == 5) rows = mzt_kb_playlists_reference(&rcnt);
            else rows = mzt_kb_global_reference(&rcnt);

            gishur_box note = {bx, y, bw, 20.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &note, "Read-only keyboard reference.", STYLE_CAPTION, th->text_muted, false, false, bclip);
            y += 24.0f;
            for (int i = 0; i < rcnt; ++i) {
                if (rows[i].key == NULL || rows[i].key[0] == '\0') {
                    dlg_emit_section_hdr(ui, elem++, bx, y, bw, rows[i].desc, bclip);
                    y += 24.0f;
                } else {
                    gishur_box rb = {bx, y, bw, 26.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_fill(ui, elem, &rb, 3.0f, (i % 2 == 1) ? th->row_alt : th->window_base, bclip);
                    gishur_box kb = {bx + 8.0f, y + 2.0f, 170.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                    gishur_box db = {bx + 186.0f, y + 2.0f, bw - 194.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem, &kb, rows[i].key, STYLE_MONO_BOLD, th->accent, false, false, bclip);
                    mzt_emit_text(ui, elem++, &db, rows[i].desc, STYLE_SMALL, th->text_primary, false, false, bclip);
                    y += 28.0f;
                }
            }
        }
        break;
    }

    case MZT_DLG_TRACK_INFO_CFG: {
        static const char *const ALIGNS[3] = {"left", "center", "right"};
        static const char *const ALIGN_LABELS[3] = {"Left", "Center", "Right"};
        static const char *const TI_FIELD_LABELS[6] = {"Title", "Artist", "Album", "Year", "Format", "File"};

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Layout & Overflow", bclip);
        y += 26.0f;
        gishur_box albl = {bx, y + 4.0f, 110.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &albl, "Text alignment:", STYLE_SMALL, th->text_secondary, false, false, bclip);
        float ax = bx + 120.0f;
        for (int i = 0; i < 3; ++i) {
            bool act = (strcasecmp(ui->layout.ti_align, ALIGNS[i]) == 0);
            gishur_box ab = {ax, y, 86.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &ab, ALIGN_LABELS[i], act, act, bclip, DACT_TI_ALIGN, i, 0, true);
            ax += 92.0f;
        }
        y += 34.0f;

        gishur_box slbl = {bx, y + 4.0f, 160.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &slbl,
                      mzt_arena_printf(ui, "Line spacing: %d px", ui->layout.ti_line_spacing),
                      STYLE_SMALL, th->text_primary, false, false, bclip);
        gishur_box sdec = {bx + 180.0f, y, 36.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box sinc = {bx + 222.0f, y, 36.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem, &sdec, "-", false, false, bclip, DACT_TI_SPACING_DEC, 0, 0, true);
        dlg_emit_btn(ui, elem++, &sinc, "+", false, false, bclip, DACT_TI_SPACING_INC, 0, 0, true);
        y += 34.0f;

        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Scroll long lines instead of truncating",
                            ui->layout.ti_overflow_scroll, bclip, DACT_TI_OVERFLOW, 0);
        y += 36.0f;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Visible Fields & Order", bclip);
        y += 26.0f;
        for (int pos = 0; pos < 6; ++pos) {
            int fid = ui->layout.ti_field_order[pos];
            if (fid < 0 || fid > 5) fid = pos;
            bool vis = ui->layout.ti_field_visible[fid];
            gishur_box rb = {bx, y, bw, 32.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, elem, &rb, 4.0f, (pos % 2 == 1) ? th->row_alt : th->window_base, bclip);
            gishur_box lb = {bx + 10.0f, y + 4.0f, bw - 220.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &lb, mzt_arena_printf(ui, "%d. %s", pos + 1, TI_FIELD_LABELS[fid]),
                          STYLE_SMALL_BOLD, vis ? th->text_primary : th->text_muted, false, false, bclip);
            gishur_box bv = {bx + bw - 208.0f, y + 3.0f, 76.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box bu = {bx + bw - 126.0f, y + 3.0f, 58.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box bd = {bx + bw - 62.0f, y + 3.0f, 58.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem, &bv, vis ? "Shown" : "Hidden", vis, vis, bclip, DACT_TI_FIELD_TOGGLE, fid, 0, true);
            dlg_emit_btn(ui, elem, &bu, "Up", false, false, bclip, DACT_TI_FIELD_UP, pos, 0, true);
            dlg_emit_btn(ui, elem++, &bd, "Down", false, false, bclip, DACT_TI_FIELD_DOWN, pos, 0, true);
            y += 36.0f;
        }
        break;
    }

    case MZT_DLG_PLAYLIST_IMPORT: {
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Import Playlist File (.m3u, .m3u8, .pls, .xspf)", bclip);
        y += 26.0f;
        gishur_box l1 = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &l1, "Playlist file path:", STYLE_SMALL, th->text_secondary, false, false, bclip);
        y += 20.0f;
        gishur_box in0 = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &in0, 0, "/path/to/playlist.m3u8", bclip);
        y += 36.0f;
        gishur_box l2 = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &l2, "Playlist name (optional):", STYLE_SMALL, th->text_secondary, false, false, bclip);
        y += 20.0f;
        gishur_box in1 = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &in1, 1, "Leave blank to use filename", bclip);
        y += 38.0f;
        if (ipc != NULL && ipc->playlist_import.has_result) {
            const mzt_playlist_import_result *ir = &ipc->playlist_import;
            gishur_box res = {bx, y, bw, 46.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, elem, &res, 5.0f, th->window_base, bclip);
            mzt_emit_border(ui, elem, &res, 5.0f, 1.0f, ir->ok ? th->ok_green : th->accent, bclip);
            gishur_box r1 = {bx + 10.0f, y + 6.0f, bw - 20.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box r2 = {bx + 10.0f, y + 24.0f, bw - 20.0f, 16.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &r1, ir->message, STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
            mzt_emit_text(ui, elem++, &r2,
                          mzt_arena_printf(ui, "Imported: %d | Unmatched: %d", ir->imported_count, ir->unmatched_count),
                          STYLE_CAPTION, th->text_secondary, false, false, bclip);
            y += 52.0f;
        }
        break;
    }

    case MZT_DLG_PANEL_ORDER: {
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Library & Workspace Panels", bclip);
        y += 26.0f;
        for (int pos = 0; pos < 4; ++pos) {
            int pid = ui->layout.panel_order[pos];
            if (pid < 0 || pid > 3) pid = pos;
            bool vis = true;
            if (pid == 0) vis = ui->layout.show_artist_sidebar;
            else if (pid == 1) vis = ui->layout.show_album_grid;
            else if (pid == 2) vis = ui->layout.show_tracks_pane;
            else if (pid == 3) vis = ui->layout.show_right_sidebar;

            gishur_box rb = {bx, y, bw, 36.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, elem, &rb, 5.0f, (pos % 2 == 1) ? th->row_alt : th->window_base, bclip);
            gishur_box lb = {bx + 12.0f, y + 4.0f, bw - 230.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &lb, mzt_arena_printf(ui, "%d. %s", pos + 1, PANEL_NAMES[pid]),
                          STYLE_BODY_BOLD, vis ? th->text_primary : th->text_muted, false, false, bclip);
            gishur_box b_vis = {bx + bw - 210.0f, y + 5.0f, 76.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box b_up  = {bx + bw - 126.0f, y + 5.0f, 58.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box b_dn  = {bx + bw - 62.0f, y + 5.0f, 58.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem, &b_vis, vis ? "Visible" : "Hidden", vis, vis, bclip, DACT_PANEL_TOGGLE, pid, 0, true);
            dlg_emit_btn(ui, elem, &b_up, "Up", false, false, bclip, DACT_PANEL_UP, pos, 0, true);
            dlg_emit_btn(ui, elem++, &b_dn, "Down", false, false, bclip, DACT_PANEL_DOWN, pos, 0, true);
            y += 42.0f;
        }
        break;
    }

    case MZT_DLG_COLUMN_OPTIONS: {
        float tx = bx;
        for (int i = 0; i < 4; ++i) {
            float tw = (bw - 24.0f) * 0.25f;
            gishur_box tb = {tx, y, tw, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &tb, COL_TABLE_NAMES[i], d->col_table_idx == i, d->col_table_idx == i,
                         bclip, DACT_COL_TABLE_TAB, i, 0, true);
            tx += tw + 8.0f;
        }
        y += 34.0f;
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Separate Art column",
                            ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH,
                            bclip, DACT_COL_ART_SEP, 0);
        y += 28.0f;
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Inline Art inside Title column",
                            ui->layout.tracks_art_mode == MZT_ART_INLINE || ui->layout.tracks_art_mode == MZT_ART_BOTH,
                            bclip, DACT_COL_ART_INLINE, 0);
        y += 32.0f;

        dlg_emit_section_hdr(ui, elem++, bx, y, bw,
                             mzt_arena_printf(ui, "Columns for %s Table", COL_TABLE_NAMES[d->col_table_idx % 4]), bclip);
        y += 24.0f;
        mzt_col_table *tbl = &ui->layout.track_cols;
        for (int i = 0; i < tbl->count; ++i) {
            const mzt_col_spec *cs = &tbl->cols[i];
            gishur_box rb = {bx, y, bw, 32.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, elem, &rb, 4.0f, (i % 2 == 1) ? th->row_alt : th->window_base, bclip);
            gishur_box b_vis = {bx + 6.0f, y + 3.0f, 54.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem, &b_vis, cs->visible ? "Show" : "Hide", cs->visible, cs->visible,
                         bclip, DACT_COL_TOGGLE, i, 0, true);
            gishur_box lb = {bx + 68.0f, y + 3.0f, bw - 376.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &lb, cs->label[0] ? cs->label : cs->key, STYLE_SMALL_BOLD,
                          cs->visible ? th->text_primary : th->text_muted, false, false, bclip);
            gishur_box b_wm = {bx + bw - 302.0f, y + 3.0f, 26.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box b_wv = {bx + bw - 272.0f, y + 3.0f, 50.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box b_wp = {bx + bw - 218.0f, y + 3.0f, 26.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box b_pr = {bx + bw - 186.0f, y + 3.0f, 84.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box b_up = {bx + bw - 96.0f, y + 3.0f, 44.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box b_dn = {bx + bw - 48.0f, y + 3.0f, 44.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem, &b_wm, "-", false, false, bclip, DACT_COL_WIDTH_DEC, i, -10, true);
            mzt_emit_text(ui, elem, &b_wv, mzt_arena_printf(ui, "%.0fpx", cs->baseline_width),
                          STYLE_MONO, th->text_secondary, true, false, bclip);
            dlg_emit_btn(ui, elem, &b_wp, "+", false, false, bclip, DACT_COL_WIDTH_INC, i, 10, true);
            dlg_emit_btn(ui, elem, &b_pr, mzt_col_priority_name(cs->priority), false, cs->priority == MZT_COL_KEEP,
                         bclip, DACT_COL_PRIO_CYCLE, i, 0, true);
            dlg_emit_btn(ui, elem, &b_up, "Up", false, false, bclip, DACT_COL_UP, i, 0, true);
            dlg_emit_btn(ui, elem++, &b_dn, "Dn", false, false, bclip, DACT_COL_DOWN, i, 0, true);
            y += 36.0f;
        }
        break;
    }

    case MZT_DLG_PLAYBACK_RESUME: {
        const mzt_playback_resume *pr = ipc != NULL ? &ipc->playback_resume : NULL;
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Saved Playback Session", bclip);
        y += 26.0f;
        if (pr == NULL || !pr->available) {
            gishur_box emp = {bx, y, bw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp,
                          (pr != NULL && pr->message[0]) ? pr->message : "No saved playback session to resume.",
                          STYLE_SMALL, th->text_muted, false, false, bclip);
            y += 28.0f;
        } else {
            char pos_s[32] = "0:00", dur_s[32] = "0:00";
            mzt_format_duration(pr->position_sec, pos_s);
            mzt_format_duration(pr->duration_sec, dur_s);
            dlg_emit_kv_row(ui, elem++, bx, y, bw, "Track", pr->title, bclip); y += 22.0f;
            dlg_emit_kv_row(ui, elem++, bx, y, bw, "Artist", pr->artist, bclip); y += 22.0f;
            dlg_emit_kv_row(ui, elem++, bx, y, bw, "Album", pr->album, bclip); y += 22.0f;
            dlg_emit_kv_row(ui, elem++, bx, y, bw, "Position",
                            mzt_arena_printf(ui, "%s / %s", pos_s, dur_s), bclip); y += 22.0f;
            dlg_emit_kv_row(ui, elem++, bx, y, bw, "Queue Slot",
                            mzt_arena_printf(ui, "#%d of %d", pr->queue_index + 1, pr->queue_count), bclip); y += 22.0f;
            dlg_emit_kv_row(ui, elem++, bx, y, bw, "Saved At", pr->saved_at, bclip); y += 26.0f;
        }
        break;
    }

    case MZT_DLG_SCROBBLE_CREDS: {
        dlg_emit_section_hdr(ui, elem++, bx, y, bw,
                             d->scrob_edit_mode ? "Edit Scrobbler Credentials" : "Add Scrobbler Destination", bclip);
        y += 26.0f;
        if (!d->scrob_edit_mode) {
            float kx = bx;
            for (int i = 0; i < 3; ++i) {
                float kw = (bw - 16.0f) / 3.0f;
                gishur_box kb = {kx, y, kw, 26.0f, gishur_attach_idx_invalid(), 0U};
                dlg_emit_btn(ui, elem++, &kb, SCROB_KIND_LABELS[i], d->scrob_kind_idx == i,
                             d->scrob_kind_idx == i, bclip, DACT_SCROB_KIND_SEL, i, 0, true);
                kx += kw + 8.0f;
            }
            y += 34.0f;
            gishur_box ln = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &ln, "Destination Name:", STYLE_SMALL, th->text_secondary, false, false, bclip);
            y += 20.0f;
            gishur_box in0 = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_input_field(ui, elem++, &in0, 0, SCROB_KIND_LABELS[d->scrob_kind_idx % 3], bclip);
            y += 34.0f;
        } else {
            dlg_emit_kv_row(ui, elem++, bx, y, bw, "Destination ID", d->scrob_edit_id, bclip);
            y += 26.0f;
        }
        gishur_box le = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &le, "API Endpoint URL:", STYLE_SMALL, th->text_secondary, false, false, bclip);
        y += 20.0f;
        gishur_box in1 = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &in1, 1, SCROB_KIND_DEFAULTS[d->scrob_kind_idx % 3], bclip);
        y += 34.0f;
        gishur_box lu = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &lu, "Username:", STYLE_SMALL, th->text_secondary, false, false, bclip);
        y += 20.0f;
        gishur_box in2 = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &in2, 2, "Optional account username", bclip);
        y += 34.0f;

        gishur_box lt = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &lt, "API Token / Secret (protected, scrubbed on submit/close):",
                      STYLE_SMALL, th->text_secondary, false, false, bclip);
        y += 20.0f;
        gishur_box pwb = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_password_field(ui, elem++, &pwb, "Paste or type API token...", bclip);
        y += 34.0f;
        dlg_emit_switch_row(ui, elem++, bx, y, bw, "Reveal API token briefly", d->scrob_token_reveal, bclip, DACT_SCROB_REVEAL, 0);
        y += 32.0f;
        if (d->scrob_edit_mode &&
            (strcasecmp(d->scrob_edit_id, "lastfm") == 0 || strcasecmp(d->scrob_edit_id, "last.fm") == 0)) {
            gishur_box lfm = {bx, y, 180.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &lfm, "Sign in with Last.fm", false, false, bclip, DACT_SCROB_LASTFM_AUTH, 0, 0, true);
            y += 34.0f;
        }
        break;
    }

    default:
        break;
    }

    /* Update scroll bounds & emit unified hover-expanding overlay scrollbar when overflowing */
    double content_h = (double)(y - start_y);
    d->max_scroll = content_h > (double)bh ? (content_h - (double)bh + 8.0) : 0.0;
    if (d->scroll_y > d->max_scroll) d->scroll_y = d->max_scroll;
    if (d->scroll_y < 0.0) d->scroll_y = 0.0;
    mzt_emit_overlay_scrollbar_ex(ui, &d->sb, &d->body_rect, d->scroll_y,
                                  d->max_scroll, (double)d->body_rect.height,
                                  ID_DLG_BODY, 0U, true);

    /* Footer bar */
    mzt_emit_fill(ui, ID_DLG_FOOTER, &ftr_box, 8.0f, th->window_base, 0U);
    mzt_emit_fill_xywh(ui, ID_DLG_FOOTER, ftr_box.x, ftr_box.y, ftr_box.width, 1.0f, 0.0f, th->hairline_dark, 0U);

    const char *f_notice = d->notice[0] != '\0' ? d->notice
        : ((ipc != NULL && ipc->dialog_notice[0] != '\0') ? ipc->dialog_notice : "");
    bool f_err = d->notice[0] != '\0' ? d->notice_is_error
        : (ipc != NULL && ipc->dialog_notice_is_error);
    if (f_notice[0] != '\0') {
        gishur_box nb = {ftr_box.x + 14.0f, ftr_box.y + 8.0f, ftr_box.width * 0.48f, 30.0f,
                         gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_DLG_FOOTER, &nb, f_notice, STYLE_CAPTION,
                      f_err ? MZT_RGBA(210, 62, 62, 255) : th->text_secondary, false, false, 0U);
    }

    /* Right-aligned dialog primary/secondary footer buttons */
    float rx = ftr_box.x + ftr_box.width - 14.0f;
    float fy = ftr_box.y + 9.0f;
    switch (d->active) {
    case MZT_DLG_SOURCE_DIRS: {
        gishur_box b1 = {rx - 96.0f, fy, 96.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Scan Now", true, false, 0U, DACT_SRC_SCAN, 0, 0, false);
        rx -= 104.0f;
        if (ipc != NULL && ipc->scan_running) {
            gishur_box b2 = {rx - 104.0f, fy, 104.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &b2, "Cancel Scan", false, false, 0U, DACT_SRC_CANCEL_SCAN, 0, 0, false);
        } else {
            gishur_box b2 = {rx - 110.0f, fy, 110.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &b2, "Force Rescan", false, false, 0U, DACT_SRC_FORCE_RESCAN, 0, 0, false);
        }
        break;
    }
    case MZT_DLG_PLAYBACK_PROFILE: {
        gishur_box b1 = {rx - 90.0f, fy, 90.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Apply", true, false, 0U, DACT_AUDIO_APPLY, 0, 0, false);
        break;
    }
    case MZT_DLG_ARTWORK_CACHE: {
        gishur_box b1 = {rx - 108.0f, fy, 108.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Save Budget", true, false, 0U, DACT_ART_BUDGET_SAVE, 0, 0, false);
        rx -= 116.0f;
        gishur_box b2 = {rx - 104.0f, fy, 104.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b2, "Clear Cache", false, false, 0U, DACT_ART_CLEAR, 0, 0, false);
        break;
    }
    case MZT_DLG_RADIO_CUSTOM: {
        gishur_box b1 = {rx - 96.0f, fy, 96.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Save Config", true, false, 0U, DACT_RADIO_SAVE, 0, 0, false);
        rx -= 104.0f;
        if (ipc != NULL && ipc->radio_active) {
            gishur_box b2 = {rx - 90.0f, fy, 90.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &b2, "Stop Radio", false, false, 0U, DACT_RADIO_STOP, 0, 0, false);
            rx -= 98.0f;
            gishur_box b3 = {rx - 82.0f, fy, 82.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &b3, "Refresh", false, false, 0U, DACT_RADIO_REFRESH, 0, 0, false);
        } else {
            gishur_box b2 = {rx - 96.0f, fy, 96.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &b2, "Start Radio", false, false, 0U, DACT_RADIO_START, 0, 0, false);
        }
        break;
    }
    case MZT_DLG_RANKING: {
        gishur_box b1 = {rx - 86.0f, fy, 86.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Apply", true, false, 0U, DACT_RANK_APPLY, 0, 0, false);
        rx -= 94.0f;
        gishur_box b2 = {rx - 126.0f, fy, 126.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b2, "Reset Defaults", false, false, 0U, DACT_RANK_RESET, 0, 0, false);
        break;
    }
    case MZT_DLG_GENRE_CURATION: {
        gishur_box b1 = {rx - 118.0f, fy, 118.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Reset Curation", false, false, 0U, DACT_GENRE_RESET, 0, 0, false);
        break;
    }
    case MZT_DLG_AUDIO_ANALYSIS: {
        if (ipc != NULL && ipc->analysis_status.running) {
            gishur_box b1 = {rx - 116.0f, fy, 116.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &b1, "Cancel Analysis", false, false, 0U, DACT_ANALYSIS_CANCEL, 0, 0, false);
        } else {
            gishur_box b1 = {rx - 116.0f, fy, 116.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &b1, "Start Analysis", true, false, 0U, DACT_ANALYSIS_START, 0, 0, false);
            rx -= 124.0f;
            gishur_box b2 = {rx - 128.0f, fy, 128.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &b2, "Force Re-analyze", false, false, 0U, DACT_ANALYSIS_FORCE, 0, 0, false);
        }
        break;
    }
    case MZT_DLG_LEGACY_ADOPTION: {
        gishur_box b1 = {rx - 116.0f, fy, 116.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Run Adoption", true, false, 0U, DACT_LEGACY_RUN, 0, 0, false);
        break;
    }
    case MZT_DLG_LINK_ROOTS: {
        gishur_box b1 = {rx - 106.0f, fy, 106.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Apply Link", true, false, 0U, DACT_LINK_APPLY, 0, 0, false);
        break;
    }
    case MZT_DLG_KEYBINDINGS: {
        gishur_box b1 = {rx - 134.0f, fy, 134.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Reset Scope", false, false, 0U, DACT_KB_RESET_ALL, 0, 0, false);
        break;
    }
    case MZT_DLG_TRACK_INFO_CFG: {
        gishur_box b1 = {rx - 126.0f, fy, 126.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Reset Defaults", false, false, 0U, DACT_TI_RESET, 0, 0, false);
        break;
    }
    case MZT_DLG_PLAYLIST_IMPORT: {
        gishur_box b1 = {rx - 120.0f, fy, 120.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Import Playlist", true, false, 0U, DACT_PL_IMPORT_RUN, 0, 0, false);
        break;
    }
    case MZT_DLG_PANEL_ORDER: {
        gishur_box b1 = {rx - 118.0f, fy, 118.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Reset Panels", false, false, 0U, DACT_PANEL_RESET, 0, 0, false);
        break;
    }
    case MZT_DLG_COLUMN_OPTIONS: {
        gishur_box b1 = {rx - 126.0f, fy, 126.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Reset Defaults", false, false, 0U, DACT_COL_RESET, 0, 0, false);
        break;
    }
    case MZT_DLG_PLAYBACK_RESUME: {
        gishur_box b1 = {rx - 100.0f, fy, 100.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, "Resume", true, false, 0U, DACT_RESUME_APPLY, 0, 0, false);
        rx -= 108.0f;
        gishur_box b2 = {rx - 94.0f, fy, 94.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b2, "Dismiss", false, false, 0U, DACT_RESUME_DISMISS, 0, 0, false);
        break;
    }
    case MZT_DLG_SCROBBLE_CREDS: {
        gishur_box b1 = {rx - 128.0f, fy, 128.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b1, d->scrob_edit_mode ? "Save Credentials" : "Add Destination",
                     true, false, 0U, DACT_SCROB_SUBMIT, 0, 0, false);
        break;
    }
    default:
        break;
    }
}

/* ==================== Dialog Action Dispatch & Input Handling ==================== */

static void dlg_submit_scrobble_creds(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    const char *name = p6_text_input_text(&d->inputs[0]);
    const char *ep = p6_text_input_text(&d->inputs[1]);
    const char *user = p6_text_input_text(&d->inputs[2]);

    char tok[sizeof(d->scrob_token_buf) + 1U];
    size_t tlen = d->scrob_token_pw.byte_len;
    if (tlen > sizeof(d->scrob_token_buf)) tlen = sizeof(d->scrob_token_buf);
    if (tlen > 0U) memcpy(tok, d->scrob_token_buf, tlen);
    tok[tlen] = '\0';

    bool ok = false;
    if (ipc != NULL) {
        if (d->scrob_edit_mode) {
            ok = mzt_ipc_scrobbler_credentials_set(ipc, d->scrob_edit_id, user, ep, tok);
        } else {
            const char *kind = SCROB_KINDS[d->scrob_kind_idx % 3];
            ok = mzt_ipc_scrobbler_add(ipc, kind,
                                       name[0] ? name : SCROB_KIND_LABELS[d->scrob_kind_idx % 3],
                                       ep[0] ? ep : SCROB_KIND_DEFAULTS[d->scrob_kind_idx % 3],
                                       user, tok);
        }
    }
    p6_secure_zero(tok, sizeof(tok));
    mzt_dialogs_scrub_secret(ui);
    if (ok) {
        mzt_ui_set_notice(ui, d->scrob_edit_mode ? "Scrobbler credentials submitted" : "Scrobbler destination added");
        mzt_dialogs_close(ui, win);
    } else {
        cat_copy(d->notice, sizeof(d->notice), "Failed to submit scrobbler settings.");
        d->notice_is_error = true;
    }
}

static bool dlg_execute_action(mzt_ui *ui, const mzt_dlg_hit *h, float mx, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;

    switch (h->action_id) {
    /* 1. Source Directories */
    case DACT_SRC_ADD: {
        const char *p = p6_text_input_text(&d->inputs[0]);
        if (p[0] != '\0' && ipc != NULL) {
            (void)mzt_ipc_library_roots_add(ipc, p);
            (void)p6_text_input_clear(&d->inputs[0]);
            cat_copy(d->notice, sizeof(d->notice), "Added source directory.");
            d->notice_is_error = false;
        }
        return true;
    }
    case DACT_SRC_REMOVE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->lib_root_count) {
            (void)mzt_ipc_library_roots_remove(ipc, st->lib_roots[h->index].id, st->lib_roots[h->index].path);
        }
        return true;
    case DACT_SRC_SCAN:
        if (ipc != NULL) (void)mzt_ipc_library_scan_start(ipc, false);
        cat_copy(d->notice, sizeof(d->notice), "Library scan started.");
        d->notice_is_error = false;
        return true;
    case DACT_SRC_FORCE_RESCAN:
        if (ipc != NULL) (void)mzt_ipc_library_scan_start(ipc, true);
        cat_copy(d->notice, sizeof(d->notice), "Force rescan started.");
        d->notice_is_error = false;
        return true;
    case DACT_SRC_CANCEL_SCAN:
        if (ipc != NULL) (void)mzt_ipc_library_scan_cancel(ipc);
        cat_copy(d->notice, sizeof(d->notice), "Library scan cancellation requested.");
        d->notice_is_error = false;
        return true;

    /* 2. Playback Profile */
    case DACT_AUDIO_MODE_SHARED:
        d->audio_exclusive = false;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_MODE_BITPERFECT:
        d->audio_exclusive = true;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_SINK_SEL:
        if (h->index >= 0 && h->index < 4) {
            d->audio_shared_sink_idx = h->index;
            d->audio_exclusive = false;
            d->audio_draft_dirty = true;
        }
        return true;
    case DACT_AUDIO_SHARED_EP_SEL:
        if (st != NULL && h->index >= 0 && (size_t)h->index < st->audio_profile.device_count) {
            const mzt_audio_device *dev = &st->audio_profile.devices[h->index];
            if (dev->is_default || strcmp(dev->id, "default") == 0) {
                d->audio_shared_endpoint[0] = '\0';
            } else {
                cat_copy(d->audio_shared_endpoint, sizeof(d->audio_shared_endpoint), dev->id);
            }
            d->audio_exclusive = false;
            d->audio_draft_dirty = true;
        }
        return true;
    case DACT_AUDIO_SHARED_FALLBACK:
        d->audio_shared_fallback = !d->audio_shared_fallback;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_SW_VOL:
        d->audio_software_volume = !d->audio_software_volume;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_ALLOW_RESAMPLE:
        d->audio_allow_resample = !d->audio_allow_resample;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_RELEASE_ON_PAUSE:
        d->audio_release_on_pause = !d->audio_release_on_pause;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_DIRECT_DEV_SEL:
        if (st != NULL && h->index >= 0 && (size_t)h->index < st->audio_profile.device_count) {
            cat_copy(d->audio_direct_device, sizeof(d->audio_direct_device), st->audio_profile.devices[h->index].id);
            d->audio_exclusive = true;
            d->audio_draft_dirty = true;
        }
        return true;
    case DACT_AUDIO_DIRECT_TAKEOVER:
        if (ipc != NULL && d->audio_direct_device[0] != '\0') {
            if (h->index != 0) {
                (void)mzt_ipc_audio_device_takeover(ipc, d->audio_direct_device);
                cat_copy(d->notice, sizeof(d->notice), "Requesting device takeover from PipeWire...");
            } else {
                (void)mzt_ipc_audio_device_release(ipc, d->audio_direct_device);
                cat_copy(d->notice, sizeof(d->notice), "Releasing device back to PipeWire...");
            }
            d->notice_is_error = false;
        }
        return true;
    case DACT_AUDIO_AUTO_RELEASE:
        d->audio_auto_release = !d->audio_auto_release;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_AUTO_REL_DEC:
        d->audio_auto_release_sec -= (d->audio_auto_release_sec > 10 ? 5 : 1);
        if (d->audio_auto_release_sec < 1) d->audio_auto_release_sec = 1;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_AUTO_REL_INC:
        d->audio_auto_release_sec += (d->audio_auto_release_sec >= 10 ? 5 : 1);
        if (d->audio_auto_release_sec > 600) d->audio_auto_release_sec = 600;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_READAHEAD_DEC:
        d->audio_read_ahead_mb -= 16;
        if (d->audio_read_ahead_mb < 0) d->audio_read_ahead_mb = 0;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_READAHEAD_INC:
        d->audio_read_ahead_mb += 16;
        if (d->audio_read_ahead_mb > 1024) d->audio_read_ahead_mb = 1024;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_DEV_SEL:
        if (st != NULL && h->index >= 0 && (size_t)h->index < st->audio_profile.device_count) {
            cat_copy(d->audio_device_id, sizeof(d->audio_device_id), st->audio_profile.devices[h->index].id);
            d->audio_draft_dirty = true;
        }
        return true;
    case DACT_AUDIO_EXCLUSIVE:
        d->audio_exclusive = !d->audio_exclusive;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_GAPLESS:
        d->audio_gapless = !d->audio_gapless;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_RG_CYCLE:
        d->audio_rg_idx = (d->audio_rg_idx + 1) % 3;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_PREAMP_DEC:
        d->audio_preamp_db -= 0.5;
        if (d->audio_preamp_db < -12.0) d->audio_preamp_db = -12.0;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_PREAMP_INC:
        d->audio_preamp_db += 0.5;
        if (d->audio_preamp_db > 12.0) d->audio_preamp_db = 12.0;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_BUF_DEC:
        d->audio_buffer_ms -= 20;
        if (d->audio_buffer_ms < 20) d->audio_buffer_ms = 20;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_BUF_INC:
        d->audio_buffer_ms += 20;
        if (d->audio_buffer_ms > 2000) d->audio_buffer_ms = 2000;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_XFADE_DEC:
        d->audio_crossfade_ms -= 250;
        if (d->audio_crossfade_ms < 0) d->audio_crossfade_ms = 0;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_XFADE_INC:
        d->audio_crossfade_ms += 250;
        if (d->audio_crossfade_ms > 10000) d->audio_crossfade_ms = 10000;
        d->audio_draft_dirty = true;
        return true;
    case DACT_AUDIO_RESAMPLE_CYCLE: {
        int cur = 0;
        for (int i = 0; i < 6; ++i) {
            if (RESAMPLE_RATES[i] == d->audio_resample_rate) { cur = i; break; }
        }
        d->audio_resample_rate = RESAMPLE_RATES[(cur + 1) % 6];
        d->audio_draft_dirty = true;
        return true;
    }
    case DACT_AUDIO_APPLY:
        if (ipc != NULL) {
            (void)mzt_ipc_audio_profile_set_full(
                ipc, d->audio_exclusive,
                SHARED_SINK_KEYS[d->audio_shared_sink_idx % 4],
                d->audio_shared_endpoint,
                d->audio_shared_fallback,
                d->audio_software_volume,
                d->audio_allow_resample,
                d->audio_release_on_pause,
                d->audio_direct_device,
                d->audio_auto_release,
                d->audio_auto_release_sec,
                d->audio_read_ahead_mb);
            d->audio_draft_dirty = false;
            cat_copy(d->notice, sizeof(d->notice), "Playback profile applied.");
            d->notice_is_error = false;
        }
        return true;

    /* 3. Track Properties */
    case DACT_PROPS_STAR_RATE: {
        float rel = mx - (h->rect.x + 4.0f);
        int half_steps = (int)ceilf(rel / 11.0f);
        if (half_steps < 1) half_steps = 1;
        if (half_steps > 10) half_steps = 10;
        int rating = half_steps * 10;
        const char *tp = d->props_path[0] ? d->props_path : (st != NULL && st->current_path[0] ? st->current_path : NULL);
        const char *cid = d->props_conn_id[0] ? d->props_conn_id : NULL;
        if (cid == NULL && st != NULL) {
            if (st->track_details.loaded && st->track_details.track.ext_connection_id[0] != '\0') {
                cid = st->track_details.track.ext_connection_id;
            } else if (tp != NULL && strcmp(tp, st->current_path) == 0 && st->current_ext_connection_id[0] != '\0') {
                cid = st->current_ext_connection_id;
            }
        }
        if (ipc != NULL) (void)mzt_ipc_rate_track_ex(ipc, tp, cid, rating, false);
        if (st != NULL && st->track_details.loaded && st->track_details.track.title[0] != '\0') {
            cat_set_rating(&ui->catalog, st->track_details.track.title, rating);
        }
        if (ipc != NULL && tp != NULL && tp[0] != '\0') (void)mzt_ipc_fetch_track_details_ex(ipc, tp, cid);
        return true;
    }
    case DACT_PROPS_STAR_CLEAR: {
        const char *tp = d->props_path[0] ? d->props_path : (st != NULL && st->current_path[0] ? st->current_path : NULL);
        const char *cid = d->props_conn_id[0] ? d->props_conn_id : NULL;
        if (cid == NULL && st != NULL) {
            if (st->track_details.loaded && st->track_details.track.ext_connection_id[0] != '\0') {
                cid = st->track_details.track.ext_connection_id;
            } else if (tp != NULL && strcmp(tp, st->current_path) == 0 && st->current_ext_connection_id[0] != '\0') {
                cid = st->current_ext_connection_id;
            }
        }
        if (ipc != NULL) (void)mzt_ipc_rate_track_ex(ipc, tp, cid, 0, true);
        if (ipc != NULL && tp != NULL && tp[0] != '\0') (void)mzt_ipc_fetch_track_details_ex(ipc, tp, cid);
        return true;
    }
    case DACT_PROPS_FLAG_SKIP:
    case DACT_PROPS_FLAG_NEVER_RADIO:
    case DACT_PROPS_FLAG_FAVORITE:
    case DACT_PROPS_FLAG_NO_LEARN: {
        const char *tp = d->props_path[0] ? d->props_path : (st != NULL && st->current_path[0] ? st->current_path : NULL);
        const char *cid = d->props_conn_id[0] ? d->props_conn_id : NULL;
        if (cid == NULL && st != NULL) {
            if (st->track_details.loaded && st->track_details.track.ext_connection_id[0] != '\0') {
                cid = st->track_details.track.ext_connection_id;
            } else if (tp != NULL && strcmp(tp, st->current_path) == 0 && st->current_ext_connection_id[0] != '\0') {
                cid = st->current_ext_connection_id;
            }
        }
        if (ipc != NULL && tp != NULL && tp[0] != '\0') {
            if (h->action_id == DACT_PROPS_FLAG_FAVORITE) {
                bool cur = st != NULL && st->track_details.favorite;
                (void)mzt_ipc_prefer_track_ex(ipc, tp, cid, !cur ? "like" : "clear");
                (void)mzt_ipc_track_flags_set(ipc, tp, "favorite", !cur);
                (void)mzt_ipc_fetch_track_details_ex(ipc, tp, cid);
            } else {
                const char *fname = "skip";
                bool cur = false;
                if (h->action_id == DACT_PROPS_FLAG_SKIP) {
                    fname = "skip"; cur = st != NULL && st->track_details.skip;
                } else if (h->action_id == DACT_PROPS_FLAG_NEVER_RADIO) {
                    fname = "never_radio"; cur = st != NULL && st->track_details.never_radio;
                } else {
                    fname = "no_learn"; cur = st != NULL && st->track_details.no_learn;
                }
                (void)mzt_ipc_track_flags_set(ipc, tp, fname, !cur);
                (void)mzt_ipc_track_flags_get(ipc, tp);
            }
        }
        return true;
    }

    /* 4. Stop After */
    case DACT_STOP_MODE: {
        static const char *const mids[5] = {"off", "current", "count", "album", "end"};
        if (h->index >= 0 && h->index < 5 && ipc != NULL) {
            (void)mzt_ipc_stop_after_set_mode(ipc, mids[h->index], d->stop_after_count);
            cat_copy(d->notice, sizeof(d->notice), "Stop-after rule updated.");
            d->notice_is_error = false;
        }
        return true;
    }
    case DACT_STOP_COUNT_DEC:
        if (d->stop_after_count > 1) d->stop_after_count--;
        if (ipc != NULL && st != NULL && strcasecmp(st->stop_after_mode, "count") == 0) {
            (void)mzt_ipc_stop_after_set_mode(ipc, "count", d->stop_after_count);
        }
        return true;
    case DACT_STOP_COUNT_INC:
        if (d->stop_after_count < 999) d->stop_after_count++;
        if (ipc != NULL && st != NULL && strcasecmp(st->stop_after_mode, "count") == 0) {
            (void)mzt_ipc_stop_after_set_mode(ipc, "count", d->stop_after_count);
        }
        return true;

    /* 5. Artwork Cache */
    case DACT_ART_BUDGET_DEC:
        d->art_budget_mib -= 64;
        if (d->art_budget_mib < 0) d->art_budget_mib = 0;
        d->art_budget_dirty = true;
        return true;
    case DACT_ART_BUDGET_INC:
        d->art_budget_mib += 64;
        if (d->art_budget_mib > 16384) d->art_budget_mib = 16384;
        d->art_budget_dirty = true;
        return true;
    case DACT_ART_BUDGET_AUTO:
        d->art_budget_mib = 0;
        d->art_budget_dirty = true;
        return true;
    case DACT_ART_BUDGET_SAVE:
        if (ipc != NULL) {
            (void)mzt_ipc_artwork_cache_set_budget(ipc, (int64_t)d->art_budget_mib * 1024LL * 1024LL);
            d->art_budget_dirty = false;
            cat_copy(d->notice, sizeof(d->notice), "Artwork cache budget saved.");
            d->notice_is_error = false;
        }
        return true;
    case DACT_ART_CLEAR:
        if (ipc != NULL) {
            (void)mzt_ipc_artwork_cache_clear(ipc);
            cat_copy(d->notice, sizeof(d->notice), "Artwork cache cleared.");
            d->notice_is_error = false;
        }
        return true;

    /* 6. Radio Customization */
    case DACT_RADIO_PROF_SEL:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->radio_cfg.profile_count) {
            d->radio_draft_dirty = false;
            (void)mzt_ipc_radio_profile_select(ipc, st->radio_cfg.profiles[h->index].name);
        }
        return true;
    case DACT_RADIO_EXPL_DEC:
        d->radio_exploration -= 5;
        if (d->radio_exploration < 0) d->radio_exploration = 0;
        d->radio_draft_dirty = true;
        return true;
    case DACT_RADIO_EXPL_INC:
        d->radio_exploration += 5;
        if (d->radio_exploration > 100) d->radio_exploration = 100;
        d->radio_draft_dirty = true;
        return true;
    case DACT_RADIO_BATCH_DEC:
        if (d->radio_batch_size > 1) d->radio_batch_size -= 1;
        d->radio_draft_dirty = true;
        return true;
    case DACT_RADIO_BATCH_INC:
        if (d->radio_batch_size < 200) d->radio_batch_size += 1;
        d->radio_draft_dirty = true;
        return true;
    case DACT_RADIO_REFILL_DEC:
        if (d->radio_refill_threshold > 1) d->radio_refill_threshold -= 1;
        d->radio_draft_dirty = true;
        return true;
    case DACT_RADIO_REFILL_INC:
        if (d->radio_refill_threshold < 100) d->radio_refill_threshold += 1;
        d->radio_draft_dirty = true;
        return true;
    case DACT_RADIO_ANCHOR_CYCLE:
        d->radio_anchor_idx = (d->radio_anchor_idx + 1) % 4;
        d->radio_draft_dirty = true;
        return true;
    case DACT_RADIO_ADVENTUROUS:
        d->radio_adventurous = !d->radio_adventurous;
        d->radio_draft_dirty = true;
        return true;
    case DACT_RADIO_SAVE:
        if (ipc != NULL) {
            (void)mzt_ipc_radio_config_set(ipc, d->radio_exploration, d->radio_batch_size,
                                           d->radio_refill_threshold, ANCHOR_MODES[d->radio_anchor_idx % 4],
                                           d->radio_adventurous);
            d->radio_draft_dirty = false;
            cat_copy(d->notice, sizeof(d->notice), "Radio configuration saved.");
            d->notice_is_error = false;
        }
        return true;
    case DACT_RADIO_START:
        if (ipc != NULL) (void)mzt_ipc_start_radio(ipc, st != NULL ? st->current_path : NULL);
        return true;
    case DACT_RADIO_REFRESH:
        if (ipc != NULL) (void)mzt_ipc_radio_refresh(ipc);
        return true;
    case DACT_RADIO_STOP:
        if (ipc != NULL) (void)mzt_ipc_stop_radio(ipc);
        return true;

    /* 7. Taste Profile */
    case DACT_TASTE_TAB:
        d->taste_tab = h->index;
        d->scroll_y = 0.0;
        return true;
    case DACT_TASTE_EXCL_KIND:
        d->taste_excl_kind = (d->taste_excl_kind + 1) % 3;
        return true;
    case DACT_TASTE_EXCL_ADD: {
        const char *val = p6_text_input_text(&d->inputs[0]);
        if (val[0] != '\0' && ipc != NULL) {
            (void)mzt_ipc_taste_profile_exclude(ipc, "add", TASTE_EXCL_KINDS[d->taste_excl_kind % 3], val);
            (void)p6_text_input_clear(&d->inputs[0]);
        }
        return true;
    }
    case DACT_TASTE_EXCL_REMOVE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->taste_profile.exclusion_count) {
            const mzt_taste_exclusion *ex = &st->taste_profile.exclusions[h->index];
            (void)mzt_ipc_taste_profile_exclude(ipc, "remove", ex->kind, ex->value);
        }
        return true;

    /* 8. Ranking Settings */
    case DACT_RANK_DEC:
    case DACT_RANK_INC:
        if (st != NULL && h->index >= 0 && (size_t)h->index < st->ranking_weight_count &&
            (size_t)h->index < d->ranking_draft_count) {
            const mzt_ranking_weight *w = &st->ranking_weights[h->index];
            double step = w->step > 0.0 ? w->step : 0.1;
            double v = d->ranking_draft[h->index] + (h->action_id == DACT_RANK_INC ? step : -step);
            if (v < w->min_val) v = w->min_val;
            if (v > w->max_val) v = w->max_val;
            d->ranking_draft[h->index] = v;
            d->ranking_draft_dirty = true;
        }
        return true;
    case DACT_RANK_APPLY:
        if (ipc != NULL && st != NULL && st->ranking_weight_count > 0U) {
            mzt_ranking_weight *tmp = (mzt_ranking_weight *)malloc(st->ranking_weight_count * sizeof(*tmp));
            if (tmp != NULL) {
                for (size_t i = 0U; i < st->ranking_weight_count; ++i) {
                    tmp[i] = st->ranking_weights[i];
                    if (i < d->ranking_draft_count) tmp[i].value = d->ranking_draft[i];
                }
                (void)mzt_ipc_ranking_config_set(ipc, tmp, st->ranking_weight_count, false);
                free(tmp);
                d->ranking_draft_dirty = false;
                cat_copy(d->notice, sizeof(d->notice), "Ranking weights applied.");
                d->notice_is_error = false;
            }
        }
        return true;
    case DACT_RANK_RESET:
        if (ipc != NULL) {
            d->ranking_draft_dirty = false;
            (void)mzt_ipc_ranking_config_set(ipc, NULL, 0U, true);
        }
        return true;

    /* 9. Genre Curation */
    case DACT_GENRE_SELECT:
        d->selected_genre_idx = h->index;
        return true;
    case DACT_GENRE_HIDE_TOGGLE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->genre_count) {
            const mzt_genre_entry *ge = &st->genres[h->index];
            (void)mzt_ipc_genre_curation_set(ipc, ge->hidden ? "unhide" : "hide", ge->name, NULL, !ge->hidden);
        }
        return true;
    case DACT_GENRE_ALIAS_APPLY: {
        const char *target = p6_text_input_text(&d->inputs[0]);
        if (ipc != NULL && st != NULL && target[0] != '\0' &&
            d->selected_genre_idx >= 0 && (size_t)d->selected_genre_idx < st->genre_count) {
            (void)mzt_ipc_genre_curation_set(ipc, "alias", st->genres[d->selected_genre_idx].name, target, false);
            (void)p6_text_input_clear(&d->inputs[0]);
        }
        return true;
    }
    case DACT_GENRE_RESET:
        if (ipc != NULL) (void)mzt_ipc_genre_curation_set(ipc, "reset", NULL, NULL, false);
        return true;

    /* 10. Audio Analysis */
    case DACT_ANALYSIS_START:
        if (ipc != NULL) (void)mzt_ipc_analysis_start(ipc, false);
        return true;
    case DACT_ANALYSIS_FORCE:
        if (ipc != NULL) (void)mzt_ipc_analysis_start(ipc, true);
        return true;
    case DACT_ANALYSIS_CANCEL:
        if (ipc != NULL) (void)mzt_ipc_analysis_cancel(ipc);
        return true;

    /* 11. Semantic Search */
    case DACT_SEMANTIC_RUN: {
        const char *q = p6_text_input_text(&d->inputs[0]);
        if (q[0] != '\0' && ipc != NULL) {
            (void)mzt_ipc_semantic_search_query(ipc, q, 0);
        }
        return true;
    }
    case DACT_SEMANTIC_PLAY:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->semantic.result_count) {
            (void)mzt_ipc_play_file(ipc, st->semantic.results[h->index].track.path);
        }
        return true;
    case DACT_SEMANTIC_ENQUEUE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->semantic.result_count) {
            (void)mzt_ipc_queue_append_path(ipc, st->semantic.results[h->index].track.path);
            cat_copy(d->notice, sizeof(d->notice), "Enqueued semantic search result.");
            d->notice_is_error = false;
        }
        return true;

    /* 12. Checkpoint Restore & Recovery Folder */
    case DACT_CKPT_SAVE_FOLDER: {
        const char *p = p6_text_input_text(&d->inputs[0]);
        if (p[0] != '\0' && ipc != NULL) {
            (void)mzt_ipc_recovery_folder_set(ipc, p);
        }
        return true;
    }
    case DACT_CKPT_RESTORE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->checkpoint_count) {
            (void)mzt_ipc_checkpoint_restore(ipc, st->checkpoints[h->index].id, st->checkpoints[h->index].path);
        }
        return true;

    /* 13. Legacy Adoption */
    case DACT_LEGACY_RATINGS:
        d->legacy_adopt_ratings = !d->legacy_adopt_ratings;
        return true;
    case DACT_LEGACY_PLAYLISTS:
        d->legacy_adopt_playlists = !d->legacy_adopt_playlists;
        return true;
    case DACT_LEGACY_RUN:
        if (ipc != NULL) (void)mzt_ipc_legacy_adoption_run(ipc, d->legacy_adopt_ratings, d->legacy_adopt_playlists);
        return true;

    /* 14. Link Roots */
    case DACT_LINK_APPLY: {
        const char *old_p = p6_text_input_text(&d->inputs[0]);
        const char *new_p = p6_text_input_text(&d->inputs[1]);
        if (old_p[0] != '\0' && new_p[0] != '\0' && ipc != NULL) {
            (void)mzt_ipc_library_link_roots_apply(ipc, old_p, new_p);
            cat_copy(d->notice, sizeof(d->notice), "Link root prefix submitted.");
            d->notice_is_error = false;
        } else {
            cat_copy(d->notice, sizeof(d->notice), "Enter both old and new prefixes.");
            d->notice_is_error = true;
        }
        return true;
    }

    /* 15. Keybindings */
    case DACT_KB_TAB:
        d->kb_tab = h->index;
        d->kb_capturing = false;
        d->rebinding_idx = -1;
        d->scroll_y = 0.0;
        mzt_smooth_cancel(&d->smooth);
        return true;
    case DACT_KB_PROFILE:
        if (h->index >= 0 && h->index < MZT_KB_SCOPE_COUNT) {
            const char *pnames[8];
            const char *plabels[8];
            int pcnt = mzt_kb_scope_profiles((mzt_kb_scope)h->index, pnames, plabels, 8);
            if (h->aux >= 0 && h->aux < pcnt) {
                mzt_kb_set_profile(&ui->kb, (mzt_kb_scope)h->index, pnames[h->aux]);
                mzt_ui_save_keybinds(ui);
                snprintf(d->notice, sizeof(d->notice), "Switched %s profile to %s.",
                         mzt_kb_scope_label((mzt_kb_scope)h->index), plabels[h->aux]);
                d->notice_is_error = false;
            }
        }
        return true;
    case DACT_KB_SHOW_HINTS:
        ui->kb.explorer_show_hints = !ui->kb.explorer_show_hints;
        mzt_ui_save_keybinds(ui);
        return true;
    case DACT_KB_FOCUS_TOGGLE:
        if (h->index >= 0 && h->index < MZT_LP_COUNT) {
            mzt_kb_focus_order_toggle(&ui->kb, (mzt_lib_panel_id)h->index);
            mzt_ui_save_keybinds(ui);
        }
        return true;
    case DACT_KB_FOCUS_UP:
        if (h->index >= 0 && h->index < MZT_LP_COUNT) {
            mzt_kb_focus_order_move(&ui->kb, (mzt_lib_panel_id)h->index, -1);
            mzt_ui_save_keybinds(ui);
        }
        return true;
    case DACT_KB_FOCUS_DOWN:
        if (h->index >= 0 && h->index < MZT_LP_COUNT) {
            mzt_kb_focus_order_move(&ui->kb, (mzt_lib_panel_id)h->index, 1);
            mzt_ui_save_keybinds(ui);
        }
        return true;
    case DACT_KB_REBIND:
        if (d->kb_capturing && d->rebinding_idx == h->index) {
            d->kb_capturing = false;
            d->rebinding_idx = -1;
        } else {
            d->kb_capturing = true;
            d->rebinding_idx = h->index;
            d->kb_capture_chord_first = false;
        }
        return true;
    case DACT_KB_UNBIND:
        if (d->kb_tab >= 0 && d->kb_tab < MZT_KB_SCOPE_COUNT) {
            int acnt = 0;
            const mzt_kb_action_def *defs = mzt_kb_scope_actions((mzt_kb_scope)d->kb_tab, &acnt);
            if (h->index >= 0 && h->index < acnt) {
                mzt_kb_unbind_action(&ui->kb, (mzt_kb_scope)d->kb_tab, defs[h->index].id);
                mzt_ui_save_keybinds(ui);
                cat_copy(d->notice, sizeof(d->notice), "Action unbound in keybindings.dsl.");
                d->notice_is_error = false;
            }
        }
        return true;
    case DACT_KB_RESET_ACTION:
        if (d->kb_tab >= 0 && d->kb_tab < MZT_KB_SCOPE_COUNT) {
            int acnt = 0;
            const mzt_kb_action_def *defs = mzt_kb_scope_actions((mzt_kb_scope)d->kb_tab, &acnt);
            if (h->index >= 0 && h->index < acnt) {
                mzt_kb_clear_action_override(&ui->kb, (mzt_kb_scope)d->kb_tab, defs[h->index].id);
                mzt_ui_save_keybinds(ui);
                cat_copy(d->notice, sizeof(d->notice), "Action restored to profile default.");
                d->notice_is_error = false;
            }
        }
        return true;
    case DACT_KB_RESET_ALL:
        if (d->kb_tab >= 0 && d->kb_tab < MZT_KB_SCOPE_COUNT) {
            mzt_keybinds_reset_scope(&ui->kb, (mzt_kb_scope)d->kb_tab);
            if (d->kb_tab == MZT_KB_SCOPE_LIBRARY) mzt_keybinds_reset_focus_order(&ui->kb);
            mzt_ui_save_keybinds(ui);
            cat_copy(d->notice, sizeof(d->notice), "Scope keybindings reset to defaults.");
            d->notice_is_error = false;
        } else {
            mzt_dialogs_reset_keybindings(ui);
            cat_copy(d->notice, sizeof(d->notice), "All keybindings reset to defaults.");
            d->notice_is_error = false;
        }
        return true;

    /* 21. Configure Track Information */
    case DACT_TI_ALIGN: {
        static const char *const ALIGNS[3] = {"left", "center", "right"};
        if (h->index >= 0 && h->index < 3) {
            cat_copy(ui->layout.ti_align, sizeof(ui->layout.ti_align), ALIGNS[h->index]);
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    }
    case DACT_TI_SPACING_DEC:
        if (ui->layout.ti_line_spacing > 0) ui->layout.ti_line_spacing--;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case DACT_TI_SPACING_INC:
        if (ui->layout.ti_line_spacing < 12) ui->layout.ti_line_spacing++;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case DACT_TI_OVERFLOW:
        ui->layout.ti_overflow_scroll = !ui->layout.ti_overflow_scroll;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case DACT_TI_FIELD_TOGGLE:
        if (h->index >= 0 && h->index < 6) {
            ui->layout.ti_field_visible[h->index] = !ui->layout.ti_field_visible[h->index];
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    case DACT_TI_FIELD_UP:
        if (h->index > 0 && h->index < 6) {
            int tmp = ui->layout.ti_field_order[h->index - 1];
            ui->layout.ti_field_order[h->index - 1] = ui->layout.ti_field_order[h->index];
            ui->layout.ti_field_order[h->index] = tmp;
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    case DACT_TI_FIELD_DOWN:
        if (h->index >= 0 && h->index < 5) {
            int tmp = ui->layout.ti_field_order[h->index + 1];
            ui->layout.ti_field_order[h->index + 1] = ui->layout.ti_field_order[h->index];
            ui->layout.ti_field_order[h->index] = tmp;
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    case DACT_TI_RESET:
        cat_copy(ui->layout.ti_align, sizeof(ui->layout.ti_align), "left");
        ui->layout.ti_line_spacing = 2;
        ui->layout.ti_overflow_scroll = false;
        for (int i = 0; i < 6; ++i) {
            ui->layout.ti_field_order[i] = i;
            ui->layout.ti_field_visible[i] = true;
        }
        mzt_ui_persist_workspace_runtime(ui);
        cat_copy(d->notice, sizeof(d->notice), "Track information layout reset.");
        d->notice_is_error = false;
        return true;

    /* 16. Import Playlist */
    case DACT_PL_IMPORT_RUN: {
        const char *p = p6_text_input_text(&d->inputs[0]);
        const char *nm = p6_text_input_text(&d->inputs[1]);
        if (p[0] != '\0' && ipc != NULL) {
            (void)mzt_ipc_playlist_import_file(ipc, p, nm);
        } else {
            cat_copy(d->notice, sizeof(d->notice), "Enter a playlist file path to import.");
            d->notice_is_error = true;
        }
        return true;
    }

    /* 17. Panel Order */
    case DACT_PANEL_UP:
        if (h->index > 0 && h->index < 4) {
            int tmp = ui->layout.panel_order[h->index - 1];
            ui->layout.panel_order[h->index - 1] = ui->layout.panel_order[h->index];
            ui->layout.panel_order[h->index] = tmp;
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    case DACT_PANEL_DOWN:
        if (h->index >= 0 && h->index < 3) {
            int tmp = ui->layout.panel_order[h->index + 1];
            ui->layout.panel_order[h->index + 1] = ui->layout.panel_order[h->index];
            ui->layout.panel_order[h->index] = tmp;
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    case DACT_PANEL_TOGGLE:
        if (h->index == 0) ui->layout.show_artist_sidebar = !ui->layout.show_artist_sidebar;
        else if (h->index == 1) ui->layout.show_album_grid = !ui->layout.show_album_grid;
        else if (h->index == 2) ui->layout.show_tracks_pane = !ui->layout.show_tracks_pane;
        else if (h->index == 3) ui->layout.show_right_sidebar = !ui->layout.show_right_sidebar;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case DACT_PANEL_RESET:
        ui->layout.panel_order[0] = 0;
        ui->layout.panel_order[1] = 1;
        ui->layout.panel_order[2] = 2;
        ui->layout.panel_order[3] = 3;
        ui->layout.show_artist_sidebar = true;
        ui->layout.show_album_grid = true;
        ui->layout.show_tracks_pane = true;
        ui->layout.show_right_sidebar = true;
        mzt_ui_persist_workspace_runtime(ui);
        cat_copy(d->notice, sizeof(d->notice), "Panel order reset to defaults.");
        d->notice_is_error = false;
        return true;

    /* 18. Responsive Column Options */
    case DACT_COL_TABLE_TAB:
        d->col_table_idx = h->index;
        return true;
    case DACT_COL_TOGGLE:
        if (h->index >= 0 && h->index < ui->layout.track_cols.count) {
            if (ui->layout.track_cols.cols[h->index].kind != MZT_CK_TITLE) {
                ui->layout.track_cols.cols[h->index].visible = !ui->layout.track_cols.cols[h->index].visible;
                mzt_layout_sync_cols_from_table(&ui->layout);
                mzt_ui_persist_workspace_runtime(ui);
            }
        }
        return true;
    case DACT_COL_UP:
        if (h->index > 0 && mzt_col_table_swap(&ui->layout.track_cols, h->index, h->index - 1)) {
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    case DACT_COL_DOWN:
        if (h->index >= 0 && h->index + 1 < ui->layout.track_cols.count &&
            mzt_col_table_swap(&ui->layout.track_cols, h->index, h->index + 1)) {
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    case DACT_COL_WIDTH_DEC:
    case DACT_COL_WIDTH_INC:
        if (h->index >= 0 && h->index < ui->layout.track_cols.count) {
            mzt_col_spec *cs = &ui->layout.track_cols.cols[h->index];
            float nw = cs->baseline_width + (float)h->aux;
            if (nw < cs->min_width) nw = cs->min_width;
            if (nw > 600.0f) nw = 600.0f;
            cs->baseline_width = nw;
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    case DACT_COL_PRIO_CYCLE:
        if (h->index >= 0 && h->index < ui->layout.track_cols.count) {
            mzt_col_spec *cs = &ui->layout.track_cols.cols[h->index];
            cs->priority = (mzt_col_priority)(((int)cs->priority + 1) % 3);
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    case DACT_COL_ART_SEP: {
        bool has_sep = (ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
        bool has_inl = (ui->layout.tracks_art_mode == MZT_ART_INLINE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
        has_sep = !has_sep;
        if (!has_sep && !has_inl) has_inl = true;
        ui->layout.tracks_art_mode = (has_sep && has_inl) ? MZT_ART_BOTH : (has_sep ? MZT_ART_SEPARATE : MZT_ART_INLINE);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    }
    case DACT_COL_ART_INLINE: {
        bool has_sep = (ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
        bool has_inl = (ui->layout.tracks_art_mode == MZT_ART_INLINE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
        has_inl = !has_inl;
        if (!has_sep && !has_inl) has_sep = true;
        ui->layout.tracks_art_mode = (has_sep && has_inl) ? MZT_ART_BOTH : (has_sep ? MZT_ART_SEPARATE : MZT_ART_INLINE);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    }
    case DACT_COL_RESET:
        mzt_col_table_init_tracks(&ui->layout.track_cols);
        ui->layout.tracks_art_mode = MZT_ART_SEPARATE;
        ui->layout.tracks_art_fit = MZT_ART_FIT;
        mzt_layout_sync_cols_from_table(&ui->layout);
        mzt_ui_persist_workspace_runtime(ui);
        cat_copy(d->notice, sizeof(d->notice), "Columns reset to defaults.");
        d->notice_is_error = false;
        return true;

    /* 19. Playback Resume */
    case DACT_RESUME_APPLY:
        if (ipc != NULL) (void)mzt_ipc_playback_resume_apply(ipc, "resume");
        mzt_dialogs_close(ui, win);
        return true;
    case DACT_RESUME_DISMISS:
        if (ipc != NULL) (void)mzt_ipc_playback_resume_apply(ipc, "dismiss");
        mzt_dialogs_close(ui, win);
        return true;

    /* 20. Scrobbler Credentials / Add Destination */
    case DACT_SCROB_KIND_SEL:
        d->scrob_kind_idx = h->index % 3;
        (void)p6_text_input_set_text(&d->inputs[1], SCROB_KIND_DEFAULTS[d->scrob_kind_idx]);
        return true;
    case DACT_SCROB_REVEAL:
        d->scrob_token_reveal = !d->scrob_token_reveal;
        p6_password_set_reveal(&d->scrob_token_pw, d->scrob_token_reveal);
        return true;
    case DACT_SCROB_LASTFM_AUTH:
        if (ipc != NULL) {
            (void)mzt_ipc_scrobbler_lastfm_auth_begin(ipc);
            char url[512] = "";
            mzt_ipc_scrobbler_take_auth_url(ipc, url, sizeof(url));
            if (url[0] != '\0') (void)SDL_OpenURL(url);
            cat_copy(d->notice, sizeof(d->notice), "Requested Last.fm sign-in URL.");
            d->notice_is_error = false;
        }
        return true;
    case DACT_SCROB_SUBMIT:
        dlg_submit_scrobble_creds(ui, ipc, win);
        return true;

    default:
        return false;
    }
}

bool mzt_dialogs_handle_pointer_down(mzt_ui *ui, float mx, float my, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    mzt_dialog_state *d = &ui->dlg;

    /* Backdrop click closes modal cleanly (and scrubs any secret). */
    if (!mzt_point_in_box(mx, my, &d->card_rect)) {
        mzt_dialogs_close(ui, win);
        return true;
    }

    /* Overlay scrollbar drag */
    if (d->max_scroll > 0.5 && mzt_overlay_sb_mouse_down(&d->sb, &d->smooth, &d->scroll_y, mx, my)) {
        return true;
    }

    /* Reverse iterate dynamic hit table so top-most controls win */
    for (int i = d->hit_count - 1; i >= 0; --i) {
        const mzt_dlg_hit *h = &d->hits[i];
        if (!mzt_point_in_box(mx, my, &h->rect)) continue;
        if (h->kind == MZT_DHIT_CLOSE) {
            mzt_dialogs_close(ui, win);
            return true;
        }
        if (h->kind == MZT_DHIT_TEXT_INPUT && h->index >= 0 && h->index < 3) {
            dlg_focus_input(ui, h->index, win);
            gishur_box tb = d->input_boxes[h->index];
            if (tb.width > 1.0f) {
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                (void)p6_text_input_mouse_down(&d->inputs[h->index], mx - tb.x, tb.width, shift,
                                               (uint64_t)dlg_now_ms(), &geom);
            }
            return true;
        }
        if (h->kind == MZT_DHIT_PW_INPUT) {
            dlg_focus_input(ui, 99, win);
            return true;
        }
        return dlg_execute_action(ui, h, mx, ipc, win);
    }

    mzt_dialogs_blur_inputs(ui);
    mzt_sync_text_input_mode(ui, win);
    return true;
}

bool mzt_dialogs_handle_mouse_move(mzt_ui *ui, float mx, float my, bool lmb_held) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    mzt_dialog_state *d = &ui->dlg;
    bool redraw = false;
    if (d->sb.dragging) {
        if (!lmb_held) {
            d->sb.dragging = false;
            d->sb.hovered = false;
        } else {
            (void)mzt_overlay_sb_mouse_move(&d->sb, &d->smooth, &d->scroll_y, mx, my, true, &redraw);
            return true;
        }
    }
    if (d->max_scroll > 0.5) {
        (void)mzt_overlay_sb_mouse_move(&d->sb, &d->smooth, &d->scroll_y, mx, my, false, &redraw);
    }
    return redraw;
}

bool mzt_dialogs_handle_mouse_up(mzt_ui *ui) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    bool handled = false;
    if (ui->dlg.sb.dragging) {
        (void)mzt_overlay_sb_mouse_up(&ui->dlg.sb);
        handled = true;
    }
    for (int i = 0; i < 3; ++i) {
        if (ui->dlg.inputs[i].dragging) {
            (void)p6_text_input_mouse_up(&ui->dlg.inputs[i]);
            handled = true;
        }
    }
    return handled;
}

bool mzt_dialogs_handle_wheel(mzt_ui *ui, float mx, float my, float wheel_y, bool is_precise) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    mzt_dialog_state *d = &ui->dlg;
    if (!mzt_point_in_box(mx, my, &d->card_rect)) return true; /* consume while dialog open */
    if (d->max_scroll <= 0.5) return true;
    double step_px = is_precise ? (-(double)wheel_y * 32.0) : (-(double)wheel_y * MZT_SCROLL_WHEEL_STEP_PX);
    (void)mzt_smooth_apply_wheel(&d->smooth, &d->scroll_y, step_px, is_precise, d->max_scroll, dlg_now_ms());
    return true;
}

bool mzt_dialogs_handle_text_input(mzt_ui *ui, const char *utf8, size_t len) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE || utf8 == NULL || len == 0U) return false;
    mzt_dialog_state *d = &ui->dlg;
    if (d->active == MZT_DLG_SCROBBLE_CREDS && d->scrob_token_pw.focused) {
        p6_status ps = p6_password_insert_utf8(&d->scrob_token_pw, utf8, len);
        if (ps == P6_ERR_NO_CAPACITY) {
            cat_copy(d->notice, sizeof(d->notice), "API token buffer full.");
            d->notice_is_error = true;
        }
        return true;
    }
    for (int i = 0; i < 3; ++i) {
        if (d->inputs[i].focused) {
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            float vw_in = d->input_boxes[i].width > 1.0f ? d->input_boxes[i].width : 320.0f;
            return p6_text_input_insert_utf8(&d->inputs[i], utf8, len, (uint64_t)dlg_now_ms(), vw_in, &geom);
        }
    }
    return false;
}

static bool is_modifier_only_key(SDL_Keycode key) {
    return key == SDLK_LSHIFT || key == SDLK_RSHIFT ||
           key == SDLK_LCTRL || key == SDLK_RCTRL ||
           key == SDLK_LALT || key == SDLK_RALT ||
           key == SDLK_LGUI || key == SDLK_RGUI;
}

bool mzt_dialogs_handle_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    mzt_dialog_state *d = &ui->dlg;

    /* Scoped DSL keybinding capture mode */
    if (d->active == MZT_DLG_KEYBINDINGS && d->kb_capturing &&
        d->kb_tab >= 0 && d->kb_tab < MZT_KB_SCOPE_COUNT) {
        if (key == SDLK_ESCAPE) {
            d->kb_capturing = false;
            d->rebinding_idx = -1;
            return true;
        }
        if (is_modifier_only_key(key)) return true;
        int acnt = 0;
        const mzt_kb_action_def *defs = mzt_kb_scope_actions((mzt_kb_scope)d->kb_tab, &acnt);
        if (d->rebinding_idx >= 0 && d->rebinding_idx < acnt) {
            mzt_key_seq seq;
            memset(&seq, 0, sizeof(seq));
            seq.count = 1U;
            seq.key[0] = key;
            seq.mod[0] = mzt_kb_norm_mod(key, mod);
            mzt_kb_set_action_override(&ui->kb, (mzt_kb_scope)d->kb_tab, defs[d->rebinding_idx].id, &seq, 1);
            mzt_ui_save_keybinds(ui);
            char fmt[64];
            mzt_kb_format_seq(&seq, fmt, sizeof(fmt));
            snprintf(d->notice, sizeof(d->notice), "Bound %s to %s in keybindings.dsl.", defs[d->rebinding_idx].label, fmt);
            d->notice_is_error = false;
        }
        d->kb_capturing = false;
        d->rebinding_idx = -1;
        return true;
    }

    if (key == SDLK_ESCAPE) {
        mzt_dialogs_close(ui, win);
        return true;
    }

    /* Protected password field keyboard handling */
    if (d->active == MZT_DLG_SCROBBLE_CREDS && d->scrob_token_pw.focused) {
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            dlg_submit_scrobble_creds(ui, ipc, win);
            return true;
        }
        if (key == SDLK_TAB) {
            dlg_focus_input(ui, d->scrob_edit_mode ? 1 : 0, win);
            return true;
        }
        p6_key_event pev = dlg_sdl_to_p6_key(key, mod);
        char clip_unused[16] = {0};
        size_t clip_len = 0U;
        p6_status ps = p6_password_handle_key(&d->scrob_token_pw, pev,
                                              clip_unused, sizeof(clip_unused), &clip_len);
        if (ps == P6_ERR_PROTECTED) {
            d->scrob_clipboard_blocked++;
            cat_copy(d->notice, sizeof(d->notice), "Protected field: copy/cut refused.");
            d->notice_is_error = true;
        }
        return true;
    }

    /* Active plain p6_text_input keyboard handling */
    for (int i = 0; i < 3; ++i) {
        if (!d->inputs[i].focused) continue;
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            if (d->active == MZT_DLG_SEMANTIC_SEARCH) {
                const char *q = p6_text_input_text(&d->inputs[0]);
                if (q[0] != '\0' && ipc != NULL) (void)mzt_ipc_semantic_search_query(ipc, q, 0);
            } else if (d->active == MZT_DLG_SOURCE_DIRS) {
                const char *p = p6_text_input_text(&d->inputs[0]);
                if (p[0] != '\0' && ipc != NULL) {
                    (void)mzt_ipc_library_roots_add(ipc, p);
                    (void)p6_text_input_clear(&d->inputs[0]);
                }
            } else if (d->active == MZT_DLG_PLAYLIST_IMPORT) {
                const char *p = p6_text_input_text(&d->inputs[0]);
                const char *nm = p6_text_input_text(&d->inputs[1]);
                if (p[0] != '\0' && ipc != NULL) (void)mzt_ipc_playlist_import_file(ipc, p, nm);
            } else if (d->active == MZT_DLG_SCROBBLE_CREDS) {
                dlg_submit_scrobble_creds(ui, ipc, win);
            } else if (d->active == MZT_DLG_CHECKPOINT_RESTORE) {
                const char *p = p6_text_input_text(&d->inputs[0]);
                if (p[0] != '\0' && ipc != NULL) (void)mzt_ipc_recovery_folder_set(ipc, p);
            } else if (d->active == MZT_DLG_LINK_ROOTS) {
                const char *old_p = p6_text_input_text(&d->inputs[0]);
                const char *new_p = p6_text_input_text(&d->inputs[1]);
                if (old_p[0] != '\0' && new_p[0] != '\0' && ipc != NULL) {
                    (void)mzt_ipc_library_link_roots_apply(ipc, old_p, new_p);
                }
            }
            return true;
        }
        if (key == SDLK_TAB) {
            if (d->active == MZT_DLG_SCROBBLE_CREDS) {
                if (i == 0) dlg_focus_input(ui, 1, win);
                else if (i == 1) dlg_focus_input(ui, 2, win);
                else dlg_focus_input(ui, 99, win);
            } else if (d->active == MZT_DLG_LINK_ROOTS || d->active == MZT_DLG_PLAYLIST_IMPORT) {
                dlg_focus_input(ui, (i + 1) % 2, win);
            }
            return true;
        }
        mzt_text_geom_ctx gctx;
        p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
        float vw_in = d->input_boxes[i].width > 1.0f ? d->input_boxes[i].width : 320.0f;
        bool changed = false;
        (void)p6_text_input_handle_key(&d->inputs[i], key, mod, (uint64_t)dlg_now_ms(), vw_in, &geom, &changed);
        mzt_sync_text_input_mode(ui, win);
        return true;
    }

    return true; /* modal consumes all keys while active */
}
