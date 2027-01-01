#ifndef MUZAITEN_UI_INTERNAL_H
#define MUZAITEN_UI_INTERNAL_H

#include "files_types.h"
#include "mzt_columns.h"
#include "mzt_keybinds.h"
#include "mzt_layout_dsl.h"
#include "mzt_paths.h"
#include "mzt_scroll.h"
#include "mzt_skin.h"
#include "mzt_workspace_state.h"
#include "tray.h"
#include "ui.h"
#include "ui_catalog.h"
#include "ui_catalogue_cache.h"
#include "ui_dialogs.h"
#include "ui_icons.h"
#include "ui_theme.h"

#include <gishur.h>
#include "p6/p6_controls.h"
#include "p6/p6_text_input.h"
#include <umber-shell/controls.h>
#include <umber-shell/host.h>
#include <umber.h>

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef MUZAITEN_UMBER_DEV_TOOLS
#define MUZAITEN_UMBER_DEV_TOOLS 1
#endif

enum {
    STYLE_HEADING = 1,
    STYLE_TITLE,
    STYLE_BODY,
    STYLE_BODY_BOLD,
    STYLE_SMALL,
    STYLE_SMALL_BOLD,
    STYLE_MONO,
    STYLE_MONO_BOLD,
    STYLE_CAPTION,
    STYLE_METRIC_VAL,
    STYLE_MONOGRAM,
    STYLE_MONOGRAM_LG,
    STYLE_BODY_MEDIUM,
    STYLE_SMALL_MEDIUM,
    STYLE_SMALL_SEMIBOLD,
    STYLE_CAPTION_BOLD,
};

/* Column kinds across tables */
enum {
    COL_KIND_INDEX = 0,     /* # / Track */
    COL_KIND_ART,           /* Art (cover thumbnail) */
    COL_KIND_TITLE,         /* Title / Name */
    COL_KIND_ARTIST,        /* Artist */
    COL_KIND_ALBUM,         /* Album */
    COL_KIND_DURATION,      /* Duration / Length */
    COL_KIND_YEAR,          /* Year */
    COL_KIND_DATE,          /* Release date (YYYY-MM-DD) */
    COL_KIND_RATING,        /* Rating (5-star half-step) */
    COL_KIND_SIZE,          /* File size */
    COL_KIND_LISTENED,      /* Listened timestamp */
    COL_KIND_SCROBBLED,     /* Scrobble status */
};

typedef struct mzt_popup_rect {
    float x, y, w, h;
    bool visible;
} mzt_popup_rect;

typedef enum mzt_splitter_id {
    MZT_SPLIT_NONE = 0,
    MZT_SPLIT_LIB_LEFT,     /* Artists | Center */
    MZT_SPLIT_LIB_RIGHT,    /* Center | RightSidebar */
    MZT_SPLIT_CENTER_V,     /* Albums / Tracks */
    MZT_SPLIT_RS_Q_INFO,    /* RightSidebar Queue / TrackInfo */
    MZT_SPLIT_RS_INFO_ART,  /* RightSidebar TrackInfo / AlbumArt */
    MZT_SPLIT_PLAYLISTS_H,  /* PlaylistList | ItemTable */
    MZT_SPLIT_COUNT
} mzt_splitter_id;

typedef enum mzt_modal_kind {
    MZT_MODAL_NONE = 0,
    MZT_MODAL_CUSTOMIZE_TABS,
    MZT_MODAL_ART_RES,
    MZT_MODAL_ABOUT,
    MZT_MODAL_ADD_TO_PLAYLIST,
    MZT_MODAL_QUEUE_DIFF,
    MZT_MODAL_HISTORY_STATS,
    MZT_MODAL_TEXT_PROMPT,
    MZT_MODAL_EXT_CUSTOMIZE_TABS,
    MZT_MODAL_EXT_CUSTOMIZE_SHELVES,
    MZT_MODAL_SCROBBLING,
    MZT_MODAL_CONFIRM_FORGET,
    MZT_MODAL_SKIN_PICKER,
} mzt_modal_kind;

typedef enum mzt_psb_target {
    MZT_PSB_NONE = 0,
    MZT_PSB_LIB_ARTISTS,
    MZT_PSB_LIB_ALBUMS,
    MZT_PSB_LIB_TRACKS,
    MZT_PSB_LIB_QUEUE,
    MZT_PSB_QUEUE,
    MZT_PSB_PLAYLISTS,
    MZT_PSB_FILES,
} mzt_psb_target;

typedef enum mzt_hist_hit_kind {
    MZT_HHIT_NONE = 0,
    MZT_HHIT_TAB_LOG,
    MZT_HHIT_TAB_SCROB,
    MZT_HHIT_DEST_BTN,
    MZT_HHIT_ROW,
    MZT_HHIT_BTN_SCROBBLE_SEL,
    MZT_HHIT_BTN_FORGET,
    MZT_HHIT_BTN_RETRY,
    MZT_HHIT_BTN_CLEAR_BACKLOG,
    MZT_HHIT_BTN_REFRESH,
    MZT_HHIT_SCROB_TOGGLE,
    MZT_HHIT_SCROB_NAME,
    MZT_HHIT_SCROB_URL,
    MZT_HHIT_SCROB_TEST,
    MZT_HHIT_SCROB_CREDS,
    MZT_HHIT_SCROB_CREDENTIAL_ACTION,
    MZT_HHIT_SCROB_REMOVE,
    MZT_HHIT_SCROB_ADD,
    MZT_HHIT_SCROB_OFFLINE,
    MZT_HHIT_SCROB_LASTFM_API,
    MZT_HHIT_BF_SVC,
    MZT_HHIT_BF_START,
    MZT_HHIT_BF_CANCEL,
    MZT_HHIT_BF_RESET,
    MZT_HHIT_SCROB_THRESH_PCT,
    MZT_HHIT_SCROB_THRESH_SECS,
} mzt_hist_hit_kind;

typedef enum mzt_scrob_thresh_field {
    MZT_THRESH_NONE = 0,
    MZT_THRESH_PERCENT,
    MZT_THRESH_SECONDS,
} mzt_scrob_thresh_field;

enum {
    MZT_SCROB_THRESH_PCT_MIN = 1,
    MZT_SCROB_THRESH_PCT_MAX = 100,
    MZT_SCROB_THRESH_PCT_DEFAULT = 50,
    MZT_SCROB_THRESH_SECS_MIN = 1,
    MZT_SCROB_THRESH_SECS_MAX = 3600,
    MZT_SCROB_THRESH_SECS_DEFAULT = 240,
};

typedef struct mzt_hist_hit {
    mzt_hist_hit_kind kind, control;
    gishur_box rect;
    int index;
    int aux;
} mzt_hist_hit;

typedef enum mzt_prompt_action {
    MZT_PROMPT_NONE = 0,
    MZT_PROMPT_NEW_PLAYLIST,
    MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS,
    MZT_PROMPT_RENAME_PLAYLIST,
    MZT_PROMPT_SAVE_QUEUE_AS,
    MZT_PROMPT_FORK_QUEUE,
    MZT_PROMPT_EXTENSION_ACTION,
} mzt_prompt_action;

typedef enum mzt_pl_sb_kind {
    MZT_PL_SB_PLAYLIST = 0,
    MZT_PL_SB_GROUP_HDR,
    MZT_PL_SB_SNAPSHOT,
    MZT_PL_SB_SPACER,
    MZT_PL_SB_PROVIDER,
    MZT_PL_SB_OBSERVED,
} mzt_pl_sb_kind;

typedef struct mzt_observed_group {
    char digest[65];
    int first, last, count;
    bool folded;
} mzt_observed_group;

typedef struct mzt_observed_view {
    char id[128], revision[128], frame_revision[128], frame_id[128];
    char edit_id[128];
    uint64_t refresh, seen_refresh, connection, push, extensions_push, detail_serial;
    char route[128];
    uint64_t recover_serial, save_serial, page_serial;
    char page_revision[128];
    mzt_observed_group *groups;
    int *next;
    uint64_t indexed_serial;
    char summary[512];
    size_t group_count;
    bool requested;
} mzt_observed_view;

typedef struct mzt_pl_sb_entry {
    mzt_pl_sb_kind kind;
    bool selected;
    int64_t playlist_id;
    int index;       /* playlist index, snapshot index, or group index (0..2) */
    int count;       /* track count or group member count */
    char label[192];
    char subtitle[256];
    char key[128];
} mzt_pl_sb_entry;

enum {
    MZT_CTX_MAX_ITEMS = 48,
    MZT_CTX_MAX_SUBMENUS = 8,
    MZT_CTX_SUB_MAX_ITEMS = 24,
};

typedef struct mzt_ctx_item {
    char label[64];
    char shortcut[24];
    bool is_sep;
    bool is_header;
    bool is_check;
    bool checked;
    bool disabled;
    bool has_submenu;
    bool is_account_row;
    int submenu_idx;
    int action_id;
    int arg_int;
    char arg_str[256];
} mzt_ctx_item;

typedef struct mzt_ctx_submenu {
    int count;
    int hover_idx;
    mzt_ctx_item items[MZT_CTX_SUB_MAX_ITEMS];
    mzt_popup_rect rect;
    bool flipped_left;
    bool is_account_picker;
} mzt_ctx_submenu;

/* The songs behind the selected Library rows, in selection order, then those
 * behind selected_row, focused_row and selection_anchor_row. */
typedef struct mzt_library_mark {
    size_t path; /* into mzt_library_marks.paths; 0 is the empty path of an unset row */
    int row;     /* -1 while the song is not among the loaded rows */
} mzt_library_mark;

enum { MZT_MARK_SELECTED, MZT_MARK_FOCUSED, MZT_MARK_ANCHOR, MZT_MARK_ROLES };

typedef struct mzt_library_marks {
    mzt_library_mark *items;
    size_t count, cap;
    char *paths;
    size_t paths_used, paths_cap;
    int *rows; /* the selection these marks describe */
    int row_count, row_cap;
    int roles[MZT_MARK_ROLES];
    uint64_t state_version;
    bool valid;
    bool placed;  /* rows refer to the table of the connected runtime */
    bool hidden;  /* that table is gone, and the selection waits for the next one */
    bool missing; /* some songs are not among the loaded rows yet */
} mzt_library_marks;

typedef struct mzt_files_visit {
    char directory[PATH_MAX];
    char selection[PATH_MAX];
    char anchor[PATH_MAX]; /* where a Shift range starts, when rows are marked */
    char (*marked)[PATH_MAX];
    size_t marked_count;
    bool marks_known; /* marked holds the whole selection; selection is only the focused row */
    double scroll_y;
    double panes[MZT_FILES_SCROLL_COUNT];
    int layout, row, count;
    bool rechecked;
    bool freeroam;
    bool outside; /* side of the library roots, for when they are unknown */
} mzt_files_visit;

typedef enum mzt_ext_acct_btn_mode {
    MZT_EXT_ACCT_BTN_HIDDEN = 0,
    MZT_EXT_ACCT_BTN_SIGN_IN,
    MZT_EXT_ACCT_BTN_AVATAR,
} mzt_ext_acct_btn_mode;

typedef struct mzt_ext_nav_entry {
    bool is_detail;
    char observed_account[128];
    bool is_search;
    size_t visit_index;
    char extension_id[96];
    char destination[65];
    char query[256];
    char service[65];
    char item_type[65];
    char key[513];
    char kind[32];
    char title[192];
    char artist[192];
    char artwork_ref[256];
    char artwork_sha256[96];
    char artwork_handle[64];
    char artwork_key[384];
    char recording_id[128];
    char release_id[128];
    bool has_preview;
} mzt_ext_nav_entry;

typedef struct mzt_ext_visit {
    mzt_ext_nav_entry entry;
    size_t parent;
    double scroll_y;
    int destination_index;
} mzt_ext_visit;

typedef struct mzt_ext_history {
    struct mzt_ext_history *next;
    char extension_id[96];
    mzt_ext_visit *visits;
    size_t count;
    size_t capacity;
    size_t cursor;
} mzt_ext_history;

typedef enum mzt_ext_hit_kind {
    MZT_EXT_HIT_NONE = 0,
    MZT_EXT_HIT_DEST_PILL,
    MZT_EXT_HIT_DEST_OVERFLOW,
    MZT_EXT_HIT_BREADCRUMB,
    MZT_EXT_HIT_SEC_HDR,
    MZT_EXT_HIT_CARD,
    MZT_EXT_HIT_CARD_PLAY,
    MZT_EXT_HIT_LIST_HDR,
    MZT_EXT_HIT_LIST_COL_HDR,
    MZT_EXT_HIT_LIST_ROW,
    MZT_EXT_HIT_LIST_RATING,
    MZT_EXT_HIT_COMP_ACTION,
    MZT_EXT_HIT_DETAIL_OVERFLOW,
    MZT_EXT_HIT_CAROUSEL_PREV,
    MZT_EXT_HIT_CAROUSEL_NEXT,
    MZT_EXT_HIT_SEC_LOAD_MORE,
    MZT_EXT_HIT_PAGE_LOAD_MORE,
    MZT_EXT_HIT_EMPTY_RESTORE_SHELVES,
    MZT_EXT_HIT_EDIT_OBSERVED,
    MZT_EXT_HIT_DETAIL_CREDIT,
} mzt_ext_hit_kind;

typedef struct mzt_ext_hit {
    mzt_ext_hit_kind kind;
    gishur_box rect;
    int index;      /* dest idx, breadcrumb idx (-1=root), section idx, item idx, or action idx */
    int aux;        /* section idx for cards/rows, col kind for col hdr, or sub-index */
} mzt_ext_hit;

enum {
    MZT_ART_ARRIVAL_CAP = 512,
};

typedef struct mzt_art_arrival_entry {
    uint64_t key_hash;
    double first_seen_ms;
    double arrived_ms;
    uint64_t last_frame;
    bool was_cold;
} mzt_art_arrival_entry;

typedef struct mzt_ext_vis_art {
    int item_index; /* -1 for detail root, >= 0 for ext_items[item_index] */
    int size_px;    /* 48 (row), 160 (card), 512 (detail hero) */
    bool is_detail;
} mzt_ext_vis_art;

typedef enum mzt_popup_scroll_id {
    MZT_POPUP_SCROLL_CONTEXT_SUB,
    MZT_POPUP_SCROLL_CONTEXT,
    MZT_POPUP_SCROLL_HISTORY_DEST,
    MZT_POPUP_SCROLL_MENU,
    MZT_POPUP_SCROLL_COMPACT_MENU,
    MZT_POPUP_SCROLL_EXTENSIONS,
    MZT_POPUP_SCROLL_EXT_ACCOUNT,
    MZT_POPUP_SCROLL_EXT_DEST,
    MZT_POPUP_SCROLL_GROUP_BY,
    MZT_POPUP_SCROLL_ALBUM_SORT,
    MZT_POPUP_SCROLL_TRACK_COLUMNS,
    MZT_POPUP_SCROLL_MODAL_LIST,
    MZT_POPUP_SCROLL_COUNT
} mzt_popup_scroll_id;

typedef struct mzt_popup_scroll {
    mzt_smooth_scroller smooth;
    double y;
    double max;
    int owner;
} mzt_popup_scroll;

typedef struct mzt_ext_carousel_scroll {
    ush_paging paging;
    double viewport, card_width, pitch;
    double x;
    double max;
    mzt_overlay_scrollbar sb;
    mzt_smooth_scroller smooth;
} mzt_ext_carousel_scroll;

typedef struct mzt_ext_carousel_zone {
    int sec_idx;
    gishur_box rect;
} mzt_ext_carousel_zone;

typedef struct mzt_ext_hdr_zone {
    gishur_box rect;
    float content_x;
    mzt_col_solved solved;
    float col_x[MZT_MAX_TABLE_COLS];
    float col_w[MZT_MAX_TABLE_COLS];
} mzt_ext_hdr_zone;

typedef struct mzt_ext_tab_pref {
    char ext_id[96];
    char (*order)[64];
    int order_count;
    int order_cap;
    char (*hidden)[64];
    int hidden_count;
    int hidden_cap;
} mzt_ext_tab_pref;

typedef struct mzt_ext_shelf_pref {
    char page_key[160]; /* "<ext_id>:<destination>" */
    char (*hidden)[128];
    int hidden_count;
    int hidden_cap;
} mzt_ext_shelf_pref;

typedef struct mzt_ext_discovered_shelf {
    char key[128];
    char title[128];
} mzt_ext_discovered_shelf;

typedef struct mzt_top_extension_item {
    bool invoke;
    bool needs_input;
    char extension_id[96];
    char target[65];
    char label[260];
} mzt_top_extension_item;

typedef struct mzt_ext_drop_item {
    bool is_sep;
    bool is_header;
    bool is_manage;
    char extension_id[96];
    char destination_id[64];
    char label[160];
} mzt_ext_drop_item;

typedef enum mzt_ext_mgr_hit_kind {
    MZT_MGR_HIT_NONE = 0,
    MZT_MGR_HIT_EXT_ROW,
    MZT_MGR_HIT_EXT_TOGGLE,
    MZT_MGR_HIT_EXT_AUTO_UPD,
    MZT_MGR_HIT_EXT_UPDATE,
    MZT_MGR_HIT_EXT_SIGNIN,
    MZT_MGR_HIT_EXT_CONNECT,
    MZT_MGR_HIT_EXT_OPEN,
    MZT_MGR_HIT_CONN_REMOVE,
    MZT_MGR_HIT_TOGGLE_RETIRED,
    MZT_MGR_HIT_SIGNIN_CHOICE,
    MZT_MGR_HIT_SIGNIN_COPY,
    MZT_MGR_HIT_SIGNIN_LAUNCH,
    MZT_MGR_HIT_SIGNIN_SUBMIT,
    MZT_MGR_HIT_SIGNIN_CANCEL,
    MZT_MGR_HIT_SIGNIN_INPUT,
    MZT_MGR_HIT_MANAGE_BTN,
    MZT_MGR_HIT_MANAGE_ITEM,
    MZT_MGR_HIT_STORAGE_ITEM,
    MZT_MGR_HIT_INSTALL_OPEN,
    MZT_MGR_HIT_REPORT_RETRY,
    MZT_MGR_HIT_REPORT_HIDE,
    MZT_MGR_HIT_REPORT_DISCARD,
    MZT_MGR_HIT_REPORT_CANCEL,
    MZT_MGR_HIT_REPORT_CONFIRM,
    MZT_MGR_HIT_EXT_PREFS_OPEN,
    MZT_MGR_HIT_PREF_BACK,
    MZT_MGR_HIT_PREF_RESET,
    MZT_MGR_HIT_PREF_BOOL,
    MZT_MGR_HIT_PREF_CHOICE,
    MZT_MGR_HIT_PREF_CHOICE_ITEM,
    MZT_MGR_HIT_PREF_INT_DEC,
    MZT_MGR_HIT_PREF_INT_INC,
    MZT_MGR_HIT_PREF_TEXT,
} mzt_ext_mgr_hit_kind;

typedef struct mzt_ext_pref_draft_val {
    bool b;
    int choice_idx;
    char text[512];
    char err[160];
    char key[MZT_EXT_SETTINGS_KEY_MAX + 1];
    mzt_ext_setting_type type;
} mzt_ext_pref_draft_val;

typedef struct mzt_ext_mgr_hit {
    char report_target[65];
    mzt_ext_mgr_hit_kind kind;
    gishur_box rect;
    int ext_index;
    int aux_index;
} mzt_ext_mgr_hit;

typedef struct mzt_ctx_menu {
    bool open;
    bool rs_queue;
    bool is_ext_hub;
    bool align_right;
    bool has_hub_account_card;
    float anchor_x;
    float anchor_y;
    int count;
    int hover_idx;
    mzt_ctx_item items[MZT_CTX_MAX_ITEMS];
    int submenu_count;
    int open_submenu_parent;
    bool focus_in_submenu;
    float sub_grace_origin_x;
    float sub_grace_origin_y;
    double sub_grace_until_ms;
    mzt_ctx_submenu submenus[MZT_CTX_MAX_SUBMENUS];
    char hub_ext_id[96];
    char hub_conn_id[96];
    char hub_acct_label[128];
    char hub_acct_handle[128];
    char hub_avatar_ref[256];
    char hub_avatar_sha[96];
    uint64_t hub_accounts_rev;
    int64_t radio_request_id;
    char target_path[512];
    char files_path[PATH_MAX]; /* Files menus: the target's whole path */
    char target_conn_id[128];
    char target_title[192];
    char target_artist[192];
    char target_album_artist[192];
    char target_library_key[192];
    char target_album[192];
    char target_occ[128];
    mzt_track_navigation target_navigation;
    int target_row;
    int target_playlist_idx;
    int64_t target_playlist_item_id;
    uint64_t target_playlist_serial;
    mzt_popup_rect rect;
} mzt_ctx_menu;

/* Stable semantic node IDs for main gishur tree */
enum {
    ID_ROOT = 1,

    /* Menu strip (22px) */
    ID_MENU_STRIP = 10,
    ID_MENU_HAMBURGER,
    ID_MENU_ITEM_BASE = 20, /* 20..29 (10 items) */

    /* PlayerBar transport & now-playing row (60px) */
    ID_PLAYER_BAR = 40,
    ID_PB_MINI_ART,
    ID_PB_TRANSPORT,
    ID_BTN_PREV,
    ID_BTN_PLAY,
    ID_BTN_NEXT,
    ID_PB_CENTER,
    ID_PB_META_ROW,
    ID_PB_TITLE_GRP,
    ID_PB_TITLE,
    ID_PB_SUBTITLE,
    ID_PB_RATING_STRIP,
    ID_PB_FAV_BTN,
    ID_PB_DISLIKE_BTN,
    ID_PB_DETAILS_BTN,
    ID_PB_TIMELINE_ROW,
    ID_TIME_ELAPSED,
    ID_SEEK_TRACK,
    ID_TIME_TOTAL,
    ID_PB_RIGHT,
    ID_BTN_SHUFFLE,
    ID_BTN_REPEAT,
    ID_BTN_VOL_ICON,
    ID_BTN_RADIO_IND,
    ID_BTN_AUTOPLAY,
    ID_PB_STOP_AFTER,

    /* NavigationBar (34px) */
    ID_NAV_BAR = 80,
    ID_NAV_TAB_BASE = 90, /* 90..96 (7 tabs) */
    ID_NAV_EXT_DIV = 99,
    ID_NAV_SPACER = 100,
    ID_NAV_EXT_ATTENTION = 101,

    /* Main Workspace Body */
    ID_BODY = 110,

    /* Left ArtistSidebar (~198px) */
    ID_ARTIST_SIDEBAR = 120,
    ID_AS_LIST_AREA,
    ID_AS_VIEWPORT,
    ID_AS_SCROLLBAR,
    ID_AS_HEADER,
    ID_AS_GROUP_BTN,
    ID_AS_FILTER_BOX,
    ID_AS_FILTER_CLEAR,
    ID_AS_CORNER_BTN,

    /* Center MainCenterFrame */
    ID_CENTER_PANE = 210,
    ID_ALBUM_PANE,
    ID_ALBUM_GRID,
    ID_ALBUM_HEADER,
    ID_ALBUM_FILTER_BOX,
    ID_ALBUM_FILTER_CLEAR,
    ID_ALBUM_SORT_BTN,
    ID_ALBUM_SORT_DIR_BTN,
    ID_ALBUM_CORNER_BTN,
    ID_ALBUM_ROW_BASE = 220,     /* 220..239 (up to 16 album rows) */
    ID_TRACK_FILTER_BAR = 240,
    ID_TRACK_FILTER_BOX,
    ID_TRACK_FILTER_CLEAR,
    ID_TRACK_CORNER_BTN,
    ID_PANEL_SEARCH_BAR = 245,
    ID_PANEL_SEARCH_BOX,
    ID_PANEL_SEARCH_PREV,
    ID_PANEL_SEARCH_NEXT,
    ID_PANEL_SEARCH_CLOSE,
    ID_QUEUE_RADIO_TUNER = 252,
    ID_RS_QUEUE_LOAD_MORE = 253,
    ID_FILES_HINT_BAR = 254,
    ID_FILES_HINT_CLOSE = 255,
    ID_EXT_FORWARD = 256,
    ID_RS_QUEUE_FOOTER = 257,
    ID_RS_QUEUE_AUTOPLAY_REASON = 258,
    ID_RS_QUEUE_AUTOPLAY_ACTION = 259,
    ID_EXPLORER_DRAWER = 300,    /* LibraryMusicExplorer inline tracklist drawer */
    ID_EXPLORER_HDR = 301,
    ID_EXPLORER_ROW_BASE = 1000000,  /* Dynamic, clipped drawer hit IDs */

    /* Toolbar / Sub-header bars for Queue / Search / Files / History / Extensions */
    ID_VIEW_TOOLBAR = 310,
    ID_SEARCH_BOX,
    ID_SEARCH_CLEAR,
    ID_TOOLBAR_SUMMARY,
    ID_BTN_QUEUE_DIFF = 315,
    ID_CHK_LIVE_MIRROR,
    ID_BTN_ACTION_AUX,
    ID_SEARCH_FUZZY_BTN = 318,
    ID_HIST_SUBTABS = 320,
    ID_HIST_TAB_LOG,
    ID_HIST_TAB_SCROB,
    ID_HIST_DEST_BTN,
    ID_HIST_FOOTER,
    ID_HIST_BTN_BASE = 325, /* 325..329 (5 footer buttons) */
    ID_SCROB_BACKFILL_BAR = 760,
    ID_SCROB_BF_SVC,
    ID_SCROB_BF_START,
    ID_SCROB_BF_CANCEL,
    ID_SCROB_BF_RESET,
    ID_SCROB_BF_MSG,
    ID_SCROB_THRESH_LBL,
    ID_SCROB_THRESH_PCT,
    ID_SCROB_THRESH_OR,
    ID_SCROB_THRESH_SECS,

    /* Table / Content pane */
    ID_TABLE_PANE = 330,
    ID_TABLE_HEADER,
    ID_TH_BASE = 340, /* 340..349 */
    ID_LIST_ROW_AREA = 360,
    ID_LIST_VIEWPORT,
    ID_SCROLLBAR_TRACK,
    ID_SCROLLBAR_THUMB,
    ID_QUEUE_FOOTER,
    ID_BTN_LOAD_MORE,
    ID_CHK_AUTOPLAY,
    ID_QUEUE_AUTOPLAY_REASON,
    ID_QUEUE_AUTOPLAY_ACTION,

    /* Secondary left pane for Playlists (260px) */
    ID_SEC_SIDEBAR = 380,
    ID_SEC_AUTOSAVED_HDR,
    ID_SEC_ITEM_BASE = 390, /* 390..415 */

    /* RightSidebar (~294px) */
    ID_RIGHT_SIDEBAR = 420,
    ID_RS_QUEUE_PANE,
    ID_RS_QUEUE_HDR,
    ID_RS_QUEUE_LIST,
    ID_RS_AUTOPLAY,
    ID_RS_INFO_PANE = 490,
    ID_RS_INFO_ROW_BASE = 500,  /* 500..509 */
    ID_RS_ART_PANE = 520,
    ID_RS_ART_BOX,

    /* Diagnostics cards */
    ID_DIAG_CARDS = 540,
    ID_DIAG_CARD_0,
    ID_DIAG_CARD_1,
    ID_DIAG_CARD_2,
    ID_DIAG_CARD_3,
    ID_DIAG_CARD_CHILD_BASE = 550, /* 550..561 */
    ID_DIAG_RUNTIME = 570,
    ID_DIAG_RT_LINE0,
    ID_DIAG_RT_LINE1,
    ID_DIAG_RT_LINE2,
    ID_DIAG_RT_LINE3,

    /* Extension Catalogue nodes */
    ID_EXT_SUBHDR = 600,
    ID_EXT_BACK,
    ID_EXT_TITLE,
    ID_EXT_BREADCRUMBS,
    ID_EXT_DEST_BAR,
    ID_EXT_SEARCH_CLEAR,
    ID_EXT_SEARCH_BOX = 606,
    ID_EXT_SEARCH_BTN,
    ID_EXT_ACCT_BTN,
    ID_EXT_MORE_BTN,
    ID_EXT_TELEMETRY,
    ID_EXT_NEXT_PAGE,
    ID_EXT_MANAGE_BTN,
    ID_EXT_SEC_HDR_0 = 613,
    ID_EXT_SEC_HDR_1,
    ID_EXT_SEC_HDR_2,
    ID_EXT_CAROUSEL_0 = 616,
    ID_EXT_CAROUSEL_1,
    ID_EXT_CARD_0_BASE = 620, /* 620..629 */
    ID_EXT_CARD_1_BASE = 630, /* 630..639 */
    ID_EXT_MIX_HDR = 640,
    ID_EXT_MIX_ROW_BASE = 641, /* 641..659 */

    /* Playlists toolbar buttons (Play, New, Rename, Delete / Restore) */
    ID_PL_BTN_BASE = 700, /* 700..703 */
    ID_PL_REMOTE_REVIEW = 704,
    ID_PL_REMOTE_CREATE = 705,
    ID_OBS_PLAY = 711,
    ID_OBS_OPEN,
    ID_OBS_EXPORT,
    ID_OBS_EDIT,
    ID_OBS_OLDER,
    ID_OBS_NEWER,
    ID_OBS_CURRENT,
    ID_OBS_RECOVER,

    /* Extension retry & dynamic destination pills */
    ID_EXT_RETRY_BTN = 710,
    ID_EXT_PILL_BASE = 720, /* 720..735 (up to 16 dynamic destinations) */

    /* Files mode & root controls, floating overlays, and Playlists sidebar viewport */
    ID_FILES_ROOT_BTN = 742,
    ID_FILES_SIDE,    /* places or tree */
    ID_FILES_CANVAS,  /* columns or tiles */
    ID_FILES_PREVIEW,
    ID_FILES_BODY,  /* row holding side, table and preview */
    ID_FILES_TABLE, /* header and rows between side and preview */
    ID_FILES_NOTE,  /* why the rows above the table may be out of date */
    ID_TOAST_BUBBLE = 750,
    ID_SEEK_PREVIEW_PILL,
    ID_PL_SB_VIEWPORT = 755,
    ID_PL_SB_SCROLLBAR,

    /* Bottom Status Bar (24px) */
    ID_STATUS_BAR = 590,
    ID_STATUS_LEFT,
    ID_STATUS_LAYOUT,
    ID_STATUS_BACKEND,

    /* Modal Sheet nodes (solved in dedicated sheet_gctx) */
    ID_SH_ROOT = 5000,
    ID_SH_CARD,
    ID_SH_HDR,
    ID_SH_TITLE,
    ID_SH_CLOSE,
    ID_SH_SUBTITLE,
    ID_SH_COLUMNS,
    ID_SH_VOL_FIELD = 5014,
    ID_SH_REP_TRIG = 5046,
    ID_SH_SHUF_TRIG = 5049,

    ID_SH_EXT_TOPBAR = 5073,
    ID_SH_EXT_CHECK_UPD,
    ID_SH_EXT_ONLINE_CHK,
    ID_SH_EXT_INSTALL_BOX,
    ID_SH_EXT_INSTALL_BTN,
    ID_SH_EXT_INSTALL_CANCEL,
    ID_SH_EXT_INSTALL_BROWSE,
    ID_SH_EXT_INSTALL_FOLDER,
    ID_SH_EXT_LIST_VP,
    ID_SH_EXT_DETAIL_VP,
    ID_SH_EXT_STORAGE_SEP,
    ID_SH_EXT_STORAGE_LBL,
    ID_SH_VAULT_COMBO,
    ID_SH_VAULT_TOGGLE,
    ID_SH_EXT_FOOTER_ROW,
    ID_SH_EXT_POPUP,
    ID_SH_SIGNIN_PANEL,
    ID_SH_SIGNIN_INPUT,
    ID_SH_SIGNIN_LAUNCH,
    ID_SH_SIGNIN_COPY,
    ID_SH_SIGNIN_SUBMIT,
    ID_SH_SIGNIN_CANCEL,
    ID_SH_VAULT_ROW,
    ID_SH_VAULT_KEYRING,
    ID_SH_VAULT_PASS,
    ID_SH_VAULT_MEM,
    ID_SH_VAULT_STATUS,
    ID_SH_VAULT_BTNS,
    ID_SH_VAULT_CREATE,
    ID_SH_VAULT_UNLOCK,
    ID_SH_VAULT_LOCK,

    ID_SH_PW_GRP,
    ID_SH_PW_LBL,
    ID_SH_PW_FIELD,
    ID_SH_REVEAL_ROW,
    ID_SH_REVEAL_LBL,
    ID_SH_REVEAL_SW,
    ID_SH_AUTH_NOTICE,
    ID_SH_AUTH_BTNS,
    ID_SH_AUTH_SPACER,
    ID_SH_BTN_CANCEL,
    ID_SH_BTN_SUBMIT,

    ID_SH_FOOTER,

    /* Popover overlay */

    /* Non-overlapping dynamic virtualized node ranges */
    ID_AS_ROW_BASE = 10000,       /* 10000..11999 (artist/facet sidebar rows) */
    ID_ALBUM_TILE_BASE = 12000,   /* 12000..13999 (album grid tiles) */
    ID_RS_QUEUE_ROW_BASE = 14000, /* 14000..15999 (right-sidebar compact queue rows) */
    ID_PL_SB_ROW_BASE = 16000,    /* 16000..17999 (playlists & saved-queues sidebar rows) */
    ID_ROW_BASE = 20000,          /* 20000 + slot*16 + col (0..15) */
    ID_SCROB_ROW_BASE = 100000,   /* 100000 + r*10 + col (uncapped scrobbler rows) */
};

enum {
    MAX_ACTIVE_COLS = MZT_MAX_TABLE_COLS,
    MAX_COMMANDS = 24576,
    MAX_CLIPS = 2048,
    TEXT_ARENA_CAP = 393216,
    TABLE_ROW_H = 20,
    SEARCH_CARD_H = 74,
    FACET_ROW_H = 18,
    RS_QUEUE_ROW_H = 18,
    QUEUE_FOOTER_H = 32,
};

enum {
    ID_S3D_DSD = 960000,
    ID_S3D_OUTPUT,
    ID_S3D_STALL,
    ID_S3D_CATALOGUE,
    ID_S3D_TOOLTIP,
    ID_S3D_READ_BASE = 960040,
};

typedef enum mzt_menu_action {
    MZT_ACT_NONE = 0,

    /* Library */
    MZT_ACT_LIB_SCAN,
    MZT_ACT_LIB_STOP_SCAN,
    MZT_ACT_LIB_FORCE_RESCAN,
    MZT_ACT_LIB_SOURCE_DIRS,
    MZT_ACT_LIB_LINK_ROOTS,
    MZT_ACT_LIB_GENRE_CURATION,
    MZT_ACT_LIB_AUDIO_ANALYSIS,
    MZT_ACT_LIB_SEMANTIC_SEARCH,
    MZT_ACT_LIB_CHECKPOINTS,
    MZT_ACT_LIB_LEGACY_ADOPTION,
    MZT_ACT_LIB_GUESSED_META,
    MZT_ACT_LIB_OPEN_DIR,
    MZT_ACT_LIB_RATING_TAGS,
    MZT_ACT_LIB_SCAN_POWER,
    MZT_ACT_LIB_REMOVE_MISSING,
    MZT_ACT_LIB_MPD,

    /* View */
    MZT_ACT_VIEW_TAB_BAR,
    MZT_ACT_VIEW_CUSTOMIZE_TABS,
    MZT_ACT_VIEW_PANEL_ORDER,
    MZT_ACT_VIEW_COLUMN_OPTIONS,
    MZT_ACT_VIEW_PLAYLIST_METADATA,
    MZT_ACT_VIEW_TRACK_INFO,
    MZT_ACT_VIEW_TRACK_INFO_PANEL,
    MZT_ACT_VIEW_ART_RES,
    MZT_ACT_VIEW_ARTWORK_CACHE,
    MZT_ACT_RETRY_ARTWORK,
    MZT_ACT_VIEW_RESET_PANEL_ORDER,
    MZT_ACT_VIEW_ART_SEPARATE,
    MZT_ACT_VIEW_ART_INLINE,
    MZT_ACT_VIEW_UNSUPPORTED_FILES,
    MZT_ACT_VIEW_SAVE_LAYOUT,
    MZT_ACT_VIEW_SAVE_SKIN,
    MZT_ACT_VIEW_RESET_LAYOUT,
    MZT_ACT_VIEW_RESET_ALL,

    /* Queue */
    MZT_ACT_QUEUE_SHOW,
    MZT_ACT_QUEUE_CLEAR_PLAY_NEXT,
    MZT_ACT_QUEUE_DEDUPE,
    MZT_ACT_QUEUE_CLEAR,
    MZT_ACT_QUEUE_SAVE_AS,
    MZT_ACT_QUEUE_RESTORE,

    /* Playlists */
    MZT_ACT_PL_SHOW,
    MZT_ACT_PL_NEW,
    MZT_ACT_PL_REMOTE_CREATE,
    MZT_ACT_PL_REMOTE_PUSH,
    MZT_ACT_PL_IMPORT,
    MZT_ACT_PL_ADD_SONG,
    MZT_ACT_PL_IMPORT_PORTABLE,
    MZT_ACT_PL_EXPORT,
    MZT_ACT_PL_EXPORT_HISTORY,
    MZT_ACT_PL_EXPORT_LIBRARY,
    MZT_ACT_PL_COMMENT,
    MZT_ACT_PL_RESOLVE_MULTI,
    MZT_ACT_PL_REMOVE_MISSING,
    MZT_ACT_PL_DEDUPE,
    MZT_ACT_PL_UNDO,
    MZT_ACT_PL_REDO,
    MZT_ACT_PL_PLAY,
    MZT_ACT_PL_PLAY_NEXT,
    MZT_ACT_PL_ENQUEUE,
    MZT_ACT_PL_RENAME,
    MZT_ACT_PL_DELETE,

    /* Playback */
    MZT_ACT_PB_FIND_LIBRARY,
    MZT_ACT_PB_PLAY_PAUSE,
    MZT_ACT_PB_NEXT,
    MZT_ACT_PB_PREV,
    MZT_ACT_PB_STOP,
    MZT_ACT_PB_PROFILE,
    MZT_ACT_PB_RELEASE_DEVICE,
    MZT_ACT_PB_STOP_AFTER_DLG,
    MZT_ACT_PB_RESUME,
    MZT_ACT_PB_STOP_AFTER_1,
    MZT_ACT_PB_STOP_AFTER_15M,
    MZT_ACT_PB_STOP_AFTER_30M,
    MZT_ACT_PB_STOP_AFTER_60M,
    MZT_ACT_PB_STOP_AFTER_120M,
    MZT_ACT_PB_STOP_AFTER_3,
    MZT_ACT_PB_STOP_AFTER_5,
    MZT_ACT_PB_STOP_AFTER_10,
    MZT_ACT_PB_STOP_AFTER_CANCEL,
    MZT_ACT_PB_AUTOPLAY,
    MZT_ACT_PB_AUTOPLAY_SOURCE,

    /* Radio */
    MZT_ACT_RADIO_FROM_TRACK,
    MZT_ACT_RADIO_ARTIST,
    MZT_ACT_RADIO_REDISCOVERY,
    MZT_ACT_RADIO_DEEPCUTS,
    MZT_ACT_RADIO_STOP,
    MZT_ACT_RADIO_ADVENTUROUS,
    MZT_ACT_RADIO_CUSTOMIZE,
    MZT_ACT_RADIO_TASTE_PROFILE,
    MZT_ACT_RADIO_RANKING,
    MZT_ACT_RADIO_GENRE_CURATION,

    /* History & Scrobblers */
    MZT_ACT_HIST_LOG,
    MZT_ACT_HIST_SCROBBLERS,
    MZT_ACT_HIST_ADD_SCROBBLER,
    MZT_ACT_HIST_BACKFILL,
    MZT_ACT_HIST_OFFLINE,

    /* Extensions */
    MZT_ACT_EXT_CATALOGUE,
    MZT_ACT_EXT_MANAGE,

    /* Settings */
    MZT_ACT_SET_PREFS,
    MZT_ACT_SET_KEYBINDINGS,
    MZT_ACT_SET_ARTWORK_CACHE,
    MZT_ACT_SET_SEARCH_RANKING,
    MZT_ACT_SET_CHECKPOINTS,
    MZT_ACT_SET_LEGACY_ADOPTION,
    MZT_ACT_SET_THEME,
    MZT_ACT_SET_THEME_SYSTEM,
    MZT_ACT_SET_THEME_LIGHT,
    MZT_ACT_SET_THEME_DARK,
    MZT_ACT_SET_SKIN,
    MZT_ACT_SET_COMPACT_MENU,
    MZT_ACT_SET_STUDIO,
    MZT_ACT_SET_PIN,

    /* Help */
    MZT_ACT_HELP_DIAG,
    MZT_ACT_HELP_ABOUT,
    MZT_ACT_HELP_QUIT,
} mzt_menu_action;

extern const p6_select_option MZT_REPEAT_OPTIONS[3];
extern const char *const MZT_REPEAT_MODES[3];
extern const p6_select_option MZT_SHUFFLE_OPTIONS[4];
extern const char *const MZT_SHUFFLE_MODES[4];
extern const char *const MZT_MENU_ITEMS[10];

typedef struct mzt_menu_entry {
    const char *label;
    const char *shortcut; /* right-aligned shortcut hint or NULL */
    bool is_sep;
    bool is_check;
    bool has_submenu;
    mzt_menu_action action_id;
} mzt_menu_entry;

typedef struct mzt_menu_def {
    const mzt_menu_entry *entries;
    int count;
} mzt_menu_def;

void mzt_build_top_extension_items(mzt_ui *ui, const mzt_ipc_state *st);
void mzt_ctx_sync_track_flags(mzt_ui *ui, const mzt_ipc_state *st);
const mzt_menu_def *mzt_get_menu_def(int menu_idx);
const mzt_menu_def *mzt_visible_menu_def(int menu_idx, const mzt_ipc_state *ipc);
const mzt_menu_def *mzt_stop_after_menu(const mzt_ipc_state *ipc);

typedef struct mzt_text_style {
    float size;
    int weight;
    uint32_t family;
} mzt_text_style;

typedef enum mzt_art_fallback_kind {
    MZT_FALLBACK_NONE = 0,
    MZT_FALLBACK_REAL = 1,
    MZT_FALLBACK_THUMBHASH = 2,
    MZT_FALLBACK_VINYL = 3,
} mzt_art_fallback_kind;

typedef struct mzt_art_telemetry_slot {
    uint64_t key_hash;
    uint8_t state;
} mzt_art_telemetry_slot;

typedef struct mzt_visible_row_meta {
    gishur_rect hit_rect;
    int64_t playlist_item_id;
    int global_index;
    int catalog_index;
    bool is_dir;
    bool is_separator;
    bool is_skeleton;
    bool is_held;
    bool renders_artwork;
    uint8_t fallback_kind; /* mzt_art_fallback_kind rendered in this frame */
    char occurrence_id[128];
    char title[192];
    char path[512];
    char parent_dir[512];
    char artwork_key[384];
    char ext_id[96];
    char ext_connection_id[128];
    char ext_artwork_ref[256];
    char ext_artwork_sha256[96];
    char recording_id[128];
    char release_id[128];
    char listing_id[128];
} mzt_visible_row_meta;

typedef struct mzt_active_col_spec {
    int col_kind;
    const char *label;
    bool right_align;
} mzt_active_col_spec;

typedef struct mzt_shell_metrics {
    float artist_list_h;
    float album_w;
    float album_h;
    float table_w;
    float table_h;
    float rs_queue_h;
} mzt_shell_metrics;

enum {
    MZT_TEXT_CACHE_WAYS = 4,
    MZT_TEXT_MEASURE_CACHE_SETS = 1024,
    MZT_TEXT_MEASURE_CACHE_SET_MASK = MZT_TEXT_MEASURE_CACHE_SETS - 1,
    MZT_TEXT_MEASURE_CACHE_SIZE = MZT_TEXT_MEASURE_CACHE_SETS * MZT_TEXT_CACHE_WAYS,
    MZT_TEXT_ELLIPSIZE_CACHE_SETS = 1024,
    MZT_TEXT_ELLIPSIZE_CACHE_SET_MASK = MZT_TEXT_ELLIPSIZE_CACHE_SETS - 1,
    MZT_TEXT_ELLIPSIZE_CACHE_SIZE = MZT_TEXT_ELLIPSIZE_CACHE_SETS * MZT_TEXT_CACHE_WAYS,
    MZT_TEXT_WRAP_CACHE_SETS = 256,
    MZT_TEXT_WRAP_CACHE_SET_MASK = MZT_TEXT_WRAP_CACHE_SETS - 1,
    MZT_TEXT_WRAP_CACHE_SIZE = MZT_TEXT_WRAP_CACHE_SETS * MZT_TEXT_CACHE_WAYS,
    MZT_ASCII_ADV_STYLE_CAP = 24,
    MZT_BOX_LUT_SIZE = 2048,
    MZT_BOX_LUT_MASK = MZT_BOX_LUT_SIZE - 1,
};

typedef struct mzt_ascii_adv_table {
    uint32_t size_bits;
    float ellipsis_w;
    float adv[96]; /* printable ASCII 0x20..0x7E advances in physical pixels */
    bool valid;
} mzt_ascii_adv_table;

typedef struct mzt_text_measure_entry {
    uint64_t hash;
    uint32_t style_id;
    uint32_t size_bits;
    uint32_t len;
    float width;
    char sample[64];
    bool valid;
} mzt_text_measure_entry;

typedef struct mzt_text_ellipsize_entry {
    uint64_t hash;
    uint32_t style_id;
    uint32_t size_bits;
    int32_t max_w_px;
    uint32_t src_len;
    uint32_t out_len;
    float out_width;
    char sample[64];
    char out_text[128];
    bool valid;
} mzt_text_ellipsize_entry;

typedef struct mzt_text_wrap_entry {
    uint64_t hash;
    uint32_t style_id;
    uint32_t size_bits;
    int32_t max_w_px;
    uint32_t src_len;
    uint32_t l1_len;
    uint32_t l2_off;
    char sample[64];
    bool valid;
} mzt_text_wrap_entry;

typedef struct mzt_gishur_scroll_cache {
    bool observed_queue;
    bool valid;
    uint64_t skin_rev;
    float small_px;
    float small_bold_px;
    float vw;
    float vh;
    float scale_x;
    float scale_y;
    float menu_h;
    float nav_h;
    float pb_h;
    mzt_view view;
    uint32_t flags;
    unsigned info_mask;
    int psb_target;
    int active_col_count;
    float col_w[MAX_ACTIVE_COLS];
    int row_h;
    uint32_t vis_count;
    int facet_vis;
    int facet_row_h;
    int album_vis_count;
    int album_cols;
    int album_rows_max;
    float tile_w;
    float tile_h;
    int expanded_row;
    int drawer_track_count;
    float drawer_h;
    int rs_q_vis;
    int rs_q_row_h;
    bool rs_footer;
    uint8_t queue_footer_state;
    uint32_t node_count;
    char active_ext_name[128];
    char attn_lbl[160];
    mzt_layout_config layout;
} mzt_gishur_scroll_cache;

typedef struct mzt_presolve_cache {
    bool valid;
    uint64_t skin_rev;
    float menu_h;
    float nav_h;
    float pb_h;
    float small_px;
    float vw;
    float vh;
    mzt_view view;
    mzt_sheet sheet;
    bool has_active_job;
    bool live_playlists;
    bool queue_synced_banner;
    bool library_music_explorer;
    int history_subtab;
    bool ext_in_detail;
    mzt_layout_config layout;
    mzt_shell_metrics metrics;
} mzt_presolve_cache;

typedef struct mzt_history_scroll {
    gishur_box viewport;
    double y;
    double max;
    mzt_smooth_scroller smooth;
    mzt_overlay_scrollbar sb;
} mzt_history_scroll;

typedef struct mzt_history_sel_key {
    int64_t id;
    char listen_id[34];
} mzt_history_sel_key;

typedef struct mzt_history_pane {
    mzt_history_scroll tabs[2];
    ush_selection *selection;
    int64_t drawn_query_serial;
    uint64_t drawn_scrobblers_revision;
    mzt_history_sel_key *pending_sel;
    size_t pending_sel_count;
    size_t pending_sel_rows; /* Rows to load before the search for these is over. */
    mzt_history_sel_key pending_anchor;
    mzt_history_sel_key pending_focus;
    bool has_pending_anchor;
    bool has_pending_focus;
    int64_t pending_sel_serial;
    bool pending_sel_active;
    char (*destinations)[96];
    int destination_count;
    int destination_cap;
    int inline_row;   /* -1 when the editor is closed */
    int inline_field; /* 0=name, 1=url */
    uint64_t inline_connection;
    uint64_t inline_revision;
    char inline_id[96];
    char inline_kind[32];
    char inline_original[256];
    p6_text_input inline_input;
    gishur_box inline_box;
    mzt_scrob_thresh_field thresh_field;
    uint64_t thresh_connection;
    uint64_t thresh_revision;
    uint64_t thresh_push_rev;
    int thresh_orig_percent;
    int thresh_orig_seconds;
    p6_text_input thresh_input;
    gishur_box thresh_box;
    gishur_box thresh_input_box;
    gishur_box thresh_pct_box;
    gishur_box thresh_secs_box;
    bool thresh_editable;
    bool thresh_drag_armed;
    bool thresh_drag_active;
    mzt_scrob_thresh_field thresh_drag_field;
    float thresh_drag_start_x;
    float thresh_drag_start_y;
    int thresh_drag_start_val;
    int thresh_drag_preview;
    double thresh_wheel_accum;
    mzt_scrob_thresh_field thresh_wheel_field;
} mzt_history_pane;

/* Only visibly overflowing, engaged labels retain a run. The bound covers all
 * Track Info fields plus a focused row, pointer row and a touch replay. */
typedef struct mzt_label {
    uint32_t surface;
    uint32_t field;
    const char *occurrence;
    uint64_t serial;
    bool focused;
    bool automatic;
    const gishur_box *target;
} mzt_label;

typedef struct mzt_marquees {
    ush_marquee_run runs[3 * MZT_MAX_TABLE_COLS + 6];
    size_t count;
    size_t seen;
    uint64_t now_ns;
    uint64_t deadline_ns;
    uint64_t tap_id;
    bool frame;
    bool pointer;
    ush_focus_modality focus;
    bool touch_down;
    bool tapped;
    float touch_x, touch_y;
} mzt_marquees;

typedef enum mzt_settings_page {
    MZT_SETTINGS_APPEARANCE, MZT_SETTINGS_LIBRARY,
    /* Stable IDs for accessibility clients and saved pins. */
    MZT_SETTINGS_QUEUE = 3, MZT_SETTINGS_OUTPUT, MZT_SETTINGS_RESUME,
    MZT_SETTINGS_RADIO, MZT_SETTINGS_SEARCH, MZT_SETTINGS_KEYS,
    MZT_SETTINGS_SCROBBLING, MZT_SETTINGS_RECOVERY, MZT_SETTINGS_PANELS,
    MZT_SETTINGS_ARTWORK, MZT_SETTINGS_ANALYSIS, MZT_SETTINGS_TRACK_INFO,
    MZT_SETTINGS_PAGES, MZT_SETTINGS_FIND = 100
} mzt_settings_page;

typedef struct mzt_appearance {
    mzt_theme_id theme;
    int height;
    bool cover, bottom, scroll;
} mzt_appearance;

typedef struct mzt_settings_hit {
    gishur_box box;
    const char *label;
    int action;
    bool selected, tab, toggle;
} mzt_settings_hit;

typedef struct mzt_settings_hub {
    bool open, searching, layout_tab;
    char skins[32][64];
    size_t skin_count;
    mzt_settings_page page;
    int keyboard, result;
    char query[64];
    gishur_box rail, body;
    mzt_settings_hit hits[48];
    int count;
    char error[128];
} mzt_settings_hub;

typedef enum mzt_prefetch_kind {
    MZT_PREFETCH_NONE = 0,
    MZT_PREFETCH_NAV_PLAYLISTS,
    MZT_PREFETCH_NAV_HISTORY,
    MZT_PREFETCH_NAV_FILES,
    MZT_PREFETCH_NAV_EXTENSIONS,
    MZT_PREFETCH_SIDEBAR_PLAYLIST,
} mzt_prefetch_kind;

typedef struct mzt_prefetch_state {
    mzt_prefetch_kind target_kind;
    int64_t target_id;
    char target_core_id[128];
    double since_ms;
    uint64_t deadline_ns;
    mzt_prefetch_kind inflight_kind;
    int64_t inflight_id;
    char inflight_core_id[128];
    mzt_prefetch_kind queued_kind;
    int64_t queued_id;
    char queued_core_id[128];
} mzt_prefetch_state;

struct mzt_ui {
    mzt_marquees marquees;
    umber *measure_core;
    ush_overlay_stack *overlays;
    p6_text_input *overlay_opener_input;
    SDL_MouseButtonFlags overlay_pressed;
    mzt_view overlay_opener_view;
    int overlay_opener_filter;
    mzt_renderer *renderer_mut;
    float scale_x;
    float scale_y;
    mzt_skin skin;
    uint64_t skin_rev;
    mzt_theme active_theme;
    const mzt_theme *theme;
    bool theme_ov_enabled[MZT_TCOL_COUNT];
    uint32_t theme_ov_rgba[MZT_TCOL_COUNT];
    bool theme_compare_base;
    mzt_icon_bank icon_bank;

    /* Cached SDL system cursors for splitter, column resize & text I-beam feedback */
    SDL_Cursor *cur_default;
    SDL_Cursor *cur_ew;
    SDL_Cursor *cur_ns;
    SDL_Cursor *cur_text;
    int active_cursor_kind; /* 0=default, 1=ew, 2=ns, 3=text */

    /* Caller-owned gishur arena */
    unsigned char *gishur_mem_raw;
    gishur_ctx *gctx;
    gishur_frame last_gframe;
    bool has_gframe;
    uint64_t env_rev;
    mzt_gishur_scroll_cache gishur_scroll_cache;

    /* Dedicated gishur arena for Modal Sheets + GISHUR_ATTACH_POPOVER */
    unsigned char *sheet_gishur_mem_raw;
    gishur_ctx *sheet_gctx;
    gishur_frame last_sheet_gframe;
    bool has_sheet_gframe;
    uint64_t sheet_env_rev;

    /* Declarative layout configuration, hash-aware workspace ownership & profile paths */
    mzt_paths paths;
    mzt_layout_config layout;
    char layout_path[PATH_MAX];
    char base_layout_sha256[65];
    bool workspace_locked; /* The saved adjustments belong to another layout. */
    bool layout_path_explicit;
    bool allow_legacy_overflow;
    bool workspace_dirty_runtime;

    /* Declarative keybindings.dsl state & one-time legacy state.sqlite migration */
    mzt_keybinds kb;
    char keybinds_path[PATH_MAX];
    bool demo_mode;
    bool kb_migrated_from_legacy;
    bool kb_legacy_export_checked;
    mzt_lib_panel_id lib_focus_panel;

    ush_drop_batch drop;
    const char *drop_refusal;
    bool drop_notice;

    /* Non-intrusive transient status / error notice */
    char status_notice[256];
    char file_notice[256]; /* Refused layout or skin file, repeated once the runtime answers. */
    double upgrade_said_ms; /* When the line about a finished upgrade was put there. */
    double status_notice_until_ms;
    const char *link_notice; /* Persistent, shown while no other notice is. NULL when linked. */
    bool status_notice_is_error;
    bool status_notice_is_warning;
    uint64_t seen_ipc_notice_seq;
    uint64_t seen_scrobbler_address;
    char scrob_draft_id[96]; /* the last address sent from the list, as typed */
    char scrob_draft[256];

    /* Pending cross-bridge requests from menu bar */
    bool request_toggle_studio;
    bool text_entry_changed; /* The window has not been told about the focused text box yet. */
    mzt_tray_action requested_tray_action;
    Uint64 tray_prompt_until;
    bool tray_quit_selected;
    mzt_popup_rect tray_card, tray_hide, tray_quit;
    bool request_arm_pin;

    /* View & interactive state */
    mzt_view view;
    mzt_sidebar_tab sidebar_tab;
    bool library_music_explorer;
    char explorer_expanded_album[128];
    char explorer_expanded_album_key[256];
    char selected_facet[192];
    char selected_album[128];
    char selected_album_key[256];
    mzt_local_source locate_source;
    uint64_t locate_serial;
    uint64_t locate_connection;
    uint64_t locate_library_rev;
    uint64_t locate_queue_row;
    uint64_t locate_queue_rev;
    bool locate_queue;
    bool locate_loading;
    int selected_playlist;
    mzt_observed_view observed;
    uint64_t observed_saved_rev;
    int64_t selected_playlist_id;
    char selected_playlist_core_id[128];
    char selected_playlist_name[192];
    bool playlist_restore_pending;
    bool selected_is_snapshot;
    char selected_snapshot_key[128];
    bool playlists_autosaved_collapsed;
    bool saved_queue_group_open[3]; /* 0=Saved queues, 1=Auto-saved, 2=Radio sessions (all folded by default) */
    mzt_pl_sb_entry *pl_sb_entries;
    int pl_sb_count;
    int pl_sb_cap;
    int *vis_pl_sb_indices;
    int vis_pl_sb_count;
    int vis_pl_sb_cap;
    double playlist_sidebar_scroll_y;
    double last_playlist_sidebar_max_scroll;
    mzt_smooth_scroller pl_sb_smooth;
    mzt_overlay_scrollbar pl_sb_sb;

    /* Uncapped multi-selection & focus state (selected_row mirrors focused_row) */
    int selected_row;
    ush_selection *row_selection;
    int *selected_rows;
    int selected_row_count;
    int selected_row_cap;
    int selection_anchor_row;
    int focused_row;
    mzt_library_marks library_marks;
    int last_table_total_rows;

    /* The workspace retains its pane and row while a player control owns the keyboard. */
    uint64_t player_focus;
    SDL_Keycode player_activation;

    /* Seek scrubbing & hover timestamp preview */
    bool seek_dragging;
    double seek_drag_ratio;
    gishur_box last_seek_box;
    bool has_last_seek_box;
    bool seek_hover_active;
    double seek_hover_ratio;
    float seek_hover_x;

    /* Row drag-to-reorder (Queue & Playlists) */
    bool row_drag_armed;
    bool row_drag_active;
    mzt_view row_drag_view;
    int row_drag_src_row;
    float row_drag_start_x;
    float row_drag_start_y;
    int row_drag_drop_row;
    uint64_t playlist_drag_serial, playlist_frame_serial;
    struct playlist_row_key *playlist_keys;
    size_t playlist_key_count;
    uint64_t playlist_key_serial;
    int playlist_key_sort;
    int64_t playlist_key_id;
    char playlist_key_core[128];
    bool playlist_anchor_lost;

    /* Library inline panel filter state (driven by bottom PanelSearchBar) */
    p6_text_input filter_artists_input;
    p6_text_input filter_albums_input;
    p6_text_input filter_tracks_input;
    int lib_active_filter_panel; /* -1=none, 0=artist, 1=album, 2=track */
    int lib_last_panel;          /* last focused/hovered library panel */
    bool lib_filter_dirty;
    double lib_filter_dirty_ms;

    /* On-demand bottom PanelSearchBar state (Library, Queue, Playlists, Files) */
    bool psb_open;
    mzt_psb_target psb_target;
    bool psb_fuzzy;
    p6_text_input psb_input;
    gishur_box last_psb_bar_box;
    gishur_box last_psb_text_box;
    gishur_box last_psb_prev_box;
    gishur_box last_psb_next_box;
    gishur_box last_psb_close_box;
    int *psb_matches;
    int psb_match_count;
    int psb_match_cap;
    int psb_match_cursor;
    int psb_total_rows;
    char psb_last_query[256];
    uint64_t psb_last_gen;

    /* Library floating corner button rects & pane bounds */
    gishur_box last_as_pane_box;
    gishur_box last_album_pane_box;
    gishur_box last_track_pane_box;
    gishur_box last_as_corner_box;
    gishur_box last_album_corner_box;
    gishur_box last_track_corner_box;
    bool track_cols_popover_open;
    mzt_popup_rect popup_track_cols_rect;
    bool hist_dest_popover_open;
    mzt_popup_rect popup_hist_dest_rect;

    /* AlbumGrid multi-select/marking & TrackTable sorting */
    struct mzt_album_mark {
        char key[256];
        char artist[128];
        uint64_t revision, connection;
        bool identified;
    } *album_marked_keys;
    int album_marked_count;
    int album_marked_cap;
    int album_cursor_idx;
    int album_shift_anchor;
    bool album_marks_from_mouse;
    int track_sort_col; /* -1 = natural album/track order, else COL_KIND_* */
    bool track_sort_desc;

    /* Shared track clipboard (Cut/Copy/Paste across Queue & Playlists) */
    char (*track_clipboard)[512];
    int track_clipboard_count;
    int track_clipboard_cap;

    /* QueueScreen Extension Radio Tuner bar hit boxes */
    gishur_box last_tuner_bar_box;
    gishur_box last_tuner_close_box;
    gishur_box *tuner_chip_boxes;
    int tuner_chip_box_count;
    int tuner_chip_box_cap;

    /* RightSidebar TrackInfoPanel clickable link boxes & sidebar Queue Load More */
    gishur_box rs_info_link_boxes[6];
    bool rs_info_link_valid[6];
    mzt_track_navigation rs_info_navigation;
    uint64_t rs_info_track_gen;
    int rs_info_hover_field;
    gishur_box last_queue_load_more_box, last_rs_load_more_box;
    gishur_box last_queue_autoplay_reason_box, last_rs_autoplay_reason_box;
    gishur_box last_queue_autoplay_action_box, last_rs_autoplay_action_box;
    gishur_box last_queue_radio_retry_box, last_rs_radio_retry_box;
    int64_t last_queue_radio_retry_req_id, last_rs_radio_retry_req_id;
    bool queue_radio_hold_pending;
    mzt_queue_radio_start queue_radio_last_pending;
    double queue_radio_last_since_ms;
    mzt_extension_session last_ext_radio_session;
    char autoplay_hover_buf[256];
    uint64_t queue_button_revision, queue_button_connection, queue_button_incarnation;
    double queue_wheel_ms, rs_queue_wheel_ms;
    ush_paging queue_pages, rs_queue_pages;
    struct {
        uint64_t ticket, connection, incarnation, revision;
        int total;
        bool sidebar, had_cursor;
        char session[sizeof(((mzt_ipc_state *)0)->queue_session_id)];
    } queue_request;
    int queue_sep_index;
    uint64_t queue_sep_revision, queue_sep_connection, queue_sep_incarnation;
    int queue_sep_total;
    bool queue_sep_hidden;
    uint64_t queue_sep_hidden_connection, queue_sep_hidden_incarnation;
    char queue_sep_hidden_session[sizeof(((mzt_ipc_state *)0)->queue_session_id)];
    char queue_sep_hidden_run[sizeof(((mzt_ipc_state *)0)->queue_autoplay_run)];
    int queue_sep_hidden_gen_count;

    /* PlayerBar StopAfter indicator & NavigationBar extension attention badge */
    gishur_box last_pb_stop_after_box;
    gishur_box last_nav_ext_attn_box;
    char nav_ext_attn_id[96];

    /* Playlists sidebar multi-select */
    int *pl_sb_sel_rows;
    int pl_sb_sel_count;
    int pl_sb_sel_cap;
    int pl_sb_sel_anchor;
    int pl_sb_focus_row;
    int pl_sb_press_row;
    bool pl_sb_press_shift;
    bool pl_sb_press_ctrl;
    bool playlist_items_focused;
    enum { MZT_PL_SAVED, MZT_PL_NEWEST, MZT_PL_OLDEST } playlist_sort;
    double pl_hold_scroll_y;
    double pl_switch_since_ms;
    int64_t pl_switch_target_id;
    char pl_switch_target_core_id[128];
    bool pl_switch_holding;
    bool pl_reset_scroll_on_load;
    uint64_t pl_connect_prefetch_conn;
    uint64_t pl_connect_prefetch_rev;
    int64_t pl_connect_prefetch_id;
    char pl_connect_prefetch_core_id[128];
    bool pl_sb_loading_skel;
    gishur_box pl_sb_skel_box;
    bool history_loading_skel;
    gishur_box history_skel_box;

    /* Files per-directory selection memory & hint bar close hit box */
    mzt_files_visit *files_dir_mem;
    int files_dir_mem_count;
    int files_dir_mem_cap;
    mzt_files_visit *files_history;
    size_t files_history_count;
    size_t files_history_cap;
    size_t files_history_cursor;
    bool files_restore_pending;
    bool files_restore_from_history;
    char files_restore_selection[PATH_MAX];
    bool files_browse_pending;
    double files_browse_ms;        /* when it was asked for; an older listing is read again */
    bool files_outside;            /* last known side of the library roots of the open folder */
    bool files_show_unsupported;
    double files_scroll_y;
    gishur_box last_files_hint_close_box;

    bool autoplay_enabled;
    int track_preference; /* 0=none, 1=liked, -1=disliked */
    bool queue_synced_banner;
    bool queue_linked;
    bool queue_live_mirror;
    bool hide_queue_play_next_badge;
    bool show_queue_play_next_title;
    uint64_t diff_queue_rev;
    uint64_t diff_playlists_rev;
    uint64_t diff_connection;
    int diff_play_next_end;
    int diff_current_index;
    char diff_source_key[128];
    uint64_t radio_reason_rev;
    uint64_t radio_reason_queue_rev;
    uint64_t radio_reason_connection;

    uint64_t read_dismissed[MZT_READ_SCOPE_COUNT];
    gishur_box read_retry_boxes[MZT_READ_SCOPE_COUNT];
    gishur_box read_dismiss_boxes[MZT_READ_SCOPE_COUNT];
    gishur_box output_warning_box;
    gishur_box dsd_accept_box;
    gishur_box dsd_decline_box;
    uint64_t dsd_drawn_id;
    int dsd_seconds_drawn;

    double hover_deadline_ms;
    bool hover_due;
    bool hover_target;
    bool hover_visible;
    const char *hover_text;
    gishur_box hover_box;
    int hover_album_play_idx;
    gishur_box hover_album_play_box;
    bool window_focused;
    double last_wheel_ms;
    mzt_prefetch_state prefetch;
    uint64_t prefetch_expire_deadline_ns;

    /* Menu bar, anchored context menus, modals & floating popovers */
    int open_menu_idx; /* -1 or 0..9 */
    bool compact_menu_open;
    bool ext_dropdown_open;
    bool ext_acct_popover_open;
    bool prev_ext_acct_popover_open;
    uint64_t seen_ext_accounts_rev;
    char live_ext_avatar_probe_ext[96];
    char live_ext_avatar_probe_conn[96];
    int64_t live_ext_avatar_probe_gen;
    uint64_t live_ext_avatar_probe_ipc_gen;
    bool ext_dest_overflow_open;
    bool volume_popover_open;
    bool heart_menu_open;
    bool group_by_dropdown_open;
    bool album_sort_dropdown_open;
    bool files_root_dropdown_open;
    bool diff_modal_open;
    bool diff_include_ephemeral;
    bool menu_show_guessed_meta;
    bool menu_compact_menu;
    bool menu_tray_icon;
    bool menu_adventurous;
    mzt_ctx_menu ctx_menu;
    mzt_modal_kind active_modal;
    struct {
        mzt_playlist_album *albums;
        size_t count;
        int marks;
        int cursor;
        uint64_t connection, revision, push, list_revision;
        char generation[96];
    } album_add;
    char modal_add_pl_path[512];
    char modal_add_pl_title[192];
    char (*modal_add_pl_paths)[512];
    int modal_add_pl_path_count;
    int modal_add_pl_path_cap;
    mzt_playlist_add_item *modal_add_pl_items;
    int modal_add_pl_item_count;
    int modal_add_pl_item_cap;
    mzt_playlist_add_item *track_clipboard_items;
    mzt_smooth_scroller add_pl_smooth;
    mzt_popup_scroll popup_scroll[MZT_POPUP_SCROLL_COUNT];
    mzt_popup_rect popup_modal_scroll_rect;
    char visible_skins[32][64];
    int visible_skin_count;
    double add_pl_scroll_y;
    double add_pl_max_scroll;
    mzt_overlay_scrollbar add_pl_sb;
    p6_text_input add_pl_search_input;
    int add_pl_selected_idx;
    int64_t add_pl_selected_id;
    char add_pl_selected_core_id[128];
    char add_pl_selected_observed_id[128];
    mzt_smooth_scroller diff_modal_smooth;
    double diff_modal_scroll_y;
    double diff_modal_max_scroll;
    mzt_overlay_scrollbar diff_modal_sb;
    mzt_smooth_scroller files_root_smooth;
    double files_root_scroll_y;
    double files_root_max_scroll;
    mzt_popup_rect popup_menu_rect;
    mzt_popup_rect popup_compact_picker_rect;
    int compact_picker_hover;
    mzt_popup_rect popup_ext_rect;
    mzt_popup_rect popup_ext_acct_rect;
    mzt_popup_rect popup_ext_dest_overflow_rect;
    int ext_dest_overflow_first;
    mzt_top_extension_item *top_extension_items;
    size_t top_extension_count;
    size_t top_extension_cap;
    mzt_ext_drop_item *ext_drop_items;
    int ext_drop_count;
    int ext_drop_cap;
    mzt_popup_rect popup_vol_rect;
    mzt_popup_rect popup_vol_slider_rect;
    mzt_popup_rect popup_heart_rect;
    mzt_popup_rect popup_modal_rect;
    mzt_popup_rect popup_modal_close_rect;
    mzt_popup_rect popup_toast_rect;
    mzt_popup_rect popup_group_by_rect;
    mzt_popup_rect popup_album_sort_rect;
    mzt_popup_rect popup_files_root_rect;
    mzt_popup_rect popup_add_pl_list_rect;
    mzt_popup_rect popup_add_pl_new_rect;
    mzt_popup_rect popup_add_pl_search_rect;
    mzt_popup_rect popup_add_pl_search_clear_rect;
    mzt_popup_rect popup_add_pl_confirm_rect;
    mzt_popup_rect popup_add_pl_close_x_rect;
    mzt_popup_rect popup_diff_include_rect;
    mzt_popup_rect popup_diff_list_rect;
    mzt_popup_rect popup_diff_btn_update_rect;
    mzt_popup_rect popup_diff_btn_reset_rect;
    mzt_popup_rect popup_diff_fork_rect;
    mzt_popup_rect popup_diff_remote_rect;

    /* Reusable text-prompt modal state (New Playlist, Rename Playlist, Save Queue As) */
    mzt_prompt_action prompt_action;
    char prompt_title[96];
    char prompt_label[160];
    char prompt_placeholder[96];
    char prompt_ok_label[48];
    int64_t prompt_target_pl_id;
    char prompt_target_pl_core_id[128];
    char prompt_extension_id[96];
    char prompt_extension_action[65];
    p6_text_input modal_text_input;
    mzt_popup_rect popup_prompt_input_rect;
    mzt_popup_rect popup_prompt_ok_rect;
    mzt_popup_rect popup_prompt_cancel_rect;
    mzt_popup_rect popup_prompt_back_rect;
    mzt_popup_rect popup_prompt_close_x_rect;

    /* Cached inner text viewport rects for p6_text_input hit/drag/IME area sync */
    gishur_box last_search_text_box;
    gishur_box last_ext_search_text_box;
    gishur_box last_filter_text_box[3];
    gishur_box last_prompt_text_box;
    gishur_box last_add_pl_search_text_box;
    uint64_t last_caret_blink_phase;

    /* Draggable splitters, column resize/reorder & tab drag-reorder state */
    mzt_splitter_id hover_splitter;
    mzt_splitter_id drag_splitter;
    float drag_split_start_pos;
    float drag_split_start_vals[3];
    float drag_split_total_span;
    mzt_popup_rect split_rects[7]; /* indexed by mzt_splitter_id */

    int hover_col_handle;
    int drag_col_handle;
    bool drag_col_is_ext;
    float drag_col_start_x;
    mzt_col_table drag_col_start_table;
    mzt_col_solved drag_col_start_solved;
    mzt_col_solved last_solved_cols;
    float last_col_x[MAX_ACTIVE_COLS];
    float last_col_w[MAX_ACTIVE_COLS];
    gishur_box last_hist_hdr_box;

    int drag_col_reorder_vis;
    bool drag_col_reorder_is_ext;
    bool drag_col_reorder_active;
    float drag_col_reorder_start_x;
    float drag_col_last_swap_x;
    int drag_col_last_swap_dir;

    int drag_tab_view;
    bool drag_tab_active;
    float drag_tab_start_x;
    float drag_tab_start_y;
    float drag_tab_last_swap_x;
    int drag_tab_last_swap_dir;
    bool suppress_next_tab_click;

    /* SmoothScroller physics + OverlayScrollBar controllers */
    mzt_smooth_scroller list_smooth;
    mzt_smooth_scroller facet_smooth;
    mzt_smooth_scroller album_smooth;
    mzt_smooth_scroller rs_queue_smooth;
    mzt_overlay_scrollbar list_sb;
    mzt_overlay_scrollbar facet_sb;
    mzt_overlay_scrollbar album_sb;
    mzt_overlay_scrollbar rs_queue_sb;
    double album_scroll_y;
    double rs_queue_scroll_y;
    gishur_box rs_queue_vp;
    ush_selection *rs_queue_sel;
    mzt_conn_state rs_queue_conn;
    uint64_t rs_queue_revision;
    uint64_t rs_queue_incarnation;
    int rs_queue_total;
    struct mzt_queue_row_key *rs_queue_keys;
    size_t rs_queue_keys_count;
    uint64_t rs_queue_slice_rev;
    int rs_queue_slice_offset;
    size_t rs_queue_slice_count;
    char (*rs_queue_pending_sel)[128];
    size_t rs_queue_pending_sel_count;
    char rs_queue_pending_anchor[128];
    char rs_queue_pending_focus[128];
    bool rs_queue_has_pending_anchor;
    bool rs_queue_has_pending_focus;
    bool rs_queue_pending_sel_active;
    int rs_queue_drag_row;
    int rs_queue_drop_row;
    float rs_queue_drag_start_y;
    double rs_queue_drag_ms;
    bool rs_queue_drag_active;
    bool rs_queue_dragged_click;
    struct mzt_rs_queue_action *rs_queue_action;
    double last_list_max_scroll;
    double last_list_real_max_scroll;
    double last_facet_max_scroll;
    double last_album_max_scroll;
    double last_rs_queue_max_scroll;
    double last_rs_queue_real_max_scroll;
    float last_vw;
    float last_vh;

    /* Files view state */
    bool files_freeroam;
    char files_current_path[PATH_MAX];
    char files_lib_path[PATH_MAX];
    char files_freeroam_path[PATH_MAX];
    char files_loaded_dir[PATH_MAX];
    bool files_loaded_freeroam;
    mzt_file_entry *files_entries;
    int files_entry_count;
    int files_entry_cap;

    /* History & Scrobblers state (shared by in-window view & native in-window modal) */
    int history_subtab; /* 0=Listening history, 1=Scrobblers */
    mzt_history_pane history_view;
    mzt_history_pane history_modal;
    int history_modal_subtab;
    bool scrobbler_offline_mode;
    int scrobbler_backfill_svc_idx; /* 0=listenbrainz, 1=lastfm */

    mzt_hist_hit *hist_hits;
    int hist_hit_count;
    int hist_hit_cap;
    int64_t forget_target_id;
    bool forget_include_imported;
    mzt_popup_rect forget_imported_rect;
    int64_t forget_query_serial;
    uint64_t forget_connection_generation;
    mzt_modal_kind forget_return_modal;
    char forget_target_title[192];
    char forget_target_artist[192];
    mzt_popup_rect popup_confirm_ok_rect;
    mzt_popup_rect popup_confirm_cancel_rect;

    /* Modular Qt-parity dialog engine state */
    mzt_dialog_state dlg;

    /* Extensions Catalogue state (dynamically grown, zero fixed caps) */
    int ext_subtab;
    char ext_active_dest[65];
    mzt_session_state session_observed;
    double session_flush_ms;
    bool session_dirty;
    bool rs_queue_scroll_restore;
    bool library_scroll_restore;
    bool album_scroll_restore;
    bool history_scroll_restore;
    bool ext_scroll_restore;
    bool *ext_sec_collapsed;
    int ext_sec_collapsed_cap;
    mzt_ext_carousel_scroll *ext_sec_scroll;
    int ext_sec_scroll_cap;
    mzt_ext_carousel_zone *ext_carousels;
    int ext_carousel_count;
    int ext_carousel_cap;
    mzt_ext_hdr_zone *ext_hdr_zones;
    int ext_hdr_zone_count;
    int ext_hdr_zone_cap;
    ush_selection *ext_sel;
    int ext_sel_anchor;
    int ext_sel_focus;
    int ext_sel_section;
    struct mzt_ext_sel_key *ext_item_keys;
    size_t ext_item_keys_count;
    uint64_t ext_item_keys_rev;
    uint64_t ext_item_keys_content;
    int *ext_vis_order;
    float *ext_vis_order_y;
    float *ext_vis_order_h;
    int ext_vis_order_count;
    int ext_vis_order_cap;
    int ext_sort_col;
    bool ext_sort_desc;
    int ext_sort_prev_col;
    bool ext_sort_prev_desc;
    bool ext_sort_cache_valid;
    uint64_t ext_sort_cache_content_id;
    uint64_t ext_sort_cache_items_rev;
    size_t ext_sort_cache_item_count;
    size_t ext_sort_cache_section_count;
    int ext_sort_cache_col;
    bool ext_sort_cache_desc;
    int *ext_sort_cache_rows;
    int *ext_sort_cache_pos;
    int ext_sort_cache_cap;
    int *ext_sort_cache_sec_off;
    int *ext_sort_cache_sec_cnt;
    int ext_sort_cache_sec_cap;
    mzt_ext_vis_art *ext_vis_art;
    int ext_vis_art_count;
    int ext_vis_art_cap;
    mzt_ext_tab_pref *ext_tab_prefs;
    int ext_tab_pref_count;
    int ext_tab_pref_cap;
    mzt_ext_shelf_pref *ext_shelf_prefs;
    int ext_shelf_pref_count;
    int ext_shelf_pref_cap;
    mzt_ext_discovered_shelf *ext_disc_shelves;
    int ext_disc_shelf_count;
    int ext_disc_shelf_cap;
    int ext_dest_overflow_ids[64];
    int ext_dest_overflow_count;
    ush_paging ext_paging;
    uint64_t ext_page_ticket;
    uint64_t ext_eager_content_id;
    size_t ext_page_start_count;
    int ext_page_section;
    bool ext_page_measured;
    float ext_page_width, ext_page_height;
    double ext_input_ms;
    int ext_input_section;
    uint64_t ext_menu_content, ext_menu_items_rev;
    bool ext_menu_cached;
    float ext_last_hero_full_h;
    float ext_last_vp_h;
    char ext_cache_anchor[65];
    uint64_t ext_cache_content, ext_cache_connection;
    double ext_cache_offset;
    int ext_cache_ordinal;
    bool ext_cache_repaint;
    p6_text_input ext_search_input;
    bool ext_search_open;
    float ext_search_anim_t;
    float ext_search_anim_from;
    float ext_search_anim_target;
    double ext_search_anim_start_ms;
    bool ext_search_anim_active;
    gishur_box ext_search_pill_box;
    gishur_box ext_search_clear_box;
    gishur_box ext_dest_overflow_btn_box;
    double ext_scroll_y;
    double last_ext_max_scroll;
    double last_ext_real_max_scroll;
    gishur_box ext_skel_tail_box;
    bool skel_drawn_this_frame;
    bool list_local_loading_skel;
    double skel_since_ms;
    double skel_now_ms;
    double skel_test_now_ms;
    uint64_t skel_deadline_ns;
    struct {
        uint64_t key;
        double since_ms;
        bool seen;
    } skel_local_waits[4];
    mzt_smooth_scroller ext_smooth;
    mzt_overlay_scrollbar ext_sb;
    mzt_ext_nav_entry *ext_nav_stack;
    int ext_nav_count;
    int ext_nav_cap;
    mzt_ext_history *ext_histories;
    mzt_ext_history *ext_history;
    bool ext_visit_pending;
    bool ext_visit_restoring;
    mzt_ext_hit *ext_hits;
    int ext_hit_count;
    int ext_hit_cap;

    /* Extensions Manager sheet state (dynamically grown, zero fixed caps) */
    int ext_mgr_selected;
    bool ext_mgr_show_retired;
    bool ext_mgr_vault_expanded;
    bool ext_mgr_manage_open;
    bool ext_mgr_storage_open;
    char ext_disable_target[96];
    gishur_box report_warning_box;
    char report_warning_id[96], report_confirm[65], report_focus[65];
    double catalogue_notice_since_ms;
    bool catalogue_notice_pending;
    char catalogue_notice_ext_id[96];
    mzt_ext_mgr_hit_kind report_focus_kind;
    gishur_box ext_disable_confirm_box;
    gishur_box ext_disable_cancel_box;
    uint64_t picker_epoch;
    bool ext_mgr_install_open;
    uint64_t ext_mgr_notice_seen_rev;
    gishur_box ext_mgr_manage_anchor;
    gishur_box ext_mgr_manage_rect;
    gishur_box ext_mgr_storage_anchor;
    gishur_box ext_mgr_storage_rect;
    int ext_mgr_popup_hover;
    bool system_dark;
    bool system_reduced_motion;
    bool system_reduced_transparency;
    double ext_mgr_list_scroll_y;
    double ext_mgr_list_max_scroll;
    mzt_smooth_scroller ext_mgr_list_smooth;
    mzt_overlay_scrollbar ext_mgr_list_sb;
    double ext_mgr_detail_scroll_y;
    double ext_mgr_detail_max_scroll;
    mzt_smooth_scroller ext_mgr_detail_smooth;
    mzt_overlay_scrollbar ext_mgr_detail_sb;
    bool ext_mgr_prefs_open;
    bool ext_mgr_prefs_dirty;
    bool ext_mgr_prefs_focus_edited;
    bool ext_mgr_prefs_inflight_reset;
    uint32_t ext_mgr_prefs_inflight_mask;
    uint32_t ext_mgr_prefs_inflight_text_mask;
    char ext_mgr_prefs_ext_id[96];
    uint64_t ext_mgr_prefs_synced_serial;
    int ext_mgr_prefs_field_count;
    mzt_ext_pref_draft_val ext_mgr_prefs_draft[MZT_EXT_SETTINGS_MAX_FIELDS];
    int ext_mgr_prefs_focus_field;
    p6_text_input ext_prefs_input;
    gishur_box last_ext_prefs_text_box;
    int ext_mgr_prefs_choice_open;
    gishur_box ext_mgr_prefs_choice_anchor;
    gishur_box ext_mgr_prefs_choice_rect;
    double ext_mgr_prefs_choice_scroll_y;
    double ext_mgr_prefs_choice_max_scroll;
    char ext_mgr_prefs_notice[256];
    bool ext_mgr_prefs_notice_is_error;
    double ext_mgr_prefs_scroll_y;
    double ext_mgr_prefs_max_scroll;
    mzt_smooth_scroller ext_mgr_prefs_smooth;
    mzt_overlay_scrollbar ext_mgr_prefs_sb;
    char live_ext_settings_id[96];
    uint64_t live_ext_settings_conn;
    uint64_t live_seen_ext_settings_rev;
    p6_text_input ext_install_input;
    gishur_box last_ext_install_text_box;
    p6_text_input ext_signin_text_input;
    gishur_box last_ext_signin_text_box;
    int ext_signin_selected_choice;
    bool live_ext_vault_requested;
    double live_ext_signin_poll_ms;
    mzt_ext_mgr_hit *ext_mgr_hits;
    int ext_mgr_hit_count;
    int ext_mgr_hit_cap;

    /* Live IPC v2 view synchronization state */
    bool live_lib_init_requested;
    uint64_t live_seen_lib_rev;
    double live_lib_last_refresh_ms;
    bool live_lib_was_inflight;
    bool live_lib_was_scan_running;
    mzt_sidebar_tab live_lib_tab_sent;
    char live_lib_group_mode_sent[32];
    char live_lib_album_sort_sent[24];
    bool live_lib_album_sort_desc_sent;
    bool live_lib_album_rev_groups_sent;
    char live_lib_track_sort_sent[24];
    bool live_lib_track_sort_desc_sent;
    char *live_lib_artist_filter_sent;
    char *live_lib_album_filter_sent;
    char *live_lib_track_filter_sent;
    char live_lib_facet_sent[192];
    char live_lib_album_sent[256];
    int live_lib_artist_req_off;
    int live_lib_album_req_off;
    int live_lib_track_req_off;
    bool live_radio_init_requested;

    uint64_t live_search_ranking_rev;
    bool live_search_dirty;
    double live_search_dirty_ms;
    char *live_search_sent;
    bool live_search_fuzzy;
    bool live_search_fuzzy_sent;
    int live_search_req_off;

    bool live_playlists_requested;
    uint64_t live_seen_playlists_rev;
    uint64_t live_seen_playlist_list_rev;
    char live_store_generation[96];
    int64_t live_playlist_tracks_id_sent;
    char live_playlist_tracks_core_sent[128];
    char live_snapshot_key_sent[128];

    bool live_files_roots_requested;
    bool live_files_list_requested;
    bool live_files_active;
    char live_files_dir_sent[PATH_MAX];

    int live_history_surface;
    int live_history_subtab;
    uint64_t live_history_connection;
    uint64_t live_seen_scrobble_rev;
    bool live_history_dirty;

    bool live_ext_list_requested;
    uint64_t live_seen_ext_rev;
    uint64_t live_seen_vault_ext_rev;
    uint64_t live_vault_connection;
    uint64_t live_ext_retry_rev;
    char live_ext_opened_id[128];
    uint64_t live_seen_track_link_seq;
    char live_ext_dest_sent[65];
    int live_ext_subtab_sent;

    uint64_t live_art_current_gen_sent;
    bool live_art_current_requested;
    bool live_art_current_damage_checked;
    uint64_t live_seen_art_inval_rev;
    uint64_t live_seen_ext_ready_gen;

    /* Desired-set artwork-sync throttle, scroll idle/velocity & calm arrival transitions */
    double art_scroll_last_move_ms;
    double art_scroll_sample_ms;
    double art_scroll_last_y;
    double art_scroll_velocity_vps;
    double art_scroll_dir;
    bool art_scroll_force_idle;
    int art_scroll_last_view;
    uint64_t art_sync_last_hash;
    double art_sync_last_sent_ms;
    bool art_sync_dirty;
    bool art_retry_visible;
    uint64_t art_local_visible[MZT_ART_SYNC_MAX_ITEMS];
    size_t art_local_count;
    bool art_sync_last_was_moving;
    double frame_now_ms;
    bool art_fade_active;
    mzt_art_arrival_entry art_arrivals[MZT_ART_ARRIVAL_CAP];
    mzt_art_telemetry_slot art_fallback_seen[256];
    mzt_art_telemetry_slot art_skip_seen[128];

    /* Scroll & pointer state */
    double queue_scroll_y;
    double library_scroll_y;
    double search_scroll_y;
    double facet_scroll_y;
    float mouse_x;
    float mouse_y;
    p6_text_input search_input;
    double last_nonzero_volume;

    /* Library catalog derived from live IPC or preview fallback */
    mzt_catalog catalog;
    uint64_t catalog_build_gen;
    const mzt_ipc_state *cat_cache_ipc;
    mzt_conn_state cat_cache_conn;
    uint64_t cat_cache_state_ver;
    uint64_t cat_cache_rating_ver;
    size_t cat_cache_artists;
    size_t cat_cache_albums;
    size_t cat_cache_tracks;
    size_t cat_cache_queue;
    mzt_sidebar_tab cat_cache_tab;
    char cat_cache_group_mode[32];
    char cat_cache_albums_sort[24];
    bool cat_cache_albums_sort_desc;
    bool cat_cache_albums_rev_groups;
    int cat_cache_track_sort_col;
    bool cat_cache_track_sort_desc;
    char *cat_cache_artist_filter;
    char *cat_cache_album_filter;
    char *cat_cache_track_filter;
    char cat_cache_facet[192];
    char cat_cache_album[128];
    char cat_cache_album_key[256];
    bool cat_cache_valid;

    /* Offline Search / Playlists filtered index cache */
    bool tmp_flt_cache_valid;
    mzt_view tmp_flt_cache_view;
    uint64_t tmp_flt_cache_cat_gen;
    int tmp_flt_cache_count;
    bool tmp_flt_cache_is_snap;
    int tmp_flt_cache_playlist;
    char *tmp_flt_cache_query;

    /* Active track resolution cache */
    bool active_tr_cache_valid;
    uint64_t active_tr_cache_cat_gen;
    char active_tr_cache_path[512];
    char active_tr_cache_title[256];
    int active_tr_cache_index;

    /* Presolved shell metrics cache, O(1) gishur box LUT, and text measurement/ellipsize caches */
    mzt_presolve_cache presolve_cache;
    uint64_t box_lut_keys[MZT_BOX_LUT_SIZE];
    uint32_t box_lut_idx[MZT_BOX_LUT_SIZE];
    uint32_t box_lut_gen[MZT_BOX_LUT_SIZE];
    uint32_t box_lut_cur_gen;
    const gishur_box *box_lut_boxes;
    uint64_t box_lut_seq;
    bool box_lut_valid;
    umber *text_cache_core;
    float text_cache_sx;
    float text_cache_sy;
    mzt_text_measure_entry text_measure_cache[MZT_TEXT_MEASURE_CACHE_SIZE];
    uint8_t text_measure_rr[MZT_TEXT_MEASURE_CACHE_SETS];
    mzt_text_ellipsize_entry text_ellipsize_cache[MZT_TEXT_ELLIPSIZE_CACHE_SIZE];
    uint8_t text_ellipsize_rr[MZT_TEXT_ELLIPSIZE_CACHE_SETS];
    mzt_text_wrap_entry text_wrap_cache[MZT_TEXT_WRAP_CACHE_SIZE];
    uint8_t text_wrap_rr[MZT_TEXT_WRAP_CACHE_SETS];
    mzt_ascii_adv_table ascii_adv_cache[MZT_ASCII_ADV_STYLE_CAP];

    /* Settings & Auth Sheets (P6b + P6c) */
    mzt_settings_hub hub;
    mzt_sheet active_sheet;
    p6_select repeat_select;
    p6_select shuffle_select;
    p6_numeric volume_numeric;
    bool initial_ipc_synced;
    double last_synced_volume;
    char last_synced_repeat[32];
    char last_synced_shuffle[32];

    char auth_token_buf[256];
    p6_password_field auth_password;
    p6_toggle auth_reveal_toggle;
    uint32_t auth_clipboard_blocked_count;
    char auth_notice[192];
    bool auth_notice_is_error;
    bool auth_submitted;
    bool text_arena_has_revealed_secret;

    /* Hit-test metadata from last solved frame (dynamically grown, zero fixed cap) */
    mzt_visible_row_meta *vis_rows;
    int vis_row_count;
    int vis_row_cap;
    int *vis_facet_indices;
    int vis_facet_count;
    int vis_facet_cap;
    int *vis_album_indices;
    int vis_album_count;
    int vis_album_cap;
    mzt_visible_row_meta *vis_rs_rows;
    int vis_rs_row_count;
    int vis_rs_row_cap;
    mzt_visible_row_meta *vis_drawer_rows;
    int vis_drawer_row_cap;
    int vis_drawer_row_count;
    int *tmp_drawer_indices;
    int tmp_drawer_cap;
    int *tmp_filtered_indices;
    int tmp_filtered_cap;
    mzt_active_col_spec active_cols[MAX_ACTIVE_COLS];
    int active_col_count;
    int rating_col_slot;
    float last_list_viewport_h;
    float last_table_w;

    /* Per-frame Umber command + clip + text scratch buffers */
    umber_command cmds[MAX_COMMANDS];
    uint32_t cmd_count;
    int32_t clips[MAX_CLIPS * 4];
    uint32_t clip_count;
    char text_arena[TEXT_ARENA_CAP];
    size_t text_used;

    bool queue_frame_valid, queue_focus_lost;
    uint64_t queue_frame_revision, queue_frame_connection, queue_frame_incarnation;
    struct mzt_queue_row_key *queue_frame_keys;
    size_t queue_frame_keys_count;
    int queue_frame_offset;
    size_t queue_frame_count;
    struct mzt_queue_move *queue_drag, *queue_moved;
    struct mzt_queue_action *queue_action;

    uint64_t files_rendered_revision;
    bool files_sort_desc;
    bool files_reverse_groups;
    char files_sort_field[24];
    mzt_files_visit files_refresh;
    mzt_files_explorer files_x;
    mzt_ipc *files_ipc;            /* borrowed client that serves explorer listings, or NULL */
    char files_filter_applied[256]; /* filter that files_entries was last reduced with */
    int files_drag_scroll;         /* 1 + mzt_files_scroll_id of a dragged scrollbar, 0 when idle */
    float files_drag_grab;         /* pointer distance from the start of the dragged thumb */
    char files_store_generation[96]; /* store the roots and rows on show came from */
    bool files_state_loaded;       /* pinned, recent and expanded folders were read */

    /* A submenu retains the parent cursor. Context rows own their own hover. */
    struct {
        uint64_t owner;
        int row;
        double top;
        char source[128];
        char target[PATH_MAX];
        bool invoke;
        bool needs_input;
    } menu_cursor;
    SDL_Keycode menu_release;
    bool context_keyboard;
    bool menu_opener_keyboard;
};

/* Core helpers (ui_core.c) */
mzt_text_style mzt_style_info(uint32_t style_id);
mzt_text_style mzt_style_info_for(const mzt_ui *ui, uint32_t style_id);
float mzt_ui_menu_height(const mzt_ui *ui);
float mzt_ui_nav_height(const mzt_ui *ui);
bool mzt_player_control_box(const mzt_ui *ui, const mzt_ipc_state *st, uint64_t id, gishur_box *box);
float mzt_ui_player_height(const mzt_ui *ui);
float mzt_ui_control_radius(const mzt_ui *ui);
float mzt_ui_card_radius(const mzt_ui *ui);
gishur_status mzt_gishur_umber_measure(void *user_data, gishur_id node_id,
                                       const gishur_text_spec *text,
                                       const gishur_text_constraint *constraint,
                                       gishur_paragraph_result *out_result);
gishur_hit_config mzt_ui_hit_config(void);
gishur_hit_config mzt_ui_hit_config_for(const mzt_ui *ui);
const char *mzt_arena_printf(mzt_ui *ui, const char *fmt, ...);
const char *mzt_arena_ellipsize(mzt_ui *ui, const char *src, float max_w, uint32_t style_id);
void mzt_format_duration(double sec, char out[32]);
/* Milliseconds from a frame drawn at elapsed_sec until playback changes what it shows:
 * half a physical pixel of seekbar, or the next value of the elapsed time label. */
double mzt_playback_redraw_ms(double elapsed_sec, double duration_ms, double rate, double seek_px, double frame_ms);
void mzt_format_bytes(uint64_t bytes, char out[24]);
uint16_t mzt_push_clip(mzt_ui *ui, const gishur_box *b);
uint16_t mzt_push_clip_intersect(mzt_ui *ui, const gishur_box *b, uint16_t parent_clip);
void mzt_emit_fill_xywh(void *ctx, uint32_t elem, float x, float y, float w, float h,
                        float r, uint32_t col, uint16_t clip);
void mzt_emit_border_xywh(void *ctx, uint32_t elem, float x, float y, float w, float h,
                          float r, float bw, uint32_t col, uint16_t clip);
void mzt_emit_grad_xywh(void *ctx, uint32_t elem, float x, float y, float w, float h,
                        float r, uint32_t c0, uint32_t c1, float deg, uint16_t clip);
void mzt_emit_arc_xywh(void *ctx, uint32_t elem, float x, float y, float w, float h,
                       float bw, float start_turn, float sweep_turn, uint32_t col, uint16_t clip);
void mzt_emit_image_xywh(mzt_ui *ui, uint32_t elem, uint32_t slot,
                         float x, float y, float w, float h,
                         float r, uint32_t tint, uint16_t clip);
void mzt_emit_fill(mzt_ui *ui, uint32_t elem, const gishur_box *b, float r, uint32_t col, uint16_t clip);
void mzt_emit_border(mzt_ui *ui, uint32_t elem, const gishur_box *b, float r,
                     float width, uint32_t col, uint16_t clip);
void mzt_emit_shadow(mzt_ui *ui, uint32_t elem, const gishur_box *b, float r,
                     float blur, float dy, uint32_t col, uint16_t clip);
void mzt_emit_text_raw(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                       const char *str, uint32_t len, uint32_t style_id, uint32_t col, uint16_t clip);
void mzt_emit_text(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                   const char *str, uint32_t style_id, uint32_t col,
                   bool center_x, bool right_x, uint16_t clip);
void mzt_emit_highlighted_text(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                               const char *str, const char *query,
                               uint32_t style_normal, uint32_t style_bold,
                               uint32_t col_normal, uint32_t col_match, uint16_t clip);
void mzt_emit_span_highlighted_text(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                    const char *str, const mzt_span *spans, int span_count,
                                    uint32_t style_normal, uint32_t style_bold,
                                    uint32_t col_normal, uint32_t col_match, uint16_t clip);
void mzt_emit_stars_row(mzt_ui *ui, uint32_t elem, float x, float cy,
                        int rating0to100, float star_step, float star_draw_sz,
                        bool on_accent_sel, bool show_when_unrated, uint16_t clip);
float mzt_measure_text_w(mzt_ui *ui, const char *str, uint32_t style_id);
uint64_t mzt_visible_ns(const mzt_ui *ui);
bool mzt_ui_needs_continuous_frames(const mzt_ui *ui);
int mzt_marquee_wait_ms(const mzt_ui *ui, int limit_ms);
int mzt_skel_wait_ms(const mzt_ui *ui, int limit_ms);
uint8_t mzt_skel_bar_alpha(bool is_dark, bool frozen, double t_ms, float x, float y, float fade);
void mzt_skel_schedule_deadline_ms(mzt_ui *ui, double delay_ms);
float mzt_skel_local_fade(mzt_ui *ui, uint64_t wait_key);
void mzt_skel_end_frame(mzt_ui *ui, const mzt_ipc_state *ipc);
float mzt_skel_col_width(int abs_row, int col_kind, float col_w);
void mzt_emit_skel_bar(mzt_ui *ui, uint32_t elem, float x, float y, float w, float h,
                       float fade, uint16_t clip);
void mzt_emit_skel_table_row(mzt_ui *ui, uint32_t row_elem, const gishur_box *row_box,
                             const gishur_frame *gf, int abs_row, float fade, uint16_t clip);
void mzt_emit_skel_table_row_ex(mzt_ui *ui, uint32_t row_elem, const gishur_box *row_box,
                                const gishur_frame *gf, int abs_row, float fade,
                                bool show_index_num, uint16_t clip);
void mzt_emit_skel_ext_table_row(mzt_ui *ui, uint32_t elem, float content_x, float ry,
                                 float content_w, float row_h, int abs_row,
                                 const mzt_col_table *tbl, const mzt_col_solved *solved,
                                 const float rel_xs[MZT_MAX_TABLE_COLS], float fade, uint16_t clip);
void mzt_emit_skel_rs_queue_row(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                int abs_row, float fade, uint16_t clip);
void mzt_emit_skel_rs_queue_row_ex(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                   int abs_row, float fade, bool show_index_num, uint16_t clip);
void mzt_emit_skel_card(mzt_ui *ui, uint32_t elem, const gishur_box *card_box,
                        float cover_sz, int abs_idx, float fade, uint16_t clip);
void mzt_emit_skel_hero(mzt_ui *ui, uint32_t elem, const gishur_box *hero_box,
                        float art_sz, bool with_bio, float fade, uint16_t clip);
void mzt_emit_skel_sidebar_row(mzt_ui *ui, uint32_t elem, const gishur_box *row_box,
                               int abs_row, bool two_line, float fade, uint16_t clip);
bool mzt_marquee_layout(mzt_ui *ui, mzt_label label, const gishur_box *box, const char *text,
                         uint32_t style, uint16_t *clip, gishur_box copies[2]);
float mzt_measure_text_w_exact(mzt_ui *ui, const char *str, size_t len, uint32_t style_id);
bool mzt_wrap_two_lines(mzt_ui *ui, const char *src, size_t slen, float max_w,
                        uint32_t style_id, size_t *out_l1_len, size_t *out_l2_off);
p6_rect mzt_box_to_p6_rect(const gishur_box *b);
bool mzt_point_in_box(float px, float py, const gishur_box *b);
bool mzt_point_in_popup(float px, float py, const mzt_popup_rect *p);
bool mzt_find_box(const gishur_frame *f, uint64_t id, gishur_box *out);
gishur_node_idx mzt_push_node(gishur_ctx *ctx, const gishur_decl *d);
gishur_node_idx mzt_push_text_node(gishur_ctx *ctx, uint64_t id, gishur_node_idx parent,
                                   const char *txt, uint32_t style_id,
                                   gishur_axis_sizing w, gishur_axis_sizing h);
void mzt_emit_kv_button(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                        const char *label, bool primary, bool active, bool hov, uint16_t clip);
void mzt_emit_kv_button_ex(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                           const char *label, bool primary, bool active, bool enabled, bool hov, uint16_t clip);
void mzt_emit_adwaita_switch(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                             bool checked, bool focused, uint16_t clip);
void mzt_emit_adwaita_checkbox_row(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                   const char *label, bool checked, bool hov, uint16_t clip);
void mzt_emit_adwaita_checkbox_row_ex(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                                      const char *label, bool checked, bool enabled, bool hov, uint16_t clip);
void mzt_emit_combo_box(mzt_ui *ui, uint32_t elem, const gishur_box *b,
                        const char *label, bool open, bool enabled, bool hov, uint16_t clip);

bool mzt_backing_buffer_is_zeroed(const mzt_ui *ui);
void mzt_sync_text_input_mode(mzt_ui *ui, SDL_Window *win);
void mzt_settings_open(mzt_ui *ui, SDL_Window *win);
void mzt_settings_begin(mzt_ui *ui);
float mzt_settings_rail_width(float vw);
bool mzt_settings_hosted(const mzt_ui *ui);
void mzt_settings_rail(mzt_ui *ui, gishur_box body);
gishur_box mzt_settings_frame(mzt_ui *ui, float vw, float vh);
void mzt_settings_emit(mzt_ui *ui, const mzt_ipc_state *st, float vw, float vh);
bool mzt_settings_handle(mzt_ui *ui, const SDL_Event *ev, mzt_ipc *ipc, SDL_Window *win);
bool mzt_settings_activate(mzt_ui *ui, int action, mzt_ipc *ipc, SDL_Window *win);

void mzt_scrub_auth_sheet_secret(mzt_ui *ui, bool clear_notice);
void mzt_sync_ipc_to_settings(mzt_ui *ui, const mzt_ipc_state *ipc);
void mzt_refresh_active_theme(mzt_ui *ui);
void mzt_close_all_popups(mzt_ui *ui);
bool mzt_history_rows_current(const mzt_ui *ui, const mzt_history_pane *pane, const mzt_ipc_state *st);
void mzt_sync_track_source(mzt_ui *ui, const mzt_ipc_state *st);
void mzt_ui_set_notice(mzt_ui *ui, const char *msg);
void mzt_ui_set_notice_ex(mzt_ui *ui, const char *msg, bool is_error, bool is_warning, int timeout_ms);
bool mzt_ui_persist_workspace_runtime(mzt_ui *ui);
void mzt_playlist_sync_marks(mzt_ui *ui, const mzt_ipc_state *st);
const mzt_json *mzt_observed_record(const mzt_ui *ui, const mzt_ipc_state *st);
void mzt_observed_track(const mzt_json *row, mzt_track *tr);
const char *mzt_observed_extension_id(const mzt_ipc_state *st);
bool mzt_observed_select(mzt_ui *ui, mzt_ipc *ipc, int row);
bool mzt_observed_frame_current(const mzt_ui *ui, const mzt_ipc_state *st);
void mzt_observed_action(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, uint64_t action);
bool mzt_observed_play(mzt_ui *ui, mzt_ipc *ipc, int row);
void mzt_observed_page_input(mzt_ui *ui, mzt_ipc *ipc, double delta);
const char *mzt_observed_label(const mzt_ui *ui, const mzt_ipc_state *st, uint64_t action);
bool mzt_observed_toggle(mzt_ui *ui, int group, const char *digest);
int mzt_observed_group_index(mzt_ui *ui, const mzt_json *summary);
const char *mzt_obs_text(const mzt_json *row, const char *key);
bool mzt_playlist_rows_current(const mzt_ui *ui, const mzt_ipc_state *st);
bool mzt_playlist_edits_allowed(const mzt_ui *ui, const mzt_ipc_state *st);
void mzt_prefetch_cancel_hover(mzt_ui *ui);
void mzt_prefetch_update_hover(mzt_ui *ui, const mzt_ipc_state *st, float mx, float my, double now_ms);
void mzt_prefetch_head_start(mzt_ui *ui, mzt_ipc *ipc, mzt_prefetch_kind kind,
                             int64_t id, const char *core_id, double now_ms);
void mzt_playlist_begin_switch(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, double now_ms);
int mzt_playlist_source_row(const mzt_ui *ui, const mzt_ipc_state *st, int row);
int mzt_playlist_display_row(const mzt_ui *ui, const mzt_ipc_state *st, int source);
bool mzt_pl_sb_selectable(const mzt_pl_sb_entry *entry);
void mzt_ui_select_playlist(mzt_ui *ui, const mzt_ipc_state *st, int index,
                            const char *snapshot_key);
void mzt_ui_resolve_playlist_selection(mzt_ui *ui, const mzt_ipc_state *st);
void mzt_ui_sync_cursor(mzt_ui *ui, int cursor_kind);
void mzt_refresh_files_entries(mzt_ui *ui);
void mzt_files_preserve_selection(mzt_ui *ui);
/* Reads the remembered explorer folders once. */
void mzt_files_state_load(mzt_ui *ui);
void mzt_files_restore_selection(mzt_ui *ui);
void mzt_refresh_files_entries_live(mzt_ui *ui, const mzt_ipc_state *ipc);
const char *mzt_demo_playlist_name(int index);
int mzt_demo_playlist_count(int index);
const char *mzt_demo_extension_title(const mzt_ui *ui, int index);

enum {
    MZT_OVERLAY_COMPACT_MENU = 1001,
    MZT_OVERLAY_MENU,
    MZT_OVERLAY_EXTENSIONS,
    MZT_OVERLAY_EXT_ACCOUNT,
    MZT_OVERLAY_EXT_DEST,
    MZT_OVERLAY_GROUP_BY,
    MZT_OVERLAY_ALBUM_SORT,
    MZT_OVERLAY_TRACK_COLUMNS,
    MZT_OVERLAY_VOLUME,
    MZT_OVERLAY_HEART,
    MZT_OVERLAY_FILES_ROOT,
    MZT_OVERLAY_QUEUE_DIFF,
    MZT_OVERLAY_HISTORY_DEST,
    MZT_OVERLAY_CONTEXT,
    MZT_OVERLAY_DIALOG_COMBO,
    MZT_OVERLAY_EXT_MANAGER_MENU,
    MZT_OVERLAY_TRAY_PROMPT,
    MZT_OVERLAY_MODAL_BASE = 1100,
    MZT_OVERLAY_DIALOG_BASE = 1200,
    MZT_OVERLAY_SHEET_BASE = 1400,
};
uint64_t mzt_visible_overlay(const mzt_ui *ui);
bool mzt_menu_entry_checked(const mzt_ui *ui, mzt_menu_action action_id);
bool mzt_menu_action_enabled(const mzt_ui *ui, const mzt_ipc_state *ipc, mzt_menu_action action_id);
bool mzt_files_can_navigate_up(const mzt_ui *ui, const mzt_ipc_state *st);
uint64_t mzt_sync_overlays(mzt_ui *ui, SDL_Window *win);
void mzt_overlay_remember_focus(mzt_ui *ui);

static inline double *mzt_table_scroll_ref(mzt_ui *ui) {
    switch (ui->view) {
    case MZT_VIEW_QUEUE: return &ui->queue_scroll_y;
    case MZT_VIEW_SEARCH: return &ui->search_scroll_y;
    case MZT_VIEW_FILES: return &ui->files_scroll_y;
    default: return &ui->library_scroll_y;
    }
}

/* Volume control visibility: hidden when software volume is disabled or in exclusive mode. */
static inline bool mzt_ui_shows_player_volume(const mzt_ipc_state *st) {
    if (st == NULL) return true;
    return st->audio_profile.shared_software_volume && !st->audio_profile.exclusive_mode;
}

/* Unified overlay hover guard: returns true while any menu, popover, dropdown, sheet, or modal is open. */
static inline bool mzt_has_any_overlay(const mzt_ui *ui) {
    if (ui == NULL) return false;
    return ui->tray_prompt_until || ui->active_sheet != MZT_SHEET_NONE ||
           ui->dlg.active != MZT_DLG_NONE ||
           ui->open_menu_idx >= 0 ||
           ui->compact_menu_open ||
           ui->ctx_menu.open ||
           ui->active_modal != MZT_MODAL_NONE ||
           ui->diff_modal_open ||
           ui->ext_dropdown_open ||
           ui->ext_acct_popover_open ||
           ui->ext_dest_overflow_open ||
           ui->volume_popover_open ||
           ui->heart_menu_open ||
           ui->group_by_dropdown_open ||
           ui->album_sort_dropdown_open ||
           ui->track_cols_popover_open ||
           ui->hist_dest_popover_open ||
           ui->files_root_dropdown_open;
}

/* Slice C dynamic capacity & helper declarations (ui_core.c / ui_build.c / ui_input.c) */
bool mzt_ui_ensure_vis_drawer_rows(mzt_ui *ui, int need);
bool mzt_ui_ensure_tmp_drawer(mzt_ui *ui, int need);
void mzt_hist_hits_clear(mzt_ui *ui);
bool mzt_hist_hits_push(mzt_ui *ui, mzt_hist_hit_kind kind, const gishur_box *rect, int index, int aux);
const mzt_hist_hit *mzt_hist_hit_at(const mzt_ui *ui, float mx, float my);
bool mzt_album_is_marked(const mzt_ui *ui, const mzt_cat_album *album);
const char *mzt_effective_group_mode(const mzt_ui *ui);
void mzt_album_mark_clear(mzt_ui *ui);
bool mzt_album_mark_add(mzt_ui *ui, const mzt_cat_album *album);
void mzt_album_mark_remove(mzt_ui *ui, const mzt_cat_album *album);
void mzt_album_mark_toggle(mzt_ui *ui, const mzt_cat_album *album);
void mzt_album_mark_all(mzt_ui *ui);
void mzt_clipboard_set_paths(mzt_ui *ui, const char *const *paths, int count);
mzt_files_visit *mzt_files_dir_memory(mzt_ui *ui, const char *dir, bool create);
void mzt_pl_sb_sel_clear(mzt_ui *ui);
bool mzt_pl_sb_sel_contains(const mzt_ui *ui, int row);
void mzt_pl_sb_sel_click(mzt_ui *ui, int row, bool shift, bool ctrl);
int mzt_ui_active_history_subtab(const mzt_ui *ui);
mzt_history_pane *mzt_ui_active_history_pane(mzt_ui *ui);
void mzt_ui_sync_history(mzt_ui *ui, mzt_ipc *ipc, double now_ms);
bool mzt_ui_handle_history_selection_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Keycode key, SDL_Keymod mod);
void mzt_ui_finish_history_forget(mzt_ui *ui, mzt_ipc *ipc, bool confirm);
bool mzt_hist_dest_current(mzt_ui *ui, const mzt_ipc_state *st);
bool mzt_hist_dest_is_selected(const mzt_ui *ui, const char *dest_id);
void mzt_hist_dest_toggle(mzt_ui *ui, const char *dest_id);
void mzt_hist_dest_clear(mzt_ui *ui);
void mzt_psb_open(mzt_ui *ui, mzt_psb_target target, SDL_Window *win);
void mzt_psb_close(mzt_ui *ui, SDL_Window *win);
void mzt_psb_recompute_matches(mzt_ui *ui, const mzt_ipc_state *ipc);
void mzt_ui_cancel_modal_sb_drags(mzt_ui *ui);
void mzt_psb_step_match(mzt_ui *ui, const mzt_ipc_state *ipc, int delta);
bool mzt_ui_is_personal_provider_active(const mzt_ipc_state *ipc);
const mzt_ext_info *mzt_find_attention_extension(const mzt_ipc_state *ipc, char *out_label, size_t cap);
void mzt_ui_save_keybinds(mzt_ui *ui);
void mzt_ui_apply_legacy_view_prefs(mzt_ui *ui, const mzt_legacy_view_prefs *prefs);
bool mzt_scrobbler_is_builtin(const mzt_scrobbler_dest *dest);
bool mzt_scrobbler_inline_editable(const mzt_scrobbler_dest *dest);
bool mzt_ui_handle_history_hit(mzt_ui *ui, const mzt_hist_hit *hit, const mzt_ipc_state *st,
                               mzt_ipc *ipc, SDL_Window *win);
/* Returns to the address that was typed in the list for this scrobbler. */
void mzt_ui_reopen_scrob_address(mzt_ui *ui, const mzt_ipc_state *st, const char *id);
void mzt_ui_commit_scrob_inline(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win);
bool mzt_ui_sync_scrob_inline(mzt_ui *ui, mzt_history_pane *pane, const mzt_ipc_state *st);
void mzt_ui_cancel_scrob_inline(mzt_ui *ui, SDL_Window *win);
void mzt_ui_emit_history_panel(mzt_ui *ui, const mzt_ipc_state *ipc, const gishur_box *panel_box,
                               bool is_modal, uint16_t outer_clip);

/* Dynamic viewport/table buffer capacity helpers (ui_core.c) */
bool mzt_ui_ensure_vis_rows(mzt_ui *ui, int need);
bool mzt_ui_ensure_vis_facets(mzt_ui *ui, int need);
bool mzt_ui_ensure_vis_albums(mzt_ui *ui, int need);
bool mzt_ui_ensure_vis_rs_rows(mzt_ui *ui, int need);
bool mzt_ui_ensure_files_entries(mzt_ui *ui, int need);
bool mzt_ui_ensure_tmp_filtered(mzt_ui *ui, int need);
bool mzt_ui_ensure_pl_sb_entries(mzt_ui *ui, int need);
bool mzt_ui_ensure_vis_pl_sb(mzt_ui *ui, int need);
bool mzt_ui_set_add_pl_paths(mzt_ui *ui, const char *const *paths, int count);
bool mzt_ui_set_add_pl_items(mzt_ui *ui, const mzt_playlist_add_item *items, int count);

enum {
    MZT_ADD_PL_ROW_PITCH = 46,
};

bool mzt_add_pl_use_live(const mzt_ui *ui, const mzt_ipc_state *st);
int mzt_add_pl_total_count(const mzt_ui *ui, const mzt_ipc_state *st, bool *out_live);
bool mzt_add_pl_is_observed(const mzt_ui *ui, const mzt_ipc_state *st, int idx,
                            const char **out_obs_id, char *out_origin, size_t origin_cap);
const char *mzt_add_pl_item_name(const mzt_ipc_state *st, bool live, int idx);
int mzt_add_pl_item_track_count(const mzt_ipc_state *st, bool live, int idx);
bool mzt_add_pl_name_matches(const char *name, const char *query);
int mzt_add_pl_visible_count(const mzt_ui *ui, const mzt_ipc_state *st, bool *out_live);
int mzt_add_pl_visible_at(const mzt_ui *ui, const mzt_ipc_state *st, int vis_pos);
int mzt_add_pl_visible_pos(const mzt_ui *ui, const mzt_ipc_state *st, int orig_idx);
int mzt_add_pl_resolve_selected(mzt_ui *ui, const mzt_ipc_state *st);
void mzt_add_pl_select_index(mzt_ui *ui, const mzt_ipc_state *st, int idx);
void mzt_add_pl_reset_state(mzt_ui *ui, const mzt_ipc_state *st);
bool mzt_add_pl_can_create_new(const mzt_ui *ui, const mzt_ipc_state *st);
bool mzt_add_pl_has_duplicate_name(const mzt_ipc_state *st, bool live, int idx);
bool mzt_prompt_is_playlist_action(mzt_prompt_action action);
bool mzt_prompt_has_trimmed_text(const mzt_ui *ui);
bool mzt_prompt_matches_existing_playlist(const mzt_ui *ui, const mzt_ipc_state *st);

/* Uncapped multi-selection helpers (ui_core.c) */
void mzt_sel_clear(mzt_ui *ui);
bool mzt_sel_contains(const mzt_ui *ui, int row);
bool mzt_sel_add(mzt_ui *ui, int row);
void mzt_sel_toggle(mzt_ui *ui, int row);
void mzt_sel_set_single(mzt_ui *ui, int row);
void mzt_sel_set_range(mzt_ui *ui, int anchor, int target);
void mzt_sel_select_all(mzt_ui *ui, int total_rows);

/* Playlists sidebar snapshot grouping helper (0=Saved queues, 1=Auto-saved, 2=Radio sessions) */
int mzt_snapshot_group_index(const char *kind);
const char *mzt_group_mode_label(const char *group_mode);
const char *mzt_album_sort_label(const char *sort_mode);

/* A tier changes demand for an image, never its owner. */
void mzt_format_track_art_key(const char *raw, const char *ext, const char *connection,
                              const char *ref, const char *sha, const char *path,
                              const char *listing, const char *recording, const char *release,
                              char out[384]);
void mzt_format_album_art_key(const mzt_cat_album *album, char out[384]);

/* Context menu helpers (ui_core.c / ui_input.c) */
void mzt_ctx_menu_close(mzt_ui *ui);
void mzt_ctx_submenu_begin(mzt_ui *ui);
void mzt_ctx_menu_begin(mzt_ui *ui, float ax, float ay);
void mzt_ctx_menu_add_item(mzt_ui *ui, const char *label, const char *shortcut,
                           int action_id, int arg_int, const char *arg_str);
void mzt_ctx_menu_add_check(mzt_ui *ui, const char *label, bool checked,
                            int action_id, int arg_int, const char *arg_str);
void mzt_ctx_menu_add_header(mzt_ui *ui, const char *label);
void mzt_ctx_menu_add_sep(mzt_ui *ui);
int mzt_ctx_add_submenu(mzt_ui *ui, const char *label);
void mzt_ctx_sub_add_item(mzt_ui *ui, int sub_idx, const char *label, const char *shortcut,
                          int action_id, int arg_int, const char *arg_str);
void mzt_ctx_sub_add_check(mzt_ui *ui, int sub_idx, const char *label, bool checked,
                           int action_id, int arg_int, const char *arg_str);
void mzt_ctx_sub_add_header(mzt_ui *ui, int sub_idx, const char *label);
void mzt_ctx_sub_add_sep(mzt_ui *ui, int sub_idx);
void mzt_ctx_sub_close(mzt_ui *ui);
mzt_ctx_submenu *mzt_ctx_active_submenu(mzt_ui *ui, int *out_sub_idx);
const mzt_ctx_submenu *mzt_ctx_active_submenu_const(const mzt_ui *ui, int *out_sub_idx);
float mzt_ctx_menu_top_offset(const mzt_ctx_menu *ctx);
float mzt_ctx_menu_item_height(const mzt_ctx_menu *ctx, const mzt_ctx_item *it);
float mzt_ctx_sub_top_offset(const mzt_ctx_submenu *sub);
float mzt_ctx_sub_item_height(const mzt_ctx_submenu *sub, const mzt_ctx_item *it);
void mzt_ext_hub_sync_accounts_submenu(mzt_ui *ui, const mzt_ipc_state *st);
void mzt_open_ext_item_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st, int item_idx);
void mzt_open_ext_hub_overflow_menu(mzt_ui *ui, mzt_ipc *ipc, float mx, float my, const mzt_ipc_state *st);
void mzt_open_ext_detail_overflow_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st);
void mzt_open_playerbar_info_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st);
bool mzt_ext_supports_accounts(const mzt_ext_info *ext, const mzt_ipc_state *st);
mzt_ext_acct_btn_mode mzt_ext_acct_button_mode(const mzt_ui *ui, const mzt_ipc_state *st, const mzt_ext_info *ext);
bool mzt_ext_active_account_info(const mzt_ipc_state *st, const mzt_ext_info *ext,
                                 char *conn_out, size_t conn_sz, int64_t *gen_out,
                                 char *label_out, size_t label_sz,
                                 char *handle_out, size_t handle_sz,
                                 char *ref_out, size_t ref_sz,
                                 char *sha_out, size_t sha_sz);
void mzt_ext_format_avatar_key(const char *ext_id, const char *conn_id,
                               const char *ref, const char *sha256, char out[384]);
void mzt_account_initials(const char *label, const char *handle, char out[4]);
void mzt_ctx_menu_update_hover(mzt_ui *ui, float mx, float my);
const char *mzt_menu_key_hint(mzt_ui *ui, const mzt_ipc_state *st, const mzt_menu_entry *e);
const char *mzt_context_key_hint(mzt_ui *ui, const mzt_ipc_state *st, const mzt_ctx_item *it);
bool mzt_reference_key_visible(const mzt_ui *ui, int tab, const char *key);
bool mzt_ui_invoke_ctx_action(mzt_ui *ui, int item_idx, mzt_ipc *ipc, SDL_Window *win);
bool mzt_ui_invoke_ctx_sub_action(mzt_ui *ui, int sub_idx, int item_idx, mzt_ipc *ipc, SDL_Window *win);
bool mzt_ui_open_context_menu_at(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st);
bool mzt_rs_queue_focused(const mzt_ui *ui);
void mzt_queue_page_sync(mzt_ui *ui, mzt_ipc *ipc);
void mzt_queue_page_passive(mzt_ui *ui);
void mzt_queue_detect_separator(mzt_ui *ui, const mzt_ipc_state *st);
typedef enum mzt_queue_footer_mode {
    MZT_QUEUE_FOOTER_NONE = 0,
    MZT_QUEUE_FOOTER_FINITE_LOADING,
    MZT_QUEUE_FOOTER_FINITE_RETRY,
    MZT_QUEUE_FOOTER_RECOMMEND,
    MZT_QUEUE_FOOTER_MANUAL_MORE,
    MZT_QUEUE_FOOTER_REASON,
} mzt_queue_footer_mode;
static inline const mzt_queue_radio_start *mzt_ui_effective_radio_start(const mzt_ui *ui,
                                                                        const mzt_ipc_state *st,
                                                                        double *out_since_ms) {
    if (st == NULL) return NULL;
    if (mzt_queue_radio_start_active(st)) {
        if (out_since_ms != NULL) *out_since_ms = st->radio_start_since_ms;
        return &st->queue_radio_start;
    }
    if (ui != NULL && ui->queue_radio_hold_pending &&
        st->conn == MZT_CONN_CONNECTED &&
        st->queue_slice_revision != st->queue_revision &&
        st->queue_total > 0) {
        if (out_since_ms != NULL) *out_since_ms = ui->queue_radio_last_since_ms;
        return &ui->queue_radio_last_pending;
    }
    return NULL;
}
static inline bool mzt_ui_radio_start_is_pending(const mzt_ui *ui, const mzt_ipc_state *st,
                                                 double *out_since_ms) {
    const mzt_queue_radio_start *rs = mzt_ui_effective_radio_start(ui, st, out_since_ms);
    return rs != NULL && strcmp(rs->state, "pending") == 0;
}
static inline bool mzt_ui_radio_start_is_failed(const mzt_ui *ui, const mzt_ipc_state *st) {
    const mzt_queue_radio_start *rs = mzt_ui_effective_radio_start(ui, st, NULL);
    return rs != NULL && strcmp(rs->state, "failed") == 0;
}
static inline bool mzt_queue_autoplay_is_pinned(const mzt_ipc_state *st) {
    return st != NULL && st->queue_autoplay_preference[0] != '\0' &&
           strcmp(st->queue_autoplay_preference, "auto") != 0;
}
static inline bool mzt_queue_autoplay_has_visible_reason(const mzt_ipc_state *st) {
    if (!st || st->queue_total <= 0 || st->queue_autoplay_reason[0] == '\0') return false;
    return mzt_queue_autoplay_is_pinned(st) || st->queue_autoplay;
}
static inline int mzt_queue_tail_skel_count(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL || st == NULL || st->conn != MZT_CONN_CONNECTED || !st->initial_queue_done ||
        st->queue_total <= 0) return 0;
    if (mzt_ui_effective_radio_start(ui, st, NULL) != NULL) return 0;
    bool blocked = ui->queue_pages.blocked || ui->rs_queue_pages.blocked;
    bool finite = mzt_queue_can_page(st);
    bool busy = mzt_queue_busy(st);
    if (busy) {
        if (finite) return 50;
        if (st->queue_can_generate || st->dynamic_queue_generated ||
            strcmp(st->queue_continuation_kind, "generated") == 0) return 15;
        return 50;
    }
    if (finite && !blocked) return 50;
    return 0;
}
static inline mzt_queue_footer_mode mzt_queue_footer_mode_for(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (!ui || !st) return MZT_QUEUE_FOOTER_NONE;
    if (mzt_ui_effective_radio_start(ui, st, NULL) != NULL) return MZT_QUEUE_FOOTER_NONE;
    if (!mzt_queue_has_action(st)) {
        if (!mzt_queue_can_page(st) && mzt_queue_autoplay_has_visible_reason(st))
            return MZT_QUEUE_FOOTER_REASON;
        return MZT_QUEUE_FOOTER_NONE;
    }
    bool blocked = ui->queue_pages.blocked || ui->rs_queue_pages.blocked;
    bool busy = mzt_queue_busy(st);
    if (busy) return MZT_QUEUE_FOOTER_NONE;
    if (mzt_queue_can_page(st)) {
        return blocked ? MZT_QUEUE_FOOTER_FINITE_RETRY : MZT_QUEUE_FOOTER_NONE;
    }
    if (blocked) return MZT_QUEUE_FOOTER_FINITE_RETRY;
    if (st->queue_can_generate || st->dynamic_queue_generated ||
        strcmp(st->queue_continuation_kind, "generated") == 0) {
        return MZT_QUEUE_FOOTER_RECOMMEND;
    }
    return MZT_QUEUE_FOOTER_MANUAL_MORE;
}
static inline bool mzt_queue_footer_visible(const mzt_ui *ui, const mzt_ipc_state *st) {
    return mzt_queue_footer_mode_for(ui, st) != MZT_QUEUE_FOOTER_NONE;
}
static inline const char *mzt_queue_more_label_buf(const mzt_ui *ui, const mzt_ipc_state *st,
                                                   char *buf, size_t cap) {
    mzt_queue_footer_mode mode = mzt_queue_footer_mode_for(ui, st);
    if (mode == MZT_QUEUE_FOOTER_FINITE_RETRY) return "Retry";
    if (mode == MZT_QUEUE_FOOTER_RECOMMEND) {
        if (st && st->queue_autoplay_label[0] != '\0' && buf && cap > 0U) {
            snprintf(buf, cap, "Add %s", st->queue_autoplay_label);
            return buf;
        }
        return "Add recommended tracks";
    }
    return "Load more tracks";
}
static inline const char *mzt_queue_more_label(const mzt_ui *ui, const mzt_ipc_state *st) {
    return mzt_queue_more_label_buf(ui, st, NULL, 0U);
}
static inline void mzt_queue_sep_labels_ex(const mzt_ui *ui, const mzt_ipc_state *st,
                                           const char **out_left, const char **out_right) {
    const mzt_queue_radio_start *rs = mzt_ui_effective_radio_start(ui, st, NULL);
    if (rs != NULL) {
        const char *left = rs->label[0] != '\0' ? rs->label : "Autoplay";
        const char *right = (rs->source[0] != '\0' && strcasecmp(left, rs->source) != 0) ? rs->source : NULL;
        if (out_left) *out_left = left;
        if (out_right) *out_right = right;
        return;
    }
    const char *left = (st != NULL && st->queue_autoplay_label[0] != '\0')
        ? st->queue_autoplay_label : "Autoplay";
    const char *right = NULL;
    if (st != NULL && st->queue_autoplay_source[0] != '\0' &&
        strcasecmp(left, st->queue_autoplay_source) != 0) {
        right = st->queue_autoplay_source;
    }
    if (out_left) *out_left = left;
    if (out_right) *out_right = right;
}
static inline void mzt_queue_sep_labels(const mzt_ipc_state *st, const char **out_left, const char **out_right) {
    mzt_queue_sep_labels_ex(NULL, st, out_left, out_right);
}
static inline bool mzt_ext_is_finite_detail(const mzt_ipc_state *st) {
    return st != NULL && st->ext_in_detail && !st->ext_detail_dynamic &&
           strcmp(st->ext_collection_kind, "finite") == 0;
}
static inline int mzt_queue_sep_row(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL || st == NULL) return -1;
    if (st->conn != MZT_CONN_CONNECTED && st->conn != MZT_CONN_DEMO) return -1;
    bool radio_start_active = mzt_ui_effective_radio_start(ui, st, NULL) != NULL;
    if (!radio_start_active && ui->queue_sep_hidden) return -1;
    if (radio_start_active) {
        if (ui->queue_sep_index > 0 && ui->queue_sep_index <= st->queue_total) {
            return ui->queue_sep_index;
        }
        return st->queue_total > 0 ? st->queue_total : -1;
    }
    return (ui->queue_sep_index > 0 && ui->queue_sep_index < st->queue_total) ? ui->queue_sep_index : -1;
}
static inline int mzt_queue_visual_total(const mzt_ui *ui, const mzt_ipc_state *st) {
    int total = (st != NULL && st->queue_total > 0) ? st->queue_total : 0;
    return total + (mzt_queue_sep_row(ui, st) > 0 ? 1 : 0);
}
static inline int mzt_queue_visual_to_track(int sep_idx, int vis_row) {
    if (sep_idx > 0) {
        if (vis_row == sep_idx) return -1;
        if (vis_row > sep_idx) return vis_row - 1;
    }
    return vis_row;
}
static inline int mzt_queue_track_to_visual(int sep_idx, int track_row) {
    return (sep_idx > 0 && track_row >= sep_idx) ? (track_row + 1) : track_row;
}
int mzt_rs_queue_row_height(const mzt_ui *ui);
void mzt_queue_frame_sync(mzt_ui *ui, const mzt_ipc_state *st);
void mzt_queue_step_action(mzt_ui *ui, mzt_ipc *ipc, double now_ms);
void mzt_queue_cancel_action(mzt_ui *ui);
void mzt_rs_queue_sync(mzt_ui *ui, const mzt_ipc_state *st);
void mzt_rs_queue_step_action(mzt_ui *ui, mzt_ipc *ipc, double now_ms);
void mzt_rs_queue_cancel_action(mzt_ui *ui);
bool mzt_rs_queue_drag_tick(mzt_ui *ui, double now_ms);
bool mzt_ui_is_col_table_responsive_view(mzt_view v);
mzt_col_table *mzt_ui_col_table_for_view(mzt_ui *ui, mzt_view v);
void mzt_ui_reset_col_table_for_view(mzt_ui *ui, mzt_view v);
void mzt_ext_hdr_zones_clear(mzt_ui *ui);
bool mzt_ext_hdr_zones_push(mzt_ui *ui, const mzt_ext_hdr_zone *z);
int mzt_ui_current_row_height(const mzt_ui *ui);
int mzt_ui_current_search_card_height(const mzt_ui *ui);

bool mzt_right_sidebar_active(const mzt_layout_config *cfg, mzt_view view);
static inline bool mzt_ui_is_queue_visible(const mzt_ui *ui) {
    if (ui == NULL) return false;
    return ui->view == MZT_VIEW_QUEUE ||
           (mzt_right_sidebar_active(&ui->layout, ui->view) && ui->layout.show_right_queue);
}
void mzt_compute_center_split_heights(const mzt_layout_config *cfg, float avail_h,
                                      float *out_alb_h, float *out_trk_h);
void mzt_compute_right_split_heights(const mzt_layout_config *cfg, float avail_h, float out_h[3]);
void mzt_ensure_queue_slice_coverage(mzt_ui *ui, mzt_ipc *ipc);
bool mzt_ui_execute_menu_action(mzt_ui *ui, mzt_menu_action action, mzt_ipc *ipc, SDL_Window *win);
void mzt_build_active_columns(mzt_ui *ui);
void mzt_solve_table_columns(mzt_ui *ui, float table_w, float out_w[MAX_ACTIVE_COLS]);
void mzt_presolve_shell_metrics(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh, mzt_shell_metrics *m);
const mzt_cat_track *mzt_resolve_active_track(const mzt_ui *ui, const mzt_ipc_state *ipc);
typedef struct mzt_active_track_labels {
    const char *title;
    const char *artist;
    const char *album;
} mzt_active_track_labels;
mzt_active_track_labels mzt_get_active_track_labels(const mzt_ipc_state *st);
const mzt_cat_track *mzt_resolve_active_track_cached(mzt_ui *ui, const mzt_ipc_state *ipc);
void mzt_box_lut_rebuild(mzt_ui *ui, const gishur_frame *f);
bool mzt_find_box_ui(const mzt_ui *ui, const gishur_frame *f, uint64_t id, gishur_box *out);

/* Text input geometry bridge & rendering helpers (ui_core.c) */
typedef struct mzt_text_geom_ctx {
    mzt_ui *ui;
    mzt_text_style style;
} mzt_text_geom_ctx;

p6_text_geom mzt_make_text_geom(mzt_text_geom_ctx *ctx, mzt_ui *ui, uint32_t style_id);
void mzt_emit_text_input(mzt_ui *ui, uint32_t elem, const gishur_box *box,
                         p6_text_input *ti, const char *placeholder,
                         uint32_t style_id, float pad_l, float pad_r,
                         float radius, uint16_t outer_clip, gishur_box *out_text_box);
p6_text_input *mzt_active_text_input(mzt_ui *ui, uint32_t *out_style_id, gishur_box *out_text_box);
void mzt_blur_all_text_inputs(mzt_ui *ui);
/* Puts the caret in the box of the Search page. */
void mzt_search_take_keyboard(mzt_ui *ui);
bool mzt_str_assign(char **dst, const char *src);
const char *mzt_str_or_empty(const char *s);

/* Dynamic Extensions catalogue & manager helpers (ui_core.c) */
const mzt_ext_info *mzt_pick_browsable_ext(const mzt_ipc_state *st);
bool mzt_has_writable_playlist_extension(const mzt_ipc_state *st);
int mzt_ext_find_dest_index(const mzt_ext_info *ext, const char *dest_id);
bool mzt_ext_has_catalogue_action(const mzt_ext_info *ext, const char *action_id);
bool mzt_ext_item_is_browsable(const mzt_ext_item *it);
bool mzt_ext_item_is_playable_collection(const mzt_ext_item *it);
bool mzt_ext_item_is_track_like(const mzt_ext_item *it);
void mzt_ext_format_media_uri(const char *ext_id, const char *delivering_key, char *out, size_t cap);
void mzt_ext_format_art_key(const mzt_ipc_state *st, const mzt_ext_item *item, char out[384]);
void mzt_ext_visit_destination(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                               const char *extension, int dest_index, const char *dest, bool resume);
void mzt_ext_visit_search(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, const char *query);
void mzt_ext_visit_detail(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, const mzt_ext_item *item);
void mzt_ext_visit_step(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, bool forward);
void mzt_ext_visit_crumb(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, int crumb);
void mzt_ext_nav_clear(mzt_ui *ui);
bool mzt_ext_nav_push(mzt_ui *ui, const mzt_ext_nav_entry *entry);
bool mzt_ext_sec_is_collapsed(const mzt_ui *ui, int sec_idx);
void mzt_ext_sec_toggle_collapsed(mzt_ui *ui, int sec_idx);
double mzt_ext_sec_get_scroll_x(const mzt_ui *ui, int sec_idx);
double mzt_ext_sec_get_max_scroll_x(const mzt_ui *ui, int sec_idx);
void mzt_ext_sec_set_scroll_x(mzt_ui *ui, int sec_idx, double scroll_x, double max_scroll_x);
mzt_overlay_scrollbar *mzt_ext_sec_get_sb(mzt_ui *ui, int sec_idx);
void mzt_emit_overlay_scrollbar_ex(mzt_ui *ui, mzt_overlay_scrollbar *sb,
                                   const gishur_box *vp, double scroll_y,
                                   double max_scroll, double page_h,
                                   uint32_t elem_id, uint16_t clip_idx, bool allow_hover);
void mzt_emit_overlay_scrollbar_h_ex(mzt_ui *ui, mzt_overlay_scrollbar *sb,
                                     const gishur_box *vp, double scroll_x,
                                     double max_scroll, double page_w,
                                     uint32_t elem_id, uint16_t clip_idx, bool allow_hover);
double mzt_menu_reveal(double y, double top, double height, double viewport);
void mzt_popup_scroll_reset(mzt_ui *ui, mzt_popup_scroll_id id);
const mzt_popup_rect *mzt_popup_scroll_viewport(const mzt_ui *ui, mzt_popup_scroll_id id);
void mzt_ext_carousel_scroll_by(mzt_ui *ui, int sec_idx, double delta_px, bool immediate, double now_ms);
void mzt_ext_page_input(mzt_ui *ui, mzt_ipc *ipc, int section, double delta, bool manual);
bool mzt_ext_mgr_has_declared_prefs(const mzt_ipc_state *st, const mzt_ext_info *sel);
void mzt_ext_mgr_prefs_reset_ui(mzt_ui *ui);
void mzt_ext_mgr_prefs_sync_draft(mzt_ui *ui, const mzt_ipc_state *st);
bool mzt_ext_mgr_prefs_validate_field(mzt_ui *ui, const mzt_ipc_state *st, int idx);
void mzt_ext_mgr_prefs_recompute_dirty(mzt_ui *ui, const mzt_ipc_state *st);
bool mzt_ext_mgr_prefs_flush_active(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, bool keep_focus_on_error);
bool mzt_ext_mgr_prefs_focus_field(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, int idx);
void mzt_ext_page_layout(mzt_ui *ui, const mzt_ipc_state *st, const gishur_box *viewport);
void mzt_ext_page_sync(mzt_ui *ui, mzt_ipc *ipc);
void mzt_ext_cache_layout(mzt_ui *ui, const mzt_ipc_state *st);
void mzt_ext_sync_selection(mzt_ui *ui, const mzt_ipc_state *st);
void mzt_history_apply_pending_selection(mzt_history_pane *pane, const mzt_ipc_state *st);
void mzt_ush_selection_restore(ush_selection *sel, const size_t *rows, size_t count,
                               size_t total, int anchor, int focus);
const char *mzt_ext_refresh_label(const mzt_ipc_state *st, char *buf, size_t size);
void mzt_ext_search_sync_target(mzt_ui *ui, bool open, double now_ms);
float mzt_ext_search_pill_width(const mzt_ui *ui);
const char *mzt_ext_page_label(const mzt_ipc_state *st, const mzt_ext_section *shelf);
void mzt_ext_cancel_carousel_scrolls(mzt_ui *ui);
void mzt_ext_carousels_clear(mzt_ui *ui);
bool mzt_ext_carousels_push(mzt_ui *ui, int sec_idx, const gishur_box *rect);
int mzt_ext_carousel_at(const mzt_ui *ui, float mx, float my);
void mzt_ext_vis_art_clear(mzt_ui *ui);
bool mzt_ext_vis_art_push(mzt_ui *ui, int item_index, int size_px, bool is_detail);
typedef struct mzt_art_sync_set {
    mzt_art_sync_item items[MZT_ART_SYNC_MAX_ITEMS];
    size_t count;
    char ext_id_pool[MZT_ART_SYNC_MAX_ITEMS][96];
    size_t ext_id_pool_count;
    uint64_t local_visible[MZT_ART_SYNC_MAX_ITEMS];
    size_t local_count;
} mzt_art_sync_set;

void mzt_art_sync_add(mzt_art_sync_set *set, const mzt_ipc_state *st, const mzt_art_sync_item *cand,
                      double now_ms, bool ext_ready_changed);
void mzt_art_sync_add_row(mzt_art_sync_set *set, const mzt_ipc_state *st, const mzt_visible_row_meta *rm,
                          int tier, mzt_art_sync_priority prio, double now_ms, bool ext_ready_changed);
uint64_t mzt_art_sync_hash(const mzt_art_sync_set *set, int idle_ms);

void mzt_ui_note_scroll_input(mzt_ui *ui, double dir, double now_ms);
void mzt_ui_note_scroll_settled(mzt_ui *ui, double now_ms);
void mzt_ext_vis_order_clear(mzt_ui *ui);
bool mzt_ext_vis_order_push(mzt_ui *ui, int item_index, float content_y, float item_h);
void mzt_ext_sel_clear(mzt_ui *ui);
bool mzt_ext_sel_contains(const mzt_ui *ui, int row);
size_t mzt_ext_sel_count(const mzt_ui *ui);
int mzt_ext_sel_focus(const mzt_ui *ui);
int mzt_ext_sel_anchor(const mzt_ui *ui);
void mzt_ext_sel_set_single(mzt_ui *ui, int row, size_t total_items);
void mzt_ext_sel_click(mzt_ui *ui, int row, size_t total_items, bool shift, bool ctrl);
void mzt_ext_sel_range_visual(mzt_ui *ui, int anchor_row, int target_row, size_t total_items, bool additive);
void mzt_ext_sel_select_rows(mzt_ui *ui, const int *rows, size_t count, size_t total_items);
size_t mzt_ext_sel_copy_rows(const mzt_ui *ui, int *out_rows, size_t cap);
void mzt_ext_disc_shelves_clear(mzt_ui *ui);
bool mzt_ext_disc_shelves_push(mzt_ui *ui, const char *key, const char *title);
void mzt_ext_normalize_shelf_key(const char *heading, int fallback_idx, char *out, size_t cap);
bool mzt_ext_shelf_is_hidden(const mzt_ui *ui, const char *ext_id, const char *dest_id, const char *shelf_key);
void mzt_ext_shelf_set_hidden(mzt_ui *ui, const char *ext_id, const char *dest_id, const char *shelf_key, bool hidden);
void mzt_ext_shelves_show_all(mzt_ui *ui, const char *ext_id, const char *dest_id);
bool mzt_ext_dest_is_hidden(const mzt_ui *ui, const char *ext_id, const char *dest_id);
void mzt_ext_dest_set_hidden(mzt_ui *ui, const char *ext_id, const char *dest_id, bool hidden);
int mzt_ext_build_ordered_dests(const mzt_ui *ui, const mzt_ext_info *ext, int *out_indices, int cap, bool include_hidden);
void mzt_ext_dest_move(mzt_ui *ui, const mzt_ext_info *ext, const char *dest_id, int delta);
void mzt_ext_dest_reset(mzt_ui *ui, const char *ext_id);
void mzt_ext_prefs_load(mzt_ui *ui);
void mzt_ext_prefs_save(const mzt_ui *ui);
void mzt_ext_hits_clear(mzt_ui *ui);
bool mzt_ext_hits_push(mzt_ui *ui, mzt_ext_hit_kind kind, const gishur_box *rect, int index, int aux);
const mzt_ext_hit *mzt_ext_hit_at(const mzt_ui *ui, float mx, float my);
void mzt_ext_drop_clear(mzt_ui *ui);
bool mzt_ext_drop_push(mzt_ui *ui, const mzt_ext_drop_item *item);
void mzt_ext_mgr_hits_clear(mzt_ui *ui);
int mzt_vault_choice(const char *backend);
extern const char *const mzt_vault_labels[3];
const char *mzt_ext_toggle_label(const mzt_ipc_state *state, bool enabled);
/* Signed state from the runtime's verification alone; declared text never contributes. */
const char *mzt_ext_trust_label(const mzt_ext_info *ext);
bool mzt_ext_mgr_hits_push(mzt_ui *ui, mzt_ext_mgr_hit_kind kind, const gishur_box *rect,
                           int ext_index, int aux_index);
const mzt_ext_mgr_hit *mzt_ext_mgr_hit_at(const mzt_ui *ui, float mx, float my);

/* Modal sheets frame builder (ui_sheets.c) */
typedef enum mzt_picker_kind {
    MZT_PICKER_FOLDER,
    MZT_PICKER_PLAYLIST,
    MZT_PICKER_EXTENSION_FILE,
    MZT_PICKER_RADIO_IMPORT,
    MZT_PICKER_RADIO_EXPORT,
} mzt_picker_kind;

bool mzt_native_picker_open(mzt_ui *ui, SDL_Window *win, int field, mzt_picker_kind kind);
bool mzt_native_scan_picker_open(mzt_ui *ui, SDL_Window *win, const mzt_ipc_state *st);
bool mzt_native_picker_apply(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win);
bool mzt_native_scan_picker_inject(mzt_ui *ui, SDL_Window *win, const mzt_ipc_state *st, const char *path);
bool mzt_native_picker_inject(mzt_ui *ui, int field, const char *path);

bool mzt_hover_hit(mzt_ui *ui, const gishur_box *box, bool enabled);
bool mzt_hover_clear(mzt_ui *ui);
int mzt_stop_after_seconds(const mzt_ipc_state *ipc, double now_ms);
int mzt_dsd_seconds(const mzt_ipc_state *ipc, double now_ms);


int mzt_scrob_threshold_percent(const mzt_ipc_state *st);
int mzt_scrob_threshold_seconds(const mzt_ipc_state *st);
bool mzt_ui_sync_scrob_threshold(mzt_ui *ui, mzt_history_pane *pane, const mzt_ipc_state *st);
bool mzt_ui_begin_scrob_threshold_edit(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win,
                                       mzt_scrob_thresh_field field);
void mzt_ui_cancel_scrob_threshold(mzt_ui *ui, SDL_Window *win);
void mzt_ui_cancel_scrob_threshold_drag(mzt_ui *ui, SDL_Window *win);
void mzt_ui_commit_scrob_threshold(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win);
bool mzt_ui_handle_scrob_threshold_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win,
                                       SDL_Keycode key, SDL_Keymod mod);
bool mzt_ui_handle_scrob_threshold_motion(mzt_ui *ui, const mzt_ipc_state *st,
                                          SDL_Window *win, float mx, bool lmb_held);
bool mzt_ui_handle_scrob_threshold_mouse_up(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win);
bool mzt_ui_handle_scrob_threshold_wheel(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win,
                                         float mx, float my, float wheel_y);

void mzt_ui_build_sheet_overlay(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh, umber_frame *out_frame);

#endif
