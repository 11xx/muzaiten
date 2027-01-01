#include "ui_internal.h"
#include "p6/p6_utf8.h"

#include <ctype.h>
#include <inttypes.h>
#include <time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Dialog action IDs stored in dynamic hit entries (mzt_dlg_hit.action_id). */
enum {
    DACT_NONE = 0,
    DACT_WORKFLOW_ROW,
    DACT_WORKFLOW_SUBROW,
    DACT_WORKFLOW_REFRESH,
    DACT_REVIEW_RESOLVE,
    DACT_REVIEW_SPLIT,
    DACT_REVIEW_OLDER,
    DACT_ANNOTATION_RESOLVE,
    DACT_DUPLICATE_PIN,
    DACT_SNAPSHOT_SELECT,
    DACT_SNAPSHOT_ACTION,
    DACT_CONFIRM_ACTION,
    DACT_RESUME_LIMIT,
    DACT_RESUME_UNLIMITED,
    DACT_RADIO_PROFILE_ACTION,
    DACT_RADIO_WEIGHT,
    DACT_RADIO_WEIGHT_SELECT,
    DACT_RADIO_DECAY,
    DACT_SEMANTIC_ENABLE,
    DACT_SEMANTIC_PROVIDER,
    DACT_MPD_APPLY,
    DACT_MPD_CLEAR_PASSWORD,
    DACT_EXTENSION_WORKFLOW,
    DACT_REMOTE_PUSH,

    /* 1. Source Directories */
    DACT_PICK_PATH,
    DACT_SRC_SELECT,
    DACT_SRC_TAB,
    DACT_SRC_TOGGLE_SCAN,
    DACT_SRC_TOGGLE_LIB,
    DACT_SRC_TOGGLE_ADD,
    DACT_SRC_ADD,
    DACT_SRC_REMOVE,
    DACT_SRC_EXCL_ADD,
    DACT_SRC_EXCL_REMOVE,
    DACT_SRC_EXCL_RESET,
    DACT_SRC_SCAN,
    DACT_SRC_FORCE_RESCAN,
    DACT_SRC_CANCEL_SCAN,
    DACT_SRC_RESUME_FILL,
    DACT_SRC_DISCARD_FILL,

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
    DACT_AUDIO_READAHEAD_INFO,

    /* 3. Track Properties */
    DACT_PROPS_STAR_RATE,
    DACT_PROPS_STAR_CLEAR,
    DACT_PROPS_FLAG_SKIP,
    DACT_PROPS_FLAG_NEVER_RADIO,
    DACT_PROPS_FLAG_FAVORITE,
    DACT_PROPS_FLAG_NO_LEARN,
    DACT_PROPS_COPY_PATH,

    /* 4. Stop After */
    DACT_STOP_MODE,
    DACT_STOP_VAL_DEC,
    DACT_STOP_VAL_INC,
    DACT_STOP_PRESET,
    DACT_STOP_OK,

    /* 5. Artwork Cache */
    DACT_ART_BUDGET_DEC,
    DACT_ART_BUDGET_INC,
    DACT_ART_BUDGET_RECOMMENDED,
    DACT_ART_CLEAR,

    /* 6. Radio Customization */
    DACT_RADIO_PROF_SEL,
    DACT_RADIO_EXPL_DEC,
    DACT_RADIO_EXPL_INC,
    DACT_RADIO_BATCH_DEC,
    DACT_RADIO_BATCH_INC,
    DACT_RADIO_REFILL_DEC,
    DACT_RADIO_REFILL_INC,
    DACT_RADIO_ANCHOR_SEL,
    DACT_RADIO_ADVENTUROUS,
    DACT_RADIO_RESET,
    DACT_RADIO_UNDO,
    DACT_RADIO_REDO,
    DACT_LIBRARY_SHUFFLE_DEC,
    DACT_LIBRARY_SHUFFLE_INC,
    DACT_RADIO_SHUFFLE_DEC,
    DACT_RADIO_SHUFFLE_INC,
    DACT_RADIO_START,
    DACT_RADIO_REFRESH,
    DACT_RADIO_STOP,

    /* 7. Taste Profile */
    DACT_TASTE_SEED_SEL,
    DACT_TASTE_TAB,
    DACT_TASTE_EXCL_KIND,
    DACT_TASTE_EXCL_ADD,
    DACT_TASTE_EXCL_REMOVE,
    DACT_TASTE_START_RADIO,
    DACT_TASTE_STOP_RADIO,

    /* 8. Ranking Settings */
    DACT_RANK_SELECT,
    DACT_RANK_TOGGLE,
    DACT_RANK_MOVE,
    DACT_RANK_REMOVE,
    DACT_RANK_ADD,
    DACT_RANK_KIND,
    DACT_RANK_EXCLUDE_SCOPE,
    DACT_RANK_EXCLUDE_ADD,
    DACT_RANK_EXCLUDE_REMOVE,
    DACT_RANK_APPLY,

    /* 9. Genre Curation */
    DACT_GENRE_TAB,
    DACT_GENRE_SELECT,
    DACT_GENRE_HIDE_TOGGLE,
    DACT_GENRE_ADD_TOGGLE,
    DACT_GENRE_ALIAS_APPLY,
    DACT_GENRE_REMOVE,
    DACT_GENRE_RESET,

    /* 10. Audio Analysis */
    DACT_ANALYSIS_START,
    DACT_ANALYSIS_FORCE,
    DACT_ANALYSIS_CANCEL,
    DACT_ANALYSIS_POWER,

    /* 11. Semantic Search */
    DACT_SEMANTIC_RUN,
    DACT_SEMANTIC_SELECT,
    DACT_SEMANTIC_PLAY,
    DACT_SEMANTIC_PLAY_NEXT,
    DACT_SEMANTIC_ENQUEUE,

    /* 12. Checkpoint Restore & Recovery Folder */
    DACT_CKPT_SELECT,
    DACT_CKPT_SAVE_FOLDER,
    DACT_CKPT_RESTORE,
    DACT_CKPT_VERIFY,
    DACT_CKPT_PREFIX,

    /* 13. Legacy Adoption */
    DACT_LEGACY_RUN,
    DACT_LIBRARY_OPEN_OLDER,
    DACT_OLDER_REMOVE,
    DACT_OLDER_COPY,

    /* 14. Link Roots */
    DACT_LINK_SELECT,
    DACT_LINK_ADD_TOGGLE,
    DACT_LINK_APPLY,

    /* 15. Keybindings */
    DACT_KB_TAB,
    DACT_KB_PROFILE,
    DACT_KB_SHOW_HINTS,
    DACT_KB_FOCUS_TOGGLE,
    DACT_KB_FOCUS_UP,
    DACT_KB_FOCUS_DOWN,
    DACT_KB_SELECT_ACTION,
    DACT_KB_FIND_KEY,
    DACT_KB_REBIND,
    DACT_KB_KEEP,
    DACT_KB_REASSIGN,
    DACT_KB_UNBIND,
    DACT_KB_RESET_ACTION,
    DACT_KB_RESET_ALL,
    DACT_KB_FOCUS_ORDER_AUTO,

    /* 16. Import Playlist */
    DACT_PL_EXACT_TOGGLE,
    DACT_PL_MATCH,
    DACT_PL_IMPORT_RUN,
    DACT_PL_SOURCE,
    DACT_PL_CANDIDATE,
    DACT_PL_NO_MATCH,
    DACT_PL_SELECT_TRACK,
    DACT_PL_CHOOSE_TRACK,
    DACT_PL_CLEAR_TRACK,
    DACT_PL_FORMAT,
    DACT_PL_SHARING,
    DACT_PL_OPERATION,
    DACT_PL_CLEAR_COMMENT,
    DACT_PL_PICK_MATCH,

    /* 17. Panel Order */
    DACT_PANEL_SELECT,
    DACT_PANEL_UP,
    DACT_PANEL_DOWN,
    DACT_PANEL_TOGGLE,
    DACT_PANEL_RESET,

    /* 18. Column Options */
    DACT_COL_TABLE_TAB,
    DACT_COL_SELECT,
    DACT_COL_TOGGLE,
    DACT_COL_UP,
    DACT_COL_DOWN,
    DACT_COL_WIDTH_DEC,
    DACT_COL_WIDTH_INC,
    DACT_COL_MIN_DEC,
    DACT_COL_MIN_INC,
    DACT_COL_RANK_DEC,
    DACT_COL_RANK_INC,
    DACT_COL_PRIO_SEL,
    DACT_COL_ART_SEP,
    DACT_COL_ART_INLINE,
    DACT_COL_RESET,

    /* 19. Playback Resume */
    DACT_RESUME_TOGGLE_SAVE,
    DACT_RESUME_TOGGLE_START,
    DACT_RESUME_APPLY,
    DACT_RESUME_DISMISS,

    /* 20. Scrobbler Credentials / Add Destination */
    DACT_SCROB_STORAGE_SEL,
    DACT_SCROB_KIND_SEL,
    DACT_SCROB_REVEAL,
    DACT_SCROB_LASTFM_AUTH,
    DACT_SCROB_MOVE,
    DACT_SCROB_UNENCRYPTED,
    DACT_SCROB_VAULT_CREATE,
    DACT_SCROB_VAULT_UNLOCK,
    DACT_SCROB_VAULT_LOCK,
    DACT_SCROB_DISCONNECT,
    DACT_SCROB_REFRESH,
    DACT_SCROB_SUBMIT,

    /* 21. Configure Track Information */
    DACT_TI_ALIGN,
    DACT_TI_SPACING_DEC,
    DACT_TI_SPACING_INC,
    DACT_TI_VERT_SEL,
    DACT_TI_OVERFLOW_SEL,
    DACT_TI_FIELD_SELECT,
    DACT_TI_FIELD_TOGGLE,
    DACT_TI_FIELD_UP,
    DACT_TI_FIELD_DOWN,
    DACT_TI_OPACITY_DEC,
    DACT_TI_OPACITY_INC,
    DACT_TI_SIZE_DEC,
    DACT_TI_SIZE_INC,
    DACT_TI_META_SELECT,
    DACT_TI_META_TOGGLE,
    DACT_TI_META_WHEN_SEL,
    DACT_TI_LINE_MODE,
    DACT_TI_META_MOVE,
    DACT_TI_ITEM_SP_DEC,
    DACT_TI_ITEM_SP_INC,
    DACT_TI_RESET,
    DACT_PL_SUBTITLE,
};

/* Unique combo popup identifiers */
enum {
    DCOMBO_NONE = 0,
    DCOMBO_PB_TRANSPORT,
    DCOMBO_PB_OUTPUT,
    DCOMBO_PB_DEVICE,
    DCOMBO_STOP_COND,
    DCOMBO_COL_DROP,
    DCOMBO_SCROB_STORAGE,
    DCOMBO_SCROB_KIND,
    DCOMBO_TI_ALIGN,
    DCOMBO_TI_VERT,
    DCOMBO_TI_OVERFLOW,
    DCOMBO_PL_SUBTITLE,
    DCOMBO_TI_META_WHEN_BASE = 40,
    DCOMBO_TASTE_SEED = 50,
    DCOMBO_RANK_KIND,
    DCOMBO_ANALYSIS_POWER,
    DCOMBO_RADIO_PROFILE,
    DCOMBO_RADIO_ANCHOR,
    DCOMBO_CKPT_POINT,
    DCOMBO_KB_PROFILE,
};

/* Synthetic element IDs for dialog draw commands. */
enum {
    ID_DLG_SCRIM = 90000,
    ID_DLG_CARD,
    ID_DLG_HDR,
    ID_DLG_CLOSE,
    ID_DLG_BODY,
    ID_DLG_FOOTER,
    ID_DLG_COMBO_POPUP,
    ID_DLG_TOOLTIP,
    ID_DLG_ITEM_BASE = 90100,
};

static const char *const PL_SUBTITLE_LABELS[MZT_PL_SUBTITLE_COUNT] = {
    "Classic", "Modified timestamp", "Created timestamp", "Comment", "None"
};
static const char *const SHARED_SINK_KEYS[4] = {"auto", "pipewire", "pulse", "alsa"};
static const char *const SHARED_SINK_LABELS[4] = {"Auto", "PipeWire", "PulseAudio", "ALSA"};
static const char *const STOP_COND_LABELS[6] = {
    "Off", "Current song", "Songs", "Minutes", "Current album", "End of queue"
};
static const char *const STOP_COND_MODES[6] = {
    "off", "current", "count", "minutes", "album", "end"
};
/* The two modes the player stores. It reads every other name as "pinned". */
#define ANCHOR_COUNT 2
static const char *const ANCHOR_MODES[ANCHOR_COUNT] = {"pinned", "drift"};
static const char *const ANCHOR_LABELS[ANCHOR_COUNT] = {"Stay near the start", "Drift with what plays"};
static const struct { const char *key; const char *label; } RANK_KINDS[] = {
    {"relevance", "Relevance"},
    {"audioQuality", "Audio quality"},
    {"preferredDirectory", "Preferred directory"},
    {"libraryOrder", "Library order"},
};
static const char *const ANALYSIS_POWERS[] = {"Background", "Balanced", "Turbo"};

enum { SCROB_TOKEN = 99, SCROB_API_SECRET, SCROB_VAULT_PASS };

static bool dlg_scrobble_is_lastfm(const mzt_dialog_state *d) {
    return d->scrob_edit_mode
        ? strcasecmp(d->scrob_edit_id, "lastfm") == 0 || strcasecmp(d->scrob_edit_id, "last.fm") == 0
        : d->scrob_kind_idx == 3;
}

static bool scrob_address_shown(const mzt_dialog_state *d) {
    return !d->scrob_edit_mode || d->scrob_address_open || dlg_scrobble_is_lastfm(d);
}

static p6_password_field *dlg_password_field(mzt_dialog_state *d, int slot) {
    switch (slot) {
    case SCROB_TOKEN: return &d->scrob_token_pw;
    case SCROB_API_SECRET: return &d->scrob_api_secret_pw;
    case SCROB_VAULT_PASS: return &d->scrob_vault_pass_pw;
    default: return NULL;
    }
}

static int dlg_password_focused(const mzt_dialog_state *d) {
    if (d->scrob_token_pw.focused) return SCROB_TOKEN;
    if (d->scrob_api_secret_pw.focused) return SCROB_API_SECRET;
    if (d->scrob_vault_pass_pw.focused) return SCROB_VAULT_PASS;
    return -1;
}

static const char *const SCROB_KINDS[4] = {"listenbrainz", "maloja", "custom", "lastfm"};
static const char *const SCROB_KIND_LABELS[4] = {"ListenBrainz", "Maloja", "Custom / Koito", "Last.fm"};
static const char *const SCROB_KIND_DEFAULTS[4] = {
    "https://api.listenbrainz.org/1",
    "https://maloja.local/apis/mlj_1",
    "https://koito.local/apis/listenbrainz/1",
    "",
};
static const char *const SCROB_STORAGE_LABELS[3] = {
    "System keyring", "Passphrase vault", "Session memory"
};
static const char *const SCROB_BACKENDS[3] = {"keyring", "passphrase", "memory"};
static const char *const SCROB_STORAGE_DESCS[3] = {
    "Use an unlocked persistent collection in the system keyring.",
    "Encrypt credentials locally in a passphrase-protected vault.",
    "Keep credentials in memory for this session only.",
};
static const char *const TASTE_EXCL_KINDS[3] = {"artist", "genre", "track"};
/* The player finds a track by its file, because several songs can share a title. */
static const char *const TASTE_EXCL_HINTS[3] = {"Artist name...", "Genre name...", "Full path of a music file..."};
static const char *const PANEL_NAMES[4] = {"Artists", "Albums", "Tracks", "Queue"};
static const struct {
    mzt_view view;
    const char *label;
} column_tabs[] = {
    {MZT_VIEW_LIBRARY, "Library Tracks"}, {MZT_VIEW_QUEUE, "Queue"},
    {MZT_VIEW_PLAYLISTS, "Playlists"}, {MZT_VIEW_FILES, "Files"},
    {MZT_VIEW_HISTORY, "History"}, {MZT_VIEW_EXTENSIONS, "Extensions"},
};

static int column_drop_rank(const mzt_col_table *table, const char *key) {
    for (int i = 0; i < table->drop_order_count; ++i) {
        if (strcmp(table->drop_order[i], key) == 0) return i;
    }
    return -1;
}

static const char *const COL_DROP_LABELS[3] = {"Keep", "Normal", "Hide early"};
static const char *const TI_ALIGN_KEYS[3] = {"left", "center", "right"};
static const char *const TI_ALIGN_LABELS[3] = {"Left", "Center", "Right"};
static const char *const TI_VERT_KEYS[3] = {"top", "center", "bottom"};
static const char *const TI_VERT_LABELS[3] = {"Top", "Center", "Bottom"};
static const char *const TI_OVERFLOW_LABELS[2] = {"Truncate", "Scroll"};
static const char *const TI_META_LABELS[MZT_TI_META_COUNT] = {
    "Format", "Duration", "File size", "Bitrate", "Sample rate", "Bit depth", "Channels", "Codec",
};
static const char *const TI_WHEN_LABELS[3] = {"Always", "If available", "Never"};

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
                          int action_id, int index, int aux,
                          const char *label, bool active, bool enabled) {
    if (d == NULL || rect == NULL) return false;
    if (d->hit_count >= d->hit_cap) {
        int ncap = d->hit_cap == 0 ? 64 : d->hit_cap * 2;
        mzt_dlg_hit *nh = (mzt_dlg_hit *)realloc(d->hits, (size_t)ncap * sizeof(*nh));
        if (nh == NULL) return false;
        d->hits = nh;
        d->hit_cap = ncap;
    }
    mzt_dlg_hit *h = &d->hits[d->hit_count++];
    h->kind = enabled ? kind : MZT_DHIT_NONE;
    h->control = kind;
    h->rect = *rect;
    h->action_id = action_id;
    h->index = index;
    h->aux = aux;
    if (d->active == MZT_DLG_ANNOTATION_CONFLICT && action_id == DACT_ANNOTATION_RESOLVE)
        label = aux ? "Keep rating" : "Keep preference";
    if (d->active == MZT_DLG_EXTENSION_WORKFLOW && action_id == DACT_EXTENSION_WORKFLOW)
        label = d->extension_workflow == 2 ? (aux ? "Copy credentials" : "Account") :
                d->extension_workflow == 1 ? "Extension action" : "Capability";
    if (d->active == MZT_DLG_SCROBBLE_CREDS && kind == MZT_DHIT_TEXT_INPUT)
        label = index == 2 ? "Username" : index == 1 ? "Endpoint or API key" : "Destination name";
    if (d->active == MZT_DLG_MPD_CONFIG && kind == MZT_DHIT_PW_INPUT) label = "Password";
    if (d->active == MZT_DLG_CHECKPOINT_RESTORE && kind == MZT_DHIT_TEXT_INPUT && index == 0)
        label = "Recovery directory";
    cat_copy(h->label, sizeof(h->label), label);
    h->active = active;
    h->multiline = false;
    return true;
}

static bool dlg_hits_push_clipped_to(mzt_dialog_state *d, mzt_dlg_hit_kind kind, const gishur_box *rect,
                                     const gishur_box *clip_box, int action_id, int index, int aux,
                                     const char *label, bool active, bool enabled) {
    if (d == NULL || rect == NULL || clip_box == NULL) return false;
    float x0 = rect->x > clip_box->x ? rect->x : clip_box->x;
    float y0 = rect->y > clip_box->y ? rect->y : clip_box->y;
    float x1 = (rect->x + rect->width) < (clip_box->x + clip_box->width)
        ? (rect->x + rect->width) : (clip_box->x + clip_box->width);
    float y1 = (rect->y + rect->height) < (clip_box->y + clip_box->height)
        ? (rect->y + rect->height) : (clip_box->y + clip_box->height);
    if (x1 <= x0 + 1.0f || y1 <= y0 + 1.0f) return false;
    gishur_box clipped = {x0, y0, x1 - x0, y1 - y0, gishur_attach_idx_invalid(), 0U};
    return dlg_hits_push(d, kind, &clipped, action_id, index, aux, label, active, enabled);
}

static bool dlg_hits_push_clipped(mzt_dialog_state *d, mzt_dlg_hit_kind kind, const gishur_box *rect,
                                  int action_id, int index, int aux,
                                  const char *label, bool active, bool enabled) {
    if (d == NULL || rect == NULL) return false;
    return dlg_hits_push_clipped_to(d, kind, rect, &d->body_rect, action_id, index, aux, label, active, enabled);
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
    d->stop_after_minutes = 60;
    d->art_budget_mib = 0;
    d->radio_exploration = 40;
    d->radio_batch_size = 20;
    d->radio_refill_threshold = 5;
    d->audio_gapless = true;
    d->audio_buffer_ms = 200;
    d->audio_auto_release_sec = 15;
    d->audio_read_ahead_mb = 64;
    d->resume_save_pos = true;
    d->resume_restore_startup = true;
    d->ti_item_spacing = 1;
    for (int i = 0; i < MZT_TI_META_COUNT; ++i) {
        d->ti_meta_order[i] = i;
        d->ti_meta_visible[i] = (i < 3);
        d->ti_meta_when[i] = 0;
    }
    d->ti_field_opacity[0] = 90; d->ti_field_size[0] = 1;
    for (int i = 1; i < 6; ++i) {
        d->ti_field_opacity[i] = 50;
        d->ti_field_size[i] = 0;
    }
    mzt_smooth_init(&d->smooth);
    mzt_smooth_init(&d->combo.smooth);
    for (int i = 0; i < 3; ++i) p6_text_input_init(&d->inputs[i]);
    (void)p6_password_init(&d->scrob_token_pw, ID_DLG_ITEM_BASE + 900U,
                           "API Token / Secret", 18U,
                           d->scrob_token_buf, sizeof(d->scrob_token_buf));
    (void)p6_password_init(&d->scrob_api_secret_pw, ID_DLG_ITEM_BASE + 901U,
                           "API secret", 10U, d->scrob_api_secret_buf, sizeof(d->scrob_api_secret_buf));
    (void)p6_password_init(&d->scrob_vault_pass_pw, ID_DLG_ITEM_BASE + 902U,
                           "Vault passphrase", 16U, d->scrob_vault_pass_buf, sizeof(d->scrob_vault_pass_buf));
    dlg_populate_default_keybindings(d);
}

void mzt_dialogs_scrub_secret(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_dialog_state *d = &ui->dlg;
    for (int slot = SCROB_TOKEN; slot <= SCROB_VAULT_PASS; ++slot) {
        p6_password_field *pw = dlg_password_field(d, slot);
        p6_password_clear(pw);
        p6_password_set_reveal(pw, false);
        p6_password_set_focused(pw, false);
    }
    d->scrob_token_reveal = false;
    if (ui->text_arena_has_revealed_secret) {
        p6_secure_zero(ui->text_arena, sizeof(ui->text_arena));
        ui->text_used = 0U;
        ui->text_arena_has_revealed_secret = false;
    }
}

bool mzt_dialogs_secret_is_zeroed(const mzt_ui *ui) {
    if (ui == NULL) return true;
    const char *buffers[] = {ui->dlg.scrob_token_buf, ui->dlg.scrob_api_secret_buf,
                             ui->dlg.scrob_vault_pass_buf};
    for (size_t j = 0; j < sizeof(buffers) / sizeof(buffers[0]); ++j) {
        for (size_t i = 0; i < sizeof(ui->dlg.scrob_token_buf); ++i) {
            if (buffers[j][i] != '\0') return false;
        }
    }
    return ui->dlg.scrob_token_pw.byte_len == 0U && ui->dlg.scrob_api_secret_pw.byte_len == 0U &&
           ui->dlg.scrob_vault_pass_pw.byte_len == 0U;
}

static void edit_destroy(mzt_dialog_state *d);

void mzt_dialogs_destroy(mzt_ui *ui) {
    if (ui == NULL) return;
    mzt_smooth_deinit(&ui->dlg.smooth);
    mzt_smooth_deinit(&ui->dlg.combo.smooth);
    mzt_dialogs_scrub_secret(ui);
    for (int slot = SCROB_TOKEN; slot <= SCROB_VAULT_PASS; ++slot) {
        p6_password_deinit(dlg_password_field(&ui->dlg, slot));
    }
    for (int i = 0; i < 3; ++i) p6_text_input_destroy(&ui->dlg.inputs[i]);
    free(ui->dlg.pl_text.data);
    free(ui->dlg.pl_candidates);
    edit_destroy(&ui->dlg);
    free(ui->dlg.confirm_items);
    free(ui->dlg.hits);
    ui->dlg.hits = NULL;
    ui->dlg.hit_count = 0;
    ui->dlg.hit_cap = 0;
    mzt_search_ranking_clear(&ui->dlg.ranking_draft);
    free(ui->dlg.keybinds);
    ui->dlg.keybinds = NULL;
    ui->dlg.keybind_count = 0U;
    ui->dlg.keybind_cap = 0U;
}

static void dlg_ranking_commit_dir_edit(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, bool collapse_if_valid);
static bool dlg_ranking_sync_from_ipc(mzt_dialog_state *d, const mzt_ipc_state *st);
static bool dlg_ranking_validate_draft(const mzt_search_ranking *cfg, const char **out_error);
static bool dlg_ranking_dir_input_dirty(const mzt_dialog_state *d);

static void dlg_sync_panel_order_draft(mzt_ui *ui) {
    mzt_dialog_state *d = &ui->dlg;
    for (int i = 0; i < 4; ++i) {
        d->panel_order_draft[i] = ui->layout.panel_order[i];
    }
    d->panel_vis_draft[0] = ui->layout.show_artist_sidebar;
    d->panel_vis_draft[1] = ui->layout.show_album_grid;
    d->panel_vis_draft[2] = ui->layout.show_tracks_pane;
    d->panel_vis_draft[3] = ui->layout.show_right_sidebar;
}

static bool dlg_panel_commit(mzt_ui *ui, const mzt_layout_config *prev, int prev_sel) {
    mzt_dialog_state *d = &ui->dlg;
    if (mzt_layout_equals(prev, &ui->layout)) {
        dlg_sync_panel_order_draft(ui);
        d->notice[0] = '\0';
        d->notice_is_error = false;
        return true;
    }
    if (!mzt_ui_persist_workspace_runtime(ui)) {
        ui->layout = *prev;
        d->panel_selected_idx = prev_sel;
        dlg_sync_panel_order_draft(ui);
        cat_copy(d->notice, sizeof(d->notice),
                 "Could not save panel order. Check workspace storage and try again.");
        d->notice_is_error = true;
        return false;
    }
    dlg_sync_panel_order_draft(ui);
    d->notice[0] = '\0';
    d->notice_is_error = false;
    return true;
}

static void dlg_col_sync_art_mode_to_cover(mzt_ui *ui) {
    int ci = mzt_col_table_find_kind(&ui->layout.track_cols, MZT_CK_COVER);
    if (ci >= 0) {
        ui->layout.track_cols.cols[ci].visible =
            (ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
    }
}

static bool dlg_col_commit(mzt_ui *ui, const mzt_layout_config *prev, int prev_sel) {
    mzt_dialog_state *d = &ui->dlg;
    if (mzt_layout_equals(prev, &ui->layout)) {
        d->notice[0] = '\0';
        d->notice_is_error = false;
        return true;
    }
    if (!mzt_ui_persist_workspace_runtime(ui)) {
        ui->layout = *prev;
        d->col_selected_idx = prev_sel;
        cat_copy(d->notice, sizeof(d->notice),
                 "Could not save column options. Check workspace storage and try again.");
        d->notice_is_error = true;
        return false;
    }
    d->notice[0] = '\0';
    d->notice_is_error = false;
    return true;
}

static void dlg_sync_ti_draft(mzt_ui *ui, bool sync_separator) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_layout_config *cfg = &ui->layout;
    cat_copy(d->ti_align_draft, sizeof(d->ti_align_draft),
             cfg->ti_align[0] != '\0' ? cfg->ti_align : "left");
    d->ti_line_spacing_draft = cfg->ti_line_spacing;
    d->ti_overflow_scroll_draft = cfg->ti_overflow_scroll;
    d->ti_vert_idx = 0;
    for (int i = 0; i < 3; ++i) {
        if (strcasecmp(cfg->ti_vert_align, TI_VERT_KEYS[i]) == 0) {
            d->ti_vert_idx = i;
        }
    }
    d->ti_line_justify = cfg->ti_line_justify;
    if (sync_separator) {
        (void)p6_text_input_set_text(&d->inputs[0], cfg->ti_separator);
    }
    d->ti_item_spacing = cfg->ti_item_spacing;
    for (int i = 0; i < 6; ++i) {
        d->ti_field_order_draft[i] = cfg->ti_field_order[i];
        d->ti_field_visible_draft[i] = cfg->ti_field_visible[i];
        d->ti_field_opacity[i] = cfg->ti_field_opacity[i];
        d->ti_field_size[i] = cfg->ti_field_size[i];
    }
    for (int i = 0; i < MZT_TI_META_COUNT; ++i) {
        d->ti_meta_order[i] = cfg->ti_meta_order[i];
        d->ti_meta_visible[i] = cfg->ti_meta_visible[i];
        d->ti_meta_when[i] = cfg->ti_meta_when[i];
    }
}

static bool dlg_ti_commit(mzt_ui *ui, const mzt_layout_config *prev, bool prev_allow_legacy,
                          int prev_field, int prev_meta, bool sync_separator) {
    mzt_dialog_state *d = &ui->dlg;
    const bool keep_sep_err = !sync_separator && d->notice_is_error &&
                              strcmp(p6_text_input_text(&d->inputs[0]), ui->layout.ti_separator) != 0;
    const bool changed = !mzt_layout_equals(prev, &ui->layout) ||
                         prev_allow_legacy != ui->allow_legacy_overflow;
    if (changed && !mzt_ui_persist_workspace_runtime(ui)) {
        ui->layout = *prev;
        ui->allow_legacy_overflow = prev_allow_legacy;
        d->ti_selected_field = prev_field;
        d->ti_selected_meta = prev_meta;
        dlg_sync_ti_draft(ui, sync_separator);
        cat_copy(d->notice, sizeof(d->notice),
                 "Could not save track info settings. Check workspace storage and try again.");
        d->notice_is_error = true;
        return false;
    }
    dlg_sync_ti_draft(ui, sync_separator);
    if (!keep_sep_err) {
        d->notice[0] = '\0';
        d->notice_is_error = false;
    }
    return true;
}

static bool dlg_ti_commit_separator(mzt_ui *ui) {
    mzt_dialog_state *d = &ui->dlg;
    const char *sep = p6_text_input_text(&d->inputs[0]);
    if (strlen(sep) >= sizeof(ui->layout.ti_separator)) {
        cat_copy(d->notice, sizeof(d->notice), "The separator must fit within 127 UTF-8 bytes.");
        d->notice_is_error = true;
        return false;
    }
    if (strcmp(sep, ui->layout.ti_separator) == 0) {
        d->notice[0] = '\0';
        d->notice_is_error = false;
        return true;
    }
    const mzt_layout_config prev = ui->layout;
    cat_copy(ui->layout.ti_separator, sizeof(ui->layout.ti_separator), sep);
    if (!mzt_ui_persist_workspace_runtime(ui)) {
        ui->layout = prev;
        cat_copy(d->notice, sizeof(d->notice),
                 "Could not save track info settings. Check workspace storage and try again.");
        d->notice_is_error = true;
        return false;
    }
    d->notice[0] = '\0';
    d->notice_is_error = false;
    return true;
}

static void dlg_blur_inputs_raw(mzt_ui *ui) {
    if (ui == NULL) return;
    if (ui->dlg.active == MZT_DLG_RANKING && ui->dlg.inputs[0].focused &&
        ui->dlg.rank_selected_idx >= 0) {
        dlg_ranking_commit_dir_edit(ui, ui->dlg.workflow_ipc, NULL, true);
    }
    for (int i = 0; i < 3; ++i) {
        p6_text_input_set_focused(&ui->dlg.inputs[i], false, 0ULL);
    }
    for (int slot = SCROB_TOKEN; slot <= SCROB_VAULT_PASS; ++slot) {
        p6_password_set_focused(dlg_password_field(&ui->dlg, slot), false);
    }
}

void mzt_dialogs_blur_inputs(mzt_ui *ui) {
    if (ui == NULL) return;
    if (ui->dlg.active == MZT_DLG_TRACK_INFO_CFG && ui->dlg.inputs[0].focused) {
        (void)dlg_ti_commit_separator(ui);
    }
    dlg_blur_inputs_raw(ui);
}

static void dlg_focus_input(mzt_ui *ui, int idx, SDL_Window *win) {
    if ((ui->dlg.active == MZT_DLG_RANKING || ui->dlg.active == MZT_DLG_TRACK_INFO_CFG) && idx == 0 && ui->dlg.inputs[0].focused) {
        mzt_sync_text_input_mode(ui, win);
        return;
    }
    mzt_dialogs_blur_inputs(ui);
    if (idx >= 0 && idx < 3) {
        p6_text_input_set_focused(&ui->dlg.inputs[idx], true, (uint64_t)dlg_now_ms());
    } else {
        p6_password_field *pw = dlg_password_field(&ui->dlg, idx);
        if (pw != NULL) p6_password_set_focused(pw, true);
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
    case MZT_DLG_RANKING:            return "Search Ranking";
    case MZT_DLG_GENRE_CURATION:     return "Genre Curation";
    case MZT_DLG_AUDIO_ANALYSIS:     return "Audio Analysis";
    case MZT_DLG_SEMANTIC_SEARCH:    return "Semantic Search";
    case MZT_DLG_CHECKPOINT_RESTORE: return "Checkpoint Restore & Recovery Folder";
    case MZT_DLG_LEGACY_ADOPTION:    return "Legacy Database Adoption";
    case MZT_DLG_LINK_ROOTS:         return "Link Library Roots";
    case MZT_DLG_KEYBINDINGS:        return "Keybindings";
    case MZT_DLG_PLAYLIST_IMPORT:    return "Import playlist";
    case MZT_DLG_PLAYLIST_ADD:       return "Add song";
    case MZT_DLG_PLAYLIST_ACTION:    return "Import Portable Data";
    case MZT_DLG_PLAYLIST_METADATA:  return "Playlist Metadata Display";
    case MZT_DLG_PANEL_ORDER:        return "Panel Order";
    case MZT_DLG_COLUMN_OPTIONS:     return "Responsive Column Options";
    case MZT_DLG_PLAYBACK_RESUME:    return "Playback Resume";
    case MZT_DLG_SCROBBLE_CREDS:     return "Scrobbler Credentials";
    case MZT_DLG_TRACK_INFO_CFG:     return "Track Info Settings";
    case MZT_DLG_RATING_REVIEW:      return "Review rating change";
    case MZT_DLG_DUPLICATE_COPIES:   return "Duplicate copies";
    case MZT_DLG_SAVED_QUEUE_CHOOSER:return "Saved Queues";
    case MZT_DLG_CONFIRM_ACTION:    return "Confirm Action";
    case MZT_DLG_ANNOTATION_DETAILS: return "Rating and preference";
    case MZT_DLG_ANNOTATION_CONFLICT:return "Personal annotation conflict";
    case MZT_DLG_MPD_CONFIG:        return "MPD Source";
    case MZT_DLG_EXTENSION_WORKFLOW:return "Extension Management";
    case MZT_DLG_REMOTE_PUSH:        return "Review upstream changes";
    case MZT_DLG_OBSERVED_EDIT:      return "Edit playlist";
    case MZT_DLG_LIBRARY_UPGRADE:    return "Library upgrade";
    default:                         return "";
    }
}

bool mzt_dialog_from_name(const char *name, mzt_dialog_id *out) {
    if (name == NULL || name[0] == '\0') return false;
    static const struct { const char *slug; const char *alt; mzt_dialog_id id; } MAP[] = {
        {"playback-profile",   "playback_profile",          MZT_DLG_PLAYBACK_PROFILE},
        {"stop-after",         "stop_after",                MZT_DLG_STOP_AFTER},
        {"artwork-cache",      "artwork_cache",             MZT_DLG_ARTWORK_CACHE},
        {"keybindings",        "keybinds",                  MZT_DLG_KEYBINDINGS},
        {"rating-review",      "rating_review",             MZT_DLG_RATING_REVIEW},
        {"duplicate-copies",   "duplicate_copies",          MZT_DLG_DUPLICATE_COPIES},
        {"saved-queue-chooser","saved_queues",              MZT_DLG_SAVED_QUEUE_CHOOSER},
        {"mpd-config",         "mpd_source",                MZT_DLG_MPD_CONFIG},
        {"source-dirs",        "source_directories",        MZT_DLG_SOURCE_DIRS},
        {"genre-curation",     "genre_curation",            MZT_DLG_GENRE_CURATION},
        {"scrobble-creds",     "scrobble_credentials",      MZT_DLG_SCROBBLE_CREDS},
        {"track-properties",   "track_properties",          MZT_DLG_TRACK_PROPERTIES},
        {"track-info",         "track_info_settings",       MZT_DLG_TRACK_INFO_CFG},
        {"playlist-metadata",  "playlist_metadata",         MZT_DLG_PLAYLIST_METADATA},
        {"panel-order",        "panel_order",               MZT_DLG_PANEL_ORDER},
        {"column-options",     "responsive_column_options", MZT_DLG_COLUMN_OPTIONS},
        {"playback-resume",    "playback_resume",           MZT_DLG_PLAYBACK_RESUME},
        {"taste-profile",      "taste_profile",             MZT_DLG_TASTE_PROFILE},
        {"ranking",            "ranking_settings",          MZT_DLG_RANKING},
        {"radio-custom",       "radio_customization",       MZT_DLG_RADIO_CUSTOM},
        {"link-roots",         "link_roots",                MZT_DLG_LINK_ROOTS},
        {"checkpoint-restore", "checkpoint_restore",        MZT_DLG_CHECKPOINT_RESTORE},
        {"legacy-adoption",    "legacy_adoption",           MZT_DLG_LEGACY_ADOPTION},
        {"playlist-import",    "playlist_import",           MZT_DLG_PLAYLIST_IMPORT},
        {"playlist-add",       "playlist_add",              MZT_DLG_PLAYLIST_ADD},
        {"semantic-search",    "semantic_search",           MZT_DLG_SEMANTIC_SEARCH},
        {"audio-analysis",     "audio_analysis_status",     MZT_DLG_AUDIO_ANALYSIS},
    };
    for (size_t i = 0U; i < sizeof(MAP) / sizeof(MAP[0]); ++i) {
        if (strcasecmp(name, MAP[i].slug) == 0 || strcasecmp(name, MAP[i].alt) == 0) {
            if (out != NULL) *out = MAP[i].id;
            return true;
        }
    }
    return false;
}

static bool radio_commit_weight_input(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, bool keep_open_on_error);
static void radio_sync_weight_editor(mzt_dialog_state *d, const mzt_ipc_state *st);

static int radio_anchor_from_str(const char *mode) {
    if (mode == NULL) return 0;
    for (int i = 0; i < ANCHOR_COUNT; ++i) {
        if (strcasecmp(mode, ANCHOR_MODES[i]) == 0) return i;
    }
    return 0;
}

/* The player adds at most this many songs at a time and stores a larger number as this one. */
enum { RADIO_BATCH_MAX = 100 };

static void radio_sync_tuning_fields(mzt_dialog_state *d, const mzt_radio_config *rc) {
    d->radio_exploration = rc->exploration;
    d->radio_batch_size = rc->batch_size > 0 ? rc->batch_size : 20;
    d->radio_refill_threshold = rc->refill_threshold > 0 ? rc->refill_threshold : 5;
    d->radio_anchor_idx = radio_anchor_from_str(rc->anchor_mode);
    d->radio_adventurous = rc->adventurous;
}

static bool radio_cfg_matches_pending(const mzt_dialog_state *d, const mzt_radio_config *rc) {
    const int batch = rc->batch_size > 0 ? rc->batch_size : 20;
    const int refill = rc->refill_threshold > 0 ? rc->refill_threshold : 5;
    return rc->exploration == d->radio_pending_exploration &&
           batch == d->radio_pending_batch_size &&
           refill == d->radio_pending_refill_threshold &&
           radio_anchor_from_str(rc->anchor_mode) == d->radio_pending_anchor_idx &&
           rc->adventurous == d->radio_pending_adventurous;
}

static void radio_reset_live_state(mzt_dialog_state *d) {
    d->radio_tuning_pending = false;
    d->radio_tuning_saw_stale = false;
    d->radio_tuning_refresh_needed = false;
    d->radio_tuning_profile[0] = '\0';
    d->radio_tuning_notice_rev = 0U;
    d->radio_tuning_push_rev = 0U;
    d->radio_weight_profile[0] = '\0';
    d->radio_weight_origin = 0.0;
    d->radio_action_profiles_serial = 0U;
    d->radio_action_push_rev = 0U;
    d->shuffle_write_pending = false;
    d->shuffle_notice_seq = 0U;
}

static void older_library_size(const mzt_older_library *older, char out[24]) {
    mzt_format_bytes((uint64_t)older->bytes, out);
    if (!out[0]) snprintf(out, 24U, "0 B");
}

/* The page stays while the player works on the library or opens none. */
static bool upgrade_can_close(const mzt_ipc_state *st) {
    return strcmp(st->upgrade.state, "running") && strcmp(st->upgrade.state, "closed");
}

static bool upgrade_has_footer(const mzt_ipc_state *st) {
    return upgrade_can_close(st) || st->upgrade.older_library;
}

void mzt_dialogs_close(mzt_ui *ui, SDL_Window *win) {
    if (ui == NULL) return;
    if (ui->dlg.active == MZT_DLG_LIBRARY_UPGRADE && ui->dlg.workflow_ipc) {
        const mzt_ipc_state *st = mzt_ipc_get_state(ui->dlg.workflow_ipc);
        /* A success is read in the status line, which follows the page. */
        if (upgrade_can_close(st) && strcmp(st->upgrade.state, "upgraded")) mzt_ipc_dismiss_upgrade(ui->dlg.workflow_ipc);
    }
    if (ui->dlg.active == MZT_DLG_RADIO_CUSTOM && ui->dlg.inputs[2].focused && ui->dlg.workflow_row >= 0) {
        /* The dialog's own message goes away with it. */
        if (!radio_commit_weight_input(ui, ui->dlg.workflow_ipc, win, false))
            mzt_ui_set_notice_ex(ui, "The Radio weight was not saved.", true, false, 5000);
    }
    edit_destroy(&ui->dlg);
    free(ui->dlg.confirm_items);
    ui->dlg.confirm_items = NULL;
    ui->dlg.confirm_count = 0U;
    mzt_dialogs_scrub_secret(ui);
    mzt_dialogs_blur_inputs(ui);
    mzt_dialog_state *d = &ui->dlg;
    const bool declined = d->active == MZT_DLG_CONFIRM_ACTION &&
        d->confirm_action == MZT_CONFIRM_UNENCRYPTED_SCROBBLER && d->confirm_scrobbler.id[0] != '\0';
    /* The dialog owns coalescing only while it is open. Hand off the final
     * complete change before a category switch releases its buffer. */
    if (d->active == MZT_DLG_RANKING && d->ranking_save_pending &&
        d->ranking_draft_gen != d->ranking_sent_gen && dlg_ranking_validate_draft(&d->ranking_draft, NULL) &&
        !mzt_ipc_ranking_config_set(d->workflow_ipc, &d->ranking_draft))
        mzt_ui_set_notice(ui, "Could not save search ranking.");
    mzt_ipc_clear_properties_details(ui->dlg.props_ipc);
    ui->dlg.props_ipc = NULL;
    ui->dlg.props_path[0] = '\0';
    ui->picker_epoch++;
    ui->dlg.active = MZT_DLG_NONE;
    mzt_smooth_cancel(&ui->dlg.combo.smooth);
    ui->dlg.combo.open = false;
    ui->dlg.pb_info_tooltip_open = false;
    ui->dlg.audio_combo_count = 0;
    ui->dlg.rebinding_idx = -1;
    ui->dlg.kb_capturing = false;
    ui->dlg.kb_chord = false;
    ui->dlg.kb_find_key_mode = false;
    ui->dlg.kb_conflict_idx = -1;
    ui->dlg.kb_capture = (mzt_key_seq){0};
    ui->dlg.kb_reset_pending = false;
    ui->dlg.scroll_y = 0.0;
    ui->dlg.max_scroll = 0.0;
    ui->dlg.notice[0] = '\0';
    ui->dlg.notice_is_error = false;
    ui->dlg.comment_truncated = false;
    dlg_hits_clear(&ui->dlg);
    mzt_smooth_cancel(&ui->dlg.smooth);
    mzt_ui_cancel_modal_sb_drags(ui);
    if (declined && d->workflow_ipc != NULL) {
        mzt_ui_reopen_scrob_address(ui, mzt_ipc_get_state(d->workflow_ipc), d->confirm_scrobbler.id);
    }
    mzt_sync_text_input_mode(ui, win);
}

static int stop_limit(int mode) {
    return mode == 3 ? MZT_STOP_MAX_MINUTES : mode == 2 ? MZT_STOP_MAX_SONGS : 0;
}

/* Zero denotes an incomplete or invalid draft. Never send a parsed prefix. */
static int stop_value(const mzt_dialog_state *d) {
    const int limit = stop_limit(d->stop_after_mode_idx);
    const p6_text_input *field = &d->inputs[0];
    if (!limit || field->preedit_len) return 0;
    int value = 0;
    const char *text = p6_text_input_text(field);
    for (size_t i = 0; i < field->len; ++i) {
        if (text[i] < '0' || text[i] > '9') return 0;
        value = value * 10 + (text[i] - '0');
        if (value > limit) return 0;
    }
    return value;
}

static void stop_show_value(mzt_dialog_state *d) {
    char text[16];
    const int value = d->stop_after_mode_idx == 3 ? d->stop_after_minutes : d->stop_after_count;
    snprintf(text, sizeof(text), "%d", value);
    if (strcmp(p6_text_input_text(&d->inputs[0]), text) != 0)
        (void)p6_text_input_set_text(&d->inputs[0], text);
}

static void dlg_audio_sync_from_ipc(mzt_dialog_state *d, const mzt_audio_profile *ap) {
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
    }
    d->audio_auto_release = ap->auto_release_exclusive;
    d->audio_auto_release_sec = ap->auto_release_timeout_sec >= 1 ? ap->auto_release_timeout_sec : 15;
    d->audio_read_ahead_mb = ap->read_ahead_mb >= 0 ? ap->read_ahead_mb : 0;
    d->audio_gapless = ap->gapless;
}

static int art_budget_mib_from_bytes(int64_t bytes) {
    if (bytes <= 0) {
        return 0;
    }
    int mib = (int)((bytes + (512LL * 1024LL)) / (1024LL * 1024LL));
    if (mib < 64) {
        mib = 64;
    }
    if (mib > 16384) {
        mib = 16384;
    }
    return mib;
}

static void dlg_sync_playback_resume(mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (!st->playback_resume.loaded) {
        return;
    }
    if (!st->resume_saving) {
        d->resume_save_pos = st->playback_resume.save_position;
        d->resume_restore_startup = st->playback_resume.restore_state;
        for (int k = 0; k < 2; ++k) {
            d->resume_unlimited[k] = st->playback_resume.queue_unlimited[k];
            if (st->playback_resume.queue_limits[k] > 0) {
                d->resume_limits[k] = st->playback_resume.queue_limits[k];
            }
        }
    }
}

static void dlg_sync_artwork_cache(mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (st->artwork_cache.loaded && !st->artwork_budget_saving)
        d->art_budget_mib = art_budget_mib_from_bytes(st->artwork_cache.user_budget_bytes);
}

static void dlg_sync_audio_analysis(mzt_dialog_state *d, const mzt_ipc_state *st) {
    const mzt_workflow_reply *reply = &st->workflows[MZT_WORKFLOW_SEMANTIC_CONFIG];
    if (reply->pending || reply->data == NULL || reply->serial == d->analysis_semantic_seen_serial) {
        return;
    }
    d->analysis_semantic_seen_serial = reply->serial;
    if (mzt_json_bool(mzt_json_get(reply->data, "ok"), false)) {
        d->analysis_semantic_loaded = true;
        d->analysis_semantic_enabled = mzt_json_bool(mzt_json_get(reply->data, "enabled"), false);
        const char *pp = mzt_json_str(mzt_json_get(reply->data, "provider_path"), "");
        cat_copy(d->analysis_provider_path, sizeof(d->analysis_provider_path), pp);
        if (!d->analysis_provider_dirty || strcmp(p6_text_input_text(&d->inputs[0]), pp) == 0) {
            d->analysis_provider_dirty = false;
            if (strcmp(p6_text_input_text(&d->inputs[0]), pp) != 0) {
                (void)p6_text_input_set_text(&d->inputs[0], pp);
            }
        }
        if (d->notice_is_error) {
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        return;
    }
    const char *err = mzt_json_str(mzt_json_get(reply->data, "error"), "");
    cat_copy(d->notice, sizeof(d->notice),
             err[0] != '\0' ? err : "Could not update semantic analysis settings.");
    d->notice_is_error = true;
}

static bool dlg_apply_art_budget(mzt_ui *ui, mzt_ipc *ipc, int next_mib) {
    mzt_dialog_state *d = &ui->dlg;
    if (next_mib < 0) {
        next_mib = 0;
    } else if (next_mib > 0 && next_mib < 64) {
        next_mib = 64;
    } else if (next_mib > 16384) {
        next_mib = 16384;
    }
    if (next_mib == d->art_budget_mib) {
        return true;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (ipc == NULL || st == NULL || !st->artwork_cache.loaded ||
        (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO)) {
        cat_copy(d->notice, sizeof(d->notice), "Could not save artwork cache budget.");
        d->notice_is_error = true;
        return true;
    }
    const int64_t next_bytes = (int64_t)next_mib * 1024LL * 1024LL;
    if (!mzt_ipc_artwork_cache_set_budget(ipc, next_bytes)) {
        cat_copy(d->notice, sizeof(d->notice), "Could not save artwork cache budget.");
        d->notice_is_error = true;
        return true;
    }
    d->art_budget_mib = next_mib;
    d->pref_open_notice_rev = st->dialog_notice_rev;
    d->notice[0] = '\0';
    d->notice_is_error = false;
    return true;
}

static bool dlg_apply_playback_resume(mzt_ui *ui, mzt_ipc *ipc, bool save_pos, bool restore_startup,
                                      const bool unlimited[2], const int limits[2]) {
    mzt_dialog_state *d = &ui->dlg;
    if (save_pos == d->resume_save_pos && restore_startup == d->resume_restore_startup &&
        unlimited[0] == d->resume_unlimited[0] && unlimited[1] == d->resume_unlimited[1] &&
        limits[0] == d->resume_limits[0] && limits[1] == d->resume_limits[1]) {
        return true;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (ipc == NULL || st == NULL || !st->playback_resume.loaded ||
        (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO)) {
        cat_copy(d->notice, sizeof(d->notice), "Failed to save playback resume settings.");
        d->notice_is_error = true;
        return true;
    }
    if (!mzt_ipc_playback_resume_set_queue_limits(ipc, save_pos, restore_startup, unlimited, limits)) {
        cat_copy(d->notice, sizeof(d->notice), "Failed to save playback resume settings.");
        d->notice_is_error = true;
        return true;
    }
    d->resume_save_pos = save_pos;
    d->resume_restore_startup = restore_startup;
    d->resume_unlimited[0] = unlimited[0];
    d->resume_unlimited[1] = unlimited[1];
    d->resume_limits[0] = limits[0];
    d->resume_limits[1] = limits[1];
    d->pref_open_notice_rev = st->dialog_notice_rev;
    d->notice[0] = '\0';
    d->notice_is_error = false;
    return true;
}

static void dlg_sync_drafts_from_ipc(mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (d == NULL || st == NULL) return;
    if (d->active == MZT_DLG_PLAYBACK_PROFILE && st->audio_profile.loaded) {
        dlg_audio_sync_from_ipc(d, &st->audio_profile);
    }
    if (d->active == MZT_DLG_STOP_AFTER && !d->stop_after_dirty && !d->inputs[0].preedit_len) {
        d->stop_after_mode_idx = 3;
        if (st->stop_after_active) {
            for (int i = 1; i < 6; ++i) {
                if (strcasecmp(st->stop_after_mode, STOP_COND_MODES[i]) == 0) {
                    d->stop_after_mode_idx = i;
                    break;
                }
            }
            if (d->stop_after_mode_idx == 2 && st->stop_after_remaining_tracks > 0)
                d->stop_after_count = st->stop_after_remaining_tracks;
            if (d->stop_after_mode_idx == 3 && st->stop_after_minutes > 0)
                d->stop_after_minutes = st->stop_after_minutes;
        }
        if (stop_limit(d->stop_after_mode_idx)) stop_show_value(d);
        else p6_text_input_set_focused(&d->inputs[0], false, 0ULL);
    }
    if (d->active == MZT_DLG_PLAYBACK_RESUME) {
        dlg_sync_playback_resume(d, st);
    }
    if (d->active == MZT_DLG_ARTWORK_CACHE) {
        dlg_sync_artwork_cache(d, st);
    }
    if (d->active == MZT_DLG_AUDIO_ANALYSIS) {
        dlg_sync_audio_analysis(d, st);
    }
    if (d->active == MZT_DLG_RADIO_CUSTOM && st->radio_cfg.loaded) {
        if (d->radio_tuning_pending) {
            if (st->conn != MZT_CONN_CONNECTED ||
                strcmp(st->radio_cfg.active_profile, d->radio_tuning_profile) != 0) {
                d->radio_tuning_pending = false;
                d->radio_tuning_saw_stale = false;
            } else if (st->dialog_notice_rev != d->radio_tuning_notice_rev && st->dialog_notice_is_error) {
                d->radio_tuning_pending = false;
                d->radio_tuning_saw_stale = false;
                d->radio_exploration = d->radio_confirmed_exploration;
                d->radio_batch_size = d->radio_confirmed_batch_size;
                d->radio_refill_threshold = d->radio_confirmed_refill_threshold;
                d->radio_anchor_idx = d->radio_confirmed_anchor_idx;
                d->radio_adventurous = d->radio_confirmed_adventurous;
                d->radio_tuning_refresh_needed = true;
                cat_copy(d->notice, sizeof(d->notice),
                         st->dialog_notice[0] ? st->dialog_notice : "Could not save radio settings.");
                d->notice_is_error = true;
            } else if (!radio_cfg_matches_pending(d, &st->radio_cfg)) {
                d->radio_tuning_saw_stale = true;
            } else if (d->radio_tuning_saw_stale || st->radio_push_rev != d->radio_tuning_push_rev) {
                d->radio_tuning_pending = false;
                d->radio_tuning_saw_stale = false;
            }
        }
        if (!d->radio_tuning_pending && !d->radio_tuning_refresh_needed) {
            radio_sync_tuning_fields(d, &st->radio_cfg);
        }
    }
    if (d->active == MZT_DLG_RADIO_CUSTOM) {
        if (d->shuffle_write_pending) {
            if (st->conn != MZT_CONN_CONNECTED) {
                d->shuffle_write_pending = false;
            } else if (st->notice_seq != d->shuffle_notice_seq && st->notice_is_error) {
                d->shuffle_write_pending = false;
                cat_copy(d->notice, sizeof(d->notice),
                         st->notice_text[0] ? st->notice_text : "Could not save shuffle settings.");
                d->notice_is_error = true;
            } else if (st->library_shuffle_percent == d->shuffle_pending_lib &&
                       st->radio_shuffle_percent == d->shuffle_pending_radio) {
                d->shuffle_write_pending = false;
            }
        }
        if (!d->shuffle_write_pending) {
            d->library_shuffle_percent = st->library_shuffle_percent;
            d->radio_shuffle_percent = st->radio_shuffle_percent;
        }
        radio_sync_weight_editor(d, st);
    }
    if (d->active == MZT_DLG_RANKING) {
        (void)dlg_ranking_sync_from_ipc(d, st);
    }
    if (d->active == MZT_DLG_CHECKPOINT_RESTORE && !st->checkpoints_loaded) {
        /* A choice belongs to the list it was made in. */
        d->ckpt_selected_idx = 0;
        d->ckpt_accept_prefix = false;
    }
    if (d->active == MZT_DLG_CHECKPOINT_RESTORE && d->ckpt_seen_rev != st->checkpoints_rev) {
        /* A new list can hold the same point at another place. */
        d->ckpt_seen_rev = st->checkpoints_rev;
        for (size_t i = 0U; i < st->checkpoint_count; ++i) {
            if (strcmp(st->checkpoints[i].id, d->ckpt_drawn_id) == 0) {
                d->ckpt_selected_idx = (int)i;
                break;
            }
            d->ckpt_selected_idx = 0;
        }
        if (d->combo.open && d->combo.combo_id == DCOMBO_CKPT_POINT) {
            mzt_smooth_cancel(&d->combo.smooth);
            d->combo.open = false;
        }
    }
    if (d->active == MZT_DLG_CHECKPOINT_RESTORE && st->recovery_folder[0] != '\0' &&
        strcmp(d->ckpt_folder_filled, st->recovery_folder) != 0) {
        /* The field follows the folder in use until something else was typed. */
        const bool untouched = strcmp(p6_text_input_text(&d->inputs[0]), d->ckpt_folder_filled) == 0;
        cat_copy(d->ckpt_folder_filled, sizeof(d->ckpt_folder_filled), st->recovery_folder);
        if (untouched) (void)p6_text_input_set_text(&d->inputs[0], st->recovery_folder);
    }
    if (d->active == MZT_DLG_CHECKPOINT_RESTORE && d->ckpt_saved_rev != st->recovery_saved_rev) {
        /* The directory around the archive was saved. Shown as the archive, it is saved again as the same one. */
        d->ckpt_saved_rev = st->recovery_saved_rev;
        const char *typed = p6_text_input_text(&d->inputs[0]);
        size_t length = strlen(typed);
        while (length > 0U && typed[length - 1U] == '/') --length;
        if (length > 0U && strncmp(typed, st->recovery_folder, length) == 0 &&
            strcmp(st->recovery_folder + length, "/Muzaiten Recovery") == 0)
            (void)p6_text_input_set_text(&d->inputs[0], st->recovery_folder);
    }
}

static uint64_t request_annotation(mzt_ipc *ipc, const char *path, const char *connection) {
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (st == NULL || st->conn != MZT_CONN_CONNECTED || path == NULL || !path[0]) return 0U;
    if (connection == NULL) connection = "";
    if (strncmp(path, "muzaiten-ext:", 13U) == 0 && !connection[0]) return 0U;
    char quoted_path[3076], quoted_conn[772], args[3920];
    if (!mzt_json_quote(path, quoted_path, sizeof(quoted_path)) ||
        !mzt_json_quote(connection, quoted_conn, sizeof(quoted_conn))) return 0U;
    snprintf(args, sizeof(args), "{\"path\":%s,\"extension_connection_id\":%s}", quoted_path, quoted_conn);
    return mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ANNOTATION, "personal-annotation-inspect", args)
        ? st->workflows[MZT_WORKFLOW_ANNOTATION].serial : 0U;
}

static void dialogs_open(mzt_ui *ui, mzt_dialog_id id, const char *path, const char *conn_id,
                         mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || id <= MZT_DLG_NONE || id >= MZT_DLG_COUNT) return;
    if (ui->dlg.active == MZT_DLG_RADIO_CUSTOM && ui->dlg.inputs[2].focused && ui->dlg.workflow_row >= 0) {
        (void)radio_commit_weight_input(ui, ui->dlg.workflow_ipc, win, false);
    }
    mzt_overlay_remember_focus(ui);
    bool from_history_modal = (id == MZT_DLG_SCROBBLE_CREDS || id == MZT_DLG_CONFIRM_ACTION) &&
                              ui->active_modal == MZT_MODAL_SCROBBLING;
    if (from_history_modal) {
        ui->hist_dest_popover_open = false;
    } else {
        mzt_close_all_popups(ui);
        if (ui->active_sheet != MZT_SHEET_NONE) {
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
        }
        mzt_blur_all_text_inputs(ui);
    }
    edit_destroy(&ui->dlg);
    free(ui->dlg.confirm_items);
    ui->dlg.confirm_items = NULL;
    ui->dlg.confirm_count = 0U;
    mzt_dialogs_scrub_secret(ui);
    mzt_dialogs_blur_inputs(ui);

    mzt_dialog_state *d = &ui->dlg;
    ui->picker_epoch++;
    d->active = id;
    free(d->pl_text.data);
    d->pl_text = (mzt_playlist_text){0};
    free(d->pl_candidates);
    d->pl_candidates = NULL;
    d->pl_candidate_count = 0U;
    d->pl_target = (mzt_playlist_info){0};
    d->pl_item_id = 0;
    d->pl_occurrence[0] = '\0';
    d->pl_recording[0] = '\0';
    d->pl_context[0] = '\0';
    d->pl_last_added[0] = '\0';
    d->pl_edit_match = false;
    d->pl_source = MZT_PLAYLIST_SOURCE_FILE;
    d->pl_action = MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE;
    d->pl_format = 0;
    d->pl_sharing = true;
    d->comment_truncated = false;
    d->pl_first = 0;
    d->pl_last_first = 0;
    d->pl_selection = 0;
    d->pl_rows = 0;
    d->pl_list = (gishur_box){0};
    mzt_smooth_cancel(&d->combo.smooth);
    d->combo.open = false;
    d->pb_info_tooltip_open = false;
    d->scroll_y = 0.0;
    d->max_scroll = 0.0;
    d->notice[0] = '\0';
    d->notice_is_error = false;
    d->rebinding_idx = -1;
    d->audio_combo_count = 0;
    d->workflow_ipc = ipc;
    d->workflow_serial = 0U;
    d->mpd_fields_loaded = false;
    d->annotation_serial = 0U;
    d->workflow_row = -1;
    d->workflow_subrow = -1;
    d->review_before = 0;
    d->workflow_key[0] = '\0';
    d->workflow_recording[0] = '\0';
    d->workflow_path[0] = '\0';
    d->review_split[0] = '\0';
    d->snapshot_delete = false;
    d->confirm_playlist_name[0] = '\0';
    d->confirm_track_count = -1;
    d->confirm_is_core = false;
    d->radio_delete_pending = false;
    d->genre_reset_pending = false;
    d->stop_after_dirty = false;
    radio_reset_live_state(d);
    d->ranking_draft_dirty = false;
    d->ranking_draft_loaded = false;
    d->ranking_save_pending = false;
    d->ranking_save_failed = false;
    d->ranking_draft_gen = 0U;
    d->ranking_sent_gen = 0U;
    d->ranking_sent_search_rev = 0U;
    d->ranking_sent_notice_rev = 0U;
    d->ranking_open_notice_rev = 0U;
    d->ranking_error[0] = '\0';
    d->rank_edit_orig[0] = '\0';
    d->rank_add_kind = 0;
    d->rank_exclude_any = false;
    d->analysis_semantic_loaded = false;
    d->analysis_semantic_enabled = false;
    d->analysis_provider_dirty = false;
    d->analysis_semantic_seen_serial = 0U;
    d->analysis_provider_path[0] = '\0';
    d->src_tab = 0;
    d->src_add_open = false;
    d->src_selected_idx = 0;
    d->genre_add_open = false;
    d->link_add_open = false;
    d->panel_selected_idx = 0;
    d->kb_selected_action = 0;
    d->kb_find_key_mode = false;
    d->sem_selected_idx = 0;
    d->rank_selected_idx = -1;
    d->ckpt_selected_idx = 0;
    d->ckpt_accept_prefix = false;
    d->ckpt_folder_filled[0] = '\0';
    d->ckpt_drawn_id[0] = '\0';
    mzt_smooth_cancel(&d->smooth);
    dlg_hits_clear(d);
    for (int i = 0; i < 3; ++i) p6_text_input_reset(&d->inputs[i]);

    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    d->notice_seen_rev = (st != NULL) ? st->dialog_notice_rev : 0ULL;
    d->pref_open_notice_rev = d->notice_seen_rev;
    d->open_notice_rev = d->notice_seen_rev;

    switch (id) {
    case MZT_DLG_SOURCE_DIRS:
        if (ipc != NULL) (void)mzt_ipc_library_roots_list(ipc);
        break;
    case MZT_DLG_PLAYBACK_PROFILE:
        if (st != NULL && st->audio_profile.loaded) {
            dlg_audio_sync_from_ipc(d, &st->audio_profile);
        }
        if (ipc != NULL) {
            (void)mzt_ipc_audio_profile_status(ipc);
        }
        break;
    case MZT_DLG_ANNOTATION_DETAILS:
        if (mzt_ipc_has_active_track(st)) {
            d->annotation_generation = st->current_track_gen;
            cat_copy(d->workflow_path, sizeof(d->workflow_path), st->current_path);
            cat_copy(d->workflow_key, sizeof(d->workflow_key), st->current_ext_connection_id);
            if (strlen(d->workflow_path) < sizeof(st->current_path) - 1U &&
                strlen(d->workflow_key) < sizeof(st->current_ext_connection_id) - 1U)
                d->annotation_serial = request_annotation(ipc, d->workflow_path, d->workflow_key);
        }
        break;
    case MZT_DLG_TRACK_PROPERTIES:
        d->props_ipc = ipc;
        cat_copy(d->props_path, sizeof(d->props_path), path != NULL ? path : "");
        mzt_ipc_fetch_properties_details(ipc, d->props_path, conn_id);
        break;
    case MZT_DLG_STOP_AFTER:
        d->stop_after_mode_idx = 3;
        d->stop_after_minutes = 60;
        d->stop_after_count = 1;
        if (ipc != NULL) (void)mzt_ipc_stop_after_status(ipc);
        break;
    case MZT_DLG_ARTWORK_CACHE:
        if (ipc != NULL) (void)mzt_ipc_artwork_cache_status(ipc);
        break;
    case MZT_DLG_RATING_REVIEW:
        (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_RATING_REVIEW, "rating-review-list", "{}");
        break;
    case MZT_DLG_DUPLICATE_COPIES:
        (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_DUPLICATE_COPIES, "duplicate-copies-list", "{}");
        break;
    case MZT_DLG_MPD_CONFIG:
        d->mpd_seen_rev = st != NULL ? st->mpd_import_rev : 0U;
        (void)p6_text_input_set_text(&d->inputs[0], "127.0.0.1");
        (void)p6_text_input_set_text(&d->inputs[1], "6600");
        (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_MPD, "library-mpd", "{}");
        break;
    case MZT_DLG_SAVED_QUEUE_CHOOSER:
        if (ipc != NULL) (void)mzt_ipc_fetch_playlists(ipc);
        break;
    case MZT_DLG_RADIO_CUSTOM:
        if (st != NULL) {
            if (st->radio_cfg.loaded) radio_sync_tuning_fields(d, &st->radio_cfg);
            d->library_shuffle_percent = st->library_shuffle_percent;
            d->radio_shuffle_percent = st->radio_shuffle_percent;
        }
        if (ipc != NULL) {
            (void)mzt_ipc_radio_profiles_list(ipc);
            (void)mzt_ipc_radio_status(ipc);
        }
        break;
    case MZT_DLG_TASTE_PROFILE:
        d->taste_selected_seed[0] = '\0';
        d->taste_radio_rev = st != NULL ? st->radio_push_rev : 0U;
        d->taste_tab = 0;
        if (ipc != NULL) (void)mzt_ipc_taste_profile_status(ipc);
        break;
    case MZT_DLG_RANKING:
        if (st != NULL) {
            d->ranking_open_notice_rev = st->dialog_notice_rev;
            d->ranking_save_pending = st->ranking_saving;
            d->ranking_sent_search_rev = st->search_ranking_rev;
            d->ranking_sent_notice_rev = st->dialog_notice_rev;
        }
        if (ipc != NULL) (void)mzt_ipc_ranking_config_get(ipc);
        break;
    case MZT_DLG_GENRE_CURATION:
        d->genre_tab = 0;
        d->selected_genre_idx = -1;
        if (ipc != NULL) (void)mzt_ipc_genre_curation_status(ipc);
        break;
    case MZT_DLG_AUDIO_ANALYSIS:
        d->analysis_seen_rev = st != NULL ? st->analysis_push_rev : 0U;
        d->semantic_seen_rev = st != NULL ? st->semantic_model_rev : 0U;
        if (st != NULL && !st->workflows[MZT_WORKFLOW_SEMANTIC_CONFIG].pending &&
            st->workflows[MZT_WORKFLOW_SEMANTIC_CONFIG].data != NULL &&
            mzt_json_bool(mzt_json_get(st->workflows[MZT_WORKFLOW_SEMANTIC_CONFIG].data, "ok"), false)) {
            dlg_sync_audio_analysis(d, st);
        }
        if (ipc != NULL) {
            (void)mzt_ipc_analysis_status(ipc);
            (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_SEMANTIC_CONFIG, "analysis-semantic-config", "{}");
        }
        break;
    case MZT_DLG_SEMANTIC_SEARCH:
        if (ipc != NULL) (void)mzt_ipc_semantic_search_status(ipc);
        if (st != NULL && st->semantic.query[0] != '\0') {
            (void)p6_text_input_set_text(&d->inputs[0], st->semantic.query);
        }
        dlg_focus_input(ui, 0, win);
        break;
    case MZT_DLG_CHECKPOINT_RESTORE:
        if (ipc != NULL) {
            (void)mzt_ipc_checkpoints_list(ipc);
            (void)mzt_ipc_older_library_status(ipc);
        }
        break;
    case MZT_DLG_LEGACY_ADOPTION:
        if (ipc != NULL) (void)mzt_ipc_legacy_adoption_status(ipc);
        break;
    case MZT_DLG_LINK_ROOTS:
        if (ipc != NULL) (void)mzt_ipc_library_link_roots_list(ipc);
        break;
    case MZT_DLG_KEYBINDINGS:
        d->kb_capturing = false;
        d->kb_chord = false;
        mzt_kb_cancel_chord(&ui->kb);
        ui->kb.chord_scope = MZT_KB_SCOPE_NAVIGATION;
        d->kb_capture = (mzt_key_seq){0};
        d->kb_conflict_idx = -1;
        d->kb_reset_pending = false;
        d->rebinding_idx = -1;
        break;
    case MZT_DLG_PLAYLIST_METADATA:
        (void)p6_text_input_set_text(&d->inputs[0], ui->layout.playlist_date_format);
        break;
    case MZT_DLG_TRACK_INFO_CFG:
        d->ti_selected_field = 0;
        d->ti_selected_meta = 0;
        dlg_sync_ti_draft(ui, true);
        break;
    case MZT_DLG_PLAYLIST_ADD:
    case MZT_DLG_PLAYLIST_ACTION:
        dlg_focus_input(ui, 0, win);
        break;
    case MZT_DLG_PLAYLIST_IMPORT:
        if (ipc != NULL) mzt_ipc_playlist_import_clear(ipc);
        dlg_focus_input(ui, 0, win);
        break;
    case MZT_DLG_PANEL_ORDER:
        dlg_sync_panel_order_draft(ui);
        break;
    case MZT_DLG_COLUMN_OPTIONS:
        d->col_table_view = mzt_ui_col_table_for_view(ui, ui->view) != NULL ? ui->view : MZT_VIEW_LIBRARY;
        d->col_selected_idx = 0;
        break;
    case MZT_DLG_PLAYBACK_RESUME:
        if (st != NULL && st->playback_resume.loaded) {
            d->resume_save_pos = st->playback_resume.save_position;
            d->resume_restore_startup = st->playback_resume.restore_state;
        }
        for (int i = 0; i < 2; ++i) {
            d->resume_unlimited[i] = st != NULL && st->playback_resume.queue_unlimited[i];
            d->resume_limits[i] = st != NULL && st->playback_resume.queue_limits[i] > 0
                ? st->playback_resume.queue_limits[i] : 15;
        }
        if (ipc != NULL) (void)mzt_ipc_playback_resume_status(ipc);
        break;
    case MZT_DLG_SCROBBLE_CREDS:
        d->scrob_edit_mode = false;
        d->scrob_edit_id[0] = '\0';
        d->scrob_storage_idx = -1;
        d->scrob_request = MZT_SCROB_REQUEST_NONE;
        d->scrob_unencrypted[0] = '\0';
        d->scrob_original_endpoint[0] = '\0';
        d->scrob_original_user[0] = '\0';
        d->scrob_address_open = false;
        d->scrob_original_known = false;
        d->scrob_kind_idx = 0;
        (void)p6_text_input_set_text(&d->inputs[1], SCROB_KIND_DEFAULTS[0]);
        dlg_focus_input(ui, 99, win);
        break;
    default:
        break;
    }

    if (st != NULL) dlg_sync_drafts_from_ipc(d, st);
    if (id == MZT_DLG_STOP_AFTER && stop_limit(d->stop_after_mode_idx)) {
        stop_show_value(d);
        dlg_focus_input(ui, 0, win);
        p6_text_input_select_all(&d->inputs[0]);
    }
    mzt_sync_text_input_mode(ui, win);
}

void mzt_dialogs_open(mzt_ui *ui, mzt_dialog_id id, mzt_ipc *ipc, SDL_Window *win) {
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    bool active = id == MZT_DLG_TRACK_PROPERTIES && mzt_ipc_has_active_track(st);
    dialogs_open(ui, id, active ? st->current_path : NULL,
                 active ? st->current_ext_connection_id : NULL, ipc, win);
}

bool mzt_dialogs_follow_upgrade(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    const mzt_library_upgrade *upgrade = &mzt_ipc_get_state(ipc)->upgrade;
    const bool shown = ui->dlg.active == MZT_DLG_LIBRARY_UPGRADE;
    if (!strcmp(upgrade->state, "upgraded")) {
        if (shown) mzt_dialogs_close(ui, win);
        /* Other messages of the start would replace it at once. */
        static const char *const said = "Your library was upgraded. The old one is still there.";
        const bool showing = !strcmp(ui->status_notice, said);
        if (showing && mzt_now_ms() - ui->upgrade_said_ms > 4000.0) mzt_ipc_dismiss_upgrade(ipc);
        if (showing || (ui->status_notice[0] && ui->status_notice_is_error)) return shown;
        ui->upgrade_said_ms = mzt_now_ms();
        mzt_ui_set_notice_ex(ui, said, false, false, 8000);
        return true;
    }
    if (shown == (upgrade->state[0] != '\0')) return false;
    if (shown) mzt_dialogs_close(ui, win);
    else {
        mzt_ui_set_notice(ui, NULL);
        mzt_dialogs_open(ui, MZT_DLG_LIBRARY_UPGRADE, ipc, win);
        ui->dlg.upgrade_button_focused = false;
    }
    return true;
}

static void dlg_playlist_error(mzt_dialog_state *d, const char *message) {
    cat_copy(d->notice, sizeof(d->notice), message);
    d->notice_is_error = true;
}

static void dlg_playlist_target(mzt_dialog_state *d, const mzt_playlist_info *playlist,
                               const mzt_playlist_track *item) {
    if (playlist != NULL) {
        d->pl_target = *playlist;
        d->pl_target.comment = NULL;
    }
    if (item != NULL) {
        d->pl_item_id = item->item_id;
        cat_copy(d->pl_occurrence, sizeof(d->pl_occurrence), item->occurrence_id);
        cat_copy(d->pl_recording, sizeof(d->pl_recording), item->recording_id);
    }
}

static bool dlg_comment_load_truncated(mzt_dialog_state *d, const char *src_comment, bool src_truncated) {
    const size_t src_len = strlen(src_comment);
    bool truncated = src_truncated;
    bool loaded_ok = false;
    if (src_len > MZT_COMMENT_MAX_BYTES) {
        truncated = true;
        size_t cut = MZT_COMMENT_MAX_BYTES;
        while (cut > 0U && (((unsigned char)src_comment[cut] & 0xC0U) == 0x80U)) --cut;
        char *preview = (char *)malloc(cut + 1U);
        if (preview != NULL) {
            memcpy(preview, src_comment, cut);
            preview[cut] = '\0';
            loaded_ok = p6_text_input_set_text(&d->inputs[0], preview);
            free(preview);
        }
    } else {
        loaded_ok = p6_text_input_set_text(&d->inputs[0], src_comment);
    }
    if (!loaded_ok) {
        truncated = true;
    } else if (!truncated) {
        const char *loaded = p6_text_input_text(&d->inputs[0]);
        if (loaded == NULL || strlen(loaded) != src_len || strcmp(loaded, src_comment) != 0)
            truncated = true;
    }
    return truncated;
}

void mzt_dialogs_open_playlist_add(mzt_ui *ui, const mzt_playlist_info *playlist, const mzt_playlist_track *track,
                                   mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || playlist == NULL || ipc == NULL) return;
    mzt_dialogs_open(ui, MZT_DLG_PLAYLIST_ADD, ipc, win);
    mzt_dialog_state *d = &ui->dlg;
    dlg_playlist_target(d, playlist, track);
    d->pl_edit_match = track != NULL;
    if (track != NULL) {
        if (track->source_text[0] != '\0')
            snprintf(d->pl_context, sizeof(d->pl_context), "Imported as: %s", track->source_text);
        else snprintf(d->pl_context, sizeof(d->pl_context), "Editing: %s", track->track.title);
        if (track->candidate_count > 0U) {
            d->pl_candidates = malloc(track->candidate_count * sizeof(*d->pl_candidates));
            if (d->pl_candidates != NULL) {
                d->pl_candidate_count = track->candidate_count;
                memcpy(d->pl_candidates, track->candidates, d->pl_candidate_count * sizeof(*d->pl_candidates));
            }
        }
    }
    (void)mzt_ipc_playlist_search(ipc, "");
    d->pl_notice_seen = mzt_ipc_get_state(ipc)->playlist_notice_rev;
}

void mzt_dialogs_open_playlist_action(mzt_ui *ui, mzt_playlist_dialog_action action, const mzt_playlist_info *playlist,
                                      const mzt_playlist_track *track, const char *path, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ipc == NULL) return;
    if ((action == MZT_PLAYLIST_DIALOG_EXPORT || action == MZT_PLAYLIST_DIALOG_EDIT_COMMENT) && playlist == NULL) return;
    if (action == MZT_PLAYLIST_DIALOG_MATCHES && (track == NULL || track->recording_id[0] == '\0')) return;
    mzt_dialogs_open(ui, MZT_DLG_PLAYLIST_ACTION, ipc, win);
    mzt_dialog_state *d = &ui->dlg;
    d->pl_action = action;
    dlg_playlist_target(d, playlist, track);
    d->pl_notice_seen = mzt_ipc_get_state(ipc)->playlist_notice_rev;
    if (action == MZT_PLAYLIST_DIALOG_EDIT_COMMENT) {
        const char *src_comment = track == NULL ? mzt_comment_str(playlist->comment) : mzt_comment_str(track->comment);
        const bool src_truncated = track == NULL ? playlist->comment_truncated : track->comment_truncated;
        d->comment_truncated = dlg_comment_load_truncated(d, src_comment, src_truncated);
        if (d->comment_truncated) {
            mzt_dialogs_blur_inputs(ui);
            mzt_sync_text_input_mode(ui, win);
        }
    } else if (action == MZT_PLAYLIST_DIALOG_MATCHES) {
        mzt_dialogs_blur_inputs(ui);
        mzt_sync_text_input_mode(ui, win);
        if (!mzt_ipc_portable_matches(ipc, d->pl_recording))
            dlg_playlist_error(d, "Recording matches require an available Core connection.");
    } else if (path != NULL) {
        (void)p6_text_input_set_text(&d->inputs[0], path);
    }
}

static const char *dlg_playlist_text(const mzt_dialog_state *d) {
    return d->pl_text.data != NULL ? d->pl_text.data : "";
}

static bool dlg_playlist_import(mzt_ui *ui, mzt_ipc *ipc, bool preview) {
    mzt_dialog_state *d = &ui->dlg;
    const char *value = d->pl_source == MZT_PLAYLIST_SOURCE_TEXT
        ? dlg_playlist_text(d) : p6_text_input_text(&d->inputs[0]);
    const char *name = p6_text_input_text(&d->inputs[1]);
    const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
    if (!preview && state != NULL && state->playlist_import.has_result &&
        state->playlist_import.ok && !state->playlist_import.dry_run) return true;
    if (value[0] == '\0') {
        dlg_playlist_error(d, "Enter a playlist source.");
        return true;
    }
    if (!mzt_ipc_playlist_import_source(ipc, d->pl_source, value, name, d->pl_exact_only, preview)) {
        dlg_playlist_error(d, preview ? "Could not preview playlist matches." : "Could not import the playlist.");
    } else {
        d->notice[0] = '\0';
        if (preview) {
            d->pl_first = 0;
            d->pl_selection = 0;
        }
    }
    return true;
}

static const char *playlist_drop_error(const ush_drop_batch *batch, bool *portable) {
    static const char *const formats[] = {
        ".m3u", ".m3u8", ".pls", ".xspf", ".csv", ".txt", ".jsonl", ".ndjson", ".json"
    };
    for (size_t i = 0; i < batch->count; ++i) {
        const char *path = batch->paths[i];
        if (path[0] != '/' || p6_utf8_validate_single_line(path, strlen(path)) != P6_OK)
            return "Drop a local file with a valid path.";
        const char *ext = strrchr(path, '.');
        if (ext && (!strcasecmp(ext, ".mzt") || !strcasecmp(ext, ".mhm") || !strcasecmp(ext, ".mlb"))) {
            *portable = true;
            continue;
        }
        bool supported = false;
        for (size_t j = 0; ext && j < SDL_arraysize(formats); ++j)
            if (!strcasecmp(ext, formats[j])) supported = true;
        if (!supported) return "Unsupported file. Drop a playlist or an MZT, MHM or MLB file.";
    }
    if (batch->count != 1U)
        return *portable ? "Drop one portable file at a time (MZT, MHM or MLB)."
                         : "Drop one playlist at a time to preview its tracks.";
    struct stat info;
    if (stat(batch->paths[0], &info) != 0 || !S_ISREG(info.st_mode) || access(batch->paths[0], R_OK) != 0)
        return "Drop a readable local file.";
    return NULL;
}

bool mzt_dialogs_handle_drop(mzt_ui *ui, const SDL_Event *event, mzt_ipc *ipc, SDL_Window *win, bool workspace) {
    if (!ui || !event || !ipc || !ui->drop.window_id || event->drop.windowID != ui->drop.window_id) return false;
    ush_drop_batch *batch = &ui->drop;
    if (event->type == SDL_EVENT_DROP_BEGIN) {
        ui->drop_refusal = NULL;
        if (ui->drop_notice) mzt_ui_set_notice(ui, NULL);
    } else if (!batch->collecting) {
        return false;
    }

    if (event->type == SDL_EVENT_DROP_TEXT) {
        ush_drop_batch_cancel(batch);
        mzt_ui_set_notice_ex(ui, "Drop a local file. Use Import Playlist for text or URLs.", false, true, 5500);
        ui->drop_notice = true;
        return true;
    }
    const char *previous = ui->drop_refusal;
    if (!workspace || mzt_ui_overlay_active(ui) || ui->view != MZT_VIEW_PLAYLISTS)
        ui->drop_refusal = "Open Playlists and close any dialogs before dropping files.";
    if (event->type == SDL_EVENT_DROP_POSITION) return previous != ui->drop_refusal;

    ush_drop_result result = ush_drop_batch_event(batch, event);
    if (result == USH_DROP_PENDING || result == USH_DROP_CANCELLED) return true;
    if (result == USH_DROP_IGNORED) return false;
    bool portable = false;
    const char *error = ui->drop_refusal;
    if (result == USH_DROP_REJECTED) error = "The file list is invalid or too large.";
    if (result == USH_DROP_COMPLETE && !error) error = playlist_drop_error(batch, &portable);
    if (error) {
        ush_drop_batch_cancel(batch);
        mzt_ui_set_notice_ex(ui, error, false, true, 5500);
        ui->drop_notice = true;
    } else if (result == USH_DROP_COMPLETE) {
        /* Opening an overlay can cancel interaction and release the batch. */
        char path[USH_DROP_MAX_PATH_BYTES];
        memcpy(path, batch->paths[0], strlen(batch->paths[0]) + 1U);
        ush_drop_batch_cancel(batch);
        if (portable) {
            mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE, NULL, NULL, path, ipc, win);
        } else {
            mzt_dialogs_open(ui, MZT_DLG_PLAYLIST_IMPORT, ipc, win);
            (void)p6_text_input_set_text(&ui->dlg.inputs[0], path);
        }
        if (strcmp(p6_text_input_text(&ui->dlg.inputs[0]), path) != 0) {
            mzt_dialogs_close(ui, win);
            mzt_ui_set_notice_ex(ui, "Could not load the dropped path.", true, false, 7500);
        } else if (!portable) {
            (void)dlg_playlist_import(ui, ipc, true);
        }
    }
    return true;
}

void mzt_dialogs_playlist_query_changed(mzt_ui *ui, mzt_ipc *ipc) {
    if (ui == NULL || ipc == NULL) return;
    mzt_dialog_state *d = &ui->dlg;
    d->pl_first = 0;
    d->pl_selection = 0;
    d->notice[0] = '\0';
    if (d->active == MZT_DLG_PLAYLIST_IMPORT) mzt_ipc_playlist_import_clear(ipc);
    else if (d->active == MZT_DLG_PLAYLIST_ADD) {
        d->pl_selection = 0;
        d->pl_notice_seen = mzt_ipc_get_state(ipc)->playlist_notice_rev;
        (void)mzt_ipc_playlist_search(ipc, p6_text_input_text(&d->inputs[0]));
    }
}

static const char *dlg_playlist_format(const mzt_dialog_state *d) {
    static const char *const formats[] = {"m3u8", "csv", "mzt"};
    return formats[d->pl_format];
}

static bool dlg_playlist_operation(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    const char *text = p6_text_input_text(&d->inputs[0]);
    const mzt_playlist_info *target = &d->pl_target;
    const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
    bool ok = false;
    switch (d->pl_action) {
    case MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE:
        ok = mzt_ipc_portable_import(ipc, text, dlg_playlist_text(d));
        break;
    case MZT_PLAYLIST_DIALOG_EXPORT_OBSERVED:
        if (mzt_ipc_observed_export(ipc, d->pl_observed_id, d->pl_observed_revision, text))
            mzt_dialogs_close(ui, win);
        else dlg_playlist_error(d, "Enter an absolute path for a new .mzt file and check the connection.");
        return true;
    case MZT_PLAYLIST_DIALOG_EXPORT:
        if (d->pl_format == 2 && !target->core_id[0]) {
            dlg_playlist_error(d, "Portable playlist export requires a Core playlist.");
            return true;
        }
        ok = d->pl_format == 2 ? mzt_ipc_portable_export(ipc, text, "mzt", target->core_id, d->pl_sharing)
                              : mzt_ipc_playlist_export(ipc, target->id, target->core_id, text, dlg_playlist_format(d));
        break;
    case MZT_PLAYLIST_DIALOG_EXPORT_HISTORY:
        ok = mzt_ipc_portable_export(ipc, text, "mhm", p6_text_input_text(&d->inputs[1]), d->pl_sharing);
        break;
    case MZT_PLAYLIST_DIALOG_EXPORT_LIBRARY:
        ok = mzt_ipc_portable_export(ipc, text, "mlb", "", d->pl_sharing);
        break;
    case MZT_PLAYLIST_DIALOG_EDIT_COMMENT:
        if (d->comment_truncated) {
            dlg_playlist_error(d, "Comment cannot be edited here without altering its text.");
            return true;
        }
        ok = mzt_ipc_playlist_edit_comment(ipc, target->id, target->core_id, d->pl_item_id, d->pl_occurrence, text);
        if (ok) mzt_dialogs_close(ui, win);
        break;
    case MZT_PLAYLIST_DIALOG_MATCHES:
        if (state != NULL && strcmp(state->portable_match_recording, d->pl_recording) == 0
            && d->pl_selection >= 0 && (size_t)d->pl_selection < state->portable_match_count)
            ok = mzt_ipc_portable_match(ipc, d->pl_recording, &state->portable_matches[d->pl_selection]);
        break;
    }
    if (!ok) dlg_playlist_error(d, d->pl_action == MZT_PLAYLIST_DIALOG_MATCHES
        ? "Select an available recording match." : "Check the destination or source and runtime connection.");
    else d->notice[0] = '\0';
    return true;
}

static bool dlg_playlist_choose(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, bool clear) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
    if (state == NULL || (state->conn != MZT_CONN_CONNECTED && state->conn != MZT_CONN_DEMO)) return true;
    const char *path = NULL;
    const size_t index = d->pl_selection >= 0 ? (size_t)d->pl_selection : SIZE_MAX;
    if (!clear) {
        if (index < d->pl_candidate_count) path = d->pl_candidates[index].path;
        else if (index - d->pl_candidate_count < state->playlist_search_count)
            path = state->playlist_search_items[index - d->pl_candidate_count].path;
        if (path == NULL || path[0] == '\0') return true;
    }
    const mzt_playlist_info *target = &d->pl_target;
    if (d->pl_edit_match) {
        if (mzt_ipc_playlist_edit_match(ipc, target->id, target->core_id, d->pl_item_id, d->pl_occurrence, path))
            mzt_dialogs_close(ui, win);
        else dlg_playlist_error(d, "Could not update this playlist match.");
    } else if (path != NULL) {
        if (mzt_ipc_playlist_add_item(ipc, target->id, target->core_id, path)) {
            cat_copy(d->pl_last_added, sizeof(d->pl_last_added), path);
            (void)p6_text_input_set_text(&d->inputs[0], "");
            mzt_dialogs_playlist_query_changed(ui, ipc);
            dlg_focus_input(ui, 0, win);
        } else dlg_playlist_error(d, "Could not add this track.");
    }
    return true;
}

static bool dlg_playlist_multiline_focused(const mzt_dialog_state *d) {
    return (d->active == MZT_DLG_PLAYLIST_IMPORT && d->pl_source == MZT_PLAYLIST_SOURCE_TEXT && d->inputs[0].focused)
        || (d->active == MZT_DLG_PLAYLIST_ACTION && d->pl_action == MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE
            && d->inputs[1].focused);
}

static bool dlg_playlist_multiline_edit(mzt_dialog_state *d, size_t start, size_t end, const char *text, size_t length) {
    mzt_playlist_text *area = &d->pl_text;
    if (area->select_all) { start = 0U; end = area->length; }
    const size_t retained = area->length - (end - start);
    if (length > 1024U * 1024U - retained) {
        dlg_playlist_error(d, "Pasted text is too large.");
        return false;
    }
    const size_t next_len = retained + length;
    char *next = malloc(next_len + 1U);
    if (next == NULL) return false;
    const char *old = dlg_playlist_text(d);
    memcpy(next, old, start);
    memcpy(next + start, text, length);
    memcpy(next + start + length, old + end, area->length - end);
    next[next_len] = '\0';
    free(area->data);
    *area = (mzt_playlist_text){next, next_len, start + length, false};
    return true;
}

static size_t utf8_playlist_previous(const char *text, size_t pos) {
    if (pos > 0U) {
        --pos;
        while (pos > 0U && ((unsigned char)text[pos] & 0xc0U) == 0x80U) --pos;
    }
    return pos;
}

static size_t utf8_playlist_next(const char *text, size_t pos, size_t length) {
    if (pos < length) {
        ++pos;
        while (pos < length && ((unsigned char)text[pos] & 0xc0U) == 0x80U) ++pos;
    }
    return pos;
}

static bool dlg_playlist_multiline_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod, mzt_ipc *ipc) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_playlist_text *text = &d->pl_text;
    const char *data = dlg_playlist_text(d);
    const bool control = (mod & SDL_KMOD_CTRL) != 0;
    const size_t pos = text->caret;
    bool changed = false;
    if (control && key == SDLK_A) text->select_all = true;
    else if (control && (key == SDLK_C || key == SDLK_X)) {
        if (text->select_all && SDL_SetClipboardText(data) && key == SDLK_X)
            changed = dlg_playlist_multiline_edit(d, 0U, text->length, "", 0U);
    } else if (control && key == SDLK_V) {
        char *clipboard = SDL_GetClipboardText();
        if (clipboard != NULL) changed = dlg_playlist_multiline_edit(d, pos, pos, clipboard, strlen(clipboard));
        SDL_free(clipboard);
    } else if (key == SDLK_BACKSPACE) {
        changed = dlg_playlist_multiline_edit(d, utf8_playlist_previous(data, pos), pos, "", 0U);
    } else if (key == SDLK_DELETE) {
        changed = dlg_playlist_multiline_edit(d, pos, utf8_playlist_next(data, pos, text->length), "", 0U);
    } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
        if (control && d->active == MZT_DLG_PLAYLIST_IMPORT) return dlg_playlist_import(ui, ipc, true);
        changed = dlg_playlist_multiline_edit(d, pos, pos, "\n", 1U);
    } else if (key == SDLK_LEFT || key == SDLK_RIGHT) {
        text->caret = key == SDLK_LEFT ? utf8_playlist_previous(data, pos)
                                      : utf8_playlist_next(data, pos, text->length);
        text->select_all = false;
    } else if (key == SDLK_HOME || key == SDLK_END || key == SDLK_UP || key == SDLK_DOWN) {
        size_t start = pos, end = pos;
        while (start > 0U && data[start - 1U] != '\n') --start;
        while (end < text->length && data[end] != '\n') ++end;
        if (key == SDLK_HOME) text->caret = control ? 0U : start;
        else if (key == SDLK_END) text->caret = control ? text->length : end;
        else if (key == SDLK_DOWN && end < text->length) text->caret = end + 1U;
        else if (key == SDLK_UP && start > 0U) {
            --start;
            while (start > 0U && data[start - 1U] != '\n') --start;
            text->caret = start;
        }
        text->select_all = false;
    }
    if (changed) mzt_dialogs_playlist_query_changed(ui, ipc);
    return true;
}

static const mzt_json *workflow_data(const mzt_ipc_state *st, mzt_workflow slot) {
    if (st == NULL || st->workflows[slot].pending) return NULL;
    return st->workflows[slot].data;
}

static const char *workflow_text(const mzt_json *obj, const char *key) {
    return mzt_json_str(mzt_json_get(obj, key), "");
}

static bool annotation_pending(const mzt_dialog_state *d, const mzt_ipc_state *st) {
    return st != NULL && d->annotation_serial != 0U &&
        st->workflows[MZT_WORKFLOW_ANNOTATION].serial == d->annotation_serial &&
        st->workflows[MZT_WORKFLOW_ANNOTATION].pending;
}

static const mzt_json *annotation_reply(const mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (st == NULL || st->conn != MZT_CONN_CONNECTED || !d->annotation_serial ||
        st->workflows[MZT_WORKFLOW_ANNOTATION].serial != d->annotation_serial) return NULL;
    const mzt_json *reply = workflow_data(st, MZT_WORKFLOW_ANNOTATION);
    const char *subject = workflow_text(reply, "recording");
    return mzt_json_bool(mzt_json_get(reply, "ok"), false) &&
        strncmp(subject, "recording_", 10U) == 0 && subject[10] ? reply : NULL;
}

static const char *annotation_value(mzt_ui *ui, const mzt_json *entry, bool rating) {
    const mzt_json *value = mzt_json_get(entry, "value");
    if (value == NULL) return NULL;
    const char *state = workflow_text(entry, "state");
    if (strcmp(state, "erased") == 0) return "Erased";
    if (strcmp(state, "withheld") == 0) return "Withheld";
    if (value->type == MZT_JSON_NULL) return strcmp(state, "cleared") == 0 ? "Cleared" : NULL;
    if (state[0] && strcmp(state, "set") != 0) return NULL;
    if (rating) {
        double score = mzt_json_num(value, -1.0);
        if (score >= 0.0 && score <= 100.0 && score == (int)score)
            return mzt_arena_printf(ui, "%d / 100", (int)score);
    } else {
        const char *pref = mzt_json_str(value, "");
        if (strcmp(pref, "like") == 0) return "Liked";
        if (strcmp(pref, "dislike") == 0) return "Disliked";
        if (strcmp(pref, "neutral") == 0) return "Neutral";
    }
    return NULL;
}

static bool annotation_resolvable(const mzt_json *entry, const char *label) {
    const char *state = workflow_text(entry, "state");
    return label != NULL && (!state[0] || strcmp(state, "set") == 0 || strcmp(state, "cleared") == 0)
        && strcmp(workflow_text(entry, "value"), "neutral") != 0;
}

static bool annotation_complete(const mzt_json *section) {
    const mzt_json *heads = mzt_json_get(section, "heads");
    const mzt_json *values = mzt_json_get(section, "values");
    const mzt_json *conflict = mzt_json_get(section, "conflict");
    if (!heads || heads->type != MZT_JSON_ARRAY || !values || values->type != MZT_JSON_ARRAY ||
        !conflict || conflict->type != MZT_JSON_BOOL || mzt_json_len(heads) != mzt_json_len(values) ||
        (conflict->u.b && mzt_json_len(heads) < 2U)) return false;
    for (size_t i = 0; i < mzt_json_len(heads); ++i) {
        const char *id = mzt_json_str(mzt_json_at(heads, i), "");
        if (!id[0] || strcmp(id, workflow_text(mzt_json_at(values, i), "id")) != 0) return false;
    }
    return true;
}

static const mzt_json *current_radio_workflow_profile(const mzt_json *reply) {
    const mzt_json *profiles = mzt_json_get(reply, "profiles");
    for (size_t i = 0U; i < mzt_json_len(profiles); ++i) {
        const mzt_json *profile = mzt_json_at(profiles, i);
        if (mzt_json_bool(mzt_json_get(profile, "active"), false)) return profile;
    }
    return NULL;
}

static bool workflow_button_ready(const mzt_ipc_state *st) {
    return st != NULL && !st->workflows[MZT_WORKFLOW_ACTION].pending;
}

static const mzt_json *radio_profile_state(const mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (st == NULL) return NULL;
    if (d != NULL && d->radio_action_profiles_serial != 0U &&
        st->workflows[MZT_WORKFLOW_ACTION].serial == d->radio_action_profiles_serial &&
        !st->workflows[MZT_WORKFLOW_ACTION].pending &&
        st->radio_push_rev == d->radio_action_push_rev &&
        mzt_json_get(st->workflows[MZT_WORKFLOW_ACTION].data, "profiles") != NULL) {
        return st->workflows[MZT_WORKFLOW_ACTION].data;
    }
    return workflow_data(st, MZT_WORKFLOW_RADIO_PROFILE);
}

static void radio_close_weight_editor(mzt_ui *ui, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    d->workflow_row = -1;
    d->radio_weight_profile[0] = '\0';
    d->radio_weight_origin = 0.0;
    if (d->inputs[2].focused) {
        p6_text_input_set_focused(&d->inputs[2], false, 0ULL);
        mzt_sync_text_input_mode(ui, win);
    }
    p6_text_input_reset(&d->inputs[2]);
}

static void radio_sync_weight_editor(mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (d->workflow_row < 0) return;
    const mzt_json *result = radio_profile_state(d, st);
    const mzt_json *profile = current_radio_workflow_profile(result);
    const mzt_json *specs = mzt_json_get(result, "weight_specs");
    if (profile == NULL || strcmp(workflow_text(profile, "name"), d->radio_weight_profile) != 0 ||
        (size_t)d->workflow_row >= mzt_json_len(specs)) {
        d->workflow_row = -1;
        d->radio_weight_profile[0] = '\0';
        d->radio_weight_origin = 0.0;
        p6_text_input_set_focused(&d->inputs[2], false, 0ULL);
        p6_text_input_reset(&d->inputs[2]);
        return;
    }
    if (!d->inputs[2].focused) {
        const mzt_json *spec = mzt_json_at(specs, (size_t)d->workflow_row);
        const double value = mzt_json_num(mzt_json_get(mzt_json_get(profile, "weights"), workflow_text(spec, "key")), 0.0);
        if (fabs(value - d->radio_weight_origin) > 1e-9) {
            char text[32];
            snprintf(text, sizeof(text), "%.17g", value);
            (void)p6_text_input_set_text(&d->inputs[2], text);
            d->radio_weight_origin = value;
        }
    }
}

static bool radio_parse_weight_input(const char *input, double minimum, double maximum, double *out) {
    if (input == NULL || out == NULL) return false;
    while (*input == ' ' || *input == '\t') ++input;
    if (*input == '\0') return false;
    char *end = NULL;
    double value = strtod(input, &end);
    if (end == input || !isfinite(value)) return false;
    while (*end == ' ' || *end == '\t') ++end;
    if (*end != '\0' || value < minimum || value > maximum) return false;
    *out = value;
    return true;
}

static bool radio_send_weight_edit(mzt_dialog_state *d, mzt_ipc *ipc, const mzt_ipc_state *st,
                                   const char *profile_name, const char *key, double next) {
    char expected[1212], weight[384], args[2048];
    if (ipc == NULL || st == NULL || !workflow_button_ready(st) ||
        !mzt_json_quote(profile_name, expected, sizeof(expected)) ||
        !mzt_json_quote(key, weight, sizeof(weight))) {
        cat_copy(d->notice, sizeof(d->notice), "Could not save radio weight.");
        d->notice_is_error = true;
        return false;
    }
    snprintf(args, sizeof(args), "{\"action\":\"settings\",\"expected_profile\":%s,\"weights\":{%s:%.17g}}",
             expected, weight, next);
    if (!mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "radio-profile-edit", args)) {
        cat_copy(d->notice, sizeof(d->notice), "Could not save radio weight.");
        d->notice_is_error = true;
        return false;
    }
    d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
    d->notice[0] = '\0';
    d->notice_is_error = false;
    return true;
}

static bool radio_commit_weight_input(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, bool keep_open_on_error) {
    mzt_dialog_state *d = &ui->dlg;
    if (d->active != MZT_DLG_RADIO_CUSTOM || !d->inputs[2].focused || d->workflow_row < 0) return true;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    const mzt_json *result = radio_profile_state(d, st);
    const mzt_json *profile = current_radio_workflow_profile(result);
    const mzt_json *spec = mzt_json_at(mzt_json_get(result, "weight_specs"), (size_t)d->workflow_row);
    if (profile == NULL || spec == NULL || strcmp(workflow_text(profile, "name"), d->radio_weight_profile) != 0) {
        radio_close_weight_editor(ui, win);
        return true;
    }
    const char *key = workflow_text(spec, "key");
    const double current = mzt_json_num(mzt_json_get(mzt_json_get(profile, "weights"), key), 0.0);
    const double minimum = mzt_json_num(mzt_json_get(spec, "minimum"), -1e9);
    const double maximum = mzt_json_num(mzt_json_get(spec, "maximum"), 1e9);
    double next = current;
    if (!radio_parse_weight_input(p6_text_input_text(&d->inputs[2]), minimum, maximum, &next)) {
        cat_copy(d->notice, sizeof(d->notice), "Enter a weight within the supported range.");
        d->notice_is_error = true;
        if (!keep_open_on_error) radio_close_weight_editor(ui, win);
        return false;
    }
    if (fabs(next - current) <= 1e-9) {
        if (d->notice_is_error) {
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        radio_close_weight_editor(ui, win);
        return true;
    }
    if (!radio_send_weight_edit(d, ipc, st, workflow_text(profile, "name"), key, next)) {
        if (!keep_open_on_error) radio_close_weight_editor(ui, win);
        return false;
    }
    radio_close_weight_editor(ui, win);
    return true;
}

static bool radio_revert_focused_input(mzt_ui *ui, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    if (d->inputs[2].focused) {
        radio_close_weight_editor(ui, win);
        if (d->notice_is_error) {
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        return true;
    }
    for (int i = 0; i < 2; ++i) {
        if (d->inputs[i].focused) {
            (void)p6_text_input_clear(&d->inputs[i]);
            p6_text_input_set_focused(&d->inputs[i], false, 0ULL);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
    }
    if (d->radio_delete_pending) {
        d->radio_delete_pending = false;
        return true;
    }
    return false;
}

static bool radio_commit_tuning(mzt_ui *ui, mzt_ipc *ipc, int expl, int batch, int refill,
                                int anchor_idx, bool adventurous) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    expl = SDL_clamp(expl, 0, 100);
    batch = SDL_clamp(batch, 1, RADIO_BATCH_MAX);
    refill = SDL_clamp(refill, 1, 100);
    anchor_idx = SDL_clamp(anchor_idx, 0, ANCHOR_COUNT - 1);
    d->radio_delete_pending = false;
    if (expl == d->radio_exploration &&
        batch == d->radio_batch_size &&
        refill == d->radio_refill_threshold &&
        anchor_idx == d->radio_anchor_idx &&
        adventurous == d->radio_adventurous) {
        return true;
    }
    if (ipc == NULL || st == NULL || (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO)) {
        cat_copy(d->notice, sizeof(d->notice), "Cannot save radio settings while disconnected.");
        d->notice_is_error = true;
        return true;
    }
    if (!d->radio_tuning_pending) {
        d->radio_confirmed_exploration = d->radio_exploration;
        d->radio_confirmed_batch_size = d->radio_batch_size;
        d->radio_confirmed_refill_threshold = d->radio_refill_threshold;
        d->radio_confirmed_anchor_idx = d->radio_anchor_idx;
        d->radio_confirmed_adventurous = d->radio_adventurous;
    }
    if (!mzt_ipc_radio_config_set(ipc, expl, batch, refill, ANCHOR_MODES[anchor_idx], adventurous)) {
        cat_copy(d->notice, sizeof(d->notice), "Could not save radio settings.");
        d->notice_is_error = true;
        return true;
    }
    d->radio_exploration = expl;
    d->radio_batch_size = batch;
    d->radio_refill_threshold = refill;
    d->radio_anchor_idx = anchor_idx;
    d->radio_adventurous = adventurous;
    d->radio_tuning_refresh_needed = false;
    d->notice[0] = '\0';
    d->notice_is_error = false;
    if (st->conn == MZT_CONN_CONNECTED) {
        d->radio_tuning_pending = true;
        d->radio_tuning_saw_stale = false;
        d->radio_pending_exploration = expl;
        d->radio_pending_batch_size = batch;
        d->radio_pending_refill_threshold = refill;
        d->radio_pending_anchor_idx = anchor_idx;
        d->radio_pending_adventurous = adventurous;
        d->radio_tuning_notice_rev = st->dialog_notice_rev;
        d->radio_tuning_push_rev = st->radio_push_rev;
        cat_copy(d->radio_tuning_profile, sizeof(d->radio_tuning_profile), st->radio_cfg.active_profile);
    } else {
        d->radio_tuning_pending = false;
        d->radio_tuning_saw_stale = false;
    }
    return true;
}

static bool radio_commit_shuffle(mzt_ui *ui, mzt_ipc *ipc, int next_lib, int next_radio) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    next_lib = SDL_clamp(next_lib, 0, 100);
    next_radio = SDL_clamp(next_radio, 0, 100);
    d->radio_delete_pending = false;
    if (next_lib == d->library_shuffle_percent && next_radio == d->radio_shuffle_percent) {
        return true;
    }
    if (ipc == NULL || st == NULL || (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO)) {
        cat_copy(d->notice, sizeof(d->notice), "Cannot save shuffle settings while disconnected.");
        d->notice_is_error = true;
        return true;
    }
    if (!mzt_ipc_shuffle_percent(ipc, next_lib, next_radio)) {
        cat_copy(d->notice, sizeof(d->notice), "Could not save shuffle settings.");
        d->notice_is_error = true;
        return true;
    }
    d->library_shuffle_percent = next_lib;
    d->radio_shuffle_percent = next_radio;
    d->notice[0] = '\0';
    d->notice_is_error = false;
    if (st->conn == MZT_CONN_CONNECTED &&
        (st->library_shuffle_percent != next_lib || st->radio_shuffle_percent != next_radio)) {
        d->shuffle_write_pending = true;
        d->shuffle_pending_lib = next_lib;
        d->shuffle_pending_radio = next_radio;
        d->shuffle_notice_seq = st->notice_seq;
    } else {
        d->shuffle_write_pending = false;
    }
    return true;
}

static void request_rating_review(mzt_dialog_state *d) {
    char path[3076], recording[772], split[772], args[4900];
    if (!mzt_json_quote(d->workflow_path, path, sizeof(path)) ||
        !mzt_json_quote(d->workflow_recording, recording, sizeof(recording)) ||
        !mzt_json_quote(d->review_split, split, sizeof(split))) return;
    snprintf(args, sizeof(args), "{\"path\":%s,\"recording\":%s,\"split\":%s,\"before\":%" PRId64 "}",
             path, recording, split, d->review_before);
    (void)mzt_ipc_workflow_request(d->workflow_ipc, MZT_WORKFLOW_RATING_REVIEW, "rating-review-list", args);
}

void mzt_dialogs_open_rating_review(mzt_ui *ui, const char *path, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialogs_open(ui, MZT_DLG_RATING_REVIEW, ipc, win);
    if (path == NULL || !path[0]) return;
    cat_copy(ui->dlg.workflow_path, sizeof(ui->dlg.workflow_path), path);
    request_rating_review(&ui->dlg);
}

static void request_extension_workflow(mzt_dialog_state *d) {
    char id[772], args[790];
    if (!mzt_json_quote(d->workflow_key, id, sizeof(id))) return;
    snprintf(args, sizeof(args), "{\"id\":%s}", id);
    (void)mzt_ipc_workflow_request(d->workflow_ipc, MZT_WORKFLOW_EXTENSION, "extension-management-options", args);
}

void mzt_dialogs_open_extension_workflow(mzt_ui *ui, const char *id, int workflow, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialogs_open(ui, MZT_DLG_EXTENSION_WORKFLOW, ipc, win);
    ui->dlg.extension_workflow = workflow;
    cat_copy(ui->dlg.workflow_key, sizeof(ui->dlg.workflow_key), id);
    request_extension_workflow(&ui->dlg);
}

void mzt_dialogs_open_annotation(mzt_ui *ui, const char *path, const char *connection,
                                 mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialogs_open(ui, MZT_DLG_ANNOTATION_CONFLICT, ipc, win);
    if (path != NULL && path[0] != '\0') {
        cat_copy(ui->dlg.workflow_path, sizeof(ui->dlg.workflow_path), path);
    }
    if (connection != NULL && connection[0] != '\0') {
        cat_copy(ui->dlg.workflow_key, sizeof(ui->dlg.workflow_key), connection);
    }
    ui->dlg.annotation_serial = request_annotation(ipc, path, connection);
}

void mzt_dialogs_confirm_playlist_selection(mzt_ui *ui, mzt_confirm_playlist *items, size_t count,
                                            mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || count == 0U) {
        free(items);
        return;
    }
    mzt_dialogs_confirm(ui, MZT_CONFIRM_DELETE_SELECTION, NULL, ipc, win);
    ui->dlg.confirm_items = items;
    ui->dlg.confirm_count = count;
    snprintf(ui->dlg.confirm_text, sizeof(ui->dlg.confirm_text), "Delete the %zu selected playlists and saved queues?", count);
}

void mzt_dialogs_confirm(mzt_ui *ui, mzt_confirm_action action, const mzt_playlist_info *playlist,
                         mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL) return;
    mzt_dialogs_open(ui, MZT_DLG_CONFIRM_ACTION, ipc, win);
    mzt_dialog_state *d = &ui->dlg;
    d->confirm_action = action;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    d->confirm_connection = st != NULL ? st->connection_generation : 0U;
    d->confirm_id = playlist != NULL ? playlist->id : 0;
    cat_copy(d->workflow_key, sizeof(d->workflow_key), playlist != NULL ? playlist->core_id : "");
    cat_copy(d->confirm_playlist_name, sizeof(d->confirm_playlist_name),
             playlist != NULL ? playlist->name : "");
    d->confirm_track_count = playlist != NULL ? playlist->track_count : -1;
    d->confirm_is_core = playlist != NULL ? playlist->is_core : false;
    d->confirm_remove_selected = false;
    if (action == MZT_CONFIRM_REMOVE_SCROBBLER || action == MZT_CONFIRM_UNENCRYPTED_SCROBBLER) {
        d->confirm_scrobbler = (mzt_scrobbler_dest){0};
        d->confirm_scrobble_rev = st != NULL ? st->scrobble_push_rev : 0U;
        return;
    }
    if (action == MZT_CONFIRM_REMOVE_OLDER) {
        char size[24];
        older_library_size(st != NULL ? &st->older : &(mzt_older_library){0}, size);
        snprintf(d->confirm_text, sizeof(d->confirm_text), "This deletes the databases from before the upgrade (%s) in %s. "
                 "Going back to the older library is not possible afterwards.", size, st != NULL ? st->older.folders : "");
        return;
    }
    if (action == MZT_CONFIRM_DELETE_PLAYLIST) {
        snprintf(d->confirm_text, sizeof(d->confirm_text), "Delete playlist \"%s\"?", playlist != NULL ? playlist->name : "");
    } else {
        cat_copy(d->confirm_text, sizeof(d->confirm_text), action == MZT_CONFIRM_CLEAR_QUEUE
                 ? "Clear all tracks from the current queue?" : "Remove missing tracks from the library?");
    }
}

void mzt_dialogs_open_track_properties_ex(mzt_ui *ui, const char *path, const char *conn_id,
                                          mzt_ipc *ipc, SDL_Window *win) {
    dialogs_open(ui, MZT_DLG_TRACK_PROPERTIES, path, conn_id, ipc, win);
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
        if (!dlg_scrobble_is_lastfm(d)) {
            (void)p6_text_input_set_text(&d->inputs[1],
                                         edit_dest->endpoint[0] ? edit_dest->endpoint : edit_dest->api_root);
        } else {
            (void)p6_text_input_clear(&d->inputs[1]);
        }
        (void)p6_text_input_set_text(&d->inputs[2], edit_dest->username);
        cat_copy(d->scrob_original_endpoint, sizeof(d->scrob_original_endpoint), p6_text_input_text(&d->inputs[1]));
        cat_copy(d->scrob_original_user, sizeof(d->scrob_original_user), edit_dest->username);
        d->scrob_original_known = true;
        dlg_focus_input(ui, dlg_scrobble_is_lastfm(d) ? 1 : SCROB_TOKEN, win);
    }
}

#define SCROB_UNENCRYPTED_RISK "This address is not encrypted. Other people on the network could read your token and listens."

/* The refused address waits for consent until it is edited. */
static bool scrob_needs_consent(const mzt_dialog_state *d) {
    return d->scrob_unencrypted[0] != '\0' &&
        strcmp(d->scrob_unencrypted, p6_text_input_text(&d->inputs[1])) == 0;
}

static int scrob_storage_index(const char *backend) {
    for (int i = 0; i < 3; ++i) {
        if (strcmp(backend, SCROB_BACKENDS[i]) == 0) return i;
    }
    return -1;
}

static const char *scrob_storage_label(const char *backend) {
    const int idx = scrob_storage_index(backend);
    return idx >= 0 ? SCROB_STORAGE_LABELS[idx] : "player settings";
}

/* The last known row, which stays on display while the list refreshes. */
static const mzt_scrobbler_dest *scrob_saved(const mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (st == NULL || !d->scrob_edit_mode) return NULL;
    for (size_t i = 0U; i < st->scrobbler_count; ++i) {
        if (strcmp(st->scrobblers[i].id, d->scrob_edit_id) == 0) return &st->scrobblers[i];
    }
    return NULL;
}

/* The storage that the next save or sign-in uses. It is always the one on display. */
static int scrob_storage(const mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (d->scrob_storage_idx >= 0) return d->scrob_storage_idx;
    const mzt_scrobbler_dest *saved = scrob_saved(d, st);
    const int current = saved != NULL ? scrob_storage_index(saved->storage_backend) : -1;
    if (current >= 0) return current;
    const int fallback = st != NULL && st->ext_vault.loaded ? scrob_storage_index(st->ext_vault.backend) : -1;
    return fallback >= 0 ? fallback : 0;
}

static void scrob_wait(mzt_dialog_state *d, const mzt_ipc_state *st, mzt_scrob_request request) {
    d->scrob_request = request;
    d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
    cat_copy(d->scrob_sent_endpoint, sizeof(d->scrob_sent_endpoint), p6_text_input_text(&d->inputs[1]));
    cat_copy(d->scrob_sent_user, sizeof(d->scrob_sent_user), p6_text_input_text(&d->inputs[2]));
    d->scrob_sent_storage = d->scrob_storage_idx;
    d->scrob_secret_edited = false;
}

static void scrob_finish_request(mzt_ui *ui, const mzt_json *reply, bool ok) {
    mzt_dialog_state *d = &ui->dlg;
    const bool save = d->scrob_request == MZT_SCROB_REQUEST_SAVE;
    const bool disconnect = d->scrob_request == MZT_SCROB_REQUEST_DISCONNECT;
    d->scrob_request = MZT_SCROB_REQUEST_NONE;
    const char *id = workflow_text(reply, "id");
    if (save && !d->scrob_edit_mode && id[0] != '\0') {
        d->scrob_edit_mode = true;
        cat_copy(d->scrob_edit_id, sizeof(d->scrob_edit_id), id);
        cat_copy(d->scrob_original_endpoint, sizeof(d->scrob_original_endpoint), d->scrob_sent_endpoint);
    }
    /* A reply that names the storage reports where the sign-in is now, even with an error. */
    const char *storage = workflow_text(reply, "storage_backend");
    if (storage[0] != '\0' && d->scrob_storage_idx == d->scrob_sent_storage) {
        d->scrob_storage_idx = scrob_storage_index(storage);
    }
    if (save && (ok || storage[0] != '\0')) {
        if (!d->scrob_secret_edited) {
            p6_password_clear(&d->scrob_token_pw);
            p6_password_clear(&d->scrob_api_secret_pw);
        }
        cat_copy(d->scrob_original_endpoint, sizeof(d->scrob_original_endpoint), d->scrob_sent_endpoint);
        cat_copy(d->scrob_original_user, sizeof(d->scrob_original_user), d->scrob_sent_user);
        d->scrob_original_known = true;
    }
    if (save && d->scrob_edit_mode) {
        d->scrob_address_open = strcmp(p6_text_input_text(&d->inputs[1]), d->scrob_original_endpoint) != 0;
        if (d->inputs[0].focused || (d->inputs[1].focused && !scrob_address_shown(d))) {
            dlg_focus_input(ui, dlg_scrobble_is_lastfm(d) ? SCROB_API_SECRET : SCROB_TOKEN, NULL);
        }
    }
    const char *error = workflow_text(reply, "error");
    d->scrob_unencrypted[0] = '\0';
    if (save && strcmp(workflow_text(reply, "code"), MZT_SCROBBLER_NEEDS_CONSENT) == 0) {
        cat_copy(d->scrob_unencrypted, sizeof(d->scrob_unencrypted), d->scrob_sent_endpoint);
        d->notice[0] = '\0';
        d->notice_is_error = false;
        return;
    }
    if (!ok) {
        cat_copy(d->notice, sizeof(d->notice), error[0] ? error : "Request failed.");
    } else if (disconnect) {
        cat_copy(d->notice, sizeof(d->notice), "Disconnected scrobbler credentials.");
        d->scrob_original_user[0] = '\0';
        /* The account name goes with the sign-in. A name typed since then stays. */
        if (strcmp(p6_text_input_text(&d->inputs[2]), d->scrob_sent_user) == 0) {
            (void)p6_text_input_clear(&d->inputs[2]);
        }
    } else if (storage[0] != '\0') {
        snprintf(d->notice, sizeof(d->notice), "%s %s.", save ? "Saved in" : "Moved to", scrob_storage_label(storage));
    } else {
        cat_copy(d->notice, sizeof(d->notice), "Saved.");
    }
    d->notice_is_error = !ok;
    (void)mzt_ipc_fetch_scrobblers(d->workflow_ipc);
}

static void dlg_combo_track_pointer(mzt_dlg_combo_popup *combo, float mx, float my) {
    if (!mzt_point_in_box(mx, my, &combo->rect)) return;
    float y = my - combo->rect.y - 4.0f;
    if (y < 0.0f || y >= combo->rect.height - 8.0f) return;
    int row = (int)floor((y + combo->scroll_y) / 26.0);
    if (row >= 0 && row < combo->count) combo->hover_idx = row;
}

bool mzt_dialogs_tick(mzt_ui *ui, double now_ms) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    mzt_dialog_state *d = &ui->dlg;
    const mzt_ipc_state *st = d->workflow_ipc != NULL ? mzt_ipc_get_state(d->workflow_ipc) : NULL;
    if (d->active == MZT_DLG_RANKING && st != NULL && dlg_ranking_sync_from_ipc(d, st)) {
        return true;
    }
    if (d->active == MZT_DLG_RADIO_CUSTOM && d->radio_tuning_refresh_needed && d->workflow_ipc != NULL) {
        d->radio_tuning_refresh_needed = false;
        (void)mzt_ipc_radio_status(d->workflow_ipc);
    }
    if (d->workflow_serial && st != NULL) {
        const mzt_workflow_reply *reply = &st->workflows[MZT_WORKFLOW_ACTION];
        if (d->scrob_request != MZT_SCROB_REQUEST_NONE && (reply->serial != d->workflow_serial ||
                (reply->pending && st->conn != MZT_CONN_CONNECTED))) {
            d->scrob_request = MZT_SCROB_REQUEST_NONE;
            d->workflow_serial = 0U;
            d->scrob_original_known = false;
            cat_copy(d->notice, sizeof(d->notice),
                     "The player did not answer, so the change may or may not be saved. Check it before you try again.");
            d->notice_is_error = true;
            return true;
        }
        if (reply->serial == d->workflow_serial && !reply->pending) {
            d->workflow_serial = 0U;
            if (d->active == MZT_DLG_SCROBBLE_CREDS && d->scrob_request != MZT_SCROB_REQUEST_NONE) {
                scrob_finish_request(ui, reply->data, mzt_json_bool(mzt_json_get(reply->data, "ok"), false));
                return true;
            }
            if (mzt_json_bool(mzt_json_get(reply->data, "ok"), false)) {
                if (d->active == MZT_DLG_RATING_REVIEW) {
                    const char *split = workflow_text(reply->data, "split");
                    if (split[0]) cat_copy(d->review_split, sizeof(d->review_split), split);
                    d->workflow_subrow = -1;
                    d->notice[0] = '\0';
                    d->notice_is_error = false;
                    request_rating_review(d);
                } else if (d->active == MZT_DLG_DUPLICATE_COPIES) {
                    d->notice[0] = '\0';
                    d->notice_is_error = false;
                    (void)mzt_ipc_workflow_request(d->workflow_ipc, MZT_WORKFLOW_DUPLICATE_COPIES,
                                                    "duplicate-copies-list", "{}");
                } else if (d->active == MZT_DLG_EXTENSION_WORKFLOW) {
                    if (d->extension_workflow == 0) {
                        request_extension_workflow(d);
                        (void)mzt_ipc_fetch_extensions_status(d->workflow_ipc);
                    } else {
                        const mzt_json *slots = mzt_json_get(reply->data, "slots");
                        size_t copied = 0U;
                        for (size_t i = 0; i < mzt_json_len(slots); ++i) {
                            if (strcmp(workflow_text(mzt_json_at(slots, i), "result"), "ok") == 0) ++copied;
                        }
                        snprintf(d->notice, sizeof(d->notice), "Copied %zu of %zu registered credentials.",
                                 copied, mzt_json_len(slots));
                    }
                    d->workflow_row = -1;
                } else if (d->active == MZT_DLG_AUDIO_ANALYSIS) {
                    (void)mzt_ipc_workflow_request(d->workflow_ipc, MZT_WORKFLOW_SEMANTIC_CONFIG,
                                                    "analysis-semantic-config", "{}");
                } else if (d->active == MZT_DLG_RADIO_CUSTOM) {
                    d->notice[0] = '\0';
                    d->notice_is_error = false;
                    if (mzt_json_bool(mzt_json_get(reply->data, "exported"), false)) {
                        cat_copy(d->notice, sizeof(d->notice), "Radio profile exported.");
                    } else {
                        if (mzt_json_get(reply->data, "profiles") != NULL) {
                            d->radio_action_profiles_serial = reply->serial;
                            d->radio_action_push_rev = st->radio_push_rev;
                        }
                        (void)mzt_ipc_radio_profiles_list(d->workflow_ipc);
                    }
                } else if (d->active == MZT_DLG_ANNOTATION_CONFLICT) {
                    d->notice[0] = '\0';
                    d->notice_is_error = false;
                    char recording[772], args[800];
                    if (mzt_json_quote(workflow_text(reply->data, "recording"), recording, sizeof(recording))) {
                        snprintf(args, sizeof(args), "{\"recording\":%s}", recording);
                        d->annotation_serial = mzt_ipc_workflow_request(d->workflow_ipc, MZT_WORKFLOW_ANNOTATION,
                            "personal-annotation-inspect", args) ? st->workflows[MZT_WORKFLOW_ANNOTATION].serial : 0U;
                    }
                }
                return true;
            } else if (d->active == MZT_DLG_RATING_REVIEW ||
                       d->active == MZT_DLG_DUPLICATE_COPIES ||
                       d->active == MZT_DLG_ANNOTATION_CONFLICT ||
                       d->active == MZT_DLG_AUDIO_ANALYSIS || d->active == MZT_DLG_RADIO_CUSTOM) {
                const char *err = workflow_text(reply->data, "error");
                cat_copy(d->notice, sizeof(d->notice), err[0] ? err : "Request failed.");
                d->notice_is_error = true;
                if (d->active == MZT_DLG_RADIO_CUSTOM &&
                    strcmp(workflow_text(reply->data, "code"), "stale-precondition") == 0) {
                    d->workflow_row = -1;
                    d->radio_weight_profile[0] = '\0';
                    d->radio_weight_origin = 0.0;
                    d->radio_action_profiles_serial = 0U;
                    p6_text_input_set_focused(&d->inputs[2], false, 0ULL);
                    p6_text_input_reset(&d->inputs[2]);
                    (void)mzt_ipc_radio_profiles_list(d->workflow_ipc);
                }
                return true;
            }
        }
    }
    if (d->combo.open) {
        if (!mzt_smooth_tick(&d->combo.smooth, &d->combo.scroll_y, d->combo.max_scroll, now_ms)) return false;
        dlg_combo_track_pointer(&d->combo, ui->mouse_x, ui->mouse_y);
        return true;
    }
    return mzt_smooth_tick(&d->smooth, &d->scroll_y, d->max_scroll, now_ms);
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
    if (ui == NULL || (ui->dlg.active != MZT_DLG_SCROBBLE_CREDS && ui->dlg.active != MZT_DLG_MPD_CONFIG)
        || ui->dlg.combo.open) return false;
    return dlg_password_focused(&ui->dlg) >= 0;
}

/* ==================== Shared Drawing Primitives Inside Dialogs ==================== */

typedef struct dlg_chrome_palette {
    uint32_t scrim;
    uint32_t sheet_bg;
    uint32_t chrome_bg;
    uint32_t paper_bg;
    uint32_t field_bg;
    uint32_t field_disabled_bg;
    uint32_t ink;
    uint32_t secondary_ink;
    uint32_t muted_ink;
    uint32_t line;
    uint32_t faint;
    uint32_t field_hover_line;
    uint32_t sheet_border;
    uint32_t shadow_ambient;
    uint32_t shadow_contact;
    uint32_t btn_bg;
    uint32_t btn_hover;
    uint32_t btn_disabled_bg;
    uint32_t btn_disabled_ink;
    uint32_t row_hover;
    uint32_t blue;
    uint32_t accent_ink;
    uint32_t confirm_bg;
    uint32_t confirm_hover;
    uint32_t destruct_bg;
    uint32_t destruct_hover;
    uint32_t destruct_tint;
    uint32_t picked_bg;
    uint32_t pick_light_bg;
    uint32_t focus_ring;
    uint32_t switch_off;
    uint32_t switch_on;
    uint32_t switch_knob;
    uint32_t on_accent;
    uint32_t err_ink;
} dlg_chrome_palette;

typedef enum dlg_btn_tone {
    DLG_BTN_SECONDARY = 0,
    DLG_BTN_PRIMARY,
    DLG_BTN_DESTRUCTIVE,
    DLG_BTN_QUIET,
    DLG_BTN_DESTRUCTIVE_QUIET,
} dlg_btn_tone;

static dlg_chrome_palette dlg_palette(const mzt_theme *th) {
    if (th != NULL && th->is_dark) {
        return (dlg_chrome_palette){
            .scrim = MZT_RGBA(10, 12, 16, 138),
            .sheet_bg = MZT_RGBA(34, 34, 34, 255),
            .chrome_bg = MZT_RGBA(40, 40, 40, 255),
            .paper_bg = MZT_RGBA(48, 48, 48, 255),
            .field_bg = MZT_RGBA(38, 38, 38, 255),
            .field_disabled_bg = MZT_RGBA(42, 42, 44, 255),
            .ink = MZT_RGBA(246, 245, 244, 255),
            .secondary_ink = MZT_RGBA(191, 193, 197, 255),
            .muted_ink = MZT_RGBA(138, 140, 146, 255),
            .line = MZT_RGBA(81, 81, 81, 255),
            .faint = MZT_RGBA(69, 69, 69, 255),
            .field_hover_line = MZT_RGBA(112, 114, 120, 255),
            .sheet_border = MZT_RGBA(255, 255, 255, 28),
            .shadow_ambient = MZT_RGBA(0, 0, 0, 140),
            .shadow_contact = MZT_RGBA(0, 0, 0, 76),
            .btn_bg = MZT_RGBA(69, 69, 69, 255),
            .btn_hover = MZT_RGBA(80, 80, 80, 255),
            .btn_disabled_bg = MZT_RGBA(50, 50, 52, 255),
            .btn_disabled_ink = MZT_RGBA(126, 128, 134, 255),
            .row_hover = MZT_RGBA(255, 255, 255, 14),
            .blue = MZT_RGBA(121, 175, 246, 255),
            .accent_ink = MZT_RGBA(158, 201, 255, 255),
            .confirm_bg = MZT_RGBA(32, 109, 203, 255),
            .confirm_hover = MZT_RGBA(44, 125, 224, 255),
            .destruct_bg = MZT_RGBA(195, 44, 59, 255),
            .destruct_hover = MZT_RGBA(214, 58, 73, 255),
            .destruct_tint = MZT_RGBA(72, 46, 48, 255),
            .picked_bg = MZT_RGBA(52, 78, 108, 255),
            .pick_light_bg = MZT_RGBA(41, 62, 85, 255),
            .focus_ring = MZT_RGBA(121, 175, 246, 76),
            .switch_off = MZT_RGBA(92, 93, 98, 255),
            .switch_on = MZT_RGBA(53, 132, 228, 255),
            .switch_knob = MZT_RGBA(255, 255, 255, 255),
            .on_accent = MZT_RGBA(255, 255, 255, 255),
            .err_ink = MZT_RGBA(252, 133, 142, 255),
        };
    }
    return (dlg_chrome_palette){
        .scrim = MZT_RGBA(21, 25, 32, 102),
        .sheet_bg = MZT_RGBA(249, 248, 247, 255),
        .chrome_bg = MZT_RGBA(246, 245, 244, 255),
        .paper_bg = MZT_RGBA(255, 255, 255, 255),
        .field_bg = MZT_RGBA(255, 255, 255, 255),
        .field_disabled_bg = MZT_RGBA(243, 242, 240, 255),
        .ink = MZT_RGBA(36, 36, 36, 255),
        .secondary_ink = MZT_RGBA(98, 100, 107, 255),
        .muted_ink = MZT_RGBA(134, 136, 142, 255),
        .line = MZT_RGBA(222, 222, 220, 255),
        .faint = MZT_RGBA(236, 235, 233, 255),
        .field_hover_line = MZT_RGBA(186, 186, 184, 255),
        .sheet_border = MZT_RGBA(34, 31, 35, 36),
        .shadow_ambient = MZT_RGBA(17, 21, 28, 66),
        .shadow_contact = MZT_RGBA(23, 32, 50, 34),
        .btn_bg = MZT_RGBA(238, 237, 235, 255),
        .btn_hover = MZT_RGBA(230, 229, 227, 255),
        .btn_disabled_bg = MZT_RGBA(242, 241, 239, 255),
        .btn_disabled_ink = MZT_RGBA(154, 155, 160, 255),
        .row_hover = MZT_RGBA(0, 0, 0, 12),
        .blue = MZT_RGBA(53, 132, 228, 255),
        .accent_ink = MZT_RGBA(23, 92, 177, 255),
        .confirm_bg = MZT_RGBA(32, 109, 203, 255),
        .confirm_hover = MZT_RGBA(21, 93, 181, 255),
        .destruct_bg = MZT_RGBA(195, 44, 59, 255),
        .destruct_hover = MZT_RGBA(163, 27, 43, 255),
        .destruct_tint = MZT_RGBA(255, 241, 239, 255),
        .picked_bg = MZT_RGBA(218, 229, 242, 255),
        .pick_light_bg = MZT_RGBA(234, 242, 252, 255),
        .focus_ring = MZT_RGBA(218, 229, 242, 210),
        .switch_off = MZT_RGBA(189, 190, 191, 255),
        .switch_on = MZT_RGBA(53, 132, 228, 255),
        .switch_knob = MZT_RGBA(255, 255, 255, 255),
        .on_accent = MZT_RGBA(255, 255, 255, 255),
        .err_ink = MZT_RGBA(180, 35, 48, 255),
    };
}

static void dlg_paint_button(mzt_ui *ui, uint32_t elem, const gishur_box *b, const char *label,
                             dlg_btn_tone tone, bool active, bool enabled, bool hov, uint16_t clip) {
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    float r = 7.0f;
    if (b->height * 0.5f < r) {
        r = b->height * 0.5f;
    }
    uint32_t bg = 0U;
    uint32_t bd = 0U;
    uint32_t fg = p.ink;
    uint32_t style = STYLE_SMALL_MEDIUM;

    if (!enabled) {
        bg = tone == DLG_BTN_QUIET ? 0U : p.btn_disabled_bg;
        fg = p.btn_disabled_ink;
    } else if (tone == DLG_BTN_PRIMARY) {
        bg = hov ? p.confirm_hover : p.confirm_bg;
        fg = p.on_accent;
        style = STYLE_SMALL_SEMIBOLD;
    } else if (tone == DLG_BTN_DESTRUCTIVE) {
        bg = hov ? p.destruct_hover : p.destruct_bg;
        fg = p.on_accent;
        style = STYLE_SMALL_SEMIBOLD;
    } else if (active) {
        bg = hov ? p.picked_bg : p.pick_light_bg;
        bd = p.blue;
        fg = p.accent_ink;
        style = STYLE_SMALL_SEMIBOLD;
    } else if (tone == DLG_BTN_DESTRUCTIVE_QUIET) {
        bg = hov ? p.destruct_tint : p.btn_bg;
        bd = hov ? p.err_ink : 0U;
        fg = p.err_ink;
        style = STYLE_SMALL_MEDIUM;
    } else if (tone == DLG_BTN_QUIET) {
        bg = hov ? p.btn_hover : 0U;
        fg = hov ? p.ink : p.secondary_ink;
    } else {
        bg = hov ? p.btn_hover : p.btn_bg;
        fg = p.ink;
    }

    if (bg != 0U) {
        mzt_emit_fill(ui, elem, b, r, bg, clip);
    }
    if (bd != 0U) {
        mzt_emit_border(ui, elem, b, r, 1.0f, bd, clip);
    }
    if (label != NULL && label[0] != '\0') {
        const float max_w = b->width > 12.0f ? (b->width - 10.0f) : b->width;
        const char *disp = mzt_arena_ellipsize(ui, label, max_w, style);
        gishur_box tb = {b->x + 5.0f, b->y, max_w, b->height, gishur_attach_idx_invalid(), 0U};
        if (b->width <= 12.0f) {
            tb = *b;
        }
        mzt_emit_text(ui, elem, &tb, disp, style, fg, true, false, clip);
    }
}

static void dlg_compat_kv_button_ex(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                    const char *label, bool primary, bool active,
                                    bool enabled, bool hov, uint16_t clip) {
    dlg_paint_button(ui, elem, b, label, primary ? DLG_BTN_PRIMARY : DLG_BTN_SECONDARY,
                     active, enabled, hov, clip);
}

static void dlg_emit_section_hdr(mzt_ui *ui, uint32_t elem, float x, float y, float w,
                                 const char *title, uint16_t clip) {
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    gishur_box lb = {x, y, w, 18.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &lb, mzt_arena_ellipsize(ui, title != NULL ? title : "", w, STYLE_BODY_BOLD),
                  STYLE_BODY_BOLD, p.ink, false, false, clip);
}

static void dlg_emit_kv_row(mzt_ui *ui, uint32_t elem, float x, float y, float w, float kw,
                            const char *key, const char *val, uint16_t clip) {
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    gishur_box kb = {x, y, kw, 20.0f, gishur_attach_idx_invalid(), 0U};
    float vw_val = w > kw + 8.0f ? (w - kw - 8.0f) : 40.0f;
    gishur_box vb = {x + kw + 8.0f, y, vw_val, 20.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &kb, mzt_arena_ellipsize(ui, key != NULL ? key : "", kw, STYLE_SMALL),
                  STYLE_SMALL, p.secondary_ink, false, false, clip);
    const char *vstr = (val != NULL && val[0] != '\0') ? val : "-";
    mzt_emit_text(ui, elem, &vb, mzt_arena_ellipsize(ui, vstr, vw_val, STYLE_SMALL_MEDIUM),
                  STYLE_SMALL_MEDIUM, p.ink, false, false, clip);
}

static void dlg_emit_btn_tone(mzt_ui *ui, uint32_t elem, const gishur_box *b, const char *label,
                              dlg_btn_tone tone, bool active, bool enabled, uint16_t clip,
                              int action_id, int index, int aux, bool in_body) {
    bool hov = enabled && !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, b);
    dlg_paint_button(ui, elem, b, label, tone, active, enabled, hov, clip);
    if (in_body) {
        (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_BTN, b, action_id, index, aux,
                                    label, active, enabled);
    } else {
        (void)dlg_hits_push(&ui->dlg, MZT_DHIT_BTN, b, action_id, index, aux,
                            label, active, enabled);
    }
}

static void dlg_emit_btn_ex(mzt_ui *ui, uint32_t elem, const gishur_box *b, const char *label,
                            bool primary, bool active, bool enabled, uint16_t clip,
                            int action_id, int index, int aux, bool in_body) {
    dlg_emit_btn_tone(ui, elem, b, label, primary ? DLG_BTN_PRIMARY : DLG_BTN_SECONDARY,
                      active, enabled, clip, action_id, index, aux, in_body);
}

static void dlg_emit_btn(mzt_ui *ui, uint32_t elem, const gishur_box *b, const char *label,
                         bool primary, bool active, uint16_t clip,
                         int action_id, int index, int aux, bool in_body) {
    dlg_emit_btn_ex(ui, elem, b, label, primary, active, true, clip, action_id, index, aux, in_body);
}

static void dlg_emit_close_btn_tone(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                    const char *label, dlg_btn_tone tone, uint16_t clip) {
    bool hov = !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, b);
    dlg_paint_button(ui, elem, b, label, tone, false, true, hov, clip);
    (void)dlg_hits_push(&ui->dlg, MZT_DHIT_CLOSE, b, DACT_NONE, 0, 0, label, false, true);
}

static void dlg_emit_header_close_btn(mzt_ui *ui, const gishur_box *b) {
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    const bool hov = !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, b);
    const float r = b->height * 0.5f;
    mzt_emit_fill(ui, ID_DLG_CLOSE, b, r, hov ? p.btn_hover : p.btn_bg, 0U);
    const float isz = 10.0f;
    mzt_emit_image_xywh(ui, ID_DLG_CLOSE, MZT_IMG_CLOSE_X,
                        floorf(b->x + (b->width - isz) * 0.5f),
                        floorf(b->y + (b->height - isz) * 0.5f),
                        isz, isz, 0.0f, hov ? p.ink : p.secondary_ink, 0U);
    /* Index 1 keeps header close distinct from footer Close/Cancel (index 0) in ui_access.c. */
    (void)dlg_hits_push(&ui->dlg, MZT_DHIT_CLOSE, b, DACT_NONE, 1, 0, "Close", false, true);
}


static void dlg_count_confirm_selection(const mzt_dialog_state *d, size_t *out_playlists, size_t *out_snaps) {
    size_t pl = 0U;
    size_t sn = 0U;
    for (size_t i = 0U; i < d->confirm_count; ++i) {
        if (d->confirm_items[i].snapshot) {
            sn++;
        } else {
            pl++;
        }
    }
    *out_playlists = pl;
    *out_snaps = sn;
}

static const char *dlg_delete_confirm_title(const mzt_dialog_state *d) {
    if (d->confirm_action == MZT_CONFIRM_DELETE_PLAYLIST) {
        return "Delete playlist?";
    }
    size_t pl = 0U;
    size_t sn = 0U;
    dlg_count_confirm_selection(d, &pl, &sn);
    if (pl > 0U && sn == 0U) {
        return pl == 1U ? "Delete playlist?" : "Delete playlists?";
    }
    if (sn > 0U && pl == 0U) {
        return sn == 1U ? "Delete saved queue?" : "Delete saved queues?";
    }
    return "Delete selected items?";
}

static void dlg_emit_combo(mzt_ui *ui, uint32_t elem, const gishur_box *b, int combo_id,
                           const char *cur_label, bool enabled, uint16_t clip,
                           int action_id, int aux, bool in_body) {
    mzt_dialog_state *d = &ui->dlg;
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    bool open = d->combo.open && d->combo.combo_id == combo_id;
    bool hov = enabled && !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, b);
    if (open) {
        d->combo.anchor = *b;
    }
    const float r = 6.0f;
    if (enabled && open) {
        const gishur_box halo = {
            b->x - 2.0f, b->y - 2.0f, b->width + 4.0f, b->height + 4.0f,
            gishur_attach_idx_invalid(), 0U,
        };
        mzt_emit_fill(ui, elem, &halo, r + 2.0f, p.focus_ring, clip);
    }
    const uint32_t bg = enabled ? p.field_bg : p.field_disabled_bg;
    const uint32_t bd = !enabled ? p.faint : open ? p.blue : hov ? p.field_hover_line : p.line;
    const uint32_t fg = enabled ? p.ink : p.btn_disabled_ink;
    const uint32_t chev_fg = !enabled ? p.btn_disabled_ink : open ? p.accent_ink : p.secondary_ink;
    mzt_emit_fill(ui, elem, b, r, bg, clip);
    mzt_emit_border(ui, elem, b, r, (enabled && open) ? 1.5f : 1.0f, bd, clip);
    float lbl_w = b->width > 30.0f ? (b->width - 28.0f) : 4.0f;
    gishur_box tb = {b->x + 9.0f, b->y, lbl_w, b->height, gishur_attach_idx_invalid(), 0U};
    const char *disp = mzt_arena_ellipsize(ui, cur_label != NULL ? cur_label : "", lbl_w, STYLE_SMALL_MEDIUM);
    mzt_emit_text(ui, elem, &tb, disp, STYLE_SMALL_MEDIUM, fg, false, false, clip);
    mzt_emit_image_xywh(ui, elem, open ? MZT_IMG_CHEVRON_UP : MZT_IMG_CHEVRON_DOWN,
                        b->x + b->width - 18.0f, floorf(b->y + (b->height - 11.0f) * 0.5f),
                        11.0f, 11.0f, 0.0f, chev_fg, clip);
    if (in_body) {
        (void)dlg_hits_push_clipped(d, MZT_DHIT_COMBO, b, action_id, combo_id, aux,
                                    cur_label, open, enabled);
    } else {
        (void)dlg_hits_push(d, MZT_DHIT_COMBO, b, action_id, combo_id, aux,
                            cur_label, open, enabled);
    }
}

static void dlg_emit_compact_stepper(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                     const char *val_str, bool enabled, uint16_t clip,
                                     int dec_action, int inc_action, int idx, bool in_body) {
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    const float r = 6.0f;
    float bw = 26.0f;
    if (bw * 2.0f + 24.0f > b->width) {
        bw = floorf(b->width * 0.25f);
        if (bw < 18.0f) {
            bw = 18.0f;
        }
    }
    const float vw_in = b->width > bw * 2.0f ? (b->width - bw * 2.0f) : 16.0f;
    gishur_box bm = {b->x, b->y, bw, b->height, gishur_attach_idx_invalid(), 0U};
    gishur_box bv = {b->x + bw, b->y, vw_in, b->height, gishur_attach_idx_invalid(), 0U};
    gishur_box bp = {b->x + b->width - bw, b->y, bw, b->height, gishur_attach_idx_invalid(), 0U};
    const bool hov_m = enabled && !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bm);
    const bool hov_p = enabled && !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bp);

    mzt_emit_fill(ui, elem, b, r, enabled ? p.field_bg : p.field_disabled_bg, clip);
    if (hov_m) {
        mzt_emit_fill_xywh(ui, elem, bm.x + 1.0f, bm.y + 1.0f, bm.width - 1.0f, bm.height - 2.0f,
                           r - 1.0f, p.btn_hover, clip);
    }
    if (hov_p) {
        mzt_emit_fill_xywh(ui, elem, bp.x, bp.y + 1.0f, bp.width - 1.0f, bp.height - 2.0f,
                           r - 1.0f, p.btn_hover, clip);
    }
    mzt_emit_fill_xywh(ui, elem, bv.x, b->y + 1.0f, 1.0f, b->height - 2.0f, 0.0f, p.faint, clip);
    mzt_emit_fill_xywh(ui, elem, bp.x, b->y + 1.0f, 1.0f, b->height - 2.0f, 0.0f, p.faint, clip);
    mzt_emit_border(ui, elem, b, r, 1.0f, enabled ? p.line : p.faint, clip);

    const uint32_t fg = enabled ? p.ink : p.btn_disabled_ink;
    mzt_emit_text(ui, elem, &bm, "-", STYLE_SMALL_SEMIBOLD, fg, true, false, clip);
    mzt_emit_text(ui, elem, &bv,
                  mzt_arena_ellipsize(ui, val_str != NULL ? val_str : "", vw_in - 6.0f, STYLE_SMALL_SEMIBOLD),
                  STYLE_SMALL_SEMIBOLD, fg, true, false, clip);
    mzt_emit_text(ui, elem, &bp, "+", STYLE_SMALL_SEMIBOLD, fg, true, false, clip);

    if (in_body) {
        (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_BTN, &bm, dec_action, idx, -1, "-", false, enabled);
        (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_BTN, &bp, inc_action, idx, 1, "+", false, enabled);
    } else {
        (void)dlg_hits_push(&ui->dlg, MZT_DHIT_BTN, &bm, dec_action, idx, -1, "-", false, enabled);
        (void)dlg_hits_push(&ui->dlg, MZT_DHIT_BTN, &bp, inc_action, idx, 1, "+", false, enabled);
    }
}

static inline void dlg_emit_switch(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                            bool checked, bool enabled, uint16_t clip) {
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    const float r = b->height * 0.5f;
    const uint32_t trk = !enabled ? p.btn_disabled_bg : (checked ? p.switch_on : p.switch_off);
    mzt_emit_fill(ui, elem, b, r, trk, clip);
    float ksz = b->height - 4.0f;
    if (ksz < 8.0f) {
        ksz = 8.0f;
    }
    const float kx = checked ? (b->x + b->width - ksz - 2.0f) : (b->x + 2.0f);
    const float ky = b->y + 2.0f;
    const gishur_box knob = {kx, ky, ksz, ksz, gishur_attach_idx_invalid(), 0U};
    if (enabled) {
        mzt_emit_shadow(ui, elem, &knob, ksz * 0.5f, 3.0f, 1.0f, MZT_RGBA(0, 0, 0, 44), clip);
    }
    mzt_emit_fill(ui, elem, &knob, ksz * 0.5f, enabled ? p.switch_knob : p.field_disabled_bg, clip);
}

static void dlg_emit_checkbox_row_ex(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                     const char *label, bool checked, bool enabled, bool hov, uint16_t clip) {
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    const bool has_label = (label != NULL && label[0] != '\0');
    if (enabled && hov && has_label) {
        mzt_emit_fill(ui, elem, b, 6.0f, p.row_hover, clip);
    }
    const float csz = 15.0f;
    const float cx = has_label ? (b->x + 3.0f) : floorf(b->x + (b->width - csz) * 0.5f);
    const float cy = floorf(b->y + (b->height - csz) * 0.5f);
    const uint32_t box_bg = enabled ? (checked ? p.confirm_bg : p.field_bg)
                                    : (checked ? p.picked_bg : p.field_disabled_bg);
    const uint32_t box_bd = enabled ? (checked ? p.confirm_bg : (hov ? p.blue : p.line)) : p.faint;
    const uint32_t chk_fg = enabled ? p.on_accent : p.btn_disabled_ink;
    const uint32_t txt_fg = enabled ? p.ink : p.btn_disabled_ink;
    mzt_emit_fill_xywh(ui, elem, cx, cy, csz, csz, 4.0f, box_bg, clip);
    mzt_emit_border_xywh(ui, elem, cx, cy, csz, csz, 4.0f, 1.0f, box_bd, clip);
    if (checked) {
        mzt_emit_image_xywh(ui, elem, MZT_IMG_CHECK, cx + 2.0f, cy + 2.0f, 11.0f, 11.0f,
                            0.0f, chk_fg, clip);
    }
    if (has_label) {
        const float tx = cx + csz + 8.0f;
        const float tw = (b->x + b->width) > (tx + 4.0f) ? ((b->x + b->width) - tx - 2.0f) : 0.0f;
        if (tw > 4.0f) {
            gishur_box tb = {tx, b->y, tw, b->height, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &tb, mzt_arena_ellipsize(ui, label, tw, STYLE_SMALL_MEDIUM),
                          STYLE_SMALL_MEDIUM, txt_fg, false, false, clip);
        }
    }
}

static void dlg_emit_checkbox_row(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                  const char *label, bool checked, bool hov, uint16_t clip) {
    dlg_emit_checkbox_row_ex(ui, elem, b, label, checked, true, hov, clip);
}


static void dlg_emit_input_field(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                 int slot, const char *placeholder, uint16_t clip) {
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    const bool foc = ui->dlg.inputs[slot].focused;
    if (foc) {
        const gishur_box halo = {
            b->x - 2.0f, b->y - 2.0f, b->width + 4.0f, b->height + 4.0f,
            gishur_attach_idx_invalid(), 0U,
        };
        mzt_emit_fill(ui, elem, &halo, 8.5f, p.focus_ring, clip);
    }
    mzt_emit_text_input(ui, elem, b, &ui->dlg.inputs[slot], placeholder,
                        STYLE_SMALL, 9.0f, 9.0f, 6.5f, clip, &ui->dlg.input_boxes[slot]);
    mzt_emit_border(ui, elem, b, 6.5f, foc ? 1.5f : 1.0f, foc ? p.blue : p.line, clip);
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_TEXT_INPUT, b, DACT_NONE, slot, 0,
                                placeholder, false, true);
}

static void dlg_emit_password_field(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                    const char *placeholder, int slot, uint16_t clip) {
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    mzt_dialog_state *d = &ui->dlg;
    p6_password_field *pw = dlg_password_field(d, slot);
    bool foc = pw->focused;
    if (foc) {
        const gishur_box halo = {
            b->x - 2.0f, b->y - 2.0f, b->width + 4.0f, b->height + 4.0f,
            gishur_attach_idx_invalid(), 0U,
        };
        mzt_emit_fill(ui, elem, &halo, 8.5f, p.focus_ring, clip);
    }
    mzt_emit_fill(ui, elem, b, 6.5f, p.field_bg, clip);
    mzt_emit_border(ui, elem, b, 6.5f, foc ? 1.5f : 1.0f, foc ? p.blue : p.line, clip);
    const float tw = b->width > 18.0f ? (b->width - 18.0f) : 4.0f;
    gishur_box tb = {b->x + 9.0f, b->y, tw, b->height, gishur_attach_idx_invalid(), 0U};
    uint16_t tclip = mzt_push_clip_intersect(ui, &tb, clip);
    if (pw->byte_len == 0U) {
        mzt_emit_text(ui, elem, &tb, placeholder, STYLE_SMALL, p.muted_ink, false, false, tclip);
    } else if (pw->reveal) {
        char tmp[sizeof(d->scrob_token_buf) + 1U];
        size_t n = pw->byte_len;
        if (n > sizeof(tmp) - 1U) {
            n = sizeof(tmp) - 1U;
        }
        memcpy(tmp, pw->backing_buf, n);
        tmp[n] = '\0';
        const char *arena_copy = mzt_arena_printf(ui, "%s", tmp);
        p6_secure_zero(tmp, sizeof(tmp));
        ui->text_arena_has_revealed_secret = true;
        mzt_emit_text(ui, elem, &tb, arena_copy, STYLE_MONO, p.ink, false, false, tclip);
    } else {
        char masked[384];
        size_t mlen = 0U;
        if (p6_password_format_masked(pw, masked, sizeof(masked), &mlen) == P6_OK) {
            mzt_emit_text(ui, elem, &tb, masked, STYLE_BODY, p.ink, false, false, tclip);
        }
    }
    if (foc) {
        float cx = tb.x + 2.0f;
        if (pw->byte_len > 0U) {
            uint32_t gcnt = p6_password_grapheme_count(pw);
            cx += (float)gcnt * 7.2f;
            if (cx > tb.x + tb.width - 2.0f) {
                cx = tb.x + tb.width - 2.0f;
            }
        }
        mzt_emit_fill_xywh(ui, elem, cx, b->y + 5.0f, 1.5f, b->height - 10.0f, 0.0f, p.blue, tclip);
    }
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_PW_INPUT, b, DACT_NONE, slot, 0,
                                placeholder, foc, true);
}

static void dlg_emit_wrapped_2lines(mzt_ui *ui, uint32_t elem, float x, float y, float w,
                                    const char *text, uint32_t style_id, uint32_t col,
                                    float line_h, uint16_t clip, float *out_used_h) {
    if (text == NULL || text[0] == '\0') {
        if (out_used_h != NULL) {
            *out_used_h = 0.0f;
        }
        return;
    }
    size_t len = strlen(text);
    size_t l1 = len, l2 = len;
    if (mzt_wrap_two_lines(ui, text, len, w, style_id, &l1, &l2) && l2 < len) {
        gishur_box b1 = {x, y, w, line_h, gishur_attach_idx_invalid(), 0U};
        gishur_box b2 = {x, y + line_h, w, line_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text_raw(ui, elem, &b1, text, (uint32_t)l1, style_id, col, clip);
        const char *rem = mzt_arena_ellipsize(ui, text + l2, w, style_id);
        mzt_emit_text(ui, elem, &b2, rem, style_id, col, false, false, clip);
        if (out_used_h != NULL) {
            *out_used_h = line_h * 2.0f;
        }
    } else {
        gishur_box b1 = {x, y, w, line_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem, &b1, mzt_arena_ellipsize(ui, text, w, style_id), style_id, col, false, false, clip);
        if (out_used_h != NULL) {
            *out_used_h = line_h;
        }
    }
}

/* All of a text, one line at a time. Without elem it only measures. */
static float dlg_paragraph(mzt_ui *ui, uint32_t *elem, float x, float y, float w, const char *text,
                           uint32_t style_id, uint32_t col, uint16_t clip) {
    const float line_h = 18.0f;
    for (size_t left = strlen(text); left > 0U;) {
        size_t shown = left, next = left;
        (void)mzt_wrap_two_lines(ui, text, left, w, style_id, &shown, &next);
        /* A folder name longer than the line goes on in the next one. */
        if (shown == 0U || mzt_measure_text_w_exact(ui, text, shown, style_id) > w) {
            size_t fits = shown = shown ? shown : left;
            while (fits > 1U && (((unsigned char)text[fits] & 0xC0U) == 0x80U ||
                                 mzt_measure_text_w_exact(ui, text, fits, style_id) > w)) --fits;
            for (shown = fits; shown > fits / 2U && text[shown - 1U] != '/';) --shown;
            next = shown = shown > fits / 2U ? shown : fits;
        }
        if (elem != NULL) {
            gishur_box line = {x, y, w, line_h, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text_raw(ui, (*elem)++, &line, text, (uint32_t)shown, style_id, col, clip);
            (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_INFO, &line, DACT_NONE, (int)*elem, 0,
                                        mzt_arena_printf(ui, "%.*s", (int)shown, text), false, false);
        }
        y += line_h;
        text += next;
        left -= next;
    }
    return y;
}

static void dlg_combo_ensure_visible(mzt_dlg_combo_popup *c, int idx) {
    if (c == NULL || c->count <= 0) {
        return;
    }
    mzt_smooth_cancel(&c->smooth);
    if (idx < 0) {
        idx = 0;
    }
    if (idx >= c->count) {
        idx = c->count - 1;
    }
    double inner_h = (double)c->rect.height - 8.0;
    if (inner_h <= 1.0 || c->max_scroll <= 0.5) {
        c->scroll_y = 0.0;
        return;
    }
    double row_top = (double)idx * 26.0;
    double row_bot = row_top + 26.0;
    if (row_top < c->scroll_y) {
        c->scroll_y = row_top;
    } else if (row_bot > c->scroll_y + inner_h) {
        c->scroll_y = row_bot - inner_h;
    }
    if (c->scroll_y < 0.0) {
        c->scroll_y = 0.0;
    }
    if (c->scroll_y > c->max_scroll) {
        c->scroll_y = c->max_scroll;
    }
}

static void dlg_emit_combo_popup(mzt_ui *ui, float vw, float vh) {
    mzt_dialog_state *d = &ui->dlg;
    if (!d->combo.open || d->combo.count <= 0) {
        return;
    }
    const dlg_chrome_palette p = dlg_palette(ui->theme);
    const float row_h = 26.0f;
    const float pad_y = 4.0f;
    const float margin = 8.0f;

    float pop_w = d->combo.anchor.width;
    if (pop_w < 132.0f) {
        pop_w = 132.0f;
    }
    for (int i = 0; i < d->combo.count; ++i) {
        float lw = mzt_measure_text_w(ui, d->combo.labels[i], STYLE_SMALL) + 40.0f;
        if (lw > pop_w) {
            pop_w = lw;
        }
    }
    if (pop_w > vw - 2.0f * margin) {
        pop_w = vw - 2.0f * margin;
    }

    float content_h = (float)d->combo.count * row_h;
    float desired_h = content_h + pad_y * 2.0f;
    float max_vp_h = vh - 2.0f * margin;
    if (max_vp_h < row_h + pad_y * 2.0f) {
        max_vp_h = row_h + pad_y * 2.0f;
    }

    float below_y = d->combo.anchor.y + d->combo.anchor.height + 3.0f;
    float avail_below = (vh - margin) - below_y;
    float avail_above = (d->combo.anchor.y - 3.0f) - margin;

    float pop_h = desired_h;
    float py = below_y;
    if (desired_h <= avail_below) {
        pop_h = desired_h;
        py = below_y;
    } else if (desired_h <= avail_above) {
        pop_h = desired_h;
        py = d->combo.anchor.y - pop_h - 3.0f;
    } else if (avail_above > avail_below && avail_above >= 110.0f) {
        pop_h = fminf(desired_h, avail_above);
        py = d->combo.anchor.y - pop_h - 3.0f;
    } else if (avail_below >= 110.0f) {
        pop_h = fminf(desired_h, avail_below);
        py = below_y;
    } else {
        pop_h = fminf(desired_h, max_vp_h);
        py = margin;
    }
    if (py < margin) {
        py = margin;
    }
    if (py + pop_h > vh - margin) {
        if (pop_h > vh - 2.0f * margin) {
            pop_h = vh - 2.0f * margin;
            py = margin;
        } else {
            py = (vh - margin) - pop_h;
        }
    }

    float px = d->combo.anchor.x;
    if (px + pop_w > vw - margin) {
        px = vw - pop_w - margin;
    }
    if (px < margin) {
        px = margin;
    }

    float inner_h = pop_h - pad_y * 2.0f;
    if (inner_h < row_h) {
        inner_h = row_h;
    }
    double max_sc = (double)content_h > (double)inner_h + 0.5 ? ((double)content_h - (double)inner_h) : 0.0;
    d->combo.rect = (gishur_box){px, py, pop_w, pop_h, gishur_attach_idx_invalid(), 0U};
    if (max_sc != d->combo.max_scroll) {
        mzt_smooth_cancel(&d->combo.smooth);
    }
    d->combo.max_scroll = max_sc;

    if (d->combo.needs_initial_scroll) {
        d->combo.needs_initial_scroll = false;
        if (max_sc > 0.5) {
            double target = (double)d->combo.selected_idx * (double)row_h - (double)inner_h * 0.4;
            if (target < 0.0) {
                target = 0.0;
            }
            if (target > max_sc) {
                target = max_sc;
            }
            d->combo.scroll_y = target;
        } else {
            d->combo.scroll_y = 0.0;
        }
    }
    if (d->combo.scroll_y < 0.0) {
        d->combo.scroll_y = 0.0;
    }
    if (d->combo.scroll_y > max_sc) {
        d->combo.scroll_y = max_sc;
    }

    mzt_emit_shadow(ui, ID_DLG_COMBO_POPUP, &d->combo.rect, 8.0f, 18.0f, 6.0f, p.shadow_ambient, 0U);
    mzt_emit_shadow(ui, ID_DLG_COMBO_POPUP, &d->combo.rect, 8.0f, 6.0f, 2.0f, p.shadow_contact, 0U);
    mzt_emit_fill(ui, ID_DLG_COMBO_POPUP, &d->combo.rect, 8.0f, p.paper_bg, 0U);
    mzt_emit_border(ui, ID_DLG_COMBO_POPUP, &d->combo.rect, 8.0f, 1.0f, p.line, 0U);

    gishur_box list_vp = {px + 1.0f, py + pad_y, pop_w - 2.0f, inner_h, gishur_attach_idx_invalid(), 0U};
    uint16_t pclip = mzt_push_clip(ui, &list_vp);
    float sb_reserve = (max_sc > 0.5) ? 10.0f : 0.0f;
    float row_w = pop_w - 8.0f - sb_reserve;
    if (row_w < 40.0f) {
        row_w = 40.0f;
    }

    for (int i = 0; i < d->combo.count; ++i) {
        float ry = py + pad_y + (float)i * row_h - (float)d->combo.scroll_y;
        if (ry + row_h < list_vp.y - 1.0f) {
            continue;
        }
        if (ry > list_vp.y + list_vp.height + 1.0f) {
            break;
        }
        gishur_box rb = {px + 4.0f, ry, row_w, row_h, gishur_attach_idx_invalid(), 0U};
        bool ptr_in = mzt_point_in_box(ui->mouse_x, ui->mouse_y, &list_vp) &&
                      mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rb);
        bool hov = (d->combo.hover_idx == i) || ptr_in;
        bool sel = (d->combo.selected_idx == i);
        if (hov) {
            mzt_emit_fill(ui, ID_DLG_COMBO_POPUP, &rb, 5.0f, p.picked_bg, pclip);
        } else if (sel) {
            mzt_emit_fill(ui, ID_DLG_COMBO_POPUP, &rb, 5.0f, p.pick_light_bg, pclip);
        }
        if (sel) {
            mzt_emit_image_xywh(ui, ID_DLG_COMBO_POPUP, MZT_IMG_CHECK,
                                rb.x + 6.0f, floorf(rb.y + (row_h - 11.0f) * 0.5f),
                                11.0f, 11.0f, 0.0f, p.accent_ink, pclip);
        }
        gishur_box tb = {rb.x + 22.0f, rb.y, rb.width - 26.0f, rb.height, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, ID_DLG_COMBO_POPUP, &tb, mzt_arena_ellipsize(ui, d->combo.labels[i], tb.width, STYLE_SMALL),
                      sel ? STYLE_SMALL_SEMIBOLD : STYLE_SMALL, p.ink, false, false, pclip);
    }

    if (max_sc > 0.5) {
        mzt_emit_overlay_scrollbar_ex(ui, &d->combo.sb, &list_vp, d->combo.scroll_y,
                                      max_sc, (double)list_vp.height, ID_DLG_COMBO_POPUP, pclip, true);
    }
}

typedef struct dlg_footer_bar {
    float left_x;
    float right_x;
    float y;
    float h;
    float gap;
    uint16_t clip;
} dlg_footer_bar;

typedef struct dlg_footer_item {
    const char *label;
    float min_w;
    dlg_btn_tone tone;
    bool active;
    bool enabled;
    int action_id;
    int index;
    int aux;
} dlg_footer_item;

static float dlg_footer_measure_w(mzt_ui *ui, const char *label, float min_w) {
    float w = mzt_measure_text_w(ui, label != NULL ? label : "", STYLE_SMALL_MEDIUM) + 24.0f;
    return w > min_w ? ceilf(w) : min_w;
}

static void dlg_footer_emit_left_items(mzt_ui *ui, dlg_footer_bar *fb, uint32_t *elem,
                                       const dlg_footer_item *items, size_t count, float right_reserve) {
    if (count == 0U) {
        return;
    }
    float widths[8] = {0};
    if (count > 8U) {
        count = 8U;
    }
    float total_w = 0.0f;
    for (size_t i = 0U; i < count; ++i) {
        widths[i] = dlg_footer_measure_w(ui, items[i].label, items[i].min_w);
        total_w += widths[i];
    }
    const float limit_x = fb->right_x - right_reserve;
    const float gaps = (count > 1U) ? (float)(count - 1U) * fb->gap : 0.0f;
    const float avail = limit_x - fb->left_x - gaps;
    if (avail <= 24.0f) {
        return;
    }
    if (total_w > avail) {
        const float scale = avail / total_w;
        for (size_t i = 0U; i < count; ++i) {
            widths[i] = floorf(widths[i] * scale);
            if (widths[i] < 24.0f) {
                widths[i] = 24.0f;
            }
        }
    }
    for (size_t i = 0U; i < count; ++i) {
        float w = widths[i];
        if (fb->left_x + w > limit_x) {
            w = limit_x - fb->left_x;
        }
        if (w < 16.0f) {
            break;
        }
        gishur_box box = {fb->left_x, fb->y, w, fb->h, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn_tone(ui, (*elem)++, &box, items[i].label, items[i].tone, items[i].active,
                          items[i].enabled, fb->clip, items[i].action_id, items[i].index, items[i].aux, false);
        fb->left_x += w + fb->gap;
    }
}

static void dlg_footer_emit_close_right(mzt_ui *ui, dlg_footer_bar *fb, uint32_t *elem,
                                        const char *label, dlg_btn_tone tone) {
    const float avail = fb->right_x - fb->left_x;
    float w = dlg_footer_measure_w(ui, label, 74.0f);
    if (w > avail && avail > 16.0f) {
        w = avail;
    }
    gishur_box box = {fb->right_x - w, fb->y, w, fb->h, gishur_attach_idx_invalid(), 0U};
    dlg_emit_close_btn_tone(ui, (*elem)++, &box, label, tone, fb->clip);
    fb->right_x = box.x - fb->gap;
}

static void dlg_footer_emit_btn_right(mzt_ui *ui, dlg_footer_bar *fb, uint32_t *elem,
                                      const char *label, float min_w, dlg_btn_tone tone,
                                      bool enabled, int action_id, int index, int aux) {
    const float avail = fb->right_x - fb->left_x;
    if (avail < 20.0f) {
        return;
    }
    float w = dlg_footer_measure_w(ui, label, min_w);
    if (w > avail) {
        w = avail;
    }
    gishur_box box = {fb->right_x - w, fb->y, w, fb->h, gishur_attach_idx_invalid(), 0U};
    dlg_emit_btn_tone(ui, (*elem)++, &box, label, tone, false, enabled, fb->clip, action_id, index, aux, false);
    fb->right_x = box.x - fb->gap;
}

static void dlg_footer_emit_pair_right(mzt_ui *ui, dlg_footer_bar *fb, uint32_t *elem,
                                       const char *cancel_label, dlg_btn_tone cancel_tone,
                                       const char *primary_label, dlg_btn_tone primary_tone,
                                       bool primary_enabled, int action_id, int index, int aux) {
    float pw = dlg_footer_measure_w(ui, primary_label, 78.0f);
    float cw = dlg_footer_measure_w(ui, cancel_label, 74.0f);
    const float avail = fb->right_x - fb->left_x;
    if (pw + cw + fb->gap > avail && avail > fb->gap + 32.0f) {
        const float scale = (avail - fb->gap) / (pw + cw);
        pw = floorf(pw * scale);
        cw = floorf(cw * scale);
    }
    gishur_box pbox = {fb->right_x - pw, fb->y, pw, fb->h, gishur_attach_idx_invalid(), 0U};
    gishur_box cbox = {pbox.x - fb->gap - cw, fb->y, cw, fb->h, gishur_attach_idx_invalid(), 0U};
    if (cbox.x < fb->left_x) {
        const float shift = fb->left_x - cbox.x;
        cbox.x = fb->left_x;
        if (cbox.width > shift + 16.0f) {
            cbox.width -= shift;
        }
    }
    dlg_emit_close_btn_tone(ui, (*elem)++, &cbox, cancel_label, cancel_tone, fb->clip);
    dlg_emit_btn_tone(ui, (*elem)++, &pbox, primary_label, primary_tone, false, primary_enabled,
                      fb->clip, action_id, index, aux, false);
    fb->right_x = cbox.x - fb->gap;
}

static void dlg_footer_emit_immediate_hint(mzt_ui *ui, const dlg_footer_bar *fb,
                                           const dlg_chrome_palette *pal) {
    const float avail = fb->right_x - fb->left_x;
    if (avail < 110.0f) {
        return;
    }
    gishur_box box = {fb->left_x, fb->y, avail, fb->h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, ID_DLG_FOOTER, &box,
                  mzt_arena_ellipsize(ui, "Changes apply immediately.", avail, STYLE_CAPTION),
                  STYLE_CAPTION, pal->secondary_ink, true, false, fb->clip);
}

/* Route dialog-body checkbox and button helpers to Classic modal primitives in this TU only. */
#define mzt_emit_adwaita_checkbox_row_ex dlg_emit_checkbox_row_ex
#define mzt_emit_adwaita_checkbox_row dlg_emit_checkbox_row
#define mzt_emit_kv_button_ex dlg_compat_kv_button_ex

static bool dlg_str_contains_ci(const char *hay, const char *needle) {
    if (needle == NULL || needle[0] == '\0') return true;
    if (hay == NULL || hay[0] == '\0') return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; ++p) {
        size_t k = 0U;
        while (k < nlen && p[k] != '\0' &&
               tolower((unsigned char)p[k]) == tolower((unsigned char)needle[k])) {
            k++;
        }
        if (k == nlen) return true;
    }
    return false;
}

static bool root_contains(const char *parent, const char *child) {
    size_t len = strlen(parent);
    while (len > 1U && parent[len - 1U] == '/') len--;
    return len != 0U && strncmp(parent, child, len) == 0 &&
        (len == 1U || child[len] == '/' || child[len] == '\0');
}

static const char *root_overlap_warning(const mzt_ipc_state *ipc, size_t index) {
    const mzt_library_root *root = &ipc->lib_roots[index];
    for (size_t i = 0U; i < ipc->lib_root_count; ++i) {
        if (i == index) continue;
        const mzt_library_root *other = &ipc->lib_roots[i];
        if (root_contains(other->path, root->path)) {
            if (root_contains(root->path, other->path)) return "Duplicate root";
            if (root->scan_enabled && other->scan_enabled) return "Covered on rescan";
            return "Nested root";
        }
        if (root_contains(root->path, other->path) && !root->library_enabled && other->library_enabled) {
            return "Child root visible";
        }
    }
    return "";
}

static const int STOP_GRID_MODES[6] = {
    3, /* Minutes */
    2, /* Songs */
    1, /* Current song */
    4, /* Current album */
    5, /* End of queue */
    0, /* Off */
};

static void dlg_player_emit_cover(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                  const gishur_box *b, const char *audio_path, const char *art_key,
                                  const char *explicit_png, const char *display_key,
                                  float radius, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    const bool live = ipc != NULL && ipc->conn == MZT_CONN_CONNECTED;
    const mzt_art_entry *ae = (live && art_key != NULL && art_key[0] != '\0')
        ? mzt_ipc_artwork_entry(ipc, art_key) : NULL;
    const char *png = (explicit_png != NULL && explicit_png[0] != '\0') ? explicit_png : NULL;
    if (png == NULL && ae != NULL && ae->path[0] != '\0') {
        png = ae->path;
    }
    const char *content_id = (png != NULL && ae != NULL && ae->content_id[0] != '\0')
        ? ae->content_id : NULL;
    const uint32_t fallback = th->is_dark
        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK
        : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
    const float sx = ui->scale_x > 0.0f ? ui->scale_x : 1.0f;
    const float sy = ui->scale_y > 0.0f ? ui->scale_y : 1.0f;
    const int phys_px = (int)lroundf(fmaxf(b->width * sx, b->height * sy));
    const char *ident = (display_key != NULL && display_key[0] != '\0') ? display_key : art_key;

    uint32_t slot = fallback;
    if (ui->renderer_mut != NULL) {
        if (live || png != NULL) {
            slot = mzt_icon_bank_resolve_png_presented_ex(&ui->icon_bank, ui->renderer_mut, th,
                                                          png, ident, content_id, false,
                                                          phys_px, NULL, NULL, NULL);
        }
        if (slot == fallback && !live && audio_path != NULL && audio_path[0] != '\0') {
            slot = mzt_icon_bank_resolve_cover_sized(&ui->icon_bank, ui->renderer_mut, th,
                                                     audio_path, art_key, phys_px, NULL, NULL, NULL);
        }
    }

    uint32_t ph_slot = 0U;
    if (slot == fallback && ui->renderer_mut != NULL && ae != NULL && ae->placeholder_len > 0U) {
        ph_slot = mzt_icon_bank_resolve_placeholder(&ui->icon_bank, ui->renderer_mut,
                                                    ae->placeholder_bytes, (size_t)ae->placeholder_len);
    }

    if (slot != fallback) {
        mzt_emit_image_xywh(ui, elem, slot, b->x, b->y, b->width, b->height,
                            radius, MZT_RGBA(255, 255, 255, 255), clip);
    } else if (ph_slot != 0U) {
        mzt_emit_image_xywh(ui, elem, ph_slot, b->x, b->y, b->width, b->height,
                            radius, MZT_RGBA(255, 255, 255, 255), clip);
    } else {
        mzt_emit_fill(ui, elem, b, radius, th->placeholder_bg, clip);
        if (ui->icon_bank.theme_uploaded) {
            mzt_emit_image_xywh(ui, elem, fallback, b->x, b->y, b->width, b->height,
                                radius, MZT_RGBA(255, 255, 255, 255), clip);
        } else {
            float disc = fminf(b->width, b->height) * 0.56f;
            float dx = b->x + (b->width - disc) * 0.5f;
            float dy = b->y + (b->height - disc) * 0.5f;
            mzt_emit_fill_xywh(ui, elem, dx, dy, disc, disc, disc * 0.5f, th->placeholder_disc, clip);
        }
    }
    uint32_t bd = th->is_dark ? MZT_RGBA(255, 255, 255, 24) : MZT_RGBA(0, 0, 0, 26);
    mzt_emit_border(ui, elem, b, radius, 1.0f, bd, clip);
}

static void dlg_stop_emit_mode_icon(mzt_ui *ui, uint32_t elem, int mode,
                                    float cx, float cy, float sz, uint32_t col, uint16_t clip) {
    float x = floorf(cx - sz * 0.5f);
    float y = floorf(cy - sz * 0.5f);
    switch (mode) {
    case 3: { /* Minutes: clock ring + hands */
        float stroke = fmaxf(1.6f, sz * 0.095f);
        mzt_emit_arc_xywh(ui, elem, x, y, sz, sz, stroke, 0.0f, 1.0f, col, clip);
        mzt_emit_fill_xywh(ui, elem, cx - stroke * 0.5f, y + sz * 0.24f, stroke, sz * 0.30f,
                           stroke * 0.5f, col, clip);
        mzt_emit_fill_xywh(ui, elem, cx - stroke * 0.5f, cy - stroke * 0.5f, sz * 0.25f, stroke,
                           stroke * 0.5f, col, clip);
        break;
    }
    case 2: /* Songs */
        mzt_emit_image_xywh(ui, elem, MZT_IMG_MUSIC_NOTE, x, y, sz, sz, 0.0f, col, clip);
        break;
    case 1: /* Current song */
        mzt_emit_image_xywh(ui, elem, MZT_IMG_DISC, x, y, sz, sz, 0.0f, col, clip);
        break;
    case 4: /* Current album */
        mzt_emit_image_xywh(ui, elem, MZT_IMG_NAV_LIBRARY, x, y, sz, sz, 0.0f, col, clip);
        break;
    case 5: /* End of queue */
        mzt_emit_image_xywh(ui, elem, MZT_IMG_NAV_QUEUE, x, y, sz, sz, 0.0f, col, clip);
        break;
    case 0: /* Off: circle with diagonal slash */
    default: {
        float stroke = fmaxf(1.6f, sz * 0.095f);
        mzt_emit_arc_xywh(ui, elem, x, y, sz, sz, stroke, 0.0f, 1.0f, col, clip);
        float span = sz * 0.52f;
        float x0 = cx - span * 0.5f;
        float y0 = cy - span * 0.5f;
        for (int i = 0; i <= 8; ++i) {
            float t = (float)i / 8.0f;
            mzt_emit_fill_xywh(ui, elem, x0 + span * t - stroke * 0.5f,
                               y0 + span * t - stroke * 0.5f,
                               stroke, stroke, stroke * 0.5f, col, clip);
        }
        break;
    }
    }
}

static void dlg_props_emit_copy_icon(mzt_ui *ui, uint32_t elem,
                                     float cx, float cy, uint32_t col, uint32_t bg, uint16_t clip) {
    gishur_box back = {floorf(cx - 5.0f), floorf(cy - 6.0f), 9.0f, 10.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box front = {floorf(cx - 2.0f), floorf(cy - 3.0f), 9.0f, 10.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_border(ui, elem, &back, 2.0f, 1.3f, col, clip);
    mzt_emit_fill(ui, elem, &front, 2.0f, bg, clip);
    mzt_emit_border(ui, elem, &front, 2.0f, 1.3f, col, clip);
}

static const char *dlg_stop_primary_label(mzt_ui *ui, int mode, int value) {
    if (mode == 0) return "Clear setting";
    if (mode == 3) {
        if (value <= 0) return "Set stop timer";
        return value == 1 ? "Stop after 1 minute" : mzt_arena_printf(ui, "Stop after %d minutes", value);
    }
    if (mode == 2) {
        if (value <= 0) return "Set stop point";
        return value == 1 ? "Stop after 1 song" : mzt_arena_printf(ui, "Stop after %d songs", value);
    }
    return "Set stop point";
}

static int dlg_stop_cycle_mode(int current, int dir, bool active) {
    int pos = 0;
    for (int i = 0; i < 6; ++i) {
        if (STOP_GRID_MODES[i] == current) {
            pos = i;
            break;
        }
    }
    for (int step = 1; step <= 6; ++step) {
        int idx = (pos + (dir >= 0 ? step : (6 - step))) % 6;
        int mode = STOP_GRID_MODES[idx];
        if (mode != 0 || active) return mode;
    }
    return current;
}

static float dlg_stop_emit_songbar(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem,
                                   float bx, float y, float bw, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    const bool has_track = mzt_ipc_has_active_track(ipc);
    const float art_sz = 46.0f;
    gishur_box art = {bx, y, art_sz, art_sz, gishur_attach_idx_invalid(), 0U};

    if (has_track) {
        char dkey[48];
        snprintf(dkey, sizeof(dkey), "\x1f" "current:%llu", (unsigned long long)ipc->current_artwork_generation);
        const char *akey = ipc->conn == MZT_CONN_CONNECTED ? "__current__"
            : (ipc->current_artwork_key[0] ? ipc->current_artwork_key : ipc->current_album);
        dlg_player_emit_cover(ui, ipc, (*elem)++, &art, ipc->current_path, akey,
                              ipc->current_artwork_path, dkey, 5.0f, bclip);
    } else {
        dlg_player_emit_cover(ui, ipc, (*elem)++, &art, "", "", NULL, "", 5.0f, bclip);
    }

    char dur_s[32] = "";
    float dur_w = 0.0f;
    if (has_track && ipc->duration_sec > 0.01) {
        mzt_format_duration(ipc->duration_sec, dur_s);
        dur_w = mzt_measure_text_w(ui, dur_s, STYLE_SMALL) + 8.0f;
        gishur_box db = {bx + bw - dur_w, y + 13.0f, dur_w, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, (*elem)++, &db, dur_s, STYLE_SMALL, th->text_secondary, false, true, bclip);
    }

    float tx = bx + art_sz + 12.0f;
    float tw = bw - art_sz - 12.0f - (dur_w > 0.0f ? dur_w + 6.0f : 0.0f);
    if (tw < 60.0f) tw = 60.0f;
    const char *title = has_track
        ? (ipc->current_title[0] ? ipc->current_title : "Current song")
        : "No track playing";
    const char *sub = "";
    if (has_track) {
        if (ipc->current_artist[0] && ipc->current_album[0]) {
            sub = mzt_arena_printf(ui, "%s \xC2\xB7 %s", ipc->current_artist, ipc->current_album);
        } else {
            sub = ipc->current_artist[0] ? ipc->current_artist : ipc->current_album;
        }
    } else {
        sub = "Stop condition applies when playback is active";
    }
    gishur_box tb = {tx, y + 4.0f, tw, 20.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, (*elem)++, &tb, mzt_arena_ellipsize(ui, title, tw, STYLE_TITLE),
                  STYLE_TITLE, th->text_primary, false, false, bclip);
    if (sub[0] != '\0') {
        gishur_box sb = {tx, y + 24.0f, tw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, (*elem)++, &sb, mzt_arena_ellipsize(ui, sub, tw, STYLE_SMALL),
                      STYLE_SMALL, th->text_secondary, false, false, bclip);
    }
    return y + art_sz + 14.0f;
}

static float dlg_stop_emit_grid(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem,
                                float bx, float y, float bw, int midx, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    const float gap = 8.0f;
    const float tile_w = floorf((bw - gap * 2.0f) / 3.0f);
    const float tile_h = 56.0f;
    const bool active_timer = ipc != NULL && ipc->stop_after_active;

    for (int i = 0; i < 6; ++i) {
        int col_i = i % 3;
        int row_i = i / 3;
        int mode = STOP_GRID_MODES[i];
        float tx = bx + (float)col_i * (tile_w + gap);
        float tw = (col_i == 2) ? (bx + bw - tx) : tile_w;
        float ty = y + (float)row_i * (tile_h + gap);
        gishur_box tile = {tx, ty, tw, tile_h, gishur_attach_idx_invalid(), 0U};
        bool enabled = (mode != 0) || active_timer;
        bool sel = (mode == midx);
        bool hov = enabled && !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &tile);

        uint32_t bg = !enabled ? (th->is_dark ? th->window_base : MZT_RGBA(243, 242, 241, 255))
                    : sel ? th->album_card_selected
                    : (hov ? th->row_alt : th->surface_content);
        uint32_t bd = !enabled ? th->border_subtle
                    : (sel || hov) ? th->accent : th->border_subtle;
        uint32_t fg = !enabled ? th->text_muted
                    : sel ? th->info_text : th->text_primary;
        uint32_t icon_col = !enabled ? th->text_muted
                          : sel ? th->info_text : th->text_primary;

        mzt_emit_fill(ui, *elem, &tile, 7.0f, bg, bclip);
        mzt_emit_border(ui, *elem, &tile, 7.0f, sel ? 1.5f : 1.0f, bd, bclip);
        dlg_stop_emit_mode_icon(ui, *elem, mode, tx + tw * 0.5f, ty + 20.0f, 18.0f, icon_col, bclip);
        gishur_box lbl = {tx + 4.0f, ty + 34.0f, tw - 8.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, (*elem)++, &lbl, STOP_COND_LABELS[mode],
                      sel ? STYLE_SMALL_SEMIBOLD : STYLE_SMALL_MEDIUM, fg, true, false, bclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &tile, DACT_STOP_MODE, mode, 0,
                                    STOP_COND_LABELS[mode], sel, enabled);
    }
    return y + tile_h * 2.0f + gap + 14.0f;
}

static void dlg_stop_emit_numeric_panel(mzt_ui *ui, uint32_t *elem, float rx, float y, float rw,
                                        int midx, int limit, int value, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    const float step_y = y + 14.0f;
    const float step_h = 30.0f;
    const float btn_w = rw < 180.0f ? 28.0f : 34.0f;
    gishur_box dec = {rx, step_y, btn_w, step_h, gishur_attach_idx_invalid(), 0U};
    gishur_box field = {rx + btn_w + 4.0f, step_y, rw - (btn_w + 4.0f) * 2.0f, step_h,
                        gishur_attach_idx_invalid(), 0U};
    gishur_box inc = {rx + rw - btn_w, step_y, btn_w, step_h, gishur_attach_idx_invalid(), 0U};

    const bool dec_en = value > 1;
    const bool inc_en = value > 0 && value < limit;
    const bool dec_hov = dec_en && !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &dec);
    const bool inc_hov = inc_en && !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &inc);
    mzt_emit_kv_button_ex(ui, (*elem)++, &dec, "-", false, false, dec_en, dec_hov, bclip);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &dec, DACT_STOP_VAL_DEC, 0, -1,
                                midx == 3 ? "Decrease minutes" : "Decrease songs", false, dec_en);

    dlg_emit_input_field(ui, (*elem)++, &field, 0, midx == 3 ? "Minutes" : "Songs", bclip);
    if (value == 0) {
        mzt_emit_border(ui, *elem, &field, 4.0f, 1.5f, th->err_text, bclip);
    }

    mzt_emit_kv_button_ex(ui, (*elem)++, &inc, "+", false, false, inc_en, inc_hov, bclip);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &inc, DACT_STOP_VAL_INC, 0, 1,
                                midx == 3 ? "Increase minutes" : "Increase songs", false, inc_en);

    static const int MIN_PRESETS[4] = {15, 30, 60, 120};
    static const char *const MIN_LABELS[4] = {"15", "30", "1 hr", "2 hr"};
    static const char *const MIN_ACCESS[4] = {"15 minutes", "30 minutes", "1 hour", "2 hours"};
    static const int SONG_PRESETS[4] = {1, 3, 5, 10};
    static const char *const SONG_LABELS[4] = {"1", "3", "5", "10"};
    static const char *const SONG_ACCESS[4] = {"1 song", "3 songs", "5 songs", "10 songs"};
    const int *pvals = midx == 3 ? MIN_PRESETS : SONG_PRESETS;
    const char *const *plbls = midx == 3 ? MIN_LABELS : SONG_LABELS;
    const char *const *paccs = midx == 3 ? MIN_ACCESS : SONG_ACCESS;

    const float py = step_y + step_h + 8.0f;
    const float ph = 26.0f;
    const float pgap = 6.0f;
    const float pw = floorf((rw - pgap * 3.0f) / 4.0f);
    for (int p = 0; p < 4; ++p) {
        float px = rx + (float)p * (pw + pgap);
        float w_use = (p == 3) ? (rx + rw - px) : pw;
        gishur_box pb = {px, py, w_use, ph, gishur_attach_idx_invalid(), 0U};
        bool active = (value == pvals[p]);
        bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &pb);
        uint32_t pbg = active ? th->tab_active_bg : (hov ? th->btn_hover : th->btn_normal);
        uint32_t pbd = active ? th->tab_active_border : th->border_subtle;
        uint32_t pfg = active ? th->info_text : th->text_primary;
        mzt_emit_fill(ui, *elem, &pb, 5.0f, pbg, bclip);
        mzt_emit_border(ui, *elem, &pb, 5.0f, 1.0f, pbd, bclip);
        mzt_emit_text(ui, (*elem)++, &pb, plbls[p],
                      active ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM, pfg, true, false, bclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &pb, DACT_STOP_PRESET, pvals[p], midx,
                                    paccs[p], active, true);
    }

    gishur_box hint = {rx, py + ph + 6.0f, rw, 16.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, (*elem)++, &hint, mzt_arena_printf(ui, "Whole numbers from 1 to %d", limit),
                  STYLE_CAPTION, value > 0 ? th->text_muted : th->err_text, false, false, bclip);
}

static void dlg_stop_emit_summary_panel(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem,
                                        float rx, float y, float rw, int midx, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    const bool has_track = mzt_ipc_has_active_track(ipc);
    const char *headline = "Keep playing";
    const char *desc = "Clear the current stop condition.";
    if (midx == 1) {
        headline = (has_track && ipc->current_title[0])
            ? mzt_arena_printf(ui, "Finish \"%s\"", ipc->current_title)
            : "Finish current song";
        if (has_track && ipc->duration_sec > 0.01) {
            double rem = ipc->duration_sec - ipc->elapsed_sec;
            if (rem < 0.0) rem = 0.0;
            char rem_s[32];
            mzt_format_duration(rem, rem_s);
            desc = mzt_arena_printf(ui, "%s left in this song", rem_s);
        } else {
            desc = "Stop when the current song finishes.";
        }
    } else if (midx == 4) {
        headline = (has_track && ipc->current_album[0])
            ? mzt_arena_printf(ui, "Finish %s", ipc->current_album)
            : "Finish current album";
        desc = "Stop at the album boundary.";
    } else if (midx == 5) {
        headline = "Finish the queue";
        desc = "Stop when the queue finishes.";
    }
    gishur_box hb = {rx, y + 34.0f, rw, 22.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, (*elem)++, &hb, mzt_arena_ellipsize(ui, headline, rw, STYLE_BODY_BOLD),
                  STYLE_BODY_BOLD, th->text_primary, false, false, bclip);
    float used_h = 0.0f;
    dlg_emit_wrapped_2lines(ui, (*elem)++, rx, y + 57.0f, rw, desc, STYLE_SMALL,
                            th->text_secondary, 17.0f, bclip, &used_h);
}

static float dlg_stop_emit_figure(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem,
                                  float bx, float y, float bw, int midx, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    const int limit = stop_limit(midx);
    const int value = stop_value(&ui->dlg);
    const float card_h = 112.0f;
    gishur_box card = {bx, y, bw, card_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, *elem, &card, 9.0f, th->surface_content, bclip);
    mzt_emit_border(ui, (*elem)++, &card, 9.0f, 1.0f, th->border_subtle, bclip);

    const float ring_sz = 74.0f;
    const float ring_x = bx + 15.0f;
    const float ring_y = y + floorf((card_h - ring_sz) * 0.5f);
    uint32_t track_col = th->is_dark ? th->border_subtle : th->hairline_dark;
    mzt_emit_arc_xywh(ui, *elem, ring_x, ring_y, ring_sz, ring_sz, 5.0f, 0.0f, 1.0f, track_col, bclip);

    float sweep = 0.0f;
    if (midx == 3) {
        sweep = value > 0 ? fminf(1.0f, (float)value / 60.0f) : 0.0f;
    } else if (midx == 2) {
        sweep = value > 0 ? fminf(1.0f, (float)value / 10.0f) : 0.0f;
    } else if (midx == 1) {
        if (mzt_ipc_has_active_track(ipc) && ipc->duration_sec > 0.01) {
            double rem = ipc->duration_sec - ipc->elapsed_sec;
            if (rem < 0.0) rem = 0.0;
            sweep = (float)fmin(1.0, fmax(0.05, rem / ipc->duration_sec));
        } else {
            sweep = 0.35f;
        }
    } else if (midx == 4 || midx == 5) {
        sweep = 1.0f;
    }
    if (sweep > 0.001f) {
        mzt_emit_arc_xywh(ui, *elem, ring_x, ring_y, ring_sz, ring_sz, 5.0f, 0.0f, sweep, th->accent, bclip);
    }

    if (limit > 0) {
        const char *num_s = value > 0 ? mzt_arena_printf(ui, "%d", value) : "-";
        const char *unit_s = midx == 3 ? "min" : (value == 1 ? "song" : "songs");
        gishur_box nb = {ring_x + 8.0f, ring_y + 18.0f, ring_sz - 16.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box ub = {ring_x + 8.0f, ring_y + 41.0f, ring_sz - 16.0f, 16.0f, gishur_attach_idx_invalid(), 0U};
        uint32_t num_style = value >= 1000 ? STYLE_TITLE : STYLE_METRIC_VAL;
        mzt_emit_text(ui, *elem, &nb, num_s, num_style, value > 0 ? th->text_primary : th->err_text,
                      true, false, bclip);
        mzt_emit_text(ui, (*elem)++, &ub, unit_s, STYLE_CAPTION, th->text_secondary, true, false, bclip);
    } else {
        uint32_t ic = midx == 0 ? th->text_secondary : th->info_text;
        dlg_stop_emit_mode_icon(ui, (*elem)++, midx, ring_x + ring_sz * 0.5f,
                                ring_y + ring_sz * 0.5f, 24.0f, ic, bclip);
    }

    const float rx = ring_x + ring_sz + 16.0f;
    const float rw = (bx + bw - 14.0f) - rx;
    if (limit > 0) {
        dlg_stop_emit_numeric_panel(ui, elem, rx, y, rw, midx, limit, value, bclip);
    } else {
        dlg_stop_emit_summary_panel(ui, ipc, elem, rx, y, rw, midx, bclip);
    }
    return y + card_h;
}

static void dlg_props_format_sample_rate(int hz, char out[24]) {
    if (hz <= 0) {
        cat_copy(out, 24U, "-");
        return;
    }
    if (hz >= 1000) {
        if (hz % 1000 == 0) {
            snprintf(out, 24U, "%d kHz", hz / 1000);
        } else if (hz % 100 == 0) {
            snprintf(out, 24U, "%.1f kHz", (double)hz / 1000.0);
        } else {
            snprintf(out, 24U, "%.2f kHz", (double)hz / 1000.0);
        }
        return;
    }
    snprintf(out, 24U, "%d Hz", hz);
}

static void dlg_props_format_codec(const char *codec, char out[32]) {
    if (codec == NULL || codec[0] == '\0') {
        cat_copy(out, 32U, "-");
        return;
    }
    size_t n = strlen(codec);
    if (n <= 6U) {
        for (size_t i = 0U; i < n && i < 31U; ++i) {
            out[i] = (char)toupper((unsigned char)codec[i]);
        }
        out[n < 31U ? n : 31U] = '\0';
        return;
    }
    cat_copy(out, 32U, codec);
}

static float dlg_props_emit_facts_card(mzt_ui *ui, const mzt_track *tr, uint32_t *elem,
                                       float bx, float y, float bw, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    const float card_h = 54.0f;
    gishur_box card = {bx, y, bw, card_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, *elem, &card, 9.0f, th->surface_content, bclip);
    mzt_emit_border(ui, (*elem)++, &card, 9.0f, 1.0f, th->border_subtle, bclip);

    char fmt_s[32];
    char sr_s[24];
    char dur_s[32] = "-";
    dlg_props_format_codec(tr->codec, fmt_s);
    dlg_props_format_sample_rate(tr->sample_rate_hz, sr_s);
    if (tr->duration_sec > 0.01) {
        mzt_format_duration(tr->duration_sec, dur_s);
    }
    const char *bd_s = tr->bit_depth > 0 ? mzt_arena_printf(ui, "%d bit", tr->bit_depth) : "-";

    const char *labels[4] = {"Format", "Bit depth", "Sample rate", "Length"};
    const char *values[4] = {fmt_s, bd_s, sr_s, dur_s};
    const float col_w = bw / 4.0f;

    for (int i = 0; i < 4; ++i) {
        float cx = bx + (float)i * col_w;
        float cw = (i == 3) ? (bx + bw - cx) : col_w;
        if (i > 0) {
            mzt_emit_fill_xywh(ui, *elem, floorf(cx), y + 10.0f, 1.0f, card_h - 20.0f,
                               0.0f, th->border_subtle, bclip);
        }
        gishur_box lb = {cx + 4.0f, y + 8.0f, cw - 8.0f, 16.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box vb = {cx + 4.0f, y + 25.0f, cw - 8.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, *elem, &lb, labels[i], STYLE_CAPTION, th->text_secondary, true, false, bclip);
        mzt_emit_text(ui, (*elem)++, &vb, mzt_arena_ellipsize(ui, values[i], cw - 8.0f, STYLE_TITLE),
                      STYLE_TITLE, th->text_primary, true, false, bclip);
    }
    return y + card_h + 14.0f;
}

static float dlg_props_emit_path_card(mzt_ui *ui, const char *path, uint32_t *elem,
                                      float bx, float y, float bw, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    const float card_h = 38.0f;
    gishur_box card = {bx, y, bw, card_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, *elem, &card, 8.0f, th->surface_content, bclip);
    mzt_emit_border(ui, (*elem)++, &card, 8.0f, 1.0f, th->border_subtle, bclip);

    mzt_emit_image_xywh(ui, *elem, MZT_IMG_DOCUMENT, bx + 11.0f, y + 11.0f, 16.0f, 16.0f,
                        0.0f, th->text_secondary, bclip);

    const float btn_sz = 26.0f;
    gishur_box cbtn = {bx + bw - btn_sz - 6.0f, y + 6.0f, btn_sz, btn_sz, gishur_attach_idx_invalid(), 0U};
    const bool has_path = path != NULL && path[0] != '\0';
    const bool hov = has_path && !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbtn);
    uint32_t cbg = hov ? th->btn_hover : th->surface_content;
    if (hov) {
        mzt_emit_fill(ui, *elem, &cbtn, 6.0f, cbg, bclip);
    }
    dlg_props_emit_copy_icon(ui, *elem, cbtn.x + btn_sz * 0.5f, cbtn.y + btn_sz * 0.5f,
                             has_path ? (hov ? th->text_primary : th->text_secondary) : th->text_muted,
                             cbg, bclip);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &cbtn, DACT_PROPS_COPY_PATH, 0, 0,
                                "Copy file path", false, has_path);

    const float px = bx + 34.0f;
    const float pw = (cbtn.x - 8.0f) - px;
    gishur_box pb = {px, y + 9.0f, pw > 40.0f ? pw : 40.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
    const char *pstr = has_path ? path : "-";
    mzt_emit_text(ui, (*elem)++, &pb, mzt_arena_ellipsize(ui, pstr, pb.width, STYLE_SMALL),
                  STYLE_SMALL, th->text_primary, false, false, bclip);
    return y + card_h + 16.0f;
}

static float dlg_props_emit_flags_card(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_track_details *td,
                                       uint32_t *elem, float bx, float y, float bw, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    const bool show_skip = ipc != NULL && ipc->conn == MZT_CONN_DEMO;
    const struct {
        const char *label;
        bool checked;
        int action;
        bool visible;
    } rows[4] = {
        {"Skip this track automatically", td->skip, DACT_PROPS_FLAG_SKIP, show_skip},
        {"Never play on radio", td->never_radio, DACT_PROPS_FLAG_NEVER_RADIO, true},
        {"Favorite track", td->favorite, DACT_PROPS_FLAG_FAVORITE, true},
        {"Do not learn from this track", td->no_learn, DACT_PROPS_FLAG_NO_LEARN, true},
    };
    int count = 0;
    for (int i = 0; i < 4; ++i) {
        if (rows[i].visible) ++count;
    }
    const float row_h = 34.0f;
    const float card_h = (float)count * row_h;

    dlg_emit_section_hdr(ui, (*elem)++, bx, y, bw, "Flags", bclip);
    y += 22.0f;

    gishur_box card = {bx, y, bw, card_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, *elem, &card, 9.0f, th->surface_content, bclip);
    mzt_emit_border(ui, (*elem)++, &card, 9.0f, 1.0f, th->border_subtle, bclip);

    float ry = y;
    int drawn = 0;
    for (int i = 0; i < 4; ++i) {
        if (!rows[i].visible) continue;
        if (drawn > 0) {
            mzt_emit_fill_xywh(ui, *elem, bx + 12.0f, ry, bw - 24.0f, 1.0f, 0.0f, th->border_subtle, bclip);
        }
        gishur_box row = {bx + 1.0f, ry, bw - 2.0f, row_h, gishur_attach_idx_invalid(), 0U};
        gishur_box lb = {bx + 12.0f, ry + 5.0f, bw - 64.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box sw = {bx + bw - 48.0f, ry + 7.0f, 36.0f, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, *elem, &lb, rows[i].label, STYLE_SMALL, th->text_primary, false, false, bclip);
        mzt_emit_adwaita_switch(ui, (*elem)++, &sw, rows[i].checked, false, bclip);
        (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_TOGGLE, &row, rows[i].action, 0, 0,
                                    rows[i].label, rows[i].checked, true);
        ry += row_h;
        ++drawn;
    }
    return y + card_h + 14.0f;
}

static float dlg_props_emit_hero(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_track_details *td,
                                 uint32_t *elem, float bx, float y, float bw, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    const mzt_track *tr = &td->track;
    const float art_sz = 84.0f;
    gishur_box art = {bx, y, art_sz, art_sz, gishur_attach_idx_invalid(), 0U};

    char artk[384];
    mzt_format_track_art_key(tr->artwork_key, tr->ext_id, tr->ext_connection_id, tr->ext_artwork_ref,
                             tr->ext_artwork_sha256, tr->path, tr->listing_id,
                             tr->recording_id, tr->release_id, artk);
    const char *path = d->props_path[0] ? d->props_path : td->path;
    const bool matches_current = mzt_ipc_has_active_track(ipc) &&
        strcmp(path, ipc->current_path) == 0 &&
        strcmp(tr->ext_connection_id, ipc->current_ext_connection_id) == 0;
    char cur_dkey[48] = "";
    const char *explicit_png = NULL;
    const char *akey = artk;
    const char *dkey = artk;
    if (matches_current) {
        snprintf(cur_dkey, sizeof(cur_dkey), "\x1f" "current:%llu",
                 (unsigned long long)ipc->current_artwork_generation);
        explicit_png = ipc->current_artwork_path;
        if (ipc->conn == MZT_CONN_CONNECTED) akey = "__current__";
        dkey = cur_dkey;
    }
    dlg_player_emit_cover(ui, ipc, (*elem)++, &art, tr->path[0] ? tr->path : path,
                          akey, explicit_png, dkey, 6.0f, bclip);

    const float hx = bx + art_sz + 16.0f;
    const float hw = bw - art_sz - 16.0f;
    const char *title = tr->title[0] ? tr->title : "Track";
    const char *sub = (tr->artist[0] && tr->album[0])
        ? mzt_arena_printf(ui, "%s \xC2\xB7 %s", tr->artist, tr->album)
        : (tr->artist[0] ? tr->artist : tr->album);

    gishur_box tb = {hx, y + 4.0f, hw, 24.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, (*elem)++, &tb, mzt_arena_ellipsize(ui, title, hw, STYLE_MONOGRAM),
                  STYLE_MONOGRAM, th->text_primary, false, false, bclip);
    if (sub[0] != '\0') {
        gishur_box sb_sub = {hx, y + 30.0f, hw, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, (*elem)++, &sb_sub, mzt_arena_ellipsize(ui, sub, hw, STYLE_BODY),
                      STYLE_BODY, th->text_secondary, false, false, bclip);
    }

    const float star_y = y + 54.0f;
    gishur_box sb = {hx, star_y, 118.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_stars_row(ui, (*elem)++, sb.x + 4.0f, sb.y + 12.0f, td->effective_rating,
                       22.0f, 17.0f, false, true, bclip);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_STARS, &sb, DACT_PROPS_STAR_RATE, 0, 0,
                                "Rating", false, true);
    float hero_bottom = y + art_sz;
    gishur_box clb = {sb.x + sb.width + 10.0f, star_y, 88.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
    if (clb.x + clb.width > bx + bw) {
        clb.x = hx;
        clb.y = star_y + 28.0f;
        if (clb.y + clb.height > hero_bottom) hero_bottom = clb.y + clb.height;
    }
    dlg_emit_btn(ui, (*elem)++, &clb, "Clear rating", false, false, bclip, DACT_PROPS_STAR_CLEAR, 0, 0, true);

    return hero_bottom + 16.0f;
}

static float dlg_props_emit_tags_card(mzt_ui *ui, const mzt_track_details *td, uint32_t *elem,
                                      float bx, float y, float bw, uint16_t bclip) {
    if (td->tag_count == 0U) return y;
    const mzt_theme *th = ui->theme;
    const gishur_box vp = ui->dlg.body_rect;
    const float row_h = 24.0f;
    const float card_h = (float)td->tag_count * row_h + 8.0f;

    dlg_emit_section_hdr(ui, (*elem)++, bx, y, bw, "All File Tags", bclip);
    y += 22.0f;

    gishur_box card = {bx, y, bw, card_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, *elem, &card, 9.0f, th->surface_content, bclip);
    mzt_emit_border(ui, (*elem)++, &card, 9.0f, 1.0f, th->border_subtle, bclip);

    float ry = y + 4.0f;
    for (size_t i = 0U; i < td->tag_count; ++i) {
        if (ry + row_h >= vp.y - 2.0f && ry <= vp.y + vp.height + 2.0f) {
            if (i > 0U) {
                mzt_emit_fill_xywh(ui, *elem, bx + 12.0f, ry, bw - 24.0f, 1.0f, 0.0f, th->border_subtle, bclip);
            }
            dlg_emit_kv_row(ui, (*elem)++, bx + 12.0f, ry + 2.0f, bw - 24.0f, 112.0f,
                            td->tags[i].key, td->tags[i].value, bclip);
        }
        ry += row_h;
    }
    return y + card_h + 10.0f;
}

static void rdlg_emit_progress_bar(mzt_ui *ui, uint32_t *elem, float x, float y, float w, float h,
                                   float frac, uint16_t clip);

/* What the page says about each phase and how far the phases before it reach. */
static const struct {
    const char *name, *label;
    float from, to;
} UPGRADE_PHASES[] = {
    {"check", "Checking your library", 0.00f, 0.03f},
    {"copy", "Copying your library", 0.03f, 0.20f},
    {"migrate", "Preparing the copy", 0.20f, 0.28f},
    {"convert", "Converting songs, ratings and history", 0.28f, 0.60f},
    {"write", "Writing the new library", 0.60f, 0.85f},
    {"verify", "Checking the new library", 0.85f, 0.96f},
    {"switch", "Opening the new library", 0.96f, 0.99f},
    {"clean", "Finishing", 0.99f, 1.00f},
};

const char *mzt_library_upgrade_title(const mzt_library_upgrade *u) {
    return !u->state[0] ? mzt_dialog_title(MZT_DLG_LIBRARY_UPGRADE) : !strcmp(u->state, "running") ? "Upgrading your library"
        : !strcmp(u->state, "closed") ? "Your library could not be opened" : "Your library was not upgraded";
}

static const char *upgrade_advice(const mzt_library_upgrade *u) {
    if (!strcmp(u->state, "closed"))
        return u->older_library
            ? "You can open the older library for now. Muzaiten asks again at the next start. Nothing is deleted."
            : "Nothing was deleted. Close this window to quit.";
    if (!strcmp(u->state, "failed"))
        return "Your older library is open and works as before. This version of Muzaiten does not try again by itself. "
               "A newer version does.";
    if (!strcmp(u->reason, "space") || !strcmp(u->reason, "disk-full"))
        return "Your older library is open and works as before. Free some space on that disk and start Muzaiten again.";
    if (!strcmp(u->reason, "busy"))
        return "Your older library is open and works as before. Close other programs that use it and start Muzaiten again.";
    return "Your older library is open and works as before. Muzaiten tries again at the next start.";
}

/* Without elem it only measures. Returns the end of the body. */
static float upgrade_body(mzt_ui *ui, const mzt_library_upgrade *u, uint32_t *elem, float x, float y, float w,
                          uint16_t clip) {
    const mzt_theme *th = ui->theme;
    if (strcmp(u->state, "running")) {
        const char *what = strcmp(u->state, "failed") ? u->detail : mzt_arena_printf(ui, "What went wrong: %s", u->detail);
        y = dlg_paragraph(ui, elem, x, y, w, what, STYLE_SMALL, th->text_primary, clip) + 10.0f;
        return dlg_paragraph(ui, elem, x, y, w, upgrade_advice(u), STYLE_SMALL, th->text_secondary, clip);
    }
    size_t phase = 0U;
    while (phase + 1U < sizeof(UPGRADE_PHASES) / sizeof(*UPGRADE_PHASES) && strcmp(UPGRADE_PHASES[phase].name, u->phase))
        ++phase;
    if (strcmp(UPGRADE_PHASES[phase].name, u->phase)) phase = 0U;
    const float within = u->total > 0 ? (float)fmin(u->done / u->total, 1.0) : 0.0f;
    const float whole = UPGRADE_PHASES[phase].from + within * (UPGRADE_PHASES[phase].to - UPGRADE_PHASES[phase].from);
    if (elem != NULL) {
        gishur_box line = {x, y, w, 20.0f, gishur_attach_idx_invalid(), 0U}, label = line;
        label.width -= 44.0f; /* The percentage ends the line. */
        mzt_emit_text(ui, (*elem)++, &label, mzt_arena_ellipsize(ui, UPGRADE_PHASES[phase].label, label.width, STYLE_SMALL_BOLD), STYLE_SMALL_BOLD, th->text_primary, false, false, clip);
        mzt_emit_text(ui, (*elem)++, &line, mzt_arena_printf(ui, "%d%%", (int)(whole * 100.0f)), STYLE_SMALL,
                      th->text_secondary, false, true, clip);
        (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_INFO, &line, DACT_NONE, 0, 0, UPGRADE_PHASES[phase].label, false, false);
        rdlg_emit_progress_bar(ui, elem, x, y + 28.0f, w, 6.0f, whole, clip);
    }
    y += 50.0f;
    y = dlg_paragraph(ui, elem, x, y, w, "Playing waits until the library is ready. This happens once.",
                      STYLE_SMALL, th->text_primary, clip) + 4.0f;
    return dlg_paragraph(ui, elem, x, y, w, "Your old library stays as it is. You can close the window at any time. The next start opens or finishes it.",
                         STYLE_SMALL, th->text_secondary, clip);
}

static void dlg_desired_size(mzt_ui *ui, const mzt_ipc_state *ipc, float *out_w, float *out_h) {
    const mzt_dialog_state *d = &ui->dlg;
    float w = 600.0f;
    float h = 440.0f;
    switch (d->active) {
    case MZT_DLG_OBSERVED_EDIT:
    case MZT_DLG_REMOTE_PUSH:
        w = 680.0f; h = 560.0f; break;
    case MZT_DLG_PLAYBACK_PROFILE:
        w = 640.0f; h = 604.0f; break;
    case MZT_DLG_STOP_AFTER:
        w = 424.0f; h = 414.0f; break;
    case MZT_DLG_PLAYBACK_RESUME:
        w = 490.0f; h = (ipc != NULL && ipc->playback_resume.available) ? 410.0f : 380.0f; break;
    case MZT_DLG_CONFIRM_ACTION:
        if (d->confirm_action == MZT_CONFIRM_REMOVE_SCROBBLER) {
            w = 480.0f; h = 268.0f;
        } else if (d->confirm_action == MZT_CONFIRM_REMOVE_OLDER) {
            w = 460.0f;
            h = 164.0f + dlg_paragraph(ui, NULL, 0.0f, 0.0f, w - 28.0f, d->confirm_text, STYLE_SMALL, 0U, 0U);
        } else if (d->confirm_action == MZT_CONFIRM_UNENCRYPTED_SCROBBLER) {
            w = 480.0f; h = 236.0f;
        } else if (d->confirm_action == MZT_CONFIRM_DELETE_PLAYLIST ||
                   d->confirm_action == MZT_CONFIRM_DELETE_SELECTION) {
            w = 416.0f; h = 198.0f;
        } else {
            w = 440.0f; h = 176.0f;
        }
        break;
    case MZT_DLG_PLAYLIST_METADATA:
        w = 480.0f; h = 250.0f; break;
    case MZT_DLG_PANEL_ORDER:
        w = 430.0f; h = mzt_kb_has_explicit_focus_order(&ui->kb) ? 416.0f : 384.0f; break;
    case MZT_DLG_COLUMN_OPTIONS:
        w = 600.0f; h = 434.0f; break;
    case MZT_DLG_ARTWORK_CACHE:
        w = 520.0f; h = 334.0f; break;
    case MZT_DLG_KEYBINDINGS:
        w = 780.0f; h = 556.0f; break;
    case MZT_DLG_SOURCE_DIRS:
        w = 780.0f; h = (d->src_tab == 0 && d->src_add_open) ? 486.0f : 450.0f; break;
    case MZT_DLG_GENRE_CURATION:
        w = 940.0f; h = 452.0f; break;
    case MZT_DLG_SCROBBLE_CREDS:
        w = 500.0f; h = 460.0f; break;
    case MZT_DLG_RATING_REVIEW:
        w = 540.0f; h = 468.0f; break;
    case MZT_DLG_DUPLICATE_COPIES:
        w = 580.0f; h = 468.0f; break;
    case MZT_DLG_ANNOTATION_DETAILS:
        w = 620.0f; h = 464.0f; break;
    case MZT_DLG_ANNOTATION_CONFLICT:
        w = 560.0f; h = 448.0f; break;
    case MZT_DLG_TRACK_PROPERTIES:
        w = 500.0f; h = 620.0f; break;
    case MZT_DLG_TRACK_INFO_CFG:
        w = 620.0f; h = 524.0f; break;
    case MZT_DLG_TASTE_PROFILE:
        w = 468.0f; h = 320.0f; break;
    case MZT_DLG_RANKING:
        w = 700.0f; h = 482.0f; break;
    case MZT_DLG_RADIO_CUSTOM:
        w = 548.0f; h = 488.0f; break;
    case MZT_DLG_LINK_ROOTS:
        w = 700.0f; h = d->link_add_open ? 420.0f : 366.0f; break;
    case MZT_DLG_CHECKPOINT_RESTORE:
        w = 760.0f; h = 480.0f; break;
    case MZT_DLG_LEGACY_ADOPTION:
        w = 520.0f; h = 264.0f; break;
    case MZT_DLG_LIBRARY_UPGRADE:
        w = 500.0f; h = upgrade_body(ui, &ipc->upgrade, NULL, 0.0f, 0.0f, w - 40.0f, 0U) + (upgrade_has_footer(ipc) ? 118.0f : 74.0f); break;
    case MZT_DLG_PLAYLIST_IMPORT:
        w = 744.0f; h = 464.0f; break;
    case MZT_DLG_PLAYLIST_ADD:
        w = 656.0f; h = 436.0f; break;
    case MZT_DLG_PLAYLIST_ACTION:
        w = 636.0f;
        h = d->pl_action == MZT_PLAYLIST_DIALOG_MATCHES ? 376.0f : 320.0f;
        break;
    case MZT_DLG_SEMANTIC_SEARCH:
        w = 760.0f; h = 456.0f; break;
    case MZT_DLG_AUDIO_ANALYSIS:
        w = 548.0f; h = 432.0f; break;
    default:
        break;
    }
    *out_w = w;
    *out_h = h;
}

/* ==================== Dialog Frame Builder (All 21 Dialogs) ==================== */

static gishur_box playlist_box(float x, float y, float w, float h) {
    return (gishur_box){x, y, w, h, gishur_attach_idx_invalid(), 0U};
}

static float dlg_emit_delete_playlist_body(mzt_ui *ui, uint32_t *elem, float bx, float y,
                                           float bw, uint16_t clip) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    gishur_box icon_bg = playlist_box(bx + 2.0f, y + 6.0f, 42.0f, 42.0f);
    uint32_t danger_fg = th->is_dark ? MZT_RGBA(252, 133, 142, 255) : MZT_RGBA(180, 35, 48, 255);
    mzt_emit_fill(ui, (*elem)++, &icon_bg, 21.0f, th->err_bg, clip);
    mzt_emit_image_xywh(ui, (*elem)++, MZT_IMG_TRASH, icon_bg.x + 11.0f, icon_bg.y + 11.0f,
                        20.0f, 20.0f, 0.0f, danger_fg, clip);

    float tx = icon_bg.x + icon_bg.width + 14.0f;
    float tw = fmaxf(80.0f, bx + bw - tx);
    const char *heading = NULL;
    const char *detail = NULL;
    if (d->confirm_action == MZT_CONFIRM_DELETE_PLAYLIST) {
        heading = d->confirm_playlist_name[0] != '\0' ? d->confirm_playlist_name : "Selected playlist";
        if (d->confirm_track_count > 1) {
            detail = mzt_arena_printf(ui,
                "This removes the playlist and its saved order. All %d songs stay in your library.",
                d->confirm_track_count);
        } else if (d->confirm_track_count == 1) {
            detail = "This removes the playlist and its saved order. The song stays in your library.";
        } else {
            detail = "This removes the playlist and its saved order. Songs in your library are not affected.";
        }
    } else {
        size_t pl = 0U;
        size_t sn = 0U;
        dlg_count_confirm_selection(d, &pl, &sn);
        if (pl > 0U && sn > 0U) {
            heading = mzt_arena_printf(ui, "%zu playlist%s and %zu saved queue%s",
                                       pl, pl == 1U ? "" : "s", sn, sn == 1U ? "" : "s");
            detail = "This removes the selected playlists and saved queues. Songs in your library stay intact.";
        } else if (pl > 0U) {
            heading = mzt_arena_printf(ui, "%zu selected playlist%s", pl, pl == 1U ? "" : "s");
            detail = "This removes the selected playlists and their saved order. Songs in your library stay intact.";
        } else {
            heading = mzt_arena_printf(ui, "%zu saved queue%s", sn, sn == 1U ? "" : "s");
            detail = "This removes the selected saved queues. Songs in your library stay intact.";
        }
    }

    float cur_y = y + 4.0f;
    gishur_box hb = playlist_box(tx, cur_y, tw, 22.0f);
    mzt_emit_text(ui, (*elem)++, &hb, mzt_arena_ellipsize(ui, heading, tw, STYLE_HEADING),
                  STYLE_HEADING, th->text_primary, false, false, clip);
    cur_y += 26.0f;

    float desc_h = 0.0f;
    dlg_emit_wrapped_2lines(ui, (*elem)++, tx, cur_y, tw, detail, STYLE_SMALL,
                            th->text_secondary, 19.0f, clip, &desc_h);
    cur_y += desc_h + 8.0f;
    return cur_y > (icon_bg.y + icon_bg.height + 8.0f) ? cur_y : (icon_bg.y + icon_bg.height + 8.0f);
}

static void dlg_emit_playlist_line(mzt_ui *ui, uint32_t elem, const gishur_box *rect, const char *text,
                                   uint32_t color, uint16_t clip) {
    mzt_emit_text(ui, elem, rect, mzt_arena_ellipsize(ui, text, rect->width, STYLE_SMALL),
                  STYLE_SMALL, color, false, false, clip);
}

static void dlg_emit_playlist_multiline(mzt_ui *ui, uint32_t elem, gishur_box box, int slot,
                                        const char *placeholder, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_playlist_text *area = &d->pl_text;
    const bool focus = d->inputs[slot].focused;
    mzt_emit_fill(ui, elem, &box, 6.0f, th->input_bg, clip);
    mzt_emit_border(ui, elem, &box, 6.0f, focus ? 1.5f : 1.0f, focus ? th->accent : th->btn_border, clip);
    d->input_boxes[slot] = box;
    if (dlg_hits_push_clipped(d, MZT_DHIT_TEXT_INPUT, &box, DACT_NONE, slot, 0,
            placeholder, false, true)) d->hits[d->hit_count - 1].multiline = true;
    const uint16_t area_clip = mzt_push_clip_intersect(ui, &box, clip);
    const char *text = dlg_playlist_text(d);
    size_t caret_line = area->caret;
    while (caret_line > 0U && text[caret_line - 1U] != '\n') --caret_line;
    size_t start = caret_line;
    for (int lines = 0; start > 0U && lines < 3; ++lines) {
        --start;
        while (start > 0U && text[start - 1U] != '\n') --start;
    }
    float y = box.y + 5.0f;
    if (area->length == 0U) {
        const gishur_box line = playlist_box(box.x + 9.0f, y, box.width - 18.0f, 18.0f);
        dlg_emit_playlist_line(ui, elem, &line, placeholder, th->text_muted, area_clip);
    }
    for (; y + 17.0f <= box.y + box.height && start <= area->length; y += 18.0f) {
        const size_t length = strcspn(text + start, "\n");
        const gishur_box line = playlist_box(box.x + 9.0f, y, box.width - 18.0f, 18.0f);
        if (area->select_all && focus) mzt_emit_fill(ui, elem, &line, 0.0f, th->row_selected, area_clip);
        if (length > 0U)
            dlg_emit_playlist_line(ui, elem, &line, mzt_arena_printf(ui, "%.*s", (int)length, text + start),
                                   th->text_primary, area_clip);
        if (focus && !area->select_all && start == caret_line) {
            const char *prefix = mzt_arena_printf(ui, "%.*s", (int)(area->caret - start), text + start);
            const float cx = line.x + fminf(mzt_measure_text_w(ui, prefix, STYLE_SMALL), line.width - 2.0f);
            mzt_emit_fill_xywh(ui, elem, cx, line.y + 2.0f, 1.5f, 14.0f, 0.0f, th->accent, area_clip);
        }
        start += length + 1U;
    }
}

static uint32_t dlg_pl_warn_bg(const mzt_theme *th) {
    return th->is_dark ? MZT_RGBA(72, 58, 36, 255) : MZT_RGBA(255, 245, 223, 255);
}

static uint32_t dlg_pl_warn_fg(const mzt_theme *th) {
    return th->is_dark ? MZT_RGBA(255, 197, 130, 255) : MZT_RGBA(154, 81, 14, 255);
}

static uint32_t dlg_pl_warn_tile(const mzt_theme *th) {
    return th->is_dark ? MZT_RGBA(94, 72, 38, 255) : MZT_RGBA(252, 232, 192, 255);
}

static uint32_t dlg_pl_divider(const mzt_theme *th) {
    return th->is_dark ? MZT_RGBA(54, 54, 58, 255) : MZT_RGBA(236, 235, 233, 255);
}

static uint32_t dlg_pl_seg_bg(const mzt_theme *th) {
    return th->is_dark ? MZT_RGBA(34, 34, 38, 255) : MZT_RGBA(236, 235, 233, 255);
}

static uint32_t dlg_pl_seg_active_bg(const mzt_theme *th) {
    return th->is_dark ? MZT_RGBA(64, 64, 70, 255) : th->surface_content;
}

static float dlg_pl_row_height(const mzt_dialog_state *d) {
    if (d->active == MZT_DLG_PLAYLIST_IMPORT) {
        return 44.0f;
    }
    if (d->active == MZT_DLG_PLAYLIST_ADD ||
        (d->active == MZT_DLG_PLAYLIST_ACTION && d->pl_action == MZT_PLAYLIST_DIALOG_MATCHES)) {
        return 42.0f;
    }
    return 26.0f;
}

static const char *dlg_pl_basename(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return "";
    }
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    if (bslash != NULL && (slash == NULL || bslash > slash)) {
        slash = bslash;
    }
    return (slash != NULL && slash[1] != '\0') ? (slash + 1) : path;
}

static uint16_t dlg_emit_playlist_card(mzt_ui *ui, uint32_t elem, gishur_box box, int count,
                                       float row_h, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    d->pl_list = box;
    d->pl_rows = count;
    d->pl_visible = (int)floorf(box.height / row_h);
    if (d->pl_visible < 1) {
        d->pl_visible = 1;
    }
    d->pl_last_first = count > d->pl_visible ? count - d->pl_visible : 0;
    if (d->pl_selection < 0) {
        d->pl_selection = 0;
    }
    if (d->pl_selection >= count) {
        d->pl_selection = count > 0 ? count - 1 : 0;
    }
    if (d->pl_first > d->pl_last_first) {
        d->pl_first = d->pl_last_first;
    }
    if (d->pl_first < 0) {
        d->pl_first = 0;
    }
    mzt_emit_fill(ui, elem, &box, 8.0f, th->surface_content, clip);
    mzt_emit_border(ui, elem, &box, 8.0f, 1.0f, th->btn_border, clip);
    if (d->pl_last_first > 0 && count > 0) {
        const float track_h = fmaxf(12.0f, box.height - 8.0f);
        const float thumb_h = fmaxf(18.0f, track_h * ((float)d->pl_visible / (float)count));
        const float ratio = (float)d->pl_first / (float)d->pl_last_first;
        const float top = box.y + 4.0f + (track_h - thumb_h) * ratio;
        mzt_emit_fill_xywh(ui, elem, box.x + box.width - 5.0f, top, 3.0f, thumb_h,
                           1.5f, th->scroll_thumb, clip);
    }
    const gishur_box inner = playlist_box(box.x + 1.0f, box.y + 1.0f,
                                          fmaxf(1.0f, box.width - 2.0f),
                                          fmaxf(1.0f, box.height - 2.0f));
    return mzt_push_clip_intersect(ui, &inner, clip);
}

static void dlg_emit_pl_pill(mzt_ui *ui, uint32_t elem, gishur_box rect, const char *label,
                             uint32_t bg, uint32_t fg, uint16_t clip) {
    mzt_emit_fill(ui, elem, &rect, rect.height * 0.5f, bg, clip);
    mzt_emit_text(ui, elem, &rect, label, STYLE_CAPTION_BOLD, fg, true, false, clip);
}

static void dlg_emit_pl_radio(mzt_ui *ui, uint32_t elem, float x, float y, bool selected, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    if (selected) {
        mzt_emit_fill_xywh(ui, elem, x, y, 16.0f, 16.0f, 8.0f, th->accent, clip);
        mzt_emit_image_xywh(ui, elem, MZT_IMG_CHECK, x + 2.5f, y + 2.5f, 11.0f, 11.0f,
                            0.0f, th->text_on_accent, clip);
    } else {
        mzt_emit_border_xywh(ui, elem, x, y, 16.0f, 16.0f, 8.0f, 1.0f, th->btn_border, clip);
    }
}

static bool dlg_playlist_is_added(const mzt_dialog_state *d, const mzt_ipc_state *ipc, const char *path) {
    if (path[0] == '\0') return false;
    if (strcmp(d->pl_last_added, path) == 0) return true;
    const bool same = d->pl_target.core_id[0] != '\0'
        ? strcmp(d->pl_target.core_id, ipc->loaded_playlist_core_id) == 0
        : d->pl_target.id == ipc->loaded_playlist_id;
    if (!same) return false;
    for (size_t i = 0U; i < ipc->playlist_track_count; ++i)
        if (strcmp(ipc->playlist_tracks[i].track.path, path) == 0) return true;
    return false;
}

static const char *dlg_playlist_action_title(mzt_playlist_dialog_action action, bool item) {
    switch (action) {
    case MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE: return "Import Portable Data";
    case MZT_PLAYLIST_DIALOG_EXPORT: return "Export Playlist";
    case MZT_PLAYLIST_DIALOG_EXPORT_OBSERVED: return "Export Private MZT";
    case MZT_PLAYLIST_DIALOG_EXPORT_HISTORY: return "Export Listener History";
    case MZT_PLAYLIST_DIALOG_EXPORT_LIBRARY: return "Export Library Bundle";
    case MZT_PLAYLIST_DIALOG_EDIT_COMMENT: return item ? "Edit Track Comment" : "Edit Playlist Comment";
    case MZT_PLAYLIST_DIALOG_MATCHES: return "Recording matches";
    }
    return "Playlist Actions";
}

static bool dlg_import_entry_is_matched(const mzt_playlist_import_entry *row) {
    if (row->choice > 0) {
        return true;
    }
    if (row->choice == -1) {
        return false;
    }
    return strcmp(row->status, "matched") == 0 ||
           strcmp(row->status, "approximate") == 0 ||
           strcmp(row->status, "approx") == 0;
}

static bool dlg_import_entry_needs_choice(const mzt_playlist_import_entry *row) {
    return row->choice == 0 &&
           (strcmp(row->status, "multi_match") == 0 || strcmp(row->status, "multi") == 0);
}

static void dlg_import_count_entries(const mzt_playlist_import_result *result,
                                     int *out_matched, int *out_unresolved, int *out_total) {
    int matched = 0;
    int total = 0;
    if (result != NULL && result->ok && result->dry_run) {
        if (result->entry_count > 0U) {
            total = (int)result->entry_count;
            for (size_t i = 0U; i < result->entry_count; ++i) {
                if (dlg_import_entry_is_matched(&result->entries[i])) {
                    ++matched;
                }
            }
        } else {
            total = result->total_entries;
            matched = result->imported_count;
            if (matched > total) {
                matched = total;
            }
        }
    }
    *out_matched = matched;
    *out_unresolved = total > matched ? total - matched : 0;
    *out_total = total;
}

static const char *dlg_import_source_label(const mzt_dialog_state *d,
                                           const mzt_playlist_import_result *result) {
    if (d->pl_source == MZT_PLAYLIST_SOURCE_FILE) {
        const char *base = dlg_pl_basename(p6_text_input_text(&d->inputs[0]));
        if (base[0] != '\0') {
            return base;
        }
    } else if (d->pl_source == MZT_PLAYLIST_SOURCE_TEXT) {
        if (result != NULL && result->ok && result->playlist_name[0] != '\0') {
            return result->playlist_name;
        }
        return "Pasted tracklist";
    } else if (d->pl_source == MZT_PLAYLIST_SOURCE_URL) {
        if (result != NULL && result->ok && result->playlist_name[0] != '\0') {
            return result->playlist_name;
        }
        return "Playlist URL";
    }
    if (result != NULL && result->ok && result->playlist_name[0] != '\0') {
        return result->playlist_name;
    }
    return "Track review";
}

static uint32_t dlg_emit_import_source_tabs(mzt_ui *ui, uint32_t elem, float x, float y,
                                            float max_w, uint16_t clip) {
    static const char *const modes[3] = {"File path", "Paste tracklist", "URL"};
    static const float pref_w[3] = {78.0f, 108.0f, 52.0f};
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const float pref_total = pref_w[0] + pref_w[1] + pref_w[2] + 10.0f;
    const float tray_w = fminf(max_w, pref_total);
    const float inner_w = fmaxf(90.0f, tray_w - 10.0f);
    const float scale = inner_w / (pref_w[0] + pref_w[1] + pref_w[2]);
    const gishur_box tray = playlist_box(x, y, tray_w, 28.0f);
    mzt_emit_fill(ui, elem, &tray, 7.0f, dlg_pl_seg_bg(th), clip);
    float tx = x + 3.0f;
    for (int i = 0; i < 3; ++i) {
        const float tw = floorf(pref_w[i] * scale);
        const gishur_box tab = playlist_box(tx, y + 3.0f, tw, 22.0f);
        const bool active = d->pl_source == (mzt_playlist_source)i;
        const bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &tab);
        if (active) {
            mzt_emit_fill(ui, elem, &tab, 5.0f, dlg_pl_seg_active_bg(th), clip);
            mzt_emit_border(ui, elem, &tab, 5.0f, 1.0f, th->border_subtle, clip);
        } else if (hov) {
            mzt_emit_fill(ui, elem, &tab, 5.0f, th->row_hover, clip);
        }
        const char *label = mzt_arena_ellipsize(ui, modes[i], fmaxf(12.0f, tw - 8.0f),
                                                active ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM);
        mzt_emit_text(ui, elem++, &tab, label, active ? STYLE_SMALL_BOLD : STYLE_SMALL_MEDIUM,
                      active ? th->text_primary : th->text_secondary, true, false, clip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &tab, DACT_PL_SOURCE, i, 0,
                                    modes[i], active, true);
        tx += tw + 2.0f;
    }
    return elem;
}

static uint32_t dlg_emit_import_review_header(mzt_ui *ui, const mzt_playlist_import_result *result,
                                              uint32_t elem, float x, float y, float width, uint16_t clip) {
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const float row_h = 20.0f;
    float right_x = x + width;
    if (result != NULL && result->pending) {
        const char *busy = d->pl_source == MZT_PLAYLIST_SOURCE_URL ? "Fetching playlist..." : "Matching tracks...";
        const float bw = mzt_measure_text_w(ui, busy, STYLE_CAPTION) + 4.0f;
        const gishur_box box = playlist_box(right_x - bw, y, bw, row_h);
        mzt_emit_text(ui, elem++, &box, busy, STYLE_CAPTION, th->text_secondary, false, false, clip);
        right_x -= bw + 10.0f;
    } else if (result != NULL && result->has_result && !result->ok) {
        const char *err = "Import failed";
        const float ew = mzt_measure_text_w(ui, err, STYLE_CAPTION_BOLD) + 18.0f;
        const gishur_box box = playlist_box(right_x - ew + 16.0f, y, ew - 16.0f, row_h);
        mzt_emit_image_xywh(ui, elem, MZT_IMG_ALERT, right_x - ew, y + 3.0f, 13.0f, 13.0f,
                            0.0f, th->err_text, clip);
        mzt_emit_text(ui, elem++, &box, err, STYLE_CAPTION_BOLD, th->err_text, false, false, clip);
        right_x -= ew + 10.0f;
    } else if (result != NULL && result->has_result && result->ok && !result->dry_run) {
        const char *done = "Imported";
        const float dw = mzt_measure_text_w(ui, done, STYLE_CAPTION_BOLD) + 18.0f;
        const gishur_box box = playlist_box(right_x - dw + 16.0f, y, dw - 16.0f, row_h);
        mzt_emit_image_xywh(ui, elem, MZT_IMG_CHECK, right_x - dw, y + 3.0f, 13.0f, 13.0f,
                            0.0f, th->ok_text, clip);
        mzt_emit_text(ui, elem++, &box, done, STYLE_CAPTION_BOLD, th->ok_text, false, false, clip);
        right_x -= dw + 10.0f;
    } else if (result != NULL && result->ok && result->dry_run) {
        int matched = 0;
        int unresolved = 0;
        int total = 0;
        dlg_import_count_entries(result, &matched, &unresolved, &total);
        if (unresolved > 0) {
            const char *u_txt = mzt_arena_printf(ui, "%d unresolved", unresolved);
            const float uw = mzt_measure_text_w(ui, u_txt, STYLE_CAPTION_BOLD) + 17.0f;
            const uint32_t wfg = dlg_pl_warn_fg(th);
            mzt_emit_image_xywh(ui, elem, MZT_IMG_ALERT, right_x - uw, y + 3.0f, 13.0f, 13.0f,
                                0.0f, wfg, clip);
            const gishur_box ubox = playlist_box(right_x - uw + 16.0f, y, uw - 16.0f, row_h);
            mzt_emit_text(ui, elem++, &ubox, u_txt, STYLE_CAPTION_BOLD, wfg, false, false, clip);
            right_x -= uw + 12.0f;
        }
        const char *m_txt = mzt_arena_printf(ui, "%d matched", matched);
        const float mw = mzt_measure_text_w(ui, m_txt, STYLE_CAPTION_BOLD) + 17.0f;
        mzt_emit_image_xywh(ui, elem, MZT_IMG_CHECK, right_x - mw, y + 3.0f, 13.0f, 13.0f,
                            0.0f, th->ok_text, clip);
        const gishur_box mbox = playlist_box(right_x - mw + 16.0f, y, mw - 16.0f, row_h);
        mzt_emit_text(ui, elem++, &mbox, m_txt, STYLE_CAPTION_BOLD, th->ok_text, false, false, clip);
        right_x -= mw + 10.0f;
    } else {
        const char *hint = "Match to review local library matches";
        const float hw = fminf(width * 0.6f, mzt_measure_text_w(ui, hint, STYLE_CAPTION) + 4.0f);
        const gishur_box hbox = playlist_box(right_x - hw, y, hw, row_h);
        mzt_emit_text(ui, elem++, &hbox, mzt_arena_ellipsize(ui, hint, hw, STYLE_CAPTION),
                      STYLE_CAPTION, th->text_secondary, false, false, clip);
        right_x -= hw + 10.0f;
    }
    const float src_w = right_x - x;
    if (src_w >= 44.0f) {
        const gishur_box sbox = playlist_box(x, y, src_w, row_h);
        const char *src_lbl = dlg_import_source_label(d, result);
        mzt_emit_text(ui, elem++, &sbox, mzt_arena_ellipsize(ui, src_lbl, src_w, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, th->text_primary, false, false, clip);
    }
    return elem;
}

static uint32_t dlg_emit_import_choice_btn(mzt_ui *ui, uint32_t elem, const gishur_box *rect,
                                           const gishur_box *clip_box, const char *label,
                                           bool chosen, int row_idx, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, rect);
    const uint32_t bg = chosen ? th->album_card_selected : (hov ? th->btn_hover : th->input_bg);
    const uint32_t bd = chosen ? th->accent : th->btn_border;
    const uint32_t fg = chosen ? th->info_text : th->text_primary;
    mzt_emit_fill(ui, elem, rect, 6.0f, bg, clip);
    mzt_emit_border(ui, elem, rect, 6.0f, 1.0f, bd, clip);
    const float text_w = fmaxf(20.0f, rect->width - 24.0f);
    const gishur_box tbox = playlist_box(rect->x + 8.0f, rect->y, text_w, rect->height);
    const char *disp = mzt_arena_ellipsize(ui, label, text_w, STYLE_SMALL_MEDIUM);
    mzt_emit_text(ui, elem, &tbox, disp, STYLE_SMALL_MEDIUM, fg, false, false, clip);
    mzt_emit_image_xywh(ui, elem++, MZT_IMG_CHEVRON_DOWN, rect->x + rect->width - 15.0f,
                        floorf(rect->y + (rect->height - 10.0f) * 0.5f), 10.0f, 10.0f,
                        0.0f, chosen ? th->accent : th->text_secondary, clip);
    (void)dlg_hits_push_clipped_to(d, MZT_DHIT_BTN, rect, clip_box, DACT_PL_CANDIDATE, row_idx, 0,
                                   label, chosen, true);
    return elem;
}

static void dlg_emit_import_row_tile(mzt_ui *ui, uint32_t elem, float x, float ry, float row_h,
                                     bool exact_matched, bool approx, bool needs_choice, uint16_t row_clip) {
    const mzt_theme *th = ui->theme;
    const gishur_box tile = playlist_box(x, floorf(ry + (row_h - 28.0f) * 0.5f), 28.0f, 28.0f);
    if (exact_matched) {
        mzt_emit_fill(ui, elem, &tile, 5.0f, th->ok_bg, row_clip);
        mzt_emit_image_xywh(ui, elem, MZT_IMG_CHECK, tile.x + 7.0f, tile.y + 7.0f,
                            14.0f, 14.0f, 0.0f, th->ok_text, row_clip);
    } else if (approx) {
        mzt_emit_fill(ui, elem, &tile, 5.0f, th->info_bg, row_clip);
        mzt_emit_image_xywh(ui, elem, MZT_IMG_MUSIC_NOTE, tile.x + 7.0f, tile.y + 7.0f,
                            14.0f, 14.0f, 0.0f, th->info_text, row_clip);
    } else if (needs_choice) {
        mzt_emit_fill(ui, elem, &tile, 5.0f, dlg_pl_warn_tile(th), row_clip);
        mzt_emit_image_xywh(ui, elem, MZT_IMG_ALERT, tile.x + 7.0f, tile.y + 7.0f,
                            14.0f, 14.0f, 0.0f, dlg_pl_warn_fg(th), row_clip);
    } else {
        mzt_emit_fill(ui, elem, &tile, 5.0f, th->window_base, row_clip);
        mzt_emit_border(ui, elem, &tile, 5.0f, 1.0f, th->border_subtle, row_clip);
        mzt_emit_image_xywh(ui, elem, MZT_IMG_MUSIC_NOTE, tile.x + 7.0f, tile.y + 7.0f,
                            14.0f, 14.0f, 0.0f, th->text_muted, row_clip);
    }
}

static const char *dlg_import_row_choice_label(const mzt_playlist_import_entry *row, bool cleared) {
    const char *chosen = NULL;
    if (row->choice > 0 && (size_t)row->choice <= row->candidate_count) {
        chosen = row->candidates[row->choice - 1].label;
        if (chosen[0] == '\0') {
            chosen = dlg_pl_basename(row->candidates[row->choice - 1].path);
        }
    } else if (cleared) {
        chosen = "Left unmatched";
    } else if (row->resolved[0] != '\0') {
        chosen = row->resolved;
    } else if (row->candidate_count > 0U) {
        chosen = "Choose a copy...";
    } else {
        chosen = "No local match";
    }
    return (chosen != NULL && chosen[0] != '\0') ? chosen : "Choose a copy...";
}

static void dlg_emit_import_row_text(mzt_ui *ui, uint32_t elem, float x, float ry, float text_w,
                                     const char *title, const char *artist, const char *status_text,
                                     uint32_t status_col, uint16_t row_clip) {
    const mzt_theme *th = ui->theme;
    const gishur_box title_box = playlist_box(x, ry + 5.0f, text_w, 17.0f);
    mzt_emit_text(ui, elem, &title_box, mzt_arena_ellipsize(ui, title, text_w, STYLE_SMALL_BOLD),
                  STYLE_SMALL_BOLD, th->text_primary, false, false, row_clip);
    const float sub_y = ry + 23.0f;
    const float status_w = mzt_measure_text_w(ui, status_text, STYLE_CAPTION) + 2.0f;
    const float sep_w = mzt_measure_text_w(ui, " · ", STYLE_CAPTION);
    if (artist[0] != '\0' && text_w > status_w + sep_w + 24.0f) {
        const char *art_disp = mzt_arena_ellipsize(ui, artist, text_w - status_w - sep_w, STYLE_CAPTION);
        const char *prefix = mzt_arena_printf(ui, "%s · ", art_disp);
        const float pref_w = mzt_measure_text_w(ui, prefix, STYLE_CAPTION);
        const gishur_box abox = playlist_box(x, sub_y, pref_w + 2.0f, 16.0f);
        const gishur_box sbox = playlist_box(x + pref_w, sub_y, fmaxf(10.0f, text_w - pref_w), 16.0f);
        mzt_emit_text(ui, elem, &abox, prefix, STYLE_CAPTION, th->text_secondary, false, false, row_clip);
        mzt_emit_text(ui, elem, &sbox, status_text, STYLE_CAPTION, status_col, false, false, row_clip);
    } else {
        const gishur_box sbox = playlist_box(x, sub_y, text_w, 16.0f);
        mzt_emit_text(ui, elem, &sbox, mzt_arena_ellipsize(ui, status_text, text_w, STYLE_CAPTION),
                      STYLE_CAPTION, status_col, false, false, row_clip);
    }
}

static uint32_t dlg_emit_import_row(mzt_ui *ui, const mzt_playlist_import_entry *row, int idx,
                                    uint32_t elem, const gishur_box *list, float ry, float row_h,
                                    uint16_t row_clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const float sb_pad = d->pl_last_first > 0 ? 7.0f : 1.0f;
    const gishur_box row_box = playlist_box(list->x + 1.0f, ry,
                                            fmaxf(20.0f, list->width - sb_pad - 1.0f), row_h);
    const bool needs_choice = dlg_import_entry_needs_choice(row);
    const bool key_sel = idx == d->pl_selection && !d->inputs[0].focused && !d->inputs[1].focused;
    const bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &row_box);
    if (needs_choice) {
        mzt_emit_fill(ui, elem, &row_box, 0.0f, dlg_pl_warn_bg(th), row_clip);
    } else if (key_sel) {
        mzt_emit_fill(ui, elem, &row_box, 0.0f, th->album_card_selected, row_clip);
    } else if (hov) {
        mzt_emit_fill(ui, elem, &row_box, 0.0f, th->row_hover, row_clip);
    }
    if (idx > d->pl_first) {
        mzt_emit_fill_xywh(ui, elem, list->x + 1.0f, ry, list->width - 2.0f, 1.0f,
                           0.0f, dlg_pl_divider(th), row_clip);
    }

    const char *title = row->title[0] != '\0' ? row->title : "Untitled track";
    (void)dlg_hits_push_clipped_to(d, MZT_DHIT_ROW, &row_box, list, DACT_PL_SELECT_TRACK,
                                   idx, 0, title, key_sel, true);

    const bool cleared = row->choice == -1;
    const bool exact_matched = row->choice > 0 || (row->choice == 0 && strcmp(row->status, "matched") == 0);
    const bool approx = row->choice == 0 &&
        (strcmp(row->status, "approximate") == 0 || strcmp(row->status, "approx") == 0);
    const char *status_text = cleared ? "Left unmatched"
        : exact_matched ? (row->choice > 0 ? "Selected" : "Matched")
        : approx ? mzt_arena_printf(ui, "Approx. %d%%", row->score)
        : needs_choice ? "Multiple matches" : "Unresolved";
    const uint32_t status_col = cleared ? th->text_muted
        : exact_matched ? th->ok_text
        : approx ? th->info_text
        : needs_choice ? dlg_pl_warn_fg(th) : th->text_muted;

    float cx = row_box.x + 9.0f;
    if (list->width >= 400.0f) {
        const gishur_box num = playlist_box(cx, ry, 22.0f, row_h);
        mzt_emit_text(ui, elem, &num, mzt_arena_printf(ui, "%d", idx + 1),
                      STYLE_CAPTION, th->text_muted, false, false, row_clip);
        cx += 24.0f;
    }
    if (list->width >= 440.0f) {
        dlg_emit_import_row_tile(ui, elem, cx, ry, row_h, exact_matched, approx, needs_choice, row_clip);
        cx += 36.0f;
    }

    const float clear_w = list->width >= 340.0f ? 68.0f : 60.0f;
    const float avail_right = fmaxf(64.0f, row_box.width - (cx - row_box.x) - 82.0f);
    const float sel_w = fminf(fminf(176.0f, fmaxf(84.0f, list->width * 0.26f)),
                              fmaxf(56.0f, avail_right - clear_w - 6.0f));
    const float clear_x = row_box.x + row_box.width - clear_w - 8.0f;
    const float sel_x = clear_x - sel_w - 6.0f;
    const float text_w = fmaxf(24.0f, sel_x - cx - 8.0f);

    dlg_emit_import_row_text(ui, elem, cx, ry, text_w, title, row->artist, status_text, status_col, row_clip);

    const gishur_box choice_box = playlist_box(sel_x, floorf(ry + (row_h - 26.0f) * 0.5f), sel_w, 26.0f);
    const char *chosen = dlg_import_row_choice_label(row, cleared);
    if (row->candidate_count > 0U) {
        elem = dlg_emit_import_choice_btn(ui, elem, &choice_box, list, chosen,
                                          row->choice > 0, idx, row_clip);
    } else {
        mzt_emit_text(ui, elem, &choice_box, mzt_arena_ellipsize(ui, chosen, choice_box.width, STYLE_CAPTION),
                      STYLE_CAPTION, (!cleared && row->resolved[0] != '\0') ? th->text_secondary : th->text_muted,
                      false, false, row_clip);
    }

    const gishur_box clear_box = playlist_box(clear_x, floorf(ry + (row_h - 26.0f) * 0.5f), clear_w, 26.0f);
    const char *clear_lbl = cleared ? "Keep" : "No match";
    const bool clear_hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &clear_box);
    mzt_emit_kv_button_ex(ui, elem++, &clear_box, clear_lbl, false, cleared, true, clear_hov, row_clip);
    (void)dlg_hits_push_clipped_to(d, MZT_DHIT_BTN, &clear_box, list, DACT_PL_NO_MATCH,
                                   idx, 0, clear_lbl, cleared, true);
    return elem;
}

static uint32_t dlg_emit_import_state_card(mzt_ui *ui, const mzt_playlist_import_result *result,
                                           uint32_t elem, const gishur_box *list, uint16_t row_clip) {
    const mzt_theme *th = ui->theme;
    const float pad = 16.0f;
    const float tw = fmaxf(60.0f, list->width - pad * 2.0f);
    const float mid_y = list->y + fmaxf(14.0f, (list->height - 64.0f) * 0.45f);
    uint32_t icon = MZT_IMG_NAV_PLAYLISTS;
    uint32_t icon_bg = th->window_base;
    uint32_t icon_fg = th->text_muted;
    const char *heading = "No preview loaded";
    const char *detail = "Choose a file, paste a tracklist, or enter a URL, then press Match.";
    uint32_t head_col = th->text_primary;

    if (result != NULL && result->pending) {
        heading = "Matching tracks against your library...";
        detail = "Review matches here before creating the playlist.";
    } else if (result != NULL && result->has_result && !result->ok) {
        icon = MZT_IMG_ALERT;
        icon_bg = th->err_bg;
        icon_fg = th->err_text;
        head_col = th->err_text;
        heading = "Could not preview or import";
        detail = result->message[0] != '\0' ? result->message : "Check the playlist source and try again.";
    } else if (result != NULL && result->has_result && result->ok && !result->dry_run) {
        icon = MZT_IMG_CHECK;
        icon_bg = th->ok_bg;
        icon_fg = th->ok_text;
        head_col = th->ok_text;
        heading = "Playlist imported";
        detail = result->message[0] != '\0' ? result->message : "All entries were added in their original order.";
    } else if (result != NULL && result->ok && result->dry_run) {
        icon = MZT_IMG_CHECK;
        icon_bg = th->ok_bg;
        icon_fg = th->ok_text;
        heading = "Preview ready";
        detail = result->message[0] != '\0' ? result->message : "Press Import to create the playlist.";
    }

    if (list->height >= 92.0f) {
        const float ix = floorf(list->x + (list->width - 32.0f) * 0.5f);
        mzt_emit_fill_xywh(ui, elem, ix, mid_y, 32.0f, 32.0f, 16.0f, icon_bg, row_clip);
        mzt_emit_image_xywh(ui, elem, icon, ix + 8.0f, mid_y + 8.0f, 16.0f, 16.0f, 0.0f, icon_fg, row_clip);
        const gishur_box hb = playlist_box(list->x + pad, mid_y + 38.0f, tw, 18.0f);
        mzt_emit_text(ui, elem++, &hb, mzt_arena_ellipsize(ui, heading, tw, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, head_col, true, false, row_clip);
        if (list->height >= 122.0f) {
            const gishur_box db = playlist_box(list->x + pad, mid_y + 58.0f, tw, 18.0f);
            mzt_emit_text(ui, elem++, &db, mzt_arena_ellipsize(ui, detail, tw, STYLE_CAPTION),
                          STYLE_CAPTION, th->text_secondary, true, false, row_clip);
        }
    } else {
        const gishur_box hb = playlist_box(list->x + pad, list->y + 8.0f, tw, 20.0f);
        mzt_emit_text(ui, elem++, &hb, mzt_arena_ellipsize(ui, heading, tw, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, head_col, true, false, row_clip);
    }
    return elem;
}

static uint32_t dlg_emit_import_inputs(mzt_ui *ui, const mzt_playlist_import_result *result,
                                       uint32_t elem, float x, float *io_y, float width,
                                       float bottom, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    float y = *io_y;

    /* Row 1: Playlist name field. */
    const bool show_icon = width >= 380.0f;
    const float lbl_w = width >= 440.0f ? 84.0f : 74.0f;
    float nx = x;
    if (show_icon) {
        mzt_emit_image_xywh(ui, elem, MZT_IMG_NAV_PLAYLISTS, nx, y + 6.0f, 15.0f, 15.0f,
                            0.0f, th->text_secondary, clip);
        nx += 22.0f;
    }
    const gishur_box name_lbl = playlist_box(nx, y, lbl_w, 28.0f);
    mzt_emit_text(ui, elem++, &name_lbl, "Playlist name", STYLE_SMALL_MEDIUM,
                  th->text_primary, false, false, clip);
    nx += lbl_w + 6.0f;
    const gishur_box name_in = playlist_box(nx, y, fmaxf(80.0f, x + width - nx), 28.0f);
    dlg_emit_input_field(ui, elem++, &name_in, 1, "Playlist name (optional)", clip);
    y += 35.0f;

    /* Row 2: Source mode segmented bar + Exact only toggle. */
    const bool compact_bar = width < 380.0f;
    const float exact_w = 96.0f;
    const float tabs_max_w = compact_bar ? width : fmaxf(140.0f, width - exact_w - 10.0f);
    elem = dlg_emit_import_source_tabs(ui, elem, x, y, tabs_max_w, clip);
    const gishur_box exact = compact_bar
        ? playlist_box(x, y + 32.0f, exact_w, 22.0f)
        : playlist_box(x + width - exact_w, y + 3.0f, exact_w, 22.0f);
    mzt_emit_adwaita_checkbox_row(ui, elem++, &exact, "Exact only", d->pl_exact_only,
                                  mzt_point_in_box(ui->mouse_x, ui->mouse_y, &exact), clip);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &exact, DACT_PL_EXACT_TOGGLE, 0, 0,
                                "Exact only", d->pl_exact_only, true);
    y += compact_bar ? 58.0f : 35.0f;

    /* Row 3: Source input + Browse (file mode) + Match. */
    const bool paste = d->pl_source == MZT_PLAYLIST_SOURCE_TEXT;
    const bool file_mode = d->pl_source == MZT_PLAYLIST_SOURCE_FILE;
    const float match_w = 72.0f;
    const float browse_w = file_mode ? 78.0f : 0.0f;
    const float right_btns = match_w + (file_mode ? (browse_w + 6.0f) : 0.0f) + 6.0f;
    const float paste_h = (bottom - y) < 220.0f ? 48.0f : 62.0f;
    const gishur_box src_in = playlist_box(x, y, fmaxf(80.0f, width - right_btns), paste ? paste_h : 28.0f);
    if (paste) {
        dlg_emit_playlist_multiline(ui, elem++, src_in, 0, "Paste or enter one track per line", clip);
    } else {
        dlg_emit_input_field(ui, elem++, &src_in, 0,
                             file_mode ? "/path/to/playlist.m3u8" : "YouTube or YouTube Music playlist URL",
                             clip);
    }
    if (file_mode) {
        const gishur_box browse = playlist_box(x + width - match_w - browse_w - 6.0f, y, browse_w, 28.0f);
        dlg_emit_btn(ui, elem++, &browse, "Browse...", false, false, clip,
                     DACT_PICK_PATH, 0, MZT_PICKER_PLAYLIST, true);
    }
    const gishur_box preview = playlist_box(x + width - match_w, y, match_w, 28.0f);
    dlg_emit_btn_ex(ui, elem++, &preview, "Match", false, false, result == NULL || !result->pending,
                    clip, DACT_PL_MATCH, 0, 0, true);
    if (paste && paste_h >= 54.0f) {
        const gishur_box kbd = playlist_box(x + width - match_w, y + 32.0f, match_w, 16.0f);
        mzt_emit_text(ui, elem++, &kbd, "Ctrl+Enter", STYLE_CAPTION, th->text_muted, true, false, clip);
    }
    *io_y = y + src_in.height + 10.0f;
    return elem;
}

static uint32_t dlg_emit_playlist_import(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                         float x, float y, float width, float bottom, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_playlist_import_result *result = ipc != NULL ? &ipc->playlist_import : NULL;

    elem = dlg_emit_import_inputs(ui, result, elem, x, &y, width, bottom, clip);
    elem = dlg_emit_import_review_header(ui, result, elem, x + 2.0f, y, width - 4.0f, clip);
    y += 24.0f;

    const float note_reserve = (bottom - y) >= 92.0f ? 22.0f : 0.0f;
    const int count = result != NULL && result->ok && result->dry_run ? (int)result->entry_count : 0;
    const float row_h = 44.0f;
    const gishur_box list = playlist_box(x, y, width, fmaxf(row_h, bottom - y - note_reserve));
    const uint16_t row_clip = dlg_emit_playlist_card(ui, elem++, list, count, row_h, clip);
    if (count > 0) {
        for (int i = d->pl_first; i < count && i < d->pl_first + d->pl_visible; ++i) {
            const float ry = list.y + 1.0f + row_h * (float)(i - d->pl_first);
            elem = dlg_emit_import_row(ui, &result->entries[i], i, elem, &list, ry, row_h, row_clip);
        }
    } else {
        elem = dlg_emit_import_state_card(ui, result, elem, &list, row_clip);
    }

    if (note_reserve > 0.0f) {
        int matched = 0;
        int unresolved = 0;
        int total = 0;
        dlg_import_count_entries(result, &matched, &unresolved, &total);
        const char *note = "Import keeps all entries in their original positions, including unresolved songs.";
        if (result != NULL && result->ok && result->dry_run) {
            note = unresolved > 0
                ? "Unresolved songs stay in their original positions so you can match them later."
                : "All songs matched locally. Press Import to create the playlist.";
        } else if (result != NULL && result->ok && !result->dry_run) {
            note = "Edit any source field to import another playlist, or press Close.";
        }
        const gishur_box nbox = playlist_box(x + 2.0f, list.y + list.height + 5.0f, width - 4.0f, 16.0f);
        mzt_emit_text(ui, elem++, &nbox, mzt_arena_ellipsize(ui, note, nbox.width, STYLE_CAPTION),
                      STYLE_CAPTION, th->text_secondary, false, false, clip);
    }
    return elem;
}

static uint32_t dlg_emit_picker_row(mzt_ui *ui, const mzt_ipc_state *ipc, int row, uint32_t elem,
                                    const gishur_box *list, float ry, float row_h, uint16_t row_clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const bool pinned = (size_t)row < d->pl_candidate_count;
    const mzt_track *track = pinned ? NULL : &ipc->playlist_search_items[(size_t)row - d->pl_candidate_count];
    const mzt_playlist_candidate *candidate = pinned ? &d->pl_candidates[row] : NULL;
    const char *path = pinned ? candidate->path : track->path;
    const bool added = dlg_playlist_is_added(d, ipc, path);
    const bool sel = row == d->pl_selection;

    const float sb_pad = d->pl_last_first > 0 ? 7.0f : 1.0f;
    const gishur_box pick = playlist_box(list->x + 1.0f, ry, fmaxf(20.0f, list->width - sb_pad - 1.0f), row_h);
    const bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &pick);
    if (sel) {
        mzt_emit_fill(ui, elem, &pick, 0.0f, th->album_card_selected, row_clip);
    } else if (hov) {
        mzt_emit_fill(ui, elem, &pick, 0.0f, th->row_hover, row_clip);
    }
    if (row > d->pl_first) {
        mzt_emit_fill_xywh(ui, elem, list->x + 1.0f, ry, list->width - 2.0f, 1.0f,
                           0.0f, dlg_pl_divider(th), row_clip);
    }

    float cx = pick.x + 10.0f;
    if (list->width >= 380.0f) {
        const gishur_box tile = playlist_box(cx, floorf(ry + (row_h - 26.0f) * 0.5f), 26.0f, 26.0f);
        if (added) {
            mzt_emit_fill(ui, elem, &tile, 5.0f, th->ok_bg, row_clip);
            mzt_emit_image_xywh(ui, elem, MZT_IMG_CHECK, tile.x + 6.0f, tile.y + 6.0f,
                                14.0f, 14.0f, 0.0f, th->ok_text, row_clip);
        } else if (pinned) {
            mzt_emit_fill(ui, elem, &tile, 5.0f, th->info_bg, row_clip);
            mzt_emit_image_xywh(ui, elem, MZT_IMG_MUSIC_NOTE, tile.x + 6.0f, tile.y + 6.0f,
                                14.0f, 14.0f, 0.0f, th->info_text, row_clip);
        } else {
            mzt_emit_fill(ui, elem, &tile, 5.0f, th->window_base, row_clip);
            mzt_emit_border(ui, elem, &tile, 5.0f, 1.0f, th->border_subtle, row_clip);
            mzt_emit_image_xywh(ui, elem, MZT_IMG_MUSIC_NOTE, tile.x + 6.0f, tile.y + 6.0f,
                                14.0f, 14.0f, 0.0f, th->text_secondary, row_clip);
        }
        cx += 34.0f;
    }

    float right_x = pick.x + pick.width - 10.0f;
    dlg_emit_pl_radio(ui, elem, right_x - 16.0f, floorf(ry + (row_h - 16.0f) * 0.5f), sel, row_clip);
    right_x -= 24.0f;

    if (pinned || added) {
        const char *tag = pinned ? "Candidate" : "Added";
        const float tag_w = mzt_measure_text_w(ui, tag, STYLE_CAPTION_BOLD) + 14.0f;
        const gishur_box pill = playlist_box(right_x - tag_w, floorf(ry + (row_h - 18.0f) * 0.5f), tag_w, 18.0f);
        dlg_emit_pl_pill(ui, elem, pill, tag, pinned ? th->info_bg : th->ok_bg,
                         pinned ? th->info_text : th->ok_text, row_clip);
        right_x -= tag_w + 8.0f;
    }

    const float text_w = fmaxf(48.0f, right_x - cx - 6.0f);
    const char *title = pinned ? candidate->label
        : (track->title[0] != '\0' ? track->title : dlg_pl_basename(track->path));
    if (title == NULL || title[0] == '\0') {
        title = "Untitled track";
    }
    const char *sub = "";
    if (pinned) {
        const char *base = dlg_pl_basename(candidate->path);
        sub = base[0] != '\0' ? base : "Suggested match";
    } else if (track->artist[0] != '\0' && track->album[0] != '\0') {
        sub = mzt_arena_printf(ui, "%s · %s", track->artist, track->album);
    } else if (track->artist[0] != '\0') {
        sub = track->artist;
    } else {
        sub = track->album;
    }

    const uint32_t sub_col = sel ? th->text_on_sel_secondary : th->text_secondary;
    if (sub[0] != '\0') {
        const gishur_box tbox = playlist_box(cx, ry + 4.0f, text_w, 17.0f);
        const gishur_box sbox = playlist_box(cx, ry + 22.0f, text_w, 15.0f);
        mzt_emit_text(ui, elem, &tbox, mzt_arena_ellipsize(ui, title, text_w, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, added ? th->ok_text : th->text_primary, false, false, row_clip);
        mzt_emit_text(ui, elem++, &sbox, mzt_arena_ellipsize(ui, sub, text_w, STYLE_CAPTION),
                      STYLE_CAPTION, sub_col, false, false, row_clip);
    } else {
        const gishur_box tbox = playlist_box(cx, ry, text_w, row_h);
        mzt_emit_text(ui, elem++, &tbox, mzt_arena_ellipsize(ui, title, text_w, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, added ? th->ok_text : th->text_primary, false, false, row_clip);
    }
    (void)dlg_hits_push_clipped_to(d, MZT_DHIT_ROW, &pick, list, DACT_PL_SELECT_TRACK,
                                   row, 0, title, sel, true);
    return elem;
}

static uint32_t dlg_emit_playlist_add(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                      float x, float y, float width, float bottom, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const size_t total = ipc != NULL ? (d->pl_candidate_count + ipc->playlist_search_count) : d->pl_candidate_count;

    if (d->pl_context[0] != '\0' || d->pl_target.name[0] != '\0') {
        const gishur_box ctx_bar = playlist_box(x, y, width, 30.0f);
        mzt_emit_fill(ui, elem, &ctx_bar, 7.0f, th->surface_content, clip);
        mzt_emit_border(ui, elem, &ctx_bar, 7.0f, 1.0f, th->border_subtle, clip);
        mzt_emit_image_xywh(ui, elem, d->pl_edit_match ? MZT_IMG_MUSIC_NOTE : MZT_IMG_NAV_PLAYLISTS,
                            x + 10.0f, y + 7.0f, 15.0f, 15.0f, 0.0f, th->text_secondary, clip);
        float right_x = x + width - 10.0f;
        if (width >= 380.0f && total > 0U) {
            const char *cnt = mzt_arena_printf(ui, "%zu %s", total, total == 1U ? "song" : "songs");
            const float cw = mzt_measure_text_w(ui, cnt, STYLE_CAPTION) + 4.0f;
            const gishur_box cbox = playlist_box(right_x - cw, y, cw, 30.0f);
            mzt_emit_text(ui, elem, &cbox, cnt, STYLE_CAPTION, th->text_secondary, false, false, clip);
            right_x -= cw + 8.0f;
        }
        const char *ctx = d->pl_context[0] != '\0' ? d->pl_context : d->pl_target.name;
        const float cw = fmaxf(40.0f, right_x - (x + 32.0f));
        const gishur_box tbox = playlist_box(x + 32.0f, y, cw, 30.0f);
        mzt_emit_text(ui, elem++, &tbox, mzt_arena_ellipsize(ui, ctx, cw, STYLE_SMALL_MEDIUM),
                      STYLE_SMALL_MEDIUM, th->text_primary, false, false, clip);
        y += 38.0f;
    }

    const gishur_box query = playlist_box(x, y, width, 30.0f);
    dlg_emit_input_field(ui, elem++, &query, 0, "Search by title, artist, or album", clip);
    y += 38.0f;
    if (ipc == NULL) {
        return elem;
    }

    const float row_h = 42.0f;
    const gishur_box list = playlist_box(x, y, width, fmaxf(row_h, bottom - y));
    const uint16_t row_clip = dlg_emit_playlist_card(ui, elem++, list, (int)total, row_h, clip);
    if (total == 0U) {
        const char *empty = ipc->playlist_search_pending ? "Searching..."
            : (d->inputs[0].len > 0U ? "No tracks found" : "Type to search your library");
        const gishur_box ebox = playlist_box(list.x + 12.0f, list.y + fmaxf(8.0f, (list.height - 20.0f) * 0.45f),
                                             fmaxf(40.0f, list.width - 24.0f), 20.0f);
        mzt_emit_text(ui, elem++, &ebox, mzt_arena_ellipsize(ui, empty, ebox.width, STYLE_SMALL),
                      STYLE_SMALL, th->text_secondary, true, false, row_clip);
        return elem;
    }
    for (int row = d->pl_first; row < (int)total && row < d->pl_first + d->pl_visible; ++row) {
        const float ry = list.y + 1.0f + row_h * (float)(row - d->pl_first);
        elem = dlg_emit_picker_row(ui, ipc, row, elem, &list, ry, row_h, row_clip);
    }
    return elem;
}

static uint32_t dlg_emit_playlist_matches(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                          float x, float y, float width, float bottom, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const int count = ipc != NULL && strcmp(ipc->portable_match_recording, d->pl_recording) == 0
        ? (int)ipc->portable_match_count : 0;
    const char *label = count > 0 ? "Select a recording identity action"
        : (ipc != NULL && ipc->portable_pending ? "Checking for recording matches..."
           : "No qualified recording matches");
    const gishur_box info = playlist_box(x + 2.0f, y, width - 4.0f, 20.0f);
    mzt_emit_text(ui, elem++, &info, mzt_arena_ellipsize(ui, label, info.width, STYLE_SMALL_MEDIUM),
                  STYLE_SMALL_MEDIUM, th->text_secondary, false, false, clip);
    y += 26.0f;

    const float row_h = 42.0f;
    const gishur_box list = playlist_box(x, y, width, fmaxf(row_h, bottom - y));
    const uint16_t row_clip = dlg_emit_playlist_card(ui, elem++, list, count, row_h, clip);
    if (count == 0) {
        const char *empty = ipc != NULL && ipc->portable_pending
            ? "Checking for recording matches..." : "No qualified recording matches";
        const gishur_box ebox = playlist_box(list.x + 12.0f, list.y + fmaxf(8.0f, (list.height - 20.0f) * 0.45f),
                                             fmaxf(40.0f, list.width - 24.0f), 20.0f);
        mzt_emit_text(ui, elem++, &ebox, mzt_arena_ellipsize(ui, empty, ebox.width, STYLE_SMALL),
                      STYLE_SMALL, th->text_secondary, true, false, row_clip);
        return elem;
    }

    const float sb_pad = d->pl_last_first > 0 ? 7.0f : 1.0f;
    for (int row = d->pl_first; row < count && row < d->pl_first + d->pl_visible; ++row) {
        const mzt_portable_match *match = &ipc->portable_matches[row];
        const float ry = list.y + 1.0f + row_h * (float)(row - d->pl_first);
        const gishur_box pick = playlist_box(list.x + 1.0f, ry, fmaxf(20.0f, list.width - sb_pad - 1.0f), row_h);
        const bool sel = row == d->pl_selection;
        const bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &pick);
        if (sel) {
            mzt_emit_fill(ui, elem, &pick, 0.0f, th->album_card_selected, row_clip);
        } else if (hov) {
            mzt_emit_fill(ui, elem, &pick, 0.0f, th->row_hover, row_clip);
        }
        if (row > d->pl_first) {
            mzt_emit_fill_xywh(ui, elem, list.x + 1.0f, ry, list.width - 2.0f, 1.0f,
                               0.0f, dlg_pl_divider(th), row_clip);
        }
        float right_x = pick.x + pick.width - 10.0f;
        dlg_emit_pl_radio(ui, elem, right_x - 16.0f, floorf(ry + (row_h - 16.0f) * 0.5f), sel, row_clip);
        right_x -= 24.0f;
        const char *verb = match->withdraw ? "Withdraw" : "Accept";
        const float pill_w = mzt_measure_text_w(ui, verb, STYLE_CAPTION_BOLD) + 14.0f;
        const gishur_box pill = playlist_box(right_x - pill_w, floorf(ry + (row_h - 18.0f) * 0.5f), pill_w, 18.0f);
        dlg_emit_pl_pill(ui, elem, pill, verb, match->withdraw ? th->err_bg : th->ok_bg,
                         match->withdraw ? th->err_text : th->ok_text, row_clip);
        right_x -= pill_w + 8.0f;

        const float text_w = fmaxf(48.0f, right_x - (pick.x + 10.0f));
        const char *other = match->other[0] != '\0' ? match->other : "Recording match";
        const char *sub = match->label[0] != '\0' ? match->label : match->basis;
        const gishur_box tbox = playlist_box(pick.x + 10.0f, ry + 4.0f, text_w, 17.0f);
        const gishur_box sbox = playlist_box(pick.x + 10.0f, ry + 22.0f, text_w, 15.0f);
        mzt_emit_text(ui, elem, &tbox, mzt_arena_ellipsize(ui, other, text_w, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, th->text_primary, false, false, row_clip);
        mzt_emit_text(ui, elem++, &sbox, mzt_arena_ellipsize(ui, sub, text_w, STYLE_CAPTION),
                      STYLE_CAPTION, sel ? th->text_on_sel_secondary : th->text_secondary, false, false, row_clip);
        const char *hit_lbl = mzt_arena_printf(ui, "%s %s (%s)", verb, other, sub);
        (void)dlg_hits_push_clipped_to(d, MZT_DHIT_ROW, &pick, &list, DACT_PL_PICK_MATCH,
                                       row, 0, hit_lbl, sel, true);
    }
    return elem;
}

static uint32_t dlg_emit_playlist_action(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t elem,
                                         float x, float y, float width, float bottom, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    if (d->pl_action == MZT_PLAYLIST_DIALOG_MATCHES) {
        return dlg_emit_playlist_matches(ui, ipc, elem, x, y, width, bottom, clip);
    }
    const char *placeholder = "Destination path";
    switch (d->pl_action) {
    case MZT_PLAYLIST_DIALOG_EDIT_COMMENT: placeholder = "Comment"; break;
    case MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE: placeholder = "/path/to/data.mzt, .mhm, or .mlb"; break;
    case MZT_PLAYLIST_DIALOG_EXPORT_OBSERVED: {
        const gishur_box note = playlist_box(x, y, width, 26.0f);
        dlg_emit_playlist_line(ui, elem++, &note, "This file may contain private source and account details.",
                               th->text_secondary, clip);
        y += 34.0f;
        placeholder = "/path/to/new-playlist.mzt";
        break;
    }
    case MZT_PLAYLIST_DIALOG_EXPORT_HISTORY: placeholder = "/path/to/listener.mhm"; break;
    case MZT_PLAYLIST_DIALOG_EXPORT_LIBRARY: placeholder = "/path/to/library.mlb"; break;
    default: break;
    }
    if (d->pl_action == MZT_PLAYLIST_DIALOG_EXPORT) {
        static const char *const formats[] = {"M3U8", "CSV", "Portable .mzt"};
        const int formats_count = d->pl_target.core_id[0] ? 3 : 2;
        for (int i = 0; i < formats_count; ++i) {
            const gishur_box format = playlist_box(x + 103.0f * (float)i, y, 98.0f, 26.0f);
            dlg_emit_btn(ui, elem++, &format, formats[i], false, d->pl_format == i, clip, DACT_PL_FORMAT, i, 0, true);
        }
        y += 34.0f;
        placeholder = d->pl_format == 0 ? "/path/to/playlist.m3u8" : d->pl_format == 1 ? "/path/to/playlist.csv" : "/path/to/playlist.mzt";
    }
    const gishur_box path = playlist_box(x, y, width, 28.0f);
    dlg_emit_input_field(ui, elem++, &path, 0, placeholder, clip);
    y += 36.0f;
    if (d->pl_action == MZT_PLAYLIST_DIALOG_EDIT_COMMENT && d->comment_truncated) {
        const gishur_box warn = playlist_box(x, y, width, 24.0f);
        dlg_emit_playlist_line(ui, elem++, &warn,
                               "Comment cannot be edited here without altering its text.",
                               th->err_text, clip);
        y += 28.0f;
    }
    if (d->pl_action == MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE) {
        const char *input_path = p6_text_input_text(&d->inputs[0]);
        const char *ext = strrchr(input_path, '.');
        if (ext != NULL && strcasecmp(ext, ".mlb") == 0) {
            const gishur_box ancestors = playlist_box(x, y, width, 80.0f);
            dlg_emit_playlist_multiline(ui, elem++, ancestors, 1, "Preceding bundle segments, one path per line, oldest first (optional)", clip);
        }
    } else if (d->pl_action == MZT_PLAYLIST_DIALOG_EXPORT_HISTORY) {
        const gishur_box listener = playlist_box(x, y, width, 28.0f);
        dlg_emit_input_field(ui, elem++, &listener, 1, "Listener ID (optional, defaults to your listener)", clip);
        y += 36.0f;
    }
    if ((d->pl_action == MZT_PLAYLIST_DIALOG_EXPORT && d->pl_format == 2)
        || d->pl_action == MZT_PLAYLIST_DIALOG_EXPORT_HISTORY || d->pl_action == MZT_PLAYLIST_DIALOG_EXPORT_LIBRARY) {
        const gishur_box check = playlist_box(x, y, width, 24.0f);
        mzt_emit_adwaita_checkbox_row(ui, elem++, &check, "Sharing copy (omit private data)", d->pl_sharing,
                                      mzt_point_in_box(ui->mouse_x, ui->mouse_y, &check), clip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &check, DACT_PL_SHARING, 0, 0,
                "Sharing copy", d->pl_sharing, true);
    }
    return elem;
}

#include "ui_playlist_edit.inc"
#include "ui_radio_editors.inc"

typedef struct dlg_audio_palette {
    uint32_t paper;
    uint32_t line;
    uint32_t faint;
    uint32_t blue;
    uint32_t confirm;
    uint32_t accent_ink;
    uint32_t pick_light;
    uint32_t switch_off;
    uint32_t good_bg;
    uint32_t good_fg;
    uint32_t warn_bg;
    uint32_t warn_fg;
} dlg_audio_palette;

typedef struct dlg_audio_resolved {
    const mzt_audio_device *shared_dev;
    const char *shared_label;
    bool shared_missing;
    bool transport_routes;
    bool has_named_ep;
    const mzt_audio_device *direct_dev;
    int direct_dev_idx;
    const char *direct_label;
    const char *direct_short;
    bool direct_missing;
    bool has_any_direct;
    const mzt_audio_device *held_direct;
    int held_direct_idx;
} dlg_audio_resolved;

static dlg_audio_palette dlg_audio_palette_make(const mzt_theme *th) {
    if (th->is_dark) {
        return (dlg_audio_palette){
            .paper = MZT_RGBA(48, 48, 52, 255),
            .line = MZT_RGBA(81, 81, 85, 255),
            .faint = MZT_RGBA(69, 69, 73, 255),
            .blue = MZT_RGBA(121, 175, 246, 255),
            .confirm = th->accent,
            .accent_ink = MZT_RGBA(158, 201, 255, 255),
            .pick_light = MZT_RGBA(41, 62, 85, 255),
            .switch_off = MZT_RGBA(92, 92, 98, 255),
            .good_bg = MZT_RGBA(35, 73, 57, 255),
            .good_fg = MZT_RGBA(152, 233, 191, 255),
            .warn_bg = MZT_RGBA(72, 58, 36, 255),
            .warn_fg = MZT_RGBA(255, 197, 130, 255),
        };
    }
    return (dlg_audio_palette){
        .paper = th->surface_content,
        .line = MZT_RGBA(222, 222, 220, 255),
        .faint = MZT_RGBA(236, 235, 233, 255),
        .blue = th->accent,
        .confirm = MZT_RGBA(32, 109, 203, 255),
        .accent_ink = MZT_RGBA(23, 92, 177, 255),
        .pick_light = MZT_RGBA(234, 242, 252, 255),
        .switch_off = MZT_RGBA(189, 190, 191, 255),
        .good_bg = MZT_RGBA(219, 244, 232, 255),
        .good_fg = MZT_RGBA(22, 112, 74, 255),
        .warn_bg = MZT_RGBA(255, 245, 223, 255),
        .warn_fg = MZT_RGBA(154, 81, 14, 255),
    };
}

typedef struct dlg_audio_prefs {
    bool exclusive;
    int shared_sink_idx;
    char shared_endpoint[128];
    bool shared_fallback;
    bool software_volume;
    bool allow_resample;
    bool release_on_pause;
    char direct_device[128];
    bool auto_release;
    int auto_release_sec;
    int read_ahead_mb;
} dlg_audio_prefs;

static dlg_audio_prefs dlg_audio_snapshot_dialog(const mzt_dialog_state *d) {
    dlg_audio_prefs p = {
        .exclusive = d->audio_exclusive,
        .shared_sink_idx = d->audio_shared_sink_idx,
        .shared_fallback = d->audio_shared_fallback,
        .software_volume = d->audio_software_volume,
        .allow_resample = d->audio_allow_resample,
        .release_on_pause = d->audio_release_on_pause,
        .auto_release = d->audio_auto_release,
        .auto_release_sec = d->audio_auto_release_sec,
        .read_ahead_mb = d->audio_read_ahead_mb,
    };
    cat_copy(p.shared_endpoint, sizeof(p.shared_endpoint), d->audio_shared_endpoint);
    cat_copy(p.direct_device, sizeof(p.direct_device), d->audio_direct_device);
    return p;
}

static void dlg_audio_store_dialog(mzt_dialog_state *d, const dlg_audio_prefs *p) {
    d->audio_exclusive = p->exclusive;
    d->audio_shared_sink_idx = p->shared_sink_idx;
    cat_copy(d->audio_shared_endpoint, sizeof(d->audio_shared_endpoint), p->shared_endpoint);
    d->audio_shared_fallback = p->shared_fallback;
    d->audio_software_volume = p->software_volume;
    d->audio_allow_resample = p->allow_resample;
    d->audio_release_on_pause = p->release_on_pause;
    cat_copy(d->audio_direct_device, sizeof(d->audio_direct_device), p->direct_device);
    d->audio_auto_release = p->auto_release;
    d->audio_auto_release_sec = p->auto_release_sec;
    d->audio_read_ahead_mb = p->read_ahead_mb;
}

static bool dlg_audio_ep_equal(const char *a, const char *b) {
    bool a_def = (a == NULL || a[0] == '\0' || strcmp(a, "default") == 0);
    bool b_def = (b == NULL || b[0] == '\0' || strcmp(b, "default") == 0);
    if (a_def && b_def) {
        return true;
    }
    if (a_def != b_def) {
        return false;
    }
    return strcmp(a, b) == 0;
}

static bool dlg_audio_prefs_equal(const dlg_audio_prefs *a, const dlg_audio_prefs *b) {
    return a->exclusive == b->exclusive &&
           a->shared_sink_idx == b->shared_sink_idx &&
           dlg_audio_ep_equal(a->shared_endpoint, b->shared_endpoint) &&
           a->shared_fallback == b->shared_fallback &&
           a->software_volume == b->software_volume &&
           a->allow_resample == b->allow_resample &&
           a->release_on_pause == b->release_on_pause &&
           strcmp(a->direct_device, b->direct_device) == 0 &&
           a->auto_release == b->auto_release &&
           a->auto_release_sec == b->auto_release_sec &&
           a->read_ahead_mb == b->read_ahead_mb;
}

static bool dlg_audio_validate_combo_device(const mzt_dialog_state *d, const mzt_audio_profile *ap,
                                            int idx, bool expect_direct,
                                            const mzt_audio_device **out_dev) {
    if (d == NULL || ap == NULL || idx < 0 || (size_t)idx >= ap->device_count) {
        return false;
    }
    const mzt_audio_device *dev = &ap->devices[idx];
    if (dev->is_direct != expect_direct) {
        return false;
    }
    if (expect_direct && dev->id[0] == '\0' && dev->hw_path[0] == '\0') {
        return false;
    }
    if (d->audio_combo_count > 0) {
        bool found = false;
        for (int i = 0; i < d->audio_combo_count; ++i) {
            if (d->audio_combo_indices[i] == idx) {
                found = (strcmp(dev->id, d->audio_combo_ids[i]) == 0 &&
                         strcmp(dev->hw_path, d->audio_combo_paths[i]) == 0);
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    if (out_dev != NULL) {
        *out_dev = dev;
    }
    return true;
}

static bool dlg_audio_commit_live(mzt_ui *ui, mzt_ipc *ipc, const dlg_audio_prefs *next) {
    mzt_dialog_state *d = &ui->dlg;
    dlg_audio_prefs prev = dlg_audio_snapshot_dialog(d);
    if (dlg_audio_prefs_equal(&prev, next)) {
        return false;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (ipc == NULL || st == NULL) {
        cat_copy(d->notice, sizeof(d->notice), "Could not update playback profile.");
        d->notice_is_error = true;
        return false;
    }
    if (!st->audio_profile.loaded) {
        cat_copy(d->notice, sizeof(d->notice), "Playback profile is still loading.");
        d->notice_is_error = false;
        return false;
    }
    d->notice_seen_rev = st->dialog_notice_rev;
    bool sent = mzt_ipc_audio_profile_set_full(
        ipc, next->exclusive,
        SHARED_SINK_KEYS[next->shared_sink_idx % 4],
        next->shared_endpoint,
        next->shared_fallback,
        next->software_volume,
        next->allow_resample,
        next->release_on_pause,
        next->direct_device,
        next->auto_release,
        next->auto_release_sec,
        next->read_ahead_mb);
    if (!sent) {
        dlg_audio_store_dialog(d, &prev);
        cat_copy(d->notice, sizeof(d->notice), "Could not update playback profile.");
        d->notice_is_error = true;
        return false;
    }
    dlg_audio_store_dialog(d, next);
    d->notice[0] = '\0';
    d->notice_is_error = false;
    return true;
}

static bool dlg_audio_device_matches(const char *wanted, const mzt_audio_device *dev) {
    if (wanted == NULL || wanted[0] == '\0' || dev == NULL) {
        return false;
    }
    if (dev->id[0] != '\0' && strcmp(wanted, dev->id) == 0) {
        return true;
    }
    if (dev->hw_path[0] != '\0' && strcmp(wanted, dev->hw_path) == 0) {
        return true;
    }
    return false;
}

static const mzt_audio_device *dlg_audio_find_present_direct(const mzt_dialog_state *d,
                                                             const mzt_audio_profile *ap,
                                                             int *out_idx) {
    if (out_idx != NULL) {
        *out_idx = -1;
    }
    if (d == NULL || ap == NULL) {
        return NULL;
    }
    const mzt_audio_device *first_direct = NULL;
    int first_idx = -1;
    for (size_t i = 0U; i < ap->device_count; ++i) {
        const mzt_audio_device *dev = &ap->devices[i];
        if (!dev->is_direct) {
            continue;
        }
        if (first_direct == NULL) {
            first_direct = dev;
            first_idx = (int)i;
        }
        if (d->audio_direct_device[0] != '\0' && dlg_audio_device_matches(d->audio_direct_device, dev)) {
            if (out_idx != NULL) {
                *out_idx = (int)i;
            }
            return dev;
        }
    }
    if (d->audio_direct_device[0] == '\0' && first_direct != NULL) {
        if (out_idx != NULL) {
            *out_idx = first_idx;
        }
        return first_direct;
    }
    return NULL;
}

static const char *dlg_audio_missing_shared_name(const mzt_dialog_state *d, const mzt_audio_profile *ap) {
    if (ap != NULL && ap->shared_endpoint_label[0] != '\0' &&
        strcmp(d->audio_shared_endpoint, ap->shared_endpoint) == 0) {
        return ap->shared_endpoint_label;
    }
    return d->audio_shared_endpoint;
}

static const char *dlg_audio_missing_direct_name(const mzt_dialog_state *d, const mzt_audio_profile *ap) {
    if (ap != NULL && ap->direct_device_label[0] != '\0' &&
        (strcmp(d->audio_direct_device, ap->direct_device_id) == 0 ||
         strcmp(d->audio_direct_device, ap->direct_device) == 0)) {
        return ap->direct_device_label;
    }
    return d->audio_direct_device;
}

static void dlg_audio_resolve(mzt_ui *ui, const mzt_dialog_state *d,
                              const mzt_audio_profile *ap, dlg_audio_resolved *out) {
    *out = (dlg_audio_resolved){
        .shared_label = "System managed",
        .transport_routes = (ap == NULL || ap->endpoints_supported) && (d->audio_shared_sink_idx != 3),
        .direct_dev_idx = -1,
        .direct_label = "No ALSA device",
        .direct_short = "No ALSA device",
        .held_direct_idx = -1,
    };
    out->has_named_ep = out->transport_routes && d->audio_shared_endpoint[0] != '\0' &&
                        strcmp(d->audio_shared_endpoint, "default") != 0;

    if (ap != NULL) {
        for (size_t i = 0U; i < ap->device_count; ++i) {
            const mzt_audio_device *dev = &ap->devices[i];
            if (!dev->is_direct) {
                if (d->audio_shared_endpoint[0] != '\0' && strcmp(d->audio_shared_endpoint, dev->id) == 0) {
                    out->shared_dev = dev;
                    out->shared_label = dev->name[0] != '\0' ? dev->name : dev->id;
                }
            } else {
                out->has_any_direct = true;
                if (!dev->held_by_pipewire && out->held_direct == NULL &&
                    dlg_audio_device_matches(d->audio_direct_device, dev)) {
                    out->held_direct = dev;
                    out->held_direct_idx = (int)i;
                }
            }
        }
    }

    if (d->audio_shared_endpoint[0] != '\0' && strcmp(d->audio_shared_endpoint, "default") != 0 &&
        out->shared_dev == NULL) {
        out->shared_missing = true;
        out->shared_label = mzt_arena_printf(ui, "%s (unavailable)", dlg_audio_missing_shared_name(d, ap));
    }

    out->direct_dev = dlg_audio_find_present_direct(d, ap, &out->direct_dev_idx);
    if (out->direct_dev != NULL) {
        const char *name = out->direct_dev->name[0] != '\0' ? out->direct_dev->name : out->direct_dev->id;
        out->direct_short = name;
        out->direct_label = out->direct_dev->hw_path[0] != '\0'
            ? mzt_arena_printf(ui, "%s (%s)", name, out->direct_dev->hw_path)
            : name;
    } else if (d->audio_direct_device[0] != '\0') {
        const char *missing = mzt_arena_printf(ui, "%s (unavailable)", dlg_audio_missing_direct_name(d, ap));
        out->direct_missing = true;
        out->direct_label = missing;
        out->direct_short = missing;
    }
}

static void dlg_audio_emit_switch(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                  bool checked, bool enabled, bool hov, uint16_t clip,
                                  const dlg_audio_palette *pal) {
    const mzt_theme *th = ui->theme;
    float r = b->height * 0.5f;
    uint32_t trk = enabled ? (checked ? pal->blue : pal->switch_off)
                           : (checked ? th->accent_inactive : th->window_base);
    uint32_t bd = enabled ? (hov ? pal->blue : (checked ? pal->blue : pal->line)) : th->border_subtle;
    mzt_emit_fill(ui, elem, b, r, trk, clip);
    mzt_emit_border(ui, elem, b, r, 1.0f, bd, clip);
    float ksz = b->height - 4.0f;
    if (ksz < 10.0f) {
        ksz = 10.0f;
    }
    float kx = checked ? (b->x + b->width - ksz - 2.0f) : (b->x + 2.0f);
    uint32_t knob = enabled ? MZT_RGBA(255, 255, 255, 255) : th->text_muted;
    mzt_emit_fill_xywh(ui, elem, kx, b->y + 2.0f, ksz, ksz, ksz * 0.5f, knob, clip);
}

static void dlg_audio_emit_stepper(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                   const char *val_str, bool enabled, bool can_dec, bool can_inc,
                                   uint16_t clip, int dec_action, int inc_action,
                                   const char *dec_label, const char *inc_label,
                                   const dlg_audio_palette *pal) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    float btn_w = 28.0f;
    float val_w = b->width - btn_w * 2.0f;
    if (val_w < 36.0f) {
        btn_w = floorf((b->width - 36.0f) * 0.5f);
        if (btn_w < 20.0f) {
            btn_w = 20.0f;
        }
        val_w = b->width - btn_w * 2.0f;
    }
    mzt_emit_fill(ui, elem, b, 6.0f, enabled ? th->input_bg : th->window_base, clip);
    mzt_emit_border(ui, elem, b, 6.0f, 1.0f, enabled ? pal->line : th->border_subtle, clip);

    gishur_box bm = {b->x + 1.0f, b->y + 1.0f, btn_w - 1.0f, b->height - 2.0f, gishur_attach_idx_invalid(), 0U};
    gishur_box bv = {b->x + btn_w, b->y, val_w, b->height, gishur_attach_idx_invalid(), 0U};
    gishur_box bp = {b->x + b->width - btn_w, b->y + 1.0f, btn_w - 1.0f, b->height - 2.0f,
                     gishur_attach_idx_invalid(), 0U};

    bool dec_en = enabled && can_dec;
    bool inc_en = enabled && can_inc;
    bool dec_hov = dec_en && !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bm);
    bool inc_hov = inc_en && !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &bp);
    if (dec_hov) {
        mzt_emit_fill(ui, elem, &bm, 5.0f, th->btn_hover, clip);
    }
    if (inc_hov) {
        mzt_emit_fill(ui, elem, &bp, 5.0f, th->btn_hover, clip);
    }
    mzt_emit_fill_xywh(ui, elem, b->x + btn_w, b->y + 1.0f, 1.0f, b->height - 2.0f, 0.0f, pal->faint, clip);
    mzt_emit_fill_xywh(ui, elem, b->x + b->width - btn_w - 1.0f, b->y + 1.0f, 1.0f, b->height - 2.0f,
                       0.0f, pal->faint, clip);

    mzt_emit_text(ui, elem, &bm, "-", STYLE_SMALL_BOLD, dec_en ? th->text_primary : th->text_muted,
                  true, false, clip);
    mzt_emit_text(ui, elem, &bv, val_str, STYLE_SMALL_MEDIUM, enabled ? th->text_primary : th->text_muted,
                  true, false, clip);
    mzt_emit_text(ui, elem, &bp, "+", STYLE_SMALL_BOLD, inc_en ? th->text_primary : th->text_muted,
                  true, false, clip);

    (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &bm, dec_action, 0, -1, dec_label, false, dec_en);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &bp, inc_action, 0, 1, inc_label, false, inc_en);
}

static float dlg_audio_emit_profile_cards(mzt_ui *ui, uint32_t *elem_io, float bx, float y, float bw,
                                          uint16_t bclip, const dlg_audio_palette *pal) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    uint32_t elem = *elem_io;
    dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Playback profile", bclip);
    y += 23.0f;

    const float gap = 12.0f;
    const float card_h = 54.0f;
    float card_w = floorf((bw - gap) * 0.5f);
    const struct {
        const char *title;
        const char *sub;
        uint32_t icon;
        int action;
        bool active;
    } cards[2] = {
        {"Shared", "Mix with other apps", MZT_IMG_VOL_HIGH, DACT_AUDIO_MODE_SHARED, !d->audio_exclusive},
        {"Bit-perfect", "Direct device output", MZT_IMG_RADIO, DACT_AUDIO_MODE_BITPERFECT, d->audio_exclusive},
    };

    for (int i = 0; i < 2; ++i) {
        float cx = i == 0 ? bx : (bx + card_w + gap);
        float cw = i == 0 ? card_w : (bw - card_w - gap);
        gishur_box card = {cx, y, cw, card_h, gishur_attach_idx_invalid(), 0U};
        bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &card);
        bool sel = cards[i].active;
        uint32_t bg = sel ? pal->pick_light : pal->paper;
        uint32_t bd = (sel || hov) ? pal->blue : pal->line;
        mzt_emit_fill(ui, elem, &card, 9.0f, bg, bclip);
        mzt_emit_border(ui, elem, &card, 9.0f, sel ? 1.5f : 1.0f, bd, bclip);

        bool show_tick = sel && cw >= 184.0f;
        float icon_x = cx + 12.0f;
        float icon_y = floorf(y + (card_h - 18.0f) * 0.5f);
        mzt_emit_image_xywh(ui, elem, cards[i].icon, icon_x, icon_y, 18.0f, 18.0f, 0.0f,
                            sel ? pal->accent_ink : th->text_secondary, bclip);

        float tx = icon_x + 28.0f;
        float tw = cw - (tx - cx) - (show_tick ? 30.0f : 10.0f);
        if (tw < 40.0f) {
            tw = 40.0f;
        }
        gishur_box tb = {tx, y + 9.0f, tw, 18.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box sb = {tx, y + 27.0f, tw, 16.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem, &tb, mzt_arena_ellipsize(ui, cards[i].title, tw, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, sel ? pal->accent_ink : th->text_primary, false, false, bclip);
        mzt_emit_text(ui, elem, &sb, mzt_arena_ellipsize(ui, cards[i].sub, tw, STYLE_CAPTION),
                      STYLE_CAPTION, sel ? pal->accent_ink : th->text_secondary, false, false, bclip);

        if (show_tick) {
            float tkx = cx + cw - 26.0f;
            float tky = floorf(y + (card_h - 16.0f) * 0.5f);
            mzt_emit_fill_xywh(ui, elem, tkx, tky, 16.0f, 16.0f, 8.0f, pal->confirm, bclip);
            mzt_emit_image_xywh(ui, elem, MZT_IMG_CHECK, tkx + 3.0f, tky + 3.0f, 10.0f, 10.0f,
                                0.0f, th->text_on_accent, bclip);
        }
        elem++;
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &card, cards[i].action, 0, 0,
                                    cards[i].title, sel, true);
    }

    *elem_io = elem;
    return y + card_h + 12.0f;
}

static float dlg_audio_emit_signal_flow(mzt_ui *ui, uint32_t *elem_io, float x, float y, float w,
                                        uint16_t bclip, const dlg_audio_resolved *res,
                                        const dlg_audio_palette *pal) {
    const mzt_theme *th = ui->theme;
    const mzt_dialog_state *d = &ui->dlg;
    uint32_t elem = *elem_io;
    const float flow_h = 52.0f;
    bool sh = !d->audio_exclusive;

    const char *stage_lbl[3] = {
        "Muzaiten",
        sh ? SHARED_SINK_LABELS[d->audio_shared_sink_idx % 4] : "ALSA",
        sh ? (res->transport_routes ? res->shared_label : "System managed") : res->direct_short,
    };
    const uint32_t stage_ico[3] = {
        MZT_IMG_MUSIC_NOTE,
        MZT_IMG_RADIO,
        sh ? MZT_IMG_VOL_HIGH : MZT_IMG_DISC,
    };

    float pad = 12.0f;
    float inner_w = w - pad * 2.0f;
    float stage_w = floorf(inner_w * 0.27f);
    if (stage_w < 84.0f) {
        stage_w = 84.0f;
    }
    if (stage_w * 3.0f > inner_w - 28.0f) {
        stage_w = floorf((inner_w - 28.0f) / 3.0f);
    }
    float gap_w = (inner_w - stage_w * 3.0f) * 0.5f;

    for (int i = 0; i < 3; ++i) {
        float sx = x + pad + (float)i * (stage_w + gap_w);
        float ix = floorf(sx + (stage_w - 18.0f) * 0.5f);
        mzt_emit_image_xywh(ui, elem, stage_ico[i], ix, y + 7.0f, 18.0f, 18.0f, 0.0f, pal->accent_ink, bclip);
        gishur_box lb = {sx, y + 28.0f, stage_w, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem, &lb, mzt_arena_ellipsize(ui, stage_lbl[i], stage_w - 4.0f, STYLE_CAPTION),
                      STYLE_CAPTION, th->text_primary, true, false, bclip);
        if (i < 2 && gap_w >= 10.0f) {
            float ax0 = sx + stage_w + 4.0f;
            float ax1 = sx + stage_w + gap_w - 4.0f;
            float ay = y + 16.0f;
            if (ax1 > ax0 + 8.0f) {
                mzt_emit_fill_xywh(ui, elem, ax0, ay, ax1 - ax0 - 5.0f, 1.0f, 0.0f, pal->line, bclip);
                mzt_emit_image_xywh(ui, elem, MZT_IMG_CHEVRON_RIGHT, ax1 - 9.0f, ay - 4.5f, 9.0f, 9.0f,
                                    0.0f, th->text_secondary, bclip);
            } else {
                float cx_ch = floorf(sx + stage_w + (gap_w - 9.0f) * 0.5f);
                mzt_emit_image_xywh(ui, elem, MZT_IMG_CHEVRON_RIGHT, cx_ch, ay - 4.5f, 9.0f, 9.0f,
                                    0.0f, th->text_secondary, bclip);
            }
        }
        elem++;
    }

    *elem_io = elem;
    return y + flow_h;
}

static float dlg_audio_emit_device_banner(mzt_ui *ui, const mzt_audio_profile *ap, uint32_t *elem_io,
                                          float x, float y, float w, uint16_t bclip,
                                          const mzt_audio_device *dev, int dev_idx,
                                          bool direct_missing, bool shared_release_only,
                                          const dlg_audio_palette *pal) {
    const mzt_theme *th = ui->theme;
    uint32_t elem = *elem_io;
    const float banner_h = 56.0f;
    bool tooling = (ap == NULL || ap->tooling_available);

    bool is_good = false;
    bool show_act = false;
    bool primary = false;
    const char *act_lbl = "Take over";
    const char *title = "No ALSA device";
    const char *hint = "Connect an ALSA playback device for bit-perfect output.";
    int act_flag = 1;

    if (shared_release_only && dev != NULL && tooling) {
        const char *name = dev->name[0] != '\0' ? dev->name : dev->id;
        is_good = true;
        show_act = true;
        primary = false;
        act_lbl = "Release";
        act_flag = 0;
        title = mzt_arena_printf(ui, "%s available for direct playback", name);
        hint = "Release returns this device to PipeWire for shared apps.";
    } else if (direct_missing) {
        title = "Device unavailable";
        hint = "Playback waits for this device to return.";
    } else if (dev == NULL) {
        title = "No direct ALSA device";
        hint = "Connect an ALSA playback device for bit-perfect output.";
    } else if (!tooling) {
        title = "PipeWire control unavailable";
        hint = "PipeWire does not manage this device or control tools are unavailable.";
    } else if (dev->held_by_pipewire) {
        show_act = true;
        primary = true;
        act_lbl = "Take over";
        act_flag = 1;
        title = "In use by PipeWire";
        hint = "Taking over disconnects other apps from this device.";
    } else {
        is_good = true;
        show_act = true;
        primary = false;
        act_lbl = "Release";
        act_flag = 0;
        title = "Available for direct playback";
        hint = "Release returns this device to PipeWire.";
    }

    float pad = 13.0f;
    bool show_icon = w >= 360.0f;
    float tx = x + pad;
    if (show_icon) {
        float iy = floorf(y + (banner_h - 28.0f) * 0.5f);
        mzt_emit_fill_xywh(ui, elem, tx, iy, 28.0f, 28.0f, 14.0f,
                           is_good ? pal->good_bg : pal->warn_bg, bclip);
        mzt_emit_image_xywh(ui, elem, is_good ? MZT_IMG_CHECK : MZT_IMG_ALERT,
                            tx + 7.0f, iy + 7.0f, 14.0f, 14.0f, 0.0f,
                            is_good ? pal->good_fg : pal->warn_fg, bclip);
        tx += 38.0f;
    }

    float btn_w = show_act ? (primary ? 94.0f : 86.0f) : 0.0f;
    float tw = (x + w - pad) - tx - (show_act ? (btn_w + 10.0f) : 0.0f);
    if (tw < 60.0f) {
        tw = 60.0f;
    }
    gishur_box tb = {tx, y + 7.0f, tw, 17.0f, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem, &tb, mzt_arena_ellipsize(ui, title, tw, STYLE_SMALL_BOLD),
                  STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
    float used_h = 0.0f;
    dlg_emit_wrapped_2lines(ui, elem++, tx, y + 24.0f, tw, hint, STYLE_CAPTION,
                            th->text_secondary, 14.0f, bclip, &used_h);

    if (show_act && dev) {
        cat_copy(ui->dlg.audio_action_device, sizeof(ui->dlg.audio_action_device), dev->id);
        cat_copy(ui->dlg.audio_action_path, sizeof(ui->dlg.audio_action_path), dev->hw_path);
        gishur_box ab = {
            x + w - pad - btn_w,
            floorf(y + (banner_h - 28.0f) * 0.5f),
            btn_w,
            28.0f,
            gishur_attach_idx_invalid(),
            0U,
        };
        dlg_emit_btn_ex(ui, elem++, &ab, act_lbl, primary, false, true, bclip,
                        DACT_AUDIO_DIRECT_TAKEOVER, act_flag, dev_idx, true);
    }

    *elem_io = elem;
    return y + banner_h;
}

static float dlg_audio_emit_signal_card(mzt_ui *ui, const mzt_audio_profile *ap, uint32_t *elem_io,
                                        float bx, float y, float bw, uint16_t bclip,
                                        const dlg_audio_resolved *res, const dlg_audio_palette *pal) {
    const mzt_theme *th = ui->theme;
    const mzt_dialog_state *d = &ui->dlg;
    uint32_t elem = *elem_io;
    bool sh = !d->audio_exclusive;
    bool show_shared_release = sh && res->held_direct != NULL && (ap == NULL || ap->tooling_available);

    dlg_emit_section_hdr(ui, elem++, bx, y, bw, "Signal path", bclip);
    y += 23.0f;

    const float row_h = 40.0f;
    float card_h = 52.0f + 1.0f + row_h + 1.0f + (sh ? row_h : 56.0f);
    if (show_shared_release) {
        card_h += 1.0f + 56.0f;
    }
    gishur_box card = {bx, y, bw, card_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, elem, &card, 9.0f, pal->paper, bclip);
    mzt_emit_border(ui, elem++, &card, 9.0f, 1.0f, pal->line, bclip);

    float ry = dlg_audio_emit_signal_flow(ui, &elem, bx, y, bw, bclip, res, pal);
    float pad = 13.0f;
    float combo_w = floorf(bw * (sh ? 0.48f : 0.56f));
    if (combo_w < 140.0f) {
        combo_w = 140.0f;
    }
    if (combo_w > bw - 110.0f) {
        combo_w = bw - 110.0f;
    }
    float lbl_w = bw - pad * 2.0f - combo_w - 10.0f;
    if (lbl_w < 54.0f) {
        lbl_w = 54.0f;
    }

    if (sh) {
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, pal->faint, bclip);
        ry += 1.0f;
        gishur_box tlbl = {bx + pad, ry, lbl_w, row_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &tlbl, "Transport", STYLE_SMALL_MEDIUM, th->text_primary, false, false, bclip);
        gishur_box tcmb = {bx + bw - pad - combo_w, ry + 6.0f, combo_w, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_combo(ui, elem++, &tcmb, DCOMBO_PB_TRANSPORT,
                       SHARED_SINK_LABELS[d->audio_shared_sink_idx % 4],
                       true, bclip, DACT_AUDIO_SINK_SEL, 0, true);
        ry += row_h;

        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, pal->faint, bclip);
        ry += 1.0f;
        gishur_box olbl = {bx + pad, ry, lbl_w, row_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &olbl, "Output", STYLE_SMALL_MEDIUM,
                      res->transport_routes ? th->text_primary : th->text_muted, false, false, bclip);
        gishur_box ocmb = {bx + bw - pad - combo_w, ry + 6.0f, combo_w, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_combo(ui, elem++, &ocmb, DCOMBO_PB_OUTPUT,
                       res->transport_routes ? res->shared_label : "System managed",
                       res->transport_routes, bclip, DACT_AUDIO_SHARED_EP_SEL, 0, true);
        ry += row_h;

        if (show_shared_release) {
            mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, pal->faint, bclip);
            ry += 1.0f;
            ry = dlg_audio_emit_device_banner(ui, ap, &elem, bx, ry, bw, bclip,
                                              res->held_direct, res->held_direct_idx,
                                              false, true, pal);
        }
    } else {
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, pal->faint, bclip);
        ry += 1.0f;
        gishur_box dlbl = {bx + pad, ry, lbl_w, row_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &dlbl, "Device", STYLE_SMALL_MEDIUM,
                      (res->has_any_direct || res->direct_missing) ? th->text_primary : th->text_muted,
                      false, false, bclip);
        gishur_box dcmb = {bx + bw - pad - combo_w, ry + 6.0f, combo_w, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_combo(ui, elem++, &dcmb, DCOMBO_PB_DEVICE, res->direct_label,
                       res->has_any_direct, bclip, DACT_AUDIO_DIRECT_DEV_SEL, 0, true);
        ry += row_h;

        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, pal->faint, bclip);
        ry += 1.0f;
        ry = dlg_audio_emit_device_banner(ui, ap, &elem, bx, ry, bw, bclip,
                                          res->direct_dev, res->direct_dev_idx,
                                          res->direct_missing, false, pal);
    }

    *elem_io = elem;
    return y + card_h + 12.0f;
}

static float dlg_audio_emit_readahead_row(mzt_ui *ui, uint32_t *elem_io, float bx, float ry, float bw,
                                          float row_h, uint16_t bclip, const dlg_audio_palette *pal) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    uint32_t elem = *elem_io;
    const float pad = 13.0f;
    const float step_w = 116.0f;
    const char *lbl = "Disk read-ahead";
    float lbl_w = mzt_measure_text_w(ui, lbl, STYLE_SMALL_MEDIUM);
    float max_lbl = bw - pad * 2.0f - step_w - 38.0f;
    if (lbl_w > max_lbl) {
        lbl_w = max_lbl;
    }
    if (lbl_w < 54.0f) {
        lbl_w = 54.0f;
    }

    gishur_box rlbl = {bx + pad, ry, lbl_w + 4.0f, row_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_text(ui, elem++, &rlbl, mzt_arena_ellipsize(ui, lbl, lbl_w + 4.0f, STYLE_SMALL_MEDIUM),
                  STYLE_SMALL_MEDIUM, th->text_primary, false, false, bclip);

    gishur_box ibtn = {
        bx + pad + lbl_w + 10.0f,
        floorf(ry + (row_h - 20.0f) * 0.5f),
        20.0f,
        20.0f,
        gishur_attach_idx_invalid(),
        0U,
    };
    float ix0 = ibtn.x > d->body_rect.x ? ibtn.x : d->body_rect.x;
    float iy0 = ibtn.y > d->body_rect.y ? ibtn.y : d->body_rect.y;
    float ix1 = (ibtn.x + ibtn.width) < (d->body_rect.x + d->body_rect.width)
        ? (ibtn.x + ibtn.width) : (d->body_rect.x + d->body_rect.width);
    float iy1 = (ibtn.y + ibtn.height) < (d->body_rect.y + d->body_rect.height)
        ? (ibtn.y + ibtn.height) : (d->body_rect.y + d->body_rect.height);
    if (ix1 > ix0 + 1.0f && iy1 > iy0 + 1.0f) {
        d->pb_info_btn_rect = (gishur_box){ix0, iy0, ix1 - ix0, iy1 - iy0, gishur_attach_idx_invalid(), 0U};
    } else {
        d->pb_info_btn_rect = (gishur_box){0};
    }

    bool ihov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &d->pb_info_btn_rect);
    bool iact = d->pb_info_tooltip_open || ihov;
    mzt_emit_fill(ui, elem, &ibtn, 10.0f, iact ? pal->confirm : pal->pick_light, bclip);
    mzt_emit_border(ui, elem, &ibtn, 10.0f, 1.0f, pal->blue, bclip);
    mzt_emit_text(ui, elem++, &ibtn, "i", STYLE_CAPTION_BOLD,
                  iact ? th->text_on_accent : pal->accent_ink, true, false, bclip);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_BTN, &ibtn, DACT_AUDIO_READAHEAD_INFO, 0, 0,
                                "Read-ahead information", d->pb_info_tooltip_open, true);

    gishur_box rstep = {
        bx + bw - pad - step_w,
        floorf(ry + (row_h - 28.0f) * 0.5f),
        step_w,
        28.0f,
        gishur_attach_idx_invalid(),
        0U,
    };
    const char *ra_lbl = d->audio_read_ahead_mb <= 0 ? "Off" : mzt_arena_printf(ui, "%d MB", d->audio_read_ahead_mb);
    dlg_audio_emit_stepper(ui, elem++, &rstep, ra_lbl, true,
                           d->audio_read_ahead_mb > 0, d->audio_read_ahead_mb < 1024,
                           bclip, DACT_AUDIO_READAHEAD_DEC, DACT_AUDIO_READAHEAD_INC,
                           "Decrease disk read-ahead", "Increase disk read-ahead", pal);
    *elem_io = elem;
    return ry + row_h;
}

static float dlg_audio_emit_shared_switches(mzt_ui *ui, uint32_t *elem_io, float bx, float ry, float bw,
                                            float row_h, uint16_t bclip, const dlg_audio_resolved *res,
                                            const dlg_audio_palette *pal) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    uint32_t elem = *elem_io;
    const float pad = 13.0f;
    const struct {
        const char *lbl;
        bool val;
        int act;
        bool enabled;
    } rows[4] = {
        {"Muzaiten controls volume", d->audio_software_volume, DACT_AUDIO_SW_VOL, true},
        {"Allow resampling", d->audio_allow_resample, DACT_AUDIO_ALLOW_RESAMPLE, true},
        {"Release output device on pause", d->audio_release_on_pause, DACT_AUDIO_RELEASE_ON_PAUSE, true},
        {"Use system output if missing", d->audio_shared_fallback, DACT_AUDIO_SHARED_FALLBACK, res->has_named_ep},
    };
    for (int i = 0; i < 4; ++i) {
        if (i > 0) {
            mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, pal->faint, bclip);
            ry += 1.0f;
        }
        gishur_box rhit = {bx + 4.0f, ry + 1.0f, bw - 8.0f, row_h - 2.0f, gishur_attach_idx_invalid(), 0U};
        bool hov = rows[i].enabled && !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &rhit);
        if (hov) {
            mzt_emit_fill(ui, elem, &rhit, 6.0f, th->row_hover, bclip);
        }
        float lw = bw - pad * 2.0f - 46.0f;
        if (lw < 60.0f) {
            lw = 60.0f;
        }
        gishur_box lb = {bx + pad, ry, lw, row_h, gishur_attach_idx_invalid(), 0U};
        gishur_box sw = {bx + bw - pad - 35.0f, floorf(ry + (row_h - 21.0f) * 0.5f),
                         35.0f, 21.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem, &lb, mzt_arena_ellipsize(ui, rows[i].lbl, lw, STYLE_SMALL_MEDIUM),
                      STYLE_SMALL_MEDIUM, rows[i].enabled ? th->text_primary : th->text_muted,
                      false, false, bclip);
        dlg_audio_emit_switch(ui, elem++, &sw, rows[i].val, rows[i].enabled, hov, bclip, pal);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &rhit, rows[i].act, 0, 0,
                                    rows[i].lbl, rows[i].val, rows[i].enabled);
        ry += row_h;
    }
    *elem_io = elem;
    return ry;
}

static float dlg_audio_emit_controls_card(mzt_ui *ui, uint32_t *elem_io, float bx, float y, float bw,
                                          uint16_t bclip, const dlg_audio_resolved *res,
                                          const dlg_audio_palette *pal) {
    const mzt_theme *th = ui->theme;
    mzt_dialog_state *d = &ui->dlg;
    uint32_t elem = *elem_io;
    bool sh = !d->audio_exclusive;
    const float pad = 13.0f;

    dlg_emit_section_hdr(ui, elem++, bx, y, bw, sh ? "Shared output" : "Device behavior", bclip);
    y += 23.0f;

    const float sw_row_h = 36.0f;
    const float ra_row_h = 40.0f;
    float card_h = sh ? (sw_row_h * 4.0f + ra_row_h + 4.0f) : (ra_row_h * 2.0f + 1.0f);
    gishur_box card = {bx, y, bw, card_h, gishur_attach_idx_invalid(), 0U};
    mzt_emit_fill(ui, elem, &card, 9.0f, pal->paper, bclip);
    mzt_emit_border(ui, elem++, &card, 9.0f, 1.0f, pal->line, bclip);

    float ry = y;
    if (sh) {
        ry = dlg_audio_emit_shared_switches(ui, &elem, bx, ry, bw, sw_row_h, bclip, res, pal);
        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, pal->faint, bclip);
        ry += 1.0f;
        ry = dlg_audio_emit_readahead_row(ui, &elem, bx, ry, bw, ra_row_h, bclip, pal);
    } else {
        const float step_w = 108.0f;
        const float sw_w = 35.0f;
        float sw_x = bx + bw - pad - sw_w;
        float step_x = sw_x - 10.0f - step_w;
        float lw = step_x - (bx + pad) - 8.0f;
        if (lw < 60.0f) {
            lw = 60.0f;
        }
        gishur_box albl = {bx + pad, ry, lw, ra_row_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &albl, mzt_arena_ellipsize(ui, "Auto-release after", lw, STYLE_SMALL_MEDIUM),
                      STYLE_SMALL_MEDIUM, th->text_primary, false, false, bclip);

        gishur_box astep = {step_x, floorf(ry + (ra_row_h - 28.0f) * 0.5f),
                            step_w, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_audio_emit_stepper(ui, elem++, &astep, mzt_arena_printf(ui, "%d s", d->audio_auto_release_sec),
                               d->audio_auto_release,
                               d->audio_auto_release_sec > 1, d->audio_auto_release_sec < 600,
                               bclip, DACT_AUDIO_AUTO_REL_DEC, DACT_AUDIO_AUTO_REL_INC,
                               "Decrease auto-release delay", "Increase auto-release delay", pal);

        gishur_box sw = {sw_x, floorf(ry + (ra_row_h - 21.0f) * 0.5f),
                         sw_w, 21.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box sw_hit = {sw_x - 2.0f, ry + 5.0f, sw_w + 4.0f, ra_row_h - 10.0f,
                             gishur_attach_idx_invalid(), 0U};
        bool sh_hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &sw_hit);
        dlg_audio_emit_switch(ui, elem++, &sw, d->audio_auto_release, true, sh_hov, bclip, pal);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &sw_hit, DACT_AUDIO_AUTO_RELEASE, 0, 0,
                                    "Auto-release device", d->audio_auto_release, true);
        ry += ra_row_h;

        mzt_emit_fill_xywh(ui, elem, bx + 1.0f, ry, bw - 2.0f, 1.0f, 0.0f, pal->faint, bclip);
        ry += 1.0f;
        ry = dlg_audio_emit_readahead_row(ui, &elem, bx, ry, bw, ra_row_h, bclip, pal);
    }

    *elem_io = elem;
    return y + card_h + 8.0f;
}

static float dlg_audio_emit_body(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem_io,
                                 float bx, float y, float bw, uint16_t bclip) {
    const mzt_theme *th = ui->theme;
    const mzt_dialog_state *d = &ui->dlg;
    const mzt_audio_profile *ap = (ipc != NULL) ? &ipc->audio_profile : NULL;
    if (!ap || !ap->loaded) {
        const bool failed = ipc && ipc->dialog_notice_is_error && ipc->dialog_notice_rev != d->pref_open_notice_rev;
        const char *message = failed ? ipc->dialog_notice : "Loading audio settings...";
        float height = 0;
        dlg_emit_wrapped_2lines(ui, (*elem_io)++, bx + 2, y + 8, bw - 4, message,
                                STYLE_SMALL, failed ? th->err_text : th->text_secondary, 18, bclip, &height);
        return y + height + 16;
    }
    dlg_audio_palette pal = dlg_audio_palette_make(th);
    dlg_audio_resolved res;
    dlg_audio_resolve(ui, d, ap, &res);

    y = dlg_audio_emit_profile_cards(ui, elem_io, bx, y, bw, bclip, &pal);
    y = dlg_audio_emit_signal_card(ui, ap, elem_io, bx, y, bw, bclip, &res, &pal);
    y = dlg_audio_emit_controls_card(ui, elem_io, bx, y, bw, bclip, &res, &pal);

    if (d->audio_exclusive) {
        float tip_h = 0.0f;
        dlg_emit_wrapped_2lines(
            ui, (*elem_io)++, bx + 2.0f, y, bw - 4.0f,
            "Playback settings apply immediately. Take over and Release change PipeWire device ownership.",
            STYLE_CAPTION, th->text_secondary, 15.0f, bclip, &tip_h);
        y += tip_h + 6.0f;
    }

    const char *live_st = (ap != NULL && ap->output_status_text[0] != '\0')
        ? ap->output_status_text
        : (d->audio_exclusive ? "Playing directly to an ALSA device." : "Using PipeWire.");
    float st_h = 0.0f;
    dlg_emit_wrapped_2lines(ui, (*elem_io)++, bx + 2.0f, y, bw - 4.0f, live_st,
                            STYLE_CAPTION, th->text_secondary, 15.0f, bclip, &st_h);
    return y + st_h + 4.0f;
}

typedef struct dlg_track_context {
    const char *title;
    const char *artist;
    const char *album;
    const char *art_path;
    const char *art_key;
    double duration_sec;
} dlg_track_context;

static const char *dlg_path_basename(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return "";
    }
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    const char *sep = (bslash != NULL && (slash == NULL || bslash > slash)) ? bslash : slash;
    return (sep != NULL && sep[1] != '\0') ? (sep + 1) : path;
}

static const char *dlg_path_dir(mzt_ui *ui, const char *path) {
    if (path == NULL || path[0] == '\0') {
        return "";
    }
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    const char *sep = (bslash != NULL && (slash == NULL || bslash > slash)) ? bslash : slash;
    if (sep == NULL) {
        return "";
    }
    size_t len = (size_t)(sep - path);
    if (len == 0U) {
        return "/";
    }
    return mzt_arena_printf(ui, "%.*s", (int)len, path);
}

static dlg_track_context dlg_lookup_track_context(const mzt_ipc_state *ipc, const char *path,
                                                  const char *fallback_title) {
    dlg_track_context ctx = {
        .title = (fallback_title != NULL && fallback_title[0] != '\0')
            ? fallback_title : dlg_path_basename(path),
        .artist = "",
        .album = "",
        .art_path = "",
        .art_key = "",
        .duration_sec = 0.0,
    };
    if (ipc == NULL || path == NULL || path[0] == '\0') {
        return ctx;
    }
    if (strcmp(ipc->current_path, path) == 0) {
        if (ipc->current_title[0] != '\0') {
            ctx.title = ipc->current_title;
        }
        ctx.artist = ipc->current_artist;
        ctx.album = ipc->current_album;
        ctx.art_path = ipc->current_artwork_path;
        ctx.art_key = ipc->current_artwork_key;
        ctx.duration_sec = ipc->duration_sec;
        return ctx;
    }
    const mzt_track *found = NULL;
    for (size_t i = 0U; i < ipc->lib_track_count && found == NULL; ++i) {
        if (strcmp(ipc->lib_tracks[i].path, path) == 0) {
            found = &ipc->lib_tracks[i];
        }
    }
    for (size_t i = 0U; i < ipc->queue_count && found == NULL; ++i) {
        if (strcmp(ipc->queue_items[i].path, path) == 0) {
            found = &ipc->queue_items[i];
        }
    }
    if (found != NULL) {
        if (found->title[0] != '\0') {
            ctx.title = found->title;
        }
        ctx.artist = found->artist;
        ctx.album = found->album;
        ctx.art_key = found->artwork_key;
        ctx.duration_sec = found->duration_sec;
        const mzt_art_entry *ae = found->artwork_key[0] != '\0'
            ? mzt_ipc_artwork_entry(ipc, found->artwork_key) : NULL;
        if (ae != NULL && ae->path[0] != '\0') {
            ctx.art_path = ae->path;
        }
    }
    return ctx;
}

static const char *dlg_format_stars_label(mzt_ui *ui, int rating) {
    if (rating < 0 || rating > 100) {
        return "Unrated";
    }
    if (rating % 20 == 0) {
        int stars = rating / 20;
        return stars == 1 ? "1 star" : mzt_arena_printf(ui, "%d stars", stars);
    }
    if (rating % 10 == 0) {
        return mzt_arena_printf(ui, "%d.5 stars", rating / 20);
    }
    return mzt_arena_printf(ui, "%d / 100", rating);
}

static const char *dlg_format_rating_compact(mzt_ui *ui, int rating) {
    if (rating < 0 || rating > 100) {
        return "Unrated";
    }
    if (rating % 20 == 0) {
        return mzt_arena_printf(ui, "%d/5 (%d)", rating / 20, rating);
    }
    if (rating % 10 == 0) {
        return mzt_arena_printf(ui, "%d.5/5 (%d)", rating / 20, rating);
    }
    return mzt_arena_printf(ui, "%d / 100", rating);
}

static uint32_t dlg_pick_bg(const mzt_theme *th) {
    return th->is_dark ? th->tab_active_bg : th->album_card_selected;
}

static uint32_t dlg_accent_ink(const mzt_theme *th) {
    return th->info_text;
}

static uint32_t dlg_warn_bg(const mzt_theme *th) {
    return th->is_dark ? MZT_RGBA(72, 58, 36, 255) : MZT_RGBA(255, 245, 223, 255);
}

static uint32_t dlg_warn_ink(const mzt_theme *th) {
    return th->is_dark ? MZT_RGBA(255, 197, 130, 255) : MZT_RGBA(154, 81, 14, 255);
}

static void dlg_emit_radio_badge(mzt_ui *ui, uint32_t elem, float x, float y, bool selected, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    gishur_box badge = playlist_box(x, y, 16.0f, 16.0f);
    if (selected) {
        mzt_emit_fill(ui, elem, &badge, 8.0f, th->accent, clip);
        mzt_emit_image_xywh(ui, elem, MZT_IMG_CHECK, x + 3.0f, y + 3.0f, 10.0f, 10.0f,
                            0.0f, th->text_on_accent, clip);
    } else {
        mzt_emit_fill(ui, elem, &badge, 8.0f, th->surface_content, clip);
        mzt_emit_border(ui, elem, &badge, 8.0f, 1.25f, th->btn_border, clip);
    }
}

static float dlg_emit_pill(mzt_ui *ui, uint32_t elem, float rx, float y, const char *text,
                           uint32_t bg, uint32_t fg, uint16_t clip) {
    if (text == NULL || text[0] == '\0') {
        return 0.0f;
    }
    float pw = floorf(mzt_measure_text_w(ui, text, STYLE_CAPTION_BOLD) + 14.0f);
    if (pw < 40.0f) {
        pw = 40.0f;
    }
    gishur_box pill = playlist_box(rx - pw, y, pw, 20.0f);
    mzt_emit_fill(ui, elem, &pill, 5.0f, bg, clip);
    mzt_emit_text(ui, elem, &pill, text, STYLE_CAPTION_BOLD, fg, true, false, clip);
    return pw + 6.0f;
}

static float dlg_emit_notice_banner(mzt_ui *ui, uint32_t *elem, float x, float y, float w,
                                    const char *text, bool is_error, uint16_t clip) {
    if (text == NULL || text[0] == '\0') {
        return y;
    }
    const mzt_theme *th = ui->theme;
    uint32_t bg = is_error ? th->err_bg : th->info_bg;
    uint32_t fg = is_error ? th->err_text : th->info_text;
    uint32_t bd = is_error ? th->err_red : th->accent;
    size_t len = strlen(text);
    size_t l1 = len;
    size_t l2 = len;
    bool two_lines = mzt_wrap_two_lines(ui, text, len, w - 42.0f, STYLE_SMALL, &l1, &l2) && l2 < len;
    float h = two_lines ? 48.0f : 32.0f;
    gishur_box box = playlist_box(x, y, w, h);
    uint32_t e = (*elem)++;
    mzt_emit_fill(ui, e, &box, 7.0f, bg, clip);
    mzt_emit_border(ui, e, &box, 7.0f, 1.0f, bd, clip);
    mzt_emit_image_xywh(ui, e, is_error ? MZT_IMG_ALERT : MZT_IMG_DOCUMENT,
                        x + 10.0f, y + (two_lines ? 9.0f : 8.5f), 15.0f, 15.0f, 0.0f, fg, clip);
    float used_h = 0.0f;
    dlg_emit_wrapped_2lines(ui, e, x + 31.0f, y + (two_lines ? 7.0f : 8.0f), w - 41.0f,
                            text, STYLE_SMALL, fg, 16.0f, clip, &used_h);
    return y + h + 10.0f;
}

static float dlg_emit_empty_card(mzt_ui *ui, uint32_t *elem, float x, float y, float w,
                                 uint32_t icon_slot, uint32_t icon_bg, uint32_t icon_fg,
                                 const char *headline, const char *subline, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    bool has_sub = (subline != NULL && subline[0] != '\0');
    float h = has_sub ? 78.0f : 56.0f;
    gishur_box card = playlist_box(x, y, w, h);
    uint32_t e = (*elem)++;
    mzt_emit_fill(ui, e, &card, 9.0f, th->surface_content, clip);
    mzt_emit_border(ui, e, &card, 9.0f, 1.0f, th->border_subtle, clip);
    gishur_box med = playlist_box(x + 14.0f, y + floorf((h - 32.0f) * 0.5f), 32.0f, 32.0f);
    mzt_emit_fill(ui, e, &med, 16.0f, icon_bg, clip);
    mzt_emit_image_xywh(ui, e, icon_slot, med.x + 8.0f, med.y + 8.0f, 16.0f, 16.0f, 0.0f, icon_fg, clip);
    float tx = x + 56.0f;
    float tw = w - 70.0f;
    gishur_box hb = playlist_box(tx, y + (has_sub ? 14.0f : 18.0f), tw, 20.0f);
    mzt_emit_text(ui, (*elem)++, &hb, mzt_arena_ellipsize(ui, headline, tw, STYLE_BODY_BOLD),
                  STYLE_BODY_BOLD, th->text_primary, false, false, clip);
    if (has_sub) {
        float used_h = 0.0f;
        dlg_emit_wrapped_2lines(ui, (*elem)++, tx, y + 36.0f, tw, subline,
                                STYLE_SMALL, th->text_secondary, 16.0f, clip, &used_h);
    }
    return y + h + 10.0f;
}

static float dlg_emit_songbar(mzt_ui *ui, uint32_t *elem, float x, float y, float w,
                              const dlg_track_context *ctx, const char *fallback_sub,
                              const char *right_text, int right_rating, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    float art_sz = 44.0f;
    gishur_box art = playlist_box(x, y + 4.0f, art_sz, art_sz);
    uint32_t e = (*elem)++;
    uint32_t fallback = th->is_dark
        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
    uint32_t slot = fallback;
    if (ctx != NULL && ctx->art_path != NULL && ctx->art_path[0] != '\0') {
        float sx = ui->scale_x > 0.0f ? ui->scale_x : 1.0f;
        int phys_px = (int)lroundf(art_sz * sx);
        const char *ident = (ctx->art_key != NULL && ctx->art_key[0] != '\0')
            ? ctx->art_key : ctx->art_path;
        slot = mzt_icon_bank_resolve_png_presented_ex(&ui->icon_bank, ui->renderer_mut, th,
                                                      ctx->art_path, ident, NULL, false,
                                                      phys_px, NULL, NULL, NULL);
    }
    mzt_emit_fill(ui, e, &art, 5.0f, th->placeholder_bg, clip);
    mzt_emit_image_xywh(ui, e, slot, art.x, art.y, art.width, art.height,
                        5.0f, MZT_RGBA(255, 255, 255, 255), clip);
    mzt_emit_border(ui, e, &art, 5.0f, 1.0f, th->border_subtle, clip);

    float right_w = 0.0f;
    if (right_rating >= 0) {
        right_w = 96.0f;
        mzt_emit_stars_row(ui, (*elem)++, x + w - right_w + 4.0f, y + 26.0f,
                           right_rating, 18.0f, 15.0f, false, true, clip);
    } else if (right_text != NULL && right_text[0] != '\0') {
        right_w = floorf(mzt_measure_text_w(ui, right_text, STYLE_SMALL) + 10.0f);
        if (right_w > 130.0f) {
            right_w = 130.0f;
        }
        gishur_box rb = playlist_box(x + w - right_w, y + 16.0f, right_w, 18.0f);
        mzt_emit_text(ui, (*elem)++, &rb, right_text, STYLE_SMALL, th->text_secondary, false, true, clip);
    }

    float tx = x + art_sz + 12.0f;
    float tw = w - art_sz - 12.0f - (right_w > 0.0f ? (right_w + 8.0f) : 0.0f);
    if (tw < 60.0f) {
        tw = 60.0f;
    }
    const char *title = (ctx != NULL && ctx->title != NULL && ctx->title[0] != '\0') ? ctx->title : "Track";
    const char *sub = fallback_sub != NULL ? fallback_sub : "";
    if (ctx != NULL && ctx->artist[0] != '\0' && ctx->album[0] != '\0') {
        sub = mzt_arena_printf(ui, "%s · %s", ctx->artist, ctx->album);
    } else if (ctx != NULL && ctx->artist[0] != '\0') {
        sub = ctx->artist;
    } else if (ctx != NULL && ctx->album[0] != '\0') {
        sub = ctx->album;
    }
    gishur_box tb = playlist_box(tx, y + 6.0f, tw, 20.0f);
    mzt_emit_text(ui, (*elem)++, &tb, mzt_arena_ellipsize(ui, title, tw, STYLE_BODY_BOLD),
                  STYLE_BODY_BOLD, th->text_primary, false, false, clip);
    if (sub[0] != '\0') {
        gishur_box sb = playlist_box(tx, y + 27.0f, tw, 18.0f);
        mzt_emit_text(ui, (*elem)++, &sb, mzt_arena_ellipsize(ui, sub, tw, STYLE_SMALL),
                      STYLE_SMALL, th->text_secondary, false, false, clip);
    }
    return y + 52.0f;
}

static float dlg_emit_consequence_strip(mzt_ui *ui, uint32_t *elem, float x, float y, float w,
                                        const char *text, const char *sub_path, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    uint32_t e = (*elem)++;
    mzt_emit_image_xywh(ui, e, MZT_IMG_DOCUMENT, x + 2.0f, y + 1.0f, 15.0f, 15.0f,
                        0.0f, th->text_secondary, clip);
    float used_h = 0.0f;
    dlg_emit_wrapped_2lines(ui, e, x + 24.0f, y, w - 24.0f, text,
                            STYLE_SMALL, th->text_secondary, 16.0f, clip, &used_h);
    float next_y = y + fmaxf(used_h, 17.0f);
    if (sub_path != NULL && sub_path[0] != '\0') {
        gishur_box pb = playlist_box(x + 24.0f, next_y + 2.0f, w - 24.0f, 16.0f);
        mzt_emit_text(ui, (*elem)++, &pb, mzt_arena_ellipsize(ui, sub_path, pb.width, STYLE_CAPTION),
                      STYLE_CAPTION, th->text_muted, false, false, clip);
        next_y += 18.0f;
    }
    return next_y + 8.0f;
}

static void dlg_emit_rating_choice_card(mzt_ui *ui, uint32_t *elem, const gishur_box *card,
                                        const char *heading, int rating_val, const char *state_text,
                                        const char *caption, bool selected, bool available,
                                        int choice_idx, int row_idx, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    bool hov = !ui->dlg.combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, card);
    uint32_t bg = selected ? dlg_pick_bg(th) : (hov ? th->row_alt : th->surface_content);
    uint32_t bd = (selected || hov) ? th->accent : th->border_subtle;
    float bw = selected ? 1.5f : 1.0f;
    uint32_t e = (*elem)++;
    mzt_emit_fill(ui, e, card, 9.0f, bg, clip);
    mzt_emit_border(ui, e, card, 9.0f, bw, bd, clip);

    float pad = 13.0f;
    float inner_w = card->width - pad * 2.0f;
    gishur_box hb = playlist_box(card->x + pad, card->y + 11.0f, inner_w - 22.0f, 18.0f);
    mzt_emit_text(ui, e, &hb, heading, STYLE_SMALL_BOLD,
                  selected ? dlg_accent_ink(th) : th->text_primary, false, false, clip);
    dlg_emit_radio_badge(ui, e, card->x + card->width - pad - 16.0f, card->y + 11.0f, selected, clip);

    if (rating_val >= 0 && rating_val <= 100) {
        mzt_emit_stars_row(ui, (*elem)++, card->x + pad, card->y + 46.0f,
                           rating_val, 20.0f, 17.0f, false, true, clip);
        const char *num = mzt_arena_printf(ui, "%d / 100", rating_val);
        float star_w = 100.0f;
        if (inner_w > star_w + 46.0f) {
            gishur_box nb = playlist_box(card->x + pad + star_w + 4.0f, card->y + 38.0f,
                                         inner_w - star_w - 4.0f, 18.0f);
            mzt_emit_text(ui, (*elem)++, &nb, num, STYLE_CAPTION,
                          selected ? dlg_accent_ink(th) : th->text_secondary, false, true, clip);
        }
    } else {
        const char *label = (state_text != NULL && state_text[0] != '\0') ? state_text : "Unconfirmed";
        gishur_box sb = playlist_box(card->x + pad, card->y + 37.0f, inner_w, 20.0f);
        mzt_emit_text(ui, (*elem)++, &sb, mzt_arena_ellipsize(ui, label, inner_w, STYLE_SMALL_MEDIUM),
                      STYLE_SMALL_MEDIUM, available ? th->text_primary : th->text_muted, false, false, clip);
    }

    float used_h = 0.0f;
    uint32_t cap_col = !available ? th->text_muted : (selected ? dlg_accent_ink(th) : th->text_secondary);
    dlg_emit_wrapped_2lines(ui, (*elem)++, card->x + pad, card->y + 64.0f, inner_w,
                            caption, STYLE_CAPTION, cap_col, 15.5f, clip, &used_h);
    (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_BTN, card, DACT_WORKFLOW_SUBROW,
                                choice_idx, row_idx, heading, selected, true);
}

static const char *dlg_rating_consequence_text(mzt_ui *ui, int choice, bool can_apply, bool can_keep,
                                               int intended, const char *fields, const char *target_name) {
    if (choice == 1) {
        if (!can_apply) {
            return mzt_arena_printf(ui, "Writing the library rating to \"%s\" is not available for this item.",
                                    target_name);
        }
        if (fields[0] != '\0' && intended >= 0) {
            return mzt_arena_printf(ui, "Write %s (%s, %d / 100) to \"%s\".",
                                    fields, dlg_format_stars_label(ui, intended), intended, target_name);
        }
        if (fields[0] != '\0') {
            return mzt_arena_printf(ui, "Write %s to \"%s\".", fields, target_name);
        }
        if (intended >= 0) {
            return mzt_arena_printf(ui, "Write the library rating (%s, %d / 100) to \"%s\".",
                                    dlg_format_stars_label(ui, intended), intended, target_name);
        }
        return mzt_arena_printf(ui, "Clear rating tags in \"%s\".", target_name);
    }
    if (choice == 0) {
        if (!can_keep) {
            return mzt_arena_printf(ui, "Keeping the file rating for \"%s\" is not available for this item.",
                                    target_name);
        }
        if (intended >= 0) {
            return mzt_arena_printf(ui, "\"%s\" will stay unchanged. Your library rating stays at %s (%d / 100).",
                                    target_name, dlg_format_stars_label(ui, intended), intended);
        }
        return mzt_arena_printf(ui, "\"%s\" will stay unchanged. Your library keeps its current state.",
                                target_name);
    }
    return mzt_arena_printf(ui, "No write or keep action is currently available for \"%s\".", target_name);
}

static float dlg_emit_rating_review_panel(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem,
                                          const mzt_json *row, size_t idx, float x, float y, float w,
                                          bool ready, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    const char *title = workflow_text(row, "title");
    const char *path = workflow_text(row, "path");
    const char *file = path[0] != '\0' ? path : workflow_text(row, "file");
    const char *base = dlg_path_basename(file);
    const char *dir = dlg_path_dir(ui, file);
    const int observed = (int)mzt_json_i64(mzt_json_get(row, "observed_rating"), -1);
    const int intended = (int)mzt_json_i64(mzt_json_get(row, "intended_rating"), -1);
    const bool obs_missing = mzt_json_bool(mzt_json_get(row, "observed_missing"), false);
    const char *fields = workflow_text(row, "intended_fields");
    const char *observation = workflow_text(row, "observation");
    const char *binding = workflow_text(row, "binding");
    const char *recording = workflow_text(row, "recording");
    const bool can_apply = mzt_json_bool(mzt_json_get(row, "can_apply"), false);
    const bool can_keep = mzt_json_bool(mzt_json_get(row, "can_keep_file"), false);

    int choice = d->workflow_subrow;
    if (choice != 0 && choice != 1) {
        choice = can_apply ? 1 : (can_keep ? 0 : -1);
    }

    dlg_track_context tctx = dlg_lookup_track_context(ipc, path, title);
    char dur_buf[32] = "";
    if (tctx.duration_sec > 0.01) {
        mzt_format_duration(tctx.duration_sec, dur_buf);
    }
    const char *sub_fallback = dir[0] != '\0' ? mzt_arena_printf(ui, "%s · %s", base, dir) : file;
    gishur_box bar_hit = playlist_box(x, y, w, 52.0f);
    y = dlg_emit_songbar(ui, elem, x, y, w, &tctx, sub_fallback, dur_buf, -1, clip);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &bar_hit, DACT_WORKFLOW_ROW, (int)idx, 0,
                                tctx.title[0] != '\0' ? tctx.title : file, true, true);
    y += 8.0f;

    const char *file_state = observation[0] != '\0' ? observation
        : (obs_missing ? "No rating tags" : "Unconfirmed");
    const char *file_cap = observed >= 0
        ? mzt_arena_printf(ui, "Keep %s in the file", dlg_format_stars_label(ui, observed))
        : (obs_missing ? "Keep file without rating tags" : "Keep current file unchanged");
    if (!can_keep) {
        file_cap = mzt_arena_printf(ui, "%s (unavailable)", file_cap);
    }

    const char *lib_state = fields[0] != '\0' ? fields : "Clear rating";
    const char *lib_cap = d->review_split[0] != '\0'
        ? "Apply split correction to the file"
        : (fields[0] != '\0' ? mzt_arena_printf(ui, "Write %s to the file", fields)
           : (intended >= 0
              ? mzt_arena_printf(ui, "Write %s to the file", dlg_format_stars_label(ui, intended))
              : "Clear rating tags in the file"));
    if (!can_apply) {
        lib_cap = mzt_arena_printf(ui, "%s (unavailable)", lib_cap);
    }

    float gap = 10.0f;
    float card_w = floorf((w - gap) * 0.5f);
    float card_h = 104.0f;
    gishur_box left_card = playlist_box(x, y, card_w, card_h);
    gishur_box right_card = playlist_box(x + card_w + gap, y, w - card_w - gap, card_h);
    dlg_emit_rating_choice_card(ui, elem, &left_card, "File rating", observed, file_state,
                                file_cap, choice == 0, can_keep, 0, (int)idx, clip);
    dlg_emit_rating_choice_card(ui, elem, &right_card, "Library rating", intended, lib_state,
                                lib_cap, choice == 1, can_apply, 1, (int)idx, clip);
    y += card_h + 12.0f;

    const char *target_name = base[0] != '\0' ? base : "this file";
    const char *conseq = dlg_rating_consequence_text(ui, choice, can_apply, can_keep,
                                                     intended, fields, target_name);
    const char *detail_sub = (file[0] != '\0' && strcmp(file, base) != 0) ? file : "";
    if (binding[0] != '\0' && detail_sub[0] != '\0') {
        detail_sub = mzt_arena_printf(ui, "%s · %s", detail_sub, binding);
    } else if (binding[0] != '\0') {
        detail_sub = binding;
    }
    y = dlg_emit_consequence_strip(ui, elem, x, y, w, conseq, detail_sub, clip);

    const char *apply_lbl = d->review_split[0] != '\0' ? "Apply correction" : "Apply to file";
    float apply_w = fmaxf(108.0f, floorf(mzt_measure_text_w(ui, apply_lbl, STYLE_SMALL_BOLD) + 26.0f));
    float keep_w = fmaxf(88.0f, floorf(mzt_measure_text_w(ui, "Keep file", STYLE_SMALL_BOLD) + 24.0f));
    float act_h = 30.0f;
    gishur_box apply_b = playlist_box(x + w - apply_w, y, apply_w, act_h);
    gishur_box keep_b = playlist_box(apply_b.x - 8.0f - keep_w, y, keep_w, act_h);
    if (!d->workflow_recording[0] && recording[0] != '\0') {
        float rec_w = fmaxf(126.0f, floorf(mzt_measure_text_w(ui, "Review recording...", STYLE_SMALL_MEDIUM) + 22.0f));
        if (x + rec_w + 8.0f <= keep_b.x) {
            gishur_box rec_b = playlist_box(x, y, rec_w, act_h);
            dlg_emit_btn(ui, (*elem)++, &rec_b, "Review recording...", false, false, clip,
                         DACT_REVIEW_RESOLVE, (int)idx, 2, true);
        }
    }
    dlg_emit_btn_ex(ui, (*elem)++, &keep_b, "Keep file", choice == 0, false,
                    ready && can_keep, clip, DACT_REVIEW_RESOLVE, (int)idx, 1, true);
    dlg_emit_btn_ex(ui, (*elem)++, &apply_b, apply_lbl, choice != 0, false,
                    ready && can_apply, clip, DACT_REVIEW_RESOLVE, (int)idx, 0, true);
    return y + act_h + 6.0f;
}

static float dlg_emit_rating_summary_row(mzt_ui *ui, uint32_t *elem, const mzt_json *row,
                                         size_t idx, float bx, float y, float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const char *title = workflow_text(row, "title");
    const char *path = workflow_text(row, "path");
    const char *file = path[0] != '\0' ? path : workflow_text(row, "file");
    const int observed = (int)mzt_json_i64(mzt_json_get(row, "observed_rating"), -1);
    const int intended = (int)mzt_json_i64(mzt_json_get(row, "intended_rating"), -1);
    const char *fields = workflow_text(row, "intended_fields");
    const char *obs_txt = observed >= 0 ? dlg_format_rating_compact(ui, observed)
        : (mzt_json_bool(mzt_json_get(row, "observed_missing"), false) ? "No tags" : "Unconfirmed");
    const char *int_txt = fields[0] != '\0' ? fields
        : (intended >= 0 ? dlg_format_rating_compact(ui, intended) : "Clear");
    const char *diff_txt = mzt_arena_printf(ui, "File %s · Lib %s", obs_txt, int_txt);

    gishur_box item = playlist_box(bx, y, bw, 46.0f);
    bool hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &item);
    uint32_t re = (*elem)++;
    mzt_emit_fill(ui, re, &item, 8.0f, hov ? th->row_alt : th->surface_content, bclip);
    mzt_emit_border(ui, re, &item, 8.0f, 1.0f, hov ? th->accent : th->border_subtle, bclip);
    float pill_w = dlg_emit_pill(ui, re, item.x + item.width - 10.0f, item.y + 13.0f,
                                 diff_txt, th->btn_normal, th->text_secondary, bclip);
    float tw = item.width - 24.0f - pill_w;
    if (tw < 80.0f) {
        tw = 80.0f;
    }
    gishur_box tb = playlist_box(item.x + 12.0f, item.y + 6.0f, tw, 18.0f);
    gishur_box sb = playlist_box(item.x + 12.0f, item.y + 24.0f, tw, 16.0f);
    const char *row_title = title[0] != '\0' ? title : dlg_path_basename(file);
    mzt_emit_text(ui, (*elem)++, &tb, mzt_arena_ellipsize(ui, row_title, tw, STYLE_SMALL_BOLD),
                  STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
    mzt_emit_text(ui, (*elem)++, &sb, mzt_arena_ellipsize(ui, file, tw, STYLE_CAPTION),
                  STYLE_CAPTION, th->text_secondary, false, false, bclip);
    (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &item, DACT_WORKFLOW_ROW, (int)idx, 0,
                                row_title, false, true);
    return y + 52.0f;
}

static float dlg_emit_rating_splits(mzt_ui *ui, uint32_t *elem, const mzt_json *splits,
                                    float bx, float y, float bw, bool ready, uint16_t bclip) {
    size_t split_count = mzt_json_len(splits);
    if (split_count == 0U) {
        return y;
    }
    const mzt_theme *th = ui->theme;
    y += 6.0f;
    dlg_emit_section_hdr(ui, (*elem)++, bx, y, bw, "Recording split options", bclip);
    y += 20.0f;
    float used_h = 0.0f;
    dlg_emit_wrapped_2lines(ui, (*elem)++, bx, y, bw,
        "Split linked recordings when files belong to different tracks, or revisit a previous split.",
        STYLE_CAPTION, th->text_secondary, 15.5f, bclip, &used_h);
    y += used_h + 8.0f;
    for (size_t i = 0U; i < split_count; ++i) {
        const mzt_json *choice = mzt_json_at(splits, i);
        const bool is_split = mzt_json_bool(mzt_json_get(choice, "split"), false);
        gishur_box sbox = playlist_box(bx, y, bw, 32.0f);
        const char *lbl = mzt_arena_printf(ui, "%s (%s / %s)",
            is_split ? "Review previous split" : "Split recording",
            workflow_text(choice, "left"), workflow_text(choice, "right"));
        dlg_emit_btn_ex(ui, (*elem)++, &sbox, mzt_arena_ellipsize(ui, lbl, bw - 20.0f, STYLE_SMALL_MEDIUM),
                        false, false, ready, bclip, DACT_REVIEW_SPLIT, (int)i, is_split ? 1 : 0, true);
        y += 38.0f;
    }
    return y;
}

static float dlg_emit_rating_review(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem,
                                    float bx, float y, float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_json *reply = workflow_data(ipc, MZT_WORKFLOW_RATING_REVIEW);
    const mzt_json *rows = mzt_json_get(reply, "items");
    const mzt_json *splits = mzt_json_get(reply, "splits");
    const size_t count = mzt_json_len(rows);
    const bool ready = workflow_button_ready(ipc);

    if (d->notice[0] != '\0') {
        y = dlg_emit_notice_banner(ui, elem, bx, y, bw, d->notice, d->notice_is_error, bclip);
    }
    if (d->review_split[0] != '\0') {
        y = dlg_emit_notice_banner(ui, elem, bx, y, bw,
            "Reviewing recording after split. Apply correction or keep the file as is.", false, bclip);
    } else if (d->workflow_recording[0] != '\0') {
        const char *rec = workflow_text(reply, "recording");
        y = dlg_emit_notice_banner(ui, elem, bx, y, bw,
            mzt_arena_printf(ui, "Recording scope: %s", rec[0] != '\0' ? rec : d->workflow_recording),
            false, bclip);
    } else if (d->review_before > 0) {
        y = dlg_emit_notice_banner(ui, elem, bx, y, bw,
            "Showing older pending rating reviews. Use Pending writes to return to the latest items.",
            false, bclip);
    }

    if (count == 0U) {
        const char *error = workflow_text(reply, "error");
        bool loading = reply == NULL && ipc != NULL && ipc->conn == MZT_CONN_CONNECTED;
        if (error[0] != '\0') {
            y = dlg_emit_empty_card(ui, elem, bx, y, bw, MZT_IMG_ALERT, th->err_bg, th->err_red,
                                    error, "Retry with Refresh after checking the library or file.", bclip);
        } else if (loading) {
            y = dlg_emit_empty_card(ui, elem, bx, y, bw, MZT_IMG_DOCUMENT, th->info_bg, th->accent,
                                    "Loading rating review...",
                                    "Inspecting pending file and library rating differences.", bclip);
        } else {
            y = dlg_emit_empty_card(ui, elem, bx, y, bw, MZT_IMG_CHECK, th->ok_bg, th->ok_green,
                                    "No pending rating reviews.",
                                    "File and library ratings are currently in sync.", bclip);
        }
    } else if (count == 1U) {
        y = dlg_emit_rating_review_panel(ui, ipc, elem, mzt_json_at(rows, 0U), 0U, bx, y, bw, ready, bclip);
    } else {
        int active_row = (d->workflow_row >= 0 && (size_t)d->workflow_row < count) ? d->workflow_row : 0;
        gishur_box summary = playlist_box(bx, y, bw, 18.0f);
        mzt_emit_text(ui, (*elem)++, &summary, mzt_arena_printf(ui, "%zu pending rating changes", count),
                      STYLE_SMALL_BOLD, th->text_secondary, false, false, bclip);
        y += 24.0f;
        for (size_t i = 0U; i < count; ++i) {
            const mzt_json *row = mzt_json_at(rows, i);
            if ((int)i == active_row) {
                float panel_top = y;
                float pad = 12.0f;
                gishur_box frame_bg = playlist_box(bx, panel_top, bw, 278.0f);
                uint32_t bg_elem = (*elem)++;
                float inner_y = dlg_emit_rating_review_panel(ui, ipc, elem, row, i, bx + pad,
                                                             panel_top + pad, bw - pad * 2.0f, ready, bclip);
                frame_bg.height = (inner_y - panel_top) + 6.0f;
                mzt_emit_border(ui, bg_elem, &frame_bg, 9.0f, 1.0f, th->border_subtle, bclip);
                y = panel_top + frame_bg.height + 10.0f;
            } else {
                y = dlg_emit_rating_summary_row(ui, elem, row, i, bx, y, bw, bclip);
            }
        }
    }
    return dlg_emit_rating_splits(ui, elem, splits, bx, y, bw, ready, bclip);
}

static const char *dlg_format_copy_quality(mzt_ui *ui, const mzt_json *copy) {
    const char *quality = workflow_text(copy, "quality");
    const int64_t bytes = mzt_json_i64(mzt_json_get(copy, "size_bytes"), 0);
    char sz_buf[24] = "";
    if (bytes > 0) {
        mzt_format_bytes((uint64_t)bytes, sz_buf);
    }
    if (quality[0] == '\0') {
        const char *codec = workflow_text(copy, "codec");
        int bit_depth = (int)mzt_json_i64(mzt_json_get(copy, "bit_depth"), 0);
        int sr = (int)mzt_json_i64(mzt_json_get(copy, "sample_rate_hz"), 0);
        int kbps = (int)mzt_json_i64(mzt_json_get(copy, "bitrate_kbps"), 0);
        if (codec[0] != '\0' && bit_depth > 0 && sr > 0) {
            quality = mzt_arena_printf(ui, "%s %d-bit / %.1f kHz", codec, bit_depth, (double)sr / 1000.0);
        } else if (codec[0] != '\0' && kbps > 0) {
            quality = mzt_arena_printf(ui, "%s %d kbps", codec, kbps);
        } else if (codec[0] != '\0') {
            quality = codec;
        }
    }
    if (quality[0] != '\0' && sz_buf[0] != '\0') {
        return mzt_arena_printf(ui, "%s · %s", quality, sz_buf);
    }
    if (quality[0] != '\0') {
        return quality;
    }
    if (sz_buf[0] != '\0') {
        return mzt_arena_printf(ui, "%s", sz_buf);
    }
    return "Audio file copy";
}

static float dlg_emit_duplicate_group_copies(mzt_ui *ui, uint32_t *elem, const mzt_json *copies,
                                             size_t group_idx, bool group_pinned, bool ready,
                                             float bx, float y, float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const size_t n_copies = mzt_json_len(copies);
    const char *sel_path = "";
    bool sel_is_pinned = false;
    for (size_t j = 0U; j < n_copies; ++j) {
        const mzt_json *copy = mzt_json_at(copies, j);
        const char *cpath = workflow_text(copy, "path");
        const bool is_pinned = mzt_json_bool(mzt_json_get(copy, "pinned"), false);
        const bool is_best = mzt_json_bool(mzt_json_get(copy, "best"), false);
        const bool is_sel = (d->workflow_subrow == (int)j);
        if (is_sel) {
            sel_path = cpath;
            sel_is_pinned = is_pinned;
        }
        gishur_box cbox = playlist_box(bx + 12.0f, y, bw - 12.0f, 50.0f);
        bool chov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &cbox);
        uint32_t ce = (*elem)++;
        mzt_emit_fill(ui, ce, &cbox, 8.0f,
                      is_sel ? dlg_pick_bg(th) : (chov ? th->row_alt : th->surface_content), bclip);
        mzt_emit_border(ui, ce, &cbox, 8.0f, is_sel ? 1.5f : 1.0f,
                        (is_sel || chov) ? th->accent : th->border_subtle, bclip);
        dlg_emit_radio_badge(ui, ce, cbox.x + 11.0f, cbox.y + 17.0f, is_sel, bclip);

        float crx = cbox.x + cbox.width - 10.0f;
        if (is_pinned) {
            crx -= dlg_emit_pill(ui, ce, crx, cbox.y + 7.0f, "Pinned", th->ok_bg, th->ok_text, bclip);
        }
        if (is_best) {
            crx -= dlg_emit_pill(ui, ce, crx, cbox.y + 7.0f, "Best quality", th->info_bg, th->info_text, bclip);
        }
        float p_w = (crx - 6.0f) - (cbox.x + 36.0f);
        if (p_w < 90.0f) {
            p_w = 90.0f;
        }
        gishur_box pb = playlist_box(cbox.x + 36.0f, cbox.y + 7.0f, p_w, 18.0f);
        mzt_emit_text(ui, (*elem)++, &pb, mzt_arena_ellipsize(ui, cpath, p_w, STYLE_SMALL_MEDIUM),
                      STYLE_SMALL_MEDIUM, is_sel ? dlg_accent_ink(th) : th->text_primary, false, false, bclip);
        gishur_box mb = playlist_box(cbox.x + 36.0f, cbox.y + 27.0f, cbox.width - 46.0f, 16.0f);
        const char *qline = dlg_format_copy_quality(ui, copy);
        mzt_emit_text(ui, (*elem)++, &mb, mzt_arena_ellipsize(ui, qline, mb.width, STYLE_CAPTION),
                      STYLE_CAPTION, th->text_secondary, false, false, bclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &cbox, DACT_WORKFLOW_SUBROW, (int)j, (int)group_idx,
                                    cpath, is_sel, true);
        y += 56.0f;
    }

    const char *conseq = NULL;
    if (sel_path[0] != '\0') {
        const char *base = dlg_path_basename(sel_path);
        conseq = sel_is_pinned
            ? mzt_arena_printf(ui, "\"%s\" is currently pinned for this group. Other copies stay untouched.", base)
            : mzt_arena_printf(ui, "Pin \"%s\" as the preferred copy. Other copies stay on disk untouched.", base);
    } else {
        conseq = group_pinned
            ? "Select a copy to change the pin, or unpin to return to automatic quality selection."
            : "Select a copy to pin it as preferred. Automatic quality selection is active.";
    }
    y = dlg_emit_consequence_strip(ui, elem, bx + 12.0f, y + 2.0f, bw - 12.0f, conseq, "", bclip);

    float pin_w = fmaxf(132.0f, floorf(mzt_measure_text_w(ui, "Pin selected copy", STYLE_SMALL_BOLD) + 24.0f));
    float unpin_w = fmaxf(108.0f, floorf(mzt_measure_text_w(ui, "Unpin group", STYLE_SMALL_MEDIUM) + 24.0f));
    gishur_box pin_b = playlist_box(bx + bw - pin_w, y, pin_w, 28.0f);
    gishur_box unpin_b = playlist_box(pin_b.x - 8.0f - unpin_w, y, unpin_w, 28.0f);
    dlg_emit_btn_ex(ui, (*elem)++, &unpin_b, "Unpin group", false, false,
                    ready && group_pinned, bclip, DACT_DUPLICATE_PIN, (int)group_idx, 1, true);
    dlg_emit_btn_ex(ui, (*elem)++, &pin_b, "Pin selected copy", true, false,
                    ready && d->workflow_subrow >= 0 && (size_t)d->workflow_subrow < n_copies,
                    bclip, DACT_DUPLICATE_PIN, (int)group_idx, 0, true);
    return y + 38.0f;
}

static float dlg_emit_duplicate_copies(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem,
                                       float bx, float y, float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_json *reply = workflow_data(ipc, MZT_WORKFLOW_DUPLICATE_COPIES);
    const mzt_json *groups = mzt_json_get(reply, "groups");
    const size_t count = mzt_json_len(groups);
    const bool ready = workflow_button_ready(ipc);

    if (d->notice[0] != '\0') {
        y = dlg_emit_notice_banner(ui, elem, bx, y, bw, d->notice, d->notice_is_error, bclip);
    }
    if (count == 0U) {
        const char *error = workflow_text(reply, "error");
        bool loading = reply == NULL && ipc != NULL && ipc->conn == MZT_CONN_CONNECTED;
        if (error[0] != '\0') {
            return dlg_emit_empty_card(ui, elem, bx, y, bw, MZT_IMG_ALERT, th->err_bg, th->err_red,
                                       error, "Use Refresh to retry loading duplicate groups.", bclip);
        }
        if (loading) {
            return dlg_emit_empty_card(ui, elem, bx, y, bw, MZT_IMG_DOCUMENT, th->info_bg, th->accent,
                                       "Loading duplicate copies...",
                                       "Checking library groups with multiple audio files.", bclip);
        }
        return dlg_emit_empty_card(ui, elem, bx, y, bw, MZT_IMG_CHECK, th->ok_bg, th->ok_green,
                                   "No duplicate groups found.",
                                   "Each analyzed track currently has a single copy in your library.", bclip);
    }

    float used_h = 0.0f;
    dlg_emit_wrapped_2lines(ui, (*elem)++, bx, y, bw,
        mzt_arena_printf(ui, "%zu duplicate %s. Pinning prefers one copy without modifying or deleting files.",
                         count, count == 1U ? "group" : "groups"),
        STYLE_SMALL, th->text_secondary, 16.0f, bclip, &used_h);
    y += used_h + 10.0f;

    for (size_t i = 0U; i < count; ++i) {
        const mzt_json *group = mzt_json_at(groups, i);
        const mzt_json *copies = mzt_json_get(group, "copies");
        const size_t n_copies = mzt_json_len(copies);
        const mzt_json *first = mzt_json_at(copies, 0U);
        const char *title = workflow_text(first, "title");
        const char *artist = workflow_text(first, "artist");
        const char *album = workflow_text(first, "album");
        const char *hdr_title = title[0] != '\0' ? title : workflow_text(first, "path");
        bool expanded = (d->workflow_row == (int)i);

        bool group_pinned = false;
        for (size_t j = 0U; j < n_copies; ++j) {
            if (mzt_json_bool(mzt_json_get(mzt_json_at(copies, j), "pinned"), false)) {
                group_pinned = true;
            }
        }

        bool has_sub = artist[0] != '\0' || album[0] != '\0';
        float hdr_h = has_sub ? 46.0f : 36.0f;
        gishur_box hdr = playlist_box(bx, y, bw, hdr_h);
        bool hdr_hov = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &hdr);
        uint32_t he = (*elem)++;
        mzt_emit_fill(ui, he, &hdr, 9.0f,
                      expanded ? dlg_pick_bg(th) : (hdr_hov ? th->row_alt : th->surface_content), bclip);
        mzt_emit_border(ui, he, &hdr, 9.0f, expanded ? 1.5f : 1.0f,
                        (expanded || hdr_hov) ? th->accent : th->border_subtle, bclip);
        mzt_emit_image_xywh(ui, he, expanded ? MZT_IMG_CHEVRON_DOWN : MZT_IMG_CHEVRON_RIGHT,
                            hdr.x + 11.0f, hdr.y + floorf((hdr_h - 12.0f) * 0.5f), 12.0f, 12.0f,
                            0.0f, expanded ? dlg_accent_ink(th) : th->text_secondary, bclip);

        float rx_pill = hdr.x + hdr.width - 10.0f;
        rx_pill -= dlg_emit_pill(ui, he, rx_pill, hdr.y + floorf((hdr_h - 20.0f) * 0.5f),
                                 mzt_arena_printf(ui, "%zu copies", n_copies),
                                 th->btn_normal, th->text_secondary, bclip);
        if (group_pinned) {
            rx_pill -= dlg_emit_pill(ui, he, rx_pill, hdr.y + floorf((hdr_h - 20.0f) * 0.5f),
                                     "Pinned", th->ok_bg, th->ok_text, bclip);
        }
        float title_w = (rx_pill - 6.0f) - (hdr.x + 30.0f);
        if (title_w < 80.0f) {
            title_w = 80.0f;
        }
        gishur_box tb = playlist_box(hdr.x + 30.0f, hdr.y + (has_sub ? 6.0f : 9.0f), title_w, 18.0f);
        mzt_emit_text(ui, (*elem)++, &tb, mzt_arena_ellipsize(ui, hdr_title, title_w, STYLE_SMALL_BOLD),
                      STYLE_SMALL_BOLD, expanded ? dlg_accent_ink(th) : th->text_primary, false, false, bclip);
        if (has_sub) {
            const char *sub_txt = (artist[0] != '\0' && album[0] != '\0')
                ? mzt_arena_printf(ui, "%s · %s", artist, album)
                : (artist[0] != '\0' ? artist : album);
            gishur_box sb = playlist_box(hdr.x + 30.0f, hdr.y + 24.0f, title_w, 16.0f);
            mzt_emit_text(ui, (*elem)++, &sb, mzt_arena_ellipsize(ui, sub_txt, title_w, STYLE_CAPTION),
                          STYLE_CAPTION, th->text_secondary, false, false, bclip);
        }
        (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &hdr, DACT_WORKFLOW_ROW, (int)i, 0,
                                    hdr_title, expanded, true);
        y += hdr_h + 8.0f;
        if (expanded) {
            y = dlg_emit_duplicate_group_copies(ui, elem, copies, i, group_pinned, ready, bx, y, bw, bclip);
        }
    }
    return y;
}

static float dlg_emit_annotation_section(mzt_ui *ui, uint32_t *elem, const mzt_json *section,
                                         bool is_rating, float bx, float y, float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_json *values = mzt_json_get(section, "values");
    const bool complete = annotation_complete(section);
    const bool is_conflict = complete && mzt_json_bool(mzt_json_get(section, "conflict"), false);
    const size_t n_vals = complete ? mzt_json_len(values) : 0U;
    const char *status = !complete ? " · Unknown" : n_vals == 0U ? " · Never set" :
        is_conflict ? " · Conflict" : "";
    gishur_box shdr = playlist_box(bx, y, bw, 20.0f);
    mzt_emit_text(ui, (*elem)++, &shdr,
                  mzt_arena_printf(ui, "%s%s", is_rating ? "Rating" : "Preference", status),
                  STYLE_BODY_BOLD, is_conflict ? dlg_warn_ink(th) : th->text_primary,
                  false, false, bclip);
    y += 24.0f;
    if (!complete) {
        return y;
    }
    if (n_vals == 0U) {
        gishur_box empty = playlist_box(bx, y, bw, 34.0f);
        uint32_t ee = (*elem)++;
        mzt_emit_fill(ui, ee, &empty, 8.0f, th->surface_content, bclip);
        mzt_emit_border(ui, ee, &empty, 8.0f, 1.0f, th->border_subtle, bclip);
        gishur_box et = playlist_box(bx + 12.0f, y + 8.0f, bw - 24.0f, 18.0f);
        mzt_emit_text(ui, (*elem)++, &et, "No saved revisions recorded.",
                      STYLE_SMALL, th->text_secondary, false, false, bclip);
        return y + 44.0f;
    }
    float card_h = (float)n_vals * 50.0f + 8.0f;
    gishur_box scard = playlist_box(bx, y, bw, card_h);
    uint32_t ce = (*elem)++;
    mzt_emit_fill(ui, ce, &scard, 9.0f, th->surface_content, bclip);
    mzt_emit_border(ui, ce, &scard, 9.0f, 1.0f, is_conflict ? th->status_warn : th->border_subtle, bclip);
    float ry = y + 4.0f;
    for (size_t i = 0U; i < n_vals; ++i) {
        if (i > 0U) {
            mzt_emit_fill_xywh(ui, ce, bx + 12.0f, ry - 2.0f, bw - 24.0f, 1.0f, 0.0f,
                               th->border_subtle, bclip);
        }
        if (ry + 48.0f >= d->body_rect.y && ry < d->body_rect.y + d->body_rect.height) {
            const mzt_json *entry = mzt_json_at(values, i);
            const char *val_str = annotation_value(ui, entry, is_rating);
            double raw_num = mzt_json_num(mzt_json_get(entry, "value"), -1.0);
            bool has_stars = (is_rating && val_str != NULL && raw_num >= 0.0 && raw_num <= 100.0 &&
                              raw_num == (int)raw_num);
            float star_reserve = has_stars ? 96.0f : 0.0f;
            /* Emit key and origin as consecutive texts on one element for kv-field checks. */
            dlg_emit_kv_row(ui, (*elem)++, bx + 14.0f, ry + 4.0f, bw - 28.0f - star_reserve,
                            96.0f, val_str != NULL ? val_str : "Unknown",
                            workflow_text(entry, "origin"), bclip);
            if (has_stars) {
                mzt_emit_stars_row(ui, (*elem)++, bx + bw - 102.0f, ry + 13.0f,
                                   (int)raw_num, 17.0f, 14.0f, false, true, bclip);
            }
            dlg_emit_kv_row(ui, (*elem)++, bx + 14.0f, ry + 24.0f, bw - 28.0f,
                            96.0f, "Revision", workflow_text(entry, "id"), bclip);
        }
        ry += 50.0f;
    }
    return y + card_h + 12.0f;
}

static float dlg_emit_annotation_details(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem,
                                         float bx, float y, float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    if (!mzt_ipc_has_active_track(ipc) || !d->workflow_path[0] ||
        d->annotation_generation != ipc->current_track_gen ||
        strcmp(d->workflow_path, ipc->current_path) != 0 ||
        strcmp(d->workflow_key, ipc->current_ext_connection_id) != 0) {
        const char *head = d->workflow_path[0] != '\0'
            ? "Playback changed. Reopen details." : "No track playing";
        const char *sub = d->workflow_path[0] != '\0'
            ? "Annotation details remain bound to the track that was playing when opened."
            : "Start playback to inspect saved rating and preference revisions.";
        return dlg_emit_empty_card(ui, elem, bx, y, bw, MZT_IMG_ALERT, th->info_bg, th->accent,
                                   head, sub, bclip);
    }

    dlg_track_context tctx = dlg_lookup_track_context(ipc, d->workflow_path,
        ipc->current_title[0] != '\0' ? ipc->current_title : d->workflow_path);
    int live_rating = (ipc->current_rating >= 0 && ipc->current_rating <= 100) ? ipc->current_rating : -1;
    y = dlg_emit_songbar(ui, elem, bx, y, bw, &tctx, d->workflow_path, "", live_rating, bclip);
    y += 8.0f;

    const char *pref = ipc->current_preference;
    const char *score = live_rating >= 0 ? mzt_arena_printf(ui, "%d / 100", live_rating) : "Unknown";
    const char *preference = strcmp(pref, "neutral") == 0 ? "Neutral" : strcmp(pref, "like") == 0
        ? "Liked" : strcmp(pref, "dislike") == 0 ? "Disliked" : "Unknown";
    const mzt_json *reply = annotation_reply(d, ipc);

    float sum_h = reply != NULL ? 86.0f : 56.0f;
    gishur_box sum_card = playlist_box(bx, y, bw, sum_h);
    uint32_t se = (*elem)++;
    mzt_emit_fill(ui, se, &sum_card, 9.0f, th->surface_content, bclip);
    mzt_emit_border(ui, se, &sum_card, 9.0f, 1.0f, th->border_subtle, bclip);
    float half_w = floorf(bw * 0.5f);
    mzt_emit_fill_xywh(ui, se, bx + half_w, y + 10.0f, 1.0f, 36.0f, 0.0f, th->border_subtle, bclip);
    gishur_box lk = playlist_box(bx + 14.0f, y + 8.0f, half_w - 22.0f, 16.0f);
    gishur_box lv = playlist_box(bx + 14.0f, y + 26.0f, half_w - 22.0f, 20.0f);
    gishur_box rk = playlist_box(bx + half_w + 14.0f, y + 8.0f, bw - half_w - 22.0f, 16.0f);
    gishur_box rv = playlist_box(bx + half_w + 14.0f, y + 26.0f, bw - half_w - 22.0f, 20.0f);
    mzt_emit_text(ui, se, &lk, "Playback rating", STYLE_CAPTION, th->text_secondary, false, false, bclip);
    mzt_emit_text(ui, (*elem)++, &lv, score, STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
    mzt_emit_text(ui, se, &rk, "Playback preference", STYLE_CAPTION, th->text_secondary, false, false, bclip);
    mzt_emit_text(ui, (*elem)++, &rv, preference, STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
    if (reply != NULL) {
        mzt_emit_fill_xywh(ui, se, bx + 1.0f, y + 54.0f, bw - 2.0f, 1.0f, 0.0f, th->border_subtle, bclip);
        dlg_emit_kv_row(ui, (*elem)++, bx + 14.0f, y + 60.0f, bw - 28.0f, 96.0f,
                        "Recording", workflow_text(reply, "recording"), bclip);
    }
    y += sum_h + 14.0f;

    if (reply == NULL) {
        bool pending = annotation_pending(d, ipc);
        return dlg_emit_empty_card(ui, elem, bx, y, bw,
                                   pending ? MZT_IMG_DOCUMENT : MZT_IMG_ALERT,
                                   pending ? th->info_bg : th->err_bg,
                                   pending ? th->accent : th->err_red,
                                   pending ? "Inspecting personal annotations..."
                                           : "Personal annotations unavailable",
                                   pending ? "Reading saved revision heads for the playing recording."
                                           : "No personal annotation record was returned for this track.",
                                   bclip);
    }
    y = dlg_emit_annotation_section(ui, elem, mzt_json_get(reply, "rating"), true, bx, y, bw, bclip);
    return dlg_emit_annotation_section(ui, elem, mzt_json_get(reply, "preference"), false, bx, y, bw, bclip);
}

static void dlg_emit_annotation_conflict_card(mzt_ui *ui, uint32_t *elem, const gishur_box *card,
                                              const mzt_json *entry, int kind, size_t idx,
                                              bool ready, uint16_t clip) {
    const mzt_theme *th = ui->theme;
    const char *label = annotation_value(ui, entry, kind != 0);
    const bool resolvable = annotation_resolvable(entry, label);
    const char *origin = workflow_text(entry, "origin");
    const char *rev_id = workflow_text(entry, "id");
    uint32_t e = (*elem)++;
    mzt_emit_fill(ui, e, card, 9.0f, th->surface_content, clip);
    mzt_emit_border(ui, e, card, 9.0f, 1.0f, th->border_subtle, clip);

    float pad = 12.0f;
    float iw = card->width - pad * 2.0f;
    gishur_box val_b = playlist_box(card->x + pad, card->y + 10.0f, iw, 20.0f);
    mzt_emit_text(ui, (*elem)++, &val_b, label != NULL ? label : "Unknown",
                  STYLE_BODY_BOLD, th->text_primary, false, false, clip);

    float mid_y = card->y + 33.0f;
    if (kind != 0) {
        double score = mzt_json_num(mzt_json_get(entry, "value"), -1.0);
        if (label != NULL && score >= 0.0 && score <= 100.0 && score == (int)score) {
            mzt_emit_stars_row(ui, (*elem)++, card->x + pad, mid_y + 8.0f,
                               (int)score, 19.0f, 16.0f, false, true, clip);
        }
    } else {
        const char *pref = workflow_text(entry, "value");
        if (strcmp(pref, "like") == 0) {
            mzt_emit_image_xywh(ui, e, MZT_IMG_HEART_FILLED, card->x + pad, mid_y + 1.0f,
                                15.0f, 15.0f, 0.0f, th->accent, clip);
        } else if (strcmp(pref, "dislike") == 0) {
            mzt_emit_image_xywh(ui, e, MZT_IMG_DISLIKE, card->x + pad, mid_y + 1.0f,
                                15.0f, 15.0f, 0.0f, th->text_secondary, clip);
        }
    }

    gishur_box orig_b = playlist_box(card->x + pad, card->y + 56.0f, iw, 17.0f);
    mzt_emit_text(ui, (*elem)++, &orig_b,
                  mzt_arena_ellipsize(ui, mzt_arena_printf(ui, "Source: %s",
                                                           origin[0] != '\0' ? origin : "Unknown"),
                                      iw, STYLE_SMALL),
                  STYLE_SMALL, th->text_secondary, false, false, clip);
    gishur_box id_b = playlist_box(card->x + pad, card->y + 74.0f, iw, 16.0f);
    mzt_emit_text(ui, (*elem)++, &id_b,
                  mzt_arena_ellipsize(ui, mzt_arena_printf(ui, "Revision: %s",
                                                           rev_id[0] != '\0' ? rev_id : "-"),
                                      iw, STYLE_CAPTION),
                  STYLE_CAPTION, th->text_muted, false, false, clip);

    gishur_box btn = playlist_box(card->x + pad, card->y + card->height - 38.0f, iw, 28.0f);
    const char *btn_lbl = resolvable
        ? mzt_arena_printf(ui, "Keep %s", label)
        : "Cannot select";
    dlg_emit_btn_ex(ui, (*elem)++, &btn, mzt_arena_ellipsize(ui, btn_lbl, iw - 12.0f, STYLE_SMALL_MEDIUM),
                    false, false, resolvable && ready, clip, DACT_ANNOTATION_RESOLVE, (int)idx, kind, true);
}

static float dlg_emit_annotation_conflict(mzt_ui *ui, const mzt_ipc_state *ipc, uint32_t *elem,
                                          float bx, float y, float bw, uint16_t bclip) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    const mzt_json *reply = annotation_reply(d, ipc);
    if (!annotation_complete(mzt_json_get(reply, "rating")) ||
        !annotation_complete(mzt_json_get(reply, "preference"))) {
        reply = NULL;
    }

    if (d->notice[0] != '\0') {
        y = dlg_emit_notice_banner(ui, elem, bx, y, bw, d->notice, d->notice_is_error, bclip);
    }

    const char *rec = reply != NULL ? workflow_text(reply, "recording") : "";
    if (d->workflow_path[0] != '\0' || rec[0] != '\0') {
        dlg_track_context tctx = dlg_lookup_track_context(ipc, d->workflow_path,
            d->workflow_path[0] != '\0' ? dlg_path_basename(d->workflow_path) : rec);
        const char *sub_fb = rec[0] != '\0' ? mzt_arena_printf(ui, "Recording: %s", rec) : d->workflow_path;
        y = dlg_emit_songbar(ui, elem, bx, y, bw, &tctx, sub_fb, "", -1, bclip);
        y += 10.0f;
    }

    bool ready = workflow_button_ready(ipc);
    bool conflict = false;
    for (int kind = 0; kind < 2; ++kind) {
        const mzt_json *section = mzt_json_get(reply, kind == 0 ? "preference" : "rating");
        if (!mzt_json_bool(mzt_json_get(section, "conflict"), false)) {
            continue;
        }
        conflict = true;
        const mzt_json *values = mzt_json_get(section, "values");
        const size_t n_vals = mzt_json_len(values);
        gishur_box shdr = playlist_box(bx, y, bw - 140.0f, 20.0f);
        mzt_emit_text(ui, (*elem)++, &shdr, kind == 0 ? "Preference" : "Rating override",
                      STYLE_BODY_BOLD, th->text_primary, false, false, bclip);
        (void)dlg_emit_pill(ui, (*elem)++, bx + bw, y,
                            mzt_arena_printf(ui, "%zu competing revisions", n_vals),
                            dlg_warn_bg(th), dlg_warn_ink(th), bclip);
        y += 24.0f;

        float used_h = 0.0f;
        dlg_emit_wrapped_2lines(ui, (*elem)++, bx, y, bw,
            "Choose which revision to keep in your library. Audio files are not modified.",
            STYLE_SMALL, th->text_secondary, 16.0f, bclip, &used_h);
        y += used_h + 10.0f;

        float card_h = 138.0f;
        if (n_vals == 2U) {
            float gap = 10.0f;
            float cw = floorf((bw - gap) * 0.5f);
            gishur_box c0 = playlist_box(bx, y, cw, card_h);
            gishur_box c1 = playlist_box(bx + cw + gap, y, bw - cw - gap, card_h);
            dlg_emit_annotation_conflict_card(ui, elem, &c0, mzt_json_at(values, 0U), kind, 0U, ready, bclip);
            dlg_emit_annotation_conflict_card(ui, elem, &c1, mzt_json_at(values, 1U), kind, 1U, ready, bclip);
            y += card_h + 14.0f;
        } else {
            for (size_t i = 0U; i < n_vals; ++i) {
                gishur_box ci = playlist_box(bx, y, bw, card_h);
                dlg_emit_annotation_conflict_card(ui, elem, &ci, mzt_json_at(values, i), kind, i, ready, bclip);
                y += card_h + 10.0f;
            }
            y += 4.0f;
        }
    }

    if (!conflict) {
        bool pending = annotation_pending(d, ipc);
        const char *head = pending ? "Inspecting personal annotations..."
            : (reply == NULL ? "Personal annotations unavailable" : "No conflicting personal annotations.");
        const char *sub = pending ? "Checking saved annotation revision heads for conflicts."
            : (reply == NULL ? "No complete personal annotation record was returned."
                             : "Your rating and preference revisions are consistent.");
        y = dlg_emit_empty_card(ui, elem, bx, y, bw,
                                pending ? MZT_IMG_DOCUMENT : (reply == NULL ? MZT_IMG_ALERT : MZT_IMG_CHECK),
                                pending ? th->info_bg : (reply == NULL ? th->err_bg : th->ok_bg),
                                pending ? th->accent : (reply == NULL ? th->err_red : th->ok_green),
                                head, sub, bclip);
    }
    return y;
}
#include "ui_classic_editors.inc"

static bool dlg_genre_listed(const mzt_genre_entry *genre, int tab) {
    if (tab == 1) return genre->hidden;
    return genre->canonical[0] != '\0' && strcasecmp(genre->canonical, genre->name) != 0;
}

/* Scroll a table inside a dialog body. Returns the top of its first row. */
static float dlg_table_scroll(mzt_dialog_state *d, const gishur_box *rows, double content_h) {
    d->max_scroll = fmax(0.0, content_h - (double)rows->height);
    d->scroll_y = fmin(fmax(d->scroll_y, 0.0), d->max_scroll);
    return rows->y - (float)d->scroll_y;
}

static bool dlg_table_row_visible(const gishur_box *rows, float y, float height) {
    return y + height > rows->y && y < rows->y + rows->height;
}

static void dlg_table_scrollbar(mzt_ui *ui, const gishur_box *rows, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_emit_overlay_scrollbar_ex(ui, &d->sb, rows, d->scroll_y, d->max_scroll,
                                  (double)rows->height, ID_SCROLLBAR_THUMB, clip, true);
}

void mzt_dialogs_emit(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return;
    mzt_dialog_state *d = &ui->dlg;
    const mzt_theme *th = ui->theme;
    dlg_hits_clear(d);
    if (ipc != NULL) {
        if (ipc->dialog_notice_rev != d->notice_seen_rev) {
            d->notice_seen_rev = ipc->dialog_notice_rev;
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        dlg_sync_drafts_from_ipc(d, ipc);
    }

    const dlg_chrome_palette pal = dlg_palette(th);
    const float card_r = 12.0f;

    /* Scrim backdrop */
    gishur_box scrim = {0.0f, 0.0f, vw, vh, gishur_attach_idx_invalid(), 0U};
    /* Without an open library there is nothing behind it to show. */
    const bool page = d->active == MZT_DLG_LIBRARY_UPGRADE && !upgrade_can_close(ipc);
    mzt_emit_fill(ui, ID_DLG_SCRIM, &scrim, 0.0f, page ? th->surface_content : pal.scrim, 0U);

    /* Content-driven modal dimensions clamped strictly inside viewport */
    float want_w = 600.0f, want_h = 440.0f;
    dlg_desired_size(ui, ipc, &want_w, &want_h);
    float max_w = vw > 48.0f ? (vw - 36.0f) : vw;
    float max_h = vh > 48.0f ? (vh - 36.0f) : vh;
    float cw = want_w < max_w ? want_w : max_w;
    float ch = want_h < max_h ? want_h : max_h;
    if (cw < 300.0f) {
        cw = vw > 300.0f ? 300.0f : vw;
    }
    if (ch < 168.0f) {
        ch = vh > 168.0f ? 168.0f : vh;
    }
    float cx = floorf((vw - cw) * 0.5f);
    float cy = floorf((vh - ch) * 0.5f);
    if (cx < 0.0f) {
        cx = 0.0f;
    }
    if (cy < 0.0f) {
        cy = 0.0f;
    }

    if (mzt_settings_hosted(ui) && ui->hub.page != MZT_SETTINGS_SCROBBLING) {
        gishur_box panel = mzt_settings_frame(ui, vw, vh);
        cx = panel.x;
        cy = panel.y;
        cw = panel.width;
        ch = panel.height;
    }
    d->card_rect = (gishur_box){cx, cy, cw, ch, gishur_attach_idx_invalid(), 0U};
    if (!page) {
        mzt_emit_shadow(ui, ID_DLG_CARD, &d->card_rect, card_r, 28.0f, 10.0f, pal.shadow_ambient, 0U);
        mzt_emit_shadow(ui, ID_DLG_CARD, &d->card_rect, card_r, 8.0f, 2.0f, pal.shadow_contact, 0U);
        mzt_emit_fill(ui, ID_DLG_CARD, &d->card_rect, card_r, pal.sheet_bg, 0U);
    }

    /* Clean header (40px, title + circular close affordance; scroll hairline when scrolled) */
    const float hdr_h = 40.0f;
    const bool has_footer = d->active != MZT_DLG_LIBRARY_UPGRADE || upgrade_has_footer(ipc);
    const float ftr_h = has_footer ? 44.0f : 0.0f;
    const float close_sz = 24.0f;
    gishur_box close_box = {
        cx + cw - 14.0f - close_sz,
        cy + floorf((hdr_h - close_sz) * 0.5f),
        close_sz,
        close_sz,
        gishur_attach_idx_invalid(),
        0U,
    };
    if (d->active != MZT_DLG_LIBRARY_UPGRADE || upgrade_can_close(ipc)) dlg_emit_header_close_btn(ui, &close_box);
    const float title_w = (close_box.x - (cx + 16.0f) - 10.0f) > 24.0f
        ? (close_box.x - (cx + 16.0f) - 10.0f) : 24.0f;
    gishur_box title_box = {cx + 16.0f, cy + 6.0f, title_w, 28.0f, gishur_attach_idx_invalid(), 0U};
    const char *dialog_title = d->editor_remote ? mzt_dialog_title(MZT_DLG_REMOTE_PUSH)
        : d->active == MZT_DLG_PLAYLIST_ADD && d->pl_edit_match ? "Edit match"
        : d->active == MZT_DLG_PLAYLIST_ACTION
            ? dlg_playlist_action_title(d->pl_action, d->pl_item_id > 0 || d->pl_occurrence[0])
            : mzt_dialog_title(d->active);
    if (d->active == MZT_DLG_CONFIRM_ACTION && d->confirm_action == MZT_CONFIRM_REMOVE_SCROBBLER) {
        dialog_title = "Remove scrobbler";
    } else if (d->active == MZT_DLG_CONFIRM_ACTION && d->confirm_action == MZT_CONFIRM_REMOVE_OLDER) {
        dialog_title = "Remove the older library?";
    } else if (d->active == MZT_DLG_CONFIRM_ACTION && d->confirm_action == MZT_CONFIRM_UNENCRYPTED_SCROBBLER) {
        dialog_title = "Address not encrypted";
    } else if (d->active == MZT_DLG_CONFIRM_ACTION &&
               (d->confirm_action == MZT_CONFIRM_DELETE_PLAYLIST || d->confirm_action == MZT_CONFIRM_DELETE_SELECTION)) {
        dialog_title = dlg_delete_confirm_title(d);
    } else if (d->active == MZT_DLG_LIBRARY_UPGRADE) {
        dialog_title = mzt_library_upgrade_title(&ipc->upgrade);
    }
    mzt_emit_text(ui, ID_DLG_HDR, &title_box, mzt_arena_ellipsize(ui, dialog_title, title_w, STYLE_HEADING),
                  STYLE_HEADING, pal.ink, false, false, 0U);
    if (d->scroll_y > 0.5) {
        mzt_emit_fill_xywh(ui, ID_DLG_HDR, cx + 1.0f, cy + hdr_h - 1.0f, cw - 2.0f, 1.0f, 0.0f, pal.faint, 0U);
    }

    /* Scrollable clipped body */
    float bx = cx + 14.0f;
    float by = cy + hdr_h + 6.0f;
    float bw = cw - 28.0f;
    float bh = ch - hdr_h - ftr_h - 12.0f;
    if (bh < 60.0f) bh = 60.0f;
    d->body_rect = (gishur_box){bx, by, bw, bh, gishur_attach_idx_invalid(), 0U};
    uint16_t bclip = mzt_push_clip(ui, &d->body_rect);

    float y = by - (float)d->scroll_y;
    float start_y = y;
    uint32_t elem = ID_DLG_ITEM_BASE;
    bool allow_body_scroll = true;

    /* Footer box (drawn after body) */
    gishur_box ftr_box = {cx, cy + ch - ftr_h, cw, ftr_h, gishur_attach_idx_invalid(), 0U};

    switch (d->active) {
    case MZT_DLG_REMOTE_PUSH:
    case MZT_DLG_OBSERVED_EDIT:
        y = edit_emit(ui, ipc, y, &elem, bclip);
        start_y = by - (float)d->scroll_y;
        break;
    case MZT_DLG_EXTENSION_WORKFLOW: {
        const mzt_json *options = workflow_data(ipc, MZT_WORKFLOW_EXTENSION);
        const char *name = workflow_text(options, "name");
        const char *heading = d->extension_workflow == 0 ? "Grant capabilities"
            : d->extension_workflow == 1 ? "Run action" : "Copy credentials";
        dlg_emit_section_hdr(ui, elem++, bx, y, bw, mzt_arena_printf(ui, "%s: %s", heading, name), bclip);
        y += 26.0f;
        const char *field = d->extension_workflow == 0 ? "ungranted" : d->extension_workflow == 1 ? "actions" : "connections";
        const mzt_json *rows = mzt_json_get(options, field);
        if (d->extension_workflow == 1) {
            gishur_box input = playlist_box(bx, y, bw, 26.0f);
            dlg_emit_input_field(ui, elem++, &input, 0, "Text for actions that request it", bclip);
            y += 32.0f;
        }
        bool found = false;
        for (size_t i = 0; i < mzt_json_len(rows); ++i) {
            const mzt_json *row = mzt_json_at(rows, i);
            if (d->extension_workflow == 2 && (!mzt_json_bool(mzt_json_get(row, "connected"), false)
                || mzt_json_bool(mzt_json_get(row, "retired"), false))) continue;
            const char *label = d->extension_workflow == 0 ? mzt_json_str(row, "")
                : d->extension_workflow == 1 ? workflow_text(row, "label") : workflow_text(row, "account_label");
            if (!label[0]) label = workflow_text(row, "connection");
            const gishur_box button = playlist_box(bx, y, bw, 26.0f);
            dlg_emit_btn_ex(ui, elem++, &button, label, false, d->workflow_row == (int)i,
                workflow_button_ready(ipc), bclip, DACT_EXTENSION_WORKFLOW, (int)i, 0, true);
            found = true;
            y += 32.0f;
        }
        if (!found) {
            const char *error = workflow_text(options, "error");
            gishur_box message = playlist_box(bx, y, bw, 26.0f);
            dlg_emit_playlist_line(ui, elem++, &message, error[0] ? error :
                options == NULL && ipc != NULL && ipc->conn == MZT_CONN_CONNECTED ? "Loading extension options..." :
                d->extension_workflow == 0 ? "No additional capabilities to grant." :
                d->extension_workflow == 1 ? "No actions available." : "No active account to copy credentials for.",
                th->text_secondary, bclip);
            y += 32.0f;
        } else if (d->workflow_row >= 0 && d->extension_workflow != 1) {
            gishur_box apply = playlist_box(bx, y, bw, 26.0f);
            const char *label = d->extension_workflow == 0 ? "Grant selected capability"
                : strcmp(workflow_text(options, "backend"), "keyring") == 0 ? "Copy from OS keyring to passphrase vault"
                : strcmp(workflow_text(options, "backend"), "passphrase") == 0 ? "Copy from passphrase vault to OS keyring"
                : "Copy from session memory to OS keyring";
            dlg_emit_btn_ex(ui, elem++, &apply, label, true, false, workflow_button_ready(ipc),
                bclip, DACT_EXTENSION_WORKFLOW, d->workflow_row, 1, true);
            y += 32.0f;
        }
        break;
    }
    case MZT_DLG_MPD_CONFIG: {
        const mzt_json *mpd = workflow_data(ipc, MZT_WORKFLOW_MPD);
        if (!d->mpd_fields_loaded && workflow_text(mpd, "host")[0]) {
            d->mpd_fields_loaded = true;
            (void)p6_text_input_set_text(&d->inputs[0], workflow_text(mpd, "host"));
            char port[12];
            snprintf(port, sizeof(port), "%d", (int)mzt_json_i64(mzt_json_get(mpd, "port"), 6600));
            (void)p6_text_input_set_text(&d->inputs[1], port);
            (void)p6_text_input_set_text(&d->inputs[2], workflow_text(mpd, "music_directory"));
        }
        const char *labels[] = {"Host", "Port", "Music directory"};
        for (int i = 0; i < 3; ++i) {
            gishur_box label = playlist_box(bx, y, 116.0f, 28.0f);
            gishur_box value = playlist_box(bx + 120.0f, y, bw - 120.0f, 28.0f);
            dlg_emit_playlist_line(ui, elem++, &label, labels[i], th->text_primary, bclip);
            dlg_emit_input_field(ui, elem++, &value, i, labels[i], bclip);
            y += 34.0f;
        }
        gishur_box label = playlist_box(bx, y, 116.0f, 28.0f);
        gishur_box secret = playlist_box(bx + 120.0f, y, bw - 240.0f, 28.0f);
        gishur_box clear = playlist_box(bx + bw - 114.0f, y, 114.0f, 28.0f);
        const bool saved = mzt_json_bool(mzt_json_get(mpd, "password_set"), false);
        dlg_emit_playlist_line(ui, elem++, &label, "Password", th->text_primary, bclip);
        dlg_emit_password_field(ui, elem++, &secret, saved ? "Password saved" : "Optional password", SCROB_TOKEN, bclip);
        dlg_emit_btn_ex(ui, elem++, &clear, "Clear password", false, false, saved,
                        bclip, DACT_MPD_CLEAR_PASSWORD, 0, 0, true);
        y += 38.0f;
        const char *notice = workflow_text(mpd, "error");
        if (!notice[0]) notice = workflow_text(mpd, "message");
        if (notice[0]) {
            float h = 0.0f;
            dlg_emit_wrapped_2lines(ui, elem++, bx, y, bw, notice, STYLE_SMALL, th->text_secondary, 18.0f, bclip, &h);
            y += h;
        }
        break;
    }
    case MZT_DLG_CONFIRM_ACTION: {
        float height = 0.0f;
        if (d->confirm_action == MZT_CONFIRM_REMOVE_SCROBBLER) {
            const mzt_scrobbler_dest *target = &d->confirm_scrobbler;
            const char *lines[] = {
                mzt_arena_printf(ui, "Remove %s?", target->name[0] ? target->name : target->id),
                mzt_arena_printf(ui, "%d pending %s will be discarded.", target->pending,
                                 target->pending == 1 ? "listen" : "listens"),
                "This deletes the destination's delivery records and any saved access token.",
                "Your local listening history is kept. Removal cannot be undone."
            };
            for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
                dlg_emit_wrapped_2lines(ui, elem++, bx, y, bw, lines[i], i == 0 ? STYLE_HEADING : STYLE_SMALL,
                                        th->text_primary, 20.0f, bclip, &height);
                y += height + 6.0f;
            }
            break;
        }
        if (d->confirm_action == MZT_CONFIRM_UNENCRYPTED_SCROBBLER) {
            const char *lines[] = {
                mzt_arena_printf(ui, "Send listens to %s?", d->confirm_scrobbler.endpoint),
                SCROB_UNENCRYPTED_RISK,
                "The current address stays until you choose Use anyway."
            };
            for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
                dlg_emit_wrapped_2lines(ui, elem++, bx, y, bw, lines[i], i == 0 ? STYLE_SMALL_BOLD : STYLE_SMALL,
                                        th->text_primary, 20.0f, bclip, &height);
                y += height + 6.0f;
            }
            break;
        }
        if (d->confirm_action == MZT_CONFIRM_DELETE_PLAYLIST ||
            d->confirm_action == MZT_CONFIRM_DELETE_SELECTION) {
            y = dlg_emit_delete_playlist_body(ui, &elem, bx, y, bw, bclip);
            break;
        }
        if (d->confirm_action == MZT_CONFIRM_REMOVE_OLDER) {
            y = dlg_paragraph(ui, &elem, bx, y + 6.0f, bw, d->confirm_text, STYLE_SMALL, th->text_primary, bclip) + 8.0f;
            y = dlg_paragraph(ui, &elem, bx, y, bw, "The library you use now and your music files stay as they are.",
                              STYLE_SMALL, th->text_secondary, bclip);
            break;
        }
        dlg_emit_wrapped_2lines(ui, elem++, bx, y + 6.0f, bw, d->confirm_text,
                                STYLE_SMALL, th->text_primary, 22.0f, bclip, &height);
        y += height + 12.0f;
        break;
    }
    case MZT_DLG_SAVED_QUEUE_CHOOSER: {
        const size_t count = ipc != NULL ? ipc->snapshot_count : 0U;
        if (count == 0U) {
            gishur_box line = playlist_box(bx, y, bw, 28.0f);
            const char *label = ipc != NULL && !ipc->snapshots_loaded && ipc->conn == MZT_CONN_CONNECTED
                ? "Loading saved queues..." : "No saved queues.";
            dlg_emit_playlist_line(ui, elem++, &line, label, th->text_secondary, bclip);
            y += 32.0f;
        }
        for (size_t i = 0; i < count; ++i) {
            const mzt_snapshot_info *snap = &ipc->snapshots[i];
            char date[48] = "";
            const time_t saved = (time_t)snap->saved_at;
            struct tm calendar;
            if (saved > 0 && localtime_r(&saved, &calendar) != NULL) {
                (void)strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &calendar);
            }
            gishur_box row = playlist_box(bx, y, bw, 28.0f);
            dlg_emit_btn(ui, elem++, &row, mzt_arena_printf(ui, "%s  ·  %d tracks  ·  %s  ·  %s",
                snap->name[0] ? snap->name : snap->kind, snap->track_count,
                snap->source_name[0] ? snap->source_name : snap->kind, date),
                false, strcmp(d->workflow_key, snap->key) == 0, bclip, DACT_SNAPSHOT_SELECT, (int)i, 0, true);
            y += 32.0f;
        }
        if (d->snapshot_delete) {
            gishur_box line = playlist_box(bx, y, bw, 24.0f);
            dlg_emit_playlist_line(ui, elem++, &line, "Delete the selected saved queue?", th->text_primary, bclip);
            y += 28.0f;
        }
        break;
    }
    case MZT_DLG_RATING_REVIEW:
        y = dlg_emit_rating_review(ui, ipc, &elem, bx, y, bw, bclip);
        break;
    case MZT_DLG_DUPLICATE_COPIES:
        y = dlg_emit_duplicate_copies(ui, ipc, &elem, bx, y, bw, bclip);
        break;
    case MZT_DLG_ANNOTATION_DETAILS:
        y = dlg_emit_annotation_details(ui, ipc, &elem, bx, y, bw, bclip);
        break;
    case MZT_DLG_ANNOTATION_CONFLICT:
        y = dlg_emit_annotation_conflict(ui, ipc, &elem, bx, y, bw, bclip);
        break;
    case MZT_DLG_SOURCE_DIRS: {
        allow_body_scroll = false;
        y = by;
        elem = dlg_emit_source_dirs_body(ui, ipc, elem, bx, by, bw, bh, bclip);
        break;
    }

    case MZT_DLG_PLAYBACK_PROFILE: {
        y = dlg_audio_emit_body(ui, ipc, &elem, bx, y, bw, bclip);
        break;
    }

    case MZT_DLG_TRACK_PROPERTIES: {
        const mzt_track_details *td = ipc != NULL && ipc == mzt_ipc_get_state(d->props_ipc)
            ? &ipc->properties_details : NULL;
        y += 4.0f;
        if (td == NULL || !td->loaded) {
            const char *status = "Loading track details...";
            if (d->props_path[0] == '\0') status = "No track selected";
            else if (ipc == NULL || (ipc->conn != MZT_CONN_CONNECTED && ipc->conn != MZT_CONN_DEMO))
                status = "Track details unavailable";
            else if (td != NULL && td->error_message[0] != '\0') status = td->error_message;
            gishur_box st_card = {bx, y, bw, 46.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, elem, &st_card, 9.0f, th->surface_content, bclip);
            mzt_emit_border(ui, elem++, &st_card, 9.0f, 1.0f, th->border_subtle, bclip);
            gishur_box loading = {bx + 14.0f, y + 11.0f, bw - 28.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &loading, status, STYLE_BODY, th->text_primary, false, false, bclip);
            y += 58.0f;
            if (d->props_path[0] != '\0') {
                y = dlg_props_emit_path_card(ui, d->props_path, &elem, bx, y, bw, bclip);
            }
            break;
        }

        const mzt_track *tr = &td->track;
        const char *albart = tr->album_artist[0] ? tr->album_artist : tr->artist;
        const char *path = d->props_path[0] ? d->props_path : td->path;
        const int64_t fsize = td->file_size > 0 ? td->file_size : tr->file_size;
        char sz_s[24] = "-";
        if (fsize > 0) mzt_format_bytes((uint64_t)fsize, sz_s);

        y = dlg_props_emit_hero(ui, ipc, td, &elem, bx, y, bw, bclip);
        y = dlg_props_emit_facts_card(ui, tr, &elem, bx, y, bw, bclip);

        const char *ch_s = td->channels == 1 ? "1 (Mono)"
            : td->channels == 2 ? "2 (Stereo)"
            : td->channels > 0 ? mzt_arena_printf(ui, "%d", td->channels) : "-";
        const char *meta_rows[][2] = {
            {"Album artist", albart},
            {"Release date", tr->date[0] ? tr->date : "-"},
            {"Track", tr->track_number > 0 ? mzt_arena_printf(ui, "%d", tr->track_number) : "-"},
            {"Disc", tr->disc_number > 0 ? mzt_arena_printf(ui, "%d", tr->disc_number) : "-"},
            {"Genre", td->genres[0] ? td->genres : "-"},
            {"Bitrate", tr->bitrate_kbps > 0 ? mzt_arena_printf(ui, "%d kbps", tr->bitrate_kbps) : "-"},
            {"Channels", ch_s},
            {"Rating", td->effective_rating >= 0 ? mzt_arena_printf(ui, "%d / 100", td->effective_rating) : "Unrated"},
            {"Play count", mzt_arena_printf(ui, "%d", td->play_count)},
            {"File size", sz_s},
        };
        for (size_t i = 0U; i < sizeof(meta_rows) / sizeof(meta_rows[0]); ++i) {
            dlg_emit_kv_row(ui, elem++, bx + 2.0f, y, bw - 4.0f, 110.0f,
                            meta_rows[i][0], meta_rows[i][1], bclip);
            y += 21.0f;
        }
        if (td->composer[0] != '\0') {
            dlg_emit_kv_row(ui, elem++, bx + 2.0f, y, bw - 4.0f, 110.0f, "Composer", td->composer, bclip);
            y += 21.0f;
        }
        if (td->provider[0] != '\0') {
            dlg_emit_kv_row(ui, elem++, bx + 2.0f, y, bw - 4.0f, 110.0f, "Provider", td->provider, bclip);
            y += 21.0f;
        }
        if (td->source_attribution[0] != '\0') {
            dlg_emit_kv_row(ui, elem++, bx + 2.0f, y, bw - 4.0f, 110.0f, "Source", td->source_attribution, bclip);
            y += 21.0f;
        }
        if (td->comment != NULL && td->comment[0] != '\0') {
            dlg_emit_kv_row(ui, elem++, bx + 2.0f, y, bw - 4.0f, 110.0f, "Comment", td->comment, bclip);
            y += 21.0f;
        }
        y += 8.0f;

        y = dlg_props_emit_path_card(ui, path, &elem, bx, y, bw, bclip);
        y = dlg_props_emit_flags_card(ui, ipc, td, &elem, bx, y, bw, bclip);
        y = dlg_props_emit_tags_card(ui, td, &elem, bx, y, bw, bclip);
        break;
    }

    case MZT_DLG_STOP_AFTER: {
        int midx = d->stop_after_mode_idx;
        if (midx < 0 || midx >= 6) midx = 3;
        y += 4.0f;
        y = dlg_stop_emit_songbar(ui, ipc, &elem, bx, y, bw, bclip);
        y = dlg_stop_emit_grid(ui, ipc, &elem, bx, y, bw, midx, bclip);
        y = dlg_stop_emit_figure(ui, ipc, &elem, bx, y, bw, midx, bclip);
        break;
    }

    case MZT_DLG_ARTWORK_CACHE:
        y = rdlg_emit_artwork_cache(ui, ipc, bx, y, bw, bclip, &elem);
        break;

    case MZT_DLG_RADIO_CUSTOM:
        y = rdlg_emit_radio_custom(ui, ipc, bx, y, bw, bclip, &elem);
        break;

    case MZT_DLG_TASTE_PROFILE: {
        const mzt_taste_profile *tp = ipc != NULL ? &ipc->taste_profile : NULL;
        const char *seed = tp != NULL && tp->active_seed[0] ? tp->active_seed : "None";
        dlg_emit_kv_row(ui, elem++, bx, y, bw, 124.0f, "Active taste seed", seed, bclip);
        y += 24.0f;
        gishur_box scmb = {bx, y, bw, 26.0f, gishur_attach_idx_invalid(), 0U};
        if (tp != NULL && tp->seed_count > 0U) {
            dlg_emit_combo(ui, elem++, &scmb, DCOMBO_TASTE_SEED,
                           d->taste_selected_seed[0] ? d->taste_selected_seed
                               : mzt_arena_printf(ui, "Imported seeds (%zu)", tp->seed_count),
                           true, bclip, DACT_TASTE_SEED_SEL, 0, true);
        } else {
            mzt_emit_text(ui, elem++, &scmb, tp != NULL && tp->loaded
                          ? "No imported taste seeds" : "Loading taste profile...",
                          STYLE_SMALL, th->text_secondary, false, false, bclip);
        }
        y += 34.0f;

        float b_w = 104.0f;
        gishur_box b_go = {bx, y, b_w, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box b_st = {bx + b_w + 8.0f, y, b_w, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box b_ex = {bx + (b_w + 8.0f) * 2.0f, y, bw - (b_w + 8.0f) * 2.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b_go, "Start radio", true, false, bclip, DACT_TASTE_START_RADIO, 0, 0, true);
        dlg_emit_btn_ex(ui, elem++, &b_st, "Stop radio", false, false,
                        ipc != NULL && (ipc->radio_active || ipc->radio_loading),
                        bclip, DACT_TASTE_STOP_RADIO, 0, 0, true);
        mzt_emit_text(ui, elem++, &b_ex,
                      mzt_arena_printf(ui, "%d listens recorded", tp != NULL ? tp->total_listens : 0),
                      STYLE_CAPTION, th->text_secondary, false, true, bclip);
        y += 34.0f;

        /* Compact sub-tabs for taste breakdown & exclusions */
        static const char *const ttabs[4] = {"Artists", "Genres", "Tracks", "Exclusions"};
        float tw = floorf((bw - 18.0f) * 0.25f);
        for (int i = 0; i < 4; ++i) {
            gishur_box tb = {bx + (float)i * (tw + 6.0f), y, tw, 24.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &tb, ttabs[i], d->taste_tab == i, d->taste_tab == i, bclip, DACT_TASTE_TAB, i, 0, true);
        }
        y += 30.0f;

        if (d->taste_tab < 3) {
            const mzt_taste_item *items = NULL;
            size_t cnt = 0U;
            if (tp != NULL) {
                if (d->taste_tab == 0) { items = tp->top_artists; cnt = tp->top_artist_count; }
                else if (d->taste_tab == 1) { items = tp->top_genres; cnt = tp->top_genre_count; }
                else { items = tp->top_tracks; cnt = tp->top_track_count; }
            }
            if (cnt == 0U) {
                gishur_box emp = {bx, y, bw, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &emp, "No taste profile entries available yet.", STYLE_SMALL, th->text_muted, false, false, bclip);
                y += 24.0f;
            } else {
                for (size_t i = 0U; i < cnt; ++i) {
                    const mzt_taste_item *ti = &items[i];
                    gishur_box rb = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_fill(ui, elem, &rb, 4.0f, (i % 2U == 1U) ? th->row_alt : th->surface_content, bclip);
                    const char *lbl = ti->subtitle[0]
                        ? mzt_arena_printf(ui, "%s - %s", ti->name, ti->subtitle) : ti->name;
                    gishur_box nb = {bx + 8.0f, y, bw - 120.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem, &nb, mzt_arena_ellipsize(ui, lbl, nb.width, STYLE_SMALL),
                                  STYLE_SMALL, th->text_primary, false, false, bclip);
                    gishur_box cb = {bx + bw - 108.0f, y, 100.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem++, &cb, mzt_arena_printf(ui, "%d plays (%.0f%%)", ti->play_count, ti->affinity * 100.0),
                                  STYLE_CAPTION, th->text_secondary, false, true, bclip);
                    y += 30.0f;
                }
            }
        } else {
            gishur_box kb = {bx, y, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &kb, TASTE_EXCL_KINDS[d->taste_excl_kind % 3], false, false, bclip, DACT_TASTE_EXCL_KIND, 0, 0, true);
            gishur_box inb = {bx + 76.0f, y, bw - 154.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_input_field(ui, elem++, &inb, 0, TASTE_EXCL_HINTS[d->taste_excl_kind % 3], bclip);
            gishur_box addb = {bx + bw - 72.0f, y, 72.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn_ex(ui, elem++, &addb, "Exclude", true, false,
                            p6_text_input_text(&d->inputs[0])[0] != '\0',
                            bclip, DACT_TASTE_EXCL_ADD, 0, 0, true);
            y += 32.0f;
            if (tp == NULL || tp->exclusion_count == 0U) {
                gishur_box emp = {bx, y, bw, 22.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &emp, "No exclusions configured.", STYLE_SMALL, th->text_muted, false, false, bclip);
                y += 24.0f;
            } else {
                for (size_t i = 0U; i < tp->exclusion_count; ++i) {
                    const mzt_taste_exclusion *ex = &tp->exclusions[i];
                    gishur_box rb = {bx, y, bw, 26.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_fill(ui, elem, &rb, 3.0f, (i % 2U == 1U) ? th->row_alt : th->surface_content, bclip);
                    gishur_box tb = {bx + 8.0f, y, bw - 84.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem, &tb, mzt_arena_printf(ui, "[%s] %s", ex->kind, ex->value),
                                  STYLE_SMALL, th->text_primary, false, false, bclip);
                    gishur_box rmb = {bx + bw - 70.0f, y + 2.0f, 64.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
                    dlg_emit_btn(ui, elem++, &rmb, "Remove", false, false, bclip, DACT_TASTE_EXCL_REMOVE, (int)i, 0, true);
                    y += 28.0f;
                }
            }
        }
        break;
    }

    case MZT_DLG_RANKING: {
        elem = dlg_emit_ranking_body(ui, elem, bx, &y, bw, bclip);
        break;
    }

    case MZT_DLG_GENRE_CURATION: {
        allow_body_scroll = false;
        if (d->genre_tab != 2) y = by;
        static const char *const GTABS[3] = {"Aliases", "Ignored radio genres", "Vocabulary"};
        float tx = bx;
        for (int ti = 0; ti < 3; ++ti) {
            float tw = mzt_measure_text_w(ui, GTABS[ti], STYLE_SMALL) + 24.0f;
            bool act = (d->genre_tab == ti);
            gishur_box tb = {tx, y, tw, 26.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, elem, &tb, 4.0f, act ? th->surface_content : th->btn_normal, bclip);
            mzt_emit_border(ui, elem, &tb, 4.0f, 1.0f, act ? th->btn_border : th->border_subtle, bclip);
            mzt_emit_text(ui, elem++, &tb, GTABS[ti], act ? STYLE_SMALL_BOLD : STYLE_SMALL,
                          act ? th->text_primary : th->text_secondary, true, false, bclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_TAB, &tb, DACT_GENRE_TAB, ti, 0,
                    GTABS[ti], act, true);
            tx += tw + 3.0f;
        }
        y += 26.0f;

        if (d->genre_tab == 2) {
            allow_body_scroll = true;
            y += 8.0f;
            gishur_box filter = {bx, y, bw, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_input_field(ui, elem++, &filter, 2, "Filter vocabulary...", bclip);
            y += 34.0f;
            static const char *const headings[] = {"Genre", "Canonical", "Status", "Tracks", "IDF", "Sample artists", "Flags"};
            static const float fractions[] = {0.17f, 0.16f, 0.13f, 0.07f, 0.07f, 0.23f, 0.17f};
            gishur_box header = {bx, y, bw, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_fill(ui, elem, &header, 0.0f, th->table_header_bg, bclip);
            float column_x = bx;
            for (size_t c = 0; c < sizeof(headings) / sizeof(headings[0]); ++c) {
                gishur_box cell = {column_x + 5.0f, y, bw * fractions[c] - 10.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem, &cell, headings[c], STYLE_CAPTION, th->text_primary, false, false, bclip);
                column_x += bw * fractions[c];
            }
            elem++;
            y += 24.0f;
            const char *query = p6_text_input_text(&d->inputs[2]);
            size_t shown = 0U;
            for (size_t i = 0; ipc != NULL && i < ipc->genre_count; ++i) {
                const mzt_genre_entry *ge = &ipc->genres[i];
                if (query[0] && !dlg_str_contains_ci(ge->name, query) &&
                    !dlg_str_contains_ci(ge->canonical, query) && !dlg_str_contains_ci(ge->status, query) &&
                    !dlg_str_contains_ci(ge->sample_artists, query) && !dlg_str_contains_ci(ge->flags, query)) continue;
                if (y + 26.0f >= by && y < by + bh) {
                    bool selected = d->selected_genre_idx == (int)i;
                    gishur_box row = {bx, y, bw, 26.0f, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_fill(ui, elem, &row, 0.0f, selected ? th->row_selected :
                                  ((shown % 2U) ? th->row_alt : th->surface_content), bclip);
                    (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &row, DACT_GENRE_SELECT, (int)i, 0,
                            ge->name, selected, true);
                    const char *values[] = {ge->name, ge->canonical, ge->status,
                        mzt_arena_printf(ui, "%d", ge->track_count),
                        mzt_arena_printf(ui, "%.3f", ge->idf), ge->sample_artists, ge->flags};
                    column_x = bx;
                    for (size_t c = 0; c < sizeof(values) / sizeof(values[0]); ++c) {
                        gishur_box cell = {column_x + 5.0f, y, bw * fractions[c] - 10.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
                        mzt_emit_text(ui, elem, &cell, mzt_arena_ellipsize(ui, values[c], cell.width, STYLE_SMALL),
                                      STYLE_SMALL, th->text_primary, false, false, bclip);
                        column_x += bw * fractions[c];
                    }
                    elem++;
                }
                y += 26.0f;
                shown++;
            }
            if (shown == 0U) {
                gishur_box empty = {bx, y, bw, 30.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &empty, query[0] ? "No matching genres" : "No genres found in library",
                              STYLE_SMALL, th->text_muted, false, false, bclip);
                y += 30.0f;
            }
            break;
        }

        /* Tab body card */
        float card_h = (by + bh) - y;
        if (card_h < 180.0f) card_h = 180.0f;
        gishur_box tcard = {bx, y, bw, card_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, elem, &tcard, 4.0f, th->window_base, bclip);
        mzt_emit_border(ui, elem++, &tcard, 4.0f, 1.0f, th->btn_border, bclip);

        float pad = 10.0f;
        float add_h = d->genre_add_open ? 34.0f : 0.0f;
        float tbl_h = card_h - pad * 2.0f - 34.0f - add_h;
        if (tbl_h < 90.0f) tbl_h = 90.0f;
        gishur_box tbox = {bx + pad, y + pad, bw - pad * 2.0f, tbl_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, elem, &tbox, 3.0f, th->surface_content, bclip);
        mzt_emit_border(ui, elem++, &tbox, 3.0f, 1.0f, th->btn_border, bclip);
        uint16_t tclip = mzt_push_clip_intersect(ui, &tbox, bclip);

        float hdr_th = 24.0f;
        float half_w = floorf(tbox.width * 0.5f);
        mzt_emit_fill_xywh(ui, elem, tbox.x, tbox.y, tbox.width, hdr_th, 0.0f, th->table_header_bg, tclip);
        mzt_emit_fill_xywh(ui, elem, tbox.x, tbox.y + hdr_th - 1.0f, tbox.width, 1.0f, 0.0f, th->hairline_dark, tclip);
        mzt_emit_fill_xywh(ui, elem, tbox.x + half_w, tbox.y + 3.0f, 1.0f, hdr_th - 6.0f, 0.0f, th->hairline_dark, tclip);
        const char *h0_lbl = (d->genre_tab == 0) ? "Alias" : ((d->genre_tab == 1) ? "Ignored genre" : "Genre");
        const char *h1_lbl = (d->genre_tab == 0) ? "Canonical" : ((d->genre_tab == 1) ? "Radio behavior" : "Tracks & Status");
        gishur_box h0 = {tbox.x + 8.0f, tbox.y, half_w - 16.0f, hdr_th, gishur_attach_idx_invalid(), 0U};
        gishur_box h1 = {tbox.x + half_w + 8.0f, tbox.y, tbox.width - half_w - 16.0f, hdr_th, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem, &h0, h0_lbl, STYLE_CAPTION, th->text_primary, true, false, tclip);
        mzt_emit_text(ui, elem++, &h1, h1_lbl, STYLE_CAPTION, th->text_primary, true, false, tclip);

        const float rh = 26.0f;
        const gishur_box rows = {tbox.x, tbox.y + hdr_th, tbox.width, tbox.height - hdr_th,
                                 gishur_attach_idx_invalid(), 0U};
        const uint16_t rclip = mzt_push_clip_intersect(ui, &rows, tclip);
        size_t listed = 0U;
        for (size_t i = 0U; ipc != NULL && i < ipc->genre_count; ++i) {
            if (dlg_genre_listed(&ipc->genres[i], d->genre_tab)) ++listed;
        }
        float ry = dlg_table_scroll(d, &rows, (double)listed * (double)rh);
        int shown = 0;
        if (ipc != NULL) {
            for (size_t i = 0U; i < ipc->genre_count; ++i) {
                const mzt_genre_entry *ge = &ipc->genres[i];
                if (!dlg_genre_listed(ge, d->genre_tab)) continue;
                if (!dlg_table_row_visible(&rows, ry, rh)) {
                    ry += rh;
                    shown++;
                    continue;
                }
                bool sel = (d->selected_genre_idx == (int)i);
                gishur_box rb = {tbox.x + 1.0f, ry, tbox.width - 2.0f, rh, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 0.0f, sel ? th->row_selected : ((shown % 2 == 1) ? th->row_alt : th->surface_content), rclip);
                mzt_emit_fill_xywh(ui, elem, tbox.x, ry + rh - 1.0f, tbox.width, 1.0f, 0.0f, th->border_subtle, rclip);
                (void)dlg_hits_push_clipped_to(d, MZT_DHIT_ROW, &rb, &rows, DACT_GENRE_SELECT, (int)i, 0,
                        ge->name, sel, true);

                gishur_box c0 = {tbox.x + 8.0f, ry, half_w - 14.0f, rh, gishur_attach_idx_invalid(), 0U};
                gishur_box c1 = {tbox.x + half_w + 8.0f, ry, tbox.width - half_w - 14.0f, rh, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem, &c0, ge->name, sel ? STYLE_SMALL_BOLD : STYLE_SMALL, th->text_primary, false, false, rclip);
                const char *col2 = (d->genre_tab == 0) ? ge->canonical
                                 : ((d->genre_tab == 1) ? "Ignored in radio"
                                 : mzt_arena_printf(ui, "%d tracks%s", ge->track_count, ge->hidden ? " (ignored)" : ""));
                mzt_emit_text(ui, elem++, &c1, col2, STYLE_SMALL, ge->hidden ? th->text_muted : th->text_primary, false, false, rclip);
                ry += rh;
                shown++;
            }
            dlg_table_scrollbar(ui, &rows, rclip);
        }
        if (shown == 0) {
            const char *empty_msg = (d->genre_tab == 0) ? "No genre aliases configured. Click Add to map an alias."
                                  : ((d->genre_tab == 1) ? "No ignored radio genres."
                                  : "No genres found in library.");
            gishur_box emp = {tbox.x + 10.0f, ry + 10.0f, tbox.width - 20.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp, empty_msg, STYLE_SMALL, th->text_muted, false, false, tclip);
        }

        float by_in = tbox.y + tbox.height + 8.0f;
        if (d->genre_add_open) {
            float half_in = floorf((tbox.width - 82.0f) * 0.5f);
            gishur_box in0 = {tbox.x, by_in, half_in, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box in1 = {tbox.x + half_in + 6.0f, by_in, tbox.width - half_in - 82.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box bok = {tbox.x + tbox.width - 70.0f, by_in, 70.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_input_field(ui, elem++, &in0, 1, "Source genre...", bclip);
            dlg_emit_input_field(ui, elem++, &in1, 0, "Canonical target...", bclip);
            dlg_emit_btn(ui, elem++, &bok, "Apply", true, false, bclip, DACT_GENRE_ALIAS_APPLY, 0, 0, true);
            by_in += 32.0f;
        }

        /* Add | Edit | Remove bar inside tab card */
        gishur_box b_add = {tbox.x, by_in, 72.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box b_edt = {tbox.x + 78.0f, by_in, 72.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box b_rem = {tbox.x + 156.0f, by_in, 78.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn(ui, elem++, &b_add, "Add", true, false, bclip, DACT_GENRE_ADD_TOGGLE, 0, 0, true);
        dlg_emit_btn_ex(ui, elem++, &b_edt, d->genre_tab == 2 ? "Hide/Show" : "Edit", false, false,
                        d->selected_genre_idx >= 0, bclip,
                        d->genre_tab == 2 ? DACT_GENRE_HIDE_TOGGLE : DACT_GENRE_ADD_TOGGLE,
                        d->selected_genre_idx, 0, true);
        dlg_emit_btn_ex(ui, elem++, &b_rem, "Remove", false, false,
                        d->selected_genre_idx >= 0, bclip, DACT_GENRE_REMOVE, d->selected_genre_idx, 0, true);
        break;
    }

    case MZT_DLG_AUDIO_ANALYSIS:
        y = rdlg_emit_audio_analysis(ui, ipc, bx, y, bw, bclip, &elem);
        break;

    case MZT_DLG_SEMANTIC_SEARCH: {
        allow_body_scroll = false;
        y = by;
        const mzt_semantic_state *sm = ipc != NULL ? &ipc->semantic : NULL;
        gishur_box inb = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_input_field(ui, elem++, &inb, 0, "Describe the music: warm piano with brushed drums, aggressive breakbeats, ...", bclip);
        y += 34.0f;

        gishur_box stline = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        const char *stxt = (sm != NULL && sm->result_count > 0U)
            ? mzt_arena_printf(ui, "Found %zu matches (%d analyzed tracks).", sm->result_count, sm->indexed_tracks)
            : (sm != NULL && sm->message[0] != '\0') ? sm->message
            : "Type a description and press Enter. Matching runs on the analyzed library.";
        mzt_emit_text(ui, elem++, &stline, stxt, STYLE_SMALL, th->text_secondary, false, false, bclip);
        y += 24.0f;

        float tbl_h = (by + bh) - y;
        if (tbl_h < 140.0f) tbl_h = 140.0f;
        gishur_box tbox = {bx, y, bw, tbl_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, elem, &tbox, 4.0f, th->surface_content, bclip);
        mzt_emit_border(ui, elem++, &tbox, 4.0f, 1.0f, th->btn_border, bclip);
        uint16_t tclip = mzt_push_clip_intersect(ui, &tbox, bclip);

        float hdr_th = 24.0f;
        float c0w = 34.0f, c1w = 60.0f, c5w = 60.0f;
        float rem = bw - c0w - c1w - c5w;
        float c2w = floorf(rem * 0.38f), c3w = floorf(rem * 0.31f), c4w = rem - c2w - c3w;
        float cx_cols[6] = {bx, bx + c0w, bx + c0w + c1w, bx + c0w + c1w + c2w, bx + c0w + c1w + c2w + c3w, bx + bw - c5w};
        float cw_cols[6] = {c0w, c1w, c2w, c3w, c4w, c5w};
        static const char *const SCOLS[6] = {"#", "Match", "Title", "Artist", "Album", "Length"};
        mzt_emit_fill_xywh(ui, elem, bx, y, bw, hdr_th, 0.0f, th->table_header_bg, tclip);
        mzt_emit_fill_xywh(ui, elem, bx, y + hdr_th - 1.0f, bw, 1.0f, 0.0f, th->hairline_dark, tclip);
        for (int ci = 0; ci < 6; ++ci) {
            if (ci > 0) mzt_emit_fill_xywh(ui, elem, cx_cols[ci], y + 3.0f, 1.0f, hdr_th - 6.0f, 0.0f, th->hairline_dark, tclip);
            gishur_box hb = {cx_cols[ci] + 6.0f, y, cw_cols[ci] - 10.0f, hdr_th, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem, &hb, SCOLS[ci], STYLE_CAPTION, th->text_primary, false, false, tclip);
        }
        elem++;

        const float rh = 24.0f;
        const gishur_box rows = {bx, y + hdr_th, bw, tbl_h - hdr_th, gishur_attach_idx_invalid(), 0U};
        const uint16_t rclip = mzt_push_clip_intersect(ui, &rows, tclip);
        float ry = dlg_table_scroll(d, &rows, sm != NULL ? (double)sm->result_count * (double)rh : 0.0);
        if (sm != NULL && sm->result_count > 0U) {
            if (d->sem_selected_idx >= (int)sm->result_count) d->sem_selected_idx = (int)sm->result_count - 1;
            if (d->sem_selected_idx < 0) d->sem_selected_idx = 0;
            const size_t first = (size_t)(d->scroll_y / (double)rh);
            ry += (float)first * rh;
            for (size_t i = first; i < sm->result_count && ry < y + tbl_h; ++i) {
                const mzt_semantic_hit *sh = &sm->results[i];
                bool sel = (d->sem_selected_idx == (int)i);
                gishur_box rb = {bx + 1.0f, ry, bw - 2.0f, rh, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 0.0f, sel ? th->accent : ((i % 2U == 1U) ? th->row_alt : th->surface_content), rclip);
                (void)dlg_hits_push_clipped_to(d, MZT_DHIT_ROW, &rb, &rows, DACT_SEMANTIC_SELECT, (int)i, 0,
                        sh->track.title, sel, true);
                uint32_t fg = sel ? th->text_on_accent : th->text_primary;
                char dstr[32] = "-";
                if (sh->track.duration_sec > 0.01) mzt_format_duration(sh->track.duration_sec, dstr);
                const char *vals[6] = {
                    mzt_arena_printf(ui, "%zu", i + 1U),
                    mzt_arena_printf(ui, "%.0f%%", sh->similarity * 100.0),
                    sh->track.title, sh->track.artist, sh->track.album, dstr
                };
                for (int ci = 0; ci < 6; ++ci) {
                    gishur_box cb = {cx_cols[ci] + 6.0f, ry, cw_cols[ci] - 10.0f, rh, gishur_attach_idx_invalid(), 0U};
                    mzt_emit_text(ui, elem, &cb, mzt_arena_ellipsize(ui, vals[ci], cb.width, STYLE_SMALL),
                                  STYLE_SMALL, fg, false, ci == 5, rclip);
                }
                elem++;
                ry += rh;
            }
            dlg_table_scrollbar(ui, &rows, rclip);
        }
        break;
    }

    case MZT_DLG_CHECKPOINT_RESTORE: {
        elem = dlg_emit_checkpoint_restore_body(ui, ipc, elem, bx, &y, bw, bclip);
        break;
    }

    case MZT_DLG_LIBRARY_UPGRADE:
        y = upgrade_body(ui, &ipc->upgrade, &elem, bx + 6.0f, y + 4.0f, bw - 12.0f, bclip);
        break;
    case MZT_DLG_LEGACY_ADOPTION: {
        allow_body_scroll = false;
        const mzt_legacy_adoption *la = ipc != NULL ? &ipc->legacy_adoption : NULL;
        gishur_box pth = {bx, y, bw, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &pth,
                      (la != NULL && la->legacy_path[0]) ? la->legacy_path
                          : (la != NULL && la->loaded) ? "No legacy database detected in this profile."
                          : "Checking for a legacy database...",
                      STYLE_SMALL, th->text_primary, false, false, bclip);
        y += 24.0f;

        gishur_box stbox = {bx, y, bw, 20.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &stbox,
                      (la != NULL && la->detected)
                          ? mzt_arena_printf(ui, "Detected: %d tracks, %d ratings, %d playlists.", la->track_count, la->rating_count, la->playlist_count)
                          : "Adoption requires a closed legacy profile.",
                      STYLE_SMALL, th->text_secondary, false, false, bclip);
        y += 26.0f;

        float box_h = (by + bh) - y;
        if (box_h < 120.0f) box_h = 120.0f;
        gishur_box rbox = {bx, y, bw, box_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, elem, &rbox, 4.0f, th->surface_content, bclip);
        mzt_emit_border(ui, elem++, &rbox, 4.0f, 1.0f, th->btn_border, bclip);

        float iy = y + 12.0f;
        if (la && la->loaded) {
            const char *guide = la->adopted && la->legacy_bridge
                ? "Reconcile recording identities for the adopted library."
                : la->adopted ? "This profile already uses Core."
                : "Close the player and runtime. Inspect the same profile offline with muzaiten legacy-bridge inspect.";
            dlg_emit_wrapped_2lines(ui, elem++, bx + 12.0f, iy, bw - 24.0f, guide,
                                   STYLE_SMALL, th->text_primary, 18.0f, bclip, NULL);
        }
        iy += 48.0f;

        if (la != NULL && la->message[0] != '\0') {
            gishur_box mb = {bx + 12.0f, iy, bw - 24.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
            const char *message = la->interrupted ? "Interrupted adoption requires offline recovery."
                : la->adopted && la->legacy_bridge && !la->reconciliation_idle
                    ? "Background identity reconciliation is running." : la->message;
            mzt_emit_text(ui, elem++, &mb, mzt_arena_ellipsize(ui, message, mb.width, STYLE_SMALL_BOLD),
                          STYLE_SMALL_BOLD, la->interrupted ? th->err_text : th->accent, false, false, bclip);
        }
        break;
    }

    case MZT_DLG_LINK_ROOTS: {
        allow_body_scroll = false;
        y = by;
        float add_h = d->link_add_open ? 68.0f : 0.0f;
        float tbl_h = (by + bh) - y - add_h;
        if (tbl_h < 120.0f) tbl_h = 120.0f;
        gishur_box tbox = {bx, y, bw, tbl_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, elem, &tbox, 4.0f, th->surface_content, bclip);
        mzt_emit_border(ui, elem++, &tbox, 4.0f, 1.0f, th->btn_border, bclip);
        uint16_t tclip = mzt_push_clip_intersect(ui, &tbox, bclip);

        float hdr_th = 24.0f;
        float w_trk = 84.0f;
        float w_half = floorf((bw - w_trk) * 0.5f);
        mzt_emit_fill_xywh(ui, elem, bx, y, bw, hdr_th, 0.0f, th->table_header_bg, tclip);
        mzt_emit_fill_xywh(ui, elem, bx, y + hdr_th - 1.0f, bw, 1.0f, 0.0f, th->hairline_dark, tclip);
        mzt_emit_fill_xywh(ui, elem, bx + w_half, y + 3.0f, 1.0f, hdr_th - 6.0f, 0.0f, th->hairline_dark, tclip);
        mzt_emit_fill_xywh(ui, elem, bx + w_half * 2.0f, y + 3.0f, 1.0f, hdr_th - 6.0f, 0.0f, th->hairline_dark, tclip);
        gishur_box h0 = {bx + 8.0f, y, w_half - 16.0f, hdr_th, gishur_attach_idx_invalid(), 0U};
        gishur_box h1 = {bx + w_half + 8.0f, y, w_half - 16.0f, hdr_th, gishur_attach_idx_invalid(), 0U};
        gishur_box h2 = {bx + w_half * 2.0f + 6.0f, y, w_trk - 12.0f, hdr_th, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem, &h0, "Source prefix", STYLE_CAPTION, th->text_primary, true, false, tclip);
        mzt_emit_text(ui, elem, &h1, "Target prefix", STYLE_CAPTION, th->text_primary, true, false, tclip);
        mzt_emit_text(ui, elem++, &h2, "Tracks", STYLE_CAPTION, th->text_primary, true, false, tclip);

        const float rh = 26.0f;
        const gishur_box rows = {bx, y + hdr_th, bw, tbl_h - hdr_th, gishur_attach_idx_invalid(), 0U};
        const uint16_t rclip = mzt_push_clip_intersect(ui, &rows, tclip);
        float ry = dlg_table_scroll(d, &rows, ipc != NULL ? (double)ipc->link_root_count * (double)rh : 0.0);
        if (ipc == NULL || ipc->link_root_count == 0U) {
            gishur_box emp = {bx + 10.0f, ry + 12.0f, bw - 20.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &emp, "No active link roots. Click Add to relocate a path prefix.",
                          STYLE_SMALL, th->text_muted, false, false, tclip);
        } else {
            for (size_t i = 0U; i < ipc->link_root_count; ++i) {
                const mzt_link_root *lr = &ipc->link_roots[i];
                bool sel = (d->link_selected_idx == (int)i);
                if (!dlg_table_row_visible(&rows, ry, rh)) {
                    ry += rh;
                    continue;
                }
                gishur_box rb = {bx + 1.0f, ry, bw - 2.0f, rh, gishur_attach_idx_invalid(), 0U};
                mzt_emit_fill(ui, elem, &rb, 0.0f, sel ? th->row_selected : ((i % 2U == 1U) ? th->row_alt : th->surface_content), rclip);
                mzt_emit_fill_xywh(ui, elem, bx, ry + rh - 1.0f, bw, 1.0f, 0.0f, th->border_subtle, rclip);
                (void)dlg_hits_push_clipped_to(d, MZT_DHIT_ROW, &rb, &rows, DACT_LINK_SELECT, (int)i, 0,
                        lr->old_prefix, sel, true);
                gishur_box c0 = {bx + 8.0f, ry, w_half - 14.0f, rh, gishur_attach_idx_invalid(), 0U};
                gishur_box c1 = {bx + w_half + 8.0f, ry, w_half - 14.0f, rh, gishur_attach_idx_invalid(), 0U};
                gishur_box c2 = {bx + w_half * 2.0f + 6.0f, ry, w_trk - 12.0f, rh, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem, &c0, mzt_arena_ellipsize(ui, lr->old_prefix, c0.width, STYLE_SMALL), STYLE_SMALL, th->text_primary, false, false, rclip);
                mzt_emit_text(ui, elem, &c1, mzt_arena_ellipsize(ui, lr->new_prefix, c1.width, STYLE_SMALL), STYLE_SMALL, th->text_primary, false, false, rclip);
                mzt_emit_text(ui, elem++, &c2, mzt_arena_printf(ui, "%d", lr->affected_tracks), STYLE_SMALL, th->text_secondary, true, false, rclip);
                ry += rh;
            }
            dlg_table_scrollbar(ui, &rows, rclip);
        }
        y += tbl_h + 8.0f;

        if (d->link_add_open) {
            float half_in = floorf((bw - 258.0f) * 0.5f);
            gishur_box in0 = {bx, y, half_in, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box in1 = {bx + half_in + 88.0f, y, half_in, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box source = {in0.x + in0.width + 4.0f, y, 80.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box target = {in1.x + in1.width + 4.0f, y, 80.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box bap = {bx + bw - 72.0f, y, 72.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_input_field(ui, elem++, &in0, 0, "Source prefix (/old/path)", bclip);
            dlg_emit_input_field(ui, elem++, &in1, 1, "Target prefix (/new/path)", bclip);
            dlg_emit_btn(ui, elem++, &source, "Browse...", false, false, bclip,
                         DACT_PICK_PATH, 0, MZT_PICKER_FOLDER, true);
            dlg_emit_btn(ui, elem++, &target, "Browse...", false, false, bclip,
                         DACT_PICK_PATH, 1, MZT_PICKER_FOLDER, true);
            dlg_emit_btn(ui, elem++, &bap, "Link", true, false, bclip, DACT_LINK_APPLY, 0, 0, true);
        }
        break;
    }

    case MZT_DLG_KEYBINDINGS: {
        allow_body_scroll = false;
        y = by;
        elem = dlg_emit_keybindings_body(ui, elem, bx, by, bw, bh, bclip);
        break;
    }

    case MZT_DLG_PLAYLIST_METADATA: {
        gishur_box label = playlist_box(bx, y, 102.0f, 28.0f);
        gishur_box control = playlist_box(bx + 108.0f, y, bw - 108.0f, 28.0f);
        dlg_emit_playlist_line(ui, elem++, &label, "Metadata line", th->text_primary, bclip);
        dlg_emit_combo(ui, elem++, &control, DCOMBO_PL_SUBTITLE, PL_SUBTITLE_LABELS[ui->layout.playlist_subtitle],
                       true, bclip, DACT_PL_SUBTITLE, 0, true);
        if (!d->inputs[0].focused && !d->combo.open)
            mzt_emit_border(ui, elem++, &control, 4.0f, 1.5f, th->accent, bclip);
        label.y = control.y = y + 36.0f;
        dlg_emit_playlist_line(ui, elem++, &label, "Date format", th->text_primary, bclip);
        dlg_emit_input_field(ui, elem++, &control, 0, MZT_PL_DATE_DEFAULT, bclip);
        gishur_box hint = playlist_box(bx, y + 72.0f, bw, 20.0f);
        dlg_emit_playlist_line(ui, elem++, &hint, "Try dd/MM/yyyy or d MMM yyyy HH:mm:ss. Use 'quotes' for text.",
                               th->text_secondary, bclip);
        hint.y += 22.0f;
        const char *explain = ui->layout.playlist_subtitle == MZT_PL_CLASSIC
            ? "Classic shows counts with modification dates or saved queue types."
            : ui->layout.playlist_subtitle == MZT_PL_COMMENT ? "Saved queues have no comments."
            : ui->layout.playlist_subtitle == MZT_PL_NONE ? "Track counts remain beside the names."
            : "Saved queues use the time they were saved.";
        dlg_emit_playlist_line(ui, elem++, &hint, explain, th->text_secondary, bclip);
        hint.y += 22.0f;
        if (d->notice[0]) dlg_emit_playlist_line(ui, elem++, &hint, d->notice, th->err_text, bclip);
        y = hint.y + 20.0f;
        break;
    }
    case MZT_DLG_TRACK_INFO_CFG:
        y = rdlg_emit_track_info(ui, bx, y, bw, bclip, &elem);
        break;

    case MZT_DLG_PLAYLIST_IMPORT:
        allow_body_scroll = false;
        elem = dlg_emit_playlist_import(ui, ipc, elem, bx, y, bw, by + bh, bclip);
        break;
    case MZT_DLG_PLAYLIST_ADD:
        allow_body_scroll = false;
        elem = dlg_emit_playlist_add(ui, ipc, elem, bx, y, bw, by + bh, bclip);
        break;
    case MZT_DLG_PLAYLIST_ACTION:
        allow_body_scroll = false;
        elem = dlg_emit_playlist_action(ui, ipc, elem, bx, y, bw, by + bh, bclip);
        break;

    case MZT_DLG_PANEL_ORDER: {
        dlg_sync_panel_order_draft(ui);
        if (d->notice[0] != '\0') {
            y = rdlg_emit_callout(ui, &elem, bx, y, bw, d->notice, d->notice_is_error, false, bclip);
        }
        bool explicit_fo = mzt_kb_has_explicit_focus_order(&ui->kb);
        float ih = 0.0f;
        dlg_emit_wrapped_2lines(
            ui, elem++, bx, y, bw,
            "Reorder Library panels and toggle pane visibility. Hidden panes are skipped during h/l traversal.",
            STYLE_SMALL, th->text_primary, 17.0f, bclip, &ih);
        y += ih + 8.0f;

        float list_h = 136.0f;
        gishur_box lbox = {bx, y, bw, list_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, elem, &lbox, 4.0f, th->surface_content, bclip);
        mzt_emit_border(ui, elem++, &lbox, 4.0f, 1.0f, th->btn_border, bclip);
        uint16_t lclip = mzt_push_clip_intersect(ui, &lbox, bclip);

        if (d->panel_selected_idx < 0 || d->panel_selected_idx > 3) d->panel_selected_idx = 0;
        for (int pos = 0; pos < 4; ++pos) {
            int pid = d->panel_order_draft[pos];
            if (pid < 0 || pid > 3) pid = pos;
            bool vis = d->panel_vis_draft[pid];

            bool sel = (d->panel_selected_idx == pos);
            float ry = y + 4.0f + (float)pos * 30.0f;
            gishur_box rb = {bx + 3.0f, ry, bw - 6.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            if (sel) {
                mzt_emit_fill(ui, elem, &rb, 3.0f, th->row_selected, lclip);
                mzt_emit_border(ui, elem, &rb, 3.0f, 1.0f, th->accent, lclip);
            }
            gishur_box ckb = {bx + 8.0f, ry + 2.0f, 22.0f, 24.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_adwaita_checkbox_row(ui, elem, &ckb, "", vis, false, lclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &ckb, DACT_PANEL_TOGGLE, pid, 0,
                    PANEL_NAMES[pid], vis, true);

            gishur_box lb = {bx + 32.0f, ry, bw - 42.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &lb, PANEL_NAMES[pid], sel ? STYLE_SMALL_BOLD : STYLE_SMALL,
                          vis ? th->text_primary : th->text_muted, false, false, lclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &lb, DACT_PANEL_SELECT, pos, 0,
                    PANEL_NAMES[pid], sel, true);
        }
        y += list_h + 8.0f;

        gishur_box bup = {bx, y, 76.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box bdn = {bx + 82.0f, y, 76.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn_ex(ui, elem++, &bup, "Move up", false, false, d->panel_selected_idx > 0, bclip, DACT_PANEL_UP, d->panel_selected_idx, 0, true);
        dlg_emit_btn_ex(ui, elem++, &bdn, "Move down", false, false, d->panel_selected_idx < 3, bclip, DACT_PANEL_DOWN, d->panel_selected_idx, 0, true);
        y += 36.0f;

        float note_h = explicit_fo ? 74.0f : 44.0f;
        gishur_box nbox = {bx, y, bw, note_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, elem, &nbox, 4.0f, th->surface_content, bclip);
        mzt_emit_border(ui, elem++, &nbox, 4.0f, 1.0f,
                        explicit_fo ? th->accent : th->btn_border, bclip);
        if (explicit_fo) {
            char kb_ord[96];
            mzt_kb_format_focus_order_list(ui->kb.focus_order, ui->kb.focus_order_count, kb_ord, sizeof(kb_ord));
            const char *hdr = "Overridden by Keybindings focus-order";
            const char *det = mzt_arena_printf(
                ui, "Active: %s. Changes here keep that override; reset in Settings > Keybindings.", kb_ord);
            gishur_box hb = {bx + 8.0f, y + 6.0f, bw - 16.0f, 18.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &hb, hdr, STYLE_SMALL_BOLD, th->text_primary, false, false, bclip);
            float dh = 0.0f;
            dlg_emit_wrapped_2lines(ui, elem++, bx + 8.0f, y + 26.0f, bw - 16.0f, det,
                                    STYLE_CAPTION, th->text_secondary, 16.0f, bclip, &dh);
            gishur_box db = {bx + 8.0f, y + 26.0f, bw - 16.0f, dh > 0.0f ? dh : 32.0f, gishur_attach_idx_invalid(), 0U};
            (void)dlg_hits_push_clipped(d, MZT_DHIT_INFO, &hb, DACT_NONE, 0, 1, hdr, false, false);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_INFO, &db, DACT_NONE, 1, 1, det, false, false);
        } else {
            const char *msg = "Active traversal: follows visible Panel Order above unless Keybindings sets a focus-order.";
            float mh = 0.0f;
            dlg_emit_wrapped_2lines(ui, elem++, bx + 8.0f, y + 6.0f, bw - 16.0f, msg,
                                    STYLE_CAPTION, th->text_secondary, 16.0f, bclip, &mh);
            gishur_box mb = {bx + 8.0f, y + 6.0f, bw - 16.0f, mh > 0.0f ? mh : 32.0f, gishur_attach_idx_invalid(), 0U};
            (void)dlg_hits_push_clipped(d, MZT_DHIT_INFO, &mb, DACT_NONE, 0, 1, msg, false, false);
        }
        y += note_h + 4.0f;
        break;
    }

    case MZT_DLG_COLUMN_OPTIONS: {
        mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, d->col_table_view);
        if (d->notice[0] != '\0') {
            y = rdlg_emit_callout(ui, &elem, bx, y, bw, d->notice, d->notice_is_error, false, bclip);
        }
        float tab_gap = 4.0f;
        int tab_count = (int)(sizeof(column_tabs) / sizeof(column_tabs[0]));
        int tabs_per_row = bw >= 550.0f ? tab_count : 3;
        float tab_w = (bw - tab_gap * (float)(tabs_per_row - 1)) / (float)tabs_per_row;
        for (int tab = 0; tab < tab_count; ++tab) {
            gishur_box box = {bx + (tab_w + tab_gap) * (float)(tab % tabs_per_row),
                              y + 32.0f * (float)(tab / tabs_per_row), tab_w, 28.0f,
                              gishur_attach_idx_invalid(), 0U};
            bool active = d->col_table_view == column_tabs[tab].view;
            bool hovered = !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &box);
            mzt_emit_kv_button_ex(ui, elem++, &box, column_tabs[tab].label, false, active, true, hovered, bclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_TAB, &box, DACT_COL_TABLE_TAB, tab, 0,
                    column_tabs[tab].label, active, true);
        }
        y += 32.0f * (float)((tab_count + tabs_per_row - 1) / tabs_per_row) + 4.0f;
        const float list_y = y;
        const float row_h = 26.0f;
        const float list_h = 4.0f + row_h * (float)tbl->count;
        if (d->col_selected_idx < 0 || d->col_selected_idx >= tbl->count) d->col_selected_idx = 0;

        bool stacked = bw < 360.0f;
        float left_w = stacked ? bw : floorf(bw * 0.48f);
        float gap = 12.0f;
        float right_x = stacked ? bx : (bx + left_w + gap);
        float right_w = stacked ? bw : (bw - left_w - gap);

        /* Left column list */
        gishur_box lbox = {bx, list_y, left_w, list_h, gishur_attach_idx_invalid(), 0U};
        mzt_emit_fill(ui, elem, &lbox, 4.0f, th->surface_content, bclip);
        mzt_emit_border(ui, elem++, &lbox, 4.0f, 1.0f, th->btn_border, bclip);
        uint16_t lclip = mzt_push_clip_intersect(ui, &lbox, bclip);

        for (int i = 0; i < tbl->count; ++i) {
            const mzt_col_spec *cs = &tbl->cols[i];
            bool sel = (d->col_selected_idx == i);
            float ry = list_y + 2.0f + (float)i * row_h;
            gishur_box rb = {bx + 1.0f, ry, left_w - 2.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            if (sel) mzt_emit_fill(ui, elem, &rb, 0.0f, th->accent, lclip);
            else if (i % 2 == 1) mzt_emit_fill(ui, elem, &rb, 0.0f, th->row_alt, lclip);

            gishur_box ckb = {bx + 6.0f, ry + 2.0f, 20.0f, 22.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_adwaita_checkbox_row_ex(ui, elem, &ckb, "", cs->visible, cs->kind != MZT_CK_TITLE, false, lclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &ckb, DACT_COL_TOGGLE, i, 0,
                    cs->label, cs->visible, cs->kind != MZT_CK_TITLE);

            gishur_box lb = {bx + 28.0f, ry, left_w - 34.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            const char *clbl = cs->label[0] ? cs->label : cs->key;
            mzt_emit_text(ui, elem++, &lb, clbl, sel ? STYLE_SMALL_BOLD : STYLE_SMALL,
                          sel ? th->text_on_accent : (cs->visible ? th->text_primary : th->text_muted),
                          false, false, lclip);
            (void)dlg_hits_push_clipped(d, MZT_DHIT_ROW, &lb, DACT_COL_SELECT, i, 0,
                    clbl, sel, true);
        }

        /* Right controls for selected column */
        float ry = stacked ? (list_y + list_h + 10.0f) : list_y;
        gishur_box bup = {right_x, ry, right_w, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn_ex(ui, elem++, &bup, "Move up", false, false, d->col_selected_idx > 0, bclip, DACT_COL_UP, d->col_selected_idx, 0, true);
        ry += 34.0f;

        gishur_box bdn = {right_x, ry, right_w, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn_ex(ui, elem++, &bdn, "Move down", false, false, d->col_selected_idx + 1 < tbl->count, bclip, DACT_COL_DOWN, d->col_selected_idx, 0, true);
        ry += 40.0f;

        if (tbl->count > 0) {
            const mzt_col_spec *cs = &tbl->cols[d->col_selected_idx];
            float lw = fminf(96.0f, right_w * 0.45f);
            float cw_ctrl = right_w - lw - 6.0f;
            gishur_box dlbl = {right_x, ry, lw, 26.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &dlbl, mzt_arena_ellipsize(ui, "Drop behavior", lw, STYLE_SMALL),
                          STYLE_SMALL, th->text_primary, false, false, bclip);
            gishur_box dcmb = {right_x + lw + 6.0f, ry, cw_ctrl, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_combo(ui, elem++, &dcmb, DCOMBO_COL_DROP, COL_DROP_LABELS[(int)cs->priority % 3],
                           true, bclip, DACT_COL_PRIO_SEL, d->col_selected_idx, true);
            ry += 36.0f;

            int rank = column_drop_rank(tbl, cs->key);
            const struct {
                const char *label;
                const char *value;
                int dec;
                int inc;
            } steppers[] = {
                {"Preferred width", mzt_arena_printf(ui, "%.0f px", cs->baseline_width), DACT_COL_WIDTH_DEC, DACT_COL_WIDTH_INC},
                {"Minimum width", mzt_arena_printf(ui, "%.0f px", cs->min_width), DACT_COL_MIN_DEC, DACT_COL_MIN_INC},
                {"Drop order", rank < 0 ? "Unranked" : mzt_arena_printf(ui, "%d", rank + 1), DACT_COL_RANK_DEC, DACT_COL_RANK_INC},
            };
            for (size_t i = 0U; i < sizeof(steppers) / sizeof(steppers[0]); ++i) {
                gishur_box label = {right_x, ry, lw, 26.0f, gishur_attach_idx_invalid(), 0U};
                mzt_emit_text(ui, elem++, &label, mzt_arena_ellipsize(ui, steppers[i].label, lw, STYLE_SMALL),
                              STYLE_SMALL, th->text_primary, false, false, bclip);
                gishur_box stepper = {right_x + lw + 6.0f, ry, cw_ctrl, 26.0f, gishur_attach_idx_invalid(), 0U};
                dlg_emit_compact_stepper(ui, elem++, &stepper, steppers[i].value, true, bclip,
                                         steppers[i].dec, steppers[i].inc, d->col_selected_idx, true);
                ry += 34.0f;
            }
        }

        y = fmaxf(list_y + list_h, ry);
        if (d->col_table_view != MZT_VIEW_LIBRARY) break;
        /* Compact Art placement checkboxes */
        mzt_emit_fill_xywh(ui, elem++, right_x, ry, right_w, 1.0f, 0.0f, th->hairline_dark, bclip);
        ry += 10.0f;
        gishur_box a1 = {right_x, ry, right_w, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_adwaita_checkbox_row(ui, elem++, &a1, "Separate Art column",
                                      ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH,
                                      !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &a1), bclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &a1, DACT_COL_ART_SEP, 0, 0,
                "Separate Art column", ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH, true);
        ry += 26.0f;

        gishur_box a2 = {right_x, ry, right_w, 22.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_adwaita_checkbox_row(ui, elem++, &a2, "Inline Art inside Title",
                                      ui->layout.tracks_art_mode == MZT_ART_INLINE || ui->layout.tracks_art_mode == MZT_ART_BOTH,
                                      !d->combo.open && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &a2), bclip);
        (void)dlg_hits_push_clipped(d, MZT_DHIT_TOGGLE, &a2, DACT_COL_ART_INLINE, 0, 0,
                "Inline Art inside Title", ui->layout.tracks_art_mode == MZT_ART_INLINE || ui->layout.tracks_art_mode == MZT_ART_BOTH, true);
        y = fmaxf(y, ry + a2.height);
        break;
    }

    case MZT_DLG_PLAYBACK_RESUME:
        y = rdlg_emit_playback_resume(ui, ipc, bx, y, bw, bclip, &elem);
        break;

    case MZT_DLG_SCROBBLE_CREDS: {
        bool lastfm = dlg_scrobble_is_lastfm(d);
        const mzt_scrobbler_dest *saved = scrob_saved(d, ipc);
        const int storage = scrob_storage(d, ipc);
        const bool waiting = d->workflow_serial != 0U;
        const bool consent = scrob_needs_consent(d);
        const char *subject = saved != NULL ? saved->name : d->scrob_edit_id;
        const char *st_line = !d->scrob_edit_mode ? "New destination"
            : saved == NULL ? mzt_arena_printf(ui, "Credentials for %s", subject)
            : strcmp(saved->storage_backend, "environment") == 0
                ? mzt_arena_printf(ui, "%s: token from LISTENBRAINZ_TOKEN", subject)
            : saved->token_set
                ? mzt_arena_printf(ui, "%s: sign-in saved in %s", subject, scrob_storage_label(saved->storage_backend))
                : mzt_arena_printf(ui, "%s: no saved sign-in", subject);
        gishur_box sl = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &sl, mzt_arena_ellipsize(ui, st_line, bw, STYLE_SMALL),
                      STYLE_SMALL, th->text_primary, false, false, bclip);
        y += 24.0f;
        if (saved != NULL && saved->storage_leftover[0] != '\0') {
            gishur_box old = {bx, y - 4.0f, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &old,
                          mzt_arena_printf(ui, "An old copy is still in %s.", scrob_storage_label(saved->storage_leftover)),
                          STYLE_CAPTION, th->err_red, false, false, bclip);
            y += 18.0f;
        }

        /* Storage combo row */
        gishur_box stlbl = {bx, y, 60.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &stlbl, "Storage", STYLE_SMALL, th->text_primary, false, false, bclip);
        gishur_box stcmb = {bx + 66.0f, y, bw - 66.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_combo(ui, elem++, &stcmb, DCOMBO_SCROB_STORAGE, SCROB_STORAGE_LABELS[storage],
                       true, bclip, DACT_SCROB_STORAGE_SEL, 0, true);
        y += 32.0f;

        gishur_box sdesc = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &sdesc, lastfm ? "For the sign-in. The API key and secret stay in player settings."
                                                 : SCROB_STORAGE_DESCS[storage],
                      STYLE_CAPTION, th->text_secondary, false, false, bclip);
        y += 22.0f;

        if (!d->scrob_edit_mode) {
            /* Service type combo + Name + URL */
            gishur_box klbl = {bx, y, 60.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &klbl, "Service", STYLE_SMALL, th->text_primary, false, false, bclip);
            gishur_box kcmb = {bx + 66.0f, y, 140.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_combo(ui, elem++, &kcmb, DCOMBO_SCROB_KIND, SCROB_KIND_LABELS[d->scrob_kind_idx],
                           !waiting, bclip, DACT_SCROB_KIND_SEL, 0, true);
            gishur_box nin = {bx + 212.0f, y, bw - 212.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            if (!lastfm) dlg_emit_input_field(ui, elem++, &nin, 0, "Destination name", bclip);
            y += 32.0f;
        }

        gishur_box user_label = {bx, y, 112.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box user = {bx + 112.0f, y, bw - 112.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        mzt_emit_text(ui, elem++, &user_label, "Username", STYLE_SMALL, th->text_primary, false, false, bclip);
        dlg_emit_input_field(ui, elem++, &user, 2, "", bclip);
        y += 32.0f;
        if (scrob_address_shown(d)) {
            gishur_box label = {bx, y, 112.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            gishur_box field = {bx + 112.0f, y, bw - 112.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &label, lastfm ? "Last.fm API key" : "Endpoint URL",
                          STYLE_SMALL, th->text_primary, false, false, bclip);
            dlg_emit_input_field(ui, elem++, &field, 1, "", bclip);
            y += 32.0f;
        }

        gishur_box pwb = {bx, y, lastfm ? bw : bw - 68.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
        if (lastfm) {
            dlg_emit_password_field(ui, elem++, &pwb, "Last.fm API secret", SCROB_API_SECRET, bclip);
        } else {
            dlg_emit_password_field(ui, elem++, &pwb, "Enter a new user token", SCROB_TOKEN, bclip);
            gishur_box revb = {bx + bw - 62.0f, y, 62.0f, 28.0f, gishur_attach_idx_invalid(), 0U};
            dlg_emit_btn(ui, elem++, &revb, d->scrob_token_reveal ? "Hide" : "Show", false, d->scrob_token_reveal,
                         bclip, DACT_SCROB_REVEAL, 0, 0, true);
        }
        y += 36.0f;

        if (consent) y = rdlg_emit_callout(ui, &elem, bx, y, bw, SCROB_UNENCRYPTED_RISK, true, false, bclip) + 8.0f;

        /* Token action row */
        float b3w = floorf((bw - 12.0f) / 3.0f);
        const bool movable = saved == NULL || (saved->token_set &&
            (strcmp(saved->storage_backend, "passphrase") != 0 || saved->storage_leftover[0] != '\0'));
        const struct {
            const char *label;
            int action;
            bool shown, enabled;
        } actions[] = {
            {"Last.fm sign in", DACT_SCROB_LASTFM_AUTH, lastfm, true},
            {"Move to vault", DACT_SCROB_MOVE, d->scrob_edit_mode, movable && !waiting},
            {"Save credentials", DACT_SCROB_SUBMIT, !consent, !waiting},
            {"Use anyway", DACT_SCROB_UNENCRYPTED, consent, !waiting},
            {"Disconnect", DACT_SCROB_DISCONNECT, d->scrob_edit_mode, !waiting},
        };
        const float action_w = lastfm ? floorf((bw - 18.0f) / 4.0f) : b3w;
        float action_x = bx;
        for (size_t i = 0U; i < sizeof(actions) / sizeof(actions[0]); ++i) {
            if (!actions[i].shown) continue;
            gishur_box ab = {action_x, y, action_w, 26.0f, gishur_attach_idx_invalid(), 0U};
            const dlg_btn_tone tone = actions[i].action == DACT_SCROB_SUBMIT ? DLG_BTN_PRIMARY
                : actions[i].action == DACT_SCROB_UNENCRYPTED ? DLG_BTN_DESTRUCTIVE_QUIET : DLG_BTN_SECONDARY;
            dlg_emit_btn_tone(ui, elem++, &ab, actions[i].label, tone, false, actions[i].enabled, bclip,
                              actions[i].action, 0, 0, true);
            action_x += action_w + 6.0f;
        }
        y += 34.0f;

        gishur_box pass = {bx, y, bw, 28.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_password_field(ui, elem++, &pass, "Vault passphrase", SCROB_VAULT_PASS, bclip);
        y += 32.0f;

        /* 3-button vault row */
        bool v_loaded = (ipc != NULL && ipc->ext_vault.loaded);
        bool v_exists = (ipc != NULL && ipc->ext_vault.exists);
        bool v_unlocked = (ipc != NULL && ipc->ext_vault.unlocked);
        bool v_opening = (ipc != NULL && ipc->ext_vault.opening);
        gishur_box bv0 = {bx, y, b3w, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box bv1 = {bx + b3w + 6.0f, y, b3w, 26.0f, gishur_attach_idx_invalid(), 0U};
        gishur_box bv2 = {bx + (b3w + 6.0f) * 2.0f, y, bw - (b3w + 6.0f) * 2.0f, 26.0f, gishur_attach_idx_invalid(), 0U};
        dlg_emit_btn_ex(ui, elem++, &bv0, "Create vault...", false, false,
                        ipc != NULL && (!v_loaded || !v_exists), bclip, DACT_SCROB_VAULT_CREATE, 0, 0, true);
        dlg_emit_btn_ex(ui, elem++, &bv1, "Unlock vault...", false, false,
                        ipc != NULL && (!v_loaded || v_exists) && !v_unlocked && !v_opening, bclip, DACT_SCROB_VAULT_UNLOCK, 0, 0, true);
        dlg_emit_btn_ex(ui, elem++, &bv2, "Lock vault", false, false,
                        v_unlocked, bclip, DACT_SCROB_VAULT_LOCK, 0, 0, true);
        y += 34.0f;

        gishur_box vst = {bx, y, bw, 18.0f, gishur_attach_idx_invalid(), 0U};
        bool unlocked = (ipc != NULL && ipc->ext_vault.unlocked);
        mzt_emit_text(ui, elem++, &vst, unlocked ? "Vault ready" : "Vault locked",
                      STYLE_CAPTION, th->text_secondary, false, false, bclip);
        y += 18.0f;
        if (d->notice[0] != '\0') {
            y = rdlg_emit_callout(ui, &elem, bx, y + 6.0f, bw, d->notice, d->notice_is_error, false, bclip);
        }
        break;
    }

    default:
        break;
    }

    /* Update scroll bounds & emit overlay scrollbar when body scrolls */
    if (allow_body_scroll) {
        double content_h = (double)(y - start_y);
        d->max_scroll = content_h > (double)bh ? (content_h - (double)bh + 8.0) : 0.0;
        if (d->scroll_y > d->max_scroll) d->scroll_y = d->max_scroll;
        if (d->scroll_y < 0.0) d->scroll_y = 0.0;
        mzt_emit_overlay_scrollbar_ex(ui, &d->sb, &d->body_rect, d->scroll_y,
                                      d->max_scroll, (double)d->body_rect.height,
                                      ID_DLG_BODY, 0U, true);
    }

    /* Consistent Footer Bar (chrome fill, crisp top rule, outer card rim drawn last) */
    if (has_footer && !page) {
        mzt_emit_fill(ui, ID_DLG_FOOTER, &ftr_box, card_r, pal.chrome_bg, 0U);
        mzt_emit_fill_xywh(ui, ID_DLG_FOOTER, ftr_box.x, ftr_box.y, ftr_box.width, card_r, 0.0f, pal.chrome_bg, 0U);
        mzt_emit_fill_xywh(ui, ID_DLG_FOOTER, ftr_box.x + 1.0f, ftr_box.y, ftr_box.width - 2.0f, 1.0f, 0.0f, pal.line, 0U);
    }
    if (!page) mzt_emit_border(ui, ID_DLG_CARD, &d->card_rect, card_r, 1.0f, pal.sheet_border, 0U);

    gishur_box ftr_inner = {
        ftr_box.x + 12.0f,
        ftr_box.y + 2.0f,
        ftr_box.width > 24.0f ? (ftr_box.width - 24.0f) : ftr_box.width,
        ftr_box.height - 4.0f,
        gishur_attach_idx_invalid(),
        0U,
    };
    dlg_footer_bar fb = {
        .left_x = ftr_box.x + 14.0f,
        .right_x = ftr_box.x + ftr_box.width - 14.0f,
        .y = ftr_box.y + 8.0f,
        .h = 28.0f,
        .gap = 8.0f,
        .clip = mzt_push_clip(ui, &ftr_inner),
    };
    const float close_reserve = dlg_footer_measure_w(ui, "Close", 74.0f) + fb.gap;

    switch (d->active) {
    case MZT_DLG_MPD_CONFIG: {
        const mzt_json *mpd = workflow_data(ipc, MZT_WORKFLOW_MPD);
        const bool running = mzt_json_bool(mzt_json_get(mpd, "running"), false);
        const dlg_footer_item left[] = {
            {"Refresh", 76.0f, DLG_BTN_QUIET, false, true, DACT_MPD_APPLY, 2, 0},
            {"Save", 74.0f, DLG_BTN_SECONDARY, false, mpd != NULL, DACT_MPD_APPLY, 0, 0},
            {running ? "Importing..." : "Import metadata", 132.0f, DLG_BTN_PRIMARY, false,
             mpd != NULL && !running, DACT_MPD_APPLY, 1, 0},
        };
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 3U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_CONFIRM_ACTION: {
        if (mzt_confirm_is_final(d->confirm_action)) {
            dlg_footer_emit_pair_right(ui, &fb, &elem,
                                       "Cancel", d->confirm_remove_selected ? DLG_BTN_SECONDARY : DLG_BTN_PRIMARY,
                                       d->confirm_action == MZT_CONFIRM_UNENCRYPTED_SCROBBLER ? "Use anyway" : "Remove",
                                       d->confirm_remove_selected ? DLG_BTN_DESTRUCTIVE : DLG_BTN_DESTRUCTIVE_QUIET,
                                       true, DACT_CONFIRM_ACTION, 0, 0);
        } else {
            dlg_footer_emit_pair_right(ui, &fb, &elem,
                                       "Cancel", DLG_BTN_SECONDARY,
                                       d->confirm_action == MZT_CONFIRM_DELETE_PLAYLIST ? "Delete playlist" :
                                       d->confirm_action == MZT_CONFIRM_DELETE_SELECTION ? "Delete selected" : "Confirm",
                                       DLG_BTN_DESTRUCTIVE,
                                       true, DACT_CONFIRM_ACTION, 0, 0);
        }
        break;
    }
    case MZT_DLG_SAVED_QUEUE_CHOOSER: {
        const bool selected = d->workflow_key[0] && workflow_button_ready(ipc);
        const dlg_footer_item left[] = {
            {"Restore", 78.0f, DLG_BTN_PRIMARY, false, selected && !d->snapshot_delete, DACT_SNAPSHOT_ACTION, 0, 0},
            {"Merge (play next)", 128.0f, DLG_BTN_SECONDARY, false, selected && !d->snapshot_delete,
             DACT_SNAPSHOT_ACTION, 1, 0},
            {d->snapshot_delete ? "Confirm delete" : "Delete...", 108.0f,
             d->snapshot_delete ? DLG_BTN_DESTRUCTIVE : DLG_BTN_DESTRUCTIVE_QUIET,
             false, selected, DACT_SNAPSHOT_ACTION, 2, 0},
        };
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 3U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_RATING_REVIEW:
    case MZT_DLG_DUPLICATE_COPIES: {
        const mzt_json *review = workflow_data(ipc, MZT_WORKFLOW_RATING_REVIEW);
        dlg_footer_item left[3] = {
            {"Refresh", 78.0f, DLG_BTN_QUIET, false, workflow_button_ready(ipc), DACT_WORKFLOW_REFRESH, 0, 0},
        };
        size_t lcount = 1U;
        if (d->active == MZT_DLG_RATING_REVIEW) {
            if (mzt_json_len(mzt_json_get(review, "items")) >= 32U &&
                !d->workflow_path[0] && !d->workflow_recording[0]) {
                left[lcount++] = (dlg_footer_item){
                    "Older items", 94.0f, DLG_BTN_SECONDARY, false, true, DACT_REVIEW_OLDER, 0, 0,
                };
            }
            if (d->review_before || d->workflow_path[0] || d->workflow_recording[0]) {
                left[lcount++] = (dlg_footer_item){
                    "Pending writes", 106.0f, DLG_BTN_SECONDARY, false, true, DACT_REVIEW_OLDER, 0, 1,
                };
            }
        }
        dlg_footer_emit_left_items(ui, &fb, &elem, left, lcount, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_PLAYBACK_PROFILE:
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    case MZT_DLG_STOP_AFTER: {
        const int midx = (d->stop_after_mode_idx >= 0 && d->stop_after_mode_idx < 6)
            ? d->stop_after_mode_idx : 3;
        const int value = stop_value(d);
        const bool valid = midx == 0 ? (ipc != NULL && ipc->stop_after_active)
            : !stop_limit(midx) || value > 0;
        const char *ok_lbl = dlg_stop_primary_label(ui, midx, value);
        dlg_footer_emit_pair_right(ui, &fb, &elem, "Cancel", DLG_BTN_SECONDARY,
                                   ok_lbl, DLG_BTN_PRIMARY, valid, DACT_STOP_OK, 0, 0);
        break;
    }
    case MZT_DLG_PLAYBACK_RESUME: {
        if (ipc != NULL && ipc->playback_resume.available) {
            const dlg_footer_item left[] = {
                {"Resume now", 100.0f, DLG_BTN_SECONDARY, false, true, DACT_RESUME_APPLY, 0, 0},
            };
            dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        }
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_PANEL_ORDER: {
        const dlg_footer_item left[] = {
            {"Reset", 70.0f, DLG_BTN_QUIET, false, true, DACT_PANEL_RESET, 0, 0},
        };
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        dlg_footer_emit_immediate_hint(ui, &fb, &pal);
        break;
    }
    case MZT_DLG_COLUMN_OPTIONS: {
        const dlg_footer_item left[] = {
            {"Reset defaults", 112.0f, DLG_BTN_QUIET, false, true, DACT_COL_RESET, 0, 0},
        };
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        dlg_footer_emit_immediate_hint(ui, &fb, &pal);
        break;
    }
    case MZT_DLG_ARTWORK_CACHE: {
        bool can_clear_art = (ipc != NULL && (ipc->artwork_cache.entry_count > 0 || ipc->artwork_cache.disk_bytes > 0));
        const dlg_footer_item left[] = {
            {"Clear Cache", 100.0f, DLG_BTN_DESTRUCTIVE_QUIET, false, can_clear_art, DACT_ART_CLEAR, 0, 0},
        };
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_KEYBINDINGS: {
        static const char *const KB_SCOPES[7] = {
            "Navigation", "Queue", "Library", "File explorer", "Search", "Playlists", "Global"
        };
        if (d->kb_tab < MZT_KB_SCOPE_COUNT) {
            const char *rst_lbl = mzt_arena_printf(ui, "Restore %s defaults", KB_SCOPES[d->kb_tab % 7]);
            const dlg_footer_item left[] = {
                {rst_lbl, 152.0f, DLG_BTN_QUIET, false, !d->kb_capturing && d->kb_conflict_idx < 0,
                 DACT_KB_RESET_ALL, 0, 0},
            };
            dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        }
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        if (d->notice[0] != '\0' && fb.right_x - fb.left_x > 48.0f) {
            const float mw = fb.right_x - fb.left_x;
            gishur_box msg = {fb.left_x, fb.y, mw, fb.h, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, elem++, &msg, mzt_arena_ellipsize(ui, d->notice, mw, STYLE_CAPTION),
                          STYLE_CAPTION, d->notice_is_error ? pal.err_ink : pal.secondary_ink,
                          false, false, fb.clip);
        }
        break;
    }
    case MZT_DLG_SOURCE_DIRS: {
        if (d->src_tab == 1) {
            const dlg_footer_item left[] = {
                {"Reset defaults", 112.0f, DLG_BTN_QUIET, false, true, DACT_SRC_EXCL_RESET, 0, 0},
            };
            dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
            dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
            break;
        }
        bool has_sel_root = (ipc != NULL && !ipc->scan_running && ipc->lib_root_count > 0U &&
                             d->src_selected_idx >= 0 && (size_t)d->src_selected_idx < ipc->lib_root_count);
        bool any_scan_enabled = false;
        if (ipc != NULL) {
            for (size_t ri = 0U; ri < ipc->lib_root_count; ++ri) {
                if (ipc->lib_roots[ri].scan_enabled) {
                    any_scan_enabled = true;
                    break;
                }
            }
        }
        bool scan_paused = (ipc != NULL && !ipc->scan_running &&
                            ipc->scan_fill_paused && ipc->scan_pending_fill_count > 0);
        dlg_footer_item left[5] = {
            {"Add...", 68.0f, DLG_BTN_SECONDARY, d->src_add_open, true, DACT_SRC_TOGGLE_ADD, 0, 0},
            {"Remove", 74.0f, DLG_BTN_SECONDARY, false, has_sel_root, DACT_SRC_REMOVE, d->src_selected_idx, 0},
            {"Scan Selected", 106.0f, DLG_BTN_SECONDARY, false, has_sel_root, DACT_SRC_SCAN, 0, 0},
        };
        size_t lcount = 3U;
        if (ipc != NULL && ipc->scan_running) {
            left[lcount++] = (dlg_footer_item){
                "Cancel Scan", 100.0f, DLG_BTN_SECONDARY, false, true, DACT_SRC_CANCEL_SCAN, 0, 0,
            };
        } else if (scan_paused) {
            left[lcount++] = (dlg_footer_item){
                "Resume Fill", 98.0f, DLG_BTN_PRIMARY, false, true, DACT_SRC_RESUME_FILL, 0, 0,
            };
            left[lcount++] = (dlg_footer_item){
                "Discard Pending", 118.0f, DLG_BTN_SECONDARY, false, true, DACT_SRC_DISCARD_FILL, 0, 0,
            };
        } else {
            left[lcount++] = (dlg_footer_item){
                "Scan Enabled", 104.0f, DLG_BTN_SECONDARY, false,
                ipc != NULL && ipc->lib_root_count > 0U && any_scan_enabled, DACT_SRC_FORCE_RESCAN, 0, 0,
            };
        }
        fb.gap = 6.0f;
        dlg_footer_emit_left_items(ui, &fb, &elem, left, lcount, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_GENRE_CURATION: {
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        dlg_footer_emit_btn_right(ui, &fb, &elem, d->genre_reset_pending ? "Remove all?" : "Reset",
                                  d->genre_reset_pending ? 100.0f : 72.0f, DLG_BTN_QUIET, true,
                                  DACT_GENRE_RESET, 0, 0);
        if (d->genre_tab == 2) {
            dlg_footer_emit_btn_right(ui, &fb, &elem, "Hide/Show", 104.0f, DLG_BTN_SECONDARY,
                                      d->selected_genre_idx >= 0, DACT_GENRE_HIDE_TOGGLE,
                                      d->selected_genre_idx, 0);
        }
        const float note_w = fb.right_x - fb.left_x;
        if (note_w > 60.0f) {
            gishur_box note = {fb.left_x, fb.y + 4.0f, note_w, 20.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_DLG_FOOTER, &note,
                          mzt_arena_ellipsize(ui, "Changes apply to the next radio session.", note_w, STYLE_CAPTION),
                          STYLE_CAPTION, pal.secondary_ink, false, false, fb.clip);
        }
        break;
    }
    case MZT_DLG_SCROBBLE_CREDS: {
        const dlg_footer_item left[] = {
            {"Refresh status", 110.0f, DLG_BTN_QUIET, false, true, DACT_SCROB_REFRESH, 0, 0},
        };
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_PLAYLIST_METADATA:
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    case MZT_DLG_TRACK_INFO_CFG: {
        const dlg_footer_item left[] = {
            {"Reset", 72.0f, DLG_BTN_QUIET, false, true, DACT_TI_RESET, 0, 0},
        };
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        dlg_footer_emit_immediate_hint(ui, &fb, &pal);
        break;
    }
    case MZT_DLG_RANKING:
        if (d->ranking_save_failed && !d->ranking_save_pending &&
            d->ranking_draft_loaded && dlg_ranking_validate_draft(&d->ranking_draft, NULL)) {
            const dlg_footer_item left[] = {
                {"Retry", 72.0f, DLG_BTN_PRIMARY, false, true, DACT_RANK_APPLY, 0, 0},
            };
            dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        }
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    case MZT_DLG_RADIO_CUSTOM: {
        const mzt_json *prof_st = radio_profile_state(d, ipc);
        const mzt_json *undo_node = mzt_json_get(prof_st, "can_undo");
        const mzt_json *redo_node = mzt_json_get(prof_st, "can_redo");
        const bool can_undo = undo_node != NULL ? mzt_json_bool(undo_node, false) : (ipc != NULL && ipc->radio_can_undo);
        const bool can_redo = redo_node != NULL ? mzt_json_bool(redo_node, false) : (ipc != NULL && ipc->radio_can_redo);
        const dlg_footer_item left[] = {
            {"Reset to Default", 122.0f, DLG_BTN_QUIET, false, true, DACT_RADIO_RESET, 0, 0},
            {"Undo", 56.0f, DLG_BTN_SECONDARY, false, can_undo, DACT_RADIO_UNDO, 0, 0},
            {"Redo", 56.0f, DLG_BTN_SECONDARY, false, can_redo, DACT_RADIO_REDO, 0, 0},
        };
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 3U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_AUDIO_ANALYSIS: {
        if (ipc != NULL && ipc->analysis_status.running) {
            const dlg_footer_item left[] = {
                {"Cancel Analysis", 114.0f, DLG_BTN_SECONDARY, false, true, DACT_ANALYSIS_CANCEL, 0, 0},
            };
            dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        } else {
            const dlg_footer_item left[] = {
                {"Start Analysis", 110.0f, DLG_BTN_PRIMARY, false, true, DACT_ANALYSIS_START, 0, 0},
                {"Force Re-analyze", 122.0f, DLG_BTN_SECONDARY, false, true, DACT_ANALYSIS_FORCE, 0, 0},
            };
            dlg_footer_emit_left_items(ui, &fb, &elem, left, 2U, close_reserve);
        }
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_SEMANTIC_SEARCH: {
        bool has_res = (ipc != NULL && ipc->semantic.result_count > 0U);
        const dlg_footer_item left[] = {
            {"Play now", 78.0f, DLG_BTN_PRIMARY, false, has_res, DACT_SEMANTIC_PLAY, d->sem_selected_idx, 0},
            {"Play next", 80.0f, DLG_BTN_SECONDARY, false, has_res, DACT_SEMANTIC_PLAY_NEXT, d->sem_selected_idx, 0},
            {"Add to queue", 102.0f, DLG_BTN_SECONDARY, false, has_res, DACT_SEMANTIC_ENQUEUE, d->sem_selected_idx, 0},
        };
        fb.gap = 6.0f;
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 3U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_CHECKPOINT_RESTORE: {
        bool has_ck = (ipc != NULL && ipc->checkpoint_count > 0U);
        bool has_dest = p6_text_input_text(&d->inputs[1])[0] != '\0';
        bool partial = has_ck && ipc->checkpoints[d->ckpt_selected_idx].partial;
        bool restorable = has_ck && !ipc->checkpoints[d->ckpt_selected_idx].no_listener;
        dlg_footer_item left[2] = {
            {has_dest ? "Restore selected" : "Verify selected", 132.0f, DLG_BTN_PRIMARY, false,
             has_ck && (!has_dest || (restorable && (!partial || d->ckpt_accept_prefix))), DACT_CKPT_RESTORE, d->ckpt_selected_idx, 0},
        };
        size_t lcount = 1U;
        if (has_dest) {
            left[lcount++] = (dlg_footer_item){
                "Verify only", 96.0f, DLG_BTN_SECONDARY, false, has_ck, DACT_CKPT_VERIFY, d->ckpt_selected_idx, 0,
            };
        }
        dlg_footer_emit_left_items(ui, &fb, &elem, left, lcount, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_LIBRARY_UPGRADE:
        if (upgrade_can_close(ipc)) dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_PRIMARY);
        else if (ipc->upgrade.older_library) {
            const float right = fb.right_x;
            dlg_footer_emit_btn_right(ui, &fb, &elem, "Open the older library", 0.0f, DLG_BTN_PRIMARY, true,
                                      DACT_LIBRARY_OPEN_OLDER, 0, 0);
            const float left = fb.right_x + fb.gap;
            const gishur_box ring = {left - 4.0f, fb.y - 4.0f, right - left + 8.0f, fb.h + 8.0f, gishur_attach_idx_invalid(), 0U};
            if (d->upgrade_button_focused) mzt_emit_border(ui, elem++, &ring, 10.0f, 2.0f, pal.blue, 0U);
        }
        break;
    case MZT_DLG_LEGACY_ADOPTION: {
        if (ipc != NULL && ipc->legacy_adoption.loaded && ipc->legacy_adoption.adopted &&
            ipc->legacy_adoption.legacy_bridge) {
            const dlg_footer_item left[] = {
                {"Reconcile", 112.0f, DLG_BTN_PRIMARY, false,
                 !ipc->legacy_adoption.interrupted && ipc->legacy_adoption.reconciliation_idle,
                 DACT_LEGACY_RUN, 0, 0},
            };
            dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        }
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_LINK_ROOTS: {
        const dlg_footer_item left[] = {
            {"Add", 68.0f, DLG_BTN_SECONDARY, d->link_add_open, true, DACT_LINK_ADD_TOGGLE, 0, 0},
        };
        dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, close_reserve);
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }
    case MZT_DLG_PLAYLIST_IMPORT: {
        const mzt_playlist_import_result *res = ipc != NULL ? &ipc->playlist_import : NULL;
        const bool imported = res != NULL && res->has_result && res->ok && !res->dry_run;
        const bool enabled = res == NULL || (!res->pending && !imported);
        int matched = 0;
        int unresolved = 0;
        int total = 0;
        dlg_import_count_entries(res, &matched, &unresolved, &total);
        const char *imp_lbl = total == 1 ? "Import 1 song"
            : total > 1 ? mzt_arena_printf(ui, "Import %d songs", total) : "Import";
        dlg_footer_emit_pair_right(ui, &fb, &elem, imported ? "Close" : "Cancel", DLG_BTN_SECONDARY,
                                   imp_lbl, DLG_BTN_PRIMARY, enabled, DACT_PL_IMPORT_RUN, 0, 0);
        break;
    }
    case MZT_DLG_PLAYLIST_ADD:
    case MZT_DLG_PLAYLIST_ACTION: {
        const bool picker = d->active == MZT_DLG_PLAYLIST_ADD;
        const bool matches = !picker && d->pl_action == MZT_PLAYLIST_DIALOG_MATCHES;
        const bool comment_edit = !picker && d->pl_action == MZT_PLAYLIST_DIALOG_EDIT_COMMENT;
        const bool truncated_comment = comment_edit && d->comment_truncated;
        const char *verb = picker ? (d->pl_edit_match ? "Replace" : "Add")
            : matches ? (ipc != NULL && d->pl_rows > 0 && ipc->portable_matches[d->pl_selection].withdraw
                ? "Withdraw" : "Accept")
            : comment_edit ? "Save"
            : d->pl_action == MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE ? "Import" : "Export";
        const bool busy = ipc != NULL && !picker && ipc->portable_pending;
        const bool show_apply = !(matches && d->pl_rows == 0) && !busy;
        const float right_res = close_reserve + (show_apply ? (dlg_footer_measure_w(ui, verb, 94.0f) + fb.gap) : 0.0f);
        if (truncated_comment) {
            const dlg_footer_item left[] = {
                {"Clear comment", 114.0f, DLG_BTN_DESTRUCTIVE_QUIET, false, true, DACT_PL_CLEAR_COMMENT, 0, 0},
            };
            dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, right_res);
        } else if (picker && d->pl_edit_match) {
            const dlg_footer_item left[] = {
                {"Clear match", 110.0f, DLG_BTN_SECONDARY, false, true, DACT_PL_CLEAR_TRACK, 0, 0},
            };
            dlg_footer_emit_left_items(ui, &fb, &elem, left, 1U, right_res);
        }
        if (show_apply) {
            dlg_footer_emit_pair_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY,
                                       verb, DLG_BTN_PRIMARY, !truncated_comment && (!picker || d->pl_rows > 0),
                                       picker ? DACT_PL_CHOOSE_TRACK : DACT_PL_OPERATION, 0, 0);
        } else {
            dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        }
        break;
    }
    case MZT_DLG_TRACK_PROPERTIES:
    case MZT_DLG_TASTE_PROFILE:
    default:
        dlg_footer_emit_close_right(ui, &fb, &elem, "Close", DLG_BTN_SECONDARY);
        break;
    }

    /* Transient status notice in remaining non-overlapping footer span */
    const char *f_notice = d->notice[0] != '\0' ? d->notice
        : ((ipc != NULL && ipc->dialog_notice_rev != d->open_notice_rev) ? ipc->dialog_notice : "");
    if (d->active == MZT_DLG_PLAYLIST_METADATA || d->active == MZT_DLG_SCROBBLE_CREDS) {
        f_notice = "";
    }
    const bool playlist_dialog = d->active == MZT_DLG_PLAYLIST_ADD || d->active == MZT_DLG_PLAYLIST_ACTION;
    if (playlist_dialog && !d->notice[0] && ipc != NULL) {
        f_notice = ipc->playlist_notice_rev != d->pl_notice_seen ? ipc->playlist_notice
            : ipc->portable_pending && d->active == MZT_DLG_PLAYLIST_ACTION ? "Working..." : "";
    }
    bool f_err = d->notice[0] != '\0' ? d->notice_is_error
        : (ipc != NULL && ipc->dialog_notice_is_error);
    if (playlist_dialog && !d->notice[0] && ipc != NULL) {
        f_err = ipc->playlist_notice_error;
    }
    if (d->active == MZT_DLG_RANKING) {
        if (d->ranking_error[0] != '\0') {
            f_notice = d->ranking_error;
            f_err = true;
        } else if (d->notice[0] != '\0' && d->notice_is_error) {
            f_notice = d->notice;
            f_err = true;
        } else if (d->ranking_save_pending) {
            f_notice = "Saving...";
            f_err = false;
        } else if (d->notice[0] != '\0') {
            f_notice = d->notice;
            f_err = false;
        } else if (d->ranking_draft_dirty) {
            f_notice = dlg_ranking_dir_input_dirty(d)
                ? "Press Enter or leave field to apply directory."
                : "Unsaved changes";
            f_err = false;
        } else if (ipc != NULL && ipc->dialog_notice[0] != '\0' &&
                   ipc->dialog_notice_rev != d->ranking_open_notice_rev) {
            f_notice = ipc->dialog_notice;
            f_err = ipc->dialog_notice_is_error;
        } else {
            f_notice = "";
            f_err = false;
        }
    }
    if (f_notice[0] != '\0' && d->active != MZT_DLG_SOURCE_DIRS && d->active != MZT_DLG_GENRE_CURATION &&
        d->active != MZT_DLG_SEMANTIC_SEARCH && d->active != MZT_DLG_KEYBINDINGS &&
        d->active != MZT_DLG_RATING_REVIEW && d->active != MZT_DLG_DUPLICATE_COPIES) {
        const float n_x = fb.left_x;
        const float n_w = fb.right_x - n_x;
        if (n_w > 72.0f) {
            gishur_box nb = {n_x, fb.y + 4.0f, n_w, 20.0f, gishur_attach_idx_invalid(), 0U};
            mzt_emit_text(ui, ID_DLG_FOOTER, &nb, mzt_arena_ellipsize(ui, f_notice, n_w, STYLE_CAPTION),
                          STYLE_CAPTION, f_err ? pal.err_ink : pal.secondary_ink, false, false, fb.clip);
        }
    }

    /* Disk read-ahead [i] tooltip (rendered above card on clip 0U when hovered or toggled) */
    if (d->active == MZT_DLG_PLAYBACK_PROFILE && !d->combo.open &&
        d->pb_info_btn_rect.width > 1.0f && d->pb_info_btn_rect.height > 1.0f &&
        (d->pb_info_tooltip_open || mzt_point_in_box(ui->mouse_x, ui->mouse_y, &d->pb_info_btn_rect))) {
        float tw = vw > 326.0f ? 310.0f : fmaxf(180.0f, vw - 16.0f);
        float th_tip = 48.0f;
        float tx = d->pb_info_btn_rect.x - 10.0f;
        float ty = d->pb_info_btn_rect.y - th_tip - 6.0f;
        if (tx + tw > vw - 8.0f) {
            tx = vw - tw - 8.0f;
        }
        if (tx < 8.0f) {
            tx = 8.0f;
        }
        if (ty < 8.0f) {
            ty = d->pb_info_btn_rect.y + d->pb_info_btn_rect.height + 6.0f;
        }
        if (ty + th_tip > vh - 8.0f) {
            ty = fmaxf(8.0f, vh - th_tip - 8.0f);
        }
        gishur_box tip = {tx, ty, tw, th_tip, gishur_attach_idx_invalid(), 0U};
        mzt_emit_shadow(ui, ID_DLG_TOOLTIP, &tip, 7.0f, 12.0f, 3.0f, th->shadow_soft, 0U);
        mzt_emit_fill(ui, ID_DLG_TOOLTIP, &tip, 7.0f, th->popup_bg, 0U);
        mzt_emit_border(ui, ID_DLG_TOOLTIP, &tip, 7.0f, 1.0f, pal.line, 0U);
        float uh = 0.0f;
        dlg_emit_wrapped_2lines(
            ui, ID_DLG_TOOLTIP, tx + 10.0f, ty + 7.0f, tw - 20.0f,
            "Pre-warms local audio files into the OS page cache to prevent dropouts on spinning disks or NAS shares.",
            STYLE_CAPTION, pal.ink, 16.0f, 0U, &uh);
    }

    /* Top-most floating dropdown/combo popover (always rendered LAST on clip 0U) */
    dlg_emit_combo_popup(ui, vw, vh);
}

/* ==================== Combo Popover Population ==================== */

static void dlg_open_combo(mzt_ui *ui, const mzt_dlg_hit *h, const mzt_ipc_state *st) {
    mzt_dialog_state *d = &ui->dlg;
    if (d->combo.open && d->combo.combo_id == h->index) {
        mzt_smooth_cancel(&d->combo.smooth);
        d->combo.open = false;
        return;
    }
    mzt_smooth_cancel(&d->smooth);
    mzt_smooth_cancel(&d->combo.smooth);
    d->combo = (mzt_dlg_combo_popup){.smooth = d->combo.smooth};
    d->combo.combo_id = h->index;
    d->combo.action_id = h->action_id;
    d->combo.action_aux = h->aux;
    d->combo.anchor = h->rect;
    d->combo.hover_idx = -1;
    d->combo.selected_idx = 0;
    d->combo.needs_initial_scroll = true;

    switch (h->index) {
    case DCOMBO_PB_TRANSPORT:
        d->combo.count = 4;
        for (int i = 0; i < 4; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), SHARED_SINK_LABELS[i]);
            d->combo.values[i] = i;
        }
        d->combo.selected_idx = d->audio_shared_sink_idx % 4;
        break;
    case DCOMBO_PB_OUTPUT: {
        const mzt_audio_profile *ap = st != NULL ? &st->audio_profile : NULL;
        int n = 0;
        bool matched = false;
        d->audio_combo_count = 0;
        if (ap != NULL) {
            for (size_t i = 0U; i < ap->device_count && n < MZT_DLG_COMBO_MAX; ++i) {
                if (ap->devices[i].is_direct) {
                    continue;
                }
                bool is_sys = ap->devices[i].is_default || strcmp(ap->devices[i].id, "default") == 0;
                cat_copy(d->combo.labels[n], sizeof(d->combo.labels[n]), is_sys ? "System managed" : ap->devices[i].name);
                d->combo.values[n] = (int)i;
                d->audio_combo_indices[d->audio_combo_count] = (int)i;
                cat_copy(d->audio_combo_ids[d->audio_combo_count],
                         sizeof(d->audio_combo_ids[0]), ap->devices[i].id);
                cat_copy(d->audio_combo_paths[d->audio_combo_count],
                         sizeof(d->audio_combo_paths[0]), ap->devices[i].hw_path);
                d->audio_combo_count++;
                bool sel = is_sys ? (d->audio_shared_endpoint[0] == '\0' || strcmp(d->audio_shared_endpoint, "default") == 0)
                                  : (strcmp(d->audio_shared_endpoint, ap->devices[i].id) == 0);
                if (sel) {
                    d->combo.selected_idx = n;
                    matched = true;
                }
                n++;
            }
        }
        if (d->audio_shared_endpoint[0] != '\0' && strcmp(d->audio_shared_endpoint, "default") != 0 &&
            !matched && n < MZT_DLG_COMBO_MAX) {
            (void)snprintf(d->combo.labels[n], sizeof(d->combo.labels[n]), "%s (unavailable)",
                           dlg_audio_missing_shared_name(d, ap));
            d->combo.values[n] = -2;
            d->combo.selected_idx = n;
            n++;
        }
        if (n == 0) {
            cat_copy(d->combo.labels[0], sizeof(d->combo.labels[0]), "System managed");
            d->combo.values[0] = -1;
            n = 1;
        }
        d->combo.count = n;
        break;
    }
    case DCOMBO_PB_DEVICE: {
        const mzt_audio_profile *ap = st != NULL ? &st->audio_profile : NULL;
        int n = 0;
        bool matched = false;
        d->audio_combo_count = 0;
        if (ap != NULL) {
            for (size_t i = 0U; i < ap->device_count && n < MZT_DLG_COMBO_MAX; ++i) {
                if (!ap->devices[i].is_direct) {
                    continue;
                }
                const char *name = ap->devices[i].name[0] != '\0' ? ap->devices[i].name : ap->devices[i].id;
                const char *suffix = ap->devices[i].held_by_pipewire ? " [PipeWire]" : "";
                if (ap->devices[i].hw_path[0] != '\0') {
                    (void)snprintf(d->combo.labels[n], sizeof(d->combo.labels[n]), "%s (%s)%s",
                                   name, ap->devices[i].hw_path, suffix);
                } else {
                    (void)snprintf(d->combo.labels[n], sizeof(d->combo.labels[n]), "%s%s", name, suffix);
                }
                d->combo.values[n] = (int)i;
                d->audio_combo_indices[d->audio_combo_count] = (int)i;
                cat_copy(d->audio_combo_ids[d->audio_combo_count],
                         sizeof(d->audio_combo_ids[0]), ap->devices[i].id);
                cat_copy(d->audio_combo_paths[d->audio_combo_count],
                         sizeof(d->audio_combo_paths[0]), ap->devices[i].hw_path);
                d->audio_combo_count++;
                if (dlg_audio_device_matches(d->audio_direct_device, &ap->devices[i])) {
                    d->combo.selected_idx = n;
                    matched = true;
                }
                n++;
            }
        }
        if (d->audio_direct_device[0] != '\0' && !matched && n < MZT_DLG_COMBO_MAX) {
            (void)snprintf(d->combo.labels[n], sizeof(d->combo.labels[n]), "%s (unavailable)",
                           dlg_audio_missing_direct_name(d, ap));
            d->combo.values[n] = -2;
            d->combo.selected_idx = n;
            n++;
        }
        d->combo.count = n;
        break;
    }
    case DCOMBO_STOP_COND:
        d->combo.count = 0;
        for (int i = st && st->stop_after_active ? 0 : 1; i < 6; ++i) {
            const int row = d->combo.count++;
            cat_copy(d->combo.labels[row], sizeof(d->combo.labels[row]), STOP_COND_LABELS[i]);
            d->combo.values[row] = i;
            if (i == d->stop_after_mode_idx) d->combo.selected_idx = row;
        }
        break;
    case DCOMBO_COL_DROP: {
        mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, d->col_table_view);
        d->combo.count = 3;
        for (int i = 0; i < 3; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), COL_DROP_LABELS[i]);
            d->combo.values[i] = i;
        }
        if (h->aux >= 0 && h->aux < tbl->count) {
            d->combo.selected_idx = (int)tbl->cols[h->aux].priority % 3;
        }
        break;
    }
    case DCOMBO_SCROB_STORAGE:
        d->combo.count = 3;
        for (int i = 0; i < 3; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), SCROB_STORAGE_LABELS[i]);
            d->combo.values[i] = i;
        }
        d->combo.selected_idx = scrob_storage(d, st);
        break;
    case DCOMBO_SCROB_KIND:
        d->combo.count = 4;
        for (int i = 0; i < 4; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), SCROB_KIND_LABELS[i]);
            d->combo.values[i] = i;
        }
        d->combo.selected_idx = d->scrob_kind_idx;
        break;
    case DCOMBO_PL_SUBTITLE:
        d->combo.count = MZT_PL_SUBTITLE_COUNT;
        for (int i = 0; i < d->combo.count; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), PL_SUBTITLE_LABELS[i]);
            d->combo.values[i] = i;
        }
        d->combo.selected_idx = (int)ui->layout.playlist_subtitle;
        break;
    case DCOMBO_TI_ALIGN:
        d->combo.count = 3;
        for (int i = 0; i < 3; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), TI_ALIGN_LABELS[i]);
            d->combo.values[i] = i;
            if (strcasecmp(d->ti_align_draft, TI_ALIGN_KEYS[i]) == 0) d->combo.selected_idx = i;
        }
        break;
    case DCOMBO_TI_VERT:
        d->combo.count = 3;
        for (int i = 0; i < 3; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), TI_VERT_LABELS[i]);
            d->combo.values[i] = i;
        }
        d->combo.selected_idx = d->ti_vert_idx % 3;
        break;
    case DCOMBO_TI_OVERFLOW:
        d->combo.count = 2;
        for (int i = 0; i < 2; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), TI_OVERFLOW_LABELS[i]);
            d->combo.values[i] = i;
        }
        d->combo.selected_idx = d->ti_overflow_scroll_draft ? 1 : 0;
        break;
    case DCOMBO_TASTE_SEED:
        if (st != NULL) {
            const mzt_taste_profile *tp = &st->taste_profile;
            for (size_t i = 0; i < tp->seed_count && i < MZT_DLG_COMBO_MAX; ++i) {
                snprintf(d->combo.labels[i], sizeof(d->combo.labels[i]), "%.*s%s",
                         (int)sizeof(d->combo.labels[i]) - 10, tp->seeds[i],
                         strcmp(tp->active_seed, tp->seeds[i]) == 0 ? " (active)" : "");
                d->combo.values[i] = (int)i;
                d->combo.count++;
            }
        }
        break;
    case DCOMBO_RANK_KIND:
        d->combo.count = (int)(sizeof(RANK_KINDS) / sizeof(RANK_KINDS[0]));
        d->combo.selected_idx = d->rank_add_kind;
        for (int i = 0; i < d->combo.count; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), RANK_KINDS[i].label);
            d->combo.values[i] = i;
        }
        break;
    case DCOMBO_ANALYSIS_POWER:
        d->combo.count = 3;
        d->combo.selected_idx = d->analysis_power;
        for (int i = 0; i < d->combo.count; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), ANALYSIS_POWERS[i]);
            d->combo.values[i] = i;
        }
        break;
    case DCOMBO_RADIO_PROFILE:
        if (st != NULL) {
            int n = 0;
            for (size_t i = 0U; i < st->radio_cfg.profile_count && n < 32; ++i) {
                cat_copy(d->combo.labels[n], sizeof(d->combo.labels[n]), st->radio_cfg.profiles[i].name);
                d->combo.values[n] = (int)i;
                if (st->radio_cfg.profiles[i].active ||
                    strcmp(st->radio_cfg.active_profile, st->radio_cfg.profiles[i].name) == 0) {
                    d->combo.selected_idx = n;
                }
                n++;
            }
            d->combo.count = n;
        }
        break;
    case DCOMBO_RADIO_ANCHOR:
        d->combo.count = ANCHOR_COUNT;
        for (int i = 0; i < ANCHOR_COUNT; ++i) {
            cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), ANCHOR_LABELS[i]);
            d->combo.values[i] = i;
        }
        d->combo.selected_idx = d->radio_anchor_idx;
        break;
    case DCOMBO_CKPT_POINT:
        if (st != NULL) {
            int n = 0;
            for (size_t i = 0U; i < st->checkpoint_count && n < MZT_DLG_COMBO_MAX; ++i) {
                const mzt_checkpoint_entry *ce = &st->checkpoints[i];
                cat_copy(d->combo.labels[n], sizeof(d->combo.labels[n]),
                         ce->label[0] ? ce->label : ce->timestamp[0] ? ce->timestamp : ce->id);
                d->combo.values[n] = (int)i;
                n++;
            }
            d->combo.count = n;
            d->combo.selected_idx = (d->ckpt_selected_idx >= 0 && d->ckpt_selected_idx < n) ? d->ckpt_selected_idx : 0;
        }
        break;
    case DCOMBO_KB_PROFILE:
        if (h->aux >= 0 && h->aux < MZT_KB_SCOPE_COUNT) {
            const char *pnames[8], *plabels[8];
            int pcnt = mzt_kb_scope_profiles((mzt_kb_scope)h->aux, pnames, plabels, 8);
            d->combo.count = pcnt;
            for (int p = 0; p < pcnt; ++p) {
                cat_copy(d->combo.labels[p], sizeof(d->combo.labels[p]), plabels[p]);
                d->combo.values[p] = p;
                if (strcmp(ui->kb.scopes[h->aux].profile, pnames[p]) == 0) d->combo.selected_idx = p;
            }
        }
        break;
    default:
        if (h->index >= DCOMBO_TI_META_WHEN_BASE && h->index < DCOMBO_TI_META_WHEN_BASE + MZT_TI_META_COUNT) {
            int mi = h->index - DCOMBO_TI_META_WHEN_BASE;
            d->combo.count = 3;
            for (int i = 0; i < 3; ++i) {
                cat_copy(d->combo.labels[i], sizeof(d->combo.labels[i]), TI_WHEN_LABELS[i]);
                d->combo.values[i] = i;
            }
            d->combo.selected_idx = d->ti_meta_when[mi] % 3;
        }
        break;
    }

    d->combo.hover_idx = d->combo.selected_idx;
    d->combo.open = (d->combo.count > 0);
}

/* ==================== Dialog Action Dispatch & Input Handling ==================== */

static bool dlg_open_scrobble_vault(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, bool create) {
    mzt_dialog_state *d = &ui->dlg;
    p6_password_field *pw = &d->scrob_vault_pass_pw;
    if (pw->byte_len == 0U) {
        cat_copy(d->notice, sizeof(d->notice), "Enter a vault passphrase first.");
        d->notice_is_error = true;
        dlg_focus_input(ui, SCROB_VAULT_PASS, win);
        return true;
    }
    char pass[sizeof(d->scrob_vault_pass_buf) + 1U];
    memcpy(pass, pw->backing_buf, pw->byte_len);
    pass[pw->byte_len] = '\0';
    (void)mzt_ipc_ext_vault_open(ipc, create, pass);
    p6_secure_zero(pass, sizeof(pass));
    p6_password_clear(pw);
    return true;
}

static void dlg_submit_scrobble_creds(mzt_ui *ui, bool allow_unencrypted, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    if (d->workflow_serial != 0U) return;
    bool lastfm = dlg_scrobble_is_lastfm(d);
    /* An empty address means the service's own. Show what is sent. */
    if (!lastfm && !d->scrob_edit_mode && p6_text_input_text(&d->inputs[1])[0] == '\0') {
        (void)p6_text_input_set_text(&d->inputs[1], SCROB_KIND_DEFAULTS[d->scrob_kind_idx]);
    }
    const char *name = p6_text_input_text(&d->inputs[0]);
    const char *field = p6_text_input_text(&d->inputs[1]);
    const char *user = p6_text_input_text(&d->inputs[2]);
    /* What is sent has to be remembered whole, because consent and later edits compare with it. */
    const bool long_address = !lastfm && strlen(field) >= sizeof(d->scrob_sent_endpoint);
    if (long_address || strlen(user) >= sizeof(d->scrob_sent_user)) {
        snprintf(d->notice, sizeof(d->notice), "The %s is too long. Use at most %zu characters.",
                 long_address ? "address" : "username",
                 (long_address ? sizeof(d->scrob_sent_endpoint) : sizeof(d->scrob_sent_user)) - 1U);
        d->notice_is_error = true;
        return;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    const int storage = scrob_storage(d, st);
    const mzt_scrobbler_dest *saved = scrob_saved(d, st);
    if (!lastfm && d->scrob_token_pw.byte_len == 0U && saved != NULL && saved->token_set &&
        scrob_storage_index(saved->storage_backend) >= 0 &&
        strcmp(saved->storage_backend, SCROB_BACKENDS[storage]) != 0) {
        cat_copy(d->notice, sizeof(d->notice), "To change the storage, enter a new token or choose Move to vault.");
        d->notice_is_error = true;
        return;
    }
    p6_password_field *pw = lastfm ? &d->scrob_api_secret_pw : &d->scrob_token_pw;
    char secret[sizeof(d->scrob_token_buf) + 1U];
    memcpy(secret, pw->backing_buf, pw->byte_len);
    secret[pw->byte_len] = '\0';

    bool ok = false;
    if (lastfm) {
        ok = mzt_ipc_scrobbler_save(ipc, &(mzt_scrobbler_save){
            .id = d->scrob_edit_mode ? d->scrob_edit_id : "lastfm",
            .username = user,
            .api_key = field[0] ? field : NULL,
            .api_secret = secret[0] ? secret : NULL,
        });
    } else if (d->scrob_edit_mode) {
        /* An inline URL edit can still be awaiting its reply when this dialog opens. */
        ok = mzt_ipc_scrobbler_save(ipc, &(mzt_scrobbler_save){
            .id = d->scrob_edit_id,
            .username = !d->scrob_original_known || strcmp(user, d->scrob_original_user) ? user : NULL,
            .endpoint = field[0] && (!d->scrob_original_known || strcmp(field, d->scrob_original_endpoint)) ? field : NULL,
            .token = secret[0] ? secret : NULL,
            .backend = SCROB_BACKENDS[storage],
            .allow_unencrypted = allow_unencrypted,
        });
    } else {
        int kind = d->scrob_kind_idx;
        ok = mzt_ipc_scrobbler_save(ipc, &(mzt_scrobbler_save){
            .kind = SCROB_KINDS[kind],
            .name = name[0] ? name : SCROB_KIND_LABELS[kind],
            .endpoint = field,
            .username = user,
            .token = secret,
            .backend = SCROB_BACKENDS[storage],
            .allow_unencrypted = allow_unencrypted,
        });
    }
    p6_secure_zero(secret, sizeof(secret));
    if (ok && st->conn == MZT_CONN_CONNECTED) {
        scrob_wait(d, st, MZT_SCROB_REQUEST_SAVE);
        cat_copy(d->notice, sizeof(d->notice), "Saving...");
        d->notice_is_error = false;
    } else if (ok) {
        mzt_ui_set_notice(ui, lastfm || d->scrob_edit_mode ? "Scrobbler credentials submitted" : "Scrobbler destination submitted");
        mzt_dialogs_close(ui, win);
    } else {
        cat_copy(d->notice, sizeof(d->notice), "Failed to submit scrobbler settings.");
        d->notice_is_error = true;
    }
}

static size_t dlg_rank_trim_copy(const char *src, char *dst, size_t cap) {
    if (dst == NULL || cap == 0U) {
        return 0U;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return 0U;
    }
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') {
        src++;
    }
    size_t len = strlen(src);
    while (len > 0U &&
           (src[len - 1U] == ' ' || src[len - 1U] == '\t' || src[len - 1U] == '\r' || src[len - 1U] == '\n')) {
        len--;
    }
    if (len >= cap) {
        len = cap - 1U;
    }
    if (len > 0U) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
    return len;
}

static bool dlg_ranking_is_blank(const char *s) {
    if (s == NULL) {
        return true;
    }
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    return *s == '\0';
}

static bool dlg_ranking_validate_draft(const mzt_search_ranking *cfg, const char **out_error) {
    for (size_t i = 0U; i < cfg->rule_count; ++i) {
        const mzt_rank_rule *rule = &cfg->rules[i];
        if (strcmp(rule->kind, "preferredDirectory") == 0 && dlg_ranking_is_blank(rule->param)) {
            if (out_error != NULL) {
                *out_error = "Enter a directory path for Preferred directory.";
            }
            return false;
        }
    }
    for (size_t i = 0U; i < cfg->exclude_count; ++i) {
        if (dlg_ranking_is_blank(cfg->excludes[i].glob)) {
            if (out_error != NULL) {
                *out_error = "Exclusion glob pattern cannot be empty.";
            }
            return false;
        }
    }
    if (out_error != NULL) {
        *out_error = NULL;
    }
    return true;
}

static bool dlg_ranking_equal(const mzt_search_ranking *a, const mzt_search_ranking *b) {
    if (a->rule_count != b->rule_count || a->exclude_count != b->exclude_count) {
        return false;
    }
    for (size_t i = 0U; i < a->rule_count; ++i) {
        const mzt_rank_rule *ra = &a->rules[i];
        const mzt_rank_rule *rb = &b->rules[i];
        if (ra->enabled != rb->enabled || ra->descending != rb->descending ||
            strcmp(ra->kind, rb->kind) != 0 || strcmp(ra->field, rb->field) != 0 ||
            strcmp(ra->param, rb->param) != 0) {
            return false;
        }
    }
    for (size_t i = 0U; i < a->exclude_count; ++i) {
        const mzt_rank_exclude *ea = &a->excludes[i];
        const mzt_rank_exclude *eb = &b->excludes[i];
        if (ea->any_field != eb->any_field || strcmp(ea->glob, eb->glob) != 0) {
            return false;
        }
    }
    return true;
}

static bool dlg_ranking_dir_input_dirty(const mzt_dialog_state *d) {
    if (d->rank_selected_idx < 0 || (size_t)d->rank_selected_idx >= d->ranking_draft.rule_count) {
        return false;
    }
    const mzt_rank_rule *rule = &d->ranking_draft.rules[d->rank_selected_idx];
    if (strcmp(rule->kind, "preferredDirectory") != 0) {
        return false;
    }
    char trimmed[PATH_MAX];
    (void)dlg_rank_trim_copy(p6_text_input_text(&d->inputs[0]), trimmed, sizeof(trimmed));
    return strcmp(rule->param, trimmed) != 0;
}

static void dlg_ranking_keep_or_clear_selection(mzt_dialog_state *d) {
    if (d->rank_selected_idx < 0) {
        return;
    }
    if ((size_t)d->rank_selected_idx >= d->ranking_draft.rule_count ||
        strcmp(d->ranking_draft.rules[d->rank_selected_idx].kind, "preferredDirectory") != 0) {
        d->rank_selected_idx = -1;
        d->rank_edit_orig[0] = '\0';
        p6_text_input_set_focused(&d->inputs[0], false, 0ULL);
        return;
    }
    if (!d->inputs[0].focused) {
        const char *param = d->ranking_draft.rules[d->rank_selected_idx].param;
        cat_copy(d->rank_edit_orig, sizeof(d->rank_edit_orig), param);
        (void)p6_text_input_set_text(&d->inputs[0], param);
    }
}

static void dlg_ranking_flush_save(mzt_dialog_state *d, mzt_ipc *ipc, bool force_retry) {
    if (!d->ranking_draft_loaded) {
        return;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;

    const char *val_err = NULL;
    if (!dlg_ranking_validate_draft(&d->ranking_draft, &val_err)) {
        d->ranking_draft_dirty = true;
        cat_copy(d->ranking_error, sizeof(d->ranking_error), val_err);
        cat_copy(d->notice, sizeof(d->notice), val_err);
        d->notice_is_error = true;
        return;
    }

    if (d->ranking_save_pending || (st != NULL && st->ranking_saving)) {
        d->ranking_save_pending = true;
        d->ranking_draft_dirty = true;
        d->ranking_save_failed = false;
        d->ranking_error[0] = '\0';
        return;
    }

    if (!force_retry && st != NULL && st->ranking_loaded &&
        dlg_ranking_equal(&d->ranking_draft, &st->ranking)) {
        d->ranking_draft_dirty = dlg_ranking_dir_input_dirty(d);
        d->ranking_save_failed = false;
        d->ranking_sent_gen = d->ranking_draft_gen;
        d->ranking_draft_rev = st->ranking_rev;
        d->ranking_error[0] = '\0';
        d->notice[0] = '\0';
        d->notice_is_error = false;
        return;
    }

    const uint64_t prev_search_rev = st != NULL ? st->search_ranking_rev : 0U;
    const uint64_t prev_notice_rev = st != NULL ? st->dialog_notice_rev : 0U;
    if (ipc == NULL || !mzt_ipc_ranking_config_set(ipc, &d->ranking_draft)) {
        d->ranking_save_failed = true;
        d->ranking_draft_dirty = true;
        cat_copy(d->ranking_error, sizeof(d->ranking_error), "Could not save search ranking.");
        cat_copy(d->notice, sizeof(d->notice), d->ranking_error);
        d->notice_is_error = true;
        return;
    }

    d->ranking_sent_gen = d->ranking_draft_gen;
    d->ranking_save_failed = false;
    d->ranking_error[0] = '\0';
    d->notice[0] = '\0';
    d->notice_is_error = false;

    if (st != NULL && st->ranking_saving) {
        d->ranking_save_pending = true;
        d->ranking_sent_search_rev = prev_search_rev;
        d->ranking_sent_notice_rev = prev_notice_rev;
        d->ranking_draft_dirty = true;
    } else {
        d->ranking_save_pending = false;
        if (st != NULL) {
            d->ranking_draft_rev = st->ranking_rev;
        }
        d->ranking_draft_dirty = dlg_ranking_dir_input_dirty(d);
        cat_copy(d->notice, sizeof(d->notice), "Ranking settings saved.");
        d->notice_is_error = false;
    }
}

static bool dlg_ranking_sync_from_ipc(mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (d == NULL || st == NULL || d->active != MZT_DLG_RANKING) {
        return false;
    }
    bool changed = false;
    mzt_ipc *wipc = (d->workflow_ipc != NULL && mzt_ipc_get_state(d->workflow_ipc) == st)
        ? d->workflow_ipc : NULL;

    if (d->ranking_save_pending && !st->ranking_saving) {
        d->ranking_save_pending = false;
        changed = true;
        const bool error_reply =
            st->dialog_notice_rev != d->ranking_sent_notice_rev && st->dialog_notice_is_error;
        const bool ok_reply =
            !error_reply && st->search_ranking_rev != d->ranking_sent_search_rev;

        if (ok_reply) {
            d->ranking_save_failed = false;
            d->ranking_error[0] = '\0';
            if (d->ranking_draft_gen != d->ranking_sent_gen) {
                if (st->ranking_loaded && dlg_ranking_equal(&d->ranking_draft, &st->ranking)) {
                    d->ranking_sent_gen = d->ranking_draft_gen;
                    d->ranking_draft_rev = st->ranking_rev;
                    d->ranking_draft_dirty = dlg_ranking_dir_input_dirty(d);
                } else {
                    dlg_ranking_flush_save(d, wipc, false);
                }
            } else {
                d->ranking_draft_dirty = dlg_ranking_dir_input_dirty(d);
                if (st->ranking_loaded && (!d->ranking_draft_loaded || st->ranking_rev != d->ranking_draft_rev)) {
                    if ((!d->ranking_draft_loaded || !dlg_ranking_equal(&d->ranking_draft, &st->ranking)) &&
                        mzt_search_ranking_copy(&d->ranking_draft, &st->ranking)) {
                        d->ranking_draft_loaded = true;
                        dlg_ranking_keep_or_clear_selection(d);
                    }
                    d->ranking_draft_rev = st->ranking_rev;
                }
            }
        } else {
            const char *err = (error_reply && st->dialog_notice[0] != '\0')
                ? st->dialog_notice : "Could not save search ranking.";
            if (d->ranking_draft_gen != d->ranking_sent_gen &&
                dlg_ranking_validate_draft(&d->ranking_draft, NULL)) {
                dlg_ranking_flush_save(d, wipc, true);
            } else {
                d->ranking_save_failed = true;
                d->ranking_draft_dirty = true;
                cat_copy(d->ranking_error, sizeof(d->ranking_error), err);
                cat_copy(d->notice, sizeof(d->notice), err);
                d->notice_is_error = true;
            }
        }
    }

    if (st->ranking_loaded && !d->ranking_save_pending && !d->ranking_save_failed &&
        !d->ranking_draft_dirty && !dlg_ranking_dir_input_dirty(d) &&
        (!d->ranking_draft_loaded || st->ranking_rev != d->ranking_draft_rev)) {
        if (mzt_search_ranking_copy(&d->ranking_draft, &st->ranking)) {
            d->ranking_draft_loaded = true;
            d->ranking_draft_rev = st->ranking_rev;
            dlg_ranking_keep_or_clear_selection(d);
            changed = true;
        }
    }

    return changed;
}

static bool dlg_ranking_apply_dir_input(mzt_dialog_state *d) {
    mzt_search_ranking *cfg = &d->ranking_draft;
    if (d->rank_selected_idx < 0 || (size_t)d->rank_selected_idx >= cfg->rule_count) {
        return false;
    }
    mzt_rank_rule *rule = &cfg->rules[d->rank_selected_idx];
    if (strcmp(rule->kind, "preferredDirectory") != 0 || d->inputs[0].preedit_len > 0U) {
        return false;
    }
    char trimmed[PATH_MAX];
    (void)dlg_rank_trim_copy(p6_text_input_text(&d->inputs[0]), trimmed, sizeof(trimmed));
    if (strcmp(p6_text_input_text(&d->inputs[0]), trimmed) != 0) {
        (void)p6_text_input_set_text(&d->inputs[0], trimmed);
    }
    if (strcmp(rule->param, trimmed) == 0) {
        return false;
    }
    cat_copy(rule->param, sizeof(rule->param), trimmed);
    d->ranking_draft_gen++;
    return true;
}

static void dlg_ranking_commit_dir_edit(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, bool collapse_if_valid) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_search_ranking *cfg = &d->ranking_draft;
    if (!d->ranking_draft_loaded) {
        return;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (st != NULL) {
        (void)dlg_ranking_sync_from_ipc(d, st);
    }
    bool changed = dlg_ranking_apply_dir_input(d);
    p6_text_input_set_focused(&d->inputs[0], false, 0ULL);
    if (win != NULL) {
        mzt_sync_text_input_mode(ui, win);
    }
    if (d->rank_selected_idx >= 0 && (size_t)d->rank_selected_idx < cfg->rule_count) {
        const mzt_rank_rule *rule = &cfg->rules[d->rank_selected_idx];
        if (strcmp(rule->kind, "preferredDirectory") == 0 && rule->param[0] != '\0') {
            cat_copy(d->rank_edit_orig, sizeof(d->rank_edit_orig), rule->param);
            if (collapse_if_valid) {
                d->rank_selected_idx = -1;
                d->rank_edit_orig[0] = '\0';
            }
        }
    }
    if (changed || !dlg_ranking_validate_draft(cfg, NULL)) {
        dlg_ranking_flush_save(d, ipc, false);
    } else if (!d->ranking_save_pending && !d->ranking_save_failed &&
               st != NULL && st->ranking_loaded && dlg_ranking_equal(cfg, &st->ranking)) {
        d->ranking_draft_dirty = false;
        d->ranking_error[0] = '\0';
    }
}

static void dlg_ranking_revert_dir_edit(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_search_ranking *cfg = &d->ranking_draft;
    if (d->rank_selected_idx >= 0 && (size_t)d->rank_selected_idx < cfg->rule_count) {
        mzt_rank_rule *rule = &cfg->rules[d->rank_selected_idx];
        if (strcmp(rule->kind, "preferredDirectory") == 0) {
            if (strcmp(rule->param, d->rank_edit_orig) != 0) {
                cat_copy(rule->param, sizeof(rule->param), d->rank_edit_orig);
                d->ranking_draft_gen++;
            }
            (void)p6_text_input_set_text(&d->inputs[0], rule->param);
            if (rule->param[0] != '\0') {
                d->rank_selected_idx = -1;
                d->rank_edit_orig[0] = '\0';
            }
        }
    }
    p6_text_input_set_focused(&d->inputs[0], false, 0ULL);
    mzt_sync_text_input_mode(ui, win);

    if (dlg_ranking_validate_draft(cfg, NULL)) {
        if (!d->ranking_save_failed) {
            d->ranking_error[0] = '\0';
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        if (!d->ranking_save_pending && !d->ranking_save_failed && st != NULL && st->ranking_loaded) {
            if (dlg_ranking_equal(cfg, &st->ranking)) {
                d->ranking_draft_dirty = false;
            } else {
                dlg_ranking_flush_save(d, ipc, false);
            }
        }
    }
}

static void dlg_ranking_on_input_changed(mzt_dialog_state *d, int slot) {
    if (slot == 0) {
        const mzt_ipc_state *st = d->workflow_ipc != NULL ? mzt_ipc_get_state(d->workflow_ipc) : NULL;
        bool differs = st != NULL && st->ranking_loaded && !dlg_ranking_equal(&d->ranking_draft, &st->ranking);
        d->ranking_draft_dirty = d->ranking_save_pending || d->ranking_save_failed ||
                                 differs || dlg_ranking_dir_input_dirty(d) ||
                                 !dlg_ranking_validate_draft(&d->ranking_draft, NULL);
        if (d->notice_is_error && d->ranking_error[0] == '\0') {
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
    } else if (slot == 1 && d->notice_is_error && d->ranking_error[0] == '\0') {
        d->notice[0] = '\0';
        d->notice_is_error = false;
    }
}

static bool dlg_ranking_add_rule(mzt_ui *ui, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_search_ranking *cfg = &d->ranking_draft;
    mzt_rank_rule *next = realloc(cfg->rules, (cfg->rule_count + 1U) * sizeof(*next));
    if (next == NULL) {
        return false;
    }
    cfg->rules = next;
    mzt_rank_rule *rule = &next[cfg->rule_count++];
    *rule = (mzt_rank_rule){.field = "albumArtist", .enabled = true};
    cat_copy(rule->kind, sizeof(rule->kind), RANK_KINDS[d->rank_add_kind].key);
    rule->descending = strcmp(rule->kind, "libraryOrder") != 0;
    if (strcmp(rule->kind, "preferredDirectory") == 0) {
        d->ranking_draft_gen++;
        d->rank_selected_idx = (int)cfg->rule_count - 1;
        d->rank_edit_orig[0] = '\0';
        p6_text_input_reset(&d->inputs[0]);
        dlg_focus_input(ui, 0, win);
        d->ranking_draft_dirty = true;
        if (!d->ranking_save_pending && d->ranking_error[0] == '\0') {
            cat_copy(d->notice, sizeof(d->notice), "Enter a directory path for Preferred directory.");
            d->notice_is_error = false;
        }
        return false;
    }
    return true;
}

static bool dlg_ranking_add_exclude(mzt_dialog_state *d, mzt_ipc *ipc, bool dir_changed) {
    mzt_search_ranking *cfg = &d->ranking_draft;
    char glob[PATH_MAX];
    if (dlg_rank_trim_copy(p6_text_input_text(&d->inputs[1]), glob, sizeof(glob)) == 0U) {
        if (dir_changed) {
            dlg_ranking_flush_save(d, ipc, false);
        }
        cat_copy(d->notice, sizeof(d->notice), "Enter a glob pattern to exclude.");
        d->notice_is_error = true;
        return false;
    }
    mzt_rank_exclude *next = realloc(cfg->excludes, (cfg->exclude_count + 1U) * sizeof(*next));
    if (next == NULL) {
        return false;
    }
    cfg->excludes = next;
    mzt_rank_exclude *ex = &next[cfg->exclude_count++];
    *ex = (mzt_rank_exclude){.any_field = d->rank_exclude_any};
    cat_copy(ex->glob, sizeof(ex->glob), glob);
    (void)p6_text_input_clear(&d->inputs[1]);
    return true;
}

static bool dlg_ranking_apply_mutation(mzt_ui *ui, const mzt_dlg_hit *h, mzt_ipc *ipc,
                                       SDL_Window *win, bool dir_changed) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_search_ranking *cfg = &d->ranking_draft;
    size_t index = (size_t)h->index;

    switch (h->action_id) {
    case DACT_RANK_TOGGLE:
        if (index >= cfg->rule_count) {
            return false;
        }
        cfg->rules[index].enabled = !cfg->rules[index].enabled;
        return true;
    case DACT_RANK_MOVE: {
        int dest = h->index + h->aux;
        if (index >= cfg->rule_count || dest < 0 || (size_t)dest >= cfg->rule_count) {
            return false;
        }
        mzt_rank_rule swap = cfg->rules[index];
        cfg->rules[index] = cfg->rules[dest];
        cfg->rules[dest] = swap;
        if (d->rank_selected_idx == h->index) {
            d->rank_selected_idx = dest;
        } else if (d->rank_selected_idx == dest) {
            d->rank_selected_idx = h->index;
        }
        return true;
    }
    case DACT_RANK_REMOVE:
        if (index >= cfg->rule_count) {
            return false;
        }
        memmove(cfg->rules + index, cfg->rules + index + 1U,
                (cfg->rule_count - index - 1U) * sizeof(*cfg->rules));
        cfg->rule_count--;
        if (d->rank_selected_idx == h->index) {
            d->rank_selected_idx = -1;
            d->rank_edit_orig[0] = '\0';
            p6_text_input_set_focused(&d->inputs[0], false, 0ULL);
            mzt_sync_text_input_mode(ui, win);
        } else if (d->rank_selected_idx > h->index) {
            d->rank_selected_idx--;
        }
        return true;
    case DACT_RANK_ADD:
        return dlg_ranking_add_rule(ui, win);
    case DACT_RANK_EXCLUDE_ADD:
        return dlg_ranking_add_exclude(d, ipc, dir_changed);
    case DACT_RANK_EXCLUDE_REMOVE:
        if (index >= cfg->exclude_count) {
            return false;
        }
        memmove(cfg->excludes + index, cfg->excludes + index + 1U,
                (cfg->exclude_count - index - 1U) * sizeof(*cfg->excludes));
        cfg->exclude_count--;
        return true;
    default:
        return false;
    }
}

static bool dlg_edit_search_ranking(mzt_ui *ui, const mzt_dlg_hit *h, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_search_ranking *cfg = &d->ranking_draft;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (st != NULL) {
        (void)dlg_ranking_sync_from_ipc(d, st);
    }
    if (!d->ranking_draft_loaded) {
        return true;
    }

    size_t index = (size_t)h->index;
    if (h->action_id == DACT_RANK_SELECT) {
        if (index < cfg->rule_count) {
            if (d->rank_selected_idx == h->index) {
                dlg_ranking_commit_dir_edit(ui, ipc, win, true);
                return true;
            }
            if (d->rank_selected_idx >= 0) {
                dlg_ranking_commit_dir_edit(ui, ipc, win, false);
            }
            if (index < cfg->rule_count) {
                d->rank_selected_idx = h->index;
                cat_copy(d->rank_edit_orig, sizeof(d->rank_edit_orig), cfg->rules[index].param);
                (void)p6_text_input_set_text(&d->inputs[0], cfg->rules[index].param);
                dlg_focus_input(ui, 0, win);
            }
        }
        return true;
    }
    if (h->action_id == DACT_RANK_EXCLUDE_SCOPE) {
        if (d->inputs[0].focused) {
            dlg_ranking_commit_dir_edit(ui, ipc, win, true);
        }
        d->rank_exclude_any = !d->rank_exclude_any;
        return true;
    }
    if (h->action_id == DACT_RANK_APPLY) {
        if (d->inputs[0].focused) {
            dlg_ranking_commit_dir_edit(ui, ipc, win, true);
        } else {
            dlg_ranking_flush_save(d, ipc, true);
        }
        return true;
    }

    bool dir_changed = false;
    if (!(h->action_id == DACT_RANK_REMOVE && d->rank_selected_idx == h->index)) {
        dir_changed = dlg_ranking_apply_dir_input(d);
        if (d->rank_selected_idx >= 0 && (size_t)d->rank_selected_idx < cfg->rule_count &&
            strcmp(cfg->rules[d->rank_selected_idx].kind, "preferredDirectory") == 0 &&
            cfg->rules[d->rank_selected_idx].param[0] != '\0') {
            cat_copy(d->rank_edit_orig, sizeof(d->rank_edit_orig), cfg->rules[d->rank_selected_idx].param);
        }
        if (d->inputs[0].focused) {
            p6_text_input_set_focused(&d->inputs[0], false, 0ULL);
            mzt_sync_text_input_mode(ui, win);
        }
    }

    if (dlg_ranking_apply_mutation(ui, h, ipc, win, dir_changed)) {
        d->ranking_draft_gen++;
        dlg_ranking_flush_save(d, ipc, false);
    } else if (dir_changed && h->action_id != DACT_RANK_ADD && h->action_id != DACT_RANK_EXCLUDE_ADD) {
        dlg_ranking_flush_save(d, ipc, false);
    }
    return true;
}

static bool scrobbler_target_current(const mzt_dialog_state *d, const mzt_ipc_state *st) {
    if (st == NULL || st->connection_generation != d->confirm_connection ||
        st->scrobble_push_rev != d->confirm_scrobble_rev) return false;
    const mzt_scrobbler_dest *saved = &d->confirm_scrobbler;
    const mzt_scrobbler_dest *current = mzt_scrobbler_removal_target(st, saved->id);
    return current != NULL &&
           strcmp(current->name, saved->name) == 0 && strcmp(current->kind, saved->kind) == 0 &&
           strcmp(current->endpoint, saved->endpoint) == 0 && strcmp(current->username, saved->username) == 0 &&
           current->enabled == saved->enabled && current->token_set == saved->token_set &&
           current->pending == saved->pending && current->sent == saved->sent;
}

static void dlg_kb_cancel_capture(mzt_dialog_state *d) {
    d->kb_capturing = false;
    d->kb_chord = false;
    d->rebinding_idx = -1;
    d->kb_conflict_idx = -1;
    d->kb_capture = (mzt_key_seq){0};
    d->kb_reset_pending = false;
    dlg_hits_clear(d);
}

static void dlg_kb_error(mzt_dialog_state *d, const char *message) {
    dlg_kb_cancel_capture(d);
    cat_copy(d->notice, sizeof(d->notice), message);
    d->notice_is_error = true;
}

static bool dlg_kb_commit(mzt_ui *ui, const mzt_keybinds *next) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_keybinds clean = *next;
    mzt_kb_cancel_chord(&clean);
    clean.chord_scope = MZT_KB_SCOPE_NAVIGATION;
    if (!ui->demo_mode && !mzt_keybinds_save_file(&clean, ui->keybinds_path, NULL, 0U)) {
        dlg_kb_error(d, "Could not save keybindings.dsl. Check the file and try again.");
        return false;
    }
    ui->kb = clean;
    d->notice[0] = '\0';
    d->notice_is_error = false;
    return true;
}

static bool dlg_kb_scope_is_default(const mzt_keybinds *kb, mzt_kb_scope scope) {
    if (strcmp(kb->scopes[scope].profile, mzt_kb_scope_default_profile(scope)) != 0) {
        return false;
    }
    for (int i = 0; i < kb->scopes[scope].override_count; ++i) {
        if (kb->scopes[scope].overrides[i].active) {
            return false;
        }
    }
    if (scope == MZT_KB_SCOPE_LIBRARY && mzt_kb_has_explicit_focus_order(kb)) {
        return false;
    }
    if (scope == MZT_KB_SCOPE_EXPLORER && kb->explorer_show_hints) {
        return false;
    }
    return true;
}

/* A shorter binding cannot also be the first stroke of a chord. */
static bool dlg_kb_prefix(const mzt_key_seq *a, const mzt_key_seq *b) {
    return a->count != b->count && a->key[0] == b->key[0] && a->mod[0] == b->mod[0];
}

/* Local views consume the first stroke before Navigation sees it. A chord
 * in one scope can therefore hide an entire chord family in the other. */
static bool dlg_kb_scope_conflict(mzt_dialog_state *d, const mzt_keybinds *kb, mzt_kb_scope scope,
                                  const mzt_key_seq *seq, bool preset) {
    for (int index = 0; index < MZT_KB_SCOPE_COUNT; ++index) {
        mzt_kb_scope other = (mzt_kb_scope)index;
        if ((scope == MZT_KB_SCOPE_NAVIGATION) == (other == MZT_KB_SCOPE_NAVIGATION)) {
            continue;
        }
        mzt_keybinds probe = *kb;
        mzt_kb_cancel_chord(&probe);
        mzt_kb_match_result hit = mzt_kb_match(&probe, other, seq->key[0], seq->mod[0], 0.0);
        if (!hit.consumed) {
            continue;
        }
        /* Built-in profiles intentionally share keys such as O. Keep those
         * defaults unless the other owner was explicitly customized. */
        if (preset && hit.action_id && !mzt_kb_action_is_customized(&probe, other, hit.action_id)) {
            continue;
        }
        char key[128];
        char message[256];
        mzt_kb_format_seq(seq, key, sizeof(key));
        snprintf(message, sizeof(message), "%s is in use in %s.", key, mzt_kb_scope_label(other));
        dlg_kb_error(d, message);
        return true;
    }
    return false;
}

/* A profile can introduce a new preset that shadows a shortcut from a different profile. */
static void dlg_kb_profile(mzt_ui *ui, mzt_kb_scope scope, const char *profile) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_keybinds candidate = ui->kb;
    mzt_kb_set_profile(&candidate, scope, profile);
    if (strcmp(candidate.scopes[scope].profile, ui->kb.scopes[scope].profile) == 0) {
        return;
    }
    int count = 0;
    const mzt_kb_action_def *defs = mzt_kb_scope_actions(scope, &count);
    const mzt_kb_scope_state *sc = &candidate.scopes[scope];
    for (int i = 0; i < sc->override_count; ++i) {
        const mzt_kb_override *ov = &sc->overrides[i];
        if (!ov->active) {
            continue;
        }
        for (int j = 0; j < count; ++j) {
            if (mzt_kb_action_is_customized(&candidate, scope, defs[j].id)) {
                continue;
            }
            mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
            int n = mzt_kb_effective_keys(&candidate, scope, defs[j].id, keys, MZT_KB_MAX_KEYS_PER_ACTION);
            for (int k = 0; k < ov->key_count; ++k) {
                for (int l = 0; l < n; ++l) {
                    if (mzt_kb_seq_equals(&ov->keys[k], &keys[l]) || dlg_kb_prefix(&ov->keys[k], &keys[l])) {
                        char key[128];
                        char message[256];
                        mzt_kb_format_seq(&ov->keys[k], key, sizeof(key));
                        snprintf(message, sizeof(message), "%s conflicts with %s in this preset.", key, defs[j].label);
                        dlg_kb_error(d, message);
                        return;
                    }
                }
            }
        }
    }
    for (int j = 0; j < count; ++j) {
        if (mzt_kb_action_is_customized(&candidate, scope, defs[j].id)) {
            continue;
        }
        mzt_key_seq before[MZT_KB_MAX_KEYS_PER_ACTION];
        mzt_key_seq after[MZT_KB_MAX_KEYS_PER_ACTION];
        int old_count = mzt_kb_effective_keys(&ui->kb, scope, defs[j].id, before, MZT_KB_MAX_KEYS_PER_ACTION);
        int new_count = mzt_kb_effective_keys(&candidate, scope, defs[j].id, after, MZT_KB_MAX_KEYS_PER_ACTION);
        for (int k = 0; k < new_count; ++k) {
            bool existing = false;
            for (int l = 0; l < old_count; ++l) {
                if (mzt_kb_seq_equals(&before[l], &after[k])) {
                    existing = true;
                }
            }
            if (!existing && dlg_kb_scope_conflict(d, &ui->kb, scope, &after[k], true)) {
                return;
            }
        }
    }
    (void)dlg_kb_commit(ui, &candidate);
}

static void dlg_kb_assign(mzt_ui *ui, bool confirmed) {
    mzt_dialog_state *d = &ui->dlg;
    if (d->kb_tab < 0 || d->kb_tab >= MZT_KB_SCOPE_COUNT) {
        return;
    }
    const mzt_kb_scope scope = (mzt_kb_scope)d->kb_tab;
    int count = 0;
    const mzt_kb_action_def *defs = mzt_kb_scope_actions(scope, &count);
    const int target = d->kb_selected_action;
    if (target < 0 || target >= count) {
        return;
    }
    const char *id = defs[target].id;
    mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
    int n = mzt_kb_effective_keys(&ui->kb, scope, id, keys, MZT_KB_MAX_KEYS_PER_ACTION);
    int first = n;
    if (d->kb_reset_pending) {
        if (!mzt_kb_action_is_customized(&ui->kb, scope, id)) {
            dlg_kb_cancel_capture(d);
            return;
        }
        mzt_keybinds preset = ui->kb;
        mzt_kb_clear_action_override(&preset, scope, id);
        n = mzt_kb_effective_keys(&preset, scope, id, keys, MZT_KB_MAX_KEYS_PER_ACTION);
        first = 0;
    } else {
        char text[128];
        mzt_key_seq parsed;
        mzt_kb_format_seq(&d->kb_capture, text, sizeof(text));
        if (!mzt_kb_parse_seq(text, &parsed) || !mzt_kb_seq_equals(&parsed, &d->kb_capture)) {
            dlg_kb_error(d, "This shortcut cannot be saved.");
            return;
        }
        for (int i = 0; i < n; ++i) {
            if (mzt_kb_seq_equals(&keys[i], &d->kb_capture)) {
                dlg_kb_cancel_capture(d);
                return;
            }
        }
        if (n >= MZT_KB_MAX_KEYS_PER_ACTION) {
            dlg_kb_error(d, "Remove a shortcut before adding another.");
            return;
        }
        keys[n++] = d->kb_capture;
    }
    for (int k = first; k < n; ++k) {
        if (dlg_kb_scope_conflict(d, &ui->kb, scope, &keys[k], d->kb_reset_pending)) {
            return;
        }
    }

    /* Inspect every affected owner before the override setter can transfer any key. */
    int owner = -1;
    for (int i = 0; i < count; ++i) {
        if (d->kb_reset_pending && i == target) {
            continue;
        }
        mzt_key_seq other[MZT_KB_MAX_KEYS_PER_ACTION];
        int m = mzt_kb_effective_keys(&ui->kb, scope, defs[i].id, other, MZT_KB_MAX_KEYS_PER_ACTION);
        for (int j = 0; j < m; ++j) {
            for (int k = first; k < n; ++k) {
                if (dlg_kb_prefix(&keys[k], &other[j])) {
                    dlg_kb_error(d, "A single key and a chord cannot share the first stroke.");
                    return;
                }
                if (!mzt_kb_seq_equals(&keys[k], &other[j])) {
                    continue;
                }
                if (owner >= 0) {
                    dlg_kb_error(d, "Reassign the occupied preset keys individually before resetting.");
                    return;
                }
                owner = i;
                d->kb_capture = keys[k];
            }
        }
    }
    if (owner >= 0 && !confirmed) {
        d->kb_conflict_idx = owner;
        d->kb_capturing = false;
        d->rebinding_idx = -1;
        dlg_hits_clear(d);
        return;
    }
    if (confirmed && (owner < 0 || owner != d->kb_conflict_idx)) {
        dlg_kb_error(d, "Shortcut ownership changed. Try again.");
        return;
    }
    mzt_keybinds candidate = ui->kb;
    mzt_kb_set_action_override(&candidate, scope, id, keys, n);
    if (d->kb_reset_pending) {
        mzt_kb_clear_action_override(&candidate, scope, id);
    }
    if (!dlg_kb_commit(ui, &candidate)) {
        return;
    }
    dlg_kb_cancel_capture(d);
}

/* A new search starts at its best match. */
static void dlg_semantic_run(mzt_ui *ui, mzt_ipc *ipc) {
    mzt_dialog_state *d = &ui->dlg;
    const char *query = p6_text_input_text(&d->inputs[0]);
    if (query[0] == '\0' || ipc == NULL || !mzt_ipc_semantic_search_query(ipc, query, 0)) return;
    d->sem_selected_idx = 0;
    d->scroll_y = 0.0;
    mzt_smooth_cancel(&d->smooth);
}

/* Each change sends the whole list, so it must start from the saved one. */
static bool dlg_src_excl_ready(mzt_dialog_state *d, mzt_ipc *ipc, const mzt_ipc_state *st) {
    if (st->conn != MZT_CONN_CONNECTED) return true;
    const bool pending = st->workflows[MZT_WORKFLOW_SCAN_CONFIG].pending;
    if (st->scan_excluded_dirs_loaded && !pending) return true;
    if (!pending) (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_SCAN_CONFIG, "library-scan-config", "{}");
    cat_copy(d->notice, sizeof(d->notice), "Still reading the excluded directories. Try again.");
    d->notice_is_error = true;
    return false;
}

/* A genre is ignored under its own name or under the name its alias points to. */
static bool dlg_genre_unhide(mzt_ipc *ipc, const mzt_genre_entry *genre) {
    char canonical[sizeof(genre->canonical)];
    cat_copy(canonical, sizeof(canonical), genre->canonical);
    return mzt_ipc_genre_curation_set(ipc, "unhide", genre->name, NULL, false) &&
           (canonical[0] == '\0' || strcmp(canonical, genre->name) == 0 ||
            mzt_ipc_genre_curation_set(ipc, "unhide", canonical, NULL, false));
}

static void dlg_src_excl_submit_add(mzt_ui *ui, mzt_ipc *ipc) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    const char *raw = p6_text_input_text(&d->inputs[1]);
    while (*raw == ' ' || *raw == '\t') ++raw;
    size_t len = strlen(raw);
    while (len > 0U && (raw[len - 1U] == ' ' || raw[len - 1U] == '\t')) --len;
    if (len == 0U) {
        cat_copy(d->notice, sizeof(d->notice), "Enter a directory name, glob, or relative path.");
        d->notice_is_error = true;
        return;
    }
    if (len >= MZT_EXCLUDED_DIR_CAP) {
        cat_copy(d->notice, sizeof(d->notice), "That pattern is too long. The limit is 256 bytes.");
        d->notice_is_error = true;
        return;
    }
    char trimmed[MZT_EXCLUDED_DIR_CAP];
    memcpy(trimmed, raw, len);
    trimmed[len] = '\0';

    if (ipc == NULL || st == NULL || !dlg_src_excl_ready(d, ipc, st)) return;
    for (size_t i = 0U; i < st->scan_excluded_dir_count; ++i) {
        if (strcmp(st->scan_excluded_dirs[i], trimmed) == 0) {
            p6_text_input_reset(&d->inputs[1]);
            cat_copy(d->notice, sizeof(d->notice), "That exclusion pattern is already listed.");
            d->notice_is_error = false;
            return;
        }
    }
    if (st->scan_excluded_dir_count >= 256U) {
        cat_copy(d->notice, sizeof(d->notice), "Maximum of 256 excluded directories reached.");
        d->notice_is_error = true;
        return;
    }
    size_t next_count = st->scan_excluded_dir_count + 1U;
    char (*next_dirs)[MZT_EXCLUDED_DIR_CAP] = (char (*)[MZT_EXCLUDED_DIR_CAP])calloc(next_count, sizeof(*next_dirs));
    if (next_dirs == NULL) return;
    for (size_t i = 0U; i < st->scan_excluded_dir_count; ++i) {
        cat_copy(next_dirs[i], MZT_EXCLUDED_DIR_CAP, st->scan_excluded_dirs[i]);
    }
    cat_copy(next_dirs[st->scan_excluded_dir_count], MZT_EXCLUDED_DIR_CAP, trimmed);
    d->notice_seen_rev = st->dialog_notice_rev;
    if (mzt_ipc_library_scan_set_excluded_dirs(ipc, (const char (*)[MZT_EXCLUDED_DIR_CAP])next_dirs, next_count)) {
        p6_text_input_reset(&d->inputs[1]);
        cat_copy(d->notice, sizeof(d->notice), "Updating excluded directories...");
        d->notice_is_error = false;
    } else {
        cat_copy(d->notice, sizeof(d->notice), "Could not update excluded directories.");
        d->notice_is_error = true;
    }
    free(next_dirs);
}

static bool dlg_save_playlist_display(mzt_ui *ui, mzt_playlist_subtitle mode, const char *format) {
    mzt_dialog_state *d = &ui->dlg;
    d->notice[0] = '\0';
    if (mode == ui->layout.playlist_subtitle && !strcmp(format, ui->layout.playlist_date_format)) return true;
    const mzt_layout_config original = ui->layout;
    ui->layout.playlist_subtitle = mode;
    if (format != ui->layout.playlist_date_format)
        cat_copy(ui->layout.playlist_date_format, sizeof(ui->layout.playlist_date_format), format);
    if (mzt_ui_persist_workspace_runtime(ui)) return true;
    ui->layout = original;
    cat_copy(d->notice, sizeof(d->notice), "Could not save the workspace. Try again.");
    return false;
}

static bool dlg_save_playlist_date(mzt_ui *ui, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    if (!d->inputs[0].focused) return true;
    const char *text = p6_text_input_text(&d->inputs[0]);
    while (*text == ' ') ++text;
    size_t n = strlen(text);
    while (n && text[n - 1] == ' ') --n;
    char format[MZT_PL_DATE_CAP] = MZT_PL_DATE_DEFAULT, pattern[MZT_PL_PATTERN_CAP];
    if (n >= sizeof(format)) {
        cat_copy(d->notice, sizeof(d->notice), "Date format exceeds 63 UTF-8 bytes.");
        return false;
    }
    if (n) {
        memcpy(format, text, n);
        format[n] = '\0';
    }
    if (!mzt_playlist_date_pattern(format, pattern)) {
        cat_copy(d->notice, sizeof(d->notice), "Use a date or time field and quote literal words.");
        return false;
    }
    if (!dlg_save_playlist_display(ui, ui->layout.playlist_subtitle, format)) return false;
    (void)p6_text_input_set_text(&d->inputs[0], format);
    dlg_focus_input(ui, -1, win);
    return true;
}

static bool dlg_execute_action(mzt_ui *ui, const mzt_dlg_hit *h, float mx, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (h->action_id != DACT_GENRE_RESET) d->genre_reset_pending = false;

    switch (h->action_id) {
    case DACT_REMOTE_PUSH:
        edit_activate(ui, h, st, win);
        return true;
    case DACT_EXTENSION_WORKFLOW: {
        const mzt_json *options = workflow_data(st, MZT_WORKFLOW_EXTENSION);
        if (h->index < 0 || !workflow_button_ready(st) || strcmp(workflow_text(options, "id"), d->workflow_key) != 0) return true;
        if (d->extension_workflow == 1) {
            const mzt_json *action = mzt_json_at(mzt_json_get(options, "actions"), (size_t)h->index);
            if (action != NULL && mzt_ipc_extensions_invoke(ipc, d->workflow_key, workflow_text(action, "id"),
                strcmp(workflow_text(action, "input"), "text") == 0 ? p6_text_input_text(&d->inputs[0]) : NULL)) {
                mzt_dialogs_close(ui, win);
            }
            return true;
        }
        if (!h->aux) {
            d->workflow_row = h->index;
            return true;
        }
        char id[772], args[1900];
        if (!mzt_json_quote(d->workflow_key, id, sizeof(id))) return true;
        const char *command = "extension-capability-grant";
        if (d->extension_workflow == 0) {
            const char *capability = mzt_json_str(mzt_json_at(mzt_json_get(options, "ungranted"), (size_t)h->index), "");
            char cap[400];
            if (!capability[0] || !mzt_json_quote(capability, cap, sizeof(cap))) return true;
            snprintf(args, sizeof(args), "{\"id\":%s,\"capability\":%s}", id, cap);
        } else {
            const mzt_json *account = mzt_json_at(mzt_json_get(options, "connections"), (size_t)h->index);
            char connection[772], source[72];
            const char *backend = workflow_text(options, "backend");
            if (account == NULL || !mzt_json_quote(workflow_text(account, "connection"), connection, sizeof(connection))
                || !mzt_json_quote(backend, source, sizeof(source))) return true;
            snprintf(args, sizeof(args), "{\"id\":%s,\"connection\":%s,\"generation\":%" PRId64 ",\"source\":%s,"
                "\"destination\":\"%s\",\"confirmed\":true}", id, connection,
                mzt_json_i64(mzt_json_get(account, "generation"), 0), source,
                strcmp(backend, "keyring") == 0 ? "passphrase" : "keyring");
            command = "extension-credentials-copy";
        }
        if (mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, command, args))
            d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
        return true;
    }
    case DACT_SEMANTIC_ENABLE: {
        if (!d->analysis_semantic_loaded || ipc == NULL || st == NULL ||
            st->workflows[MZT_WORKFLOW_SEMANTIC_CONFIG].pending) {
            return true;
        }
        const bool next = !d->analysis_semantic_enabled;
        if (!mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_SEMANTIC_CONFIG, "analysis-semantic-config",
                                      next ? "{\"enabled\":true}" : "{\"enabled\":false}")) {
            cat_copy(d->notice, sizeof(d->notice), "Could not update semantic analysis setting.");
            d->notice_is_error = true;
            return true;
        }
        d->notice[0] = '\0';
        d->notice_is_error = false;
        if (st->conn == MZT_CONN_DEMO) {
            d->analysis_semantic_enabled = next;
        }
        return true;
    }
    case DACT_SEMANTIC_PROVIDER:
        if (h->index == 0) {
            const char *typed = p6_text_input_text(&d->inputs[0]);
            if (d->analysis_semantic_loaded && strcmp(typed, d->analysis_provider_path) == 0) {
                d->analysis_provider_dirty = false;
                d->notice[0] = '\0';
                d->notice_is_error = false;
                return true;
            }
            char path[6150];
            char args[6200];
            if (!mzt_json_quote(typed, path, sizeof(path))) {
                cat_copy(d->notice, sizeof(d->notice), "Provider path is too long.");
                d->notice_is_error = true;
                return true;
            }
            snprintf(args, sizeof(args), "{\"provider_path\":%s}", path);
            if (!mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_SEMANTIC_CONFIG, "analysis-semantic-config", args)) {
                cat_copy(d->notice, sizeof(d->notice), "Could not update semantic provider path.");
                d->notice_is_error = true;
                return true;
            }
            d->notice[0] = '\0';
            d->notice_is_error = false;
            if (st != NULL && st->conn == MZT_CONN_DEMO) {
                cat_copy(d->analysis_provider_path, sizeof(d->analysis_provider_path), typed);
                d->analysis_provider_dirty = false;
            }
        } else if (h->index == 1) {
            if (!mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_SEMANTIC_PROVIDER, "semantic-provider-status", "{}")) {
                cat_copy(d->notice, sizeof(d->notice), "Could not check semantic provider.");
                d->notice_is_error = true;
            } else {
                d->notice[0] = '\0';
                d->notice_is_error = false;
            }
        } else if (workflow_button_ready(st)) {
            const char *dl_args = h->index == 2
                ? "{\"components\":\"full\",\"confirmed\":true}"
                : "{\"components\":\"audio\",\"confirmed\":true}";
            if (mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "semantic-model-download", dl_args)) {
                d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
                d->notice[0] = '\0';
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not start semantic model download.");
                d->notice_is_error = true;
            }
        }
        return true;
    case DACT_MPD_APPLY:
    case DACT_MPD_CLEAR_PASSWORD: {
        if (h->index == 2) {
            (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_MPD, "library-mpd", "{}");
            return true;
        }
        const char *port_text = p6_text_input_text(&d->inputs[1]);
        char *end = NULL;
        const long port = strtol(port_text, &end, 10);
        if (end == port_text || *end || port < 1L || port > 65535L) {
            cat_copy(d->notice, sizeof(d->notice), "Enter a port from 1 to 65535.");
            d->notice_is_error = true;
            return true;
        }
        char password[sizeof(d->scrob_token_buf) + 1U] = "";
        const size_t size = d->scrob_token_pw.byte_len;
        if (size < sizeof(password)) memcpy(password, d->scrob_token_pw.backing_buf, size);
        const bool clear = h->action_id == DACT_MPD_CLEAR_PASSWORD;
        (void)mzt_ipc_mpd_source(ipc, h->index == 1 ? "import" : "settings",
            p6_text_input_text(&d->inputs[0]), (int)port, p6_text_input_text(&d->inputs[2]),
            clear ? "" : size > 0U ? password : NULL);
        p6_secure_zero(password, sizeof(password));
        p6_password_clear(&d->scrob_token_pw);
        return true;
    }
    case DACT_CONFIRM_ACTION:
        if (d->confirm_action == MZT_CONFIRM_REMOVE_SCROBBLER) {
            if (!scrobbler_target_current(d, st)) {
                mzt_ui_set_notice_ex(ui, "Scrobbler changed or unavailable. Check it and try again.", true, false, 5000);
            } else if (!mzt_ipc_scrobbler_remove(ipc, d->confirm_scrobbler.id)) {
                mzt_ui_set_notice_ex(ui, "Could not send the scrobbler removal request.", true, false, 5000);
            }
        } else {
            bool sent = false;
            if (ipc != NULL && st != NULL && st->connection_generation == d->confirm_connection) {
                if (d->confirm_action == MZT_CONFIRM_CLEAR_QUEUE) {
                    sent = mzt_ipc_queue_clear(ipc);
                } else if (d->confirm_action == MZT_CONFIRM_REMOVE_OLDER) {
                    if (!mzt_ipc_older_library_remove(ipc))
                        mzt_ui_set_notice_ex(ui, "Could not ask the player to remove the older library.", true, false, 5000);
                    mzt_dialogs_open(ui, MZT_DLG_CHECKPOINT_RESTORE, ipc, win);
                    return true;
                } else if (d->confirm_action == MZT_CONFIRM_DELETE_PLAYLIST) {
                    sent = mzt_ipc_playlist_delete(ipc, d->confirm_id, d->workflow_key);
                } else if (d->confirm_action == MZT_CONFIRM_DELETE_SELECTION) {
                    sent = true;
                    for (size_t i = 0; i < d->confirm_count; ++i) {
                        const mzt_confirm_playlist *entry = &d->confirm_items[i];
                        if (!(entry->snapshot ? mzt_ipc_snapshot_remove(ipc, entry->key)
                                              : mzt_ipc_playlist_delete(ipc, entry->id, entry->key))) sent = false;
                    }
                    if (sent) mzt_pl_sb_sel_clear(ui);
                } else if (d->confirm_action == MZT_CONFIRM_UNENCRYPTED_SCROBBLER) {
                    sent = mzt_ipc_scrobbler_save(ipc, &(mzt_scrobbler_save){.id = d->confirm_scrobbler.id,
                        .endpoint = d->confirm_scrobbler.endpoint, .allow_unencrypted = true});
                    if (sent) d->confirm_scrobbler.id[0] = '\0';
                } else {
                    sent = mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "library-remove-missing", "{}");
                }
            }
            if (!sent) {
                mzt_ui_set_notice_ex(ui, "The player connection changed. Check the result and try again.",
                                     true, false, 5000);
            }
        }
        mzt_dialogs_close(ui, win);
        return true;
    case DACT_WORKFLOW_ROW:
        d->workflow_row = h->index;
        d->workflow_subrow = -1;
        return true;
    case DACT_WORKFLOW_SUBROW:
        if (d->active == MZT_DLG_RATING_REVIEW && h->aux >= 0) {
            d->workflow_row = h->aux;
        } else if (d->active == MZT_DLG_DUPLICATE_COPIES && h->aux >= 0 && d->workflow_row < 0) {
            d->workflow_row = h->aux;
        }
        d->workflow_subrow = h->index;
        return true;
    case DACT_SNAPSHOT_SELECT:
        if (st != NULL && h->index >= 0 && (size_t)h->index < st->snapshot_count) {
            cat_copy(d->workflow_key, sizeof(d->workflow_key), st->snapshots[h->index].key);
            d->snapshot_delete = false;
        }
        return true;
    case DACT_SNAPSHOT_ACTION:
        if (!d->workflow_key[0]) return true;
        if (h->index == 2 && !d->snapshot_delete) {
            d->snapshot_delete = true;
            return true;
        }
        if (h->index == 0 && mzt_ipc_snapshot_restore(ipc, d->workflow_key, -1)) {
            mzt_dialogs_close(ui, win);
        } else if (h->index == 1 && mzt_ipc_snapshot_merge(ipc, d->workflow_key)) {
            mzt_dialogs_close(ui, win);
        } else if (h->index == 2 && mzt_ipc_snapshot_remove(ipc, d->workflow_key)) {
            d->workflow_key[0] = '\0';
            d->snapshot_delete = false;
        }
        return true;
    case DACT_WORKFLOW_REFRESH:
        d->notice[0] = '\0';
        d->notice_is_error = false;
        if (d->active == MZT_DLG_RATING_REVIEW) request_rating_review(d);
        else (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_DUPLICATE_COPIES, "duplicate-copies-list", "{}");
        return true;
    case DACT_REVIEW_OLDER:
        d->notice[0] = '\0';
        d->notice_is_error = false;
        d->review_before = h->aux ? 0 : mzt_json_i64(mzt_json_get(
            workflow_data(st, MZT_WORKFLOW_RATING_REVIEW), "before"), 0);
        d->workflow_row = -1;
        d->workflow_subrow = -1;
        d->workflow_path[0] = '\0';
        d->workflow_recording[0] = '\0';
        d->review_split[0] = '\0';
        d->scroll_y = 0.0;
        request_rating_review(d);
        return true;
    case DACT_REVIEW_RESOLVE: {
        const mzt_json *review = workflow_data(st, MZT_WORKFLOW_RATING_REVIEW);
        if (h->index < 0) return true;
        const mzt_json *row = mzt_json_at(mzt_json_get(review, "items"), (size_t)h->index);
        if (row == NULL) return true;
        d->notice[0] = '\0';
        d->notice_is_error = false;
        if (h->aux == 2) {
            cat_copy(d->workflow_recording, sizeof(d->workflow_recording), workflow_text(row, "recording"));
            d->workflow_row = -1;
            d->workflow_subrow = -1;
            d->scroll_y = 0.0;
            request_rating_review(d);
            return true;
        }
        char token[400], path[3076], recording[772], split[772], args[5100];
        if (!mzt_json_quote(workflow_text(row, "review_token"), token, sizeof(token)) ||
            !mzt_json_quote(d->workflow_path, path, sizeof(path)) ||
            !mzt_json_quote(d->workflow_recording, recording, sizeof(recording)) ||
            !mzt_json_quote(d->review_split, split, sizeof(split))) return true;
        snprintf(args, sizeof(args), "{\"action\":\"%s\",\"review_token\":%s,\"path\":%s,\"recording\":%s,"
            "\"split\":%s,\"before\":%" PRId64 "}", h->aux ? "keep_file" : "apply", token, path, recording,
            split, d->review_before);
        if (mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "rating-review-resolve", args))
            d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
        return true;
    }
    case DACT_REVIEW_SPLIT: {
        const mzt_json *review = workflow_data(st, MZT_WORKFLOW_RATING_REVIEW);
        const mzt_json *choice = h->index >= 0 ? mzt_json_at(mzt_json_get(review, "splits"), (size_t)h->index) : NULL;
        if (choice == NULL) return true;
        d->notice[0] = '\0';
        d->notice_is_error = false;
        if (h->aux != 0) {
            cat_copy(d->review_split, sizeof(d->review_split), workflow_text(choice, "link"));
            d->workflow_subrow = -1;
            request_rating_review(d);
        } else {
            char link[772], args[850];
            if (!mzt_json_quote(workflow_text(choice, "link"), link, sizeof(link))) return true;
            snprintf(args, sizeof(args), "{\"action\":\"split_recording\",\"link\":%s}", link);
            if (mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "rating-review-resolve", args))
                d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
        }
        return true;
    }
    case DACT_DUPLICATE_PIN: {
        const mzt_json *groups = mzt_json_get(workflow_data(st, MZT_WORKFLOW_DUPLICATE_COPIES), "groups");
        const mzt_json *group = h->index >= 0 ? mzt_json_at(groups, (size_t)h->index) : NULL;
        const mzt_json *copy = d->workflow_subrow >= 0
            ? mzt_json_at(mzt_json_get(group, "copies"), (size_t)d->workflow_subrow) : NULL;
        if (group == NULL || (h->aux == 0 && copy == NULL)) return true;
        d->notice[0] = '\0';
        d->notice_is_error = false;
        char path[3076], args[3140];
        if (!mzt_json_quote(h->aux ? "" : workflow_text(copy, "path"), path, sizeof(path))) return true;
        snprintf(args, sizeof(args), "{\"group_id\":%" PRId64 ",\"path\":%s}",
            mzt_json_i64(mzt_json_get(group, "id"), -1), path);
        if (mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "duplicate-copy-pin", args))
            d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
        return true;
    }
    case DACT_ANNOTATION_RESOLVE: {
        const mzt_json *review = annotation_reply(d, st);
        const char *kind = h->aux ? "rating" : "preference";
        const mzt_json *view = mzt_json_get(review, kind);
        const mzt_json *values = mzt_json_get(view, "values");
        const mzt_json *entry = h->index >= 0 ? mzt_json_at(values, (size_t)h->index) : NULL;
        d->notice[0] = '\0';
        d->notice_is_error = false;
        if (entry && annotation_complete(view) && mzt_json_bool(mzt_json_get(view, "conflict"), false) &&
            annotation_resolvable(entry, annotation_value(ui, entry, h->aux != 0)) &&
            mzt_ipc_resolve_personal(ipc, workflow_text(review, "recording"), kind,
            mzt_json_get(view, "heads"), mzt_json_get(entry, "value")))
            d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
        return true;
    }
    case DACT_RESUME_LIMIT:
        if (h->index >= 0 && h->index < 2) {
            const int next = d->resume_limits[h->index] + h->aux;
            if (next >= 1 && next <= 10000 && next != d->resume_limits[h->index]) {
                int next_limits[2] = {d->resume_limits[0], d->resume_limits[1]};
                next_limits[h->index] = next;
                return dlg_apply_playback_resume(ui, ipc, d->resume_save_pos, d->resume_restore_startup,
                                                 d->resume_unlimited, next_limits);
            }
        }
        return true;
    case DACT_RESUME_UNLIMITED:
        if (h->index >= 0 && h->index < 2) {
            bool next_unlim[2] = {d->resume_unlimited[0], d->resume_unlimited[1]};
            next_unlim[h->index] = !next_unlim[h->index];
            return dlg_apply_playback_resume(ui, ipc, d->resume_save_pos, d->resume_restore_startup,
                                             next_unlim, d->resume_limits);
        }
        return true;
    /* 1. Source Directories */
    case DACT_PICK_PATH:
        (void)mzt_native_picker_open(ui, win, h->index, (mzt_picker_kind)h->aux);
        return true;
    case DACT_SRC_SELECT:
        d->src_selected_idx = h->index;
        return true;
    case DACT_SRC_TAB:
        d->src_tab = h->index ? 1 : 0;
        d->src_add_open = false;
        d->scroll_y = 0.0;
        d->max_scroll = 0.0;
        mzt_smooth_cancel(&d->smooth);
        mzt_dialogs_blur_inputs(ui);
        mzt_sync_text_input_mode(ui, win);
        if (d->src_tab == 1 && ipc != NULL && st != NULL &&
            st->conn == MZT_CONN_CONNECTED && !st->scan_excluded_dirs_loaded) {
            (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_SCAN_CONFIG, "library-scan-config", "{}");
        }
        return true;
    case DACT_SRC_EXCL_ADD:
        dlg_src_excl_submit_add(ui, ipc);
        return true;
    case DACT_SRC_EXCL_REMOVE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->scan_excluded_dir_count &&
            dlg_src_excl_ready(d, ipc, st)) {
            size_t next_count = st->scan_excluded_dir_count - 1U;
            char (*next_dirs)[MZT_EXCLUDED_DIR_CAP] = next_count > 0U
                ? (char (*)[MZT_EXCLUDED_DIR_CAP])calloc(next_count, sizeof(*next_dirs))
                : NULL;
            if (next_count == 0U || next_dirs != NULL) {
                size_t out_i = 0U;
                for (size_t i = 0U; i < st->scan_excluded_dir_count; ++i) {
                    if ((int)i == h->index) continue;
                    cat_copy(next_dirs[out_i++], MZT_EXCLUDED_DIR_CAP, st->scan_excluded_dirs[i]);
                }
                d->notice_seen_rev = st->dialog_notice_rev;
                if (mzt_ipc_library_scan_set_excluded_dirs(ipc, (const char (*)[MZT_EXCLUDED_DIR_CAP])next_dirs, out_i)) {
                    cat_copy(d->notice, sizeof(d->notice), "Updating excluded directories...");
                    d->notice_is_error = false;
                } else {
                    cat_copy(d->notice, sizeof(d->notice), "Could not update excluded directories.");
                    d->notice_is_error = true;
                }
                free(next_dirs);
            }
        }
        return true;
    case DACT_SRC_EXCL_RESET:
        if (ipc != NULL) {
            if (st != NULL) d->notice_seen_rev = st->dialog_notice_rev;
            if (mzt_ipc_library_scan_reset_excluded_dirs(ipc)) {
                cat_copy(d->notice, sizeof(d->notice), "Restoring default excluded directories...");
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not restore default excluded directories.");
                d->notice_is_error = true;
            }
        }
        return true;
    case DACT_SRC_TOGGLE_SCAN:
    case DACT_SRC_TOGGLE_LIB:
        d->src_selected_idx = h->index;
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->lib_root_count) {
            const mzt_library_root *r = &st->lib_roots[h->index];
            int scan_arg = (h->action_id == DACT_SRC_TOGGLE_SCAN) ? (!r->scan_enabled ? 1 : 0) : -1;
            int lib_arg = (h->action_id == DACT_SRC_TOGGLE_LIB) ? (!r->library_enabled ? 1 : 0) : -1;
            d->notice_seen_rev = st->dialog_notice_rev;
            if (mzt_ipc_library_roots_update(ipc, r->id, r->path, scan_arg, lib_arg)) {
                cat_copy(d->notice, sizeof(d->notice), "Updating source directory settings...");
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not update source directory settings.");
                d->notice_is_error = true;
            }
        }
        return true;
    case DACT_SRC_TOGGLE_ADD:
        ui->picker_epoch++;
        d->src_add_open = !d->src_add_open;
        if (d->src_add_open) dlg_focus_input(ui, 0, win);
        else mzt_dialogs_blur_inputs(ui);
        return true;
    case DACT_SRC_ADD: {
        const char *p = p6_text_input_text(&d->inputs[0]);
        if (p[0] != '\0' && ipc != NULL) {
            if (st != NULL) d->notice_seen_rev = st->dialog_notice_rev;
            if (mzt_ipc_library_roots_add(ipc, p)) {
                p6_text_input_reset(&d->inputs[0]);
                d->src_add_open = false;
                cat_copy(d->notice, sizeof(d->notice), "Adding source directory...");
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not send add source directory request.");
                d->notice_is_error = true;
            }
        }
        return true;
    }
    case DACT_SRC_REMOVE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->lib_root_count) {
            d->notice_seen_rev = st->dialog_notice_rev;
            if (mzt_ipc_library_roots_remove(ipc, st->lib_roots[h->index].id, st->lib_roots[h->index].path)) {
                cat_copy(d->notice, sizeof(d->notice), "Removing source directory...");
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not send remove request.");
                d->notice_is_error = true;
            }
        }
        return true;
    case DACT_SRC_SCAN:
        if (ipc == NULL || st == NULL || st->lib_root_count == 0U ||
            d->src_selected_idx < 0 || (size_t)d->src_selected_idx >= st->lib_root_count) {
            cat_copy(d->notice, sizeof(d->notice), "Select a source directory first.");
            d->notice_is_error = true;
            return true;
        }
        {
            const mzt_library_root *r = &st->lib_roots[d->src_selected_idx];
            d->notice_seen_rev = st->dialog_notice_rev;
            if (mzt_ipc_library_scan_start_root(ipc, r->path, r->id, false)) {
                snprintf(d->notice, sizeof(d->notice), "Starting scan of %.200s...", r->name[0] ? r->name : r->path);
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not start scan for selected directory.");
                d->notice_is_error = true;
            }
        }
        return true;
    case DACT_SRC_FORCE_RESCAN:
        if (ipc != NULL) {
            if (st != NULL) d->notice_seen_rev = st->dialog_notice_rev;
            if (mzt_ipc_library_scan_start_root(ipc, NULL, 0, false)) {
                cat_copy(d->notice, sizeof(d->notice), "Starting scan of enabled directories...");
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not start library scan.");
                d->notice_is_error = true;
            }
        }
        return true;
    case DACT_SRC_CANCEL_SCAN:
        if (ipc != NULL) (void)mzt_ipc_library_scan_cancel(ipc);
        cat_copy(d->notice, sizeof(d->notice), "Library scan cancellation requested.");
        d->notice_is_error = false;
        return true;
    case DACT_SRC_RESUME_FILL:
        if (ipc != NULL) {
            if (st != NULL) d->notice_seen_rev = st->dialog_notice_rev;
            if (mzt_ipc_library_scan_resume(ipc)) {
                cat_copy(d->notice, sizeof(d->notice), "Resuming pending metadata fill...");
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not resume metadata fill.");
                d->notice_is_error = true;
            }
        }
        return true;
    case DACT_SRC_DISCARD_FILL:
        if (ipc != NULL) {
            if (st != NULL) d->notice_seen_rev = st->dialog_notice_rev;
            if (mzt_ipc_library_scan_discard(ipc)) {
                cat_copy(d->notice, sizeof(d->notice), "Discarding pending metadata fill...");
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not discard pending metadata fill.");
                d->notice_is_error = true;
            }
        }
        return true;

    /* 2. Playback Profile */
    case DACT_AUDIO_MODE_SHARED: {
        d->pb_info_tooltip_open = false;
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.exclusive = false;
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_MODE_BITPERFECT: {
        d->pb_info_tooltip_open = false;
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.exclusive = true;
        if (next.direct_device[0] == '\0' && st != NULL) {
            const mzt_audio_device *dev = dlg_audio_find_present_direct(d, &st->audio_profile, NULL);
            if (dev != NULL) {
                cat_copy(next.direct_device, sizeof(next.direct_device),
                         dev->id[0] != '\0' ? dev->id : dev->hw_path);
            }
        }
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_SINK_SEL:
        if (h->index >= 0 && h->index < 4) {
            dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
            next.shared_sink_idx = h->index;
            next.exclusive = false;
            (void)dlg_audio_commit_live(ui, ipc, &next);
        }
        return true;
    case DACT_AUDIO_SHARED_EP_SEL: {
        if (h->index == -2) {
            d->audio_combo_count = 0;
            dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
            next.exclusive = false;
            (void)dlg_audio_commit_live(ui, ipc, &next);
            return true;
        }
        if (h->index == -1) {
            d->audio_combo_count = 0;
            dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
            next.shared_endpoint[0] = '\0';
            next.exclusive = false;
            (void)dlg_audio_commit_live(ui, ipc, &next);
            return true;
        }
        const mzt_audio_profile *ap = st != NULL ? &st->audio_profile : NULL;
        const mzt_audio_device *dev = NULL;
        bool valid = dlg_audio_validate_combo_device(d, ap, h->index, false, &dev);
        d->audio_combo_count = 0;
        if (!valid) {
            cat_copy(d->notice, sizeof(d->notice), "Output devices changed. Check the device and try again.");
            d->notice_is_error = true;
            return true;
        }
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        if (dev->is_default || strcmp(dev->id, "default") == 0) {
            next.shared_endpoint[0] = '\0';
        } else {
            cat_copy(next.shared_endpoint, sizeof(next.shared_endpoint), dev->id);
        }
        next.exclusive = false;
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_SHARED_FALLBACK: {
        const mzt_audio_profile *ap = st != NULL ? &st->audio_profile : NULL;
        dlg_audio_resolved res;
        dlg_audio_resolve(ui, d, ap, &res);
        if (!res.has_named_ep) {
            return true;
        }
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.shared_fallback = !next.shared_fallback;
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_SW_VOL: {
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.software_volume = !next.software_volume;
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_ALLOW_RESAMPLE: {
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.allow_resample = !next.allow_resample;
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_RELEASE_ON_PAUSE: {
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.release_on_pause = !next.release_on_pause;
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_DIRECT_DEV_SEL: {
        if (h->index == -2) {
            d->audio_combo_count = 0;
            dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
            next.exclusive = true;
            (void)dlg_audio_commit_live(ui, ipc, &next);
            return true;
        }
        const mzt_audio_profile *ap = st != NULL ? &st->audio_profile : NULL;
        const mzt_audio_device *dev = NULL;
        bool valid = dlg_audio_validate_combo_device(d, ap, h->index, true, &dev);
        d->audio_combo_count = 0;
        if (!valid) {
            cat_copy(d->notice, sizeof(d->notice), "Output devices changed. Check the device and try again.");
            d->notice_is_error = true;
            return true;
        }
        if (d->audio_exclusive && dlg_audio_device_matches(d->audio_direct_device, dev)) {
            return true;
        }
        const char *dev_id = dev->id[0] != '\0' ? dev->id : dev->hw_path;
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        cat_copy(next.direct_device, sizeof(next.direct_device), dev_id);
        next.exclusive = true;
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_DIRECT_TAKEOVER: {
        const mzt_audio_profile *ap = st != NULL ? &st->audio_profile : NULL;
        if (ipc == NULL || ap == NULL) {
            return true;
        }
        if (!ap->tooling_available) {
            cat_copy(d->notice, sizeof(d->notice), "PipeWire device control is unavailable.");
            d->notice_is_error = true;
            return true;
        }
        const mzt_audio_device *dev = h->aux >= 0 && (size_t)h->aux < ap->device_count ? &ap->devices[h->aux] : NULL;
        if (!dev || !dev->is_direct || dev->held_by_pipewire != (h->index != 0) ||
            (!dev->id[0] && !dev->hw_path[0]) || strcmp(dev->id, d->audio_action_device) ||
            strcmp(dev->hw_path, d->audio_action_path)) {
            cat_copy(d->notice, sizeof(d->notice), "Output devices changed. Check the device and try again.");
            d->notice_is_error = true;
            return true;
        }
        const char *dev_id = dev->id[0] ? dev->id : dev->hw_path;
        d->notice_seen_rev = st->dialog_notice_rev;
        bool sent = h->index ? mzt_ipc_audio_device_takeover(ipc, dev_id) : mzt_ipc_audio_device_release(ipc, dev_id);
        if (sent && st->conn != MZT_CONN_CONNECTED) {
            d->notice[0] = '\0';
            d->notice_is_error = false;
        } else {
            cat_copy(d->notice, sizeof(d->notice), !sent ? "Could not send the device request." :
                     h->index ? "Requesting device takeover from PipeWire..." : "Releasing device back to PipeWire...");
            d->notice_is_error = !sent;
        }
        return true;
    }
    case DACT_AUDIO_AUTO_RELEASE: {
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.auto_release = !next.auto_release;
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_AUTO_REL_DEC: {
        if (!d->audio_auto_release) {
            return true;
        }
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.auto_release_sec -= (next.auto_release_sec > 10 ? 5 : 1);
        if (next.auto_release_sec < 1) {
            next.auto_release_sec = 1;
        }
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_AUTO_REL_INC: {
        if (!d->audio_auto_release) {
            return true;
        }
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.auto_release_sec += (next.auto_release_sec >= 10 ? 5 : 1);
        if (next.auto_release_sec > 600) {
            next.auto_release_sec = 600;
        }
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_READAHEAD_DEC: {
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.read_ahead_mb -= 16;
        if (next.read_ahead_mb < 0) {
            next.read_ahead_mb = 0;
        }
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_READAHEAD_INC: {
        dlg_audio_prefs next = dlg_audio_snapshot_dialog(d);
        next.read_ahead_mb += 16;
        if (next.read_ahead_mb > 1024) {
            next.read_ahead_mb = 1024;
        }
        (void)dlg_audio_commit_live(ui, ipc, &next);
        return true;
    }
    case DACT_AUDIO_READAHEAD_INFO:
        d->pb_info_tooltip_open = !d->pb_info_tooltip_open;
        return true;

    /* 3. Track Properties */
    case DACT_PROPS_STAR_RATE:
    case DACT_PROPS_STAR_CLEAR: {
        if (d->active != MZT_DLG_TRACK_PROPERTIES || ipc != d->props_ipc ||
            st == NULL || !st->properties_details.loaded) return true;
        const mzt_track_details *td = &st->properties_details;
        float rel = mx - (h->rect.x + 4.0f);
        int half_steps = (int)ceilf(rel / 11.0f);
        if (half_steps < 1) half_steps = 1;
        if (half_steps > 10) half_steps = 10;
        (void)mzt_ipc_rate_track_ex(ipc, td->path, td->track.ext_connection_id,
                                    half_steps * 10, h->action_id == DACT_PROPS_STAR_CLEAR);
        return true;
    }
    case DACT_PROPS_FLAG_SKIP:
    case DACT_PROPS_FLAG_NEVER_RADIO:
    case DACT_PROPS_FLAG_FAVORITE:
    case DACT_PROPS_FLAG_NO_LEARN: {
        if (d->active != MZT_DLG_TRACK_PROPERTIES || ipc != d->props_ipc ||
            st == NULL || !st->properties_details.loaded) return true;
        const mzt_track_details *td = &st->properties_details;
        if (h->action_id == DACT_PROPS_FLAG_SKIP)
            mzt_ipc_properties_flag_set(ipc, "skip", !td->skip);
        else if (h->action_id == DACT_PROPS_FLAG_NEVER_RADIO)
            mzt_ipc_properties_flag_set(ipc, "never_radio", !td->never_radio);
        else if (h->action_id == DACT_PROPS_FLAG_FAVORITE)
            mzt_ipc_properties_flag_set(ipc, "favorite", !td->favorite);
        else
            mzt_ipc_properties_flag_set(ipc, "no_learn", !td->no_learn);
        return true;
    }
    case DACT_PROPS_COPY_PATH: {
        if (d->active != MZT_DLG_TRACK_PROPERTIES || d->props_path[0] == '\0') return true;
        if (SDL_SetClipboardText(d->props_path)) {
            cat_copy(d->notice, sizeof(d->notice), "Path copied to clipboard.");
            d->notice_is_error = false;
        } else {
            cat_copy(d->notice, sizeof(d->notice), "Could not copy path.");
            d->notice_is_error = true;
        }
        return true;
    }

    /* 4. Stop After */
    case DACT_STOP_MODE:
        if (h->index >= 0 && h->index < 6 && (h->index || (st && st->stop_after_active))) {
            const int value = stop_value(d);
            if (h->index == d->stop_after_mode_idx && !value && stop_limit(h->index)) {
                dlg_focus_input(ui, 0, win);
                return true;
            }
            if (value && d->stop_after_mode_idx == 3) d->stop_after_minutes = value;
            if (value && d->stop_after_mode_idx == 2) d->stop_after_count = value;
            d->stop_after_mode_idx = h->index;
            d->stop_after_dirty = true;
            d->notice[0] = '\0';
            const bool numeric = stop_limit(h->index) != 0;
            dlg_focus_input(ui, numeric ? 0 : -1, win);
            if (numeric) {
                stop_show_value(d);
                p6_text_input_select_all(&d->inputs[0]);
            }
        }
        return true;
    case DACT_STOP_VAL_DEC:
    case DACT_STOP_VAL_INC: {
        const int value = stop_value(d);
        const int next = value + (h->action_id == DACT_STOP_VAL_INC ? 1 : -1);
        if (!value || next < 1 || next > stop_limit(d->stop_after_mode_idx)) return true;
        if (d->stop_after_mode_idx == 3) d->stop_after_minutes = next;
        else d->stop_after_count = next;
        d->stop_after_dirty = true;
        stop_show_value(d);
        return true;
    }
    case DACT_STOP_PRESET: {
        const int limit = stop_limit(d->stop_after_mode_idx);
        if (!limit || h->index < 1 || h->index > limit) return true;
        if (d->stop_after_mode_idx == 3) d->stop_after_minutes = h->index;
        else d->stop_after_count = h->index;
        d->stop_after_dirty = true;
        d->notice[0] = '\0';
        stop_show_value(d);
        dlg_focus_input(ui, 0, win);
        p6_text_input_select_all(&d->inputs[0]);
        return true;
    }
    case DACT_STOP_OK: {
        const int mode = d->stop_after_mode_idx;
        const int value = stop_value(d);
        if (mode < 0 || mode >= 6 || (mode == 0 && !(st && st->stop_after_active)) ||
            (stop_limit(mode) && !value)) return true;
        if (!mzt_ipc_stop_after_set_mode(ipc, STOP_COND_MODES[mode], value)) {
            cat_copy(d->notice, sizeof(d->notice), "Update failed");
            d->notice_is_error = true;
            return true;
        }
        mzt_dialogs_close(ui, win);
        return true;
    }

    /* 5. Artwork Cache */
    case DACT_ART_BUDGET_DEC: {
        int next = d->art_budget_mib <= 64 ? 0 : d->art_budget_mib - 64;
        if (next > 0 && next < 64) {
            next = 64;
        }
        return dlg_apply_art_budget(ui, ipc, next);
    }
    case DACT_ART_BUDGET_INC: {
        int next = d->art_budget_mib <= 0 ? 64 : d->art_budget_mib + 64;
        if (next > 16384) {
            next = 16384;
        }
        return dlg_apply_art_budget(ui, ipc, next);
    }
    case DACT_ART_BUDGET_RECOMMENDED:
        return dlg_apply_art_budget(ui, ipc, 0);
    case DACT_ART_CLEAR: {
        const bool connected = ipc != NULL && st != NULL &&
            (st->conn == MZT_CONN_CONNECTED || st->conn == MZT_CONN_DEMO);
        const bool requested = connected && mzt_ipc_artwork_cache_clear(ipc);
        if (requested) {
            d->pref_open_notice_rev = st->dialog_notice_rev;
            cat_copy(d->notice, sizeof(d->notice),
                     st->conn == MZT_CONN_DEMO ? "Artwork cache cleared." : "Clearing artwork cache...");
            d->notice_is_error = false;
        } else {
            cat_copy(d->notice, sizeof(d->notice), "Could not request artwork cleanup.");
            d->notice_is_error = true;
        }
        return true;
    }

    /* 6. Radio Customization */
    case DACT_RADIO_WEIGHT_SELECT: {
        d->radio_delete_pending = false;
        const bool same_row = (d->workflow_row == h->index);
        if (d->inputs[2].focused && d->workflow_row >= 0) {
            if (!radio_commit_weight_input(ui, ipc, win, true)) return true;
            if (same_row) return true;
        } else if (same_row && d->workflow_row >= 0) {
            radio_close_weight_editor(ui, win);
            return true;
        }
        const mzt_json *result = radio_profile_state(d, st);
        const mzt_json *spec = h->index >= 0 ? mzt_json_at(mzt_json_get(result, "weight_specs"), (size_t)h->index) : NULL;
        const mzt_json *profile = current_radio_workflow_profile(result);
        if (spec && profile) {
            d->workflow_row = h->index;
            cat_copy(d->radio_weight_profile, sizeof(d->radio_weight_profile), workflow_text(profile, "name"));
            const double value = mzt_json_num(mzt_json_get(mzt_json_get(profile, "weights"), workflow_text(spec, "key")), 0.0);
            d->radio_weight_origin = value;
            char text[32];
            snprintf(text, sizeof(text), "%.17g", value);
            (void)p6_text_input_set_text(&d->inputs[2], text);
            dlg_focus_input(ui, 2, win);
        }
        return true;
    }
    case DACT_RADIO_PROFILE_ACTION:
    case DACT_RADIO_WEIGHT:
    case DACT_RADIO_DECAY: {
        const mzt_json *result = radio_profile_state(d, st);
        const mzt_json *profile = current_radio_workflow_profile(result);
        char expected[1212], args[8192];
        if (h->action_id == DACT_RADIO_WEIGHT && h->aux == 0) {
            (void)radio_commit_weight_input(ui, ipc, win, true);
            return true;
        }
        if (h->action_id == DACT_RADIO_PROFILE_ACTION) {
            const char *const actions[] = {"create", "duplicate", "rename", "delete", "reset", "import", "export"};
            if (h->index < 0 || h->index >= (int)(sizeof(actions) / sizeof(actions[0]))) return true;
            radio_close_weight_editor(ui, win);
            if (h->index == 3 && !d->radio_delete_pending) {
                d->radio_delete_pending = true;
                return true;
            }
            d->radio_delete_pending = false;
            if (!workflow_button_ready(st) || profile == NULL ||
                !mzt_json_quote(workflow_text(profile, "name"), expected, sizeof(expected))) {
                cat_copy(d->notice, sizeof(d->notice), "Could not update radio profile.");
                d->notice_is_error = true;
                return true;
            }
            const char *command = "radio-profile-edit";
            if (h->index >= 5) {
                char path[6150];
                if (!mzt_json_quote(p6_text_input_text(&d->inputs[1]), path, sizeof(path))) return true;
                command = "radio-profile-exchange";
                snprintf(args, sizeof(args), "{\"action\":\"%s\",\"path\":%s}", actions[h->index], path);
            } else {
                char name[1212];
                if (!mzt_json_quote(p6_text_input_text(&d->inputs[0]), name, sizeof(name))) return true;
                snprintf(args, sizeof(args), "{\"action\":\"%s\",\"expected_profile\":%s,\"name\":%s}",
                         actions[h->index], expected, name);
            }
            if (h->index != 6) d->radio_action_profiles_serial = 0U;
            if (mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, command, args)) {
                d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
                d->notice[0] = '\0';
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not send radio profile action.");
                d->notice_is_error = true;
            }
            return true;
        }
        d->radio_delete_pending = false;
        if (!workflow_button_ready(st) || profile == NULL ||
            !mzt_json_quote(workflow_text(profile, "name"), expected, sizeof(expected))) return true;
        if (h->action_id == DACT_RADIO_WEIGHT) {
            if (d->inputs[2].focused) {
                p6_text_input_set_focused(&d->inputs[2], false, 0ULL);
                mzt_sync_text_input_mode(ui, win);
            }
            const mzt_json *spec = h->index >= 0
                ? mzt_json_at(mzt_json_get(result, "weight_specs"), (size_t)h->index) : NULL;
            if (spec == NULL) return true;
            const char *key = workflow_text(spec, "key");
            const double value = mzt_json_num(mzt_json_get(mzt_json_get(profile, "weights"), key), 0.0);
            const double minimum = mzt_json_num(mzt_json_get(spec, "minimum"), value);
            const double maximum = mzt_json_num(mzt_json_get(spec, "maximum"), value);
            const double stepped = round((value + 0.05 * (double)h->aux) * 10000.0) / 10000.0;
            const double next = fmin(maximum, fmax(minimum, stepped));
            if (fabs(next - value) <= 1e-9) return true;
            if (radio_send_weight_edit(d, ipc, st, workflow_text(profile, "name"), key, next) &&
                h->index == d->workflow_row) {
                char text[32];
                snprintf(text, sizeof(text), "%.17g", next);
                (void)p6_text_input_set_text(&d->inputs[2], text);
                d->radio_weight_origin = next;
            }
            return true;
        }
        const mzt_json *decay = mzt_json_get(profile, "session_decay");
        const char *const keys[] = {"start_after", "curve", "novelty_floor", "rating_floor"};
        if (h->index < 0 || h->index >= 4) return true;
        const char *key = keys[h->index];
        char value[32];
        if (h->index == 1) {
            const bool cur_exp = strcmp(workflow_text(decay, key), "exponential") == 0;
            const bool next_exp = h->aux == 1 ? false : (h->aux == 2 ? true : !cur_exp);
            if (next_exp == cur_exp) return true;
            snprintf(value, sizeof(value), "\"%s\"", next_exp ? "exponential" : "linear");
        } else if (h->index == 0) {
            const int64_t cur = mzt_json_i64(mzt_json_get(decay, key), 5);
            int64_t next = cur + (int64_t)h->aux;
            if (next < 1) next = 1;
            if (next > 1000) next = 1000;
            if (next == cur) return true;
            snprintf(value, sizeof(value), "%" PRId64, next);
        } else {
            const double cur = mzt_json_num(mzt_json_get(decay, key), h->index == 2 ? 0.1 : 0.2);
            const double stepped = round((cur + 0.05 * (double)h->aux) * 100.0) / 100.0;
            const double clamped = fmin(1.0, fmax(0.0, stepped));
            if (fabs(clamped - cur) <= 1e-9) return true;
            snprintf(value, sizeof(value), "%.8g", clamped);
        }
        snprintf(args, sizeof(args), "{\"action\":\"settings\",\"expected_profile\":%s,\"session_decay\":{\"%s\":%s}}",
                 expected, key, value);
        if (mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "radio-profile-edit", args)) {
            d->workflow_serial = st->workflows[MZT_WORKFLOW_ACTION].serial;
            d->notice[0] = '\0';
            d->notice_is_error = false;
        } else {
            cat_copy(d->notice, sizeof(d->notice), "Could not save session decay setting.");
            d->notice_is_error = true;
        }
        return true;
    }
    case DACT_RADIO_PROF_SEL:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->radio_cfg.profile_count) {
            const mzt_radio_profile *target = &st->radio_cfg.profiles[h->index];
            d->radio_delete_pending = false;
            if (target->active || strcmp(st->radio_cfg.active_profile, target->name) == 0) {
                return true;
            }
            radio_close_weight_editor(ui, win);
            d->radio_tuning_pending = false;
            d->radio_tuning_saw_stale = false;
            d->radio_tuning_refresh_needed = false;
            d->radio_action_profiles_serial = 0U;
            if (mzt_ipc_radio_profile_select(ipc, target->name)) {
                d->notice[0] = '\0';
                d->notice_is_error = false;
                if (st->conn == MZT_CONN_DEMO && st->radio_cfg.loaded) {
                    radio_sync_tuning_fields(d, &st->radio_cfg);
                }
            } else {
                cat_copy(d->notice, sizeof(d->notice), "Could not switch radio profile.");
                d->notice_is_error = true;
            }
        }
        return true;
    case DACT_RADIO_EXPL_DEC:
        return radio_commit_tuning(ui, ipc, d->radio_exploration - 5, d->radio_batch_size,
                                   d->radio_refill_threshold, d->radio_anchor_idx, d->radio_adventurous);
    case DACT_RADIO_EXPL_INC:
        return radio_commit_tuning(ui, ipc, d->radio_exploration + 5, d->radio_batch_size,
                                   d->radio_refill_threshold, d->radio_anchor_idx, d->radio_adventurous);
    case DACT_RADIO_BATCH_DEC:
        return radio_commit_tuning(ui, ipc, d->radio_exploration, d->radio_batch_size - 1,
                                   d->radio_refill_threshold, d->radio_anchor_idx, d->radio_adventurous);
    case DACT_RADIO_BATCH_INC:
        return radio_commit_tuning(ui, ipc, d->radio_exploration, d->radio_batch_size + 1,
                                   d->radio_refill_threshold, d->radio_anchor_idx, d->radio_adventurous);
    case DACT_RADIO_REFILL_DEC:
        return radio_commit_tuning(ui, ipc, d->radio_exploration, d->radio_batch_size,
                                   d->radio_refill_threshold - 1, d->radio_anchor_idx, d->radio_adventurous);
    case DACT_RADIO_REFILL_INC:
        return radio_commit_tuning(ui, ipc, d->radio_exploration, d->radio_batch_size,
                                   d->radio_refill_threshold + 1, d->radio_anchor_idx, d->radio_adventurous);
    case DACT_RADIO_ANCHOR_SEL:
        return radio_commit_tuning(ui, ipc, d->radio_exploration, d->radio_batch_size,
                                   d->radio_refill_threshold, h->index, d->radio_adventurous);
    case DACT_RADIO_ADVENTUROUS:
        return radio_commit_tuning(ui, ipc, d->radio_exploration, d->radio_batch_size,
                                   d->radio_refill_threshold, d->radio_anchor_idx, !d->radio_adventurous);
    case DACT_RADIO_RESET:
        return radio_commit_tuning(ui, ipc, 40, 20, 5, 0, false);
    case DACT_RADIO_UNDO:
    case DACT_RADIO_REDO:
        radio_close_weight_editor(ui, win);
        d->radio_delete_pending = false;
        d->radio_tuning_pending = false;
        d->radio_tuning_saw_stale = false;
        d->radio_tuning_refresh_needed = false;
        d->radio_action_profiles_serial = 0U;
        if (mzt_ipc_radio_profile_history(ipc, h->action_id == DACT_RADIO_REDO)) {
            d->notice[0] = '\0';
            d->notice_is_error = false;
        } else {
            cat_copy(d->notice, sizeof(d->notice),
                     h->action_id == DACT_RADIO_REDO ? "Could not redo radio change." : "Could not undo radio change.");
            d->notice_is_error = true;
        }
        return true;
    case DACT_LIBRARY_SHUFFLE_DEC:
    case DACT_LIBRARY_SHUFFLE_INC:
        return radio_commit_shuffle(ui, ipc,
                                    d->library_shuffle_percent + (h->action_id == DACT_LIBRARY_SHUFFLE_INC ? 5 : -5),
                                    d->radio_shuffle_percent);
    case DACT_RADIO_SHUFFLE_DEC:
    case DACT_RADIO_SHUFFLE_INC:
        return radio_commit_shuffle(ui, ipc, d->library_shuffle_percent,
                                    d->radio_shuffle_percent + (h->action_id == DACT_RADIO_SHUFFLE_INC ? 5 : -5));
    case DACT_RADIO_START:
        d->radio_delete_pending = false;
        if (ipc == NULL || !mzt_ipc_start_radio(ipc, st != NULL ? st->current_path : NULL)) {
            cat_copy(d->notice, sizeof(d->notice), "Could not start radio.");
            d->notice_is_error = true;
        } else {
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        return true;
    case DACT_RADIO_REFRESH:
        d->radio_delete_pending = false;
        if (ipc == NULL || !mzt_ipc_radio_refresh(ipc)) {
            cat_copy(d->notice, sizeof(d->notice), "Could not refresh radio.");
            d->notice_is_error = true;
        } else {
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        return true;
    case DACT_RADIO_STOP:
        d->radio_delete_pending = false;
        if (ipc == NULL || !mzt_ipc_stop_radio(ipc)) {
            cat_copy(d->notice, sizeof(d->notice), "Could not stop radio.");
            d->notice_is_error = true;
        } else {
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        return true;

    /* 7. Taste Profile */
    case DACT_TASTE_SEED_SEL:
        if (st != NULL && h->index >= 0 && (size_t)h->index < st->taste_profile.seed_count) {
            cat_copy(d->taste_selected_seed, sizeof(d->taste_selected_seed), st->taste_profile.seeds[h->index]);
        }
        return true;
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
            if (mzt_ipc_taste_profile_exclude(ipc, "add", TASTE_EXCL_KINDS[d->taste_excl_kind % 3], val))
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
    case DACT_TASTE_START_RADIO:
        if (d->taste_selected_seed[0]) (void)mzt_ipc_start_taste_radio(ipc, d->taste_selected_seed);
        else if (ipc != NULL) (void)mzt_ipc_start_radio(ipc, st != NULL ? st->current_path : NULL);
        return true;
    case DACT_TASTE_STOP_RADIO:
        if (ipc != NULL) (void)mzt_ipc_stop_radio(ipc);
        return true;

    case DACT_RANK_KIND:
        d->rank_add_kind = h->index;
        return true;
    case DACT_RANK_SELECT:
    case DACT_RANK_TOGGLE:
    case DACT_RANK_MOVE:
    case DACT_RANK_REMOVE:
    case DACT_RANK_ADD:
    case DACT_RANK_APPLY:
    case DACT_RANK_EXCLUDE_SCOPE:
    case DACT_RANK_EXCLUDE_ADD:
    case DACT_RANK_EXCLUDE_REMOVE:
        return dlg_edit_search_ranking(ui, h, ipc, win);

    /* 9. Genre Curation */
    case DACT_GENRE_TAB:
        d->genre_tab = h->index % 3;
        d->genre_add_open = false;
        d->selected_genre_idx = -1;
        d->scroll_y = 0.0;
        mzt_smooth_cancel(&d->smooth);
        mzt_dialogs_blur_inputs(ui);
        mzt_sync_text_input_mode(ui, win);
        return true;
    case DACT_GENRE_SELECT:
        d->selected_genre_idx = h->index;
        return true;
    case DACT_GENRE_HIDE_TOGGLE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->genre_count) {
            const mzt_genre_entry *ge = &st->genres[h->index];
            if (ge->hidden) (void)dlg_genre_unhide(ipc, ge);
            else (void)mzt_ipc_genre_curation_set(ipc, "hide", ge->name, NULL, true);
        }
        return true;
    case DACT_GENRE_ADD_TOGGLE:
        d->genre_add_open = !d->genre_add_open;
        if (d->genre_add_open) {
            if (st != NULL && d->selected_genre_idx >= 0 && (size_t)d->selected_genre_idx < st->genre_count) {
                (void)p6_text_input_set_text(&d->inputs[1], st->genres[d->selected_genre_idx].name);
            }
            dlg_focus_input(ui, 0, win);
        } else {
            mzt_dialogs_blur_inputs(ui);
        }
        return true;
    case DACT_GENRE_ALIAS_APPLY: {
        const char *src = p6_text_input_text(&d->inputs[1]);
        const char *target = p6_text_input_text(&d->inputs[0]);
        if (ipc != NULL && src[0] != '\0' && target[0] != '\0') {
            (void)mzt_ipc_genre_curation_set(ipc, "alias", src, target, false);
            (void)p6_text_input_clear(&d->inputs[0]);
            (void)p6_text_input_clear(&d->inputs[1]);
            d->genre_add_open = false;
        }
        return true;
    }
    case DACT_GENRE_REMOVE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->genre_count) {
            const mzt_genre_entry *ge = &st->genres[h->index];
            /* A removed row leaves the list, so the selection must not outlive it. */
            if (d->genre_tab == 1 ? dlg_genre_unhide(ipc, ge)
                                  : mzt_ipc_genre_curation_set(ipc, "unalias", ge->name, NULL, false)) {
                d->selected_genre_idx = -1;
            }
        }
        return true;
    case DACT_GENRE_RESET:
        /* Resetting removes every alias and ignored genre, so it takes a second press. */
        if (!d->genre_reset_pending) {
            d->genre_reset_pending = true;
            return true;
        }
        if (ipc != NULL && mzt_ipc_genre_curation_set(ipc, "reset", NULL, NULL, false)) d->selected_genre_idx = -1;
        d->genre_reset_pending = false;
        return true;

    /* 10. Audio Analysis */
    case DACT_ANALYSIS_POWER:
        if (h->index >= 0 && h->index < 3) {
            d->analysis_power = h->index;
        }
        return true;
    case DACT_ANALYSIS_START:
        if (ipc == NULL || !mzt_ipc_analysis_start(ipc, false, d->analysis_power)) {
            cat_copy(d->notice, sizeof(d->notice), "Could not start audio analysis.");
            d->notice_is_error = true;
        } else {
            if (st != NULL) {
                d->pref_open_notice_rev = st->dialog_notice_rev;
            }
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        return true;
    case DACT_ANALYSIS_FORCE:
        if (ipc == NULL || !mzt_ipc_analysis_start(ipc, true, d->analysis_power)) {
            cat_copy(d->notice, sizeof(d->notice), "Could not start audio analysis.");
            d->notice_is_error = true;
        } else {
            if (st != NULL) {
                d->pref_open_notice_rev = st->dialog_notice_rev;
            }
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        return true;
    case DACT_ANALYSIS_CANCEL:
        if (ipc == NULL || !mzt_ipc_analysis_cancel(ipc)) {
            cat_copy(d->notice, sizeof(d->notice), "Could not cancel audio analysis.");
            d->notice_is_error = true;
        } else {
            if (st != NULL) {
                d->pref_open_notice_rev = st->dialog_notice_rev;
            }
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        return true;

    /* 11. Semantic Search */
    case DACT_SEMANTIC_RUN:
        dlg_semantic_run(ui, ipc);
        return true;
    case DACT_SEMANTIC_SELECT:
        d->sem_selected_idx = h->index;
        return true;
    case DACT_SEMANTIC_PLAY:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->semantic.result_count) {
            (void)mzt_ipc_play_file(ipc, st->semantic.results[h->index].track.path);
        }
        return true;
    case DACT_SEMANTIC_PLAY_NEXT:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->semantic.result_count) {
            (void)mzt_ipc_queue_play_next_path(ipc, st->semantic.results[h->index].track.path);
        }
        return true;
    case DACT_SEMANTIC_ENQUEUE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->semantic.result_count) {
            (void)mzt_ipc_queue_append_path(ipc, st->semantic.results[h->index].track.path);
        }
        return true;

    /* 12. Checkpoint Restore & Recovery Folder */
    case DACT_CKPT_SELECT:
        d->ckpt_selected_idx = h->index;
        d->ckpt_accept_prefix = false;
        return true;
    case DACT_CKPT_PREFIX:
        d->ckpt_accept_prefix = !d->ckpt_accept_prefix;
        cat_copy(d->ckpt_accepted_through, sizeof(d->ckpt_accepted_through), d->ckpt_drawn_through);
        return true;
    case DACT_CKPT_SAVE_FOLDER: {
        const char *p = p6_text_input_text(&d->inputs[0]);
        if (p[0] != '\0' && ipc != NULL) (void)mzt_ipc_recovery_folder_set(ipc, p);
        return true;
    }
    case DACT_CKPT_VERIFY:
    case DACT_CKPT_RESTORE:
        if (ipc != NULL && st != NULL && h->index >= 0 && (size_t)h->index < st->checkpoint_count) {
            const mzt_checkpoint_entry *point = &st->checkpoints[h->index];
            if (strcmp(point->id, d->ckpt_drawn_id) != 0) return true;
            const char *destination = h->action_id == DACT_CKPT_VERIFY ? "" : p6_text_input_text(&d->inputs[1]);
            if (destination[0] == '\0' || (!point->no_listener && (!point->partial || d->ckpt_accept_prefix))) {
                (void)mzt_ipc_checkpoint_restore(ipc, point->id, point->path, destination,
                                                 point->partial && d->ckpt_accept_prefix, d->ckpt_accepted_through);
            }
        }
        return true;

    /* 13. Legacy Adoption */
    case DACT_OLDER_REMOVE:
        mzt_dialogs_confirm(ui, MZT_CONFIRM_REMOVE_OLDER, NULL, ipc, win);
        return true;
    case DACT_OLDER_COPY:
        if (st != NULL && SDL_SetClipboardText(st->older.go_back)) mzt_ui_set_notice(ui, "Command copied.");
        return true;
    case DACT_LIBRARY_OPEN_OLDER:
        if (!mzt_ipc_open_older_library(ipc))
            mzt_ui_set_notice_ex(ui, "The player did not answer. Try again.", true, false, 5000);
        return true;
    case DACT_LEGACY_RUN:
        if (ipc && st && st->legacy_adoption.loaded && st->legacy_adoption.adopted &&
            st->legacy_adoption.legacy_bridge && st->legacy_adoption.reconciliation_idle && !st->legacy_adoption.interrupted)
            (void)mzt_ipc_legacy_adoption_run(ipc, true, true);
        return true;

    /* 14. Link Roots */
    case DACT_LINK_SELECT:
        d->link_selected_idx = h->index;
        return true;
    case DACT_LINK_ADD_TOGGLE:
        ui->picker_epoch++;
        d->link_add_open = !d->link_add_open;
        if (d->link_add_open) dlg_focus_input(ui, 0, win);
        else mzt_dialogs_blur_inputs(ui);
        return true;
    case DACT_LINK_APPLY: {
        const char *old_p = p6_text_input_text(&d->inputs[0]);
        const char *new_p = p6_text_input_text(&d->inputs[1]);
        if (old_p[0] != '\0' && new_p[0] != '\0' && ipc != NULL) {
            if (mzt_ipc_library_link_roots_apply(ipc, old_p, new_p)) {
                d->link_add_open = false;
                cat_copy(d->notice, sizeof(d->notice), "Link root prefix submitted.");
                d->notice_is_error = false;
            } else {
                cat_copy(d->notice, sizeof(d->notice), "The player is not connected. Nothing was changed.");
                d->notice_is_error = true;
            }
        } else {
            cat_copy(d->notice, sizeof(d->notice), "Enter both source and target prefixes.");
            d->notice_is_error = true;
        }
        return true;
    }

    /* 15. Keybindings */
    case DACT_KB_TAB:
        d->kb_tab = h->index;
        d->kb_selected_action = 0;
        d->kb_find_key_mode = false;
        d->scroll_y = 0.0;
        mzt_smooth_cancel(&d->smooth);
        return true;
    case DACT_KB_PROFILE:
        if (h->aux >= 0 && h->aux < MZT_KB_SCOPE_COUNT) {
            const char *pnames[8];
            const char *plabels[8];
            int pcnt = mzt_kb_scope_profiles((mzt_kb_scope)h->aux, pnames, plabels, 8);
            if (h->index >= 0 && h->index < pcnt) {
                dlg_kb_profile(ui, (mzt_kb_scope)h->aux, pnames[h->index]);
            }
        }
        return true;
    case DACT_KB_SHOW_HINTS: {
        mzt_keybinds candidate = ui->kb;
        candidate.explorer_show_hints = !candidate.explorer_show_hints;
        (void)dlg_kb_commit(ui, &candidate);
        return true;
    }
    case DACT_KB_SELECT_ACTION:
        d->kb_selected_action = h->index;
        return true;
    case DACT_KB_FIND_KEY:
        d->kb_find_key_mode = !d->kb_find_key_mode;
        mzt_dialogs_blur_inputs(ui);
        mzt_sync_text_input_mode(ui, win);
        return true;
    case DACT_KB_REBIND:
        d->kb_capturing = true;
        d->kb_chord = h->aux != 0;
        d->kb_capture = (mzt_key_seq){0};
        d->kb_conflict_idx = -1;
        d->kb_reset_pending = false;
        d->kb_find_key_mode = false;
        d->rebinding_idx = h->index;
        mzt_dialogs_blur_inputs(ui);
        mzt_sync_text_input_mode(ui, win);
        return true;
    case DACT_KB_KEEP:
        dlg_kb_cancel_capture(d);
        return true;
    case DACT_KB_REASSIGN:
        if (d->kb_conflict_idx >= 0) {
            dlg_kb_assign(ui, true);
        }
        return true;
    case DACT_KB_UNBIND: {
        if (d->kb_tab < 0 || d->kb_tab >= MZT_KB_SCOPE_COUNT) {
            return true;
        }
        int acnt = 0;
        mzt_kb_scope scope = (mzt_kb_scope)d->kb_tab;
        const mzt_kb_action_def *defs = mzt_kb_scope_actions(scope, &acnt);
        if (h->index >= 0 && h->index < acnt && h->index == d->kb_selected_action) {
            const char *id = defs[h->index].id;
            mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
            int n = mzt_kb_effective_keys(&ui->kb, scope, id, keys, MZT_KB_MAX_KEYS_PER_ACTION);
            if (h->aux >= 0 && h->aux < n) {
                for (int i = h->aux + 1; i < n; ++i) {
                    keys[i - 1] = keys[i];
                }
                mzt_keybinds candidate = ui->kb;
                mzt_kb_set_action_override(&candidate, scope, id, keys, n - 1);
                (void)dlg_kb_commit(ui, &candidate);
            }
        }
        return true;
    }
    case DACT_KB_RESET_ACTION:
        d->kb_reset_pending = true;
        dlg_kb_assign(ui, false);
        return true;
    case DACT_KB_RESET_ALL:
        if (d->kb_tab >= 0 && d->kb_tab < MZT_KB_SCOPE_COUNT) {
            mzt_kb_scope scope = (mzt_kb_scope)d->kb_tab;
            if (!dlg_kb_scope_is_default(&ui->kb, scope)) {
                mzt_keybinds candidate = ui->kb;
                mzt_keybinds_reset_scope(&candidate, scope);
                (void)dlg_kb_commit(ui, &candidate);
            }
        }
        return true;
    case DACT_KB_FOCUS_ORDER_AUTO:
        if (mzt_kb_has_explicit_focus_order(&ui->kb)) {
            mzt_keybinds candidate = ui->kb;
            mzt_keybinds_reset_focus_order(&candidate);
            (void)dlg_kb_commit(ui, &candidate);
        }
        return true;

    /* 16. Import Playlist */
    case DACT_PL_EXACT_TOGGLE:
        d->pl_exact_only = !d->pl_exact_only;
        mzt_dialogs_playlist_query_changed(ui, ipc);
        return true;
    case DACT_PL_SOURCE:
        if (d->pl_source != (mzt_playlist_source)h->index) {
            d->pl_source = (mzt_playlist_source)h->index;
            (void)p6_text_input_set_text(&d->inputs[0], "");
            mzt_dialogs_playlist_query_changed(ui, ipc);
            dlg_focus_input(ui, 0, win);
        }
        return true;
    case DACT_PL_MATCH:
    case DACT_PL_IMPORT_RUN:
        return dlg_playlist_import(ui, ipc, h->action_id == DACT_PL_MATCH);
    case DACT_PL_CANDIDATE:
    case DACT_PL_NO_MATCH:
        d->pl_selection = h->index;
        (void)mzt_ipc_playlist_import_choice(ipc, (size_t)h->index, h->action_id == DACT_PL_NO_MATCH);
        return true;
    case DACT_PL_SELECT_TRACK:
    case DACT_PL_PICK_MATCH:
        d->pl_selection = h->index;
        return true;
    case DACT_PL_CHOOSE_TRACK:
    case DACT_PL_CLEAR_TRACK:
        return dlg_playlist_choose(ui, ipc, win, h->action_id == DACT_PL_CLEAR_TRACK);
    case DACT_PL_FORMAT:
        d->pl_format = h->index;
        return true;
    case DACT_PL_SHARING:
        d->pl_sharing = !d->pl_sharing;
        return true;
    case DACT_PL_OPERATION:
        return dlg_playlist_operation(ui, ipc, win);
    case DACT_PL_CLEAR_COMMENT: {
        const mzt_playlist_info *target = &d->pl_target;
        if (mzt_ipc_playlist_edit_comment(ipc, target->id, target->core_id, d->pl_item_id, d->pl_occurrence, "")) {
            mzt_dialogs_close(ui, win);
        } else {
            dlg_playlist_error(d, "Could not clear this comment.");
        }
        return true;
    }

    /* 17. Panel Order (immediate via workspace layout owner) */
    case DACT_PANEL_SELECT:
        if (h->index >= 0 && h->index < 4) {
            d->panel_selected_idx = h->index;
        }
        return true;
    case DACT_PANEL_UP:
        if (h->index > 0 && h->index < 4) {
            const mzt_layout_config prev = ui->layout;
            const int prev_sel = d->panel_selected_idx;
            int tmp = ui->layout.panel_order[h->index - 1];
            ui->layout.panel_order[h->index - 1] = ui->layout.panel_order[h->index];
            ui->layout.panel_order[h->index] = tmp;
            d->panel_selected_idx = h->index - 1;
            (void)dlg_panel_commit(ui, &prev, prev_sel);
        }
        return true;
    case DACT_PANEL_DOWN:
        if (h->index >= 0 && h->index < 3) {
            const mzt_layout_config prev = ui->layout;
            const int prev_sel = d->panel_selected_idx;
            int tmp = ui->layout.panel_order[h->index + 1];
            ui->layout.panel_order[h->index + 1] = ui->layout.panel_order[h->index];
            ui->layout.panel_order[h->index] = tmp;
            d->panel_selected_idx = h->index + 1;
            (void)dlg_panel_commit(ui, &prev, prev_sel);
        }
        return true;
    case DACT_PANEL_TOGGLE:
        if (h->index >= 0 && h->index < 4) {
            const mzt_layout_config prev = ui->layout;
            const int prev_sel = d->panel_selected_idx;
            if (h->index == 0) {
                ui->layout.show_artist_sidebar = !ui->layout.show_artist_sidebar;
            } else if (h->index == 1) {
                ui->layout.show_album_grid = !ui->layout.show_album_grid;
            } else if (h->index == 2) {
                ui->layout.show_tracks_pane = !ui->layout.show_tracks_pane;
            } else {
                ui->layout.show_right_sidebar = !ui->layout.show_right_sidebar;
            }
            (void)dlg_panel_commit(ui, &prev, prev_sel);
        }
        return true;
    case DACT_PANEL_RESET: {
        const mzt_layout_config prev = ui->layout;
        const int prev_sel = d->panel_selected_idx;
        for (int i = 0; i < 4; ++i) {
            ui->layout.panel_order[i] = i;
        }
        ui->layout.show_artist_sidebar = true;
        ui->layout.show_album_grid = true;
        ui->layout.show_tracks_pane = true;
        ui->layout.show_right_sidebar = true;
        d->panel_selected_idx = 0;
        (void)dlg_panel_commit(ui, &prev, prev_sel);
        return true;
    }

    /* 18. Responsive Column Options */
    case DACT_COL_TABLE_TAB:
        if (h->index >= 0 && (size_t)h->index < sizeof(column_tabs) / sizeof(column_tabs[0])) {
            d->col_table_view = column_tabs[h->index].view;
            d->col_selected_idx = 0;
        }
        return true;
    case DACT_COL_SELECT:
        d->col_selected_idx = h->index;
        return true;
    case DACT_COL_TOGGLE: {
        mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, d->col_table_view);
        if (tbl != NULL && h->index >= 0 && h->index < tbl->count && tbl->cols[h->index].kind != MZT_CK_TITLE) {
            const mzt_layout_config prev = ui->layout;
            const int prev_sel = d->col_selected_idx;
            tbl->cols[h->index].visible = !tbl->cols[h->index].visible;
            if (d->col_table_view == MZT_VIEW_LIBRARY && tbl->cols[h->index].kind == MZT_CK_COVER) {
                if (tbl->cols[h->index].visible && ui->layout.tracks_art_mode == MZT_ART_INLINE) {
                    ui->layout.tracks_art_mode = MZT_ART_BOTH;
                } else if (!tbl->cols[h->index].visible && ui->layout.tracks_art_mode == MZT_ART_BOTH) {
                    ui->layout.tracks_art_mode = MZT_ART_INLINE;
                }
            }
            (void)dlg_col_commit(ui, &prev, prev_sel);
        }
        return true;
    }
    case DACT_COL_UP:
    case DACT_COL_DOWN: {
        mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, d->col_table_view);
        int target = h->index + (h->action_id == DACT_COL_UP ? -1 : 1);
        const mzt_layout_config prev = ui->layout;
        const int prev_sel = d->col_selected_idx;
        if (tbl != NULL && mzt_col_table_swap(tbl, h->index, target)) {
            d->col_selected_idx = target;
            (void)dlg_col_commit(ui, &prev, prev_sel);
        }
        return true;
    }
    case DACT_COL_WIDTH_DEC:
    case DACT_COL_WIDTH_INC:
    case DACT_COL_MIN_DEC:
    case DACT_COL_MIN_INC: {
        mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, d->col_table_view);
        if (tbl != NULL && h->index >= 0 && h->index < tbl->count) {
            const mzt_layout_config prev = ui->layout;
            const int prev_sel = d->col_selected_idx;
            mzt_col_spec *cs = &tbl->cols[h->index];
            bool minimum = h->action_id == DACT_COL_MIN_DEC || h->action_id == DACT_COL_MIN_INC;
            bool increment = h->action_id == DACT_COL_WIDTH_INC || h->action_id == DACT_COL_MIN_INC;
            float *width = minimum ? &cs->min_width : &cs->baseline_width;
            *width = fmaxf(16.0f, *width + (increment ? 10.0f : -10.0f));
            (void)dlg_col_commit(ui, &prev, prev_sel);
        }
        return true;
    }
    case DACT_COL_RANK_DEC:
    case DACT_COL_RANK_INC: {
        mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, d->col_table_view);
        if (tbl == NULL || h->index < 0 || h->index >= tbl->count) return true;
        const char *key = tbl->cols[h->index].key;
        int rank = column_drop_rank(tbl, key);
        int direction = h->action_id == DACT_COL_RANK_DEC ? -1 : 1;
        const mzt_layout_config prev = ui->layout;
        const int prev_sel = d->col_selected_idx;
        if (rank < 0 && tbl->drop_order_count < MZT_MAX_TABLE_COLS) {
            rank = tbl->drop_order_count++;
            cat_copy(tbl->drop_order[rank], sizeof(tbl->drop_order[rank]), key);
        } else if (rank < 0 || rank + direction < 0 || rank + direction >= tbl->drop_order_count) {
            return true;
        }
        int target = rank + direction;
        if (target >= 0 && target < tbl->drop_order_count) {
            cat_copy(tbl->drop_order[rank], sizeof(tbl->drop_order[rank]), tbl->drop_order[target]);
            cat_copy(tbl->drop_order[target], sizeof(tbl->drop_order[target]), key);
        }
        (void)dlg_col_commit(ui, &prev, prev_sel);
        return true;
    }
    case DACT_COL_PRIO_SEL: {
        mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, d->col_table_view);
        if (tbl != NULL && h->aux >= 0 && h->aux < tbl->count && h->index >= 0 && h->index < 3) {
            const mzt_layout_config prev = ui->layout;
            const int prev_sel = d->col_selected_idx;
            tbl->cols[h->aux].priority = (mzt_col_priority)h->index;
            (void)dlg_col_commit(ui, &prev, prev_sel);
        }
        return true;
    }
    case DACT_COL_ART_SEP: {
        const mzt_layout_config prev = ui->layout;
        const int prev_sel = d->col_selected_idx;
        bool has_sep = (ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
        bool has_inl = (ui->layout.tracks_art_mode == MZT_ART_INLINE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
        has_sep = !has_sep;
        if (!has_sep && !has_inl) has_inl = true;
        ui->layout.tracks_art_mode = (has_sep && has_inl) ? MZT_ART_BOTH : (has_sep ? MZT_ART_SEPARATE : MZT_ART_INLINE);
        dlg_col_sync_art_mode_to_cover(ui);
        (void)dlg_col_commit(ui, &prev, prev_sel);
        return true;
    }
    case DACT_COL_ART_INLINE: {
        const mzt_layout_config prev = ui->layout;
        const int prev_sel = d->col_selected_idx;
        bool has_sep = (ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
        bool has_inl = (ui->layout.tracks_art_mode == MZT_ART_INLINE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
        has_inl = !has_inl;
        if (!has_sep && !has_inl) has_sep = true;
        ui->layout.tracks_art_mode = (has_sep && has_inl) ? MZT_ART_BOTH : (has_sep ? MZT_ART_SEPARATE : MZT_ART_INLINE);
        dlg_col_sync_art_mode_to_cover(ui);
        (void)dlg_col_commit(ui, &prev, prev_sel);
        return true;
    }
    case DACT_COL_RESET: {
        const mzt_layout_config prev = ui->layout;
        const int prev_sel = d->col_selected_idx;
        mzt_ui_reset_col_table_for_view(ui, d->col_table_view);
        if (d->col_table_view == MZT_VIEW_LIBRARY) {
            ui->layout.tracks_art_mode = MZT_ART_SEPARATE;
            ui->layout.tracks_art_fit = MZT_ART_FIT;
            dlg_col_sync_art_mode_to_cover(ui);
        }
        d->col_selected_idx = 0;
        (void)dlg_col_commit(ui, &prev, prev_sel);
        return true;
    }

    /* 19. Playback Resume */
    case DACT_RESUME_TOGGLE_SAVE:
        return dlg_apply_playback_resume(ui, ipc, !d->resume_save_pos, d->resume_restore_startup,
                                         d->resume_unlimited, d->resume_limits);
    case DACT_RESUME_TOGGLE_START:
        return dlg_apply_playback_resume(ui, ipc, d->resume_save_pos, !d->resume_restore_startup,
                                         d->resume_unlimited, d->resume_limits);
    case DACT_RESUME_APPLY:
        if (ipc == NULL || !mzt_ipc_playback_resume_apply(ipc, "resume")) {
            cat_copy(d->notice, sizeof(d->notice), "Failed to resume saved playback.");
            d->notice_is_error = true;
            return true;
        }
        mzt_dialogs_close(ui, win);
        return true;
    case DACT_RESUME_DISMISS:
        if (ipc == NULL || !mzt_ipc_playback_resume_apply(ipc, "dismiss")) {
            cat_copy(d->notice, sizeof(d->notice), "Failed to dismiss saved playback.");
            d->notice_is_error = true;
            return true;
        }
        mzt_dialogs_close(ui, win);
        return true;

    /* 20. Scrobbler Credentials */
    case DACT_SCROB_STORAGE_SEL:
        d->scrob_storage_idx = h->index % 3;
        return true;
    case DACT_SCROB_MOVE: {
        char id[580], args[660];
        bool sent = d->workflow_serial == 0U && mzt_json_quote(d->scrob_edit_id, id, sizeof(id));
        if (sent) {
            snprintf(args, sizeof(args), "{\"id\":%s,\"action\":\"move\",\"backend\":\"passphrase\"}", id);
            sent = mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "scrobbler-credential-action", args) &&
                   st != NULL && st->conn == MZT_CONN_CONNECTED;
        }
        if (sent) scrob_wait(d, st, MZT_SCROB_REQUEST_MOVE);
        cat_copy(d->notice, sizeof(d->notice), sent ? "Moving..." : "Could not move this sign-in.");
        d->notice_is_error = !sent;
        return true;
    }
    case DACT_SCROB_KIND_SEL:
        if (h->index == d->scrob_kind_idx) return true;
        /* A request on its way, and the destination it adds, keep their service. */
        if (d->scrob_request != MZT_SCROB_REQUEST_NONE || d->scrob_edit_mode) return true;
        p6_password_clear(&d->scrob_api_secret_pw);
        p6_password_clear(&d->scrob_token_pw);
        d->scrob_kind_idx = h->index;
        (void)p6_text_input_set_text(&d->inputs[1], SCROB_KIND_DEFAULTS[d->scrob_kind_idx]);
        return true;
    case DACT_SCROB_REVEAL:
        d->scrob_token_reveal = !d->scrob_token_reveal;
        p6_password_set_reveal(&d->scrob_token_pw, d->scrob_token_reveal);
        return true;
    case DACT_SCROB_LASTFM_AUTH:
        if (ipc != NULL) {
            (void)mzt_ipc_scrobbler_lastfm_auth_begin(ipc, SCROB_BACKENDS[scrob_storage(d, st)]);
            char url[512] = "";
            mzt_ipc_scrobbler_take_auth_url(ipc, url, sizeof(url));
            if (url[0] != '\0') (void)SDL_OpenURL(url);
            cat_copy(d->notice, sizeof(d->notice), "Requested Last.fm sign-in URL.");
            d->notice_is_error = false;
        }
        return true;
    case DACT_SCROB_VAULT_CREATE:
    case DACT_SCROB_VAULT_UNLOCK:
        return dlg_open_scrobble_vault(ui, ipc, win, h->action_id == DACT_SCROB_VAULT_CREATE);
    case DACT_SCROB_VAULT_LOCK:
        if (ipc != NULL) (void)mzt_ipc_ext_vault_lock(ipc);
        return true;
    case DACT_SCROB_DISCONNECT:
        if (d->scrob_request != MZT_SCROB_REQUEST_NONE) return true;
        if (ipc != NULL && d->scrob_edit_mode && d->scrob_edit_id[0] != '\0') {
            char id[580], args[640];
            bool sent = mzt_json_quote(d->scrob_edit_id, id, sizeof(id));
            if (sent) {
                /* The player removes the Last.fm account name itself and refuses other fields here. */
                snprintf(args, sizeof(args), "{\"id\":%s%s,\"disconnect\":true}", id,
                         dlg_scrobble_is_lastfm(d) ? "" : ",\"username\":\"\"");
                sent = mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "scrobbler-credentials-set", args) &&
                       st != NULL && st->conn == MZT_CONN_CONNECTED;
            }
            if (sent) scrob_wait(d, st, MZT_SCROB_REQUEST_DISCONNECT);
            cat_copy(d->notice, sizeof(d->notice), sent ? "Disconnecting..." : "Could not disconnect this scrobbler.");
            d->notice_is_error = !sent;
        }
        return true;
    case DACT_SCROB_REFRESH:
        if (ipc != NULL) (void)mzt_ipc_fetch_scrobblers(ipc);
        return true;
    case DACT_SCROB_UNENCRYPTED:
        dlg_submit_scrobble_creds(ui, scrob_needs_consent(d), ipc, win);
        return true;
    case DACT_SCROB_SUBMIT:
        dlg_submit_scrobble_creds(ui, false, ipc, win);
        return true;

    case DACT_PL_SUBTITLE:
        if (h->index >= 0 && h->index < MZT_PL_SUBTITLE_COUNT)
            (void)dlg_save_playlist_display(ui, (mzt_playlist_subtitle)h->index, ui->layout.playlist_date_format);
        return true;

    /* 21. Track Info Settings (immediate via workspace layout owner) */
    case DACT_TI_ALIGN:
        if (h->index >= 0 && h->index < 3) {
            const mzt_layout_config prev = ui->layout;
            cat_copy(ui->layout.ti_align, sizeof(ui->layout.ti_align), TI_ALIGN_KEYS[h->index]);
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_SPACING_DEC:
        if (ui->layout.ti_line_spacing > 0) {
            const mzt_layout_config prev = ui->layout;
            ui->layout.ti_line_spacing--;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_SPACING_INC:
        if (ui->layout.ti_line_spacing < 12) {
            const mzt_layout_config prev = ui->layout;
            ui->layout.ti_line_spacing++;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_VERT_SEL: {
        const mzt_layout_config prev = ui->layout;
        cat_copy(ui->layout.ti_vert_align, sizeof(ui->layout.ti_vert_align), TI_VERT_KEYS[h->index % 3]);
        (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                            d->ti_selected_field, d->ti_selected_meta, false);
        return true;
    }
    case DACT_TI_OVERFLOW_SEL: {
        const mzt_layout_config prev = ui->layout;
        const bool prev_allow = ui->allow_legacy_overflow;
        ui->layout.ti_overflow_scroll = (h->index != 0);
        ui->allow_legacy_overflow = false;
        (void)dlg_ti_commit(ui, &prev, prev_allow, d->ti_selected_field, d->ti_selected_meta, false);
        return true;
    }
    case DACT_TI_FIELD_SELECT:
        if (h->index >= 0 && h->index < 6) {
            d->ti_selected_field = h->index;
        }
        return true;
    case DACT_TI_FIELD_TOGGLE:
        if (h->index >= 0 && h->index < 6) {
            const mzt_layout_config prev = ui->layout;
            ui->layout.ti_field_visible[h->index] = !ui->layout.ti_field_visible[h->index];
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_FIELD_UP:
        if (h->index > 0 && h->index < 6) {
            const mzt_layout_config prev = ui->layout;
            const int prev_field = d->ti_selected_field;
            int tmp = ui->layout.ti_field_order[h->index - 1];
            ui->layout.ti_field_order[h->index - 1] = ui->layout.ti_field_order[h->index];
            ui->layout.ti_field_order[h->index] = tmp;
            d->ti_selected_field = h->index - 1;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                prev_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_FIELD_DOWN:
        if (h->index >= 0 && h->index < 5) {
            const mzt_layout_config prev = ui->layout;
            const int prev_field = d->ti_selected_field;
            int tmp = ui->layout.ti_field_order[h->index + 1];
            ui->layout.ti_field_order[h->index + 1] = ui->layout.ti_field_order[h->index];
            ui->layout.ti_field_order[h->index] = tmp;
            d->ti_selected_field = h->index + 1;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                prev_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_OPACITY_DEC:
        if (h->index >= 0 && h->index < 6) {
            const mzt_layout_config prev = ui->layout;
            int val = ui->layout.ti_field_opacity[h->index] - 5;
            if (val < 10) val = 10;
            ui->layout.ti_field_opacity[h->index] = val;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_OPACITY_INC:
        if (h->index >= 0 && h->index < 6) {
            const mzt_layout_config prev = ui->layout;
            int val = ui->layout.ti_field_opacity[h->index] + 5;
            if (val > 100) val = 100;
            ui->layout.ti_field_opacity[h->index] = val;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_SIZE_DEC:
        if (h->index >= 0 && h->index < 6 && ui->layout.ti_field_size[h->index] > -4) {
            const mzt_layout_config prev = ui->layout;
            ui->layout.ti_field_size[h->index]--;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_SIZE_INC:
        if (h->index >= 0 && h->index < 6 && ui->layout.ti_field_size[h->index] < 6) {
            const mzt_layout_config prev = ui->layout;
            ui->layout.ti_field_size[h->index]++;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_META_SELECT:
        if (h->index >= 0 && h->index < MZT_TI_META_COUNT) {
            d->ti_selected_meta = h->index;
        }
        return true;
    case DACT_TI_META_TOGGLE:
        if (h->index >= 0 && h->index < MZT_TI_META_COUNT) {
            const mzt_layout_config prev = ui->layout;
            ui->layout.ti_meta_visible[h->index] = !ui->layout.ti_meta_visible[h->index];
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_META_WHEN_SEL:
        if (h->aux >= 0 && h->aux < MZT_TI_META_COUNT) {
            const mzt_layout_config prev = ui->layout;
            ui->layout.ti_meta_when[h->aux] = h->index % 3;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_LINE_MODE: {
        const mzt_layout_config prev = ui->layout;
        if (h->aux == 1) {
            ui->layout.ti_line_justify = false;
        } else if (h->aux == 2) {
            ui->layout.ti_line_justify = true;
        } else {
            ui->layout.ti_line_justify = !ui->layout.ti_line_justify;
        }
        (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                            d->ti_selected_field, d->ti_selected_meta, false);
        return true;
    }
    case DACT_TI_META_MOVE: {
        const int from = d->ti_selected_meta;
        const int to = from + h->aux;
        if (from >= 0 && from < MZT_TI_META_COUNT && to >= 0 && to < MZT_TI_META_COUNT) {
            const mzt_layout_config prev = ui->layout;
            const int prev_meta = d->ti_selected_meta;
            const int field = ui->layout.ti_meta_order[from];
            ui->layout.ti_meta_order[from] = ui->layout.ti_meta_order[to];
            ui->layout.ti_meta_order[to] = field;
            d->ti_selected_meta = to;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, prev_meta, false);
        }
        return true;
    }
    case DACT_TI_ITEM_SP_DEC:
        if (ui->layout.ti_item_spacing > 0) {
            const mzt_layout_config prev = ui->layout;
            ui->layout.ti_item_spacing--;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_ITEM_SP_INC:
        if (ui->layout.ti_item_spacing < 12) {
            const mzt_layout_config prev = ui->layout;
            ui->layout.ti_item_spacing++;
            (void)dlg_ti_commit(ui, &prev, ui->allow_legacy_overflow,
                                d->ti_selected_field, d->ti_selected_meta, false);
        }
        return true;
    case DACT_TI_RESET: {
        static const int DEF_TI_OP[6] = {90, 55, 55, 42, 42, 36};
        static const int DEF_TI_SZ[6] = {1, 0, 0, 0, 0, -1};
        const mzt_layout_config prev = ui->layout;
        const bool prev_allow = ui->allow_legacy_overflow;
        cat_copy(ui->layout.ti_align, sizeof(ui->layout.ti_align), "left");
        cat_copy(ui->layout.ti_vert_align, sizeof(ui->layout.ti_vert_align), "top");
        ui->layout.ti_line_spacing = 2;
        ui->layout.ti_overflow_scroll = true;
        ui->allow_legacy_overflow = false;
        ui->layout.ti_line_justify = false;
        cat_copy(ui->layout.ti_separator, sizeof(ui->layout.ti_separator), " · ");
        ui->layout.ti_item_spacing = 1;
        for (int i = 0; i < 6; ++i) {
            ui->layout.ti_field_order[i] = i;
            ui->layout.ti_field_visible[i] = true;
            ui->layout.ti_field_opacity[i] = DEF_TI_OP[i];
            ui->layout.ti_field_size[i] = DEF_TI_SZ[i];
        }
        for (int i = 0; i < MZT_TI_META_COUNT; ++i) {
            ui->layout.ti_meta_order[i] = i;
            ui->layout.ti_meta_visible[i] = (i < 3);
            ui->layout.ti_meta_when[i] = 0;
        }
        (void)dlg_ti_commit(ui, &prev, prev_allow, d->ti_selected_field, d->ti_selected_meta, true);
        return true;
    }

    default:
        return false;
    }
}

bool mzt_dialogs_handle_pointer_down(mzt_ui *ui, float mx, float my, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    mzt_dialog_state *d = &ui->dlg;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;

    /* Open combo popover intercepts ALL clicks while open */
    if (d->combo.open) {
        if (d->combo.max_scroll > 0.5 &&
            mzt_overlay_sb_mouse_down(&d->combo.sb, &d->combo.smooth, &d->combo.scroll_y, mx, my)) {
            return true;
        }
        if (mzt_point_in_box(mx, my, &d->combo.rect)) {
            float top_y = d->combo.rect.y + 4.0f;
            float bot_y = d->combo.rect.y + d->combo.rect.height - 4.0f;
            if (my >= top_y && my < bot_y) {
                int row = (int)floorf((my - top_y + (float)d->combo.scroll_y) / 26.0f);
                if (row >= 0 && row < d->combo.count) {
                    mzt_dlg_hit pick = {
                        .kind = MZT_DHIT_COMBO,
                        .rect = d->combo.rect,
                        .action_id = d->combo.action_id,
                        .index = d->combo.values[row],
                        .aux = d->combo.action_aux,
                    };
                    mzt_smooth_cancel(&d->combo.smooth);
                    d->combo.open = false;
                    d->combo.sb.dragging = false;
                    (void)dlg_execute_action(ui, &pick, mx, ipc, win);
                    return true;
                }
            }
            return true;
        }
        mzt_smooth_cancel(&d->combo.smooth);
        d->combo.open = false;
        d->combo.sb.dragging = false;
        return true;
    }

    if (d->active == MZT_DLG_PLAYLIST_METADATA && d->inputs[0].focused) {
        bool inside = false;
        for (int i = 0; i < d->hit_count; ++i)
            if (d->hits[i].kind == MZT_DHIT_TEXT_INPUT && mzt_point_in_box(mx, my, &d->hits[i].rect))
                inside = true;
        if (!inside && !dlg_save_playlist_date(ui, win)) return true;
    }

    /* Backdrop click closes modal cleanly (and scrubs any secret). */
    if (!mzt_point_in_box(mx, my, &d->card_rect)) {
        mzt_dialogs_close(ui, win);
        return true;
    }

    /* Overlay scrollbar drag */
    if (d->max_scroll > 0.5 && mzt_overlay_sb_mouse_down(&d->sb, &d->smooth, &d->scroll_y, mx, my)) {
        return true;
    }

    if (d->editor) d->editor_focus = d->editor->focus_op = -1;

    /* Reverse iterate dynamic hit table so top-most controls win */
    for (int i = d->hit_count - 1; i >= 0; --i) {
        const mzt_dlg_hit *h = &d->hits[i];
        if (h->kind == MZT_DHIT_NONE || !mzt_point_in_box(mx, my, &h->rect)) continue;
        if (h->kind == MZT_DHIT_CLOSE) {
            mzt_dialogs_close(ui, win);
            return true;
        }
        mzt_dlg_hit hit = *h;
        if (d->active == MZT_DLG_KEYBINDINGS) {
            if (d->kb_conflict_idx >= 0 && hit.action_id != DACT_KB_REASSIGN && hit.action_id != DACT_KB_KEEP) {
                return true;
            }
            if (hit.action_id != DACT_KB_REASSIGN &&
                (d->kb_capturing || d->kb_conflict_idx >= 0 || d->kb_reset_pending || d->kb_capture.count > 0U)) {
                dlg_kb_cancel_capture(d);
            }
            if (hit.action_id != DACT_KB_FIND_KEY) {
                d->kb_find_key_mode = false;
            }
            d->notice[0] = '\0';
            d->notice_is_error = false;
        }
        if (hit.kind == MZT_DHIT_COMBO) {
            if (d->active == MZT_DLG_PLAYLIST_METADATA || d->active == MZT_DLG_TRACK_INFO_CFG ||
                (d->active == MZT_DLG_RANKING && d->inputs[0].focused)) {
                dlg_focus_input(ui, -1, win);
            }
            if (d->active == MZT_DLG_RADIO_CUSTOM && d->inputs[2].focused)
                (void)radio_commit_weight_input(ui, ipc, win, false);
            dlg_open_combo(ui, &hit, st);
            return true;
        }
        if (hit.kind == MZT_DHIT_TEXT_INPUT && hit.index >= 0 && hit.index < 3) {
            if (d->active == MZT_DLG_RADIO_CUSTOM && d->inputs[2].focused && hit.index != 2) {
                (void)radio_commit_weight_input(ui, ipc, win, false);
            }
            if (d->active == MZT_DLG_STOP_AFTER) d->stop_after_dirty = true;
            dlg_focus_input(ui, hit.index, win);
            gishur_box tb = d->input_boxes[hit.index];
            if (tb.width > 1.0f) {
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                (void)p6_text_input_mouse_down(&d->inputs[hit.index], mx - tb.x, tb.width, shift,
                                               (uint64_t)dlg_now_ms(), &geom);
            }
            return true;
        }
        if (hit.kind == MZT_DHIT_PW_INPUT) {
            dlg_focus_input(ui, hit.index, win);
            return true;
        }
        if (d->active == MZT_DLG_RADIO_CUSTOM && d->inputs[2].focused &&
            hit.action_id != DACT_RADIO_WEIGHT_SELECT &&
            hit.action_id != DACT_RADIO_WEIGHT &&
            hit.action_id != DACT_RADIO_UNDO &&
            hit.action_id != DACT_RADIO_REDO &&
            hit.action_id != DACT_RADIO_PROF_SEL &&
            hit.action_id != DACT_RADIO_PROFILE_ACTION) {
            (void)radio_commit_weight_input(ui, ipc, win, false);
        }
        if (d->active == MZT_DLG_TRACK_INFO_CFG && d->inputs[0].focused) {
            if (hit.action_id == DACT_TI_RESET) {
                dlg_blur_inputs_raw(ui);
                mzt_sync_text_input_mode(ui, win);
            } else {
                dlg_focus_input(ui, -1, win);
            }
        }
        return dlg_execute_action(ui, &hit, mx, ipc, win);
    }

    d->pb_info_tooltip_open = false;
    if (d->active == MZT_DLG_RADIO_CUSTOM && d->inputs[2].focused) {
        (void)radio_commit_weight_input(ui, ipc, win, false);
    }
    mzt_dialogs_blur_inputs(ui);
    mzt_sync_text_input_mode(ui, win);
    return true;
}

bool mzt_dialogs_handle_mouse_move(mzt_ui *ui, float mx, float my, bool lmb_held) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    mzt_dialog_state *d = &ui->dlg;
    if (d->combo.open) {
        bool c_redraw = false;
        if (d->combo.sb.dragging) {
            if (!lmb_held) {
                d->combo.sb.dragging = false;
                d->combo.sb.hovered = false;
            } else {
                (void)mzt_overlay_sb_mouse_move(&d->combo.sb, &d->combo.smooth, &d->combo.scroll_y, mx, my, true, &c_redraw);
                return true;
            }
        }
        if (d->combo.max_scroll > 0.5) {
            (void)mzt_overlay_sb_mouse_move(&d->combo.sb, &d->combo.smooth, &d->combo.scroll_y, mx, my, false, &c_redraw);
        }
        if (mzt_point_in_box(mx, my, &d->combo.rect)) {
            float top_y = d->combo.rect.y + 4.0f;
            float bot_y = d->combo.rect.y + d->combo.rect.height - 4.0f;
            if (my >= top_y && my < bot_y) {
                int row = (int)floorf((my - top_y + (float)d->combo.scroll_y) / 26.0f);
                if (row >= 0 && row < d->combo.count && row != d->combo.hover_idx) {
                    d->combo.hover_idx = row;
                    c_redraw = true;
                }
            }
        }
        return c_redraw;
    }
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
    if (ui->dlg.combo.sb.dragging) {
        (void)mzt_overlay_sb_mouse_up(&ui->dlg.combo.sb);
        handled = true;
    }
    if (ui->dlg.sb.dragging) {
        (void)mzt_overlay_sb_mouse_up(&ui->dlg.sb);
        handled = true;
    }
    for (int i = 0; i < 3; ++i) {
        if (p6_text_input_mouse_up(&ui->dlg.inputs[i])) {
            handled = true;
        }
    }
    return handled;
}

bool mzt_dialogs_handle_wheel(mzt_ui *ui, float mx, float my, double delta_px,
                              bool immediate, double now_ms) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    mzt_dialog_state *d = &ui->dlg;
    if (d->combo.open) {
        if (mzt_point_in_box(mx, my, &d->combo.rect) && !d->combo.sb.dragging) {
            (void)mzt_smooth_apply_wheel(&d->combo.smooth, &d->combo.scroll_y,
                                         delta_px, immediate, d->combo.max_scroll, now_ms);
            dlg_combo_track_pointer(&d->combo, mx, my);
        }
        return true;
    }
    if (d->pl_last_first > 0 && mzt_point_in_box(mx, my, &d->pl_list)) {
        const double row_h = (double)dlg_pl_row_height(d);
        const int step = (int)ceil(fabs(delta_px) / row_h);
        const int next = d->pl_first + (delta_px < 0.0 ? -step : step);
        d->pl_first = next < 0 ? 0 : next > d->pl_last_first ? d->pl_last_first : next;
        return true;
    }
    if (mzt_point_in_box(mx, my, &d->card_rect) && !d->sb.dragging) {
        (void)mzt_smooth_apply_wheel(&d->smooth, &d->scroll_y, delta_px, immediate, d->max_scroll, now_ms);
    }
    return true;
}

bool mzt_dialogs_handle_text_input(mzt_ui *ui, const char *utf8, size_t len) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE || utf8 == NULL || len == 0U) return false;
    mzt_dialog_state *d = &ui->dlg;
    if (d->combo.open) return true;
    if (d->active == MZT_DLG_KEYBINDINGS &&
        (d->kb_capturing || d->kb_conflict_idx >= 0 || d->kb_find_key_mode)) {
        return true;
    }
    if (dlg_playlist_multiline_focused(d)) {
        const size_t caret = d->pl_text.caret;
        return dlg_playlist_multiline_edit(d, caret, caret, utf8, len);
    }
    p6_password_field *pw = dlg_password_field(d, dlg_password_focused(d));
    if ((d->active == MZT_DLG_SCROBBLE_CREDS || d->active == MZT_DLG_MPD_CONFIG) && pw != NULL) {
        p6_status ps = p6_password_insert_utf8(pw, utf8, len);
        if (ps == P6_OK && pw != &d->scrob_vault_pass_pw) d->scrob_secret_edited = true;
        if (ps == P6_ERR_NO_CAPACITY) {
            cat_copy(d->notice, sizeof(d->notice), "Protected field is full.");
            d->notice_is_error = true;
        }
        return true;
    }
    if (d->active == MZT_DLG_PLAYLIST_ACTION && d->pl_action == MZT_PLAYLIST_DIALOG_EDIT_COMMENT &&
        d->comment_truncated) {
        return true;
    }
    for (int i = 0; i < 3; ++i) {
        if (d->inputs[i].focused) {
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            float vw_in = d->input_boxes[i].width > 1.0f ? d->input_boxes[i].width : 320.0f;
            bool changed = p6_text_input_insert_utf8(&d->inputs[i], utf8, len, (uint64_t)dlg_now_ms(), vw_in, &geom);
            if (changed && d->active == MZT_DLG_STOP_AFTER) d->stop_after_dirty = true;
            if (changed && d->active == MZT_DLG_RANKING) dlg_ranking_on_input_changed(d, i);
            if (changed && d->active == MZT_DLG_AUDIO_ANALYSIS && i == 0) {
                d->analysis_provider_dirty =
                    strcmp(p6_text_input_text(&d->inputs[0]), d->analysis_provider_path) != 0;
            }
            return changed;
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

static bool rdlg_handle_focused_key(mzt_ui *ui, int slot, SDL_Keycode key, SDL_Keymod mod,
                                    mzt_ipc *ipc, SDL_Window *win) {
    const mzt_dialog_state *d = &ui->dlg;
    if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
        if (d->active == MZT_DLG_RADIO_CUSTOM && slot == 2 && d->workflow_row >= 0) {
            (void)radio_commit_weight_input(ui, ipc, win, true);
            return true;
        }
        if (d->active == MZT_DLG_AUDIO_ANALYSIS && slot == 0) {
            const mzt_dlg_hit hit = {.action_id = DACT_SEMANTIC_PROVIDER, .index = 0, .aux = 0};
            return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
        }
        if (d->active == MZT_DLG_TRACK_INFO_CFG && slot == 0) {
            if (dlg_ti_commit_separator(ui)) {
                dlg_blur_inputs_raw(ui);
                mzt_sync_text_input_mode(ui, win);
            }
            return true;
        }
        return false;
    }
    if (key == SDLK_TAB && d->active == MZT_DLG_TRACK_INFO_CFG && slot == 0) {
        dlg_focus_input(ui, -1, win);
        return true;
    }
    if (key == SDLK_TAB && d->active == MZT_DLG_RADIO_CUSTOM) {
        if (slot == 2 && d->workflow_row >= 0) {
            if (!radio_commit_weight_input(ui, ipc, win, true)) return true;
            dlg_focus_input(ui, (mod & SDL_KMOD_SHIFT) ? 1 : 0, win);
            return true;
        }
        int slots = d->workflow_row >= 0 ? 3 : 2;
        int next = (mod & SDL_KMOD_SHIFT) ? ((slot + slots - 1) % slots) : ((slot + 1) % slots);
        dlg_focus_input(ui, next, win);
        return true;
    }
    return false;
}

bool mzt_dialogs_handle_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ui->dlg.active == MZT_DLG_NONE) return false;
    mzt_dialog_state *d = &ui->dlg;

    /* Combo popover keyboard navigation */
    if (d->combo.open) {
        if (key == SDLK_ESCAPE) {
            mzt_smooth_cancel(&d->combo.smooth);
            d->combo.open = false;
            d->combo.sb.dragging = false;
            return true;
        }
        if (key == SDLK_UP && d->combo.count > 0) {
            d->combo.hover_idx = (d->combo.hover_idx > 0) ? (d->combo.hover_idx - 1) : (d->combo.count - 1);
            dlg_combo_ensure_visible(&d->combo, d->combo.hover_idx);
            return true;
        }
        if (key == SDLK_DOWN && d->combo.count > 0) {
            d->combo.hover_idx = (d->combo.hover_idx + 1) % d->combo.count;
            dlg_combo_ensure_visible(&d->combo, d->combo.hover_idx);
            return true;
        }
        if (key == SDLK_HOME && d->combo.count > 0) {
            d->combo.hover_idx = 0;
            dlg_combo_ensure_visible(&d->combo, d->combo.hover_idx);
            return true;
        }
        if (key == SDLK_END && d->combo.count > 0) {
            d->combo.hover_idx = d->combo.count - 1;
            dlg_combo_ensure_visible(&d->combo, d->combo.hover_idx);
            return true;
        }
        if ((key == SDLK_PAGEUP || key == SDLK_PAGEDOWN) && d->combo.count > 0) {
            int page = (int)floorf((d->combo.rect.height - 8.0f) / 26.0f);
            if (page < 1) page = 1;
            int next = d->combo.hover_idx + (key == SDLK_PAGEDOWN ? page : -page);
            if (next < 0) next = 0;
            if (next >= d->combo.count) next = d->combo.count - 1;
            d->combo.hover_idx = next;
            dlg_combo_ensure_visible(&d->combo, d->combo.hover_idx);
            return true;
        }
        if ((key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE) &&
            d->combo.hover_idx >= 0 && d->combo.hover_idx < d->combo.count) {
            mzt_dlg_hit pick = {
                .kind = MZT_DHIT_COMBO,
                .rect = d->combo.rect,
                .action_id = d->combo.action_id,
                .index = d->combo.values[d->combo.hover_idx],
                .aux = d->combo.action_aux,
            };
            mzt_smooth_cancel(&d->combo.smooth);
            d->combo.open = false;
            d->combo.sb.dragging = false;
            (void)dlg_execute_action(ui, &pick, 0.0f, ipc, win);
            return true;
        }
        return true;
    }

    /* Keybindings "Find a key..." mode */
    if (d->active == MZT_DLG_KEYBINDINGS && d->kb_find_key_mode) {
        if (key == SDLK_ESCAPE) {
            d->kb_find_key_mode = false;
            return true;
        }
        if (is_modifier_only_key(key) || key == SDLK_CAPSLOCK || key == SDLK_MODE || key == SDLK_UNKNOWN) {
            return true;
        }
        char fmt[64];
        mzt_dialogs_format_shortcut(key, mod, fmt, sizeof(fmt));
        (void)p6_text_input_set_text(&d->inputs[0], fmt);
        d->kb_find_key_mode = false;
        mzt_dialogs_blur_inputs(ui);
        mzt_sync_text_input_mode(ui, win);
        return true;
    }

    if (d->active == MZT_DLG_STOP_AFTER) {
        if (d->inputs[0].preedit_len) {
            if (key == SDLK_ESCAPE) p6_text_input_clear_preedit(&d->inputs[0]);
            return true;
        }
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            const mzt_dlg_hit hit = {.action_id = DACT_STOP_OK};
            return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
        }
        if (key == SDLK_TAB || (key == SDLK_DOWN && (mod & SDL_KMOD_ALT)) ||
            (!d->inputs[0].focused && (key == SDLK_LEFT || key == SDLK_RIGHT))) {
            const mzt_ipc_state *st_cur = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
            const bool back = (key == SDLK_LEFT) || (key == SDLK_TAB && (mod & SDL_KMOD_SHIFT) != 0);
            const int next_mode = dlg_stop_cycle_mode(d->stop_after_mode_idx, back ? -1 : 1,
                                                      st_cur != NULL && st_cur->stop_after_active);
            const mzt_dlg_hit hit = {.action_id = DACT_STOP_MODE, .index = next_mode};
            return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
        }
        if (d->inputs[0].focused && (key == SDLK_UP || key == SDLK_DOWN)) {
            const mzt_dlg_hit hit = {.action_id = key == SDLK_UP ? DACT_STOP_VAL_INC : DACT_STOP_VAL_DEC};
            return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
        }
    }

    if (d->active == MZT_DLG_KEYBINDINGS && d->kb_conflict_idx >= 0) {
        if (key == SDLK_ESCAPE || key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            dlg_kb_cancel_capture(d);
        }
        return true;
    }
    if (d->active == MZT_DLG_KEYBINDINGS && d->kb_capturing) {
        if (key == SDLK_ESCAPE) {
            dlg_kb_cancel_capture(d);
            return true;
        }
        if (is_modifier_only_key(key) || key == SDLK_CAPSLOCK || key == SDLK_MODE || key == SDLK_UNKNOWN) {
            return true;
        }
        if (d->kb_capture.count >= 2U) {
            dlg_kb_cancel_capture(d);
            return true;
        }
        int i = d->kb_capture.count++;
        d->kb_capture.key[i] = key;
        d->kb_capture.mod[i] = mzt_kb_norm_mod(key, mod);
        mzt_dialogs_blur_inputs(ui);
        mzt_sync_text_input_mode(ui, win);
        if (!d->kb_chord || i == 1) {
            dlg_kb_assign(ui, false);
        }
        return true;
    }

    if (d->active == MZT_DLG_LIBRARY_UPGRADE) {
        const mzt_ipc_state *now = mzt_ipc_get_state(ipc);
        const bool enter = key == SDLK_RETURN || key == SDLK_KP_ENTER;
        if (upgrade_can_close(now)) {
            if (enter || key == SDLK_ESCAPE) mzt_dialogs_close(ui, win);
        } else if (now->upgrade.older_library && key == SDLK_TAB) {
            d->upgrade_button_focused = !d->upgrade_button_focused;
        } else if (now->upgrade.older_library && d->upgrade_button_focused && (enter || key == SDLK_SPACE)) {
            const mzt_dlg_hit hit = {.action_id = DACT_LIBRARY_OPEN_OLDER};
            return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
        }
        return true;
    }
    if (key == SDLK_ESCAPE) {
        if (d->active == MZT_DLG_PLAYLIST_METADATA && d->inputs[0].focused) {
            (void)p6_text_input_set_text(&d->inputs[0], ui->layout.playlist_date_format);
            d->notice[0] = '\0';
            dlg_focus_input(ui, -1, win);
            return true;
        }
        if (d->active == MZT_DLG_PLAYBACK_PROFILE && d->pb_info_tooltip_open) {
            d->pb_info_tooltip_open = false;
            return true;
        }
        if (d->active == MZT_DLG_TRACK_INFO_CFG && d->inputs[0].focused) {
            if (d->inputs[0].preedit_len > 0U) {
                p6_text_input_clear_preedit(&d->inputs[0]);
                return true;
            }
            if (strcmp(p6_text_input_text(&d->inputs[0]), ui->layout.ti_separator) != 0 || d->notice_is_error) {
                (void)p6_text_input_set_text(&d->inputs[0], ui->layout.ti_separator);
                d->notice[0] = '\0';
                d->notice_is_error = false;
                dlg_blur_inputs_raw(ui);
                mzt_sync_text_input_mode(ui, win);
                return true;
            }
        }
        if (d->active == MZT_DLG_RANKING) {
            if (d->inputs[0].focused) {
                if (d->inputs[0].preedit_len > 0U) {
                    p6_text_input_clear_preedit(&d->inputs[0]);
                    return true;
                }
                dlg_ranking_revert_dir_edit(ui, ipc, win);
                return true;
            }
            if (d->inputs[1].focused) {
                if (d->inputs[1].preedit_len > 0U) {
                    p6_text_input_clear_preedit(&d->inputs[1]);
                    return true;
                }
                if (d->inputs[1].len > 0U) {
                    (void)p6_text_input_clear(&d->inputs[1]);
                }
                p6_text_input_set_focused(&d->inputs[1], false, 0ULL);
                mzt_sync_text_input_mode(ui, win);
                return true;
            }
        }
        if (d->active == MZT_DLG_AUDIO_ANALYSIS && d->inputs[0].focused &&
            strcmp(p6_text_input_text(&d->inputs[0]), d->analysis_provider_path) != 0) {
            (void)p6_text_input_set_text(&d->inputs[0], d->analysis_provider_path);
            d->analysis_provider_dirty = false;
            mzt_dialogs_blur_inputs(ui);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (d->active == MZT_DLG_RADIO_CUSTOM && radio_revert_focused_input(ui, win)) {
            return true;
        }
        mzt_dialogs_close(ui, win);
        return true;
    }

    if (d->active == MZT_DLG_PANEL_ORDER) {
        if (d->panel_selected_idx < 0 || d->panel_selected_idx > 3) {
            d->panel_selected_idx = 0;
        }
        if (key == SDLK_UP || key == SDLK_DOWN) {
            if ((mod & SDL_KMOD_ALT) != 0) {
                const mzt_dlg_hit hit = {
                    .action_id = key == SDLK_UP ? DACT_PANEL_UP : DACT_PANEL_DOWN,
                    .index = d->panel_selected_idx,
                };
                return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
            }
            int next = d->panel_selected_idx + (key == SDLK_UP ? -1 : 1);
            if (next >= 0 && next < 4) {
                d->panel_selected_idx = next;
            }
            return true;
        }
        if (key == SDLK_SPACE) {
            int pid = ui->layout.panel_order[d->panel_selected_idx];
            if (pid >= 0 && pid < 4) {
                const mzt_dlg_hit hit = {.action_id = DACT_PANEL_TOGGLE, .index = pid};
                return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
            }
            return true;
        }
    }
    if (d->active == MZT_DLG_COLUMN_OPTIONS) {
        mzt_col_table *tbl = mzt_ui_col_table_for_view(ui, d->col_table_view);
        if (tbl != NULL && tbl->count > 0) {
            if (d->col_selected_idx < 0 || d->col_selected_idx >= tbl->count) {
                d->col_selected_idx = 0;
            }
            if (key == SDLK_UP || key == SDLK_DOWN) {
                if ((mod & SDL_KMOD_ALT) != 0) {
                    const mzt_dlg_hit hit = {
                        .action_id = key == SDLK_UP ? DACT_COL_UP : DACT_COL_DOWN,
                        .index = d->col_selected_idx,
                    };
                    return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
                }
                int next = d->col_selected_idx + (key == SDLK_UP ? -1 : 1);
                if (next >= 0 && next < tbl->count) {
                    d->col_selected_idx = next;
                }
                return true;
            }
            if (key == SDLK_SPACE) {
                const mzt_dlg_hit hit = {.action_id = DACT_COL_TOGGLE, .index = d->col_selected_idx};
                return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
            }
        }
    }


    if (d->editor && edit_keyboard(ui, key, mod, ipc, win)) return true;

    if (d->active == MZT_DLG_RATING_REVIEW) {
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        const size_t count = mzt_json_len(mzt_json_get(workflow_data(st, MZT_WORKFLOW_RATING_REVIEW), "items"));
        if (count > 0U && (key == SDLK_LEFT || key == SDLK_RIGHT)) {
            if (d->workflow_row < 0 || (size_t)d->workflow_row >= count) {
                d->workflow_row = 0;
            }
            d->workflow_subrow = (key == SDLK_LEFT) ? 0 : 1;
            return true;
        }
        if (count > 1U && (key == SDLK_UP || key == SDLK_DOWN)) {
            int cur = (d->workflow_row >= 0 && (size_t)d->workflow_row < count) ? d->workflow_row : 0;
            int next = cur + (key == SDLK_UP ? -1 : 1);
            if (next < 0) next = 0;
            if ((size_t)next >= count) next = (int)count - 1;
            if (next != cur) {
                d->workflow_row = next;
                d->workflow_subrow = -1;
            }
            return true;
        }
    }
    if (d->active == MZT_DLG_DUPLICATE_COPIES && (key == SDLK_UP || key == SDLK_DOWN)) {
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        const mzt_json *groups = mzt_json_get(workflow_data(st, MZT_WORKFLOW_DUPLICATE_COPIES), "groups");
        const size_t gcount = mzt_json_len(groups);
        if (gcount > 0U) {
            if (d->workflow_row >= 0 && (size_t)d->workflow_row < gcount) {
                const size_t ccount = mzt_json_len(mzt_json_get(mzt_json_at(groups, (size_t)d->workflow_row), "copies"));
                if (ccount > 0U) {
                    int next = d->workflow_subrow < 0 ? 0 : d->workflow_subrow + (key == SDLK_UP ? -1 : 1);
                    if (next < 0) next = 0;
                    if ((size_t)next >= ccount) next = (int)ccount - 1;
                    d->workflow_subrow = next;
                }
            } else {
                d->workflow_row = 0;
                d->workflow_subrow = -1;
            }
            return true;
        }
    }

    if (d->active == MZT_DLG_PLAYLIST_METADATA) {
        if (key == SDLK_TAB) {
            if (d->inputs[0].focused) (void)dlg_save_playlist_date(ui, win);
            else dlg_focus_input(ui, 0, win);
            return true;
        }
        if (!d->inputs[0].focused && (key == SDLK_DOWN || key == SDLK_UP || key == SDLK_SPACE)) {
            for (int i = 0; i < d->hit_count; ++i) {
                if (d->hits[i].kind == MZT_DHIT_COMBO) {
                    dlg_open_combo(ui, &d->hits[i], NULL);
                    break;
                }
            }
            return true;
        }
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            (void)dlg_save_playlist_date(ui, win);
            return true;
        }
    }
    if (d->active == MZT_DLG_CONFIRM_ACTION && mzt_confirm_is_final(d->confirm_action)) {
        if (key == SDLK_TAB) {
            d->confirm_remove_selected = !d->confirm_remove_selected;
            return true;
        }
        if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && !d->confirm_remove_selected) {
            mzt_dialogs_close(ui, win);
            return true;
        }
    }

    /* Protected password field keyboard handling */
    int secret_slot = dlg_password_focused(d);
    if ((d->active == MZT_DLG_SCROBBLE_CREDS || d->active == MZT_DLG_MPD_CONFIG) && secret_slot >= 0) {
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            if (d->active == MZT_DLG_MPD_CONFIG) {
                const mzt_dlg_hit hit = {.action_id = DACT_MPD_APPLY};
                return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
            }
            if (secret_slot != SCROB_VAULT_PASS) dlg_submit_scrobble_creds(ui, false, ipc, win);
            return true;
        }
        if (key == SDLK_TAB) {
            dlg_focus_input(ui, d->active == MZT_DLG_MPD_CONFIG ? 0
                : secret_slot == SCROB_VAULT_PASS ? 2 : SCROB_VAULT_PASS, win);
            return true;
        }
        if (key == SDLK_V && (mod & SDL_KMOD_CTRL) != 0) {
            /* The protected field leaves the clipboard to its owner. */
            char *text = SDL_GetClipboardText();
            if (text == NULL) return true;
            const size_t copied = strlen(text);
            const size_t len = strcspn(text, "\r\n"); /* copied tokens often end in a line break */
            if (strspn(text + len, "\r\n") == copied - len) (void)mzt_dialogs_handle_text_input(ui, text, len);
            p6_secure_zero(text, copied);
            SDL_free(text);
            return true;
        }
        p6_key_event pev = dlg_sdl_to_p6_key(key, mod);
        char clip_unused[16] = {0};
        size_t clip_len = 0U;
        p6_password_field *pw = dlg_password_field(d, secret_slot);
        const size_t before = pw->byte_len;
        p6_status ps = p6_password_handle_key(pw, pev, clip_unused, sizeof(clip_unused), &clip_len);
        if (secret_slot != SCROB_VAULT_PASS && pw->byte_len != before) d->scrob_secret_edited = true;
        if (ps == P6_ERR_PROTECTED) {
            d->scrob_clipboard_blocked++;
            cat_copy(d->notice, sizeof(d->notice), "Protected field: copy/cut refused.");
            d->notice_is_error = true;
        }
        return true;
    }

    if (dlg_playlist_multiline_focused(d) && key != SDLK_TAB)
        return dlg_playlist_multiline_key(ui, key, mod, ipc);
    if ((d->active == MZT_DLG_PLAYLIST_ADD ||
         (d->active == MZT_DLG_PLAYLIST_IMPORT && d->pl_rows > 0) ||
         (d->active == MZT_DLG_PLAYLIST_ACTION && d->pl_action == MZT_PLAYLIST_DIALOG_MATCHES))
        && (key == SDLK_UP || key == SDLK_DOWN || key == SDLK_PAGEUP || key == SDLK_PAGEDOWN)) {
        const int step = (key == SDLK_PAGEUP || key == SDLK_PAGEDOWN) ? d->pl_visible : 1;
        const int next = d->pl_selection + ((key == SDLK_UP || key == SDLK_PAGEUP) ? -step : step);
        d->pl_selection = next < 0 || d->pl_rows == 0 ? 0 : next >= d->pl_rows ? d->pl_rows - 1 : next;
        if (d->pl_selection < d->pl_first) d->pl_first = d->pl_selection;
        if (d->pl_selection >= d->pl_first + d->pl_visible) d->pl_first = d->pl_selection - d->pl_visible + 1;
        return true;
    }
    if (d->active == MZT_DLG_PLAYLIST_IMPORT && !d->inputs[0].focused && !d->inputs[1].focused) {
        if (key == SDLK_TAB) {
            dlg_focus_input(ui, 0, win);
            return true;
        }
        if (d->pl_rows > 0 && (key == SDLK_HOME || key == SDLK_END)) {
            d->pl_selection = key == SDLK_HOME ? 0 : d->pl_rows - 1;
            if (d->pl_selection < d->pl_first) d->pl_first = d->pl_selection;
            if (d->pl_selection >= d->pl_first + d->pl_visible) d->pl_first = d->pl_selection - d->pl_visible + 1;
            return true;
        }
        if (d->pl_rows > 0 && key == SDLK_SPACE) {
            (void)mzt_ipc_playlist_import_choice(ipc, (size_t)d->pl_selection, false);
            return true;
        }
        if (d->pl_rows > 0 && (key == SDLK_DELETE || key == SDLK_BACKSPACE)) {
            (void)mzt_ipc_playlist_import_choice(ipc, (size_t)d->pl_selection, true);
            return true;
        }
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            const mzt_ipc_state *st_cur = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
            const bool ready = st_cur != NULL && st_cur->playlist_import.ok && st_cur->playlist_import.dry_run;
            return dlg_playlist_import(ui, ipc, !ready);
        }
    }
    if (d->active == MZT_DLG_PLAYLIST_ADD && !d->inputs[0].focused && key == SDLK_TAB) {
        dlg_focus_input(ui, 0, win);
        return true;
    }
    if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
        if (d->active == MZT_DLG_CONFIRM_ACTION) {
            const mzt_dlg_hit hit = {.action_id = DACT_CONFIRM_ACTION};
            return dlg_execute_action(ui, &hit, 0.0f, ipc, win);
        }
        if (d->active == MZT_DLG_PLAYLIST_ADD) return dlg_playlist_choose(ui, ipc, win, false);
        if (d->active == MZT_DLG_PLAYLIST_ACTION) return dlg_playlist_operation(ui, ipc, win);
    }

    /* Active plain p6_text_input keyboard handling */
    for (int i = 0; i < 3; ++i) {
        if (!d->inputs[i].focused) continue;
        if (rdlg_handle_focused_key(ui, i, key, mod, ipc, win)) return true;
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            if (d->active == MZT_DLG_SEMANTIC_SEARCH) {
                dlg_semantic_run(ui, ipc);
            } else if (d->active == MZT_DLG_SOURCE_DIRS) {
                if (d->src_tab == 1 && i == 1) {
                    dlg_src_excl_submit_add(ui, ipc);
                } else if (i == 0) {
                    const char *p = p6_text_input_text(&d->inputs[0]);
                    if (p[0] != '\0' && ipc != NULL) {
                        const mzt_ipc_state *st_cur = mzt_ipc_get_state(ipc);
                        if (st_cur != NULL) d->notice_seen_rev = st_cur->dialog_notice_rev;
                        if (mzt_ipc_library_roots_add(ipc, p)) {
                            p6_text_input_reset(&d->inputs[0]);
                            d->src_add_open = false;
                            cat_copy(d->notice, sizeof(d->notice), "Adding source directory...");
                            d->notice_is_error = false;
                        } else {
                            cat_copy(d->notice, sizeof(d->notice), "Could not send add source directory request.");
                            d->notice_is_error = true;
                        }
                    }
                }
            } else if (d->active == MZT_DLG_PLAYLIST_IMPORT) {
                const mzt_ipc_state *st_cur = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
                const bool run_import = (mod & SDL_KMOD_CTRL) != 0 && st_cur != NULL &&
                    st_cur->playlist_import.ok && st_cur->playlist_import.dry_run;
                return dlg_playlist_import(ui, ipc, !run_import);
            } else if (d->active == MZT_DLG_SCROBBLE_CREDS) {
                dlg_submit_scrobble_creds(ui, false, ipc, win);
            } else if (d->active == MZT_DLG_CHECKPOINT_RESTORE && d->inputs[0].focused) {
                const char *p = p6_text_input_text(&d->inputs[0]);
                if (p[0] != '\0' && ipc != NULL) (void)mzt_ipc_recovery_folder_set(ipc, p);
            } else if (d->active == MZT_DLG_RANKING && i == 0) {
                if (d->inputs[0].preedit_len == 0U) {
                    dlg_ranking_commit_dir_edit(ui, ipc, win, true);
                }
            } else if (d->active == MZT_DLG_RANKING && i == 1) {
                if (d->inputs[1].preedit_len == 0U) {
                    const mzt_dlg_hit hit = {.action_id = DACT_RANK_EXCLUDE_ADD};
                    (void)dlg_edit_search_ranking(ui, &hit, ipc, win);
                }
            } else if (d->active == MZT_DLG_LINK_ROOTS) {
                const char *old_p = p6_text_input_text(&d->inputs[0]);
                const char *new_p = p6_text_input_text(&d->inputs[1]);
                if (old_p[0] != '\0' && new_p[0] != '\0' && ipc != NULL) {
                    (void)mzt_ipc_library_link_roots_apply(ipc, old_p, new_p);
                    d->link_add_open = false;
                }
            }
            return true;
        }
        if (key == SDLK_TAB) {
            if (d->active == MZT_DLG_SCROBBLE_CREDS) {
                if (i == 0) dlg_focus_input(ui, 2, win);
                else if (i == 2 && scrob_address_shown(d)) dlg_focus_input(ui, 1, win);
                else dlg_focus_input(ui, dlg_scrobble_is_lastfm(d) ? SCROB_API_SECRET : SCROB_TOKEN, win);
            } else if (d->active == MZT_DLG_RANKING) {
                if (i == 0) {
                    dlg_focus_input(ui, 1, win);
                } else if (d->rank_selected_idx >= 0) {
                    dlg_focus_input(ui, 0, win);
                } else {
                    mzt_dialogs_blur_inputs(ui);
                    mzt_sync_text_input_mode(ui, win);
                }
            } else if (d->active == MZT_DLG_LINK_ROOTS || d->active == MZT_DLG_PLAYLIST_IMPORT ||
                       d->active == MZT_DLG_GENRE_CURATION || d->active == MZT_DLG_CHECKPOINT_RESTORE ||
                       (d->active == MZT_DLG_PLAYLIST_ACTION && (d->pl_action == MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE
                        || d->pl_action == MZT_PLAYLIST_DIALOG_EXPORT_HISTORY))) {
                dlg_focus_input(ui, (i + 1) % 2, win);
            }
            return true;
        }
        if (d->active == MZT_DLG_PLAYLIST_ACTION && d->pl_action == MZT_PLAYLIST_DIALOG_EDIT_COMMENT &&
            d->comment_truncated) {
            bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
            bool allow_ro = key == SDLK_LEFT || key == SDLK_RIGHT || key == SDLK_HOME || key == SDLK_END ||
                            (ctrl && (key == SDLK_A || key == SDLK_C));
            if (!allow_ro) return true;
        }
        mzt_text_geom_ctx gctx;
        p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
        float vw_in = d->input_boxes[i].width > 1.0f ? d->input_boxes[i].width : 320.0f;
        bool changed = false;
        (void)p6_text_input_handle_key(&d->inputs[i], key, mod, (uint64_t)dlg_now_ms(), vw_in, &geom, &changed);
        if (changed && d->active == MZT_DLG_STOP_AFTER) d->stop_after_dirty = true;
        if (changed && d->active == MZT_DLG_RANKING) dlg_ranking_on_input_changed(d, i);
        if (changed && d->active == MZT_DLG_AUDIO_ANALYSIS && i == 0) {
            d->analysis_provider_dirty =
                strcmp(p6_text_input_text(&d->inputs[0]), d->analysis_provider_path) != 0;
        }
        if (changed && (d->active == MZT_DLG_PLAYLIST_IMPORT || d->active == MZT_DLG_PLAYLIST_ADD))
            mzt_dialogs_playlist_query_changed(ui, ipc);
        mzt_sync_text_input_mode(ui, win);
        return true;
    }

    return true;
}
