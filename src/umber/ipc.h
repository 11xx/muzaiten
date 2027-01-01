#ifndef MUZAITEN_IPC_H
#define MUZAITEN_IPC_H

#include "mzt_paths.h"
#include "json.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The player accepts folder patterns of up to 256 bytes. */
#define MZT_EXCLUDED_DIR_CAP 257U


typedef enum mzt_conn_state {
    MZT_CONN_DISCONNECTED = 0,
    MZT_CONN_CONNECTING,
    MZT_CONN_CONNECTED,
    MZT_CONN_DEMO,
    MZT_CONN_ERROR,
} mzt_conn_state;

typedef struct mzt_extension_session {
    char extension_id[128];
    char connection_id[128];
    uint64_t connection_generation;
    uint64_t process_generation;
} mzt_extension_session;

enum { MZT_TRACK_MAX_NAV_ARTISTS = 8 };

typedef struct mzt_entity_link {
    mzt_extension_session session;
    char destination[128];
    char service[65];
    char item[65];
    char key[513];
    char kind[32];
    char name[128];
} mzt_entity_link;

typedef struct mzt_nav_artist {
    char name[128];
    char destination[128];
    char service[65];
    char item[65];
    char key[513];
} mzt_nav_artist;

typedef struct mzt_local_source {
    char file[128];
    char version[24];
    char album[192];
    char track[65];
} mzt_local_source;

typedef struct mzt_track_navigation {
    mzt_local_source source;
    bool local_library;
    mzt_entity_link artist;
    mzt_entity_link album;
    mzt_extension_session radio;
    mzt_nav_artist nav_artists[MZT_TRACK_MAX_NAV_ARTISTS];
    int nav_artist_count;
} mzt_track_navigation;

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
    char recording_id[128];
    char release_id[128];
    char listing_id[128];
    char preference[16];
    double duration_sec;
    int sample_rate_hz;
    int bitrate_kbps;
    int bit_depth;
    int64_t file_size;
    int effective_rating; /* -1 = unset, 0..100 */
    bool has_user_rating;
    bool is_radio_pick;
    bool is_generated;
    bool missing;
    int play_next_ordinal;
    char route_issue_kind[32];
    char route_issue_message[192];
    bool never_radio;
    bool no_learn;
    mzt_track_navigation navigation;
} mzt_track;

typedef struct mzt_radio_reason {
    char occurrence_id[128];
    char path[512];
    char sentence[384];
    char breakdown[384];
} mzt_radio_reason;

typedef struct mzt_lib_artist {
    int64_t id;
    char selection_key[192];
    char name[192];
    char sort_name[192];
    int album_count;
} mzt_lib_artist;

typedef struct mzt_playlist_album {
    char key[192];
    char artist[192];
} mzt_playlist_album;

typedef struct mzt_playlist_add_item {
    char path[512];
    char ext_connection_id[128];
    char recording_id[128];
    char listing_id[128];
    char title[256];
    char artist[192];
    char album[192];
    double duration_sec;
    char catalogue_route[64];
    uint64_t catalogue_serial;
    int catalogue_row;
    bool has_catalogue_coords;
    bool catalogue_detail;
} mzt_playlist_add_item;

typedef struct mzt_lib_album {
    bool invalid_playlist_key;
    int64_t id;
    char selection_key[192];
    char title[192];
    char album_artist[192];
    char date[32];
    char original_date[32];
    char representative_dir[512];
    char representative_path[512];
    char artwork_token[96];
    char release_id[128];
    int track_count;
    int effective_rating; /* -1 = unset, 0..100 */
    int average_rating;   /* -1 = unset, 0..100 */
    bool has_user_rating;
} mzt_lib_album;

typedef struct mzt_tag_kv {
    char key[64];
    char value[256];
} mzt_tag_kv;

enum { MZT_COMMENT_MAX_BYTES = 65536U };

static inline const char *mzt_comment_str(const char *comment) {
    return comment != NULL ? comment : "";
}

bool mzt_comment_assign(char **dst, bool *out_truncated, const char *src, size_t src_len);

typedef struct mzt_track_details {
    bool loaded;
    char origin[32];
    char source_attribution[512];
    char provider[128];
    char service[64];
    char error_code[64];
    char error_message[256];
    char path[512];
    mzt_track track;
    char composer[192];
    char *comment;
    bool comment_truncated;
    char genres[192];
    int channels;
    int play_count;
    int64_t file_size;
    int file_rating;
    int effective_rating;
    bool has_user_rating;
    char preference[16];
    bool skip;
    bool never_radio;
    bool favorite;
    bool no_learn;
    mzt_tag_kv *tags;
    size_t tag_count;
    size_t tag_cap;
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

enum {
    MZT_ART_CACHE_MAX_ENTRIES = 16384,
    MZT_ART_SYNC_MAX_ITEMS = 96,
};

typedef enum mzt_art_sync_source {
    MZT_ART_SRC_CURRENT = 0,
    MZT_ART_SRC_LOCAL,
    MZT_ART_SRC_EXTENSION,
} mzt_art_sync_source;

typedef enum mzt_art_sync_priority {
    MZT_ART_PRIO_CRITICAL = 0,
    MZT_ART_PRIO_VIEWPORT,
    MZT_ART_PRIO_PREFETCH,
} mzt_art_sync_priority;

typedef struct mzt_art_sync_item {
    char key[256];
    mzt_art_sync_source source;
    mzt_art_sync_priority priority;
    int tier;
    bool resident;
    bool force_check;
    const char *file_path;
    const char *directory;
    const char *extension_id;
    const char *connection_id;
    const char *artwork_ref;
    const char *artwork_sha256;
    const char *route_id;
    const char *artwork_handle;
    const char *recording_id;
    const char *release_id;
    const char *listing_id;
    const char *media_uri;
    bool prefer_release;
    bool detail;
    bool account_avatar;
    uint64_t serial;
} mzt_art_sync_item;

#define MZT_ART_PENDING_DEADLINE_MS 15000.0

typedef struct mzt_art_entry {
    char key[256];
    char resolved_key[80];
    char path[384];
    char content_id[65];
    int16_t width;
    int16_t height;
    int16_t delivered_tier;
    int16_t requested_tier;
    int32_t avg_rgb;     /* 24-bit (r << 16) | (g << 8) | b, or -1 if absent */
    int32_t palette_rgb; /* optional dominant/palette RGB tint (from palette/1), or -1 if absent */
    uint8_t placeholder_bytes[48];
    uint8_t placeholder_len;
    mzt_art_status status;
    bool opaque;
    bool occupied;
    bool damage_checked;
    bool needs_recheck;
    bool local_source;
    uint8_t transient_retries;
    double last_check_ms;
    double next_retry_ms;
    double pending_since_ms;
    uint64_t stamp;
    uint64_t sync_epoch;       /* Last desired set containing this entry. */
    uint64_t request_generation;
    uint64_t catalogue_serial;
    uint64_t current_generation;
} mzt_art_entry;

typedef struct mzt_playlist_info {
    int64_t id;
    char core_id[128];
    char name[192];
    char *comment;
    bool comment_truncated;
    int track_count;
    int64_t total_duration_ms;
    int64_t created_at;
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

enum { MZT_PLAYLIST_CANDIDATE_LIMIT = 64, MZT_PLAYLIST_SEARCH_LIMIT = 64, MZT_PORTABLE_MATCH_LIMIT = 128 };

typedef struct mzt_playlist_candidate {
    char path[PATH_MAX];
    char label[256];
} mzt_playlist_candidate;

typedef struct mzt_playlist_track {
    int64_t item_id;
    char occurrence_id[128];
    int ordinal;
    /* Inverse permutations between canonical and ascending date-added order. */
    int added_rank;
    int added_source;
    char status[24];
    char source_text[512];
    char *comment;
    bool comment_truncated;
    char recording_id[128];
    char route_kind[32];
    char route_message[256];
    mzt_playlist_candidate *candidates;
    size_t candidate_count;
    mzt_track track;
} mzt_playlist_track;

typedef struct mzt_file_entry {
    mzt_local_source source;
    char name[256];
    char full_path[PATH_MAX];
    char artist[96];
    char album[96];
    double duration_sec;
    int rating;
    uint64_t size_bytes;
    bool is_dir;
    bool is_audio;
    bool unavailable;
    bool in_library;
    int track_count;                  /* folders: tracks beneath, -1 when unknown */
    char cover_path[1024];            /* folders: one audio file beneath; empty when unknown or longer */
} mzt_file_entry;

/* Facts about the audio files directly inside one folder. Zero or empty means
 * unknown or not shared by every file. */
typedef struct mzt_files_summary {
    bool valid;
    int track_count, dir_count, other_count, in_library_count;
    double duration_sec;
    uint64_t size_bytes;
    char cover_path[1024];
    char title[192], artist[192], year[16], codec[24];
    int sample_rate_hz, bit_depth, average_rating;
} mzt_files_summary;

/* One remembered folder listing. Entries are ordered folders first. */
typedef struct mzt_files_listing {
    char directory[PATH_MAX];
    char parent_directory[PATH_MAX];
    char listing_key[80];
    bool show_unsupported;
    bool complete;  /* every page has arrived */
    bool offline;   /* catalogue rows for a folder that could not be read */
    bool failed;    /* the last read failed; entries may still be from an earlier one */
    mzt_file_entry *entries;
    size_t count, cap;
    int total;
    mzt_files_summary summary;
    double checked_at_ms;
    uint64_t used_seq;
} mzt_files_listing;

typedef struct mzt_history_row {
    int64_t id;
    char listen_id[34];
    bool placeholder;
    int64_t listened_at_secs;
    bool time_known;
    bool locally_recorded;
    mzt_track track;
    bool any_sent;
    bool any_pending;
    char dest_summary[64];
} mzt_history_row;

#define MZT_SCROBBLER_NEEDS_CONSENT "unencrypted-confirmation-required"

typedef struct mzt_scrobbler_dest {
    char id[96];
    char kind[32];
    char type[32];
    char name[128];
    char endpoint[256];
    char api_root[256];
    char username[128];
    char status_text[192];
    char last_error[192];
    char health[16];
    char storage_backend[16];  /* keyring, passphrase, memory, legacy, environment or none */
    char storage_leftover[16]; /* storage that still holds an old copy, or empty */
    bool unencrypted; /* plain http to another computer */
    bool can_adopt;
    bool can_resume;
    bool enabled;
    bool authenticated;
    bool reserved;
    bool token_set;
    bool removal_incomplete;
    int queued_count;
    int pending;
    int sent;
} mzt_scrobbler_dest;

typedef struct mzt_scrobbler_backfill {
    bool running;
    char service[64];
    double progress; /* 0.0..1.0 or < 0.0 indeterminate */
    int imported;
    int total;
    char message[256];
    bool can_resume_lb;
} mzt_scrobbler_backfill;

typedef struct mzt_library_root {
    int64_t id;
    char name[128];
    char path[PATH_MAX];
    bool scan_enabled;
    bool library_enabled;
    int64_t last_scanned_at;
    char last_error[192];
} mzt_library_root;

typedef struct mzt_audio_device {
    char id[128];
    char hw_path[64];
    char name[192];
    char description[192];
    char backend[64];
    bool is_default;
    bool is_direct;
    bool held_by_pipewire;
    bool active;
} mzt_audio_device;

typedef struct mzt_audio_profile {
    bool loaded;
    char device_id[128];
    char shared_sink[32];              /* "auto", "pipewire", "pulse", "alsa" */
    char shared_endpoint[128];
    char shared_endpoint_label[192];
    bool shared_endpoint_fallback;
    bool shared_software_volume;
    bool shared_allow_resample;
    bool shared_release_sink_on_pause;
    char direct_device[64];            /* e.g. "hw:0" */
    char direct_device_id[128];
    char direct_device_label[192];
    int read_ahead_mb;                 /* 0..1024 step 16 */
    bool auto_release_exclusive;
    int auto_release_timeout_sec;      /* 1..600 */
    bool endpoints_supported;
    bool tooling_available;
    bool can_release_output_device;
    char output_status_text[256];
    bool exclusive_mode;
    bool gapless;
    char replaygain_mode[24]; /* "off", "track", "album" */
    double preamp_db;
    int buffer_ms;
    int crossfade_ms;
    int resample_rate;
    mzt_audio_device *devices;
    size_t device_count;
    size_t device_cap;
} mzt_audio_profile;

typedef struct mzt_artwork_cache_info {
    bool loaded;
    bool persistent;
    int64_t disk_bytes;
    int64_t payload_bytes;
    int64_t budget_bytes;
    int64_t user_budget_bytes;
    int64_t recommended_budget_bytes;
    int entry_count;
    char cache_dir[PATH_MAX];
} mzt_artwork_cache_info;

typedef struct mzt_radio_profile {
    char id[96];
    char name[128];
    bool active;
    int exploration;
    int batch_size;
    int refill_threshold;
    char anchor_mode[32];
    bool adventurous;
} mzt_radio_profile;

typedef struct mzt_radio_config {
    bool loaded;
    char active_profile[128];
    int exploration;
    int batch_size;
    int refill_threshold;
    char anchor_mode[32];
    bool adventurous;
    mzt_radio_profile *profiles;
    size_t profile_count;
    size_t profile_cap;
} mzt_radio_config;

typedef struct mzt_taste_item {
    char name[192];
    char subtitle[192];
    char path[512];
    int play_count;
    double affinity; /* 0.0..1.0 */
} mzt_taste_item;

typedef struct mzt_taste_exclusion {
    char kind[32]; /* "artist", "genre", "track" */
    char value[256];
} mzt_taste_exclusion;

typedef struct mzt_taste_profile {
    bool loaded;
    int total_listens;
    mzt_taste_item *top_artists;
    size_t top_artist_count;
    size_t top_artist_cap;
    mzt_taste_item *top_genres;
    size_t top_genre_count;
    size_t top_genre_cap;
    mzt_taste_item *top_tracks;
    size_t top_track_count;
    size_t top_track_cap;
    mzt_taste_exclusion *exclusions;
    size_t exclusion_count;
    size_t exclusion_cap;
    char (*seeds)[192];
    size_t seed_count;
    char active_seed[192];
} mzt_taste_profile;

typedef struct mzt_rank_rule {
    char kind[32];
    char field[48];
    char param[PATH_MAX];
    bool descending;
    bool enabled;
} mzt_rank_rule;

typedef struct mzt_rank_exclude {
    char glob[PATH_MAX];
    bool any_field;
} mzt_rank_exclude;

typedef struct mzt_search_ranking {
    mzt_rank_rule *rules;
    size_t rule_count;
    mzt_rank_exclude *excludes;
    size_t exclude_count;
} mzt_search_ranking;

typedef struct mzt_genre_entry {
    char name[128];
    char canonical[128];
    int track_count;
    bool hidden;
    char status[48];
    double idf;
    char sample_artists[384];
    char flags[192];
} mzt_genre_entry;

typedef struct mzt_genre_alias {
    char from[128];
    char to[128];
} mzt_genre_alias;

typedef struct mzt_analysis_status {
    bool loaded;
    bool available;
    bool running;
    char provider[128];
    char message[256];
    int analyzed;
    int pending;
    int failed;
    int total;
    double progress;
    char phase[96];
    double elapsed_secs;
    int embedded_groups;
    char embedding_model[128];
    char dsp_version[64];
    char expected_dsp_version[64];
    bool index_maintenance_running;
} mzt_analysis_status;

typedef struct mzt_semantic_hit {
    mzt_track track;
    double similarity;
} mzt_semantic_hit;

typedef struct mzt_semantic_state {
    bool loaded;
    bool available;
    bool searching;
    char provider[128];
    char message[256];
    int indexed_tracks;
    char query[256];
    mzt_semantic_hit *results;
    size_t result_count;
    size_t result_cap;
} mzt_semantic_state;

typedef struct mzt_checkpoint_entry {
    char id[128];
    char generation[64];
    char path[PATH_MAX];
    char timestamp[64];
    char label[192];
    char kind[32];
    char installation[128];
    char core_origin[128];
    char history_origin[128];
    int segment_count;
    int omitted_segments; /* Later parts of the copies that this point leaves out. */
    char omitted_through[64]; /* The last of them. */
    bool partial;         /* A restore needs the consent of the listener. */
    bool no_listener;     /* It does not say whose library it is, so only the command can restore it. */
    int64_t created_at;
    int track_count;
    int playlist_count;
    int64_t size_bytes;
} mzt_checkpoint_entry;

typedef struct mzt_recovery_status {
    bool known;
    bool no_copies; /* The open library has no automatic recovery copies. */
    bool current;
    bool unavailable;
    bool canceled;
    bool busy;
    bool newer;
    char last[64]; /* The generation of the last finished copy. */
    char error[384];
    char discovery_error[384];
} mzt_recovery_status;

/* An upgrade of the library at the start of the player, and how it ended. */
typedef struct mzt_library_upgrade {
    char state[12]; /* running, closed, upgraded, refused, failed or empty */
    char phase[12], reason[32], detail[768];
    double done, total;
    bool older_library;
} mzt_library_upgrade;

/* The databases from before an upgrade that are still beside this library. */
typedef struct mzt_older_library {
    bool present, removable, removing;
    int64_t bytes;
    /* Folders and command are whole or empty. The reason says why nothing can be removed. */
    char folders[1024], go_back[1024], reason[1024], message[768];
} mzt_older_library;

typedef struct mzt_legacy_adoption {
    bool loaded;
    bool detected;
    bool running;
    bool adopted;
    bool legacy_bridge;
    bool interrupted;
    bool reconciliation_idle;
    char legacy_path[PATH_MAX];
    int track_count;
    int rating_count;
    int playlist_count;
    char message[256];
} mzt_legacy_adoption;

typedef struct mzt_link_root {
    char old_prefix[PATH_MAX];
    char new_prefix[PATH_MAX];
    int affected_tracks;
} mzt_link_root;

typedef struct mzt_playlist_import_entry {
    char status[16];
    char title[192];
    char artist[160];
    char resolved[256];
    int score;
    mzt_playlist_candidate *candidates;
    size_t candidate_count;
    int choice; /* 0 keeps the match, -1 clears it, positive values select a candidate. */
} mzt_playlist_import_entry;

typedef enum mzt_playlist_source {
    MZT_PLAYLIST_SOURCE_FILE,
    MZT_PLAYLIST_SOURCE_TEXT,
    MZT_PLAYLIST_SOURCE_URL,
} mzt_playlist_source;

typedef struct mzt_portable_match {
    char other[128], basis[257], label[256];
    bool withdraw;
} mzt_portable_match;

typedef struct mzt_playlist_import_result {
    bool has_result;
    bool ok;
    bool dry_run;
    bool exact_only;
    int total_entries;
    int imported_count;
    int unmatched_count;
    bool pending;
    char preview_token[64];
    char playlist_name[192];
    char message[256];
    mzt_playlist_import_entry *entries;
    size_t entry_count;
    size_t entry_cap;
} mzt_playlist_import_result;

typedef struct mzt_playback_resume {
    bool loaded;
    bool available;
    bool save_position;
    bool restore_state;
    bool queue_unlimited[2];
    int queue_limits[2];
    char title[256];
    char artist[192];
    char album[192];
    char path[512];
    double position_sec;
    double duration_sec;
    int queue_index;
    int queue_count;
    char saved_at[64];
    char message[256];
} mzt_playback_resume;

typedef struct mzt_ext_dest {
    char id[65];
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
    char account_avatar_ref[256];
    char account_avatar_sha256[96];
    int work_active;
    int work_pending;
    int work_unknown;
} mzt_ext_conn;

typedef struct mzt_ext_readiness {
    char capability[64];
    char connection[96];
    char state[32];
    char reason[192];
} mzt_ext_readiness;

typedef struct mzt_ext_action_def {
    char id[64];
    char label[128];
    char placement[32];
    bool has_catalogue;
    bool needs_input;
} mzt_ext_action_def;

typedef struct mzt_report_group {
    char target[65], connection[96], reason[24];
    int64_t count, visible, oldest_ms;
    bool can_retry;
} mzt_report_group;

/* Outcome of the runtime's release verification. Zero is unverified, so an
   absent or unrecognised value never reads as signed. */
typedef enum mzt_ext_trust {
    MZT_EXT_TRUST_UNVERIFIED = 0,
    MZT_EXT_TRUST_THIRD_PARTY,
    MZT_EXT_TRUST_FIRST_PARTY,
} mzt_ext_trust;

typedef struct mzt_ext_info {
    char id[96];
    char name[128];
    char recommendation_label[96];
    char version[64];
    char latest_version[64];
    char publisher[128]; /* declared by the extension, never evidence of trust */
    char publisher_fingerprint[65];
    mzt_ext_trust trust;
    char state[32];
    char message[192];
    char last_error[192];
    char account_label[96];
    char account_handle[96];
    char account_avatar_ref[256];
    char account_avatar_sha256[96];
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
    bool has_settings;
    bool has_settings_known;
    char (*granted)[64];
    int granted_count;
    int granted_cap;
    mzt_ext_dest *destinations;
    int destination_count;
    int destination_cap;
    mzt_ext_conn *connections;
    int connection_count;
    int connection_cap;
    int outbox_backlog;
    int64_t report_warnings;
    mzt_report_group *reports;
    size_t report_count;
    int64_t oldest_unacked_ms;
    mzt_ext_readiness *readiness;
    size_t readiness_count;
    size_t readiness_cap;
    mzt_ext_action_def *actions;
    int action_count;
    int action_cap;
} mzt_ext_info;

typedef struct mzt_autoplay_source {
    char id[96];
    char label[128];
    char recommendation_label[96];
    char reason[128];
    bool available;
    bool selected;
} mzt_autoplay_source;

typedef struct mzt_queue_radio_start {
    bool active;
    int64_t id;
    char state[24]; /* "pending" or "failed" */
    char seed_occurrence_id[128];
    char source[96];
    char label[96];
    char error[192];
} mzt_queue_radio_start;

typedef struct mzt_ext_account {
    char id[128];
    char label[128];
    char handle[128];
    char avatar_ref[256];
    char avatar_sha256[96];
    bool active;
    bool is_brand;
} mzt_ext_account;

enum { MZT_EXT_MAX_CREDITS = 12 };

typedef struct mzt_ext_credit {
    char name[128];
    char join[32];
    bool has_artist;
    char artist_service[48];
    char artist_item[48];
    char artist_key[128];
} mzt_ext_credit;

typedef struct mzt_ext_item {
    char display_identity[65];
    char occurrence_key[513];
    int64_t added_at_ms;
    char kind[32];
    char title[192];
    char artist[192];
    char album[192];
    char released[32];
    char service[65];
    char item_type[65];
    char key[513];
    char delivering_key[192];
    char artwork_ref[256];
    char artwork_sha256[96];
    char artwork_handle[64];
    char recording_id[128];
    char release_id[128];
    char release_service[48];
    char release_item[48];
    char release_key[128];
    char release_title[160];
    char artist_service[48];
    char artist_item[48];
    char artist_key[128];
    char artist_name[128];
    mzt_ext_credit credits[MZT_EXT_MAX_CREDITS];
    int credit_count;
    char section_header[96];
    double duration_sec;
    int track_number;
    int rating;
    int row_index;
    uint64_t item_serial;
    bool deliverable;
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
    bool load_failed;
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

enum {
    MZT_EXT_SETTINGS_MAX_FIELDS = 24,
    MZT_EXT_SETTINGS_KEY_MAX = 48,
    MZT_EXT_SETTINGS_LABEL_MAX = 80,
    MZT_EXT_SETTINGS_DESC_MAX = 240,
    MZT_EXT_SETTINGS_MAX_OPTIONS = 24,
    MZT_EXT_SETTINGS_OPT_ID_MAX = 64,
    MZT_EXT_SETTINGS_TEXT_MAX = 256,
};

typedef enum mzt_ext_setting_type {
    MZT_EXT_SETTING_BOOL = 0,
    MZT_EXT_SETTING_CHOICE,
    MZT_EXT_SETTING_INT,
    MZT_EXT_SETTING_TEXT,
} mzt_ext_setting_type;

typedef struct mzt_ext_setting_option {
    char id[MZT_EXT_SETTINGS_OPT_ID_MAX + 1];
    char label[MZT_EXT_SETTINGS_LABEL_MAX + 1];
} mzt_ext_setting_option;

typedef struct mzt_ext_setting_field {
    char key[MZT_EXT_SETTINGS_KEY_MAX + 1];
    mzt_ext_setting_type type;
    char label[MZT_EXT_SETTINGS_LABEL_MAX + 1];
    char description[MZT_EXT_SETTINGS_DESC_MAX + 1];
    bool default_bool;
    int64_t default_int;
    char default_str[MZT_EXT_SETTINGS_TEXT_MAX + 1];
    mzt_ext_setting_option options[MZT_EXT_SETTINGS_MAX_OPTIONS];
    int option_count;
    bool has_min;
    int64_t min_val;
    bool has_max;
    int64_t max_val;
    bool has_step;
    int64_t step_val;
    bool has_max_length;
    int max_length;
} mzt_ext_setting_field;

typedef struct mzt_ext_setting_value {
    mzt_ext_setting_type type;
    bool b;
    int64_t i;
    char s[MZT_EXT_SETTINGS_TEXT_MAX + 1];
} mzt_ext_setting_value;

typedef struct mzt_ext_settings_state {
    char extension_id[96];
    uint64_t serial;
    bool loading;
    bool saving;
    bool loaded;
    bool from_write;
    bool last_was_reset;
    bool has_error;
    bool unsupported;
    bool restart_required;
    char error[256];
    mzt_ext_setting_field fields[MZT_EXT_SETTINGS_MAX_FIELDS];
    mzt_ext_setting_value values[MZT_EXT_SETTINGS_MAX_FIELDS];
    int field_count;
} mzt_ext_settings_state;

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

typedef struct mzt_radio_tuner_chip {
    char id[64];
    char label[96];
    bool active;
} mzt_radio_tuner_chip;

typedef struct mzt_diff_entry {
    int hunk_id;
    bool selectable;
    bool selected;
    char kind[16];     /* "added", "removed", "reordered", "moved", "unchanged" */
    char title[256];
    char artist[192];
    char album[192];
    char path[512];
    int old_index;     /* -1 when absent */
    int new_index;     /* -1 when absent */
} mzt_diff_entry;

typedef enum mzt_read_state {
    MZT_READ_IDLE,
    MZT_READ_LOADING,
    MZT_READ_READY,
    MZT_READ_ERROR,
} mzt_read_state;

typedef enum mzt_read_scope {
    MZT_READ_SCOPE_NONE,
    MZT_READ_SCOPE_ARTISTS,
    MZT_READ_SCOPE_ALBUMS,
    MZT_READ_SCOPE_TRACKS,
    MZT_READ_SCOPE_SEARCH,
    MZT_READ_SCOPE_FILES_ROOTS,
    MZT_READ_SCOPE_FILES,
    MZT_READ_SCOPE_PLAYLISTS,
    MZT_READ_SCOPE_PLAYLIST_TRACKS,
    MZT_READ_SCOPE_HISTORY,
    MZT_READ_SCOPE_HISTORY_STATS,
    MZT_READ_SCOPE_SCROBBLERS,
    MZT_READ_SCOPE_COUNT,
} mzt_read_scope;

typedef struct mzt_read_failure {
    bool has_data;
    uint64_t failed_request;
    char message[256];
} mzt_read_failure;

typedef enum mzt_workflow {
    MZT_WORKFLOW_RATING_REVIEW,
    MZT_WORKFLOW_DUPLICATE_COPIES,
    MZT_WORKFLOW_ANNOTATION,
    MZT_WORKFLOW_RADIO_PROFILE,
    MZT_WORKFLOW_SCAN_CONFIG,
    MZT_WORKFLOW_SEMANTIC_CONFIG,
    MZT_WORKFLOW_SEMANTIC_PROVIDER,
    MZT_WORKFLOW_MPD,
    MZT_WORKFLOW_EXTENSION,
    MZT_WORKFLOW_REMOTE,
    MZT_WORKFLOW_DRAFT,
    MZT_WORKFLOW_ACTION,
    MZT_WORKFLOW_TRACK_SOURCE,
    MZT_WORKFLOW_RUNTIME_INFO,
    MZT_WORKFLOW_OBS_LIST,
    MZT_WORKFLOW_OBS_READ,
    MZT_WORKFLOW_OBS_HISTORY,
    MZT_WORKFLOW_OBS_RECOVER,
    MZT_WORKFLOW_OBS_PLAY,
    MZT_WORKFLOW_OBS_EXPORT,
    MZT_WORKFLOW_OBS_SAVE,
    MZT_WORKFLOW_QUEUE_PLAY_CONFIG,
    MZT_WORKFLOW_COUNT,
} mzt_workflow;

typedef struct mzt_workflow_reply {
    mzt_json *data;
    uint64_t serial;
    bool pending;
} mzt_workflow_reply;

typedef struct mzt_ipc_state {
    mzt_read_failure read_failures[MZT_READ_SCOPE_COUNT];
    mzt_conn_state conn;
    uint64_t connection_generation;
    char socket_path[512];
    char last_error[256];
    char last_event[256];

    /* Persistent notice/error queue (preserved across subsequent unrelated ok:true replies) */
    uint64_t notice_seq;
    char notice_text[256];
    char notice_code[64];
    bool notice_is_error;
    bool notice_is_warning;
    int notice_timeout_ms;
    uint64_t last_runtime_notice_id;

    /* Handshake & versioning */
    int protocol_version;
    bool hello_done;
    bool subscribed;
    bool multiplexed_requests;
    bool startup_reply_invalid;
    bool initial_status_done;
    bool initial_queue_done;
    bool server_sliced_queue;
    char store_generation[96];
    bool portable_annotations;
    bool scan_show_placeholders;
    char scan_power[16];
    char (*scan_excluded_dirs)[MZT_EXCLUDED_DIR_CAP];
    size_t scan_excluded_dir_count;
    size_t scan_excluded_dir_cap;
    bool scan_excluded_dirs_loaded;
    uint64_t scan_config_rev;
    uint64_t semantic_model_rev;
    uint64_t mpd_import_rev;
    char access_tier[32];
    uint64_t incarnation;
    uint64_t queue_revision;
    uint64_t effect_watermark;
    uint64_t acked_watermark;

    /* Domain push-delta generation counters */
    uint64_t library_push_rev;
    uint64_t search_ranking_rev;
    uint64_t artwork_push_rev;
    uint64_t artwork_invalidation_rev;
    char art_inval_ring[64][PATH_MAX];
    bool art_inval_is_global[64];
    uint64_t playlists_push_rev;
    uint64_t scrobble_push_rev;
    uint64_t scrobblers_requested_rev;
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
    int library_shuffle_percent;
    int radio_shuffle_percent;
    bool repeat_ipc_unsupported;
    bool shuffle_ipc_unsupported;
    char play_instance_id[128];
    char play_instance_state[32];
    char output_route[64];
    char output_transport[64];
    char output_warning[256];
    char stalled_occurrence_id[128];
    char stall_message[256];
    uint64_t dsd_prompt_id;
    int64_t dsd_deadline_ms;
    char dsd_device[160];
    mzt_radio_reason *radio_reasons;
    size_t radio_reason_count;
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
    int current_channels;
    int current_rating; /* -1 = unset, 0..100 */
    char current_preference[16];
    char current_ext_id[96];
    char current_ext_connection_id[128];
    bool current_is_personal;
    char current_occurrence_id[128];
    char current_recording_id[128];
    char current_release_id[128];
    char current_listing_id[128];
    uint64_t current_artwork_generation;
    char current_artwork_ref[256];
    char current_artwork_sha256[96];
    char current_artwork_key[96];
    char current_artwork_path[PATH_MAX];
    bool current_artwork_needs_recheck;
    int current_index;
    uint64_t current_track_gen;
    mzt_track_navigation current_navigation;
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
    bool play_next_boundary_known;
    int play_next_insert_index;
    bool queue_live_mirror;
    bool queue_is_playlist_sourced;
    bool queue_autoplay;
    bool queue_autoplay_known;
    char queue_observed_id[256];
    char queue_source_kind[32];
    int64_t queue_source_playlist_id;
    char queue_source_core_id[128];
    char queue_source_name[128];
    bool dynamic_queue_has_more;
    bool dynamic_queue_loading;
    bool dynamic_queue_generated;
    bool queue_can_generate;
    bool queue_more_pending;
    char queue_continuation_kind[16];
    char queue_autoplay_source[96];
    char queue_autoplay_source_id[96];
    char queue_autoplay_preference[96];
    char queue_autoplay_label[96];
    char queue_autoplay_reason[192];
    mzt_autoplay_source *queue_autoplay_sources;
    size_t queue_autoplay_source_count;
    size_t queue_autoplay_source_cap;
    char queue_autoplay_run[96];
    char queue_session_id[128];
    char queue_play_items[16];       /* "append" or "replace" */
    char queue_play_collections[16]; /* "replace" or "append" */
    uint64_t queue_play_config_rev;
    mzt_queue_radio_start queue_radio_start;
    double radio_start_since_ms;

    /* Extension Radio Tuner bar state (QueueScreen) */
    bool radio_tuner_active;
    bool radio_tuner_dismissed;
    char radio_tuner_title[128];
    mzt_radio_tuner_chip *radio_tuner_chips;
    size_t radio_tuner_chip_count;
    size_t radio_tuner_chip_cap;

    /* One-time read-only Qt state.sqlite settings snapshot */
    char *legacy_settings_json;
    bool tray_always_visible;
    bool legacy_settings_loaded;
    bool legacy_settings_requested;

    /* Active background jobs reported via status.active_jobs */
    bool scan_running;
    char scan_text[192];
    double scan_progress;
    int scan_pending_fill_count;
    bool scan_fill_paused;
    bool scan_settling;
    bool backfill_running;
    char backfill_text[192];
    double backfill_progress;
    bool analysis_running;
    char analysis_text[192];
    double analysis_progress;

    /* Queue-vs-playlist diff (dynamically grown) */
    mzt_diff_entry *diff_entries;
    size_t diff_entry_count;
    size_t diff_selected_count;
    char diff_token[128];
    bool diff_can_push_remote;
    size_t diff_entry_cap;
    int diff_added_count;
    int diff_removed_count;
    int diff_moved_count;
    int diff_ephemeral_count;
    bool diff_include_ephemeral;
    char diff_playlist_name[192];
    char diff_summary[256];
    bool diff_loaded;
    bool diff_loading;

    /* Virtualized / sliced queue window */
    mzt_track *queue_items;
    size_t queue_count;
    size_t queue_cap;
    int queue_slice_offset;
    uint64_t queue_slice_revision; /* Ordering represented by queue_items. */
    uint64_t queue_slice_connection;
    uint64_t queue_slice_incarnation;
    char queue_slice_store[96];
    int queue_total;
    int queue_generated_start_index;
    bool queue_generated_start_known;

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
    uint64_t lib_album_revision;
    bool playlist_editions;
    uint64_t playlist_list_revision, playlist_list_push;
    bool album_write_pending;
    bool lib_albums_loaded;
    bool lib_albums_loading;

    mzt_track *lib_tracks;
    size_t lib_track_count;
    size_t lib_track_cap;
    int lib_track_total;
    bool lib_tracks_loaded;
    bool lib_tracks_loading;
    bool lib_tracks_received;
    uint64_t lib_revision;
    mzt_track_details active_details;
    mzt_track_details properties_details;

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
    char search_index_error[256];
    bool search_status_requested;
    int search_indexed_tracks;
    int search_total_matches;
    int search_hidden_count;
    int64_t search_parse_us;
    int64_t search_match_us;
    int64_t search_spans_us;
    int64_t search_total_us;
    bool search_narrowing_hit;
    bool search_fuzzy;
    bool search_has_more;
    bool search_pending;

    /* Live Artwork resolution cache (compact LRU-bounded dense pool + O(1) key & content_id hash indices) */
    mzt_art_entry *art_cache;
    size_t art_cache_count;
    size_t art_cache_cap;
    int32_t *art_hash;
    size_t art_hash_cap;
    int32_t *art_cid_hash;
    size_t art_cid_hash_cap;
    uint64_t art_clock;
    uint64_t art_sync_epoch;
    bool art_sync_unsupported;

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
    char track_flags_path[512];
    bool track_flags_ready;
    bool track_flags_never_radio;
    bool track_flags_no_learn;
    int64_t loaded_playlist_id;
    char loaded_playlist_core_id[128];
    char loaded_playlist_store_generation[96];
    char playlist_basis[65];
    uint64_t playlist_tracks_revision, playlist_tracks_serial, playlist_tracks_push;
    bool playlist_tracks_stale;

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
    mzt_file_entry *files_entries;
    size_t files_entry_count;
    size_t files_entry_cap;
    uint64_t files_revision;
    int files_offset;
    int files_total;
    mzt_read_state files_read;
    bool files_loaded;
    bool files_show_unsupported;
    bool files_page_entries;
    uint64_t files_request_generation;

    /* Live History & Scrobblers */
    mzt_history_row *history_rows;
    size_t history_count;
    size_t history_cap;
    int history_total_listens;
    int history_stats_total;
    bool history_has_more;
    mzt_read_state history_read;
    mzt_read_state history_stats_read;
    mzt_read_state scrobblers_read;
    int64_t history_query_serial;
    char history_generation[96];
    bool history_requires_upgrade;
    bool history_loaded;
    char history_stats_summary[256];

    mzt_scrobbler_dest *scrobblers;
    size_t scrobbler_count;
    size_t scrobbler_cap;
    bool scrobblers_offline;
    bool scrobblers_offline_known;
    size_t scrobbler_toggles_pending;
    bool scrobblers_loaded;
    uint64_t scrobblers_revision;
    bool scrobbler_removal_pending;
    /* The last inline address that the runtime refused as unencrypted. */
    uint64_t scrobbler_address_serial;
    char scrobbler_address_id[sizeof(((mzt_scrobbler_dest *)0)->id)];
    char scrobbler_address[sizeof(((mzt_scrobbler_dest *)0)->endpoint)];
    size_t backlog_pending;
    char backlog_notice[256];
    double backlog_notice_until_ms;
    bool backlog_notice_is_error;
    mzt_scrobbler_backfill scrobbler_backfill;
    int scrobble_percent;
    int scrobble_min_secs;
    bool scrobble_threshold_pending;
    bool scrobble_threshold_unsupported;
    char scrobbler_notice[256];
    bool scrobbler_notice_is_error;
    char scrobbler_pending_auth_url[512];

    /* Runtime dialog state (all collections dynamically grown, zero fixed caps) */
    mzt_library_root *lib_roots;
    size_t lib_root_count;
    size_t lib_root_cap;
    bool lib_roots_loaded;

    mzt_audio_profile audio_profile;
    char stop_after_mode[32]; /* "off", "current", "count", "minutes", "album", "end" */
    int stop_after_tracks;
    int stop_after_minutes;
    bool stop_after_loaded;

    mzt_artwork_cache_info artwork_cache;
    bool artwork_budget_saving;
    mzt_radio_config radio_cfg;
    mzt_taste_profile taste_profile;

    mzt_search_ranking ranking;
    uint64_t ranking_rev;
    bool ranking_loaded;
    bool ranking_saving;
    bool radio_can_undo;
    bool radio_can_redo;

    mzt_genre_entry *genres;
    size_t genre_count;
    size_t genre_cap;
    mzt_genre_alias *genre_aliases;
    size_t genre_alias_count;
    size_t genre_alias_cap;
    bool genres_loaded;

    mzt_analysis_status analysis_status;
    uint64_t analysis_push_rev;
    bool analysis_status_pending;
    mzt_semantic_state semantic;

    mzt_checkpoint_entry *checkpoints;
    size_t checkpoint_count;
    size_t checkpoint_cap;
    bool checkpoints_loaded;
    uint64_t recovery_saved_rev; /* One more for each folder that was saved. */
    uint64_t checkpoints_rev; /* One more for each list that arrived. */
    char checkpoints_asked[64]; /* recovery_status.last when the list was asked for. */
    mzt_recovery_status recovery_status;
    char recovery_folder[PATH_MAX];

    mzt_legacy_adoption legacy_adoption;
    mzt_library_upgrade upgrade;
    mzt_older_library older;

    mzt_link_root *link_roots;
    size_t link_root_count;
    size_t link_root_cap;
    bool link_roots_loaded;
    char link_roots_notice[256];

    mzt_playlist_import_result playlist_import;
    uint64_t playlist_import_gen;
    mzt_track *playlist_search_items;
    size_t playlist_search_count;
    uint64_t playlist_search_gen;
    bool playlist_search_pending;
    bool portable_pending;
    mzt_portable_match portable_matches[MZT_PORTABLE_MATCH_LIMIT];
    size_t portable_match_count;
    char portable_match_recording[128];
    char playlist_notice[256];
    bool playlist_notice_error;
    uint64_t playlist_notice_rev;
    mzt_playback_resume playback_resume;
    bool resume_saving;

    mzt_workflow_reply workflows[MZT_WORKFLOW_COUNT];
    uint64_t observed_write_serial[2];
    uint64_t observed_saved_rev;
    char dialog_notice[256];
    bool dialog_notice_is_error;
    uint64_t dialog_notice_rev;

    /* Live Extensions Catalogue & Manager */
    mzt_ext_info *extensions;
    size_t extension_count;
    size_t extension_cap;
    bool extensions_loaded;
    bool ext_online_checks;
    bool ext_storage_reported;
    bool ext_storage_ready;
    char ext_storage_error[192];
    bool ext_release_busy;
    char ext_manager_notice[256];
    bool ext_manager_notice_is_error;
    uint64_t ext_manager_notice_rev;
    mzt_ext_vault_state ext_vault;
    mzt_ext_signin_state ext_signin;
    mzt_ext_settings_state ext_settings;

    char ext_active_id[96];
    char ext_route_id[96];
    char ext_session_route[96];
    mzt_extension_session ext_page_session;
    char ext_observed_revision[128];
    char ext_connection_id[128];
    char ext_destination[65];
    char ext_next_cursor[96];
    uint64_t ext_content_id;
    uint64_t ext_items_rev;
    bool ext_cached;
    bool ext_cached_complete;
    size_t ext_saved_tail; /* Display-only rows following a confirmed prefix. */
    bool ext_quiet_refresh;
    char ext_collection_kind[16];
    char ext_ordering[32];
    bool ext_has_more;
    bool ext_route_open;
    bool ext_route_closed_err;
    int ext_route_reopen_attempts;
    bool ext_loading;
    char ext_error[192];
    char ext_search_active_query[256];
    uint64_t ext_page_serial;
    uint64_t ext_detail_serial;
    uint64_t ext_track_link_seq;
    bool ext_track_link_pending;
    mzt_ext_account *ext_accounts;
    size_t ext_account_count;
    size_t ext_account_cap;
    char ext_accounts_ext_id[96];
    char ext_active_avatar_ref[256];
    char ext_active_avatar_sha256[96];
    uint64_t ext_accounts_rev;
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
    bool ext_detail_dynamic;
    bool ext_presentation_fallback;
    bool ext_detail_has_shelves;
    bool ext_detail_load_failed;
    bool ext_cursor_expired;
    mzt_ext_item ext_detail_root;
    char ext_detail_title[192];
    char ext_detail_subtitle[256];
    char ext_detail_header_sub[192];
    char ext_detail_bio[512];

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

    /* Opt-in Tier A debug telemetry state */
    bool debug_telemetry_enabled;
    char telemetry_session_id[96];

    /* Counters */
    uint64_t events_received;
    uint64_t replies_received;
    uint64_t state_version; /* incremented on every UI-visible mutation */
    double stop_after_deadline_ms; /* Local monotonic estimate for display only. */
} mzt_ipc_state;

/* Runtimes without storage readiness keep their command-time validation. */
static inline bool mzt_ext_storage_waiting(const mzt_ipc_state *s) {
    return s && s->ext_storage_reported && !s->ext_storage_ready;
}

static inline bool mzt_ipc_telemetry_active(const mzt_ipc_state *s) {
    return s != NULL && s->debug_telemetry_enabled;
}

typedef struct mzt_ipc mzt_ipc;

mzt_ipc *mzt_ipc_create(void);
void mzt_ipc_destroy(mzt_ipc *c);
void mzt_ipc_set_verbose(mzt_ipc *c, bool verbose);
bool mzt_ipc_is_verbose(const mzt_ipc *c);
void mzt_ipc_set_telemetry_state_dir(mzt_ipc *c, const char *state_dir);
void mzt_ipc_set_debug_telemetry(mzt_ipc *c, bool enabled, const char *state_dir);
const char *mzt_ipc_telemetry_path(const mzt_ipc *c);
uint64_t mzt_ipc_telemetry_dropped(const mzt_ipc *c);
void mzt_ipc_telemetry_flush(mzt_ipc *c);
void mzt_ipc_telemetry_sync_skip(mzt_ipc *c, const char *key, const char *reason);
void mzt_ipc_telemetry_pending_timeout(mzt_ipc *c, const char *key, int64_t pending_ms, int tier);
void mzt_ipc_telemetry_fallback_change(mzt_ipc *c, const char *key, const char *from_kind,
                                       const char *to_kind, int row, const char *surface);
void mzt_ipc_push_notice(mzt_ipc *c, const char *source, const char *message,
                         const char *code, bool is_error, bool is_warning, int timeout_ms);

/* Resolves the Muzaiten runtime AF_UNIX socket path via explicit socket or mzt_paths. */
bool mzt_ipc_resolve_socket(const char *explicit_socket, const char *explicit_state_root,
                            char *out_path, size_t out_cap);
bool mzt_ipc_resolve_socket_paths(const char *explicit_socket, const mzt_paths *paths,
                                  char *out_path, size_t out_cap);

/* Start the default runtime after a failed connection. In async mode poll
 * completes the attach. Both path arguments must outlive the client. */
bool mzt_ipc_start_runtime(mzt_ipc *c, const mzt_paths *paths, const mzt_paths_cli *cli, bool async);
bool mzt_ipc_owns_runtime(const mzt_ipc *c);
bool mzt_ipc_shutdown_runtime(mzt_ipc *c, int timeout_ms);
int mzt_ipc_fd(const mzt_ipc *c);

bool mzt_ipc_handshake_ready(const mzt_ipc_state *st);

/* The first check on each connection starts the handshake timeout. */
bool mzt_ipc_handshake_expired(mzt_ipc *c);

/* The link between a desktop and its runtime. */
typedef enum {
    MZT_LINK_UP,
    MZT_LINK_RECONNECTING, /* The child is alive but the socket is gone. */
    MZT_LINK_DETACHED,     /* A runtime owned by someone else is gone. */
    MZT_LINK_RESTARTING,   /* The child crashed or a restart was requested. */
    MZT_LINK_STOPPED,      /* The child was stopped on purpose. */
    MZT_LINK_FAILED,       /* The child keeps crashing or cannot start. */
} mzt_link_state;

/* Set what the link may do before the first connection. Both path arguments
 * must outlive the client. */
void mzt_ipc_set_runtime(mzt_ipc *c, const mzt_paths *paths, const mzt_paths_cli *cli,
                         const char *socket_path, bool may_start, bool no_upgrade);
/* Collect a dead child, watch for a runtime and restart a crashed child. Call
 * on the UI thread, which owns the child, after every poll. Never blocks on
 * the runtime. */
mzt_link_state mzt_ipc_tend_link(mzt_ipc *c);
mzt_link_state mzt_ipc_link(const mzt_ipc *c);
/* Start a runtime on the user's request if none is linked. A child which is
 * still draining is replaced once it exits. */
void mzt_ipc_revive_runtime(mzt_ipc *c);

/* Answers to an upgrade that left no library open, or that opened one. */
bool mzt_ipc_open_older_library(mzt_ipc *c);
void mzt_ipc_dismiss_upgrade(mzt_ipc *c);

bool mzt_ipc_connect(mzt_ipc *c, const char *socket_path);
/* Takes ownership of a connected socket and starts the IPC handshake. */
bool mzt_ipc_attach_socket(mzt_ipc *c, int fd);
void mzt_ipc_load_demo_fixture(mzt_ipc *c);
void mzt_ipc_load_bench_fixture(mzt_ipc *c);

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

static inline bool mzt_queue_slice_owned(const mzt_ipc_state *st) {
    if (!st) {
        return false;
    }
    return st->conn == MZT_CONN_DEMO ||
           (st->conn == MZT_CONN_CONNECTED && st->initial_queue_done &&
            st->queue_slice_connection == st->connection_generation && st->queue_slice_incarnation == st->incarnation &&
            !strcmp(st->queue_slice_store, st->store_generation));
}

static inline bool mzt_queue_slice_current(const mzt_ipc_state *st) {
    return mzt_queue_slice_owned(st) && (st->conn == MZT_CONN_DEMO || st->queue_slice_revision == st->queue_revision);
}

static inline bool mzt_queue_busy(const mzt_ipc_state *st) {
    return st->dynamic_queue_loading || st->queue_more_pending;
}

static inline bool mzt_queue_has_action(const mzt_ipc_state *st) {
    return st->conn == MZT_CONN_CONNECTED && st->initial_queue_done && st->queue_total > 0 &&
           (st->dynamic_queue_has_more || st->queue_can_generate || mzt_queue_busy(st));
}

static inline bool mzt_queue_radio_start_pending(const mzt_ipc_state *st) {
    return st != NULL && st->queue_radio_start.active &&
           strcmp(st->queue_radio_start.state, "pending") == 0;
}

static inline bool mzt_queue_radio_start_failed(const mzt_ipc_state *st) {
    return st != NULL && st->queue_radio_start.active &&
           strcmp(st->queue_radio_start.state, "failed") == 0;
}

static inline bool mzt_queue_radio_start_active(const mzt_ipc_state *st) {
    return mzt_queue_radio_start_pending(st) || mzt_queue_radio_start_failed(st);
}

static inline bool mzt_ipc_has_active_job(const mzt_ipc_state *st) {
    if (st == NULL) return false;
    return st->scan_running || st->backfill_running || st->analysis_running;
}

/* Core v1/v2 fetch & playback dispatchers */
bool mzt_ipc_fetch_status(mzt_ipc *c);
bool mzt_ipc_fetch_queue(mzt_ipc *c, int offset, int limit, bool around_current);
bool mzt_ipc_queue_window(mzt_ipc *c, int first_visible, int vis_count);
bool mzt_ipc_queue_window_inflight(const mzt_ipc *c, int row);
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
bool mzt_ipc_shuffle_percent(mzt_ipc *c, int library_percent, int radio_percent);
bool mzt_ipc_search_status(mzt_ipc *c);
bool mzt_ipc_retry_read(mzt_ipc *c, mzt_read_scope scope);
bool mzt_ipc_fetch_radio_reasons(mzt_ipc *c);
bool mzt_ipc_resolve_dsd_prompt(mzt_ipc *c, uint64_t request_id, bool accepted);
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
bool mzt_ipc_queue_move_many_anchored(mzt_ipc *c, const char *const *occurrences, const int *rows,
                                      size_t count, int destination, const char *after_occurrence);
bool mzt_ipc_queue_search_paths(mzt_ipc *c, const char *const *paths, size_t count, bool play);
bool mzt_ipc_queue_append_path(mzt_ipc *c, const char *path);
bool mzt_ipc_queue_append_paths(mzt_ipc *c, const char *const *paths, size_t count);
bool mzt_ipc_queue_insert_paths(mzt_ipc *c, const char *const *paths, size_t count, int destination);
bool mzt_ipc_queue_insert_paths_anchored(mzt_ipc *c, const char *const *paths, size_t count,
                                         int destination, const char *after_occurrence);
bool mzt_ipc_queue_play_next_path(mzt_ipc *c, const char *path);
bool mzt_ipc_queue_play_next_paths(mzt_ipc *c, const char *const *paths, size_t count);
bool mzt_ipc_queue_remove(mzt_ipc *c, const char *occurrence_id, int fallback_row);
bool mzt_ipc_queue_remove_many(mzt_ipc *c, const char *const *occurrences, const int *rows, size_t count);
bool mzt_ipc_queue_load_more(mzt_ipc *c);
bool mzt_ipc_queue_page(mzt_ipc *c);
bool mzt_queue_can_page(const mzt_ipc_state *st);
bool mzt_ipc_fetch_queue_playlist_diff(mzt_ipc *c, bool include_ephemeral);
bool mzt_ipc_queue_diff_toggle(mzt_ipc *c, size_t row);
bool mzt_ipc_queue_diff_edit(mzt_ipc *c, const char *action, const char *token, const char *name);
bool mzt_ipc_queue_playlist_sync(mzt_ipc *c, const char *direction);
bool mzt_ipc_queue_play_config_set(mzt_ipc *c, const char *items_mode, const char *collections_mode);
bool mzt_ipc_play_file(mzt_ipc *c, const char *path);
bool mzt_ipc_play_file_ex(mzt_ipc *c, const char *path, const char *placement);
bool mzt_ipc_set_autoplay(mzt_ipc *c, bool enabled);
static inline bool mzt_ipc_queue_set_autoplay(mzt_ipc *c, bool enabled) {
    return mzt_ipc_set_autoplay(c, enabled);
}
bool mzt_ipc_set_autoplay_source(mzt_ipc *c, const char *source);
static inline bool mzt_ipc_queue_set_autoplay_source(mzt_ipc *c, const char *source) {
    return mzt_ipc_set_autoplay_source(c, source);
}
bool mzt_ipc_set_live_mirror(mzt_ipc *c, bool enabled);

typedef enum mzt_library_queue_action {
    MZT_LIBRARY_QUEUE_PLAY,
    MZT_LIBRARY_QUEUE_NEXT,
    MZT_LIBRARY_QUEUE_APPEND,
} mzt_library_queue_action;

bool mzt_ipc_queue_library(mzt_ipc *c, mzt_library_queue_action action, const char *group_mode,
                           const char *artist, const char *const *albums, size_t album_count);
bool mzt_ipc_queue_library_ex(mzt_ipc *c, mzt_library_queue_action action, const char *group_mode,
                              const char *artist, const char *const *albums, size_t album_count,
                              const char *placement);
bool mzt_ipc_queue_library_paths(mzt_ipc *c, mzt_library_queue_action action,
                                 const char *const *paths, size_t count);
bool mzt_ipc_queue_library_paths_ex(mzt_ipc *c, mzt_library_queue_action action,
                                    const char *const *paths, size_t count, const char *placement);
bool mzt_ipc_files_import_directory(mzt_ipc *c, const char *directory);

/* Library v2 */
bool mzt_ipc_library_scan_start(mzt_ipc *c, bool force);
bool mzt_ipc_library_scan_start_root(mzt_ipc *c, const char *root_path, int64_t root_id, bool force);
bool mzt_ipc_library_scan_cancel(mzt_ipc *c);
bool mzt_ipc_library_scan_resume(mzt_ipc *c);
bool mzt_ipc_library_scan_discard(mzt_ipc *c);
bool mzt_ipc_fetch_library_artists(mzt_ipc *c, const char *group_mode, const char *filter,
                                   const char *sort, const char *dir, int offset, int limit);
bool mzt_ipc_fetch_library_albums(mzt_ipc *c, const char *group_mode, const char *artist,
                                  const char *filter, const char *sort, const char *dir,
                                  int offset, int limit);
bool mzt_ipc_fetch_library_albums_ex(mzt_ipc *c, const char *group_mode, const char *artist,
                                     const char *filter, const char *sort, const char *dir,
                                     bool reverse_groups, int offset, int limit);
bool mzt_ipc_fetch_library_tracks(mzt_ipc *c, const char *group_mode, const char *artist,
                                  const char *album, const char *filter, const char *sort,
                                  const char *dir, int offset, int limit);
bool mzt_ipc_has_active_track(const mzt_ipc_state *s);
void mzt_ipc_ensure_active_details(mzt_ipc *c);
void mzt_ipc_fetch_properties_details(mzt_ipc *c, const char *path, const char *conn_id);
void mzt_ipc_clear_properties_details(mzt_ipc *c);
void mzt_ipc_properties_flag_set(mzt_ipc *c, const char *flag, bool on);
bool mzt_ipc_track_flags_get(mzt_ipc *c, const char *path);
bool mzt_ipc_track_flags_set(mzt_ipc *c, const char *path, const char *flag, bool on);

/* Artwork v2 */
int mzt_artwork_canonical_tier(int phys_px, bool allow_1024);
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
bool mzt_ipc_artwork_resolve_extension_cat(mzt_ipc *c, const char *req_key,
                                           const char *extension_id, const char *connection_id,
                                           const char *artwork_ref, const char *sha256,
                                           const char *route_id, const char *artwork_handle,
                                           bool detail, uint64_t serial,
                                           int size, bool force_check);
const char *mzt_ipc_artwork_lookup(const mzt_ipc_state *st, const char *req_key,
                                   bool *out_pending, bool *out_resolved);
const mzt_art_entry *mzt_ipc_artwork_entry(const mzt_ipc_state *st, const char *req_key);
const mzt_art_entry *mzt_ipc_artwork_find_by_content_id(const mzt_ipc_state *st, const char *content_id);
bool mzt_ipc_artwork_sync(mzt_ipc *c, int idle_ms,
                          const mzt_art_sync_item *items, size_t item_count);
bool mzt_ipc_artwork_needs_recheck(const mzt_art_entry *e, double now_ms, bool extensions_ready_changed);
bool mzt_ipc_artwork_apply_result(mzt_ipc *c, const char *req_key, const char *resolved_key,
                                  const char *status_str, bool hit, const char *png_path,
                                  int width, int height, double now_ms);
bool mzt_ipc_artwork_apply_result_ex(mzt_ipc *c, const char *req_key, const char *resolved_key,
                                     const char *status_str, bool hit, const char *path,
                                     int width, int height, const char *content_id,
                                     int delivered_tier, bool opaque, int32_t avg_rgb,
                                     double now_ms);
bool mzt_ipc_artwork_handle_update(mzt_ipc *c, const char *cache_key, const char *path,
                                   bool invalidated);
bool mzt_ipc_artwork_handle_enoent(mzt_ipc *c, const char *path);
void mzt_ipc_artwork_mark_damage_checked(mzt_ipc *c, const char *req_key, double now_ms);

typedef struct mzt_playlist_edit_request {
    const char *action, *id, *token, *name;
    const mzt_json *hunks;
    const bool *selected;
    int index, to;
    int64_t playlist_id;
    const char *core_playlist_id;
    const char *extension, *connection, *target, *mode, *cursor, *review_id;
    const char *title, *description;
    uint64_t queue_revision;
    bool remote, include_ephemeral, confirm_readd, standalone;
} mzt_playlist_edit_request;

bool mzt_ipc_playlist_edit(mzt_ipc *c, const mzt_playlist_edit_request *request);
bool mzt_ipc_workflow_request(mzt_ipc *c, mzt_workflow slot, const char *command, const char *args);
bool mzt_ipc_mpd_source(mzt_ipc *c, const char *action, const char *host, int port,
                         const char *directory, const char *password);
bool mzt_ipc_resolve_personal(mzt_ipc *c, const char *recording, const char *kind,
                               const mzt_json *heads, const mzt_json *value);
bool mzt_ipc_snapshot_merge(mzt_ipc *c, const char *key);
bool mzt_ipc_queue_ephemeral(mzt_ipc *c, const char *path, const char *connection, bool next);

/* Playlists & Queue Snapshots v2 */
enum {
    MZT_PLAYLIST_LRU_MAX_BYTES = 24U * 1024U * 1024U,
};

typedef enum mzt_pl_cache_hit {
    MZT_PL_CACHE_MISS = 0,
    MZT_PL_CACHE_CURRENT,
    MZT_PL_CACHE_STALE,
} mzt_pl_cache_hit;

typedef enum mzt_prefetch_adopt {
    MZT_PREFETCH_ADOPT_MISS = 0,
    MZT_PREFETCH_ADOPT_HIT,
    MZT_PREFETCH_ADOPT_INFLIGHT,
} mzt_prefetch_adopt;

bool mzt_ipc_fetch_playlists(mzt_ipc *c);
bool mzt_ipc_playlists_list_inflight(const mzt_ipc *c);
bool mzt_ipc_fetch_playlist_tracks(mzt_ipc *c, int64_t id, const char *core_id, int offset, int limit);
void mzt_ipc_playlist_cancel_visible_load(mzt_ipc *c);
void mzt_ipc_mark_playlist_tracks_stale(mzt_ipc *c);
bool mzt_ipc_prefetch_playlist_tracks(mzt_ipc *c, int64_t id, const char *core_id);
bool mzt_ipc_playlist_adopt_prefetch(mzt_ipc *c, int64_t id, const char *core_id);
bool mzt_ipc_playlist_prefetch_inflight(const mzt_ipc *c, int64_t *out_id, char *out_core_id, size_t core_cap);
bool mzt_ipc_playlist_prefetch_adopted(const mzt_ipc *c);
bool mzt_ipc_playlist_tracks_inflight_current(const mzt_ipc *c, int64_t id, const char *core_id);
mzt_pl_cache_hit mzt_ipc_playlist_cache_status(const mzt_ipc *c, int64_t id, const char *core_id);
mzt_pl_cache_hit mzt_ipc_playlist_cache_activate(mzt_ipc *c, int64_t id, const char *core_id);
size_t mzt_ipc_playlist_cache_bytes(const mzt_ipc *c);
size_t mzt_ipc_playlist_cache_count(const mzt_ipc *c);
bool mzt_ipc_playlist_play(mzt_ipc *c, int64_t id, const char *core_id, int start_index);
bool mzt_ipc_playlist_play_ex(mzt_ipc *c, int64_t id, const char *core_id, int start_index,
                              const char *placement);
bool mzt_ipc_playlist_enqueue(mzt_ipc *c, int64_t id, const char *core_id, bool play_next);
bool mzt_ipc_playlist_create(mzt_ipc *c, const char *name, const char *comment);
bool mzt_ipc_playlist_albums(mzt_ipc *c, const mzt_playlist_album *albums, size_t count,
                             const mzt_playlist_info *target, const char *name);
bool mzt_ipc_playlist_create_with_paths(mzt_ipc *c, const char *name, const char *comment,
                                        const char *const *paths, size_t path_count);
bool mzt_ipc_playlist_create_with_items(mzt_ipc *c, const char *name, const char *comment,
                                        const mzt_playlist_add_item *items, size_t item_count);
bool mzt_ipc_playlist_add_item(mzt_ipc *c, int64_t id, const char *core_id, const char *path);
bool mzt_ipc_playlist_add_items(mzt_ipc *c, int64_t id, const char *core_id,
                                const char *const *paths, size_t count);
bool mzt_ipc_playlist_add_track_items(mzt_ipc *c, int64_t id, const char *core_id,
                                      const mzt_playlist_add_item *items, size_t count);
bool mzt_ipc_observed_add_items(mzt_ipc *c, const char *observed_id,
                                const mzt_playlist_add_item *items, size_t count);
bool mzt_ipc_playlist_remove_items(mzt_ipc *c, int64_t id, const char *core_id,
                                   const int64_t *item_ids, const char *const *occurrence_ids,
                                   size_t count);
bool mzt_ipc_playlist_reorder_items(mzt_ipc *c, const mzt_playlist_info *playlist,
                                    const int *order, size_t count);
bool mzt_ipc_playlist_insert_items(mzt_ipc *c, const mzt_playlist_info *playlist, int after,
                                   char (*paths)[512], size_t count);
bool mzt_ipc_playlist_insert_track_items(mzt_ipc *c, const mzt_playlist_info *playlist, int after,
                                         const mzt_playlist_add_item *items, size_t count);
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
/* Remembered listing of an absolute folder, or NULL. Valid until the next call
 * that can receive a reply or change the cache. */
const mzt_files_listing *mzt_ipc_files_cached(const mzt_ipc *c, const char *directory, bool show_unsupported);
/* Asks for a folder that a view needs. Does nothing while the same folder is
 * being read or was checked recently. Urgent requests go ahead of prefetches. */
void mzt_ipc_files_want(mzt_ipc *c, const char *directory, bool show_unsupported, bool urgent, double now_ms);
/* Asks for a folder however recently it was checked. */
void mzt_ipc_files_recheck(mzt_ipc *c, const char *directory, bool show_unsupported, double now_ms);
bool mzt_ipc_files_reading(const mzt_ipc *c, const char *directory, bool show_unsupported);
void mzt_ipc_files_cache_clear(mzt_ipc *c);
/* Makes an absolute folder the one described by the files_* state fields. A
 * remembered listing is in place when this returns; it requests nothing. */
bool mzt_ipc_files_show(mzt_ipc *c, const char *directory, bool show_unsupported);
bool mzt_ipc_files_roots_inflight(const mzt_ipc *c);
bool mzt_ipc_fetch_files_page(mzt_ipc *c, const char *mode, const char *directory,
                              int offset, int limit, bool show_unsupported);
bool mzt_ipc_fetch_files_list(mzt_ipc *c, const char *mode, const char *directory,
                              int offset, int limit);

/* History & Scrobblers v2 */
bool mzt_ipc_fetch_history(mzt_ipc *c, int offset, int limit, const char *filter,
                           const char (*destinations)[96], size_t count);
bool mzt_ipc_prefetch_history(mzt_ipc *c, int limit, const char (*destinations)[96],
                              size_t count, double now_ms);
mzt_prefetch_adopt mzt_ipc_adopt_history_prefetch(mzt_ipc *c, const char (*destinations)[96],
                                                  size_t count, double now_ms);
bool mzt_ipc_history_prefetch_current(const mzt_ipc *c, const char (*destinations)[96],
                                      size_t count, double now_ms);
bool mzt_ipc_history_prefetch_inflight(const mzt_ipc *c);
bool mzt_ipc_prefetch_expire(mzt_ipc *c, double now_ms, double *out_next_expiry_ms);
/* Attach a connected socket owned by the caller's test. IPC takes ownership. */
/* Expires requests as if this much more time had passed. */
void mzt_ipc_smoke_advance_expiry(mzt_ipc *c, double ms);
bool mzt_ipc_attach_smoke_socket(mzt_ipc *c, int fd);
bool mzt_ipc_fetch_history_stats(mzt_ipc *c);
bool mzt_ipc_fetch_scrobblers(mzt_ipc *c);
/* A null ID selects global Offline mode. */
bool mzt_ipc_toggle_scrobbler(mzt_ipc *c, const char *id);
bool mzt_ipc_scrobblers_set_offline(mzt_ipc *c, bool offline);
void mzt_ipc_scrobble_wheel_target(const mzt_ipc *c, int *percent, int *seconds);
bool mzt_ipc_scrobblers_set_threshold(mzt_ipc *c, int percent, int seconds);
bool mzt_ipc_scrobbler_set_enabled(mzt_ipc *c, const char *id, bool enabled);
/* NULL fields are left out of the request. */
typedef struct mzt_scrobbler_save {
    const char *id; /* NULL adds a destination of `kind`. */
    const char *kind;
    const char *name;
    const char *endpoint;
    const char *username;
    const char *token;
    const char *api_key;
    const char *api_secret;
    const char *backend;
    bool allow_unencrypted; /* The user accepted a plain http address. */
} mzt_scrobbler_save;
/* The outcome arrives in the MZT_WORKFLOW_ACTION reply. */
bool mzt_ipc_scrobbler_save(mzt_ipc *c, const mzt_scrobbler_save *save);
bool mzt_ipc_scrobbler_credentials_set(mzt_ipc *c, const char *id, const char *username,
                                       const char *endpoint, const char *token);
bool mzt_ipc_scrobbler_credentials_set_ex(mzt_ipc *c, const char *id, const char *name,
                                          const char *username, const char *endpoint, const char *token);
bool mzt_ipc_history_scrobble_selected(mzt_ipc *c, const size_t *rows, size_t count,
                                        const char *const *destinations, size_t dest_count);
bool mzt_ipc_history_forget_behavior(mzt_ipc *c, const mzt_history_row *row, bool include_imported);
bool mzt_ipc_scrobbler_retry_pending(mzt_ipc *c, const char *const *ids, size_t count);
bool mzt_ipc_scrobbler_clear_backlog(mzt_ipc *c, const char *const *ids, size_t count);
bool mzt_ipc_fetch_ui_legacy_settings(mzt_ipc *c);
bool mzt_ipc_radio_tuner_toggle_chip(mzt_ipc *c, int chip_idx);
bool mzt_ipc_radio_tuner_dismiss(mzt_ipc *c);
bool mzt_ipc_start_extension_radio(mzt_ipc *c, const char *occurrence,
                                   const mzt_extension_session *session);
bool mzt_ipc_queue_radio_cancel(mzt_ipc *c, int64_t id);
void mzt_ipc_cancel_track_link(mzt_ipc *c);
bool mzt_ipc_local_source(const mzt_json *obj, mzt_local_source *source);
bool mzt_ipc_open_track_entity(mzt_ipc *c, const char *occurrence, bool album,
                               const mzt_entity_link *link);
bool mzt_ipc_search_rebuild_index(mzt_ipc *c);
const mzt_scrobbler_dest *mzt_scrobbler_target(const mzt_ipc_state *st, const char *id);
bool mzt_scrobbler_removable(const mzt_ipc_state *st, const mzt_scrobbler_dest *dest);
const mzt_scrobbler_dest *mzt_scrobbler_removal_target(const mzt_ipc_state *st, const char *id);
bool mzt_ipc_scrobbler_remove(mzt_ipc *c, const char *id);
bool mzt_ipc_scrobbler_test(mzt_ipc *c, const char *id);
bool mzt_ipc_scrobbler_lastfm_auth_begin(mzt_ipc *c, const char *backend);
void mzt_ipc_scrobbler_take_auth_url(mzt_ipc *c, char *out_url, size_t out_cap);
bool mzt_ipc_scrobbler_backfill_start(mzt_ipc *c, const char *service);
bool mzt_ipc_scrobbler_backfill_cancel(mzt_ipc *c);
bool mzt_ipc_scrobbler_backfill_reset(mzt_ipc *c, const char *service);

/* Dialog RPCs (Source Directories, Audio Profile, Track Flags, Stop After, Artwork Cache,
 * Radio Profiles/Config, Taste Profile, Ranking, Genre Curation, Audio Analysis,
 * Semantic Search, Checkpoints/Recovery, Legacy Adoption, Link Roots, Playlist Import, Resume) */
bool mzt_ipc_library_roots_list(mzt_ipc *c);
bool mzt_ipc_library_roots_add(mzt_ipc *c, const char *path);
/* Update flags on an existing source directory. Pass -1 for scan_enabled or
 * library_enabled to leave that flag omitted from the IPC request. */
bool mzt_ipc_library_roots_update(mzt_ipc *c, int64_t id, const char *path,
                                  int scan_enabled, int library_enabled);
bool mzt_ipc_library_roots_remove(mzt_ipc *c, int64_t id, const char *path);
bool mzt_ipc_library_scan_set_excluded_dirs(mzt_ipc *c, const char (*dirs)[MZT_EXCLUDED_DIR_CAP], size_t count);
bool mzt_ipc_library_scan_reset_excluded_dirs(mzt_ipc *c);
bool mzt_ipc_audio_profile_status(mzt_ipc *c);
bool mzt_ipc_audio_profile_set(mzt_ipc *c, const char *device_id, bool exclusive_mode,
                               bool gapless, const char *replaygain_mode, double preamp_db,
                               int buffer_ms, int crossfade_ms, int resample_rate);
bool mzt_ipc_audio_profile_set_full(mzt_ipc *c, bool bit_perfect,
                                    const char *shared_sink, const char *shared_endpoint,
                                    bool shared_endpoint_fallback, bool shared_software_volume,
                                    bool shared_allow_resample, bool shared_release_sink_on_pause,
                                    const char *direct_device,
                                    bool auto_release_exclusive, int auto_release_timeout_sec,
                                    int read_ahead_mb);
bool mzt_ipc_audio_device_takeover(mzt_ipc *c, const char *device_id);
bool mzt_ipc_audio_device_release(mzt_ipc *c, const char *device_id);
void mzt_ipc_clear_ext_manager_notice(mzt_ipc *c);
bool mzt_ipc_stop_after_status(mzt_ipc *c);
enum { MZT_STOP_MAX_MINUTES = 1440, MZT_STOP_MAX_SONGS = 999 };
bool mzt_ipc_stop_after_set_mode(mzt_ipc *c, const char *mode, int count);
bool mzt_ipc_artwork_cache_status(mzt_ipc *c);
bool mzt_ipc_artwork_cache_set_budget(mzt_ipc *c, int64_t budget_bytes);
bool mzt_ipc_artwork_cache_clear(mzt_ipc *c);
bool mzt_ipc_radio_profiles_list(mzt_ipc *c);
bool mzt_ipc_radio_profile_select(mzt_ipc *c, const char *name_or_id);
bool mzt_ipc_radio_config_set(mzt_ipc *c, int exploration, int batch_size, int refill_threshold,
                              const char *anchor_mode, bool adventurous);
bool mzt_ipc_radio_refresh(mzt_ipc *c);
bool mzt_ipc_taste_profile_status(mzt_ipc *c);
bool mzt_ipc_taste_profile_exclude(mzt_ipc *c, const char *action, const char *kind, const char *value);
bool mzt_ipc_ranking_config_get(mzt_ipc *c);
bool mzt_ipc_ranking_config_set(mzt_ipc *c, const mzt_search_ranking *ranking);
bool mzt_search_ranking_copy(mzt_search_ranking *dst, const mzt_search_ranking *src);
void mzt_search_ranking_clear(mzt_search_ranking *cfg);
bool mzt_ipc_radio_profile_history(mzt_ipc *c, bool redo);
bool mzt_ipc_genre_curation_status(mzt_ipc *c);
bool mzt_ipc_genre_curation_set(mzt_ipc *c, const char *action, const char *genre,
                                const char *target, bool hidden);
bool mzt_ipc_analysis_status(mzt_ipc *c);
bool mzt_ipc_analysis_start(mzt_ipc *c, bool force, int power);
bool mzt_ipc_analysis_cancel(mzt_ipc *c);
bool mzt_ipc_semantic_search_status(mzt_ipc *c);
bool mzt_ipc_semantic_search_query(mzt_ipc *c, const char *query, int limit);
bool mzt_ipc_checkpoints_list(mzt_ipc *c);
/* The list lacks the last copy, and none was asked for since that copy ended. */
bool mzt_ipc_checkpoints_behind(const mzt_ipc_state *st);
bool mzt_ipc_older_library_status(mzt_ipc *c);
bool mzt_ipc_older_library_remove(mzt_ipc *c);
bool mzt_ipc_recovery_folder_set(mzt_ipc *c, const char *path);
bool mzt_ipc_checkpoint_restore(mzt_ipc *c, const char *id, const char *path,
                                const char *destination, bool accept_prefix, const char *omitted_through);
bool mzt_ipc_legacy_adoption_status(mzt_ipc *c);
bool mzt_ipc_legacy_adoption_run(mzt_ipc *c, bool adopt_ratings, bool adopt_playlists);
bool mzt_ipc_library_link_roots_list(mzt_ipc *c);
bool mzt_ipc_library_link_roots_apply(mzt_ipc *c, const char *old_prefix, const char *new_prefix);
bool mzt_ipc_playlist_import_file(mzt_ipc *c, const char *path, const char *name);
bool mzt_ipc_playlist_import_source(mzt_ipc *c, mzt_playlist_source mode, const char *source,
                                    const char *name, bool exact_only, bool dry_run);
bool mzt_ipc_playlist_import_choice(mzt_ipc *c, size_t row, bool clear);
bool mzt_ipc_playlist_search(mzt_ipc *c, const char *query);
bool mzt_ipc_playlist_edit_match(mzt_ipc *c, int64_t id, const char *core_id, int64_t item_id,
                                 const char *occurrence, const char *path);
bool mzt_ipc_playlist_edit_comment(mzt_ipc *c, int64_t id, const char *core_id, int64_t item_id,
                                   const char *occurrence, const char *comment);
bool mzt_ipc_playlist_resolve_multi(mzt_ipc *c, int64_t id, const char *core_id);
bool mzt_ipc_playlist_remove_missing(mzt_ipc *c, int64_t id, const char *core_id);
bool mzt_ipc_playlist_remove_duplicates(mzt_ipc *c, int64_t id, const char *core_id);
bool mzt_ipc_playlist_history(mzt_ipc *c, int64_t id, const char *core_id, bool redo);
bool mzt_ipc_playlist_export(mzt_ipc *c, int64_t id, const char *core_id, const char *path, const char *format);
bool mzt_ipc_portable_import(mzt_ipc *c, const char *path, const char *ancestors);
bool mzt_ipc_portable_export(mzt_ipc *c, const char *path, const char *format, const char *selection, bool sharing);
bool mzt_ipc_portable_matches(mzt_ipc *c, const char *recording);
bool mzt_ipc_portable_match(mzt_ipc *c, const char *recording, const mzt_portable_match *match);
bool mzt_ipc_playlist_import_file_ex(mzt_ipc *c, const char *path, const char *name,
                                     bool exact_only, bool dry_run);
void mzt_ipc_playlist_import_clear(mzt_ipc *c);
bool mzt_ipc_playback_resume_status(mzt_ipc *c);
bool mzt_ipc_playback_resume_apply(mzt_ipc *c, const char *action);
bool mzt_ipc_playback_resume_set_settings(mzt_ipc *c, bool save_position, bool restore_state);
bool mzt_ipc_playback_resume_set_queue_limits(mzt_ipc *c, bool save_position, bool restore_state,
                                             const bool unlimited[2], const int limits[2]);

/* Ratings, Preference & Radio v2 */
bool mzt_ipc_rate_track(mzt_ipc *c, const char *path, int rating0to100, bool clear);
bool mzt_ipc_rate_track_ex(mzt_ipc *c, const char *path, const char *conn_id,
                           int rating0to100, bool clear);
void mzt_ipc_apply_track_rating(mzt_ipc *c, const char *path, const char *ext_id,
                                const char *item_id, int rating0to100);
void mzt_ipc_apply_track_rating_ex(mzt_ipc *c, const char *path, const char *ext_id,
                                   const char *item_id, const char *conn_id, int rating0to100);
bool mzt_ipc_ingest_json_line(mzt_ipc *c, const char *json_line);
bool mzt_ipc_prefer_track(mzt_ipc *c, const char *path, const char *preference);
bool mzt_ipc_prefer_track_ex(mzt_ipc *c, const char *path, const char *conn_id,
                             const char *preference);
bool mzt_ipc_rate_album(mzt_ipc *c, const char *album_artist, const char *album_title, const char *album_key,
                        int rating0to100, bool clear);
bool mzt_ipc_radio_status(mzt_ipc *c);
bool mzt_ipc_radio_toggle(mzt_ipc *c, const char *artist, const char *seed_path);
bool mzt_ipc_start_radio(mzt_ipc *c, const char *path);
bool mzt_ipc_start_taste_radio(mzt_ipc *c, const char *seed);
bool mzt_ipc_start_artist_radio(mzt_ipc *c, const char *artist);
bool mzt_ipc_start_mix(mzt_ipc *c, const char *mode);
bool mzt_ipc_radio_set_adventurous(mzt_ipc *c, bool adventurous);
bool mzt_ipc_stop_radio(mzt_ipc *c);

/* Extensions Catalogue, Manager, Sign-In & Secret Vault v2 */
bool mzt_ext_can_browse(const mzt_ext_info *e);
bool mzt_ext_action_can_invoke(const mzt_ext_info *e, const mzt_ext_action_def *action);
bool mzt_ipc_extensions_invoke(mzt_ipc *c, const char *id, const char *action, const char *input);
bool mzt_ipc_fetch_extensions_list(mzt_ipc *c);
bool mzt_ipc_fetch_extensions_status(mzt_ipc *c);
bool mzt_ipc_ext_status_inflight(const mzt_ipc *c);
bool mzt_ipc_prefetch_ext_saved_view(mzt_ipc *c, const mzt_paths *paths, const char *ext_id,
                                     const char *conn_id, uint64_t generation, const char *dest);
void mzt_ipc_catalogue_tick(mzt_ipc *c, const mzt_paths *paths, double now, bool visible);
bool mzt_ipc_ext_catalogue_open(mzt_ipc *c, const char *extension_id, const char *destination);
bool mzt_ipc_ext_catalogue_reopen(mzt_ipc *c);
bool mzt_ipc_ext_catalogue_browse(mzt_ipc *c, const char *destination, const char *cursor);
bool mzt_ipc_ext_catalogue_search(mzt_ipc *c, const char *query, const char *cursor);
bool mzt_ipc_ext_catalogue_more(mzt_ipc *c, int section);
bool mzt_ipc_catalogue_check_row(mzt_ipc *c, size_t row);
bool mzt_ipc_observed_export(mzt_ipc *c, const char *id, const char *revision, const char *file);
bool mzt_ipc_observed_save(mzt_ipc *c, const char *route_id, uint64_t serial);
bool mzt_ipc_ext_catalogue_detail(mzt_ipc *c, const char *service, const char *item_type,
                                  const char *key, const char *kind);
bool mzt_ipc_ext_catalogue_detail_ex(mzt_ipc *c, const char *service, const char *item_type,
                                     const char *key, const char *kind, const char *cursor);
bool mzt_ipc_ext_catalogue_close(mzt_ipc *c, bool detail_only);
bool mzt_ipc_ext_catalogue_action(mzt_ipc *c, bool detail, uint64_t serial, int action_index,
                                  const char *service, const char *item_type, const char *key);
bool mzt_ipc_ext_catalogue_action_ex(mzt_ipc *c, bool detail, uint64_t serial, int action_index,
                                     const char *service, const char *item_type, const char *key,
                                     const char *placement);
bool mzt_ipc_ext_catalogue_direct_action(mzt_ipc *c, const char *action, int row_index, bool detail);
bool mzt_ipc_ext_catalogue_direct_action_ex(mzt_ipc *c, const char *action, int row_index, bool detail,
                                            const char *placement);
bool mzt_ipc_ext_catalogue_direct_action_item(mzt_ipc *c, const char *action,
                                              const mzt_ext_item *it, bool detail);
bool mzt_ipc_ext_catalogue_direct_action_item_ex(mzt_ipc *c, const char *action,
                                                 const mzt_ext_item *it, bool detail,
                                                 const char *placement);
bool mzt_ipc_ext_catalogue_direct_action_rows(mzt_ipc *c, const char *action,
                                              const int *rows, size_t row_count, bool detail,
                                              int start_index, bool with_continuation);
bool mzt_ipc_ext_catalogue_direct_action_rows_ex(mzt_ipc *c, const char *action,
                                                 const int *rows, size_t row_count, bool detail,
                                                 int start_index, bool with_continuation,
                                                 const char *placement);
bool mzt_ipc_ext_catalogue_direct_action_root(mzt_ipc *c, const char *action);
bool mzt_ipc_ext_catalogue_direct_action_root_ex(mzt_ipc *c, const char *action, const char *placement);
void mzt_ipc_ext_item_set_rating(mzt_ipc *c, int item_idx, int rating0to100);
bool mzt_ipc_ext_accounts_list(mzt_ipc *c, const char *extension_id);
bool mzt_ipc_ext_account_switch(mzt_ipc *c, const char *extension_id, const char *account_id,
                                const char *label, const char *handle);

bool mzt_ipc_ext_set_enabled(mzt_ipc *c, const char *extension_id, bool enabled, bool ack_backlog);
bool mzt_ipc_ext_reports(mzt_ipc *c, const char *extension_id, const char *target,
                         const char *action, bool confirmed);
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

bool mzt_ipc_ext_settings_get(mzt_ipc *c, const char *extension_id);
bool mzt_ipc_ext_settings_set(mzt_ipc *c, const char *extension_id,
                              const char *const *keys,
                              const mzt_ext_setting_value *values, int count);
bool mzt_ipc_ext_settings_reset(mzt_ipc *c, const char *extension_id);
void mzt_ipc_ext_settings_clear(mzt_ipc *c);

bool mzt_ext_settings_key_valid(const char *key);
int mzt_ext_settings_find_choice(const mzt_ext_setting_field *f, const char *id);
bool mzt_ext_settings_validate_int_str(const mzt_ext_setting_field *f, const char *raw,
                                       int64_t *out_val, char *err_buf, size_t err_cap);
bool mzt_ext_settings_validate_text(const mzt_ext_setting_field *f, const char *raw,
                                    char *err_buf, size_t err_cap);

/* Looks up a queue track by global queue index from the currently cached slice. */
const mzt_track *mzt_ipc_queue_item_at(const mzt_ipc_state *st, int global_index);
const mzt_track *mzt_ipc_queue_item_for_radio_seed(const mzt_ipc_state *st,
                                                   const mzt_queue_radio_start *rs,
                                                   mzt_track *fallback_out);

#endif
