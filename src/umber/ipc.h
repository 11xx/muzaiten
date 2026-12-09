#ifndef MUZAITEN_IPC_H
#define MUZAITEN_IPC_H

#include "mzt_paths.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MZT_CLIENT_ID "muzaiten-umber"

typedef enum mzt_conn_state {
    MZT_CONN_DISCONNECTED = 0,
    MZT_CONN_CONNECTING,
    MZT_CONN_CONNECTED,
    MZT_CONN_DEMO,
    MZT_CONN_ERROR,
} mzt_conn_state;

typedef struct mzt_track {
    int index;
    int track_number;
    int disc_number;
    char title[256];
    char artist[192];
    char album[192];
    char album_artist[192];
    char date[32];
    char codec[32];
    char path[512];
    char parent_dir[512];
    char occurrence_id[128];
    char artwork_key[96];
    char ext_id[96];
    char ext_connection_id[128];
    char ext_artwork_ref[256];
    char ext_artwork_sha256[96];
    char preference[16];
    double duration_sec;
    int sample_rate_hz;
    int bitrate_kbps;
    int bit_depth;
    int64_t file_size;
    int effective_rating; /* -1 = unset, 0..100 */
    bool has_user_rating;
    bool is_radio_pick;
    bool never_radio;
    bool no_learn;
} mzt_track;

typedef struct mzt_lib_artist {
    int64_t id;
    char selection_key[192];
    char name[192];
    char sort_name[192];
    int album_count;
} mzt_lib_artist;

typedef struct mzt_lib_album {
    int64_t id;
    char selection_key[192];
    char title[192];
    char album_artist[192];
    char date[32];
    char original_date[32];
    char representative_dir[512];
    char representative_path[512];
    char artwork_token[96];
    int track_count;
    int effective_rating; /* -1 = unset, 0..100 */
    int average_rating;   /* -1 = unset, 0..100 */
    bool has_user_rating;
} mzt_lib_album;

typedef struct mzt_track_details {
    bool loaded;
    char path[512];
    mzt_track track;
    char genres[192];
    int channels;
    int64_t file_size;
    int file_rating;
    int effective_rating;
    bool has_user_rating;
    char preference[16];
    bool never_radio;
    bool no_learn;
} mzt_track_details;

typedef struct mzt_span {
    uint32_t start;
    uint32_t end;
} mzt_span;

typedef enum mzt_art_status {
    MZT_ART_NONE = 0,
    MZT_ART_PENDING,
    MZT_ART_READY,
    MZT_ART_DEFINITIVE_MISS,
    MZT_ART_TRANSIENT_MISS,
} mzt_art_status;

typedef struct mzt_search_hit {
    mzt_track track;
    double score;
    mzt_span *title_spans;
    int title_span_count;
    mzt_span *artist_spans;
    int artist_span_count;
    mzt_span *album_spans;
    int album_span_count;
    mzt_span *path_spans;
    int path_span_count;
} mzt_search_hit;

typedef struct mzt_art_entry {
    char key[384];
    char resolved_key[128];
    char path[PATH_MAX];
    int width;
    int height;
    mzt_art_status status;
    bool occupied;
    bool damage_checked;
    double last_check_ms;
    uint64_t stamp;
} mzt_art_entry;

typedef struct mzt_playlist_info {
    int64_t id;
    char core_id[128];
    char name[192];
    char comment[256];
    int track_count;
    int64_t total_duration_ms;
    int64_t updated_at;
    bool is_core;
} mzt_playlist_info;

typedef struct mzt_snapshot_info {
    char key[128];
    char kind[32];
    char name[192];
    char source_name[128];
    int64_t saved_at;
    int track_count;
} mzt_snapshot_info;

typedef struct mzt_playlist_track {
    int64_t item_id;
    char occurrence_id[128];
    int ordinal;
    char status[24];
    mzt_track track;
} mzt_playlist_track;

typedef struct mzt_ipc_file_dir {
    char name[192];
    char path[PATH_MAX];
} mzt_ipc_file_dir;

typedef struct mzt_history_row {
    int64_t id;
    int64_t listened_at_secs;
    bool time_known;
    bool locally_recorded;
    mzt_track track;
    bool any_sent;
    bool any_pending;
    char dest_summary[64];
} mzt_history_row;

typedef struct mzt_scrobbler_dest {
    char id[96];
    char type[32];
    char name[128];
    char api_root[256];
    bool enabled;
    bool reserved;
    int pending;
    int sent;
} mzt_scrobbler_dest;

typedef struct mzt_ext_dest {
    char id[64];
    char label[128];
    char kind[32];
    bool searchable;
} mzt_ext_dest;

typedef struct mzt_ext_conn {
    char connection[96];
    int64_t generation;
    bool connected;
    bool retired;
    char account_label[128];
    char account_handle[128];
    int work_active;
} mzt_ext_conn;

typedef struct mzt_ext_action_def {
    char id[64];
    char label[128];
    char placement[32];
} mzt_ext_action_def;

typedef struct mzt_ext_info {
    char id[96];
    char name[128];
    char version[64];
    char latest_version[64];
    char publisher[128];
    char state[32];
    char message[192];
    char last_error[192];
    char account_label[96];
    char account_handle[96];
    char release_source[32];
    bool enabled;
    bool can_invoke_actions;
    bool has_can_invoke_actions;
    bool connected;
    bool has_catalogue;
    bool sign_in_available;
    bool update_available;
    bool auto_update;
    bool auto_update_eligible;
    char (*granted)[64];
    int granted_count;
    int granted_cap;
    mzt_ext_dest *destinations;
    int destination_count;
    int destination_cap;
    mzt_ext_conn *connections;
    int connection_count;
    int connection_cap;
    mzt_ext_action_def *actions;
    int action_count;
    int action_cap;
} mzt_ext_info;

typedef struct mzt_ext_account {
    char id[128];
    char label[128];
    char handle[128];
    bool active;
    bool is_brand;
} mzt_ext_account;

typedef struct mzt_ext_item {
    char kind[32];
    char title[192];
    char artist[192];
    char album[192];
    char released[32];
    char service[64];
    char item_type[64];
    char key[192];
    char artwork_ref[256];
    char artwork_sha256[96];
    double duration_sec;
    int row_index;
    uint64_t item_serial;
    bool playable;
} mzt_ext_item;

typedef struct mzt_ext_comp_action {
    char label[128];
    char action[32];
    char target[192];
    char preference[32];
    int action_index;
    int action_row;
    int rating;
    int section_index;
    uint64_t serial;
} mzt_ext_comp_action;

typedef struct mzt_ext_section {
    char title[128];
    bool is_list;
    bool has_more;
    char next_cursor[96];
    int *row_indices;
    int row_count;
    int row_cap;
} mzt_ext_section;

typedef struct mzt_ext_signin_choice {
    char id[64];
    char label[160];
} mzt_ext_signin_choice;

typedef struct mzt_ext_signin_state {
    bool active;
    bool waiting;
    bool can_answer;
    bool prompt_secret;
    bool can_launch;
    char extension_id[96];
    char extension_name[128];
    char connection_id[96];
    char owner[96];
    char ticket[128];
    char stage[48];
    char prompt_kind[32];
    char credential[32];
    char title[160];
    char message[320];
    char user_code[96];
    char verification_uri[512];
    char pending_launch_url[512];
    mzt_ext_signin_choice *choices;
    int choice_count;
    int choice_cap;
} mzt_ext_signin_state;

typedef struct mzt_ext_vault_state {
    bool loaded;
    char backend[32];
    char state[48];
    bool persistent;
    bool unlocked;
    bool opening;
    bool exists;
    char description[256];
} mzt_ext_vault_state;

typedef struct mzt_diag_client {
    char client_id[96];
    char actor_id[96];
    char tier[32];
    bool subscribed;
    bool rebase_required;
    uint64_t ack_revision;
    uint64_t outbound_bytes;
    uint64_t peak_outbound_bytes;
    uint64_t dropped_deltas;
} mzt_diag_client;

typedef struct mzt_diff_entry {
    char kind[16];     /* "added", "removed", "reordered", "moved", "unchanged" */
    char title[256];
    char artist[192];
    char album[192];
    char path[512];
    int old_index;     /* -1 when absent */
    int new_index;     /* -1 when absent */
} mzt_diff_entry;

typedef struct mzt_ipc_state {
    mzt_conn_state conn;
    char socket_path[512];
    char last_error[256];
    char last_event[256];

    /* Handshake & versioning */
    int protocol_version;
    bool hello_done;
    bool subscribed;
    bool multiplexed_requests;
    bool initial_status_done;
    bool initial_queue_done;
    bool server_sliced_queue;
    char store_generation[96];
    char access_tier[32];
    uint64_t incarnation;
    uint64_t queue_revision;
    uint64_t effect_watermark;
    uint64_t acked_watermark;

    /* Domain push-delta generation counters */
    uint64_t library_push_rev;
    uint64_t search_push_rev;
    uint64_t artwork_push_rev;
    uint64_t artwork_invalidation_rev;
    char last_invalidated_art_path[PATH_MAX];
    uint64_t playlists_push_rev;
    uint64_t scrobble_push_rev;
    uint64_t extensions_push_rev;
    uint64_t ext_ready_gen;
    uint64_t radio_push_rev;

    /* Playback status & smooth 60fps timebase */
    char playback_state[32]; /* "Playing", "Paused", "Stopped" */
    bool is_playing;
    double elapsed_sec;
    double duration_sec;
    bool has_timebase;
    int64_t tb_position_ms;
    int64_t tb_duration_ms;
    double tb_rate;
    int64_t tb_monotonic_at_ms;
    double tb_received_local_ms;
    char tb_state[24];
    double volume_percent;
    char repeat_mode[32];
    char shuffle_mode[32];
    bool repeat_ipc_unsupported;
    bool shuffle_ipc_unsupported;
    char play_instance_id[128];
    char play_instance_state[32];
    char output_route[64];
    char output_transport[64];
    char current_title[256];
    char current_artist[192];
    char current_album[192];
    char current_path[512];
    char current_date[32];
    char current_year[16];
    char current_codec[32];
    int current_sample_rate_hz;
    int current_bitrate_kbps;
    int current_bit_depth;
    int current_rating; /* -1 = unset, 0..100 */
    char current_preference[16];
    char current_occurrence_id[128];
    char current_artwork_key[96];
    char current_artwork_path[PATH_MAX];
    int current_index;
    uint64_t current_track_gen;
    int undo_depth;
    int redo_depth;

    /* Radio & stop-after & queue source */
    bool radio_active;
    bool radio_loading;
    char radio_kind[32];
    bool stop_after_active;
    char stop_after_kind[24];
    int64_t stop_after_remaining_ms;
    int stop_after_remaining_tracks;
    bool queue_live_mirror;
    bool queue_autoplay;
    bool queue_autoplay_known;
    char queue_source_kind[32];
    int64_t queue_source_playlist_id;
    char queue_source_core_id[128];
    char queue_source_name[128];
    bool dynamic_queue_has_more;
    bool dynamic_queue_loading;
    bool dynamic_queue_generated;

    /* Active background jobs reported via status.active_jobs */
    bool scan_running;
    char scan_text[192];
    double scan_progress;
    bool backfill_running;
    char backfill_text[192];
    double backfill_progress;
    bool analysis_running;
    char analysis_text[192];
    double analysis_progress;

    /* Queue-vs-playlist diff (dynamically grown) */
    mzt_diff_entry *diff_entries;
    size_t diff_entry_count;
    size_t diff_entry_cap;
    int diff_added_count;
    int diff_removed_count;
    int diff_moved_count;
    char diff_playlist_name[192];
    char diff_summary[256];
    bool diff_loaded;
    bool diff_loading;

    /* Virtualized / sliced queue window */
    mzt_track *queue_items;
    size_t queue_count;
    size_t queue_cap;
    int queue_slice_offset;
    int queue_total;

    /* Live Library (v2) */
    mzt_lib_artist *lib_artists;
    size_t lib_artist_count;
    size_t lib_artist_cap;
    int lib_artist_total;
    bool lib_artists_loaded;
    bool lib_artists_loading;

    mzt_lib_album *lib_albums;
    size_t lib_album_count;
    size_t lib_album_cap;
    int lib_album_total;
    bool lib_albums_loaded;
    bool lib_albums_loading;

    mzt_track *lib_tracks;
    size_t lib_track_count;
    size_t lib_track_cap;
    int lib_track_total;
    bool lib_tracks_loaded;
    bool lib_tracks_loading;
    uint64_t lib_revision;
    mzt_track_details track_details;

    /* Live 98k Search (v2 + legacy fallback) */
    char search_query[256];
    mzt_track *search_items;
    size_t search_count;
    size_t search_cap;
    mzt_search_hit *search_hits;
    size_t search_hit_count;
    size_t search_hit_cap;
    uint64_t search_query_id;
    char search_index_state[32];
    int search_indexed_tracks;
    int search_total_matches;
    int64_t search_parse_us;
    int64_t search_match_us;
    int64_t search_spans_us;
    int64_t search_total_us;
    bool search_narrowing_hit;
    bool search_fuzzy;
    bool search_has_more;
    bool search_pending;

    /* Live Artwork resolution cache (dynamically grown open-addressed hash table) */
    mzt_art_entry *art_cache;
    size_t art_cache_count;
    size_t art_cache_cap;
    uint64_t art_clock;

    /* Live Playlists & Queue Snapshots */
    mzt_playlist_info *playlists;
    size_t playlist_count;
    size_t playlist_cap;
    bool playlists_loaded;

    mzt_snapshot_info *snapshots;
    size_t snapshot_count;
    size_t snapshot_cap;
    bool snapshots_loaded;

    mzt_playlist_track *playlist_tracks;
    size_t playlist_track_count;
    size_t playlist_track_cap;
    int64_t loaded_playlist_id;
    char loaded_playlist_core_id[128];

    mzt_track *snapshot_tracks;
    size_t snapshot_track_count;
    size_t snapshot_track_cap;
    char loaded_snapshot_key[128];
    bool snapshot_tracks_loaded;

    /* Live Files */
    char files_home_dir[PATH_MAX];
    char (*files_roots)[PATH_MAX];
    size_t files_root_count;
    size_t files_root_cap;
    bool files_roots_loaded;
    char files_mode[16];
    char files_directory[PATH_MAX];
    char files_parent_directory[PATH_MAX];
    mzt_ipc_file_dir *files_dirs;
    size_t files_dir_count;
    size_t files_dir_cap;
    mzt_track *files_tracks;
    size_t files_track_count;
    size_t files_track_cap;
    bool files_loaded;

    /* Live History & Scrobblers */
    mzt_history_row *history_rows;
    size_t history_count;
    size_t history_cap;
    int history_total_listens;
    bool history_has_more;
    bool history_loading;
    bool history_loaded;
    char history_stats_summary[256];

    mzt_scrobbler_dest *scrobblers;
    size_t scrobbler_count;
    size_t scrobbler_cap;
    bool scrobblers_offline;
    bool scrobblers_loaded;

    /* Live Extensions Catalogue & Manager */
    mzt_ext_info *extensions;
    size_t extension_count;
    size_t extension_cap;
    bool extensions_loaded;
    bool ext_online_checks;
    bool ext_storage_ready;
    char ext_storage_error[192];
    bool ext_release_busy;
    char ext_manager_notice[256];
    bool ext_manager_notice_is_error;
    mzt_ext_vault_state ext_vault;
    mzt_ext_signin_state ext_signin;

    char ext_active_id[96];
    char ext_route_id[96];
    char ext_connection_id[128];
    char ext_destination[64];
    char ext_next_cursor[96];
    bool ext_has_more;
    bool ext_route_open;
    bool ext_route_closed_err;
    bool ext_loading;
    char ext_error[192];
    char ext_search_active_query[256];
    uint64_t ext_page_serial;
    uint64_t ext_detail_serial;
    mzt_ext_account *ext_accounts;
    size_t ext_account_count;
    size_t ext_account_cap;
    mzt_ext_item *ext_items;
    size_t ext_item_count;
    size_t ext_item_cap;
    int ext_total_count;
    mzt_ext_section *ext_sections;
    size_t ext_section_count;
    size_t ext_section_cap;
    mzt_ext_comp_action *ext_actions;
    size_t ext_action_count;
    size_t ext_action_cap;
    bool ext_in_detail;
    bool ext_has_detail_root;
    mzt_ext_item ext_detail_root;
    char ext_detail_title[192];
    char ext_detail_subtitle[256];

    /* Diagnostics */
    int diag_connected_clients;
    int diag_subscribed_clients;
    int diag_slow_clients;
    uint64_t diag_dropped_deltas;
    uint64_t diag_rebase_transitions;
    uint64_t diag_dedup_entries;
    uint64_t diag_dedup_bytes;
    mzt_diag_client *diag_clients;
    size_t diag_client_count;
    size_t diag_client_cap;

    /* Counters */
    uint64_t events_received;
    uint64_t replies_received;
    uint64_t state_version; /* incremented on every UI-visible mutation */
} mzt_ipc_state;

typedef struct mzt_ipc mzt_ipc;

mzt_ipc *mzt_ipc_create(void);
void mzt_ipc_destroy(mzt_ipc *c);

/* Resolves the Muzaiten runtime AF_UNIX socket path via explicit socket or mzt_paths. */
bool mzt_ipc_resolve_socket(const char *explicit_socket, const char *explicit_state_root,
                            char *out_path, size_t out_cap);
bool mzt_ipc_resolve_socket_paths(const char *explicit_socket, const mzt_paths *paths,
                                  char *out_path, size_t out_cap);

/* Probes paths->runtime_socket via `runtime-info`; if unavailable, spawns sibling
 * `muzaiten-runtime` detached (forwarding explicit CLI path overrides) and waits
 * up to timeout_ms until `ok && startup_complete`. */
bool mzt_ipc_ensure_runtime(const mzt_paths *paths, const mzt_paths_cli *cli,
                            int timeout_ms, char *err, size_t err_cap);
bool mzt_ipc_owns_runtime(const mzt_ipc *c);
bool mzt_ipc_shutdown_runtime(mzt_ipc *c, int timeout_ms);
int mzt_ipc_fd(const mzt_ipc *c);

bool mzt_ipc_connect(mzt_ipc *c, const char *socket_path);
void mzt_ipc_load_demo_fixture(mzt_ipc *c);

/* Non-blocking pump: sends queued bytes, reads & processes incoming JSON lines.
 * timeout_ms == 0 never blocks. Returns true if state changed. */
bool mzt_ipc_poll(mzt_ipc *c, int timeout_ms);

/* Blocks up to timeout_ms until initial hello + status + queue are ready (or error). */
bool mzt_ipc_wait_ready(mzt_ipc *c, int timeout_ms);

/* Blocks up to timeout_ms until all currently queued requests receive replies. */
bool mzt_ipc_drain(mzt_ipc *c, int timeout_ms);

const mzt_ipc_state *mzt_ipc_get_state(const mzt_ipc *c);

/* Smooth 60 fps elapsed playback position interpolated from status.timebase. */
double mzt_ipc_interpolated_elapsed_sec(const mzt_ipc_state *st, double now_ms);

static inline bool mzt_ipc_has_active_job(const mzt_ipc_state *st) {
    if (st == NULL) return false;
    return st->scan_running || st->backfill_running || st->analysis_running ||
           st->radio_loading || st->dynamic_queue_loading;
}

/* Core v1/v2 fetch & playback dispatchers */
bool mzt_ipc_fetch_status(mzt_ipc *c);
bool mzt_ipc_fetch_queue(mzt_ipc *c, int offset, int limit, bool around_current);
bool mzt_ipc_queue_window(mzt_ipc *c, int first_visible, int vis_count);
bool mzt_ipc_fetch_diagnostics(mzt_ipc *c);
bool mzt_ipc_search(mzt_ipc *c, const char *query, int limit);
bool mzt_ipc_search_v2(mzt_ipc *c, const char *query, bool fuzzy, int offset, int limit);

bool mzt_ipc_play_pause(mzt_ipc *c);
bool mzt_ipc_stop(mzt_ipc *c);
bool mzt_ipc_next(mzt_ipc *c);
bool mzt_ipc_prev(mzt_ipc *c);
bool mzt_ipc_seek_ms(mzt_ipc *c, int64_t ms);
bool mzt_ipc_volume(mzt_ipc *c, double percent);
bool mzt_ipc_repeat(mzt_ipc *c, const char *mode);
bool mzt_ipc_shuffle(mzt_ipc *c, const char *mode);
void mzt_ipc_set_queue_slice_prefs(mzt_ipc *c, int limit, bool around_current);
bool mzt_ipc_queue_jump(mzt_ipc *c, const char *occurrence_id, int fallback_index);
bool mzt_ipc_queue_undo(mzt_ipc *c);
bool mzt_ipc_queue_redo(mzt_ipc *c);
bool mzt_ipc_queue_clear(mzt_ipc *c);
bool mzt_ipc_queue_deduplicate(mzt_ipc *c);
bool mzt_ipc_queue_collapse_play_next(mzt_ipc *c);
bool mzt_ipc_queue_move(mzt_ipc *c, const char *occurrence_id, int fallback_row, int destination);
bool mzt_ipc_queue_move_many(mzt_ipc *c, const char *const *occurrences, const int *rows,
                             size_t count, int destination);
bool mzt_ipc_queue_append_path(mzt_ipc *c, const char *path);
bool mzt_ipc_queue_append_paths(mzt_ipc *c, const char *const *paths, size_t count);
bool mzt_ipc_queue_play_next_path(mzt_ipc *c, const char *path);
bool mzt_ipc_queue_play_next_paths(mzt_ipc *c, const char *const *paths, size_t count);
bool mzt_ipc_queue_remove(mzt_ipc *c, const char *occurrence_id, int fallback_row);
bool mzt_ipc_queue_remove_many(mzt_ipc *c, const char *const *occurrences, const int *rows, size_t count);
bool mzt_ipc_queue_load_more(mzt_ipc *c);
bool mzt_ipc_fetch_queue_playlist_diff(mzt_ipc *c);
bool mzt_ipc_queue_playlist_sync(mzt_ipc *c, const char *direction);
bool mzt_ipc_play_file(mzt_ipc *c, const char *path);
bool mzt_ipc_stop_after_set(mzt_ipc *c, const char *kind, int value);
bool mzt_ipc_set_autoplay(mzt_ipc *c, bool enabled);
static inline bool mzt_ipc_queue_set_autoplay(mzt_ipc *c, bool enabled) {
    return mzt_ipc_set_autoplay(c, enabled);
}
bool mzt_ipc_set_live_mirror(mzt_ipc *c, bool enabled);

/* Library v2 */
bool mzt_ipc_library_scan_start(mzt_ipc *c, bool force);
bool mzt_ipc_library_scan_cancel(mzt_ipc *c);
bool mzt_ipc_fetch_library_artists(mzt_ipc *c, const char *group_mode, const char *filter,
                                   const char *sort, const char *dir, int offset, int limit);
bool mzt_ipc_fetch_library_albums(mzt_ipc *c, const char *group_mode, const char *artist,
                                  const char *filter, const char *sort, const char *dir,
                                  int offset, int limit);
bool mzt_ipc_fetch_library_tracks(mzt_ipc *c, const char *group_mode, const char *artist,
                                  const char *album, const char *filter, const char *sort,
                                  const char *dir, int offset, int limit);
bool mzt_ipc_fetch_track_details(mzt_ipc *c, const char *path);
bool mzt_ipc_track_flags_set(mzt_ipc *c, const char *path, const char *flag, bool on);

/* Artwork v2 */
bool mzt_ipc_artwork_resolve_local(mzt_ipc *c, const char *req_key,
                                   const char *directory, const char *path, int size);
bool mzt_ipc_artwork_resolve_local_ex(mzt_ipc *c, const char *req_key,
                                      const char *directory, const char *path,
                                      int size, bool force_check);
bool mzt_ipc_artwork_resolve_current(mzt_ipc *c, int size);
bool mzt_ipc_artwork_resolve_current_ex(mzt_ipc *c, int size, bool force_check);
bool mzt_ipc_artwork_resolve_extension(mzt_ipc *c, const char *req_key,
                                       const char *extension_id, const char *connection_id,
                                       const char *artwork_ref, const char *sha256, int size);
bool mzt_ipc_artwork_resolve_extension_ex(mzt_ipc *c, const char *req_key,
                                          const char *extension_id, const char *connection_id,
                                          const char *artwork_ref, const char *sha256,
                                          int size, bool force_check);
const char *mzt_ipc_artwork_lookup(const mzt_ipc_state *st, const char *req_key,
                                   bool *out_pending, bool *out_resolved);
const mzt_art_entry *mzt_ipc_artwork_entry(const mzt_ipc_state *st, const char *req_key);
bool mzt_ipc_artwork_needs_recheck(const mzt_art_entry *e, double now_ms, bool extensions_ready_changed);
bool mzt_ipc_artwork_apply_result(mzt_ipc *c, const char *req_key, const char *resolved_key,
                                  const char *status_str, bool hit, const char *png_path,
                                  int width, int height, double now_ms);
bool mzt_ipc_artwork_handle_update(mzt_ipc *c, const char *cache_key, const char *path,
                                   bool invalidated);
void mzt_ipc_artwork_mark_damage_checked(mzt_ipc *c, const char *req_key, double now_ms);

/* Playlists & Queue Snapshots v2 */
bool mzt_ipc_fetch_playlists(mzt_ipc *c);
bool mzt_ipc_fetch_playlist_tracks(mzt_ipc *c, int64_t id, const char *core_id, int offset, int limit);
bool mzt_ipc_playlist_play(mzt_ipc *c, int64_t id, const char *core_id, int start_index);
bool mzt_ipc_playlist_enqueue(mzt_ipc *c, int64_t id, const char *core_id, bool play_next);
bool mzt_ipc_playlist_create(mzt_ipc *c, const char *name, const char *comment);
bool mzt_ipc_playlist_create_with_paths(mzt_ipc *c, const char *name, const char *comment,
                                        const char *const *paths, size_t path_count);
bool mzt_ipc_playlist_add_item(mzt_ipc *c, int64_t id, const char *core_id, const char *path);
bool mzt_ipc_playlist_add_items(mzt_ipc *c, int64_t id, const char *core_id,
                                const char *const *paths, size_t count);
bool mzt_ipc_playlist_remove_items(mzt_ipc *c, int64_t id, const char *core_id,
                                   const int64_t *item_ids, const char *const *occurrence_ids,
                                   size_t count);
bool mzt_ipc_playlist_reorder_items(mzt_ipc *c, int64_t id, const char *core_id,
                                    const int64_t *item_ids, const char *const *occurrence_ids,
                                    size_t count);
bool mzt_ipc_playlist_rename(mzt_ipc *c, int64_t id, const char *core_id, const char *new_name);
bool mzt_ipc_playlist_delete(mzt_ipc *c, int64_t id, const char *core_id);
bool mzt_ipc_snapshot_restore(mzt_ipc *c, const char *key, int play_index);
bool mzt_ipc_fetch_snapshot_tracks(mzt_ipc *c, const char *key, int offset, int limit);
static inline bool mzt_ipc_fetch_queue_snapshot_tracks(mzt_ipc *c, const char *key,
                                                       int offset, int limit) {
    return mzt_ipc_fetch_snapshot_tracks(c, key, offset, limit);
}
bool mzt_ipc_snapshot_save_as(mzt_ipc *c, const char *name);
bool mzt_ipc_snapshot_remove(mzt_ipc *c, const char *key);

/* Files v2 */
bool mzt_ipc_fetch_files_roots(mzt_ipc *c);
bool mzt_ipc_fetch_files_list(mzt_ipc *c, const char *mode, const char *directory,
                              int offset, int limit);

/* History & Scrobblers v2 */
bool mzt_ipc_fetch_history(mzt_ipc *c, int offset, int limit, const char *filter, const char *dest_id);
bool mzt_ipc_fetch_history_stats(mzt_ipc *c);
bool mzt_ipc_fetch_scrobblers(mzt_ipc *c);
bool mzt_ipc_scrobblers_set_offline(mzt_ipc *c, bool offline);

/* Ratings, Preference & Radio v2 */
bool mzt_ipc_rate_track(mzt_ipc *c, const char *path, int rating0to100, bool clear);
bool mzt_ipc_prefer_track(mzt_ipc *c, const char *path, const char *preference);
bool mzt_ipc_rate_album(mzt_ipc *c, const char *album_artist, const char *album_title,
                        int rating0to100, bool clear);
bool mzt_ipc_radio_status(mzt_ipc *c);
bool mzt_ipc_radio_toggle(mzt_ipc *c, const char *artist, const char *seed_path);
bool mzt_ipc_start_radio(mzt_ipc *c, const char *path);
bool mzt_ipc_start_artist_radio(mzt_ipc *c, const char *artist);
bool mzt_ipc_start_mix(mzt_ipc *c, const char *mode);
bool mzt_ipc_radio_set_adventurous(mzt_ipc *c, bool adventurous);
bool mzt_ipc_stop_radio(mzt_ipc *c);

/* Extensions Catalogue, Manager, Sign-In & Secret Vault v2 */
bool mzt_ext_can_browse(const mzt_ext_info *e);
bool mzt_ipc_fetch_extensions_list(mzt_ipc *c);
bool mzt_ipc_fetch_extensions_status(mzt_ipc *c);
bool mzt_ipc_ext_catalogue_open(mzt_ipc *c, const char *extension_id, const char *destination);
bool mzt_ipc_ext_catalogue_browse(mzt_ipc *c, const char *destination, const char *cursor);
bool mzt_ipc_ext_catalogue_search(mzt_ipc *c, const char *query, const char *cursor);
bool mzt_ipc_ext_catalogue_detail(mzt_ipc *c, const char *service, const char *item_type,
                                  const char *key, const char *kind);
bool mzt_ipc_ext_catalogue_detail_ex(mzt_ipc *c, const char *service, const char *item_type,
                                     const char *key, const char *kind, const char *cursor);
bool mzt_ipc_ext_catalogue_close(mzt_ipc *c, bool detail_only);
bool mzt_ipc_ext_catalogue_action(mzt_ipc *c, bool detail, uint64_t serial, int action_index,
                                  const char *service, const char *item_type, const char *key);
bool mzt_ipc_ext_catalogue_direct_action(mzt_ipc *c, const char *action, int row_index, bool detail);
bool mzt_ipc_ext_catalogue_direct_action_item(mzt_ipc *c, const char *action,
                                              const mzt_ext_item *it, bool detail);
bool mzt_ipc_ext_accounts_list(mzt_ipc *c, const char *extension_id);
bool mzt_ipc_ext_account_switch(mzt_ipc *c, const char *extension_id, const char *account_id,
                                const char *label, const char *handle);

bool mzt_ipc_ext_set_enabled(mzt_ipc *c, const char *extension_id, bool enabled, bool ack_backlog);
bool mzt_ipc_ext_approve_update(mzt_ipc *c, const char *extension_id);
bool mzt_ipc_ext_check_updates(mzt_ipc *c, const char *extension_id_opt);
bool mzt_ipc_ext_install_update(mzt_ipc *c, const char *extension_id);
bool mzt_ipc_ext_install(mzt_ipc *c, const char *archive_or_url);
bool mzt_ipc_ext_set_auto_update(mzt_ipc *c, const char *extension_id, bool enabled);
bool mzt_ipc_ext_set_online_checks(mzt_ipc *c, bool enabled);
bool mzt_ipc_ext_remove_connection(mzt_ipc *c, const char *extension_id,
                                   const char *connection_id, int64_t generation);
bool mzt_ipc_ext_connect(mzt_ipc *c, const char *extension_id);

bool mzt_ipc_ext_signin_begin(mzt_ipc *c, const char *extension_id, const char *connection_id,
                              int64_t generation, const char *owner);
bool mzt_ipc_ext_signin_view(mzt_ipc *c, const char *extension_id, const char *owner);
bool mzt_ipc_ext_signin_answer(mzt_ipc *c, const char *extension_id, const char *owner,
                               const char *ticket, const char *value, bool secret);
bool mzt_ipc_ext_signin_launch(mzt_ipc *c, const char *extension_id, const char *owner,
                               const char *ticket);
bool mzt_ipc_ext_signin_cancel(mzt_ipc *c, const char *extension_id, const char *owner);
void mzt_ipc_ext_signin_take_launch_url(mzt_ipc *c, char *out_url, size_t out_cap);

bool mzt_ipc_ext_vault_status(mzt_ipc *c);
bool mzt_ipc_ext_vault_select_backend(mzt_ipc *c, const char *backend);
bool mzt_ipc_ext_vault_open(mzt_ipc *c, bool create, const char *passphrase);
bool mzt_ipc_ext_vault_lock(mzt_ipc *c);

/* Looks up a queue track by global queue index from the currently cached slice. */
const mzt_track *mzt_ipc_queue_item_at(const mzt_ipc_state *st, int global_index);

#endif
