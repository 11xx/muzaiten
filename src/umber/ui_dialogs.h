#ifndef MUZAITEN_UI_DIALOGS_H
#define MUZAITEN_UI_DIALOGS_H

#include "ipc.h"
#include "mzt_scroll.h"
#include "mzt_keybinds.h"
#include "p6/p6_controls.h"
#include "p6/p6_text_input.h"

#include <SDL3/SDL.h>
#include <gishur.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct mzt_ui mzt_ui;

typedef enum mzt_dialog_id {
    MZT_DLG_NONE = 0,
    MZT_DLG_SOURCE_DIRS,        /* 1. Source Directories */
    MZT_DLG_PLAYBACK_PROFILE,   /* 2. Output & Playback Profile */
    MZT_DLG_TRACK_PROPERTIES,   /* 3. Track Properties */
    MZT_DLG_STOP_AFTER,         /* 4. Stop After */
    MZT_DLG_ARTWORK_CACHE,      /* 5. Artwork Cache */
    MZT_DLG_RADIO_CUSTOM,       /* 6. Radio Customization */
    MZT_DLG_TASTE_PROFILE,      /* 7. Taste Profile */
    MZT_DLG_RANKING,            /* 8. Ranking Settings */
    MZT_DLG_GENRE_CURATION,     /* 9. Genre Curation */
    MZT_DLG_AUDIO_ANALYSIS,     /* 10. Audio Analysis */
    MZT_DLG_SEMANTIC_SEARCH,    /* 11. Semantic Search */
    MZT_DLG_CHECKPOINT_RESTORE, /* 12. Checkpoint Restore & Recovery Folder */
    MZT_DLG_LEGACY_ADOPTION,    /* 13. Legacy Adoption */
    MZT_DLG_LINK_ROOTS,         /* 14. Link Roots */
    MZT_DLG_KEYBINDINGS,        /* 15. Keybindings */
    MZT_DLG_PLAYLIST_IMPORT,    /* 16. Import Playlist */
    MZT_DLG_PANEL_ORDER,        /* 17. Panel Order */
    MZT_DLG_COLUMN_OPTIONS,     /* 18. Responsive Column Options */
    MZT_DLG_PLAYBACK_RESUME,    /* 19. Playback Resume */
    MZT_DLG_SCROBBLE_CREDS,     /* 20. Scrobbler Credentials / Add Destination */
    MZT_DLG_TRACK_INFO_CFG,     /* 21. Configure Track Information */
    MZT_DLG_PLAYLIST_ADD,
    MZT_DLG_PLAYLIST_ACTION,
    MZT_DLG_RATING_REVIEW,
    MZT_DLG_DUPLICATE_COPIES,
    MZT_DLG_SAVED_QUEUE_CHOOSER,
    MZT_DLG_CONFIRM_ACTION,
    MZT_DLG_ANNOTATION_CONFLICT,
    MZT_DLG_MPD_CONFIG,
    MZT_DLG_EXTENSION_WORKFLOW,
    MZT_DLG_REMOTE_PUSH,
    MZT_DLG_ANNOTATION_DETAILS,
    MZT_DLG_PLAYLIST_METADATA,
    MZT_DLG_OBSERVED_EDIT,
    MZT_DLG_LIBRARY_UPGRADE,
    MZT_DLG_COUNT
} mzt_dialog_id;

typedef enum mzt_dlg_hit_kind {
    MZT_DHIT_NONE = 0,
    MZT_DHIT_CLOSE,
    MZT_DHIT_BTN,
    MZT_DHIT_TOGGLE,
    MZT_DHIT_ROW,
    MZT_DHIT_TEXT_INPUT,
    MZT_DHIT_PW_INPUT,
    MZT_DHIT_STARS,
    MZT_DHIT_TAB,
    MZT_DHIT_COMBO,
    MZT_DHIT_INFO,
} mzt_dlg_hit_kind;

enum {
    MZT_DLG_COMBO_MAX = 64,
};

typedef struct mzt_dlg_combo_popup {
    bool open;
    int combo_id;
    int action_id;
    int action_aux;
    gishur_box anchor;
    gishur_box rect;
    int selected_idx;
    int hover_idx;
    int count;
    double scroll_y;
    double max_scroll;
    mzt_smooth_scroller smooth;
    mzt_overlay_scrollbar sb;
    bool needs_initial_scroll;
    char labels[MZT_DLG_COMBO_MAX][288];
    int values[MZT_DLG_COMBO_MAX];
} mzt_dlg_combo_popup;

typedef enum mzt_scrob_request {
    MZT_SCROB_REQUEST_NONE,
    MZT_SCROB_REQUEST_SAVE,
    MZT_SCROB_REQUEST_MOVE,
    MZT_SCROB_REQUEST_DISCONNECT,
} mzt_scrob_request;

typedef struct mzt_dlg_hit {
    mzt_dlg_hit_kind kind;
    gishur_box rect;
    int action_id;
    int index;
    int aux;
    char label[192];
    /* A disabled control retains its semantic role and has no hit kind. */
    mzt_dlg_hit_kind control;
    bool active, multiline;
} mzt_dlg_hit;

typedef struct mzt_keybinding {
    char action_id[48];
    char label[96];
    char category[32];
    SDL_Keycode key;
    SDL_Keymod mod;
    SDL_Keycode default_key;
    SDL_Keymod default_mod;
} mzt_keybinding;

typedef enum mzt_playlist_dialog_action {
    MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE,
    MZT_PLAYLIST_DIALOG_EXPORT,
    MZT_PLAYLIST_DIALOG_EXPORT_OBSERVED,
    MZT_PLAYLIST_DIALOG_EXPORT_HISTORY,
    MZT_PLAYLIST_DIALOG_EXPORT_LIBRARY,
    MZT_PLAYLIST_DIALOG_EDIT_COMMENT,
    MZT_PLAYLIST_DIALOG_MATCHES,
} mzt_playlist_dialog_action;

typedef struct mzt_playlist_text {
    char *data;
    size_t length;
    size_t caret;
    bool select_all;
} mzt_playlist_text;

typedef enum mzt_confirm_action {
    MZT_CONFIRM_CLEAR_QUEUE,
    MZT_CONFIRM_DELETE_PLAYLIST,
    MZT_CONFIRM_REMOVE_MISSING,
    MZT_CONFIRM_DELETE_SELECTION,
    MZT_CONFIRM_REMOVE_SCROBBLER,
    MZT_CONFIRM_REMOVE_OLDER,
    MZT_CONFIRM_UNENCRYPTED_SCROBBLER,
} mzt_confirm_action;

/* These start with Cancel selected and ignore a double click. */
static inline bool mzt_confirm_is_final(mzt_confirm_action action) {
    return action == MZT_CONFIRM_REMOVE_SCROBBLER || action == MZT_CONFIRM_REMOVE_OLDER ||
           action == MZT_CONFIRM_UNENCRYPTED_SCROBBLER;
}

typedef struct mzt_confirm_playlist {
    int64_t id;
    char key[128];
    bool snapshot;
} mzt_confirm_playlist;

typedef struct mzt_dialog_state {
    mzt_dialog_id active;
    gishur_box card_rect;
    gishur_box body_rect;
    double scroll_y;
    double max_scroll;
    mzt_smooth_scroller smooth;
    mzt_overlay_scrollbar sb;

    /* Dynamic hit-test table (zero fixed cap) */
    mzt_dlg_hit *hits;
    int hit_count;
    int hit_cap;

    /* Reusable plain text inputs (0..2) */
    p6_text_input inputs[3];
    gishur_box input_boxes[3];

    /* Protected password field for scrobbler API tokens / secrets */
    char scrob_token_buf[256];
    p6_password_field scrob_token_pw;
    char scrob_api_secret_buf[256];
    p6_password_field scrob_api_secret_pw;
    char scrob_vault_pass_buf[256];
    p6_password_field scrob_vault_pass_pw;
    bool scrob_token_reveal;
    bool scrob_edit_mode;
    char scrob_edit_id[96];
    char scrob_original_endpoint[256];
    char scrob_unencrypted[256]; /* the address that waits for the user's consent, as typed */
    char scrob_original_user[128];
    mzt_scrob_request scrob_request; /* what workflow_serial waits for */
    /* The form as it was sent. Later edits outlive the reply. */
    char scrob_sent_endpoint[256];
    char scrob_sent_user[128];
    int scrob_sent_storage;
    bool scrob_secret_edited;
    bool scrob_address_open; /* an added destination whose address was changed since */
    bool scrob_original_known; /* the originals are what the player holds */
    int scrob_kind_idx; /* 0=ListenBrainz, 1=Last.fm, 2=Koito */
    uint32_t scrob_clipboard_blocked;

    /* Transient status message inside active dialog */
    char notice[256];
    bool notice_is_error;
    uint64_t notice_seen_rev;

    /* Per-dialog draft & selection state */
    char props_path[512];
    mzt_ipc *props_ipc;

    char audio_device_id[128];
    bool audio_exclusive;
    int audio_shared_sink_idx; /* 0=auto, 1=pipewire, 2=pulse, 3=alsa */
    char audio_shared_endpoint[128];
    bool audio_shared_fallback;
    bool audio_software_volume;
    bool audio_allow_resample;
    bool audio_release_on_pause;
    char audio_direct_device[128];
    char audio_action_device[128];
    char audio_action_path[64];
    int audio_combo_indices[MZT_DLG_COMBO_MAX];
    char audio_combo_ids[MZT_DLG_COMBO_MAX][128];
    char audio_combo_paths[MZT_DLG_COMBO_MAX][64];
    int audio_combo_count;
    bool audio_auto_release;
    int audio_auto_release_sec;
    int audio_read_ahead_mb;
    bool audio_gapless;
    int audio_rg_idx; /* 0=off, 1=track, 2=album */
    double audio_preamp_db;
    int audio_buffer_ms;
    int audio_crossfade_ms;
    int audio_resample_rate;

    int stop_after_count;

    int art_budget_mib;

    int radio_exploration;
    int radio_batch_size;
    int radio_refill_threshold;
    int radio_anchor_idx; /* 0=pinned, 1=drift */
    bool radio_adventurous;
    bool radio_tuning_pending;
    bool radio_tuning_saw_stale;
    bool radio_tuning_refresh_needed;
    int radio_pending_exploration;
    int radio_pending_batch_size;
    int radio_pending_refill_threshold;
    int radio_pending_anchor_idx;
    bool radio_pending_adventurous;
    int radio_confirmed_exploration;
    int radio_confirmed_batch_size;
    int radio_confirmed_refill_threshold;
    int radio_confirmed_anchor_idx;
    bool radio_confirmed_adventurous;
    char radio_tuning_profile[128];
    uint64_t radio_tuning_notice_rev;
    uint64_t radio_tuning_push_rev;
    char radio_weight_profile[128];
    double radio_weight_origin;
    uint64_t radio_action_profiles_serial;
    uint64_t radio_action_push_rev;

    char taste_selected_seed[192];
    uint64_t taste_radio_rev;
    int taste_tab;       /* 0=Artists, 1=Genres, 2=Tracks, 3=Exclusions */
    int taste_excl_kind; /* 0=artist, 1=genre, 2=track */

    mzt_search_ranking ranking_draft;
    uint64_t ranking_draft_rev;
    uint64_t ranking_draft_gen;
    uint64_t ranking_sent_gen;
    uint64_t ranking_sent_search_rev;
    uint64_t ranking_sent_notice_rev;
    uint64_t ranking_open_notice_rev;
    bool ranking_draft_loaded;
    bool ranking_draft_dirty;
    bool ranking_save_pending;
    bool ranking_save_failed;
    char ranking_error[256];
    char rank_edit_orig[PATH_MAX];
    int rank_add_kind;
    bool rank_exclude_any;
    mzt_ipc *workflow_ipc;
    uint64_t workflow_serial;
    uint64_t annotation_serial, annotation_generation;
    int workflow_row;
    int workflow_subrow;
    int64_t review_before;
    char workflow_key[128];
    char workflow_recording[128];
    char workflow_path[512];
    char review_split[128];
    mzt_confirm_action confirm_action;
    int extension_workflow;
    struct mzt_playlist_editor *editor;
    int editor_focus;
    bool editor_remote;
    int64_t confirm_id;
    uint64_t confirm_connection;
    mzt_scrobbler_dest confirm_scrobbler;
    uint64_t confirm_scrobble_rev;
    bool confirm_remove_selected;
    bool upgrade_button_focused;
    char confirm_text[1280];
    char confirm_playlist_name[192];
    int confirm_track_count;
    bool confirm_is_core;
    mzt_confirm_playlist *confirm_items;
    size_t confirm_count;
    bool snapshot_delete;
    bool radio_delete_pending;
    bool genre_reset_pending;
    bool resume_unlimited[2];
    int resume_limits[2];
    int analysis_power;
    bool analysis_semantic_loaded;
    bool analysis_semantic_enabled;
    bool analysis_provider_dirty;
    uint64_t analysis_semantic_seen_serial;
    char analysis_provider_path[512];
    uint64_t pref_open_notice_rev;
    uint64_t open_notice_rev; /* Messages up to this one belong to an earlier dialog. */
    uint64_t analysis_seen_rev;
    uint64_t semantic_seen_rev;
    uint64_t mpd_seen_rev;
    bool mpd_fields_loaded; /* The saved source fills the fields once per opening. */
    int library_shuffle_percent;
    int radio_shuffle_percent;
    bool shuffle_write_pending;
    int shuffle_pending_lib;
    int shuffle_pending_radio;
    uint64_t shuffle_notice_seq;

    int selected_genre_idx;

    int col_table_idx; /* 0=Tracks, 1=Queue, 2=Playlists, 3=Search */
    mzt_view col_table_view;
    int col_selected_idx;

    /* Dynamic keybindings table (zero fixed cap, persisted cleanly) */
    mzt_keybinding *keybinds;
    size_t keybind_count;
    size_t keybind_cap;
    int rebinding_idx; /* -1 when not capturing */

    /* Scoped DSL keybindings dialog state (7 tabs matching Qt KeybindingsDialog) */
    int kb_tab; /* 0=Navigation, 1=Queue, 2=Library, 3=Explorer, 4=Search, 5=Playlists, 6=Global */
    int kb_selected_action;
    bool kb_capturing;
    mzt_key_seq kb_capture;
    bool kb_chord;
    bool kb_reset_pending;
    int kb_conflict_idx;
    bool kb_find_key_mode;

    /* Shared native dropdown/combo popover state */
    mzt_dlg_combo_popup combo;

    /* Modal parity interactive states */
    bool pb_info_tooltip_open;
    gishur_box pb_info_btn_rect;
    int src_tab; /* 0=Source directories, 1=Excluded directories */
    bool src_add_open;
    int src_selected_idx;
    int stop_after_mode_idx; /* 0=Off, 1=Current track, 2=N tracks, 3=Minutes, 4=Current album, 5=End of queue */
    int stop_after_minutes;
    bool stop_after_dirty;
    int genre_tab; /* 0=Aliases, 1=Ignored radio genres, 2=Vocabulary */
    bool genre_add_open;
    int panel_selected_idx;
    int panel_order_draft[4];
    bool panel_vis_draft[4]; /* 0=artists, 1=albums, 2=tracks, 3=right_sidebar */
    bool resume_save_pos;
    bool resume_restore_startup;
    int scrob_storage_idx; /* -1=saved or default storage, 0=System keyring, 1=Passphrase vault, 2=Session memory */
    char ti_align_draft[16];
    int ti_line_spacing_draft;
    bool ti_overflow_scroll_draft;
    int ti_field_order_draft[6];
    bool ti_field_visible_draft[6];
    int ti_vert_idx; /* 0=Top, 1=Center, 2=Bottom */
    bool ti_line_justify;
    int ti_meta_order[MZT_TI_META_COUNT];
    int ti_item_spacing;
    int ti_selected_field;
    int ti_selected_meta;
    bool ti_meta_visible[MZT_TI_META_COUNT];
    int ti_meta_when[MZT_TI_META_COUNT]; /* 0=Always, 1=If available, 2=Never */
    int ti_field_opacity[6];
    int ti_field_size[6];
    int ckpt_selected_idx;
    bool ckpt_accept_prefix;
    char ckpt_folder_filled[PATH_MAX]; /* What the page last put into the field, or would have. */
    char ckpt_drawn_id[128];
    char ckpt_drawn_through[64];
    char ckpt_accepted_through[64]; /* mzt_checkpoint_entry.omitted_through at the consent. */
    uint64_t ckpt_seen_rev;
    uint64_t ckpt_saved_rev;
    char ckpt_submitted[PATH_MAX]; /* What the page last sent to be saved. */
    bool link_add_open;
    int link_selected_idx;
    bool pl_exact_only;
    mzt_playlist_source pl_source;
    mzt_playlist_dialog_action pl_action;
    mzt_playlist_text pl_text;
    mzt_playlist_candidate *pl_candidates;
    size_t pl_candidate_count;
    mzt_playlist_info pl_target;
    int64_t pl_item_id;
    char pl_occurrence[128], pl_recording[128];
    char pl_context[640];
    char pl_observed_id[128], pl_observed_revision[128];
    char pl_last_added[PATH_MAX];
    int pl_selection, pl_first, pl_last_first, pl_visible, pl_rows, pl_format;
    gishur_box pl_list;
    bool pl_edit_match, pl_sharing;
    bool comment_truncated;
    uint64_t pl_notice_seen;
    int rank_selected_idx;
    int sem_selected_idx;
} mzt_dialog_state;

void mzt_dialogs_init(mzt_ui *ui);
void mzt_dialogs_destroy(mzt_ui *ui);

void mzt_dialogs_scrub_secret(mzt_ui *ui);
bool mzt_dialogs_secret_is_zeroed(const mzt_ui *ui);

/* Keeps the card of a library upgrade in step with the player. True when it changed. */
bool mzt_dialogs_follow_upgrade(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open(mzt_ui *ui, mzt_dialog_id id, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_confirm(mzt_ui *ui, mzt_confirm_action action, const mzt_playlist_info *playlist,
                         mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_confirm_playlist_selection(mzt_ui *ui, mzt_confirm_playlist *items, size_t count,
                                            mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_rating_review(mzt_ui *ui, const char *path, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_observed_edit(mzt_ui *ui, const char *id, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_remote_push(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_remote_push_playlist(mzt_ui *ui, int64_t playlist_id, const char *core_id,
                                           const char *name, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_remote_create(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_extension_workflow(mzt_ui *ui, const char *id, int workflow, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_annotation(mzt_ui *ui, const char *path, const char *connection,
                                 mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_track_properties_ex(mzt_ui *ui, const char *path, const char *conn_id, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_scrobble_creds(mzt_ui *ui, const mzt_scrobbler_dest *edit_dest,
                                     mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_close(mzt_ui *ui, SDL_Window *win);
void mzt_dialogs_open_playlist_add(mzt_ui *ui, const mzt_playlist_info *playlist, const mzt_playlist_track *track,
                                   mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_open_playlist_action(mzt_ui *ui, mzt_playlist_dialog_action action, const mzt_playlist_info *playlist,
                                      const mzt_playlist_track *track, const char *path, mzt_ipc *ipc, SDL_Window *win);
void mzt_dialogs_playlist_query_changed(mzt_ui *ui, mzt_ipc *ipc);
bool mzt_dialogs_handle_drop(mzt_ui *ui, const SDL_Event *event, mzt_ipc *ipc, SDL_Window *win, bool workspace);

const char *mzt_dialog_title(mzt_dialog_id id);
const char *mzt_library_upgrade_title(const mzt_library_upgrade *u);
bool mzt_dialog_from_name(const char *name, mzt_dialog_id *out);

/* Frame emission (called from mzt_ui_build_frame over main workspace). */
void mzt_dialogs_emit(mzt_ui *ui, const mzt_ipc_state *ipc, float vw, float vh);

/* Tick active dialog smooth scroller. Returns true if redraw needed. */
bool mzt_dialogs_tick(mzt_ui *ui, double now_ms);

/* Text input / password focus integration. */
p6_text_input *mzt_dialogs_active_text_input(mzt_ui *ui, uint32_t *out_style_id, gishur_box *out_text_box);
bool mzt_dialogs_has_password_focus(const mzt_ui *ui);
void mzt_dialogs_blur_inputs(mzt_ui *ui);

/* Input handlers when ui->dlg.active != MZT_DLG_NONE. */
bool mzt_dialogs_handle_pointer_down(mzt_ui *ui, float mx, float my, mzt_ipc *ipc, SDL_Window *win);
bool mzt_dialogs_handle_mouse_move(mzt_ui *ui, float mx, float my, bool lmb_held);
bool mzt_dialogs_handle_mouse_up(mzt_ui *ui);
bool mzt_dialogs_handle_wheel(mzt_ui *ui, float mx, float my, double delta_px,
                              bool immediate, double now_ms);
bool mzt_dialogs_handle_text_input(mzt_ui *ui, const char *utf8, size_t len);
bool mzt_dialogs_handle_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod, mzt_ipc *ipc, SDL_Window *win);

/* Keybinding persistence and lookup (returns action_id or NULL). */
void mzt_dialogs_load_keybindings(mzt_ui *ui);
void mzt_dialogs_save_keybindings(const mzt_ui *ui);
void mzt_dialogs_reset_keybindings(mzt_ui *ui);
const char *mzt_dialogs_match_keybinding(const mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod);
void mzt_dialogs_format_shortcut(SDL_Keycode key, SDL_Keymod mod, char *out, size_t cap);

#endif
