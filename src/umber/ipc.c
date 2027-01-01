#define _GNU_SOURCE
#include "ipc.h"
#include "ui_catalogue_cache.h"
#include "ui_icons.h"
#include "json.h"

#include <SDL3/SDL.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef enum req_kind {
    REQ_HELLO = 1,
    REQ_SUBSCRIBE,
    REQ_STATUS,
    REQ_QUEUE,
    REQ_SEARCH,
    REQ_SEARCH_V2,
    REQ_SEARCH_APPEND,
    REQ_SEARCH_PLAY,
    REQ_SEARCH_JUMP,
    REQ_SEARCH_STATUS,
    REQ_DIAG,
    REQ_SYNC,
    REQ_ACK,
    REQ_ACTION,
    REQ_RATE,
    REQ_UNDO_REDO,
    REQ_REPEAT,
    REQ_SHUFFLE,
    REQ_LIB_ARTISTS,
    REQ_LIB_ALBUMS,
    REQ_LIB_TRACKS,
    REQ_LIB_QUEUE_TRACKS,
    REQ_ACTIVE_TRACK_DETAILS,
    REQ_PROPERTIES_DETAILS,
    REQ_ARTWORK_LOCAL,
    REQ_ARTWORK_CURRENT,
    REQ_ARTWORK_EXT,
    REQ_ARTWORK_SYNC,
    REQ_PLAYLISTS_LIST,
    REQ_QUEUE_SNAPSHOTS,
    REQ_PLAYLIST_TRACKS,
    REQ_PLAYLIST_PREFETCH,
    REQ_SNAPSHOT_TRACKS,
    REQ_PLAYLIST_MUTATE,
    REQ_PLAYLIST_ALBUMS,
    REQ_FILES_ROOTS,
    REQ_FILES_LIST,
    REQ_FILES_FOLDER,
    REQ_HISTORY_LIST,
    REQ_HISTORY_PREFETCH,
    REQ_HISTORY_STATS,
    REQ_SCROBBLERS_STATUS,
    REQ_RADIO_STATUS,
    REQ_RADIO_REASONS,
    REQ_EXTENSIONS_LIST,
    REQ_EXT_CAT_OPEN,
    REQ_EXT_TRACK_LINK,
    REQ_EXT_RADIO_START,
    REQ_QUEUE_RADIO_CANCEL,
    REQ_EXT_CAT_BROWSE,
    REQ_EXT_CAT_DETAIL,
    REQ_EXT_CAT_CLOSE,
    REQ_EXT_CAT_ACTION,
    REQ_EXT_CAT_PLAY,
    REQ_EXT_ACCOUNTS,
    REQ_EXT_ACCOUNT_SWITCH,
    REQ_EXT_MANAGER_MUTATE,
    REQ_EXT_SIGNIN_BEGIN,
    REQ_EXT_SIGNIN_VIEW,
    REQ_EXT_SIGNIN_ANSWER,
    REQ_EXT_SIGNIN_LAUNCH,
    REQ_EXT_SIGNIN_CANCEL,
    REQ_EXT_VAULT_STATUS,
    REQ_EXT_VAULT_MUTATE,
    REQ_EXT_SETTINGS_GET,
    REQ_EXT_SETTINGS_SET,
    REQ_QUEUE_LOAD_MORE,
    REQ_QUEUE_DIFF,
    REQ_QUEUE_SYNC,
    REQ_RUNTIME_SHUTDOWN,
    REQ_SCROBBLER_MUTATE,
    REQ_SCROBBLER_TOGGLE,
    REQ_SCROBBLER_THRESHOLD,
    REQ_SCROBBLER_REMOVE,
    REQ_SCROBBLER_CLEAR,
    REQ_SCROBBLER_RETRY,
    REQ_SCROBBLER_TEST,
    REQ_SCROBBLER_LASTFM_AUTH,
    REQ_SCROBBLER_BACKFILL,
    REQ_LIB_ROOTS_LIST,
    REQ_LIB_ROOTS_MUTATE,
    REQ_LIB_SCAN_START,
    REQ_AUDIO_PROFILE_STATUS,
    REQ_AUDIO_PROFILE_SET,
    REQ_AUDIO_DEVICE_MUTATE,
    REQ_PROPERTIES_FLAG,
    REQ_TRACK_FLAGS_GET,
    REQ_PROPERTIES_PREFERENCE,
    REQ_STOP_AFTER_STATUS,
    REQ_ARTWORK_CACHE_STATUS,
    REQ_ARTWORK_CACHE_MUTATE,
    REQ_RADIO_PROFILES_LIST,
    REQ_RADIO_CONFIG_SET,
    REQ_RADIO_PROFILE_HISTORY,
    REQ_TASTE_PROFILE_STATUS,
    REQ_TASTE_PROFILE_MUTATE,
    REQ_RANKING_CONFIG_GET,
    REQ_RANKING_CONFIG_SET,
    REQ_GENRE_CURATION_STATUS,
    REQ_GENRE_CURATION_MUTATE,
    REQ_ANALYSIS_STATUS,
    REQ_ANALYSIS_MUTATE,
    REQ_SEMANTIC_STATUS,
    REQ_SEMANTIC_QUERY,
    REQ_CHECKPOINTS_LIST,
    REQ_CHECKPOINT_MUTATE,
    REQ_LEGACY_STATUS,
    REQ_LEGACY_RUN,
    REQ_OLDER_STATUS,
    REQ_OLDER_REMOVE,
    REQ_LINK_ROOTS_LIST,
    REQ_LINK_ROOTS_APPLY,
    REQ_PLAYLIST_IMPORT,
    REQ_PLAYBACK_RESUME_STATUS,
    REQ_PLAYBACK_RESUME_APPLY,
    REQ_UI_LEGACY_SETTINGS_EXPORT,
    REQ_HISTORY_MUTATE,
    REQ_HISTORY_SCROBBLE,
    REQ_PLAYLIST_EDIT,
    REQ_PLAYLIST_EXPORT,
    REQ_PLAYLIST_SEARCH,
    REQ_PORTABLE_PREPARE,
    REQ_PORTABLE_IMPORT,
    REQ_PORTABLE_EXPORT,
    REQ_PORTABLE_MATCHES,
    REQ_PORTABLE_MATCH,
    REQ_WORKFLOW,
} req_kind;

typedef struct pending_req {
    uint64_t req_id;
    req_kind kind;
    int req_offset;
    int req_limit;
    int64_t aux_id;
    char aux_key[512];
    char aux_str[128];
    char cmd_name[48];
    double sent_ms;
    bool toggle_value;
    bool toggle_superseded;
    char (*backlog_ids)[96];
    size_t backlog_count;
} pending_req;

enum {
    MAX_ART_INFLIGHT = 32,
    MAX_ART_CURRENT_INFLIGHT = 2,
};

typedef struct queued_reader_req {
    char *line;
    req_kind kind;
    int req_offset;
    int req_limit;
    int64_t aux_id;
    char aux_key[512];
    char aux_str[128];
} queued_reader_req;

typedef struct portable_transfer {
    char **files;
    size_t count;
    char generation[96];
    char stage[PATH_MAX];
    char operation[128];
    char error[256];
    atomic_bool done;
    atomic_bool cancel;
    SDL_Thread *thread;
} portable_transfer;

typedef struct mzt_pl_stage {
    uint64_t serial;
    bool auto_page;
    int64_t req_id;
    char req_core_id[128];
    uint64_t req_push_rev;
    uint64_t req_list_revision;
    char req_store_generation[96];
    mzt_playlist_track *tracks;
    int64_t *added;
    size_t count;
    size_t cap;
    uint64_t revision;
    uint64_t push;
    char basis[65];
    bool basis_ok;
    bool has_playlist;
    int64_t playlist_id;
    char playlist_core_id[128];
    int64_t total;
    bool has_total;
    int restarts;
} mzt_pl_stage;

typedef struct mzt_pl_lru_entry {
    int64_t id;
    char core_id[128];
    char store_generation[96];
    uint64_t playlists_revision;
    uint64_t playlists_push_rev;
    char playlist_basis[65];
    int64_t total_count;
    mzt_playlist_track *tracks;
    size_t track_count;
    size_t bytes;
    uint64_t last_used_seq;
} mzt_pl_lru_entry;

typedef struct mzt_hist_prefetch_buf {
    bool valid;
    bool inflight;
    bool adopted;
    uint64_t serial;
    int64_t adopted_list_serial;
    int req_limit;
    char *req_line;
    uint64_t connection_generation;
    uint64_t scrobble_push_rev;
    char store_generation[96];
    char (*destinations)[96];
    size_t dest_count;
    mzt_history_row *rows;
    size_t count;
    size_t cap;
    int total_listens;
    bool has_more;
    double fetched_at_ms;
} mzt_hist_prefetch_buf;

enum {
    FILES_CACHE_MAX_BYTES = 16 * 1024 * 1024,
    FILES_FETCH_IN_FLIGHT = 4,
    FILES_FETCH_MAX = 32,
    FILES_FOLDER_PAGE = 500,
    FILES_RECHECK_MS = 2000,
    FILES_DRAWN_MS = 1000, /* a folder read this recently is on screen */
};

typedef struct files_cached {
    mzt_files_listing listing;
    mzt_files_summary given; /* as sent; negative numbers are absent members */
    bool combined;
    int next_offset;
    double touched_ms;
    uint64_t failed_request;
    char error[256];
} files_cached;

typedef struct files_fetch {
    uint64_t serial;
    uint64_t order;
    bool urgent;
    bool sent;
    bool keyed;     /* the request carried if_key */
    bool stale;     /* the store changed while the read was running */
    bool restarted;
    double asked_ms;
    int offset;
    bool show_unsupported;
    char directory[PATH_MAX];
    files_cached *build; /* pages held aside; NULL when they go straight into the cache */
} files_fetch;

typedef struct files_store {
    files_cached **cached;
    size_t count;
    size_t cap;
    files_fetch *fetches[FILES_FETCH_MAX];
    size_t fetch_count;
    uint64_t clock;
    bool shown; /* st.files_directory follows the cache */
} files_store;

struct mzt_ipc {
    files_store *files;
    double smoke_expiry_ms;
    mzt_entity_link expected_link;
    int64_t link_serial;
    uint64_t link_extensions_rev;
    uint64_t link_queue_rev;
    struct {
        mzt_library_queue_action action;
        char placement[16];
        char *query_prefix;
        const char **paths;
        size_t count;
        size_t cap;
        int64_t serial;
        uint64_t revision;
    } library_queue;

    queued_reader_req read_retry[MZT_READ_SCOPE_COUNT];
    char *read_base[MZT_READ_SCOPE_COUNT];
    uint64_t read_request_id[MZT_READ_SCOPE_COUNT];
    portable_transfer *portable;
    int64_t history_list_serial;
    int64_t files_list_serial;
    char files_listing_key[65];
    bool files_restart;
    bool files_system;
    int64_t history_stats_serial;
    int64_t scrobblers_serial;
    int64_t scrobblers_authority;
    int64_t scrobblers_refresh_serial;
    bool scrobblers_refresh_needed;
    int64_t track_flags_serial;
    int64_t queue_diff_serial;
    uint64_t pl_list_serial;
    uint64_t pl_list_req_push_rev;
    char pl_list_req_store_generation[96];
    mzt_playlist_info *pl_list_stage;
    size_t pl_list_stage_count;
    size_t pl_list_stage_cap;
    uint64_t pl_list_stage_revision;
    uint64_t pl_list_stage_push;
    int64_t pl_list_stage_total;
    bool pl_list_stage_has_total;
    bool pl_list_stage_rev_valid;
    int pl_list_restarts;
    mzt_pl_stage pl_tracks;
    mzt_pl_stage pl_prefetch;
    char *pl_prefetch_req_line;
    bool pl_prefetch_inflight;
    bool pl_prefetch_adopted;
    mzt_pl_lru_entry *pl_lru;
    size_t pl_lru_count;
    size_t pl_lru_cap;
    size_t pl_lru_bytes;
    uint64_t pl_lru_clock;
    mzt_hist_prefetch_buf hist_prefetch;
    bool ext_disk_prefetched;
    bool ext_open_preserve_disk_prefetch;
    char ext_disk_prefetch_id[128];
    char ext_disk_prefetch_dest[128];
    char ext_disk_prefetch_conn[96];
    uint64_t ext_disk_prefetch_gen;
    int fd;
    mzt_ipc_state st;
    char client_id[64];
    char actor_id[64];
    uint64_t next_command_id;
    uint64_t next_request_id;
    uint64_t last_audio_request;
    uint64_t last_ranking_write;
    uint64_t last_resume_write;
    uint64_t last_budget_write;

    char *rx_buf;
    size_t rx_len;
    size_t rx_cap;

    char *tx_buf;
    size_t tx_len;
    size_t tx_off;
    size_t tx_cap;
    bool tx_has_secret;

    pending_req *pending;
    size_t pending_count;
    size_t pending_cap;
    int art_inflight;
    int art_current_inflight;
    int64_t next_detail_serial;
    int64_t ext_request_seq;
    int64_t ext_accounts_seq;
    int64_t ext_settings_seq;
    char ext_settings_req_ext[96];
    mzt_catalogue_cache catalogue;
    bool ext_reopen_replay;
    bool ext_reopen_preserve_view;
    mzt_entity_link ext_reopen_detail;
    char ext_reopen_query[256];
    int64_t active_detail_serial;
    int64_t properties_detail_serial;

    /* Dynamic unbounded serializer used ONLY on legacy servers without multiplexed_requests. */
    queued_reader_req *reader_q;
    size_t reader_q_head;
    size_t reader_q_count;
    size_t reader_q_cap;
    bool reader_inflight;

    bool queue_refresh_needed;
    bool queue_slice_inflight;
    int queue_slice_req_offset;
    int queue_slice_req_limit;
    uint64_t queue_slice_req_rev;
    uint64_t queue_first_request; /* Orders requests across store and runtime changes. */
    int last_slice_offset;
    int last_slice_limit;
    bool last_slice_around_current;

    pid_t spawned_runtime_pid;
    struct stat runtime_exe;
    pthread_t starter;
    bool starting, available, start_failed, interactive_start;
    atomic_bool cancel_start, start_done, upgrade_changed;
    pthread_mutex_t upgrade_mutex; /* The starter thread writes, the UI thread takes. */
    mzt_library_upgrade upgrade_seen;
    mzt_library_upgrade upgrade_dismissed; /* Read by the listener, perhaps before the player could hear it. */
    double older_asked_ms;
    bool no_upgrade;
    const mzt_paths *paths;
    const mzt_paths_cli *paths_cli;
    char runtime_socket[512];

    /* Link supervision. The starter thread also watches for a runtime. */
    mzt_link_state link;
    bool may_start, watching, child_ready, revive_wanted;
    unsigned restarts;
    int watch_delay_ms, start_delay_ms, handshake_wait_ms;
    double linked_since_ms, restart_at_ms, handshake_deadline_ms;

    bool shutting_down;
    bool shutdown_reply_done;
    bool shutdown_reply_clean;
    bool verbose;

    /* Opt-in Tier A debug telemetry writer (allocated lazily only when active) */
    bool telemetry_cli_enabled;
    bool telemetry_runtime_enabled;
    char telemetry_dir[PATH_MAX];
    char telemetry_path[PATH_MAX];
    int telemetry_fd;
    char *telemetry_buf;
    size_t telemetry_buf_len;
    size_t telemetry_buf_cap;
    uint64_t telemetry_dropped;
    uint64_t telemetry_seq;

    /* Demo mode local undo stack snapshot (single-level toggle for offline smoke). */
    int demo_undo_index;
    bool demo_has_undo;
    bool demo_has_redo;
};

static void files_fetches_drop(mzt_ipc *c);
static void files_cache_mark_stale(mzt_ipc *c);
static void files_cache_rate(mzt_ipc *c, const char *path, const char *conn_id, int rating);
static bool files_shown_retry(mzt_ipc *c);

static double ipc_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static uint64_t monotonic_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ULL;
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static uint64_t next_command_id(mzt_ipc *c) {
    uint64_t now = monotonic_us();
    c->next_command_id = now > c->next_command_id ? now : c->next_command_id + 1ULL;
    return c->next_command_id;
}

static void ipc_format_wall_ts(char *buf, size_t cap) {
    if (buf == NULL || cap == 0U) return;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        snprintf(buf, cap, "00:00:00.000");
        return;
    }
    struct tm tmv;
    if (localtime_r(&ts.tv_sec, &tmv) == NULL) {
        snprintf(buf, cap, "00:00:00.000");
        return;
    }
    long ms = ts.tv_nsec / 1000000L;
    snprintf(buf, cap, "%02d:%02d:%02d.%03ld", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms);
}

static void ipc_vlog(const mzt_ipc *c, const char *fmt, ...) {
    if (c == NULL || !c->verbose || fmt == NULL) return;
    char ts[24];
    ipc_format_wall_ts(ts, sizeof(ts));
    fprintf(stderr, "[%s] ipc: ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static void extract_cmd_name(const char *line, char *out, size_t out_cap) {
    if (out == NULL || out_cap == 0U) return;
    out[0] = '\0';
    if (line == NULL) return;
    const char *p = strstr(line, "\"command\"");
    if (p == NULL) return;
    p += 9;
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    if (*p != '"') return;
    p++;
    size_t i = 0U;
    while (*p != '\0' && *p != '"' && i + 1U < out_cap) {
        if (*p == '\\' && p[1] != '\0') p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
}

void mzt_ipc_set_verbose(mzt_ipc *c, bool verbose) {
    if (c != NULL) c->verbose = verbose;
}

bool mzt_ipc_is_verbose(const mzt_ipc *c) {
    return c != NULL && c->verbose;
}

static void copy_str(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0U) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1U;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int64_t ipc_wall_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static bool ipc_extract_ext_id_from_uri(const char *uri, char *out, size_t out_cap) {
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

static void telemetry_sanitize_id(const char *raw, char *out, size_t out_cap) {
    if (out == NULL || out_cap == 0U) return;
    out[0] = '\0';
    if (raw == NULL) return;
    size_t w = 0U;
    for (const char *p = raw; *p != '\0' && w + 1U < out_cap; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.') {
            if (ch == '.' && w == 0U) continue;
            out[w++] = (char)ch;
        } else {
            out[w++] = '_';
        }
    }
    out[w] = '\0';
}

static void telemetry_flush_nonblock(mzt_ipc *c) {
    if (c == NULL || c->telemetry_fd < 0 || c->telemetry_buf == NULL || c->telemetry_buf_len == 0U) {
        return;
    }
    while (c->telemetry_buf_len > 0U) {
        ssize_t n = write(c->telemetry_fd, c->telemetry_buf, c->telemetry_buf_len);
        if (n > 0) {
            size_t wrote = (size_t)n;
            if (wrote < c->telemetry_buf_len) {
                memmove(c->telemetry_buf, c->telemetry_buf + wrote, c->telemetry_buf_len - wrote);
            }
            c->telemetry_buf_len -= wrote;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
}

static void telemetry_close_fd(mzt_ipc *c) {
    if (c == NULL) return;
    telemetry_flush_nonblock(c);
    if (c->telemetry_fd >= 0) {
        close(c->telemetry_fd);
        c->telemetry_fd = -1;
    }
    c->telemetry_buf_len = 0U;
}

static bool telemetry_ensure_open(mzt_ipc *c) {
    if (c == NULL || !c->st.debug_telemetry_enabled) return false;
    if (c->telemetry_fd >= 0) return true;
    if (c->telemetry_dir[0] == '\0') {
        const char *xdg = getenv("XDG_STATE_HOME");
        if (xdg != NULL && xdg[0] != '\0') {
            snprintf(c->telemetry_dir, sizeof(c->telemetry_dir), "%s/muzaiten/telemetry", xdg);
        } else {
            const char *home = getenv("HOME");
            if (home == NULL || home[0] == '\0') return false;
            snprintf(c->telemetry_dir, sizeof(c->telemetry_dir), "%s/.local/state/muzaiten/telemetry", home);
        }
    }
    if (c->st.telemetry_session_id[0] == '\0') {
        snprintf(c->st.telemetry_session_id, sizeof(c->st.telemetry_session_id),
                 "umber-%ld-%lld", (long)getpid(), (long long)ipc_wall_ms());
    }
    char safe_sid[96];
    telemetry_sanitize_id(c->st.telemetry_session_id, safe_sid, sizeof(safe_sid));
    if (safe_sid[0] == '\0') {
        copy_str(safe_sid, sizeof(safe_sid), "session");
    }
    if (!mzt_paths_mkdir_p(c->telemetry_dir, 0700)) {
        return false;
    }
    int n = snprintf(c->telemetry_path, sizeof(c->telemetry_path), "%s/%s-umber-%ld.jsonl",
                     c->telemetry_dir, safe_sid, (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(c->telemetry_path)) {
        c->telemetry_path[0] = '\0';
        return false;
    }
    int fd = open(c->telemetry_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NONBLOCK, 0600);
    if (fd < 0) return false;
    if (c->telemetry_buf == NULL) {
        size_t cap = 65536U;
        char *buf = (char *)malloc(cap);
        if (buf == NULL) {
            close(fd);
            return false;
        }
        c->telemetry_buf = buf;
        c->telemetry_buf_cap = cap;
        c->telemetry_buf_len = 0U;
    }
    c->telemetry_fd = fd;
    return true;
}

static void telemetry_emit_fields(mzt_ipc *c, const char *event_name, const char *extra_json_fields) {
    if (c == NULL || !c->st.debug_telemetry_enabled || event_name == NULL || event_name[0] == '\0') {
        return;
    }
    if (!telemetry_ensure_open(c)) {
        c->telemetry_dropped++;
        return;
    }
    char qev[128];
    char qsid[224];
    if (mzt_json_quote(event_name, qev, sizeof(qev)) == 0U ||
        mzt_json_quote(c->st.telemetry_session_id, qsid, sizeof(qsid)) == 0U) {
        c->telemetry_dropped++;
        return;
    }
    uint64_t mono_us = monotonic_us();
    int64_t wall_ms = ipc_wall_ms();
    uint64_t seq = ++c->telemetry_seq;

    char line[2048];
    int n = snprintf(line, sizeof(line),
                     "{\"ts_mono_us\":%llu,\"ts_wall_ms\":%lld,\"proc\":\"muzaiten-umber\","
                     "\"pid\":%ld,\"session_id\":%s,\"seq\":%llu,\"event\":%s,\"dropped\":%llu%s%s}\n",
                     (unsigned long long)mono_us,
                     (long long)wall_ms,
                     (long)getpid(),
                     qsid,
                     (unsigned long long)seq,
                     qev,
                     (unsigned long long)c->telemetry_dropped,
                     (extra_json_fields != NULL && extra_json_fields[0] != '\0') ? "," : "",
                     (extra_json_fields != NULL && extra_json_fields[0] != '\0') ? extra_json_fields : "");
    if (n <= 0 || (size_t)n >= sizeof(line)) {
        c->telemetry_dropped++;
        return;
    }
    size_t len = (size_t)n;
    if (c->telemetry_buf_len + len > c->telemetry_buf_cap) {
        telemetry_flush_nonblock(c);
    }
    if (c->telemetry_buf_len + len > c->telemetry_buf_cap) {
        c->telemetry_dropped++;
        return;
    }
    memcpy(c->telemetry_buf + c->telemetry_buf_len, line, len);
    c->telemetry_buf_len += len;
    telemetry_flush_nonblock(c);
}

static void telemetry_apply_wire(mzt_ipc *c, const mzt_json *msg, bool is_hello) {
    if (c == NULL || msg == NULL || msg->type != MZT_JSON_OBJECT) return;
    const mzt_json *sub = mzt_json_get(msg, "telemetry");
    if (sub != NULL && sub->type != MZT_JSON_OBJECT) sub = NULL;

    const char *sid = mzt_json_str(mzt_json_get(msg, "telemetry_session_id"), NULL);
    if ((sid == NULL || sid[0] == '\0') && sub != NULL) {
        sid = mzt_json_str(mzt_json_get(sub, "telemetry_session_id"), NULL);
    }
    if ((sid == NULL || sid[0] == '\0') && sub != NULL) {
        sid = mzt_json_str(mzt_json_get(sub, "session_id"), NULL);
    }
    if ((sid == NULL || sid[0] == '\0') && !is_hello) {
        sid = mzt_json_str(mzt_json_get(msg, "session_id"), NULL);
    }

    const mzt_json *j_en = mzt_json_get(msg, "debug_telemetry");
    if (j_en == NULL && sub != NULL) j_en = mzt_json_get(sub, "debug_telemetry");
    if (j_en == NULL && sub != NULL) j_en = mzt_json_get(sub, "enabled");
    if (j_en == NULL && !is_hello) j_en = mzt_json_get(msg, "enabled");

    if (sid != NULL && sid[0] != '\0') {
        char safe_sid[96];
        telemetry_sanitize_id(sid, safe_sid, sizeof(safe_sid));
        if (safe_sid[0] != '\0' && strcmp(c->st.telemetry_session_id, safe_sid) != 0) {
            telemetry_close_fd(c);
            copy_str(c->st.telemetry_session_id, sizeof(c->st.telemetry_session_id), safe_sid);
            c->telemetry_path[0] = '\0';
        }
    }
    if (j_en != NULL && j_en->type == MZT_JSON_BOOL) {
        bool en = mzt_json_bool(j_en, false);
        c->telemetry_runtime_enabled = en;
        bool want = is_hello ? (c->telemetry_cli_enabled || en) : en;
        if (c->st.debug_telemetry_enabled && !want) {
            telemetry_close_fd(c);
        }
        c->st.debug_telemetry_enabled = want;
    } else if (is_hello && c->telemetry_cli_enabled) {
        c->st.debug_telemetry_enabled = true;
    }
}

void mzt_ipc_set_telemetry_state_dir(mzt_ipc *c, const char *state_dir) {
    if (c == NULL || state_dir == NULL || state_dir[0] == '\0') return;
    size_t n = strlen(state_dir);
    while (n > 1U && state_dir[n - 1U] == '/') n--;
    char next_dir[PATH_MAX];
    int w = snprintf(next_dir, sizeof(next_dir), "%.*s/telemetry", (int)n, state_dir);
    if (w <= 0 || (size_t)w >= sizeof(next_dir)) return;
    if (strcmp(c->telemetry_dir, next_dir) != 0) {
        telemetry_close_fd(c);
        copy_str(c->telemetry_dir, sizeof(c->telemetry_dir), next_dir);
        c->telemetry_path[0] = '\0';
    }
}

void mzt_ipc_set_debug_telemetry(mzt_ipc *c, bool enabled, const char *state_dir) {
    if (c == NULL) return;
    if (state_dir != NULL && state_dir[0] != '\0') {
        mzt_ipc_set_telemetry_state_dir(c, state_dir);
    }
    c->telemetry_cli_enabled = enabled;
    bool want = enabled || c->telemetry_runtime_enabled;
    if (c->st.debug_telemetry_enabled && !want) {
        telemetry_close_fd(c);
    }
    c->st.debug_telemetry_enabled = want;
}

const char *mzt_ipc_telemetry_path(const mzt_ipc *c) {
    return (c != NULL && c->telemetry_path[0] != '\0') ? c->telemetry_path : "";
}

uint64_t mzt_ipc_telemetry_dropped(const mzt_ipc *c) {
    return c != NULL ? c->telemetry_dropped : 0ULL;
}

void mzt_ipc_telemetry_flush(mzt_ipc *c) {
    telemetry_flush_nonblock(c);
}

void mzt_ipc_telemetry_sync_skip(mzt_ipc *c, const char *key, const char *reason) {
    if (c == NULL || !c->st.debug_telemetry_enabled) return;
    char qk[544], qr[128], extra[768];
    if (mzt_json_quote(key != NULL ? key : "", qk, sizeof(qk)) == 0U ||
        mzt_json_quote(reason != NULL ? reason : "unknown", qr, sizeof(qr)) == 0U) {
        c->telemetry_dropped++;
        return;
    }
    snprintf(extra, sizeof(extra), "\"key\":%s,\"reason\":%s", qk, qr);
    telemetry_emit_fields(c, "umber.ipc.sync_skip", extra);
}

void mzt_ipc_telemetry_pending_timeout(mzt_ipc *c, const char *key, int64_t pending_ms, int tier) {
    if (c == NULL || !c->st.debug_telemetry_enabled) return;
    char qk[544], extra[768];
    if (mzt_json_quote(key != NULL ? key : "", qk, sizeof(qk)) == 0U) {
        c->telemetry_dropped++;
        return;
    }
    snprintf(extra, sizeof(extra), "\"key\":%s,\"pending_ms\":%lld,\"tier\":%d",
             qk, (long long)pending_ms, tier);
    telemetry_emit_fields(c, "umber.art.pending_timeout", extra);
}

void mzt_ipc_telemetry_fallback_change(mzt_ipc *c, const char *key, const char *from_kind,
                                       const char *to_kind, int row, const char *surface) {
    if (c == NULL || !c->st.debug_telemetry_enabled) return;
    char qk[544], qf[64], qt[64], qs[64], extra[896];
    if (mzt_json_quote(key != NULL ? key : "", qk, sizeof(qk)) == 0U ||
        mzt_json_quote(from_kind != NULL ? from_kind : "none", qf, sizeof(qf)) == 0U ||
        mzt_json_quote(to_kind != NULL ? to_kind : "none", qt, sizeof(qt)) == 0U ||
        mzt_json_quote(surface != NULL ? surface : "main", qs, sizeof(qs)) == 0U) {
        c->telemetry_dropped++;
        return;
    }
    snprintf(extra, sizeof(extra), "\"key\":%s,\"from\":%s,\"to\":%s,\"row\":%d,\"surface\":%s",
             qk, qf, qt, row, qs);
    telemetry_emit_fields(c, "umber.ui.fallback_change", extra);
}

/* Walk back from limit so a multi-byte UTF-8 sequence is never split. */
static size_t utf8_safe_prefix_len(const char *s, size_t limit) {
    if (s == NULL || limit == 0U) return 0U;
    size_t n = limit;
    while (n > 0U && (((unsigned char)s[n] & 0xC0U) == 0x80U)) {
        --n;
    }
    return n;
}

bool mzt_comment_assign(char **dst, bool *out_truncated, const char *src, size_t src_len) {
    if (dst == NULL) return false;
    free(*dst);
    *dst = NULL;
    if (out_truncated != NULL) *out_truncated = false;
    if (src == NULL || src_len == 0U) return true;

    bool truncated = false;
    size_t effective_len = src_len;
    const char *nul = (const char *)memchr(src, '\0', src_len);
    if (nul != NULL) {
        effective_len = (size_t)(nul - src);
        truncated = true;
    }
    size_t copy_len = effective_len;
    if (copy_len > MZT_COMMENT_MAX_BYTES) {
        copy_len = utf8_safe_prefix_len(src, MZT_COMMENT_MAX_BYTES);
        truncated = true;
    }
    if (copy_len == 0U) {
        if (out_truncated != NULL) *out_truncated = truncated;
        return true;
    }
    char *buf = (char *)malloc(copy_len + 1U);
    if (buf == NULL) {
        if (out_truncated != NULL) *out_truncated = true;
        return false;
    }
    memcpy(buf, src, copy_len);
    buf[copy_len] = '\0';
    *dst = buf;
    if (out_truncated != NULL) *out_truncated = truncated;
    return true;
}

static void mzt_comment_assign_json(char **dst, bool *out_truncated, const mzt_json *node) {
    if (node == NULL || node->type != MZT_JSON_STRING) {
        (void)mzt_comment_assign(dst, out_truncated, NULL, 0U);
        return;
    }
    (void)mzt_comment_assign(dst, out_truncated, mzt_json_str(node, ""), mzt_json_len(node));
}

static void mzt_comment_assign_tag_array(char **dst, bool *out_truncated, const mzt_json *arr) {
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        (void)mzt_comment_assign(dst, out_truncated, NULL, 0U);
        return;
    }
    size_t alen = mzt_json_len(arr);
    if (alen == 1U) {
        mzt_comment_assign_json(dst, out_truncated, mzt_json_at(arr, 0U));
        return;
    }
    size_t total = 0U;
    size_t non_empty = 0U;
    bool overflow = false;
    for (size_t j = 0U; j < alen; ++j) {
        const mzt_json *el = mzt_json_at(arr, j);
        size_t elen = mzt_json_len(el);
        if (el == NULL || el->type != MZT_JSON_STRING || elen == 0U) continue;
        size_t sep = non_empty > 0U ? 2U : 0U;
        if (total > MZT_COMMENT_MAX_BYTES || elen > MZT_COMMENT_MAX_BYTES - total ||
            sep > MZT_COMMENT_MAX_BYTES - total - elen) {
            overflow = true;
        }
        if (elen <= SIZE_MAX - total - sep) total += sep + elen;
        non_empty++;
    }
    if (non_empty == 0U) {
        (void)mzt_comment_assign(dst, out_truncated, NULL, 0U);
        return;
    }
    size_t alloc_cap = overflow ? (MZT_COMMENT_MAX_BYTES + 1U) : (total + 1U);
    char *joined = (char *)malloc(alloc_cap);
    if (joined == NULL) {
        (void)mzt_comment_assign(dst, out_truncated, NULL, 0U);
        if (out_truncated != NULL) *out_truncated = true;
        return;
    }
    size_t pos = 0U;
    size_t wrote = 0U;
    bool trunc = overflow;
    for (size_t j = 0U; j < alen && pos < alloc_cap - 1U; ++j) {
        const mzt_json *el = mzt_json_at(arr, j);
        if (el == NULL || el->type != MZT_JSON_STRING) continue;
        const char *vs = mzt_json_str(el, "");
        size_t elen = mzt_json_len(el);
        if (elen == 0U) continue;
        if (wrote > 0U) {
            if (pos + 2U > alloc_cap - 1U) { trunc = true; break; }
            joined[pos++] = ',';
            joined[pos++] = ' ';
        }
        size_t avail = (alloc_cap - 1U) - pos;
        if (elen > avail) {
            size_t safe = utf8_safe_prefix_len(vs, avail);
            if (safe > 0U) memcpy(joined + pos, vs, safe);
            pos += safe;
            trunc = true;
            break;
        }
        memcpy(joined + pos, vs, elen);
        pos += elen;
        wrote++;
    }
    joined[pos] = '\0';
    (void)mzt_comment_assign(dst, out_truncated, joined, pos);
    if (trunc && out_truncated != NULL) *out_truncated = true;
    free(joined);
}

static void ipc_secure_zero(void *ptr, size_t len) {
    if (ptr == NULL || len == 0U) return;
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len-- > 0U) {
        *p++ = 0U;
    }
}

static void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {
    }
}

bool mzt_ipc_resolve_socket_paths(const char *explicit_socket, const mzt_paths *paths,
                                  char *out_path, size_t out_cap) {
    if (out_path == NULL || out_cap == 0U) return false;
    out_path[0] = '\0';
    if (explicit_socket != NULL && explicit_socket[0] != '\0') {
        copy_str(out_path, out_cap, explicit_socket);
        return true;
    }
    if (paths != NULL && paths->runtime_socket[0] != '\0') {
        copy_str(out_path, out_cap, paths->runtime_socket);
        return true;
    }
    mzt_paths resolved;
    if (!mzt_paths_resolve(NULL, &resolved)) return false;
    copy_str(out_path, out_cap, resolved.runtime_socket);
    return out_path[0] != '\0';
}

bool mzt_ipc_resolve_socket(const char *explicit_socket, const char *explicit_state_root,
                            char *out_path, size_t out_cap) {
    if (out_path == NULL || out_cap == 0U) return false;
    out_path[0] = '\0';
    if (explicit_socket != NULL && explicit_socket[0] != '\0') {
        copy_str(out_path, out_cap, explicit_socket);
        return true;
    }
    mzt_paths_cli cli;
    memset(&cli, 0, sizeof(cli));
    cli.state_root = explicit_state_root;
    mzt_paths resolved;
    if (!mzt_paths_resolve(&cli, &resolved)) return false;
    copy_str(out_path, out_cap, resolved.runtime_socket);
    return out_path[0] != '\0';
}

typedef enum runtime_probe_status {
    PROBE_DOWN = 0,
    PROBE_STARTING,
    PROBE_READY,
} runtime_probe_status;

static mzt_library_upgrade read_upgrade(const mzt_json *reply) {
    const mzt_json *from = mzt_json_get(reply, "upgrade");
    mzt_library_upgrade seen = {0};
    copy_str(seen.state, sizeof(seen.state), mzt_json_str(mzt_json_get(from, "state"), ""));
    copy_str(seen.phase, sizeof(seen.phase), mzt_json_str(mzt_json_get(from, "phase"), ""));
    copy_str(seen.reason, sizeof(seen.reason), mzt_json_str(mzt_json_get(from, "reason"), ""));
    copy_str(seen.detail, sizeof(seen.detail), mzt_json_str(mzt_json_get(from, "detail"), ""));
    seen.done = mzt_json_num(mzt_json_get(from, "done"), 0);
    seen.total = mzt_json_num(mzt_json_get(from, "total"), 0);
    seen.older_library = mzt_json_bool(mzt_json_get(from, "older_library"), false);
    return seen;
}

/* One question on a connection of its own. */
static runtime_probe_status probe_runtime(const char *sock_path, int timeout_ms, const char *command,
                                          mzt_library_upgrade *upgrade) {
    if (sock_path == NULL || sock_path[0] == '\0') return PROBE_DOWN;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) return PROBE_DOWN;
    copy_str(addr.sun_path, sizeof(addr.sun_path), sock_path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return PROBE_DOWN;

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    int cr = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (cr != 0 && errno != EINPROGRESS) {
        close(fd);
        return PROBE_DOWN;
    }
    if (cr != 0) {
        struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
        if (poll(&pfd, 1, timeout_ms) <= 0) {
            close(fd);
            return PROBE_DOWN;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            close(fd);
            return PROBE_DOWN;
        }
    }

    char req[96];
    size_t sent = 0U;
    size_t rlen = (size_t)snprintf(req, sizeof(req), "{\"command\":\"%s\",\"args\":{}}\n", command);
    double deadline = ipc_now_ms() + (double)timeout_ms;
    while (sent < rlen) {
        ssize_t n = send(fd, req + sent, rlen - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int rem = (int)(deadline - ipc_now_ms());
            if (rem <= 0) {
                close(fd);
                return PROBE_DOWN;
            }
            struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
            if (poll(&pfd, 1, rem) <= 0) {
                close(fd);
                return PROBE_DOWN;
            }
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            close(fd);
            return PROBE_DOWN;
        }
    }

    char buf[8192];
    size_t got = 0U;
    for (;;) {
        char *nl = (char *)memchr(buf, '\n', got);
        if (nl != NULL) {
            size_t line_len = (size_t)(nl - buf);
            close(fd);
            mzt_json *doc = mzt_json_parse(buf, line_len);
            if (doc == NULL) return PROBE_DOWN;
            bool ok = mzt_json_bool(mzt_json_get(doc, "ok"), false);
            bool complete = mzt_json_bool(mzt_json_get(doc, "startup_complete"), false);
            *upgrade = read_upgrade(doc);
            mzt_json_free(doc);
            if (ok && complete) return PROBE_READY;
            if (ok) return PROBE_STARTING;
            return PROBE_DOWN;
        }
        if (got >= sizeof(buf) - 1U) {
            close(fd);
            return PROBE_DOWN;
        }
        int rem = (int)(deadline - ipc_now_ms());
        if (rem <= 0) {
            close(fd);
            return PROBE_DOWN;
        }
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        if (poll(&pfd, 1, rem) <= 0) {
            close(fd);
            return PROBE_DOWN;
        }
        ssize_t n = read(fd, buf + got, sizeof(buf) - 1U - got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n == 0) {
            close(fd);
            return PROBE_DOWN;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            continue;
        } else {
            close(fd);
            return PROBE_DOWN;
        }
    }
}

static bool spawn_runtime(const char *bin_path, const mzt_paths_cli *cli, bool no_upgrade,
                          pid_t *out_pid, char *err, size_t err_cap) {
    char *argv[20];
    int argc = 0;
    argv[argc++] = (char *)bin_path;
    argv[argc++] = "--desktop-child";
    if (no_upgrade) argv[argc++] = "--no-upgrade";
    if (cli != NULL) {
        if (cli->state_root != NULL && cli->state_root[0] != '\0') {
            argv[argc++] = "--state-root";
            argv[argc++] = (char *)cli->state_root;
        }
        if (cli->data_dir != NULL && cli->data_dir[0] != '\0') {
            argv[argc++] = "--data-dir";
            argv[argc++] = (char *)cli->data_dir;
        }
        if (cli->state_dir != NULL && cli->state_dir[0] != '\0') {
            argv[argc++] = "--state-dir";
            argv[argc++] = (char *)cli->state_dir;
        }
        if (cli->cache_dir != NULL && cli->cache_dir[0] != '\0') {
            argv[argc++] = "--cache-dir";
            argv[argc++] = (char *)cli->cache_dir;
        }
        if (cli->config_dir != NULL && cli->config_dir[0] != '\0') {
            argv[argc++] = "--config-dir";
            argv[argc++] = (char *)cli->config_dir;
        }
        if (cli->dev_state) {
            argv[argc++] = "--dev-state";
        }
    }
    argv[argc] = NULL;

    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        snprintf(err, err_cap, "fork() failed while starting muzaiten-runtime: %s", strerror(errno));
        return false;
    }
    if (pid == 0) {
        (void)signal(SIGTERM, SIG_DFL);
        (void)setsid();
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 || getppid() != parent) _exit(127);
        int null_fd = open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
            (void)dup2(null_fd, STDIN_FILENO);
            (void)dup2(null_fd, STDOUT_FILENO);
            /* A measurement tells why nothing opened. */
            if (!no_upgrade) (void)dup2(null_fd, STDERR_FILENO);
            if (null_fd > STDERR_FILENO) close(null_fd);
        }
        execv(bin_path, argv);
        _exit(127);
    }

    *out_pid = pid;
    return true;
}

/* The runtime handles one SIGTERM and one SIGINT and restores the default action
 * of each. A handler which is gone means that it is draining, and a repeated
 * signal would kill it before its stores are closed. */
typedef struct {
    bool term, interrupt;
} stop_handlers;

static stop_handlers child_handlers(const mzt_ipc *c) {
    char path[64], line[256];
    snprintf(path, sizeof(path), "/proc/%ld/exe", (long)c->spawned_runtime_pid);
    struct stat exe;
    /* A child which has not reached the runtime binary has no handlers yet. */
    if (!c->child_ready && (stat(path, &exe) != 0 || exe.st_dev != c->runtime_exe.st_dev ||
                            exe.st_ino != c->runtime_exe.st_ino)) return (stop_handlers){0};
    snprintf(path, sizeof(path), "/proc/%ld/status", (long)c->spawned_runtime_pid);
    FILE *f = fopen(path, "re");
    if (f == NULL) return (stop_handlers){0};
    unsigned long long caught = 0ULL;
    while (fgets(line, sizeof(line), f) != NULL) {
        if (sscanf(line, "SigCgt: %llx", &caught) == 1) break;
    }
    fclose(f);
    return (stop_handlers){(caught & (1ULL << (SIGTERM - 1))) != 0ULL, (caught & (1ULL << (SIGINT - 1))) != 0ULL};
}

static bool reap_runtime(mzt_ipc *c, bool terminate) {
    const pid_t pid = c->spawned_runtime_pid;
    if (pid <= 0) return true;
    /* Keep the desktop lease through profile release. Allow the runtime its
     * eight-second shutdown watchdog even after a failed handshake. */
    double start = ipc_now_ms();
    bool signaled = false, unstarted = false, clean = false;
    for (;;) {
        int status;
        pid_t rc = waitpid(pid, &status, WNOHANG);
        if (rc == pid) {
            clean = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ||
                    (unstarted && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
            break;
        }
        if (rc < 0 && errno != EINTR) break;
        if (rc < 0) continue;
        double elapsed = ipc_now_ms() - start;
        if (!signaled && (terminate || elapsed > 500)) {
            const stop_handlers has = child_handlers(c);
            /* Before its handlers exist the runtime has not opened a store. */
            unstarted = !has.term && !has.interrupt && !c->child_ready;
            if (has.term || unstarted) {
                (void)kill(pid, SIGTERM);
                signaled = true;
            }
        }
        /* The store owner controls its shutdown watchdog. A slow commit
         * must never be forcibly interrupted by a desktop timeout. */
        if (elapsed > 9500) break;
        sleep_ms(8);
    }
    c->spawned_runtime_pid = 0;
    c->child_ready = false;
    return clean;
}

/* Only the UI thread may spawn or reap the child. Linux delivers the parent
 * death signal when the thread which called fork exits. */
static void *wait_for_runtime(void *arg) {
    mzt_ipc *c = arg;
    for (int left = c->start_delay_ms; left > 0 && !atomic_load(&c->cancel_start); left -= 50)
        sleep_ms(50);
    double deadline = ipc_now_ms() + 10000;
    while (!atomic_load(&c->cancel_start)) {
        mzt_library_upgrade upgrade = {0};
        runtime_probe_status status = probe_runtime(c->runtime_socket, 250, "runtime-info", &upgrade);
        if (status == PROBE_STARTING && upgrade.state[0]) {
            pthread_mutex_lock(&c->upgrade_mutex);
            bool changed = memcmp(&c->upgrade_seen, &upgrade, sizeof(upgrade)) != 0;
            c->upgrade_seen = upgrade;
            pthread_mutex_unlock(&c->upgrade_mutex);
            if (changed) atomic_store(&c->upgrade_changed, true);
            /* The time limit is for the start of the player, not for a large library. */
            if (c->interactive_start || !strcmp(upgrade.state, "running")) deadline = ipc_now_ms() + 10000;
        }
        if (status == PROBE_READY) {
            c->available = true;
            break;
        }
        /* An interactive desktop can still be closed during lengthy store
         * recovery. Keep waiting while its owner is alive or answering. */
        siginfo_t info = {0};
        if (status == PROBE_DOWN && c->spawned_runtime_pid > 0 && waitid(P_PID, (id_t)c->spawned_runtime_pid, &info,
                                            WNOHANG | WEXITED | WNOWAIT) == 0 && info.si_pid != 0) {
            c->start_failed = true;
            break;
        }
        bool slow = ipc_now_ms() >= deadline;
        const bool gone = status == PROBE_DOWN && c->spawned_runtime_pid <= 0 && !c->watching;
        if (slow && (!c->interactive_start || gone)) break;
        sleep_ms(slow || c->watching || upgrade.state[0] ? 100 : 8);
    }
    atomic_store(&c->start_done, true);
    return NULL;
}

static void prepare_wait(mzt_ipc *c, bool watching) {
    c->watching = watching;
    c->available = c->start_failed = false;
    atomic_init(&c->cancel_start, false);
    atomic_init(&c->start_done, false);
    c->upgrade_seen = (mzt_library_upgrade){0};
    atomic_init(&c->upgrade_changed, false);
}

static bool send_json_line(mzt_ipc *c, const char *line, req_kind kind, int req_offset, int req_limit);

static void set_upgrade(mzt_ipc *c, const mzt_library_upgrade *upgrade) {
    c->st.upgrade = *upgrade;
    if (upgrade->state[0] && !strcmp(upgrade->state, c->upgrade_dismissed.state) &&
        !strcmp(upgrade->reason, c->upgrade_dismissed.reason)) {
        c->st.upgrade = (mzt_library_upgrade){0};
        if (c->st.conn == MZT_CONN_CONNECTED)
            (void)send_json_line(c, "{\"command\":\"library-notice-dismiss\",\"args\":{}}", REQ_ACK, 0, 0);
    }
    c->st.state_version++;
}

static void cancel_wait(mzt_ipc *c) {
    if (!c->starting) return;
    atomic_store(&c->cancel_start, true);
    pthread_join(c->starter, NULL);
    c->starting = c->watching = false;
}

bool mzt_ipc_open_older_library(mzt_ipc *c) {
    mzt_library_upgrade answer = {0};
    if (probe_runtime(c->runtime_socket, 1000, "library-open-older", &answer) == PROBE_DOWN) return false;
    set_upgrade(c, &(mzt_library_upgrade){0});
    return true;
}

void mzt_ipc_set_runtime(mzt_ipc *c, const mzt_paths *paths, const mzt_paths_cli *cli,
                         const char *socket_path, bool may_start, bool no_upgrade) {
    c->no_upgrade = no_upgrade;
    c->paths = paths;
    c->paths_cli = cli;
    c->may_start = may_start;
    copy_str(c->runtime_socket, sizeof(c->runtime_socket), socket_path);
}

bool mzt_ipc_start_runtime(mzt_ipc *c, const mzt_paths *paths, const mzt_paths_cli *cli, bool async) {
    if (!paths->runtime_socket[0]) return false;
    char bin_path[PATH_MAX], err[256] = "could not locate muzaiten-runtime executable";
    if (!mzt_paths_find_runtime_binary(bin_path, sizeof(bin_path)) || stat(bin_path, &c->runtime_exe) != 0 ||
        !spawn_runtime(bin_path, cli, c->no_upgrade, &c->spawned_runtime_pid, err, sizeof(err))) {
        fprintf(stderr, "muzaiten-umber: auto-spawn warning: %s\n", err);
        return false;
    }
    c->paths = paths;
    copy_str(c->runtime_socket, sizeof(c->runtime_socket), paths->runtime_socket);
    c->interactive_start = async;
    c->child_ready = false;
    prepare_wait(c, false);
    c->start_delay_ms = 0;
    c->st.conn = MZT_CONN_CONNECTING;
    c->st.last_error[0] = 0;
    if (async) {
        c->starting = pthread_create(&c->starter, NULL, wait_for_runtime, c) == 0;
        if (!c->starting) c->st.conn = MZT_CONN_ERROR;
        return c->starting;
    }
    wait_for_runtime(c);
    if (!c->available) fprintf(stderr, "muzaiten-umber: auto-spawn warning: runtime %s\n",
                               c->start_failed ? "exited before startup" : "timed out");
    return c->available;
}

bool mzt_ipc_owns_runtime(const mzt_ipc *c) {
    if (c == NULL || c->st.conn == MZT_CONN_DEMO) return false;
    return c->spawned_runtime_pid > 0;
}

bool mzt_ipc_handshake_ready(const mzt_ipc_state *st) {
    return st->conn == MZT_CONN_CONNECTED && st->hello_done && st->subscribed &&
           st->initial_status_done && st->initial_queue_done;
}

bool mzt_ipc_handshake_expired(mzt_ipc *c) {
    double now = ipc_now_ms();
    if (c->handshake_deadline_ms == 0) {
        if (c->handshake_wait_ms == 0) c->handshake_wait_ms = 3000;
        c->handshake_deadline_ms = now + c->handshake_wait_ms;
    }
    return now >= c->handshake_deadline_ms;
}

mzt_link_state mzt_ipc_link(const mzt_ipc *c) {
    return c->link;
}

/* Reconnect from the starter thread. Repeated short links back off. */
static void watch_runtime(mzt_ipc *c) {
    c->st.conn = c->link == MZT_LINK_RECONNECTING ? MZT_CONN_CONNECTING : MZT_CONN_DISCONNECTED;
    c->interactive_start = true;
    prepare_wait(c, true);
    c->start_delay_ms = c->watch_delay_ms;
    c->watch_delay_ms = c->watch_delay_ms < 125 ? 250 : c->watch_delay_ms > 2500 ? 5000 : c->watch_delay_ms * 2;
    c->starting = pthread_create(&c->starter, NULL, wait_for_runtime, c) == 0;
}

static void schedule_restart(mzt_ipc *c, double at_ms) {
    c->link = MZT_LINK_RESTARTING;
    c->restart_at_ms = at_ms;
    c->st.conn = MZT_CONN_CONNECTING;
}

/* A clean exit or a termination request is deliberate. Only a crash restarts
 * by itself, and only a few times. */
static void child_exited(mzt_ipc *c, int status, double now) {
    enum { MAX_RESTARTS = 3 };
    int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    c->child_ready = false;
    if (sig == SIGTERM || sig == SIGINT || (WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        c->link = MZT_LINK_STOPPED;
    } else if (sig != 0 && c->may_start && c->restarts < MAX_RESTARTS) {
        schedule_restart(c, now + (double)(1000U << c->restarts++));
    } else {
        c->link = MZT_LINK_FAILED;
    }
}

static void disconnect_cleanup(mzt_ipc *c, mzt_conn_state state);

/* A player that prepares its library answers nothing else. Follow it from the
 * starter thread and connect when it is ready. */
static void follow_upgrade(mzt_ipc *c, const mzt_json *msg) {
    const mzt_library_upgrade upgrade = read_upgrade(msg);
    disconnect_cleanup(c, MZT_CONN_CONNECTING);
    prepare_wait(c, false);
    set_upgrade(c, &upgrade);
    c->interactive_start = true;
    c->start_delay_ms = 100;
    c->starting = pthread_create(&c->starter, NULL, wait_for_runtime, c) == 0;
    if (!c->starting) c->st.conn = MZT_CONN_ERROR;
}

mzt_link_state mzt_ipc_tend_link(mzt_ipc *c) {
    if (c->st.conn == MZT_CONN_DEMO || c->shutting_down || c->starting) return c->link;
    double now = ipc_now_ms();
    const bool launching = c->may_start && c->linked_since_ms == 0;
    if (launching && c->fd >= 0 && !mzt_ipc_handshake_ready(&c->st) && mzt_ipc_handshake_expired(c)) {
        /* A busy runtime answers late, so each attempt waits longer than the last. */
        if (c->handshake_wait_ms < 24000) c->handshake_wait_ms *= 2;
        disconnect_cleanup(c, MZT_CONN_DISCONNECTED);
    }
    if (c->fd >= 0) {
        if (!mzt_ipc_handshake_ready(&c->st)) return c->link;
        if (c->link != MZT_LINK_UP || c->linked_since_ms <= 0.0) {
            c->linked_since_ms = now;
            c->handshake_wait_ms = 0;
            c->revive_wanted = false;
        }
        c->link = MZT_LINK_UP;
        c->child_ready = c->spawned_runtime_pid > 0;
        return c->link;
    }
    if (c->link == MZT_LINK_UP) {
        double healthy = now - c->linked_since_ms;
        if (healthy > 60000.0) c->restarts = 0;
        if (healthy > 10000.0) c->watch_delay_ms = 0;
        c->link = c->spawned_runtime_pid > 0 ? MZT_LINK_RECONNECTING : MZT_LINK_DETACHED;
    }
    /* A socket alone does not establish a standalone attachment. */
    if (launching && c->spawned_runtime_pid <= 0 &&
        (c->link == MZT_LINK_DETACHED || c->link == MZT_LINK_RECONNECTING)) {
        schedule_restart(c, now);
    }
    int status;
    if (c->spawned_runtime_pid > 0 && waitpid(c->spawned_runtime_pid, &status, WNOHANG) == c->spawned_runtime_pid) {
        c->spawned_runtime_pid = 0;
        child_exited(c, status, now);
    }
    if (c->spawned_runtime_pid <= 0 && c->revive_wanted) {
        c->revive_wanted = false;
        c->restarts = 0;
        schedule_restart(c, now);
    }
    if (c->spawned_runtime_pid > 0) {
        c->link = MZT_LINK_RECONNECTING;
    } else if (c->link == MZT_LINK_RECONNECTING) {
        c->link = MZT_LINK_DETACHED;
    } else if (c->link == MZT_LINK_RESTARTING) {
        if (now < c->restart_at_ms) return c->link;
        /* Another desktop or a service may have started one meanwhile. */
        if (mzt_ipc_connect(c, c->runtime_socket)) {
            c->restart_at_ms = now + 250;
            return c->link;
        }
        if (mzt_ipc_start_runtime(c, c->paths, c->paths_cli, true)) {
            return c->link;
        }
        c->link = MZT_LINK_FAILED;
    }
    watch_runtime(c);
    return c->link;
}

void mzt_ipc_revive_runtime(mzt_ipc *c) {
    if (c->st.conn == MZT_CONN_DEMO || c->shutting_down || !c->may_start) return;
    if (c->spawned_runtime_pid > 0) {
        /* A draining child may not have closed its socket yet. */
        const stop_handlers has = child_handlers(c);
        c->revive_wanted = c->link != MZT_LINK_UP || !has.term || !has.interrupt;
        return;
    }
    if (c->fd >= 0) {
        /* The runtime being attached may still turn out to be leaving. */
        c->revive_wanted = c->link != MZT_LINK_UP;
        return;
    }
    if (c->starting && !c->watching) return; /* Another player prepares its library. */
    cancel_wait(c);
    c->restarts = 0;
    schedule_restart(c, 0.0);
}

int mzt_ipc_fd(const mzt_ipc *c) {
    return c != NULL ? c->fd : -1;
}

bool mzt_ipc_shutdown_runtime(mzt_ipc *c, int timeout_ms) {
    if (c == NULL || c->st.conn == MZT_CONN_DEMO) return false;
    if (timeout_ms <= 0) timeout_ms = 3000;
    cancel_wait(c);

    c->shutting_down = true;
    c->shutdown_reply_done = false;
    c->shutdown_reply_clean = false;
    bool sent = false;
    if (c->fd >= 0) {
        sent = send_json_line(c, "{\"command\":\"runtime-shutdown\",\"args\":{\"wait\":true}}",
                              REQ_RUNTIME_SHUTDOWN, 0, 0);
    }
    double deadline = ipc_now_ms() + (double)timeout_ms;
    while (sent && c->fd >= 0 && !c->shutdown_reply_done) {
        double rem = deadline - ipc_now_ms();
        if (rem <= 0.0) break;
        int step = rem > 25.0 ? 25 : (int)rem;
        if (step < 1) step = 1;
        mzt_ipc_poll(c, step);
    }
    bool finished = c->shutdown_reply_done || (sent && c->fd < 0);
    bool exited = reap_runtime(c, !finished);
    /* Without a link the exit status alone tells whether the stores closed. */
    return exited && (c->shutdown_reply_clean || !sent);
}

static bool push_pending_full(mzt_ipc *c, uint64_t req_id, req_kind kind, int offset, int limit,
                              int64_t aux_id, const char *aux_key, const char *aux_str,
                              const char *cmd_name) {
    if (c->pending_count >= c->pending_cap) {
        size_t ncap = c->pending_cap == 0U ? 64U : c->pending_cap * 2U;
        pending_req *np = (pending_req *)realloc(c->pending, ncap * sizeof(*np));
        if (np == NULL) return false;
        c->pending = np;
        c->pending_cap = ncap;
    }
    pending_req *pr = &c->pending[c->pending_count++];
    memset(pr, 0, sizeof(*pr));
    pr->req_id = req_id;
    pr->kind = kind;
    pr->req_offset = offset;
    pr->req_limit = limit;
    pr->aux_id = aux_id;
    copy_str(pr->aux_key, sizeof(pr->aux_key), aux_key);
    copy_str(pr->aux_str, sizeof(pr->aux_str), aux_str);
    copy_str(pr->cmd_name, sizeof(pr->cmd_name), cmd_name);
    pr->sent_ms = ipc_now_ms();
    if (kind == REQ_PLAYBACK_RESUME_APPLY) {
        c->last_resume_write = req_id;
        c->st.resume_saving = true;
    }
    if (kind == REQ_ARTWORK_CACHE_MUTATE && aux_id > 0) {
        c->last_budget_write = req_id;
        c->st.artwork_budget_saving = true;
    }
    if (kind == REQ_RANKING_CONFIG_SET) c->last_ranking_write = req_id;
    return true;
}

void mzt_ipc_push_notice(mzt_ipc *c, const char *source, const char *message,
                         const char *code, bool is_error, bool is_warning, int timeout_ms) {
    if (c == NULL || message == NULL || message[0] == '\0') return;
    const char *src = (source != NULL && source[0] != '\0') ? source : "runtime";
    if (is_error) {
        if (code != NULL && code[0] != '\0') {
            fprintf(stderr, "muzaiten-umber: error [%s]: %s (%s)\n", src, message, code);
        } else {
            fprintf(stderr, "muzaiten-umber: error [%s]: %s\n", src, message);
        }
        fflush(stderr);
    } else if (c->verbose) {
        ipc_vlog(c, "notice [%s] (%s): %s", src, is_warning ? "warning" : "info", message);
    }
    mzt_ipc_state *s = &c->st;
    copy_str(s->notice_text, sizeof(s->notice_text), message);
    copy_str(s->notice_code, sizeof(s->notice_code), code != NULL ? code : "");
    s->notice_is_error = is_error;
    s->notice_is_warning = !is_error && is_warning;
    if (timeout_ms > 0) {
        s->notice_timeout_ms = timeout_ms;
    } else {
        s->notice_timeout_ms = is_error ? 7000 : (is_warning ? 5500 : 4000);
    }
    s->notice_seq++;
    s->state_version++;
}

static bool take_pending_by_id(mzt_ipc *c, uint64_t req_id, pending_req *out) {
    if (c->pending_count == 0U) return false;
    size_t match = c->pending_count;
    if (req_id != 0ULL) {
        for (size_t i = 0U; i < c->pending_count; ++i) {
            if (c->pending[i].req_id == req_id) {
                match = i;
                break;
            }
        }
        if (match == c->pending_count) return false;
    } else {
        /* Fallback for v1 servers that omit request_id: prefer oldest req_id==0, else oldest (index 0). */
        match = 0U;
        for (size_t i = 0U; i < c->pending_count; ++i) {
            if (c->pending[i].req_id == 0ULL) {
                match = i;
                break;
            }
        }
    }
    /* Selection, playlist and backlog requests require an explicit v2 reply ID. */
    const req_kind kind = c->pending[match].kind;
    if (!req_id && (c->pending[match].backlog_ids || kind == REQ_PLAYLIST_ALBUMS ||
                    kind == REQ_SEARCH_APPEND || kind == REQ_SEARCH_PLAY ||
                    kind == REQ_SEARCH_JUMP || kind == REQ_SEARCH_V2)) return false;
    *out = c->pending[match];
    if (match + 1U < c->pending_count) {
        memmove(&c->pending[match], &c->pending[match + 1U],
                (c->pending_count - match - 1U) * sizeof(c->pending[0]));
    }
    c->pending_count--;
    return true;
}

bool mzt_ipc_has_active_track(const mzt_ipc_state *s) {
    return s != NULL && (s->conn == MZT_CONN_CONNECTED || s->conn == MZT_CONN_DEMO) &&
           s->current_path[0] != '\0' &&
           (s->is_playing || strcasecmp(s->playback_state, "Paused") == 0);
}

static void reset_track_details(mzt_track_details *d) {
    mzt_tag_kv *tags = d->tags;
    size_t cap = d->tag_cap;
    free(d->comment);
    memset(d, 0, sizeof(*d));
    d->tags = tags;
    d->tag_cap = cap;
    d->file_rating = -1;
    d->effective_rating = -1;
}

static void clear_active_details(mzt_ipc *c) {
    c->active_detail_serial = 0;
    reset_track_details(&c->st.active_details);
}

void mzt_ipc_clear_properties_details(mzt_ipc *c) {
    if (c == NULL) return;
    c->properties_detail_serial = 0;
    reset_track_details(&c->st.properties_details);
}

static void clear_detail_owners(mzt_ipc *c) {
    clear_active_details(c);
    mzt_ipc_clear_properties_details(c);
}

static void scrobbler_switch_error(mzt_ipc *c, const char *message) {
    copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), message);
    c->st.scrobbler_notice_is_error = true;
    mzt_ipc_push_notice(c, "scrobblers", message, NULL, true, false, 7000);
}

static void backlog_notice(mzt_ipc *c, const char *message, bool error) {
    mzt_ipc_state *s = &c->st;
    copy_str(s->backlog_notice, sizeof(s->backlog_notice), message);
    s->backlog_notice_is_error = error;
    s->backlog_notice_until_ms = ipc_now_ms() + 7000;
    copy_str(s->scrobbler_notice, sizeof(s->scrobbler_notice), message);
    s->scrobbler_notice_is_error = error;
    mzt_ipc_push_notice(c, "scrobblers", message, NULL, error, false, 7000);
}

static void backlog_cleared(mzt_ipc *c, int64_t count) {
    char message[96];
    snprintf(message, sizeof(message), "Cleared %lld pending scrobble%s.", (long long)count, count == 1 ? "" : "s");
    backlog_notice(c, message, false);
}

static void free_backlog_requests(mzt_ipc *c) {
    for (size_t i = 0; i < c->pending_count; ++i) {
        free(c->pending[i].backlog_ids);
        c->pending[i].backlog_ids = NULL;
    }
    c->st.backlog_pending = 0;
}

static void clear_playlists_list_stage(mzt_ipc *c);
static void clear_playlist_tracks_stage(mzt_ipc *c);
static bool send_playlists_list_page(mzt_ipc *c, int offset, int limit, uint64_t serial);
static bool send_playlist_tracks_page_kind(mzt_ipc *c, req_kind kind, int64_t id,
                                           const char *core_id, int offset, int limit,
                                           uint64_t serial);
static bool send_playlist_tracks_page(mzt_ipc *c, int64_t id, const char *core_id,
                                      int offset, int limit, uint64_t serial);
static void clear_visible_playlist_tracks(mzt_ipc *c);
static bool playlist_identity_matches(int64_t a_id, const char *a_core,
                                      int64_t b_id, const char *b_core);
static void clear_pl_stage(mzt_pl_stage *st);
static void clear_hist_prefetch(mzt_ipc *c);
static void ipc_set_store_generation(mzt_ipc *c, const char *gen);
static bool send_history_read(mzt_ipc *c, const char *line, req_kind kind, int offset, int limit,
                              int64_t serial, mzt_read_state *state);

static uint64_t parse_u64_key(const char *s) {
    if (s == NULL || s[0] == '\0') return 0ULL;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (end == s || *end != '\0') return 0ULL;
    return (uint64_t)v;
}

static void interrupt_pending_actions(mzt_ipc *c) {
    clear_playlists_list_stage(c);
    clear_playlist_tracks_stage(c);
    if (c->st.album_write_pending) {
        c->st.album_write_pending = false;
        mzt_ipc_push_notice(c, "playlists", "Connection lost. Check the playlist before trying again.",
                            NULL, true, false, 7000);
    }
    if (c->st.backlog_pending) {
        free_backlog_requests(c);
        backlog_notice(c, "Connection lost. Check the backlog after reconnecting.", true);
    }
    if (c->st.scrobbler_toggles_pending) {
        c->st.scrobbler_toggles_pending = 0;
        scrobbler_switch_error(c, "Connection lost. Check scrobbler settings after reconnecting.");
    }
    if (c->st.scrobble_threshold_pending) {
        c->st.scrobble_threshold_pending = false;
        scrobbler_switch_error(c, "Connection lost. Check scrobble threshold settings after reconnecting.");
    }
    if (c->st.ext_settings.loading || c->st.ext_settings.saving) {
        bool was_saving = c->st.ext_settings.saving;
        c->st.ext_settings.loading = false;
        c->st.ext_settings.saving = false;
        ++c->ext_settings_seq;
        if (was_saving) {
            c->st.ext_settings.from_write = true;
            c->st.ext_settings.has_error = true;
            c->st.ext_settings.unsupported = false;
            copy_str(c->st.ext_settings.error, sizeof(c->st.ext_settings.error),
                     "Connection lost. Check extension preferences after reconnecting.");
            c->st.ext_settings.serial++;
        }
    }
    if (!c->st.scrobbler_removal_pending) return;
    c->st.scrobbler_removal_pending = false;
    mzt_ipc_push_notice(c, "scrobbler-remove", "Connection lost. Check whether the scrobbler was removed.",
                        NULL, true, false, 7000);
}

static void clear_reader_queue(mzt_ipc *c);
static void portable_transfer_free(portable_transfer *transfer);
static bool is_reader_req(req_kind kind);

static void scrub_tx_secret(mzt_ipc *c) {
    if (c == NULL) return;
    if (c->tx_has_secret && c->tx_buf != NULL && c->tx_cap > 0U) {
        ipc_secure_zero(c->tx_buf, c->tx_cap);
    }
    c->tx_has_secret = false;
}

static void clear_pending_requests(mzt_ipc *c) {
    if (c == NULL) return;
    for (size_t i = 0U; i < c->pending_count; ++i) {
        free(c->pending[i].backlog_ids);
        c->pending[i].backlog_ids = NULL;
    }
    c->pending_count = 0U;
    c->art_inflight = 0;
    c->art_current_inflight = 0;
    c->queue_slice_inflight = false;
}

static void disconnect_cleanup(mzt_ipc *c, mzt_conn_state state) {
    if (c == NULL) return;
    c->st.conn = state;
    c->st.is_playing = false;
    c->st.queue_generated_start_index = -1;
    c->st.queue_generated_start_known = false;
    c->st.queue_autoplay_run[0] = '\0';
    c->st.scan_pending_fill_count = 0;
    c->st.scan_fill_paused = false;
    c->st.scan_settling = false;
    clear_detail_owners(c);
    interrupt_pending_actions(c);
    c->st.older = (mzt_older_library){0};
    if (c->portable != NULL) {
        portable_transfer_free(c->portable);
        c->portable = NULL;
    }
    c->st.portable_pending = false;
    clear_reader_queue(c);
    clear_pending_requests(c);
    files_fetches_drop(c);
    scrub_tx_secret(c);
    c->tx_len = 0U;
    c->tx_off = 0U;
    c->rx_len = 0U;
    c->st.lib_artists_loading = false;
    c->st.lib_albums_loading = false;
    c->st.lib_tracks_loading = false;
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
}

static bool flush_tx(mzt_ipc *c) {
    if (c->fd < 0) return false;
    while (c->tx_off < c->tx_len) {
        ssize_t n = send(c->fd, c->tx_buf + c->tx_off, c->tx_len - c->tx_off, MSG_NOSIGNAL);
        if (n > 0) {
            c->tx_off += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            snprintf(c->st.last_error, sizeof(c->st.last_error), "IPC write error: %s", strerror(errno));
            disconnect_cleanup(c, MZT_CONN_ERROR);
            return false;
        }
    }
    if (c->tx_off == c->tx_len) {
        scrub_tx_secret(c);
        c->tx_off = 0U;
        c->tx_len = 0U;
    } else if (c->tx_off > 4096U) {
        size_t rem = c->tx_len - c->tx_off;
        memmove(c->tx_buf, c->tx_buf + c->tx_off, rem);
        if (c->tx_has_secret && c->tx_cap > rem) {
            ipc_secure_zero(c->tx_buf + rem, c->tx_cap - rem);
        }
        c->tx_len = rem;
        c->tx_off = 0U;
    }
    return true;
}

static bool send_library_queue_page(mzt_ipc *c, int offset);
static void apply_library_queue_page(mzt_ipc *c, const pending_req *pr, const mzt_json *msg);

static bool is_reader_req(req_kind kind) {
    switch (kind) {
    case REQ_LIB_ARTISTS:
    case REQ_LIB_ALBUMS:
    case REQ_LIB_TRACKS:
    case REQ_LIB_QUEUE_TRACKS:
    case REQ_ACTIVE_TRACK_DETAILS:
    case REQ_PROPERTIES_DETAILS:
    case REQ_PLAYLISTS_LIST:
    case REQ_PLAYLIST_TRACKS:
    case REQ_PLAYLIST_PREFETCH:
    case REQ_SNAPSHOT_TRACKS:
    case REQ_PLAYLIST_MUTATE:
    case REQ_FILES_LIST:
    case REQ_FILES_FOLDER:
    case REQ_HISTORY_LIST:
    case REQ_HISTORY_PREFETCH:
    case REQ_HISTORY_STATS:
    case REQ_SCROBBLERS_STATUS:
    case REQ_QUEUE_DIFF:
    case REQ_TRACK_FLAGS_GET:
        return true;
    default:
        return false;
    }
}

static void clear_library_queue(mzt_ipc *c) {
    c->library_queue.placement[0] = '\0';
    free(c->library_queue.query_prefix);
    c->library_queue.query_prefix = NULL;
    for (size_t i = 0; i < c->library_queue.count; ++i) {
        free((void *)c->library_queue.paths[i]);
    }
    free(c->library_queue.paths);
    c->library_queue.paths = NULL;
    c->library_queue.count = 0U;
    c->library_queue.cap = 0U;
}

static void clear_reader_queue(mzt_ipc *c) {
    clear_library_queue(c);
    if (c->reader_q != NULL && c->reader_q_cap > 0U) {
        for (size_t i = 0U; i < c->reader_q_count; ++i) {
            size_t idx = (c->reader_q_head + i) % c->reader_q_cap;
            free(c->reader_q[idx].line);
            c->reader_q[idx].line = NULL;
        }
    }
    c->reader_q_head = 0U;
    c->reader_q_count = 0U;
    c->reader_inflight = false;
}

static bool ensure_reader_queue_cap(mzt_ipc *c) {
    if (c->reader_q_count < c->reader_q_cap) return true;
    size_t ncap = c->reader_q_cap == 0U ? 32U : c->reader_q_cap * 2U;
    queued_reader_req *nq = (queued_reader_req *)calloc(ncap, sizeof(*nq));
    if (nq == NULL) return false;
    for (size_t i = 0U; i < c->reader_q_count; ++i) {
        size_t old_idx = (c->reader_q_head + i) % c->reader_q_cap;
        nq[i] = c->reader_q[old_idx];
    }
    free(c->reader_q);
    c->reader_q = nq;
    c->reader_q_head = 0U;
    c->reader_q_cap = ncap;
    return true;
}

static mzt_read_scope read_scope(req_kind kind) {
    switch (kind) {
    case REQ_LIB_ARTISTS: return MZT_READ_SCOPE_ARTISTS;
    case REQ_LIB_ALBUMS: return MZT_READ_SCOPE_ALBUMS;
    case REQ_LIB_TRACKS: return MZT_READ_SCOPE_TRACKS;
    case REQ_SEARCH:
    case REQ_SEARCH_V2: return MZT_READ_SCOPE_SEARCH;
    case REQ_FILES_ROOTS: return MZT_READ_SCOPE_FILES_ROOTS;
    case REQ_FILES_LIST: return MZT_READ_SCOPE_FILES;
    case REQ_PLAYLISTS_LIST: return MZT_READ_SCOPE_PLAYLISTS;
    case REQ_PLAYLIST_TRACKS: return MZT_READ_SCOPE_PLAYLIST_TRACKS;
    case REQ_HISTORY_LIST: return MZT_READ_SCOPE_HISTORY;
    case REQ_HISTORY_STATS: return MZT_READ_SCOPE_HISTORY_STATS;
    case REQ_SCROBBLERS_STATUS: return MZT_READ_SCOPE_SCROBBLERS;
    default: return MZT_READ_SCOPE_NONE;
    }
}

static bool is_same_base_read(const mzt_ipc *c, mzt_read_scope scope, const char *line) {
    return c->read_base[scope] != NULL && strcmp(c->read_base[scope], line) == 0;
}

static bool send_json_line_now(mzt_ipc *c, const char *line, req_kind kind, int req_offset,
                               int req_limit, int64_t aux_id, const char *aux_key,
                               const char *aux_str) {
    if (c->fd < 0 || line == NULL) return false;
    uint64_t req_id = c->next_request_id++;
    if (req_id == 0ULL) req_id = c->next_request_id++;

    const char *open_brace = line;
    while (*open_brace == ' ' || *open_brace == '\t') open_brace++;
    bool inject_id = (*open_brace == '{');
    char rid_seg[48];
    size_t rid_len = 0U;
    if (inject_id) {
        const char *after = open_brace + 1;
        while (*after == ' ' || *after == '\t') after++;
        int n = snprintf(rid_seg, sizeof(rid_seg),
                         (*after == '}') ? "\"request_id\":%llu" : "\"request_id\":%llu,",
                         (unsigned long long)req_id);
        if (n <= 0 || (size_t)n >= sizeof(rid_seg)) return false;
        rid_len = (size_t)n;
    }

    size_t len = strlen(line);
    size_t need = c->tx_len + len + rid_len + 1U;
    if (need > c->tx_cap) {
        size_t ncap = c->tx_cap == 0U ? 4096U : c->tx_cap * 2U;
        while (ncap < need) ncap *= 2U;
        if (c->tx_has_secret && c->tx_buf != NULL) {
            char *nb = (char *)malloc(ncap);
            if (nb == NULL) return false;
            if (c->tx_len > 0U) memcpy(nb, c->tx_buf, c->tx_len);
            ipc_secure_zero(c->tx_buf, c->tx_cap);
            free(c->tx_buf);
            c->tx_buf = nb;
            c->tx_cap = ncap;
        } else {
            char *nb = (char *)realloc(c->tx_buf, ncap);
            if (nb == NULL) return false;
            c->tx_buf = nb;
            c->tx_cap = ncap;
        }
    }
    char cmd_name[48];
    extract_cmd_name(line, cmd_name, sizeof(cmd_name));
    if (!push_pending_full(c, req_id, kind, req_offset, req_limit, aux_id, aux_key, aux_str, cmd_name)) {
        return false;
    }
    if (c->verbose && kind != REQ_ACK) {
        ipc_vlog(c, "send req=%llu cmd=%s", (unsigned long long)req_id,
                 cmd_name[0] != '\0' ? cmd_name : "unknown");
    }
    if (inject_id) {
        size_t prefix_len = (size_t)((open_brace + 1) - line);
        memcpy(c->tx_buf + c->tx_len, line, prefix_len);
        c->tx_len += prefix_len;
        memcpy(c->tx_buf + c->tx_len, rid_seg, rid_len);
        c->tx_len += rid_len;
        memcpy(c->tx_buf + c->tx_len, open_brace + 1, len - prefix_len);
        c->tx_len += (len - prefix_len);
    } else {
        memcpy(c->tx_buf + c->tx_len, line, len);
        c->tx_len += len;
    }
    c->tx_buf[c->tx_len++] = '\n';
    mzt_read_scope scope = read_scope(kind);
    if (scope != MZT_READ_SCOPE_NONE) {
        queued_reader_req *retry = &c->read_retry[scope];
        char *saved_line = strdup(line);
        if (req_offset == 0 && !is_same_base_read(c, scope, line)) {
            char *base = strdup(line);
            free(c->read_base[scope]);
            c->read_base[scope] = base;
            c->st.read_failures[scope] = (mzt_read_failure){0};
        }
        free(retry->line);
        *retry = (queued_reader_req){.line = saved_line, .kind = kind, .req_offset = req_offset,
                                     .req_limit = req_limit, .aux_id = aux_id};
        copy_str(retry->aux_key, sizeof(retry->aux_key), aux_key);
        copy_str(retry->aux_str, sizeof(retry->aux_str), aux_str);
        c->read_request_id[scope] = req_id;
    }
    return flush_tx(c);
}

static void pump_reader_queue(mzt_ipc *c) {
    if (c->fd < 0 || c->reader_q_count == 0U) return;
    if (c->st.multiplexed_requests) {
        while (c->fd >= 0 && c->reader_q_count > 0U) {
            queued_reader_req item = c->reader_q[c->reader_q_head];
            c->reader_q[c->reader_q_head].line = NULL;
            c->reader_q_head = (c->reader_q_head + 1U) % c->reader_q_cap;
            c->reader_q_count--;
            (void)send_json_line_now(c, item.line, item.kind, item.req_offset, item.req_limit,
                                     item.aux_id, item.aux_key, item.aux_str);
            free(item.line);
        }
        c->reader_inflight = false;
        return;
    }
    if (c->reader_inflight) return;
    queued_reader_req item = c->reader_q[c->reader_q_head];
    c->reader_q[c->reader_q_head].line = NULL;
    c->reader_q_head = (c->reader_q_head + 1U) % c->reader_q_cap;
    c->reader_q_count--;
    c->reader_inflight = true;
    if (!send_json_line_now(c, item.line, item.kind, item.req_offset, item.req_limit,
                            item.aux_id, item.aux_key, item.aux_str)) {
        c->reader_inflight = false;
    }
    free(item.line);
}

static bool send_json_line_full(mzt_ipc *c, const char *line, req_kind kind, int req_offset,
                                int req_limit, int64_t aux_id, const char *aux_key,
                                const char *aux_str) {
    if (c->fd < 0) return false;
    if (!c->st.multiplexed_requests && is_reader_req(kind)) {
        if (c->reader_inflight) {
            if (!ensure_reader_queue_cap(c)) return false;
            size_t len = strlen(line);
            char *dup = (char *)malloc(len + 1U);
            if (dup == NULL) return false;
            memcpy(dup, line, len + 1U);
            size_t idx = (c->reader_q_head + c->reader_q_count) % c->reader_q_cap;
            queued_reader_req *qr = &c->reader_q[idx];
            memset(qr, 0, sizeof(*qr));
            qr->line = dup;
            qr->kind = kind;
            qr->req_offset = req_offset;
            qr->req_limit = req_limit;
            qr->aux_id = aux_id;
            copy_str(qr->aux_key, sizeof(qr->aux_key), aux_key);
            copy_str(qr->aux_str, sizeof(qr->aux_str), aux_str);
            c->reader_q_count++;
            return true;
        }
        c->reader_inflight = true;
        if (!send_json_line_now(c, line, kind, req_offset, req_limit, aux_id, aux_key, aux_str)) {
            c->reader_inflight = false;
            return false;
        }
        return true;
    }
    return send_json_line_now(c, line, kind, req_offset, req_limit, aux_id, aux_key, aux_str);
}

static bool send_json_line(mzt_ipc *c, const char *line, req_kind kind, int req_offset, int req_limit) {
    return send_json_line_full(c, line, kind, req_offset, req_limit, 0, NULL, NULL);
}

bool mzt_ipc_retry_read(mzt_ipc *c, mzt_read_scope scope) {
    if (c == NULL || scope <= MZT_READ_SCOPE_NONE || scope >= MZT_READ_SCOPE_COUNT) return false;
    if (scope == MZT_READ_SCOPE_FILES && c->files != NULL && c->files->shown) return files_shown_retry(c);
    queued_reader_req retry = c->read_retry[scope];
    if (retry.line == NULL) return false;
    if (scope == MZT_READ_SCOPE_SCROBBLERS) return mzt_ipc_fetch_scrobblers(c);
    if (scope == MZT_READ_SCOPE_PLAYLISTS) return mzt_ipc_fetch_playlists(c);
    if (scope == MZT_READ_SCOPE_PLAYLIST_TRACKS) {
        if (c->pl_tracks.req_id <= 0 && c->pl_tracks.req_core_id[0] == '\0') return false;
        return mzt_ipc_fetch_playlist_tracks(c, c->pl_tracks.req_id, c->pl_tracks.req_core_id, 0, 0);
    }
    if (scope == MZT_READ_SCOPE_FILES) {
        if (c->st.files_read != MZT_READ_ERROR || retry.aux_id != c->files_list_serial) return false;
        return mzt_ipc_fetch_files_page(c, c->files_system ? "system" : "library", c->st.files_directory,
                                        c->files_restart ? 0 : retry.req_offset, retry.req_limit,
                                        c->st.files_show_unsupported);
    }
    if (scope == MZT_READ_SCOPE_HISTORY) {
        if (c->st.history_read != MZT_READ_ERROR || retry.aux_id != c->history_list_serial) return false;
        int64_t next_serial = ++c->history_list_serial;
        c->read_retry[scope].aux_id = next_serial;
        return send_history_read(c, retry.line, REQ_HISTORY_LIST, retry.req_offset, retry.req_limit,
                                 next_serial, &c->st.history_read);
    }
    return send_json_line_full(c, retry.line, retry.kind, retry.req_offset, retry.req_limit,
                               retry.aux_id, retry.aux_key, retry.aux_str);
}

static void send_ack_if_needed(mzt_ipc *c, uint64_t wm) {
    if (c->fd < 0 || !c->st.subscribed || c->shutting_down || wm <= c->st.acked_watermark) return;
    c->st.acked_watermark = wm;
    char buf[160];
    snprintf(buf, sizeof(buf), "{\"command\":\"ack\",\"args\":{\"revision\":%llu}}",
             (unsigned long long)wm);
    send_json_line(c, buf, REQ_ACK, 0, 0);
}

static int hex_nibble(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static bool parse_ext_media_uri(const char *path, char *out_ext_id, size_t ext_cap,
                                char *out_item_id, size_t item_cap) {
    if (out_ext_id != NULL && ext_cap > 0U) out_ext_id[0] = '\0';
    if (out_item_id != NULL && item_cap > 0U) out_item_id[0] = '\0';
    if (path == NULL || strncmp(path, "muzaiten-ext:", 13U) != 0) return false;
    const char *p = path + 13U;
    const char *slash = strchr(p, '/');
    if (slash == NULL || slash == p || slash[1] == '\0') return false;
    size_t elen = (size_t)(slash - p);
    if (out_ext_id != NULL && ext_cap > 0U) {
        if (elen >= ext_cap) elen = ext_cap - 1U;
        memcpy(out_ext_id, p, elen);
        out_ext_id[elen] = '\0';
    }
    if (out_item_id != NULL && item_cap > 0U) {
        size_t pos = 0U;
        for (const char *q = slash + 1; *q != '\0' && pos + 1U < item_cap; ++q) {
            if (*q == '%' && q[1] != '\0' && q[2] != '\0') {
                int hi = hex_nibble(q[1]);
                int lo = hex_nibble(q[2]);
                if (hi >= 0 && lo >= 0) {
                    out_item_id[pos++] = (char)((hi << 4) | lo);
                    q += 2;
                    continue;
                }
            }
            out_item_id[pos++] = *q;
        }
        out_item_id[pos] = '\0';
    }
    return true;
}

static bool conn_id_matches(const char *row_conn_id, const char *target_conn_id) {
    const char *rc = (row_conn_id != NULL) ? row_conn_id : "";
    const char *tc = (target_conn_id != NULL) ? target_conn_id : "";
    return strcmp(rc, tc) == 0;
}

static bool ext_route_conn_matches(const char *route_conn_id, const char *target_conn_id) {
    const char *rc = (route_conn_id != NULL) ? route_conn_id : "";
    const char *tc = (target_conn_id != NULL) ? target_conn_id : "";
    if (tc[0] == '\0') return true; /* Public track rating may appear on any signed-in or public browsing route */
    return strcmp(rc, tc) == 0;
}

static bool same_rate_target(const char *path_a, const char *conn_a,
                             const char *path_b, const char *conn_b) {
    const char *pa = path_a != NULL ? path_a : "";
    const char *pb = path_b != NULL ? path_b : "";
    const char *ca = conn_a != NULL ? conn_a : "";
    const char *cb = conn_b != NULL ? conn_b : "";
    return strcmp(pa, pb) == 0 && strcmp(ca, cb) == 0;
}

static bool find_pending_rate_baseline(const mzt_ipc *c, const char *path,
                                       const char *conn_id, int *out_prev) {
    if (c == NULL) return false;
    for (size_t i = 0U; i < c->pending_count; ++i) {
        const pending_req *p = &c->pending[i];
        if (p->kind == REQ_RATE && same_rate_target(p->aux_key, p->aux_str, path, conn_id)) {
            if (out_prev != NULL) *out_prev = (int)p->aux_id;
            return true;
        }
    }
    return false;
}

static bool has_pending_rate_for_target(const mzt_ipc *c, const char *path, const char *conn_id) {
    return find_pending_rate_baseline(c, path, conn_id, NULL);
}

static void update_pending_rate_baselines(mzt_ipc *c, const char *path, const char *conn_id, int confirmed_val) {
    if (c == NULL) return;
    for (size_t i = 0U; i < c->pending_count; ++i) {
        pending_req *p = &c->pending[i];
        if (p->kind == REQ_RATE && same_rate_target(p->aux_key, p->aux_str, path, conn_id)) {
            p->aux_id = (int64_t)confirmed_val;
        }
    }
}

static bool track_matches_rating_target(const mzt_track *tr, const char *match_path,
                                        const char *ext_id, const char *item_id,
                                        const char *conn_id) {
    if (tr == NULL) return false;
    if (!conn_id_matches(tr->ext_connection_id, conn_id)) return false;
    if (match_path != NULL && match_path[0] != '\0' && tr->path[0] != '\0' &&
        strcmp(tr->path, match_path) == 0) {
        return true;
    }
    if (item_id != NULL && item_id[0] != '\0' && tr->path[0] != '\0') {
        char pe[96], pi[256];
        if (parse_ext_media_uri(tr->path, pe, sizeof(pe), pi, sizeof(pi))) {
            if ((ext_id == NULL || ext_id[0] == '\0' || strcmp(pe, ext_id) == 0) &&
                strcmp(pi, item_id) == 0) {
                return true;
            }
        }
    }
    return false;
}

static void apply_track_rating_everywhere(mzt_ipc_state *s, const char *path,
                                          const char *ext_id, const char *item_id,
                                          const char *conn_id, int rating0to100) {
    if (s == NULL) return;
    int eff = (rating0to100 >= 0 && rating0to100 <= 100) ? rating0to100 : -1;
    bool has_user = (eff >= 0);

    const char *match_path = (path != NULL && path[0] != '\0') ? path : s->current_path;
    char parsed_ext[96];
    char parsed_item[256];
    parsed_ext[0] = '\0';
    parsed_item[0] = '\0';
    if ((ext_id == NULL || ext_id[0] == '\0' || item_id == NULL || item_id[0] == '\0') &&
        match_path != NULL && match_path[0] != '\0') {
        if (parse_ext_media_uri(match_path, parsed_ext, sizeof(parsed_ext),
                                parsed_item, sizeof(parsed_item))) {
            if (ext_id == NULL || ext_id[0] == '\0') ext_id = parsed_ext;
            if (item_id == NULL || item_id[0] == '\0') item_id = parsed_item;
        }
    }

    if (conn_id_matches(s->current_ext_connection_id, conn_id)) {
        if (path == NULL || path[0] == '\0' ||
            (s->current_path[0] != '\0' && match_path != NULL && strcmp(s->current_path, match_path) == 0)) {
            s->current_rating = eff;
        } else if (item_id != NULL && item_id[0] != '\0' && s->current_path[0] != '\0') {
            char ce[96], ci[256];
            if (parse_ext_media_uri(s->current_path, ce, sizeof(ce), ci, sizeof(ci)) &&
                (ext_id == NULL || ext_id[0] == '\0' || strcmp(ce, ext_id) == 0) &&
                strcmp(ci, item_id) == 0) {
                s->current_rating = eff;
            }
        }
    }

    for (size_t i = 0U; i < s->queue_count; ++i) {
        if (track_matches_rating_target(&s->queue_items[i], match_path, ext_id, item_id, conn_id)) {
            s->queue_items[i].effective_rating = eff;
            s->queue_items[i].has_user_rating = has_user;
        }
    }
    for (size_t i = 0U; i < s->lib_track_count; ++i) {
        if (track_matches_rating_target(&s->lib_tracks[i], match_path, ext_id, item_id, conn_id)) {
            s->lib_tracks[i].effective_rating = eff;
            s->lib_tracks[i].has_user_rating = has_user;
        }
    }
    for (size_t i = 0U; i < s->playlist_track_count; ++i) {
        if (track_matches_rating_target(&s->playlist_tracks[i].track, match_path, ext_id, item_id, conn_id)) {
            s->playlist_tracks[i].track.effective_rating = eff;
            s->playlist_tracks[i].track.has_user_rating = has_user;
        }
    }
    for (size_t i = 0U; i < s->snapshot_track_count; ++i) {
        if (track_matches_rating_target(&s->snapshot_tracks[i], match_path, ext_id, item_id, conn_id)) {
            s->snapshot_tracks[i].effective_rating = eff;
            s->snapshot_tracks[i].has_user_rating = has_user;
        }
    }
    for (size_t i = 0U; i < s->search_count; ++i) {
        if (track_matches_rating_target(&s->search_items[i], match_path, ext_id, item_id, conn_id)) {
            s->search_items[i].effective_rating = eff;
            s->search_items[i].has_user_rating = has_user;
        }
    }
    for (size_t i = 0U; i < s->search_hit_count; ++i) {
        if (track_matches_rating_target(&s->search_hits[i].track, match_path, ext_id, item_id, conn_id)) {
            s->search_hits[i].track.effective_rating = eff;
            s->search_hits[i].track.has_user_rating = has_user;
        }
    }
    for (size_t i = 0U; i < s->files_entry_count; ++i) {
        mzt_file_entry *entry = &s->files_entries[i];
        if (entry->is_audio && conn_id_matches("", conn_id) && !strcmp(entry->full_path, match_path)) {
            entry->rating = eff;
            ++s->files_revision;
        }
    }
    for (size_t i = 0U; i < s->history_count; ++i) {
        if (track_matches_rating_target(&s->history_rows[i].track, match_path, ext_id, item_id, conn_id)) {
            s->history_rows[i].track.effective_rating = eff;
            s->history_rows[i].track.has_user_rating = has_user;
        }
    }
    if (s->properties_details.loaded &&
        conn_id_matches(s->properties_details.track.ext_connection_id, conn_id) &&
        ((match_path != NULL && match_path[0] != '\0' && strcmp(s->properties_details.path, match_path) == 0) ||
         track_matches_rating_target(&s->properties_details.track, match_path, ext_id, item_id, conn_id))) {
        s->properties_details.effective_rating = eff;
        s->properties_details.has_user_rating = has_user;
        s->properties_details.track.effective_rating = eff;
        s->properties_details.track.has_user_rating = has_user;
    }
    if (item_id != NULL && item_id[0] != '\0' &&
        ext_route_conn_matches(s->ext_connection_id, conn_id) &&
        (ext_id == NULL || ext_id[0] == '\0' || s->ext_active_id[0] == '\0' ||
         strcmp(s->ext_active_id, ext_id) == 0)) {
        for (size_t i = 0U; i < s->ext_item_count; ++i) {
            mzt_ext_item *it = &s->ext_items[i];
            if ((it->delivering_key[0] != '\0' && strcmp(it->delivering_key, item_id) == 0) ||
                (it->key[0] != '\0' && strcmp(it->key, item_id) == 0)) {
                it->rating = eff;
            }
        }
        if (s->ext_has_detail_root) {
            mzt_ext_item *rt = &s->ext_detail_root;
            if ((rt->delivering_key[0] != '\0' && strcmp(rt->delivering_key, item_id) == 0) ||
                (rt->key[0] != '\0' && strcmp(rt->key, item_id) == 0)) {
                rt->rating = eff;
            }
        }
    }
    s->state_version++;
}

static int lookup_cached_track_rating(const mzt_ipc_state *s, const char *path, const char *conn_id) {
    if (s == NULL) return -1;
    const char *match_path = (path != NULL && path[0] != '\0') ? path : s->current_path;
    if (conn_id_matches(s->current_ext_connection_id, conn_id) &&
        (path == NULL || path[0] == '\0' ||
         (s->current_path[0] != '\0' && match_path != NULL && strcmp(s->current_path, match_path) == 0))) {
        return s->current_rating;
    }
    if (s->properties_details.loaded &&
        same_rate_target(match_path, conn_id, s->properties_details.path,
                         s->properties_details.track.ext_connection_id)) {
        return s->properties_details.effective_rating;
    }
    char pe[96], pi[256];
    const char *ext_id = NULL;
    const char *item_id = NULL;
    if (match_path != NULL && parse_ext_media_uri(match_path, pe, sizeof(pe), pi, sizeof(pi))) {
        ext_id = pe;
        item_id = pi;
    }
    for (size_t i = 0U; i < s->queue_count; ++i) {
        if (track_matches_rating_target(&s->queue_items[i], match_path, ext_id, item_id, conn_id)) {
            return s->queue_items[i].effective_rating;
        }
    }
    for (size_t i = 0U; i < s->lib_track_count; ++i) {
        if (track_matches_rating_target(&s->lib_tracks[i], match_path, ext_id, item_id, conn_id)) {
            return s->lib_tracks[i].effective_rating;
        }
    }
    for (size_t i = 0U; i < s->playlist_track_count; ++i) {
        if (track_matches_rating_target(&s->playlist_tracks[i].track, match_path, ext_id, item_id, conn_id)) {
            return s->playlist_tracks[i].track.effective_rating;
        }
    }
    for (size_t i = 0U; i < s->search_hit_count; ++i) {
        if (track_matches_rating_target(&s->search_hits[i].track, match_path, ext_id, item_id, conn_id)) {
            return s->search_hits[i].track.effective_rating;
        }
    }
    for (size_t i = 0U; i < s->history_count; ++i) {
        if (track_matches_rating_target(&s->history_rows[i].track, match_path, ext_id, item_id, conn_id)) {
            return s->history_rows[i].track.effective_rating;
        }
    }
    if (item_id != NULL && item_id[0] != '\0' &&
        ext_route_conn_matches(s->ext_connection_id, conn_id) &&
        (ext_id == NULL || ext_id[0] == '\0' || s->ext_active_id[0] == '\0' ||
         strcmp(s->ext_active_id, ext_id) == 0)) {
        for (size_t i = 0U; i < s->ext_item_count; ++i) {
            const mzt_ext_item *it = &s->ext_items[i];
            if ((it->delivering_key[0] != '\0' && strcmp(it->delivering_key, item_id) == 0) ||
                (it->key[0] != '\0' && strcmp(it->key, item_id) == 0)) {
                return it->rating;
            }
        }
        if (s->ext_has_detail_root) {
            const mzt_ext_item *rt = &s->ext_detail_root;
            if ((rt->delivering_key[0] != '\0' && strcmp(rt->delivering_key, item_id) == 0) ||
                (rt->key[0] != '\0' && strcmp(rt->key, item_id) == 0)) {
                return rt->rating;
            }
        }
    }
    return -1;
}

static int parse_optional_rating(const mzt_json *obj, const char *key) {
    const mzt_json *v = mzt_json_get(obj, key);
    if (v == NULL || v->type != MZT_JSON_NUMBER) return -1;
    return (int)llround(v->u.num);
}

static bool read_navigation_text(const mzt_json *obj, const char *name, char *out, size_t cap) {
    const char *value = mzt_json_str(mzt_json_get(obj, name), "");
    size_t len = strlen(value);
    if (len == 0U || len >= cap || len != mzt_json_len(mzt_json_get(obj, name))) return false;
    memcpy(out, value, len + 1U);
    return true;
}

static bool parse_navigation_session(const mzt_json *obj, mzt_extension_session *out) {
    out->connection_generation = mzt_json_u64(mzt_json_get(obj, "connection_generation"), 0);
    out->process_generation = mzt_json_u64(mzt_json_get(obj, "process_generation"), 0);
    return out->process_generation > 0 &&
           read_navigation_text(obj, "extension_id", out->extension_id, sizeof(out->extension_id)) &&
           ((out->connection_generation == 0 &&
             mzt_json_str(mzt_json_get(obj, "connection_id"), "")[0] == '\0') ||
            (out->connection_generation > 0 &&
             read_navigation_text(obj, "connection_id", out->connection_id, sizeof(out->connection_id))));
}

static void parse_entity_link(const mzt_json *obj, const char *kind, mzt_entity_link *out) {
    if (strcmp(mzt_json_str(mzt_json_get(obj, "type"), ""), "catalogue-detail") != 0 ||
        strcmp(mzt_json_str(mzt_json_get(obj, "kind"), ""), kind) != 0 ||
        !parse_navigation_session(obj, &out->session) || out->session.connection_generation == 0 ||
        !read_navigation_text(obj, "destination", out->destination, sizeof(out->destination)) ||
        !read_navigation_text(obj, "service", out->service, sizeof(out->service)) ||
        !read_navigation_text(obj, "item", out->item, sizeof(out->item)) ||
        !read_navigation_text(obj, "key", out->key, sizeof(out->key))) {
        *out = (mzt_entity_link){0};
        return;
    }
    copy_str(out->kind, sizeof(out->kind), kind);
    copy_str(out->name, sizeof(out->name), mzt_json_str(mzt_json_get(obj, "name"), ""));
}

bool mzt_ipc_local_source(const mzt_json *obj, mzt_local_source *source) {
    mzt_local_source value = {0};
    if (mzt_json_str(mzt_json_get(obj, "path"), "")[0] != '/' ||
        mzt_json_str(mzt_json_get(obj, "extension_id"), "")[0] ||
        mzt_json_str(mzt_json_get(obj, "ext_id"), "")[0] ||
        mzt_json_str(mzt_json_get(obj, "extension_connection_id"), "")[0] ||
        !read_navigation_text(obj, "source_file", value.file, sizeof(value.file)) ||
        !read_navigation_text(obj, "source_version", value.version, sizeof(value.version))) return false;
    if (mzt_json_get(obj, "source_album") || mzt_json_get(obj, "source_track")) {
        if (!read_navigation_text(obj, "source_album", value.album, sizeof(value.album)) ||
            !read_navigation_text(obj, "source_track", value.track, sizeof(value.track))) return false;
    }
    *source = value;
    return true;
}

static void parse_track_navigation(const mzt_json *obj, mzt_track_navigation *out) {
    *out = (mzt_track_navigation){0};
    const char *path = mzt_json_str(mzt_json_get(obj, "path"), "");
    out->local_library = path[0] == '/' && mzt_json_bool(mzt_json_get(obj, "local_library"), false) &&
                         mzt_json_str(mzt_json_get(obj, "extension_id"), "")[0] == '\0' &&
                         mzt_json_str(mzt_json_get(obj, "ext_id"), "")[0] == '\0';
    (void)mzt_ipc_local_source(obj, &out->source);
    const mzt_json *links = mzt_json_get(obj, "entity_links");
    parse_entity_link(mzt_json_get(links, "artist"), "artist", &out->artist);
    const mzt_json *artists = mzt_json_get(links, "artists");
    if (artists != NULL && artists->type == MZT_JSON_ARRAY) {
        size_t na = mzt_json_len(artists);
        for (size_t i = 0U; i < na && out->nav_artist_count < MZT_TRACK_MAX_NAV_ARTISTS; ++i) {
            mzt_entity_link entry = {0};
            parse_entity_link(mzt_json_at(artists, i), "artist", &entry);
            if (entry.key[0] == '\0') continue;
            if (out->artist.key[0] == '\0') out->artist = entry;
            mzt_nav_artist *na_dst = &out->nav_artists[out->nav_artist_count++];
            memset(na_dst, 0, sizeof(*na_dst));
            copy_str(na_dst->name, sizeof(na_dst->name), entry.name);
            copy_str(na_dst->destination, sizeof(na_dst->destination), entry.destination);
            copy_str(na_dst->service, sizeof(na_dst->service), entry.service);
            copy_str(na_dst->item, sizeof(na_dst->item), entry.item);
            copy_str(na_dst->key, sizeof(na_dst->key), entry.key);
        }
    }
    if (out->nav_artist_count == 0 && out->artist.key[0] != '\0') {
        mzt_nav_artist *na_dst = &out->nav_artists[out->nav_artist_count++];
        memset(na_dst, 0, sizeof(*na_dst));
        const char *fallback_name = out->artist.name[0] != '\0'
            ? out->artist.name : mzt_json_str(mzt_json_get(obj, "artist"), "");
        copy_str(na_dst->name, sizeof(na_dst->name), fallback_name);
        copy_str(na_dst->destination, sizeof(na_dst->destination), out->artist.destination);
        copy_str(na_dst->service, sizeof(na_dst->service), out->artist.service);
        copy_str(na_dst->item, sizeof(na_dst->item), out->artist.item);
        copy_str(na_dst->key, sizeof(na_dst->key), out->artist.key);
    }
    parse_entity_link(mzt_json_get(links, "album"), "release", &out->album);
    if (!parse_navigation_session(mzt_json_get(obj, "extension_radio"), &out->radio))
        out->radio = (mzt_extension_session){0};
}

static mzt_art_entry *art_cache_find_mut(mzt_ipc_state *s, const char *req_key);

static void parse_track_obj(const mzt_json *obj, int fallback_idx, mzt_track *out) {
    memset(out, 0, sizeof(*out));
    out->effective_rating = -1;
    if (obj == NULL || obj->type != MZT_JSON_OBJECT) {
        out->index = fallback_idx;
        copy_str(out->title, sizeof(out->title), "Untitled");
        return;
    }
    parse_track_navigation(obj, &out->navigation);
    out->index = (int)mzt_json_i64(mzt_json_get(obj, "index"), fallback_idx);
    out->track_number = (int)mzt_json_i64(mzt_json_get(obj, "track_number"), 0);
    out->disc_number = (int)mzt_json_i64(mzt_json_get(obj, "disc_number"), 0);
    copy_str(out->title, sizeof(out->title), mzt_json_str(mzt_json_get(obj, "title"), "Untitled"));
    copy_str(out->artist, sizeof(out->artist), mzt_json_str(mzt_json_get(obj, "artist"), ""));
    copy_str(out->album, sizeof(out->album), mzt_json_str(mzt_json_get(obj, "album"), ""));
    copy_str(out->album_artist, sizeof(out->album_artist),
             mzt_json_str(mzt_json_get(obj, "album_artist"), out->artist));
    copy_str(out->date, sizeof(out->date), mzt_json_str(mzt_json_get(obj, "date"), ""));
    if (out->date[0] == '\0') {
        copy_str(out->date, sizeof(out->date), mzt_json_str(mzt_json_get(obj, "original_date"), ""));
    }
    copy_str(out->codec, sizeof(out->codec), mzt_json_str(mzt_json_get(obj, "codec"), ""));
    copy_str(out->path, sizeof(out->path), mzt_json_str(mzt_json_get(obj, "path"), ""));
    copy_str(out->parent_dir, sizeof(out->parent_dir), mzt_json_str(mzt_json_get(obj, "parent_dir"), ""));
    copy_str(out->artwork_key, sizeof(out->artwork_key), mzt_json_str(mzt_json_get(obj, "artwork_key"), ""));
    const char *eid = mzt_json_str(mzt_json_get(obj, "extension_id"), NULL);
    if (eid == NULL || eid[0] == '\0') eid = mzt_json_str(mzt_json_get(obj, "ext_id"), "");
    copy_str(out->ext_id, sizeof(out->ext_id), eid);
    if (out->ext_id[0] == '\0' && strncmp(out->path, "muzaiten-ext:", 13U) == 0) {
        (void)ipc_extract_ext_id_from_uri(out->path, out->ext_id, sizeof(out->ext_id));
    }
    copy_str(out->ext_connection_id, sizeof(out->ext_connection_id),
             mzt_json_str(mzt_json_get(obj, "extension_connection_id"), ""));
    const char *ear = mzt_json_str(mzt_json_get(obj, "extension_artwork_ref"), NULL);
    if (ear == NULL || ear[0] == '\0') ear = mzt_json_str(mzt_json_get(obj, "ext_artwork_ref"), "");
    copy_str(out->ext_artwork_ref, sizeof(out->ext_artwork_ref), ear);
    copy_str(out->ext_artwork_sha256, sizeof(out->ext_artwork_sha256),
             mzt_json_str(mzt_json_get(obj, "extension_artwork_sha256"), ""));
    copy_str(out->recording_id, sizeof(out->recording_id),
             mzt_json_str(mzt_json_get(obj, "recording_id"), ""));
    copy_str(out->release_id, sizeof(out->release_id),
             mzt_json_str(mzt_json_get(obj, "release_id"), ""));
    const char *lid = mzt_json_str(mzt_json_get(obj, "listing_id"), NULL);
    if (lid == NULL || lid[0] == '\0') lid = mzt_json_str(mzt_json_get(obj, "extension_listing_id"), "");
    copy_str(out->listing_id, sizeof(out->listing_id), lid);
    copy_str(out->preference, sizeof(out->preference), mzt_json_str(mzt_json_get(obj, "preference"), ""));

    out->duration_sec = mzt_json_num(mzt_json_get(obj, "duration"), 0.0);
    if (out->duration_sec <= 0.0) {
        double ms = mzt_json_num(mzt_json_get(obj, "duration_ms"), 0.0);
        if (ms > 0.0) out->duration_sec = ms / 1000.0;
    }
    out->sample_rate_hz = (int)mzt_json_i64(mzt_json_get(obj, "sample_rate_hz"), 0);
    out->bitrate_kbps = (int)mzt_json_i64(mzt_json_get(obj, "bitrate_kbps"), 0);
    out->bit_depth = (int)mzt_json_i64(mzt_json_get(obj, "bit_depth"), 0);
    out->file_size = mzt_json_i64(mzt_json_get(obj, "file_size"), 0);

    int eff = parse_optional_rating(obj, "effective_rating");
    if (eff < 0) eff = parse_optional_rating(obj, "rating");
    out->effective_rating = eff;
    out->has_user_rating = mzt_json_bool(mzt_json_get(obj, "has_user_rating"), false);
    out->missing = mzt_json_bool(mzt_json_get(obj, "missing"), false);
    out->play_next_ordinal = (int)mzt_json_i64(mzt_json_get(obj, "play_next_ordinal"), 0);
    const mzt_json *issue = mzt_json_get(obj, "route_issue");
    copy_str(out->route_issue_kind, sizeof(out->route_issue_kind),
             mzt_json_str(mzt_json_get(issue, "kind"), ""));
    copy_str(out->route_issue_message, sizeof(out->route_issue_message),
             mzt_json_str(mzt_json_get(issue, "message"), ""));
    out->is_radio_pick = mzt_json_bool(mzt_json_get(obj, "is_radio_pick"), false);
    out->is_generated = mzt_json_bool(mzt_json_get(obj, "is_generated"), false) || out->is_radio_pick;
    out->never_radio = mzt_json_bool(mzt_json_get(obj, "never_radio"), false);
    out->no_learn = mzt_json_bool(mzt_json_get(obj, "no_learn"), false);

    const char *occ = NULL;
    const mzt_json *portable = mzt_json_get(obj, "portable");
    if (portable != NULL) {
        occ = mzt_json_str(mzt_json_get(portable, "occurrence_id"), NULL);
    }
    if (occ == NULL || occ[0] == '\0') {
        occ = mzt_json_str(mzt_json_get(obj, "occurrence_id"), NULL);
    }
    if (occ == NULL || occ[0] == '\0') {
        occ = mzt_json_str(mzt_json_get(obj, "occurrence"), "");
    }
    copy_str(out->occurrence_id, sizeof(out->occurrence_id), occ);
}

static bool json_array_has_str(const mzt_json *arr, const char *needle) {
    if (arr == NULL || arr->type != MZT_JSON_ARRAY || needle == NULL) return false;
    size_t n = mzt_json_len(arr);
    for (size_t i = 0U; i < n; ++i) {
        const char *v = mzt_json_str(mzt_json_at(arr, i), "");
        if (strcmp(v, needle) == 0) return true;
    }
    return false;
}

static void extract_year_4(const char *date_str, char out_year[16]) {
    if (date_str == NULL || date_str[0] == '\0') {
        out_year[0] = '\0';
        return;
    }
    size_t n = strlen(date_str);
    if (n > 4U) n = 4U;
    memcpy(out_year, date_str, n);
    out_year[n] = '\0';
}

static void parse_queue_continuation(mzt_ipc_state *s, const mzt_json *obj) {
    const mzt_json *kind = mzt_json_get(obj, "queue_continuation_kind");
    if (kind != NULL)
        copy_str(s->queue_continuation_kind, sizeof(s->queue_continuation_kind), mzt_json_str(kind, "unknown"));
    s->queue_can_generate = mzt_json_bool(mzt_json_get(obj, "queue_can_generate"), s->queue_can_generate);
    const mzt_json *autoplay_src = mzt_json_get(obj, "queue_autoplay_source");
    if (autoplay_src != NULL)
        copy_str(s->queue_autoplay_source, sizeof(s->queue_autoplay_source), mzt_json_str(autoplay_src, ""));
    const mzt_json *autoplay_src_id = mzt_json_get(obj, "queue_autoplay_source_id");
    if (autoplay_src_id != NULL)
        copy_str(s->queue_autoplay_source_id, sizeof(s->queue_autoplay_source_id), mzt_json_str(autoplay_src_id, ""));
    const mzt_json *autoplay_pref = mzt_json_get(obj, "queue_autoplay_preference");
    if (autoplay_pref != NULL) {
        const char *pref = mzt_json_str(autoplay_pref, "auto");
        copy_str(s->queue_autoplay_preference, sizeof(s->queue_autoplay_preference),
                 (pref != NULL && pref[0] != '\0') ? pref : "auto");
    }
    const mzt_json *autoplay_lbl = mzt_json_get(obj, "queue_autoplay_label");
    if (autoplay_lbl != NULL)
        copy_str(s->queue_autoplay_label, sizeof(s->queue_autoplay_label), mzt_json_str(autoplay_lbl, ""));
    const mzt_json *autoplay_reason = mzt_json_get(obj, "queue_autoplay_reason");
    if (autoplay_reason != NULL)
        copy_str(s->queue_autoplay_reason, sizeof(s->queue_autoplay_reason), mzt_json_str(autoplay_reason, ""));
    const mzt_json *autoplay_sources = mzt_json_get(obj, "queue_autoplay_sources");
    if (autoplay_sources != NULL && autoplay_sources->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(autoplay_sources);
        if (n > 64U) n = 64U;
        if (n > s->queue_autoplay_source_cap) {
            mzt_autoplay_source *grown = (mzt_autoplay_source *)realloc(
                s->queue_autoplay_sources, n * sizeof(*grown));
            if (grown != NULL) {
                s->queue_autoplay_sources = grown;
                s->queue_autoplay_source_cap = n;
            }
        }
        s->queue_autoplay_source_count = 0U;
        for (size_t i = 0U; i < n && s->queue_autoplay_source_count < s->queue_autoplay_source_cap; ++i) {
            const mzt_json *row = mzt_json_at(autoplay_sources, i);
            if (row == NULL || row->type != MZT_JSON_OBJECT) continue;
            mzt_autoplay_source *dst = &s->queue_autoplay_sources[s->queue_autoplay_source_count++];
            memset(dst, 0, sizeof(*dst));
            copy_str(dst->id, sizeof(dst->id), mzt_json_str(mzt_json_get(row, "id"), ""));
            copy_str(dst->label, sizeof(dst->label), mzt_json_str(mzt_json_get(row, "label"), dst->id));
            copy_str(dst->recommendation_label, sizeof(dst->recommendation_label),
                     mzt_json_str(mzt_json_get(row, "recommendation_label"), ""));
            copy_str(dst->reason, sizeof(dst->reason), mzt_json_str(mzt_json_get(row, "reason"), ""));
            dst->available = mzt_json_bool(mzt_json_get(row, "available"), true);
            dst->selected = mzt_json_bool(mzt_json_get(row, "selected"), false);
        }
    }
    const mzt_json *autoplay_run = mzt_json_get(obj, "queue_autoplay_run");
    if (autoplay_run != NULL)
        copy_str(s->queue_autoplay_run, sizeof(s->queue_autoplay_run), mzt_json_str(autoplay_run, ""));
    const mzt_json *gen_start = mzt_json_get(obj, "queue_generated_start_index");
    if (gen_start != NULL && gen_start->type == MZT_JSON_NUMBER) {
        int gsi = (int)mzt_json_i64(gen_start, -1);
        s->queue_generated_start_index = (gsi > 0) ? gsi : -1;
        s->queue_generated_start_known = true;
    }
}

static void parse_queue_radio_start(mzt_ipc_state *s, const mzt_json *obj) {
    if (s == NULL || obj == NULL || obj->type != MZT_JSON_OBJECT) return;
    const mzt_json *rs = mzt_json_get(obj, "queue_radio_start");
    if (rs == NULL) return;
    if (rs->type == MZT_JSON_NULL) {
        memset(&s->queue_radio_start, 0, sizeof(s->queue_radio_start));
        s->radio_start_since_ms = 0.0;
        return;
    }
    if (rs->type != MZT_JSON_OBJECT) return;
    bool was_pending = mzt_queue_radio_start_pending(s);
    int64_t prev_id = s->queue_radio_start.id;
    int64_t new_id = mzt_json_i64(mzt_json_get(rs, "id"), 0);
    const char *st_str = mzt_json_str(mzt_json_get(rs, "state"), "");
    if (st_str[0] == '\0' || (strcmp(st_str, "pending") != 0 && strcmp(st_str, "failed") != 0)) {
        memset(&s->queue_radio_start, 0, sizeof(s->queue_radio_start));
        s->radio_start_since_ms = 0.0;
        return;
    }
    s->queue_radio_start.active = true;
    s->queue_radio_start.id = new_id;
    copy_str(s->queue_radio_start.state, sizeof(s->queue_radio_start.state), st_str);
    copy_str(s->queue_radio_start.seed_occurrence_id, sizeof(s->queue_radio_start.seed_occurrence_id),
             mzt_json_str(mzt_json_get(rs, "seed_occurrence_id"), ""));
    copy_str(s->queue_radio_start.source, sizeof(s->queue_radio_start.source),
             mzt_json_str(mzt_json_get(rs, "source"), ""));
    copy_str(s->queue_radio_start.label, sizeof(s->queue_radio_start.label),
             mzt_json_str(mzt_json_get(rs, "label"), ""));
    copy_str(s->queue_radio_start.error, sizeof(s->queue_radio_start.error),
             mzt_json_str(mzt_json_get(rs, "error"), ""));
    if (strcmp(st_str, "pending") == 0) {
        if (!was_pending || prev_id != new_id || s->radio_start_since_ms <= 0.0) {
            s->radio_start_since_ms = ipc_now_ms();
        }
    } else {
        s->radio_start_since_ms = 0.0;
    }
}

static void parse_dynamic_queue_fields(mzt_ipc_state *s, const mzt_json *obj) {
    if (s == NULL || obj == NULL || obj->type != MZT_JSON_OBJECT) return;
    const mzt_json *qobj = mzt_json_get(obj, "queue");
    if (qobj != NULL && qobj->type == MZT_JSON_OBJECT) {
        parse_queue_continuation(s, qobj);
        parse_queue_radio_start(s, qobj);
        if (mzt_json_get(qobj, "dynamic_queue_has_more") != NULL) {
            s->dynamic_queue_has_more = mzt_json_bool(mzt_json_get(qobj, "dynamic_queue_has_more"),
                                                      s->dynamic_queue_has_more);
        } else if (mzt_json_get(qobj, "has_more") != NULL) {
            s->dynamic_queue_has_more = mzt_json_bool(mzt_json_get(qobj, "has_more"),
                                                      s->dynamic_queue_has_more);
        }
        if (mzt_json_get(qobj, "dynamic_queue_loading") != NULL) {
            s->dynamic_queue_loading = mzt_json_bool(mzt_json_get(qobj, "dynamic_queue_loading"),
                                                     s->dynamic_queue_loading);
        } else if (mzt_json_get(qobj, "loading") != NULL) {
            s->dynamic_queue_loading = mzt_json_bool(mzt_json_get(qobj, "loading"),
                                                     s->dynamic_queue_loading);
        }
        if (mzt_json_get(qobj, "dynamic_queue_generated") != NULL) {
            s->dynamic_queue_generated = mzt_json_bool(mzt_json_get(qobj, "dynamic_queue_generated"),
                                                       s->dynamic_queue_generated);
        } else if (mzt_json_get(qobj, "generated") != NULL) {
            s->dynamic_queue_generated = mzt_json_bool(mzt_json_get(qobj, "generated"),
                                                       s->dynamic_queue_generated);
        }
    }
    parse_queue_continuation(s, obj);
    parse_queue_radio_start(s, obj);
    if (mzt_json_get(obj, "dynamic_queue_has_more") != NULL) {
        s->dynamic_queue_has_more = mzt_json_bool(mzt_json_get(obj, "dynamic_queue_has_more"),
                                                  s->dynamic_queue_has_more);
    }
    if (mzt_json_get(obj, "dynamic_queue_loading") != NULL) {
        s->dynamic_queue_loading = mzt_json_bool(mzt_json_get(obj, "dynamic_queue_loading"),
                                                 s->dynamic_queue_loading);
    }
    if (mzt_json_get(obj, "dynamic_queue_generated") != NULL) {
        s->dynamic_queue_generated = mzt_json_bool(mzt_json_get(obj, "dynamic_queue_generated"),
                                                   s->dynamic_queue_generated);
    }
}

static void parse_single_job_obj(const mzt_json *obj, bool *out_running,
                                 char *out_text, size_t out_text_cap,
                                 double *out_progress) {
    if (obj == NULL || obj->type != MZT_JSON_OBJECT) return;
    if (mzt_json_get(obj, "running") != NULL) {
        *out_running = mzt_json_bool(mzt_json_get(obj, "running"), *out_running);
    } else if (mzt_json_get(obj, "active") != NULL) {
        *out_running = mzt_json_bool(mzt_json_get(obj, "active"), *out_running);
    }
    const char *txt = mzt_json_str(mzt_json_get(obj, "text"), NULL);
    if (txt == NULL) txt = mzt_json_str(mzt_json_get(obj, "message"), NULL);
    if (txt == NULL) txt = mzt_json_str(mzt_json_get(obj, "label"), NULL);
    if (txt != NULL) copy_str(out_text, out_text_cap, txt);
    if (mzt_json_get(obj, "progress") != NULL) {
        *out_progress = mzt_json_num(mzt_json_get(obj, "progress"), *out_progress);
    }
}

static void parse_scan_pause_fields(mzt_ipc_state *s, const mzt_json *obj) {
    if (s == NULL || obj == NULL || obj->type != MZT_JSON_OBJECT) return;
    const mzt_json *pfc = mzt_json_get(obj, "scan_pending_fill_count");
    if (pfc == NULL) pfc = mzt_json_get(obj, "pending_fill_count");
    if (pfc != NULL && pfc->type == MZT_JSON_NUMBER) {
        int n = (int)mzt_json_i64(pfc, s->scan_pending_fill_count);
        s->scan_pending_fill_count = n > 0 ? n : 0;
    }
    const mzt_json *fp = mzt_json_get(obj, "scan_fill_paused");
    if (fp == NULL) fp = mzt_json_get(obj, "fill_paused");
    if (fp != NULL) {
        s->scan_fill_paused = mzt_json_bool(fp, s->scan_fill_paused);
    }
    const mzt_json *st = mzt_json_get(obj, "scan_settling");
    if (st == NULL) st = mzt_json_get(obj, "settling");
    if (st != NULL) {
        s->scan_settling = mzt_json_bool(st, s->scan_settling);
    }
}

static void parse_active_jobs_fields(mzt_ipc_state *s, const mzt_json *root) {
    if (s == NULL || root == NULL || root->type != MZT_JSON_OBJECT) return;
    const mzt_json *aj = mzt_json_get(root, "active_jobs");
    const mzt_json *src = (aj != NULL && aj->type == MZT_JSON_OBJECT) ? aj : root;

    if (mzt_json_get(src, "scan_running") != NULL) {
        s->scan_running = mzt_json_bool(mzt_json_get(src, "scan_running"), s->scan_running);
    }
    const char *stxt = mzt_json_str(mzt_json_get(src, "scan_text"), NULL);
    if (stxt != NULL) copy_str(s->scan_text, sizeof(s->scan_text), stxt);
    if (mzt_json_get(src, "scan_progress") != NULL) {
        s->scan_progress = mzt_json_num(mzt_json_get(src, "scan_progress"), s->scan_progress);
    }
    parse_scan_pause_fields(s, root);
    if (src != root) parse_scan_pause_fields(s, src);

    if (mzt_json_get(src, "backfill_running") != NULL) {
        s->backfill_running = mzt_json_bool(mzt_json_get(src, "backfill_running"), s->backfill_running);
    }
    const char *btxt = mzt_json_str(mzt_json_get(src, "backfill_text"), NULL);
    if (btxt != NULL) copy_str(s->backfill_text, sizeof(s->backfill_text), btxt);
    if (mzt_json_get(src, "backfill_progress") != NULL) {
        s->backfill_progress = mzt_json_num(mzt_json_get(src, "backfill_progress"), s->backfill_progress);
    }

    if (mzt_json_get(src, "analysis_running") != NULL) {
        s->analysis_running = mzt_json_bool(mzt_json_get(src, "analysis_running"), s->analysis_running);
    }
    const char *atxt = mzt_json_str(mzt_json_get(src, "analysis_text"), NULL);
    if (atxt != NULL) copy_str(s->analysis_text, sizeof(s->analysis_text), atxt);
    if (mzt_json_get(src, "analysis_progress") != NULL) {
        s->analysis_progress = mzt_json_num(mzt_json_get(src, "analysis_progress"), s->analysis_progress);
    }

    if (aj != NULL && aj->type == MZT_JSON_OBJECT) {
        const mzt_json *scan_obj = mzt_json_get(aj, "scan");
        parse_single_job_obj(scan_obj, &s->scan_running,
                             s->scan_text, sizeof(s->scan_text), &s->scan_progress);
        parse_scan_pause_fields(s, scan_obj);
        parse_single_job_obj(mzt_json_get(aj, "backfill"), &s->backfill_running,
                             s->backfill_text, sizeof(s->backfill_text), &s->backfill_progress);
        parse_single_job_obj(mzt_json_get(aj, "analysis"), &s->analysis_running,
                             s->analysis_text, sizeof(s->analysis_text), &s->analysis_progress);
    }
}

static void apply_stall(mzt_ipc_state *s, const mzt_json *msg) {
    const char *occurrence = mzt_json_str(mzt_json_get(msg, "stalled_occurrence_id"), NULL);
    if (occurrence == NULL) return;
    copy_str(s->stalled_occurrence_id, sizeof(s->stalled_occurrence_id), occurrence);
    copy_str(s->stall_message, sizeof(s->stall_message), mzt_json_str(mzt_json_get(msg, "stall_message"), ""));
}

static void apply_dsd_prompt(mzt_ipc_state *s, const mzt_json *prompt) {
    if (prompt == NULL) return;
    bool dsd = strcmp(mzt_json_str(mzt_json_get(prompt, "kind"), ""), "dsd-takeover") == 0;
    s->dsd_prompt_id = dsd ? mzt_json_u64(mzt_json_get(prompt, "request_id"), 0ULL) : 0ULL;
    s->dsd_deadline_ms = dsd ? mzt_json_i64(mzt_json_get(prompt, "deadline_monotonic_ms"), 0) : 0;
    copy_str(s->dsd_device, sizeof(s->dsd_device),
             dsd ? mzt_json_str(mzt_json_get(prompt, "device_label"), "audio device") : "");
}

static const char *const DEFAULT_SCAN_EXCLUDED_DIRS[] = {
    ".Trash",
    ".Trash-*",
    ".trash",
    ".Trashes",
    "$RECYCLE.BIN",
    "System Volume Information",
    "@eaDir",
    "#recycle",
    ".Spotlight-V100",
    ".fseventsd",
    "lost+found",
};

static bool set_scan_excluded_dirs_ptrs(mzt_ipc_state *s, const char *const *dirs, size_t count, bool mark_loaded) {
    if (s == NULL) return false;
    if (count > 256U) count = 256U;
    if (count > s->scan_excluded_dir_cap) {
        char (*buf)[MZT_EXCLUDED_DIR_CAP] = realloc(s->scan_excluded_dirs, count * sizeof(*buf));
        if (buf == NULL) return false;
        s->scan_excluded_dirs = buf;
        s->scan_excluded_dir_cap = count;
    }
    size_t out_n = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (dirs != NULL && dirs[i] != NULL && dirs[i][0] != '\0') {
            copy_str(s->scan_excluded_dirs[out_n++], MZT_EXCLUDED_DIR_CAP, dirs[i]);
        }
    }
    s->scan_excluded_dir_count = out_n;
    if (mark_loaded) s->scan_excluded_dirs_loaded = true;
    s->scan_config_rev++;
    return true;
}

static bool set_scan_excluded_dirs_fixed(mzt_ipc_state *s, const char (*dirs)[MZT_EXCLUDED_DIR_CAP], size_t count, bool mark_loaded) {
    if (s == NULL) return false;
    if (count > 256U) count = 256U;
    if (count > s->scan_excluded_dir_cap) {
        char (*buf)[MZT_EXCLUDED_DIR_CAP] = realloc(s->scan_excluded_dirs, count * sizeof(*buf));
        if (buf == NULL) return false;
        s->scan_excluded_dirs = buf;
        s->scan_excluded_dir_cap = count;
    }
    size_t out_n = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (dirs != NULL && dirs[i][0] != '\0') {
            copy_str(s->scan_excluded_dirs[out_n++], MZT_EXCLUDED_DIR_CAP, dirs[i]);
        }
    }
    s->scan_excluded_dir_count = out_n;
    if (mark_loaded) s->scan_excluded_dirs_loaded = true;
    s->scan_config_rev++;
    return true;
}

static void set_default_scan_excluded_dirs(mzt_ipc_state *s, bool mark_loaded) {
    (void)set_scan_excluded_dirs_ptrs(
        s, DEFAULT_SCAN_EXCLUDED_DIRS,
        sizeof(DEFAULT_SCAN_EXCLUDED_DIRS) / sizeof(DEFAULT_SCAN_EXCLUDED_DIRS[0]),
        mark_loaded);
}

static const char *normalize_queue_play_mode(const char *mode, const char *fallback) {
    if (mode != NULL) {
        if (strcasecmp(mode, "append") == 0) return "append";
        if (strcasecmp(mode, "replace") == 0) return "replace";
    }
    return fallback;
}

static void set_default_queue_play_config(mzt_ipc_state *s) {
    if (s == NULL) return;
    copy_str(s->queue_play_items, sizeof(s->queue_play_items), "append");
    copy_str(s->queue_play_collections, sizeof(s->queue_play_collections), "replace");
}

static void apply_queue_play_config(mzt_ipc_state *s, const mzt_json *config) {
    if (s == NULL || config == NULL || config->type != MZT_JSON_OBJECT) return;
    const mzt_json *nested = mzt_json_get(config, "queue_play_config");
    if (nested != NULL && nested->type == MZT_JSON_OBJECT) config = nested;
    bool changed = false;
    const char *items = mzt_json_str(mzt_json_get(config, "items"), NULL);
    if (items != NULL && items[0] != '\0') {
        copy_str(s->queue_play_items, sizeof(s->queue_play_items),
                 normalize_queue_play_mode(items, "append"));
        changed = true;
    } else if (s->queue_play_items[0] == '\0') {
        copy_str(s->queue_play_items, sizeof(s->queue_play_items), "append");
    }
    const char *colls = mzt_json_str(mzt_json_get(config, "collections"), NULL);
    if (colls != NULL && colls[0] != '\0') {
        copy_str(s->queue_play_collections, sizeof(s->queue_play_collections),
                 normalize_queue_play_mode(colls, "replace"));
        changed = true;
    } else if (s->queue_play_collections[0] == '\0') {
        copy_str(s->queue_play_collections, sizeof(s->queue_play_collections), "replace");
    }
    if (changed) {
        s->queue_play_config_rev++;
        s->state_version++;
    }
}

static void apply_scan_config(mzt_ipc_state *s, const mzt_json *config) {
    if (s == NULL || config == NULL || config->type != MZT_JSON_OBJECT) return;
    const mzt_json *nested = mzt_json_get(config, "scan_config");
    if (nested != NULL && nested->type == MZT_JSON_OBJECT) config = nested;
    const mzt_json *jph = mzt_json_get(config, "show_placeholders");
    if (jph != NULL) {
        s->scan_show_placeholders = mzt_json_bool(jph, false);
    }
    const char *pwr = mzt_json_str(mzt_json_get(config, "power"), NULL);
    if (pwr != NULL && pwr[0] != '\0') {
        copy_str(s->scan_power, sizeof(s->scan_power), pwr);
    } else if (s->scan_power[0] == '\0') {
        copy_str(s->scan_power, sizeof(s->scan_power), "balanced");
    }
    const mzt_json *jexcl = mzt_json_get(config, "excluded_directories");
    if (jexcl != NULL && jexcl->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(jexcl);
        if (n > 256U) n = 256U;
        if (n > s->scan_excluded_dir_cap) {
            char (*buf)[MZT_EXCLUDED_DIR_CAP] = realloc(s->scan_excluded_dirs, n * sizeof(*buf));
            if (buf != NULL) {
                s->scan_excluded_dirs = buf;
                s->scan_excluded_dir_cap = n;
            }
        }
        /* A shortened list is never saved back over the whole one. */
        bool whole = n <= s->scan_excluded_dir_cap;
        size_t out_n = 0U;
        for (size_t i = 0U; i < n && out_n < s->scan_excluded_dir_cap; ++i) {
            const char *val = mzt_json_str(mzt_json_at(jexcl, i), NULL);
            if (val != NULL && val[0] != '\0') {
                whole = whole && strlen(val) < MZT_EXCLUDED_DIR_CAP;
                copy_str(s->scan_excluded_dirs[out_n++], MZT_EXCLUDED_DIR_CAP, val);
            }
        }
        s->scan_excluded_dir_count = out_n;
        s->scan_excluded_dirs_loaded = whole;
        s->scan_config_rev++;
        s->state_version++;
    }
}

static void apply_stop_after_reply(mzt_ipc *c, const mzt_json *msg);

static void invalidate_queue_slice(mzt_ipc *c) {
    if (c->st.initial_queue_done) {
        c->queue_first_request = c->next_request_id;
        c->st.queue_count = 0;
        if (c->st.queue_total > 0 || c->queue_slice_inflight) {
            c->queue_refresh_needed = true;
        }
    }
}

static void apply_incarnation(mzt_ipc *c, const mzt_json *msg) {
    uint64_t incarnation = mzt_json_u64(mzt_json_get(msg, "incarnation"), c->st.incarnation);
    if (incarnation != c->st.incarnation) {
        invalidate_queue_slice(c);
        c->st.incarnation = incarnation;
    }
}

static void apply_status_obj_ex(mzt_ipc *c, const mzt_json *status_obj, const mzt_json *envelope_msg) {
    if ((status_obj == NULL || status_obj->type != MZT_JSON_OBJECT) &&
        (envelope_msg == NULL || envelope_msg->type != MZT_JSON_OBJECT)) {
        return;
    }
    mzt_ipc_state *s = &c->st;
    s->library_shuffle_percent = (int)mzt_json_i64(mzt_json_get(status_obj, "library_shuffle_percent"), s->library_shuffle_percent);
    s->radio_shuffle_percent = (int)mzt_json_i64(mzt_json_get(status_obj, "radio_shuffle_percent"), s->radio_shuffle_percent);
    bool was_active = mzt_ipc_has_active_track(s);
    char prev_pb_state[32];
    char prev_pi_id[128];
    char prev_pi_state[32];
    copy_str(prev_pb_state, sizeof(prev_pb_state), s->playback_state);
    copy_str(prev_pi_id, sizeof(prev_pi_id), s->play_instance_id);
    copy_str(prev_pi_state, sizeof(prev_pi_state), s->play_instance_state);

    const mzt_json *cf_arr = envelope_msg != NULL ? mzt_json_get(envelope_msg, "changed_fields") : NULL;
    if (cf_arr == NULL && status_obj != NULL) cf_arr = mzt_json_get(status_obj, "changed_fields");
    bool cf_track = json_array_has_str(cf_arr, "current_track") || json_array_has_str(cf_arr, "track");
    bool cf_artwork = json_array_has_str(cf_arr, "artwork");
    bool cf_duration = json_array_has_str(cf_arr, "duration");

    if (status_obj != NULL && status_obj->type == MZT_JSON_OBJECT) {
        const char *gen = mzt_json_str(mzt_json_get(status_obj, "generation"), NULL);
        if (gen == NULL || gen[0] == '\0') {
            gen = mzt_json_str(mzt_json_get(status_obj, "store_generation"), NULL);
        }
        if (gen != NULL && gen[0] != '\0') ipc_set_store_generation(c, gen);

        const mzt_json *qobj = mzt_json_get(status_obj, "queue");
        const mzt_json *j_qrev = mzt_json_get(status_obj, "queue_revision");
        if (j_qrev == NULL && qobj != NULL && qobj->type == MZT_JSON_OBJECT) {
            j_qrev = mzt_json_get(qobj, "revision");
        }
        if (j_qrev != NULL) {
            uint64_t qr = mzt_json_u64(j_qrev, s->queue_revision);
            if (qr != s->queue_revision && s->initial_queue_done) {
                c->queue_refresh_needed = true;
            }
            s->queue_revision = qr;
        }
        const mzt_json *j_qcnt = mzt_json_get(status_obj, "queue_size");
        if (j_qcnt == NULL && qobj != NULL && qobj->type == MZT_JSON_OBJECT) {
            j_qcnt = mzt_json_get(qobj, "count");
        }
        if (j_qcnt != NULL) {
            int qs = (int)mzt_json_i64(j_qcnt, s->queue_total);
            if (qs >= 0) s->queue_total = qs;
        }
        if (mzt_json_get(status_obj, "effect_watermark") != NULL) {
            s->effect_watermark = mzt_json_u64(mzt_json_get(status_obj, "effect_watermark"), s->effect_watermark);
        }
        apply_incarnation(c, status_obj);
        const char *pi = mzt_json_str(mzt_json_get(status_obj, "play_instance_id"), NULL);
        if (pi != NULL) copy_str(s->play_instance_id, sizeof(s->play_instance_id), pi);
        const char *pis = mzt_json_str(mzt_json_get(status_obj, "play_instance_state"), NULL);
        if (pis != NULL) copy_str(s->play_instance_state, sizeof(s->play_instance_state), pis);
    }

    /* Detect active track change BEFORE mutating current_path / current_occurrence_id / current_index. */
    const mzt_json *tr_node = (status_obj != NULL) ? mzt_json_get(status_obj, "track") : NULL;
    const mzt_json *tr = (tr_node != NULL && tr_node->type == MZT_JSON_OBJECT) ? tr_node : NULL;
    bool tr_explicit_null = (tr_node != NULL && tr_node->type == MZT_JSON_NULL);

    const char *in_path = (tr != NULL) ? mzt_json_str(mzt_json_get(tr, "path"), NULL) : NULL;
    const mzt_json *portable = (status_obj != NULL) ? mzt_json_get(status_obj, "portable") : NULL;
    const char *in_occ = NULL;
    if (portable != NULL && portable->type == MZT_JSON_OBJECT) {
        in_occ = mzt_json_str(mzt_json_get(portable, "occurrence_id"), NULL);
    }
    if ((in_occ == NULL || in_occ[0] == '\0') && status_obj != NULL) {
        in_occ = mzt_json_str(mzt_json_get(status_obj, "current_occurrence_id"), NULL);
    }
    if ((in_occ == NULL || in_occ[0] == '\0') && envelope_msg != NULL) {
        in_occ = mzt_json_str(mzt_json_get(envelope_msg, "current_occurrence_id"), NULL);
    }
    if ((in_occ == NULL || in_occ[0] == '\0') && tr != NULL) {
        in_occ = mzt_json_str(mzt_json_get(tr, "occurrence_id"), NULL);
    }

    bool has_in_index = false;
    int in_index = s->current_index;
    const mzt_json *j_idx = (status_obj != NULL) ? mzt_json_get(status_obj, "queue_index") : NULL;
    if (j_idx == NULL && status_obj != NULL) j_idx = mzt_json_get(status_obj, "index");
    if (j_idx == NULL && envelope_msg != NULL) j_idx = mzt_json_get(envelope_msg, "queue_index");
    if (j_idx != NULL && j_idx->type == MZT_JSON_NUMBER) {
        has_in_index = true;
        in_index = (int)mzt_json_i64(j_idx, s->current_index);
    }

    bool path_changed = (in_path != NULL && strcmp(in_path, s->current_path) != 0) ||
                        (tr_explicit_null && s->current_path[0] != '\0');
    bool occ_changed = (in_occ != NULL && in_occ[0] != '\0' && strcmp(in_occ, s->current_occurrence_id) != 0) ||
                       (tr_explicit_null && s->current_occurrence_id[0] != '\0');
    bool idx_changed = (has_in_index && in_index != s->current_index);
    const char *in_conn = tr != NULL ? mzt_json_str(mzt_json_get(tr, "extension_connection_id"), NULL) : NULL;
    if (!in_conn && in_path) in_conn = "";
    bool conn_changed = in_conn != NULL && strcmp(in_conn, s->current_ext_connection_id) != 0;
    const char *ref = mzt_json_str(mzt_json_get(tr, "extension_artwork_ref"), NULL);
    const char *sha = mzt_json_str(mzt_json_get(tr, "extension_artwork_sha256"), NULL);
    if (in_path) {
        if (!ref) ref = "";
        if (!sha) sha = "";
    }
    const char *listing = mzt_json_str(mzt_json_get(tr, "listing_id"), NULL);
    const char *recording = mzt_json_str(mzt_json_get(tr, "recording_id"), NULL);
    const char *release = mzt_json_str(mzt_json_get(tr, "release_id"), NULL);
    bool art_version_changed = (release && strcmp(release, s->current_release_id)) ||
                               (ref && strcmp(ref, s->current_artwork_ref)) ||
                               (sha && strcmp(sha, s->current_artwork_sha256)) ||
                               (listing && strcmp(listing, s->current_listing_id)) ||
                               (recording && strcmp(recording, s->current_recording_id));
    bool artwork_owner_changed = path_changed || occ_changed || conn_changed ||
        (idx_changed && in_path == NULL && in_occ == NULL);
    bool track_changed = artwork_owner_changed || idx_changed || cf_track;
    if (track_changed || strcmp(prev_pi_id, s->play_instance_id) != 0) clear_active_details(c);

    if (has_in_index) {
        s->current_index = in_index;
    }

    s->portable_annotations = mzt_json_bool(mzt_json_get(status_obj, "portable_annotations"), s->portable_annotations);
    if (track_changed) {
        /* Clear stale track metadata/artwork unconditionally before applying new track fields. */
        s->current_navigation = (mzt_track_navigation){0};
        s->current_title[0] = '\0';
        s->current_artist[0] = '\0';
        s->current_album[0] = '\0';
        s->current_path[0] = '\0';
        s->current_ext_id[0] = '\0';
        s->current_ext_connection_id[0] = '\0';
        s->current_date[0] = '\0';
        s->current_year[0] = '\0';
        s->current_codec[0] = '\0';
        s->current_sample_rate_hz = 0;
        s->current_bitrate_kbps = 0;
        s->current_bit_depth = 0;
        s->current_channels = 0;
        s->current_rating = -1;
        s->current_preference[0] = '\0';
        s->current_occurrence_id[0] = '\0';
        s->current_recording_id[0] = '\0';
        s->current_release_id[0] = '\0';
        s->duration_sec = 0.0;
        s->elapsed_sec = 0.0;
        s->has_timebase = false;
        s->tb_position_ms = 0;
        s->tb_duration_ms = 0;
    }
    if (artwork_owner_changed || art_version_changed) {
        copy_str(s->current_artwork_ref, sizeof(s->current_artwork_ref), ref ? ref : "");
        copy_str(s->current_artwork_sha256, sizeof(s->current_artwork_sha256), sha ? sha : "");
        s->current_artwork_key[0] = '\0';
        s->current_artwork_path[0] = '\0';
        s->current_artwork_needs_recheck = false;
        if (artwork_owner_changed) s->current_track_gen++;
        ++s->current_artwork_generation;
        mzt_art_entry *cur_e = art_cache_find_mut(s, "__current__");
        if (cur_e != NULL) {
            cur_e->request_generation = 0;
            cur_e->resolved_key[0] = '\0';
            cur_e->status = MZT_ART_NONE;
            cur_e->path[0] = '\0';
            cur_e->content_id[0] = '\0';
            cur_e->delivered_tier = 0;
            cur_e->requested_tier = 0;
            cur_e->avg_rgb = -1;
            cur_e->palette_rgb = -1;
            cur_e->placeholder_len = 0U;
            cur_e->opaque = false;
            cur_e->damage_checked = false;
            cur_e->needs_recheck = false;
            cur_e->transient_retries = 0U;
            cur_e->last_check_ms = 0.0;
            cur_e->next_retry_ms = 0.0;
            cur_e->pending_since_ms = 0.0;
        }
    } else if (cf_artwork) {
        s->current_artwork_needs_recheck = true;
    }

    if (in_occ != NULL && in_occ[0] != '\0') {
        copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), in_occ);
    }

    if (status_obj == NULL || status_obj->type != MZT_JSON_OBJECT) {
        if (track_changed || art_version_changed || cf_artwork || cf_duration) {
            s->state_version++;
        }
        return;
    }

    bool prev_is_playing = s->is_playing;
    bool audio_ctrl_changed = false;
    const mzt_json *pb = mzt_json_get(status_obj, "playback");
    bool has_pb_elapsed = false;
    if (pb != NULL && pb->type == MZT_JSON_OBJECT) {
        const char *st_name = mzt_json_str(mzt_json_get(pb, "state"), NULL);
        if (st_name != NULL) {
            copy_str(s->playback_state, sizeof(s->playback_state), st_name);
            s->is_playing = (strcasecmp(st_name, "playing") == 0);
        }
        if (mzt_json_get(pb, "duration") != NULL) {
            s->duration_sec = mzt_json_num(mzt_json_get(pb, "duration"), s->duration_sec);
        }
        if (mzt_json_get(pb, "elapsed") != NULL) {
            s->elapsed_sec = mzt_json_num(mzt_json_get(pb, "elapsed"), s->elapsed_sec);
            has_pb_elapsed = true;
        }
        s->volume_percent = mzt_json_num(mzt_json_get(pb, "volume"), s->volume_percent);
        copy_str(s->repeat_mode, sizeof(s->repeat_mode),
                 s->repeat_ipc_unsupported ? s->repeat_mode : mzt_json_str(mzt_json_get(pb, "repeat"), "off"));
        copy_str(s->shuffle_mode, sizeof(s->shuffle_mode),
                 s->shuffle_ipc_unsupported ? s->shuffle_mode : mzt_json_str(mzt_json_get(pb, "shuffle"), "off"));
        const mzt_json *j_swv = mzt_json_get(pb, "shared_software_volume");
        if (j_swv != NULL && j_swv->type == MZT_JSON_BOOL) {
            if (s->audio_profile.shared_software_volume != j_swv->u.b) audio_ctrl_changed = true;
            s->audio_profile.shared_software_volume = j_swv->u.b;
        }
        const mzt_json *j_ex = mzt_json_get(pb, "exclusive_mode");
        if (j_ex != NULL && j_ex->type == MZT_JSON_BOOL) {
            if (s->audio_profile.exclusive_mode != j_ex->u.b) audio_ctrl_changed = true;
            s->audio_profile.exclusive_mode = j_ex->u.b;
        }
    }
    const mzt_json *aud = mzt_json_get(status_obj, "audio");
    if (aud != NULL && aud->type == MZT_JSON_OBJECT) {
        const mzt_json *j_swv = mzt_json_get(aud, "shared_software_volume");
        if (j_swv != NULL && j_swv->type == MZT_JSON_BOOL) {
            if (s->audio_profile.shared_software_volume != j_swv->u.b) audio_ctrl_changed = true;
            s->audio_profile.shared_software_volume = j_swv->u.b;
        }
        const mzt_json *j_ex = mzt_json_get(aud, "exclusive_mode");
        if (j_ex != NULL && j_ex->type == MZT_JSON_BOOL) {
            if (s->audio_profile.exclusive_mode != j_ex->u.b) audio_ctrl_changed = true;
            s->audio_profile.exclusive_mode = j_ex->u.b;
        }
    }

    const mzt_json *tb = mzt_json_get(status_obj, "timebase");
    if (tb != NULL && tb->type == MZT_JSON_OBJECT) {
        int64_t new_pos_ms = mzt_json_i64(mzt_json_get(tb, "position_ms"), (int64_t)(s->elapsed_sec * 1000.0));
        int64_t new_dur_ms = mzt_json_i64(mzt_json_get(tb, "duration_ms"), (int64_t)(s->duration_sec * 1000.0));
        double new_rate = mzt_json_num(mzt_json_get(tb, "rate"), 1.0);
        int64_t new_mono_ms = mzt_json_i64(mzt_json_get(tb, "monotonic_at_ms"), 0);
        double now_local_ms = ipc_now_ms();
        const char *tb_st = mzt_json_str(mzt_json_get(tb, "state"), "stopped");

        /* Clamp tiny sub-30ms backward snaps during steady forward playback
         * so minor backend position query jitter does not pull the seek knob backward. */
        bool is_seek = (envelope_msg != NULL &&
                        json_array_has_str(mzt_json_get(envelope_msg, "changed_keys"), "seek"));
        bool same_instance = !track_changed && strcmp(prev_pi_id, s->play_instance_id) == 0;
        if (!is_seek && same_instance && s->has_timebase && prev_is_playing && s->is_playing &&
            strcasecmp(s->tb_state, "playing") == 0 && strcasecmp(tb_st, "playing") == 0 &&
            new_rate > 0.0 && fabs(new_rate - s->tb_rate) < 1e-6) {
            double new_anchor_ms = (new_mono_ms > 0 && fabs(now_local_ms - (double)new_mono_ms) <= 60000.0)
                ? (double)new_mono_ms : now_local_ms;
            double prev_pred_ms = mzt_ipc_interpolated_elapsed_sec(s, new_anchor_ms) * 1000.0;
            if ((double)new_pos_ms < prev_pred_ms && (prev_pred_ms - (double)new_pos_ms) <= 30.0) {
                new_pos_ms = (int64_t)llround(prev_pred_ms);
            }
        }

        s->has_timebase = true;
        s->tb_position_ms = new_pos_ms;
        s->tb_duration_ms = new_dur_ms;
        s->tb_rate = new_rate;
        s->tb_monotonic_at_ms = new_mono_ms;
        s->tb_received_local_ms = now_local_ms;
        copy_str(s->tb_state, sizeof(s->tb_state), tb_st);
        if (s->tb_duration_ms > 0) {
            s->duration_sec = (double)s->tb_duration_ms / 1000.0;
        }
        s->elapsed_sec = (double)s->tb_position_ms / 1000.0;
    } else if (track_changed && !has_pb_elapsed) {
        s->elapsed_sec = 0.0;
        s->has_timebase = false;
        s->tb_position_ms = 0;
    }

    const char *radio_s = mzt_json_str(mzt_json_get(status_obj, "radio"), NULL);
    if (radio_s != NULL) {
        s->radio_active = (strcasecmp(radio_s, "active") == 0);
    }

    const mzt_json *sa = mzt_json_get(status_obj, "stop_after");
    if (sa != NULL && sa->type == MZT_JSON_OBJECT) apply_stop_after_reply(c, sa);

    const char *observed = mzt_json_str(mzt_json_get(status_obj, "queue_observed_id"), NULL);
    if (observed != NULL || mzt_json_get(status_obj, "queue_source") != NULL) {
        copy_str(s->queue_observed_id, sizeof(s->queue_observed_id),
                 observed && strlen(observed) < sizeof(s->queue_observed_id) ? observed : "");
    }
    const int64_t old_playlist_id = s->queue_source_playlist_id;
    char old_source_core[sizeof(s->queue_source_core_id)];
    copy_str(old_source_core, sizeof(old_source_core), s->queue_source_core_id);
    const mzt_json *qs = mzt_json_get(status_obj, "queue_source");
    const mzt_json *q_obj = mzt_json_get(status_obj, "queue");
    bool has_explicit_qps = false;
    if (qs != NULL && qs->type == MZT_JSON_OBJECT) {
        copy_str(s->queue_session_id, sizeof(s->queue_session_id), mzt_json_str(mzt_json_get(qs, "id"), ""));
        s->queue_live_mirror = mzt_json_bool(mzt_json_get(qs, "live_mirror"), false);
        copy_str(s->queue_source_name, sizeof(s->queue_source_name),
                 mzt_json_str(mzt_json_get(qs, "name"), ""));
        copy_str(s->queue_source_kind, sizeof(s->queue_source_kind),
                 mzt_json_str(mzt_json_get(qs, "kind"), ""));
        if (mzt_json_get(qs, "playlist_id") != NULL) {
            s->queue_source_playlist_id = mzt_json_i64(mzt_json_get(qs, "playlist_id"), 0);
        } else if (mzt_json_get(qs, "id") != NULL) {
            s->queue_source_playlist_id = mzt_json_i64(mzt_json_get(qs, "id"), 0);
        }
        const char *qcid = mzt_json_str(mzt_json_get(qs, "core_id"), NULL);
        if (qcid != NULL) copy_str(s->queue_source_core_id, sizeof(s->queue_source_core_id), qcid);
        if (mzt_json_get(qs, "queue_is_playlist_sourced") != NULL) {
            s->queue_is_playlist_sourced = mzt_json_bool(mzt_json_get(qs, "queue_is_playlist_sourced"), false);
            has_explicit_qps = true;
        }
        if (mzt_json_get(qs, "autoplay") != NULL) {
            s->queue_autoplay = mzt_json_bool(mzt_json_get(qs, "autoplay"), s->queue_autoplay);
            s->queue_autoplay_known = true;
        }
    }
    if (mzt_json_get(status_obj, "queue_is_playlist_sourced") != NULL) {
        s->queue_is_playlist_sourced = mzt_json_bool(mzt_json_get(status_obj, "queue_is_playlist_sourced"), false);
        has_explicit_qps = true;
    } else if (!has_explicit_qps && q_obj != NULL && q_obj->type == MZT_JSON_OBJECT &&
               mzt_json_get(q_obj, "queue_is_playlist_sourced") != NULL) {
        s->queue_is_playlist_sourced = mzt_json_bool(mzt_json_get(q_obj, "queue_is_playlist_sourced"), false);
        has_explicit_qps = true;
    }
    if (!has_explicit_qps && qs != NULL && qs->type == MZT_JSON_OBJECT) {
        s->queue_is_playlist_sourced = (strcmp(s->queue_source_kind, "playlist") == 0 &&
            (s->queue_source_core_id[0] != '\0' || s->queue_source_playlist_id > 0));
    }
    if (old_playlist_id != s->queue_source_playlist_id || strcmp(old_source_core, s->queue_source_core_id) != 0) {
        c->queue_diff_serial++;
        s->diff_loaded = false;
        s->diff_loading = false;
        s->diff_entry_count = 0U;
        s->diff_added_count = 0;
        s->diff_removed_count = 0;
        s->diff_moved_count = 0;
        s->diff_ephemeral_count = 0;
    }
    parse_dynamic_queue_fields(s, status_obj);
    if (c->verbose &&
        (strcmp(prev_pb_state, s->playback_state) != 0 ||
         strcmp(prev_pi_id, s->play_instance_id) != 0 ||
         strcmp(prev_pi_state, s->play_instance_state) != 0)) {
        ipc_vlog(c, "playback: state=%s play_instance=%s(%s) track=\"%s\"",
                 s->playback_state[0] != '\0' ? s->playback_state : "Stopped",
                 s->play_instance_id[0] != '\0' ? s->play_instance_id : "-",
                 s->play_instance_state[0] != '\0' ? s->play_instance_state : "none",
                 s->current_title[0] != '\0' ? s->current_title : "");
    }
    parse_dynamic_queue_fields(s, envelope_msg);
    parse_active_jobs_fields(s, status_obj);
    parse_active_jobs_fields(s, envelope_msg);
    if (mzt_json_get(status_obj, "queue_autoplay") != NULL) {
        s->queue_autoplay = mzt_json_bool(mzt_json_get(status_obj, "queue_autoplay"), s->queue_autoplay);
        s->queue_autoplay_known = true;
    } else if (mzt_json_get(status_obj, "autoplay") != NULL) {
        s->queue_autoplay = mzt_json_bool(mzt_json_get(status_obj, "autoplay"), s->queue_autoplay);
        s->queue_autoplay_known = true;
    } else if (pb != NULL && mzt_json_get(pb, "autoplay") != NULL) {
        s->queue_autoplay = mzt_json_bool(mzt_json_get(pb, "autoplay"), s->queue_autoplay);
        s->queue_autoplay_known = true;
    }

    const char *ak = mzt_json_str(mzt_json_get(status_obj, "artwork_key"), NULL);
    if (ak == NULL && tr != NULL) {
        ak = mzt_json_str(mzt_json_get(tr, "artwork_key"), NULL);
    }
    if (ak != NULL) {
        if (strcmp(ak, s->current_artwork_key) != 0) {
            copy_str(s->current_artwork_key, sizeof(s->current_artwork_key), ak);
            s->current_artwork_needs_recheck = !artwork_owner_changed;
        }
    }
    /* Status paths can be shared by different tracks in a directory.
     * Only the reply to this owner's request may publish its pixels. */

    if (tr != NULL) {
        copy_str(s->current_title, sizeof(s->current_title), mzt_json_str(mzt_json_get(tr, "title"), ""));
        copy_str(s->current_artist, sizeof(s->current_artist), mzt_json_str(mzt_json_get(tr, "artist"), ""));
        copy_str(s->current_album, sizeof(s->current_album), mzt_json_str(mzt_json_get(tr, "album"), ""));
        const char *tp = mzt_json_str(mzt_json_get(tr, "path"), NULL);
        if (tp != NULL) copy_str(s->current_path, sizeof(s->current_path), tp);
        else if (track_changed) s->current_path[0] = '\0';

        const char *td = mzt_json_str(mzt_json_get(tr, "date"), NULL);
        if (td == NULL || td[0] == '\0') td = mzt_json_str(mzt_json_get(tr, "original_date"), NULL);
        if (td == NULL || td[0] == '\0') td = mzt_json_str(mzt_json_get(tr, "year"), NULL);
        if (td != NULL) {
            copy_str(s->current_date, sizeof(s->current_date), td);
            extract_year_4(s->current_date, s->current_year);
        } else {
            const mzt_json *jy = mzt_json_get(tr, "year");
            int y = (jy != NULL && jy->type == MZT_JSON_NUMBER) ? (int)mzt_json_i64(jy, 0) : 0;
            if (y > 0) {
                snprintf(s->current_date, sizeof(s->current_date), "%d", y);
                snprintf(s->current_year, sizeof(s->current_year), "%d", y);
            } else if (track_changed) {
                s->current_date[0] = '\0';
                s->current_year[0] = '\0';
            }
        }

        const char *tc = mzt_json_str(mzt_json_get(tr, "codec"), NULL);
        if (tc != NULL) copy_str(s->current_codec, sizeof(s->current_codec), tc);
        else if (track_changed) s->current_codec[0] = '\0';

        if (mzt_json_get(tr, "sample_rate_hz") != NULL) {
            s->current_sample_rate_hz = (int)mzt_json_i64(mzt_json_get(tr, "sample_rate_hz"), 0);
        } else if (track_changed) {
            s->current_sample_rate_hz = 0;
        }
        if (mzt_json_get(tr, "bitrate_kbps") != NULL) {
            s->current_bitrate_kbps = (int)mzt_json_i64(mzt_json_get(tr, "bitrate_kbps"), 0);
        } else if (track_changed) {
            s->current_bitrate_kbps = 0;
        }
        s->current_channels = (int)mzt_json_i64(mzt_json_get(mzt_json_get(status_obj, "audio"), "channels"), s->current_channels);
        if (mzt_json_get(tr, "bit_depth") != NULL) {
            s->current_bit_depth = (int)mzt_json_i64(mzt_json_get(tr, "bit_depth"), 0);
        } else if (track_changed) {
            s->current_bit_depth = 0;
        }
        if (mzt_json_get(tr, "effective_rating") != NULL) {
            s->current_rating = parse_optional_rating(tr, "effective_rating");
        } else if (mzt_json_get(tr, "rating") != NULL) {
            s->current_rating = parse_optional_rating(tr, "rating");
        } else if (track_changed) {
            s->current_rating = -1;
        }
        const char *pref = mzt_json_str(mzt_json_get(tr, "preference"), NULL);
        if (pref != NULL) copy_str(s->current_preference, sizeof(s->current_preference), pref);
        else if (track_changed) s->current_preference[0] = '\0';

        parse_track_navigation(tr, &s->current_navigation);
        const char *eid = mzt_json_str(mzt_json_get(tr, "ext_id"), NULL);
        if (eid == NULL || eid[0] == '\0') eid = mzt_json_str(mzt_json_get(tr, "extension_id"), NULL);
        if (eid != NULL) copy_str(s->current_ext_id, sizeof(s->current_ext_id), eid);
        else if (track_changed) s->current_ext_id[0] = '\0';

        const char *ecid = mzt_json_str(mzt_json_get(tr, "extension_connection_id"), NULL);
        if (ecid != NULL) copy_str(s->current_ext_connection_id, sizeof(s->current_ext_connection_id), ecid);
        else if (track_changed) s->current_ext_connection_id[0] = '\0';

        const char *rec_id = mzt_json_str(mzt_json_get(tr, "recording_id"), NULL);
        if (rec_id == NULL) rec_id = mzt_json_str(mzt_json_get(status_obj, "recording_id"), NULL);
        if (rec_id != NULL) copy_str(s->current_recording_id, sizeof(s->current_recording_id), rec_id);
        else if (track_changed) s->current_recording_id[0] = '\0';

        const char *rel_id = mzt_json_str(mzt_json_get(tr, "release_id"), NULL);
        if (rel_id == NULL) rel_id = mzt_json_str(mzt_json_get(status_obj, "release_id"), NULL);
        if (rel_id != NULL) copy_str(s->current_release_id, sizeof(s->current_release_id), rel_id);
        else if (track_changed) s->current_release_id[0] = '\0';

        const char *lid = mzt_json_str(mzt_json_get(tr, "listing_id"), NULL);
        if (lid == NULL || lid[0] == '\0') lid = mzt_json_str(mzt_json_get(tr, "extension_listing_id"), NULL);
        if (lid == NULL || lid[0] == '\0') lid = mzt_json_str(mzt_json_get(status_obj, "listing_id"), NULL);
        if (lid != NULL) copy_str(s->current_listing_id, sizeof(s->current_listing_id), lid);
        else if (track_changed) s->current_listing_id[0] = '\0';

        const mzt_json *j_pers = mzt_json_get(tr, "personal");
        if (j_pers == NULL) j_pers = mzt_json_get(tr, "is_personal");
        if (j_pers != NULL) {
            s->current_is_personal = mzt_json_bool(j_pers, false);
        } else if (s->current_ext_id[0] != '\0' || s->current_preference[0] != '\0') {
            s->current_is_personal = true;
        } else if (track_changed) {
            s->current_is_personal = false;
        }

        if (s->duration_sec <= 0.0) {
            double tdur = mzt_json_num(mzt_json_get(tr, "duration"), 0.0);
            if (tdur <= 0.0) {
                double dms = mzt_json_num(mzt_json_get(tr, "duration_ms"), 0.0);
                if (dms > 0.0) tdur = dms / 1000.0;
            }
            if (tdur > 0.0) {
                s->duration_sec = tdur;
                if (s->tb_duration_ms <= 0) s->tb_duration_ms = (int64_t)(tdur * 1000.0);
            }
        }
    }

    if (occ_changed && strcmp(s->stalled_occurrence_id, s->current_occurrence_id) != 0) {
        s->stalled_occurrence_id[0] = '\0';
        s->stall_message[0] = '\0';
    }
    const mzt_json *boundary = mzt_json_get(status_obj, "play_next_insert_index");
    if (boundary != NULL) {
        s->play_next_insert_index = (int)mzt_json_i64(boundary, -1);
        s->play_next_boundary_known = true;
    }
    apply_stall(s, status_obj);
    apply_dsd_prompt(s, mzt_json_get(status_obj, "active_prompt"));

    const mzt_json *out = mzt_json_get(status_obj, "output");
    if (out != NULL && out->type == MZT_JSON_OBJECT) {
        copy_str(s->output_route, sizeof(s->output_route), mzt_json_str(mzt_json_get(out, "route"), ""));
        copy_str(s->output_transport, sizeof(s->output_transport), mzt_json_str(mzt_json_get(out, "transport"), ""));
        const char *label = mzt_json_str(mzt_json_get(out, "preferred_label"),
                                         mzt_json_str(mzt_json_get(out, "preferred"), ""));
        if (label[0] == '\0') label = "preferred output";
        if (strcmp(s->output_route, "waiting") == 0) {
            snprintf(s->output_warning, sizeof(s->output_warning), "Waiting for %s", label);
        } else if (strcmp(s->output_route, "fallback") == 0) {
            snprintf(s->output_warning, sizeof(s->output_warning), "%s missing: system output", label);
        } else if (strcmp(s->output_route, "unsupported") == 0) {
            copy_str(s->output_warning, sizeof(s->output_warning), "Output choice unsupported");
        } else {
            s->output_warning[0] = '\0';
        }
    }

    if (was_active && !mzt_ipc_has_active_track(s)) {
        clear_active_details(c);
        if (!track_changed) s->current_track_gen++;
        ++s->current_artwork_generation;
    }

    if (track_changed || art_version_changed || cf_artwork || cf_duration || audio_ctrl_changed) {
        if (cf_artwork) s->artwork_push_rev++;
        s->state_version++;
    }
}

static void apply_status_obj(mzt_ipc *c, const mzt_json *status_obj) {
    apply_status_obj_ex(c, status_obj, NULL);
}

double mzt_ipc_interpolated_elapsed_sec(const mzt_ipc_state *st, double now_ms) {
    if (st == NULL) return 0.0;
    if (!st->has_timebase) return st->elapsed_sec;

    double pos_ms = (double)st->tb_position_ms;
    if (st->is_playing && strcasecmp(st->tb_state, "playing") == 0) {
        double anchor_ms = st->tb_received_local_ms;
        if (st->tb_monotonic_at_ms > 0) {
            double mono_ms = (double)st->tb_monotonic_at_ms;
            double ref_ms = st->tb_received_local_ms > 0.0 ? st->tb_received_local_ms : now_ms;
            if (fabs(ref_ms - mono_ms) <= 60000.0) {
                anchor_ms = mono_ms;
            }
        }
        double dt_ms = now_ms - anchor_ms;
        if (dt_ms < 0.0) dt_ms = 0.0;
        if (dt_ms > 600000.0) dt_ms = 600000.0;
        double rate = st->tb_rate > 0.0 ? st->tb_rate : 1.0;
        pos_ms += dt_ms * rate;
    }
    if (pos_ms < 0.0) pos_ms = 0.0;
    double dur_ms = st->tb_duration_ms > 0 ? (double)st->tb_duration_ms : st->duration_sec * 1000.0;
    if (dur_ms > 0.0 && pos_ms > dur_ms) pos_ms = dur_ms;
    return pos_ms / 1000.0;
}

static void apply_radio_reasons(mzt_ipc_state *s, const mzt_json *msg) {
    const mzt_json *picks = mzt_json_get(msg, "picks");
    size_t count = mzt_json_len(picks);
    mzt_radio_reason *reasons = count > 0U ? calloc(count, sizeof(*reasons)) : NULL;
    if (count > 0U && reasons == NULL) return;
    free(s->radio_reasons);
    s->radio_reasons = reasons;
    s->radio_reason_count = count;
    for (size_t i = 0U; i < count; ++i) {
        const mzt_json *pick = mzt_json_at(picks, i);
        const mzt_json *portable = mzt_json_get(pick, "portable");
        copy_str(reasons[i].occurrence_id, sizeof(reasons[i].occurrence_id),
                 mzt_json_str(mzt_json_get(portable, "occurrence_id"), ""));
        copy_str(reasons[i].path, sizeof(reasons[i].path), mzt_json_str(mzt_json_get(pick, "path"), ""));
        copy_str(reasons[i].sentence, sizeof(reasons[i].sentence), mzt_json_str(mzt_json_get(pick, "sentence"), ""));
        copy_str(reasons[i].breakdown, sizeof(reasons[i].breakdown),
                 mzt_json_str(mzt_json_get(pick, "breakdown"), ""));
    }
}

static void bind_queue_slice(mzt_ipc_state *s, uint64_t revision) {
    s->queue_slice_revision = revision;
    s->queue_slice_connection = s->connection_generation;
    s->queue_slice_incarnation = s->incarnation;
    copy_str(s->queue_slice_store, sizeof s->queue_slice_store, s->store_generation);
}

static void apply_queue_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const mzt_json *tracks = mzt_json_get(msg, "tracks");
    bool has_tracks = tracks != NULL && tracks->type == MZT_JSON_ARRAY;
    uint64_t revision = mzt_json_u64(mzt_json_get(msg, "revision"),
        mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision));
    if (has_tracks && mzt_queue_slice_owned(s) && revision < s->queue_revision) {
        c->queue_refresh_needed = true;
        return;
    }
    parse_dynamic_queue_fields(s, msg);
    if (mzt_json_get(msg, "queue_is_playlist_sourced") != NULL) {
        s->queue_is_playlist_sourced = mzt_json_bool(mzt_json_get(msg, "queue_is_playlist_sourced"), false);
    }
    if (!has_tracks) return;
    if (mzt_json_u64(mzt_json_get(msg, "effect_watermark"), s->effect_watermark) >= s->effect_watermark) {
        if (mzt_json_get(msg, "index") != NULL) {
            s->current_index = (int)mzt_json_i64(mzt_json_get(msg, "index"), s->current_index);
        }
        const mzt_json *boundary = mzt_json_get(msg, "play_next_insert_index");
        if (boundary != NULL) {
            s->play_next_insert_index = (int)mzt_json_i64(boundary, -1);
            s->play_next_boundary_known = true;
        }
    }
    s->queue_revision = revision;

    size_t count = mzt_json_len(tracks);
    if (count > s->queue_cap) {
        size_t ncap = count < 64U ? 64U : count;
        mzt_track *nt = (mzt_track *)realloc(s->queue_items, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->queue_items = nt;
        s->queue_cap = ncap;
    }

    const mzt_json *j_off = mzt_json_get(msg, "offset");
    const mzt_json *j_tot = mzt_json_get(msg, "total");
    if (j_tot == NULL) j_tot = mzt_json_get(msg, "total_count");
    if (j_tot == NULL) j_tot = mzt_json_get(msg, "queue_size");
    const mzt_json *j_sliced = mzt_json_get(msg, "sliced");

    int slice_off = 0;
    int total = (int)count;
    bool sliced = false;
    if ((j_sliced != NULL && mzt_json_bool(j_sliced, false)) ||
        (j_tot != NULL && j_tot->type == MZT_JSON_NUMBER) ||
        (j_off != NULL && j_off->type == MZT_JSON_NUMBER)) {
        slice_off = (int)mzt_json_i64(j_off, 0);
        if (slice_off < 0) slice_off = 0;
        total = (int)mzt_json_i64(j_tot, (int64_t)(slice_off + (int)count));
        if (total < slice_off + (int)count) total = slice_off + (int)count;
        sliced = true;
    }

    size_t prev_queue_count = s->queue_count;
    s->server_sliced_queue = sliced;
    s->queue_slice_offset = slice_off;
    bind_queue_slice(s, revision);
    s->queue_total = total;
    s->queue_count = count;

    bool any_art_meta_changed = false;
    for (size_t i = 0; i < count; ++i) {
        mzt_track prev_tr;
        bool had_prev = (i < prev_queue_count);
        if (had_prev) prev_tr = s->queue_items[i];
        parse_track_obj(mzt_json_at(tracks, i), slice_off + (int)i, &s->queue_items[i]);
        const mzt_track *cur_tr = &s->queue_items[i];
        if (!had_prev ||
            strcmp(prev_tr.path, cur_tr->path) != 0 ||
            strcmp(prev_tr.artwork_key, cur_tr->artwork_key) != 0 ||
            strcmp(prev_tr.ext_id, cur_tr->ext_id) != 0 ||
            strcmp(prev_tr.ext_connection_id, cur_tr->ext_connection_id) != 0 ||
            strcmp(prev_tr.ext_artwork_sha256, cur_tr->ext_artwork_sha256) != 0 ||
            strcmp(prev_tr.ext_artwork_ref, cur_tr->ext_artwork_ref) != 0 ||
            strcmp(prev_tr.recording_id, cur_tr->recording_id) != 0 ||
            strcmp(prev_tr.release_id, cur_tr->release_id) != 0 ||
            strcmp(prev_tr.listing_id, cur_tr->listing_id) != 0) {
            any_art_meta_changed = true;
        }
        if (cur_tr->index == s->current_index && cur_tr->occurrence_id[0] != '\0') {
            copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), cur_tr->occurrence_id);
        }
    }
    if (any_art_meta_changed) {
        for (size_t i = 0U; i < s->art_cache_count; ++i) {
            mzt_art_entry *e = &s->art_cache[i];
            if (e->occupied && e->status == MZT_ART_TRANSIENT_MISS) {
                e->transient_retries = 0U;
                e->next_retry_ms = 0.0;
            }
        }
    }
    s->initial_queue_done = true;
}

static void free_search_hit_spans(mzt_search_hit *hit) {
    if (hit == NULL) return;
    free(hit->title_spans);
    free(hit->artist_spans);
    free(hit->album_spans);
    free(hit->path_spans);
    hit->title_spans = NULL;
    hit->title_span_count = 0;
    hit->artist_spans = NULL;
    hit->artist_span_count = 0;
    hit->album_spans = NULL;
    hit->album_span_count = 0;
    hit->path_spans = NULL;
    hit->path_span_count = 0;
}

static void clear_search_hits(mzt_ipc_state *s) {
    if (s == NULL) return;
    for (size_t i = 0U; i < s->search_hit_count; ++i) {
        free_search_hit_spans(&s->search_hits[i]);
    }
    s->search_hit_count = 0U;
    s->search_count = 0U;
    s->search_has_more = false;
}

static int parse_span_array_alloc(const mzt_json *arr, mzt_span **out_spans) {
    *out_spans = NULL;
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) return 0;
    size_t n = mzt_json_len(arr);
    if (n == 0U) return 0;
    mzt_span *buf = (mzt_span *)malloc(n * sizeof(*buf));
    if (buf == NULL) return 0;
    int out_n = 0;
    for (size_t i = 0U; i < n; ++i) {
        const mzt_json *pair = mzt_json_at(arr, i);
        if (pair == NULL || pair->type != MZT_JSON_ARRAY || mzt_json_len(pair) < 2U) continue;
        int64_t a = mzt_json_i64(mzt_json_at(pair, 0U), -1);
        int64_t b = mzt_json_i64(mzt_json_at(pair, 1U), -1);
        if (a < 0 || b <= a || b > (int64_t)UINT32_MAX) continue;
        buf[out_n].start = (uint32_t)a;
        buf[out_n].end = (uint32_t)b;
        out_n++;
    }
    if (out_n == 0) {
        free(buf);
        return 0;
    }
    *out_spans = buf;
    return out_n;
}

static void apply_search_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->search_pending = false;
    clear_search_hits(s);
    const mzt_json *results = mzt_json_get(msg, "results");
    if (results == NULL || results->type != MZT_JSON_ARRAY) {
        return;
    }
    size_t count = mzt_json_len(results);
    if (count > s->search_cap) {
        size_t ncap = count < 32U ? 32U : count;
        mzt_track *nt = (mzt_track *)realloc(s->search_items, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->search_items = nt;
        s->search_cap = ncap;
    }
    s->search_count = count;
    for (size_t i = 0; i < count; ++i) {
        parse_track_obj(mzt_json_at(results, i), (int)i, &s->search_items[i]);
    }
}

static void apply_search_v2_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->search_pending = false;
    s->search_query_id = mzt_json_u64(mzt_json_get(msg, "query_id"), s->search_query_id);
    copy_str(s->search_index_state, sizeof(s->search_index_state),
             mzt_json_str(mzt_json_get(msg, "index_state"), s->search_index_state));
    s->search_indexed_tracks = (int)mzt_json_i64(mzt_json_get(msg, "indexed_tracks"), 0);
    s->search_total_matches = (int)mzt_json_i64(mzt_json_get(msg, "total_matches"), 0);
    s->search_hidden_count = (int)mzt_json_i64(mzt_json_get(msg, "hidden_matches"),
                             mzt_json_i64(mzt_json_get(msg, "hidden_count"),
                             mzt_json_i64(mzt_json_get(msg, "excluded_count"), 0)));

    const mzt_json *timing = mzt_json_get(msg, "timing_us");
    if (timing != NULL && timing->type == MZT_JSON_OBJECT) {
        s->search_parse_us = mzt_json_i64(mzt_json_get(timing, "parse_us"), 0);
        s->search_match_us = mzt_json_i64(mzt_json_get(timing, "match_us"), 0);
        s->search_spans_us = mzt_json_i64(mzt_json_get(timing, "spans_us"), 0);
        s->search_total_us = mzt_json_i64(mzt_json_get(timing, "total_us"), 0);
        s->search_narrowing_hit = mzt_json_bool(mzt_json_get(timing, "narrowing_cache_hit"), false);
    }

    bool append = (pr != NULL && pr->req_offset > 0);
    const mzt_json *results = mzt_json_get(msg, "results");
    if (results == NULL || results->type != MZT_JSON_ARRAY) {
        if (!append) clear_search_hits(s);
        else s->search_has_more = false;
        return;
    }

    size_t count = mzt_json_len(results);
    size_t base = 0U;
    if (append) {
        if ((size_t)pr->req_offset != s->search_hit_count) {
            return;
        }
        base = s->search_hit_count;
    } else {
        clear_search_hits(s);
    }

    size_t need = base + count;
    if (need > s->search_hit_cap) {
        size_t ncap = need < 64U ? 64U : need;
        if (ncap < s->search_hit_cap * 2U) ncap = s->search_hit_cap * 2U;
        mzt_search_hit *nh = (mzt_search_hit *)realloc(s->search_hits, ncap * sizeof(*nh));
        if (nh == NULL) return;
        s->search_hits = nh;
        s->search_hit_cap = ncap;
    }
    if (need > s->search_cap) {
        size_t ncap = need < 64U ? 64U : need;
        if (ncap < s->search_cap * 2U) ncap = s->search_cap * 2U;
        mzt_track *nt = (mzt_track *)realloc(s->search_items, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->search_items = nt;
        s->search_cap = ncap;
    }

    for (size_t i = 0U; i < count; ++i) {
        const mzt_json *item = mzt_json_at(results, i);
        mzt_search_hit *hit = &s->search_hits[base + i];
        memset(hit, 0, sizeof(*hit));
        hit->score = mzt_json_num(mzt_json_get(item, "score"), 0.0);
        const mzt_json *tr = mzt_json_get(item, "track");
        parse_track_obj(tr != NULL ? tr : item, (int)(base + i), &hit->track);
        const mzt_json *spans = mzt_json_get(item, "spans");
        if (spans != NULL && spans->type == MZT_JSON_OBJECT) {
            hit->title_span_count = parse_span_array_alloc(mzt_json_get(spans, "title"),
                                                           &hit->title_spans);
            hit->artist_span_count = parse_span_array_alloc(mzt_json_get(spans, "artist"),
                                                            &hit->artist_spans);
            hit->album_span_count = parse_span_array_alloc(mzt_json_get(spans, "album"),
                                                           &hit->album_spans);
            hit->path_span_count = parse_span_array_alloc(mzt_json_get(spans, "path"),
                                                          &hit->path_spans);
        }
        s->search_items[base + i] = hit->track;
    }
    s->search_hit_count = need;
    s->search_count = need;
    s->search_has_more = mzt_json_bool(mzt_json_get(msg, "has_more"),
                                       (int)s->search_hit_count < s->search_total_matches);
}

static void apply_lib_artists_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->lib_artists_loading = false;
    s->lib_revision = mzt_json_u64(mzt_json_get(msg, "revision"), s->lib_revision);
    s->lib_artist_total = (int)mzt_json_i64(mzt_json_get(msg, "total_count"), 0);
    const mzt_json *arr = mzt_json_get(msg, "artists");
    bool append = (pr != NULL && pr->req_offset > 0);
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        if (!append) s->lib_artist_count = 0U;
        s->lib_artists_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    size_t base = 0U;
    if (append) {
        if ((size_t)pr->req_offset != s->lib_artist_count) {
            s->lib_artists_loaded = true;
            return;
        }
        base = s->lib_artist_count;
    }
    size_t need = base + n;
    if (need > s->lib_artist_cap) {
        size_t ncap = need < 64U ? 64U : need;
        mzt_lib_artist *na = (mzt_lib_artist *)realloc(s->lib_artists, ncap * sizeof(*na));
        if (na == NULL) return;
        s->lib_artists = na;
        s->lib_artist_cap = ncap;
    }
    s->lib_artist_count = need;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_lib_artist *dst = &s->lib_artists[base + i];
        memset(dst, 0, sizeof(*dst));
        dst->id = mzt_json_i64(mzt_json_get(it, "id"), 0);
        copy_str(dst->name, sizeof(dst->name), mzt_json_str(mzt_json_get(it, "name"), ""));
        copy_str(dst->selection_key, sizeof(dst->selection_key),
                 mzt_json_str(mzt_json_get(it, "selection_key"), dst->name));
        copy_str(dst->sort_name, sizeof(dst->sort_name),
                 mzt_json_str(mzt_json_get(it, "sort_name"), dst->name));
        dst->album_count = (int)mzt_json_i64(mzt_json_get(it, "album_count"), 0);
    }
    s->lib_artists_loaded = true;
}

static void apply_lib_albums_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->lib_albums_loading = false;
    s->lib_revision = mzt_json_u64(mzt_json_get(msg, "revision"), s->lib_revision);
    s->lib_album_total = (int)mzt_json_i64(mzt_json_get(msg, "total_count"), 0);
    const mzt_json *arr = mzt_json_get(msg, "albums");
    bool append = (pr != NULL && pr->req_offset > 0);
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        if (!append) s->lib_album_count = 0U;
        s->lib_albums_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    size_t base = 0U;
    if (append) {
        if ((size_t)pr->req_offset != s->lib_album_count) {
            s->lib_albums_loaded = true;
            return;
        }
        base = s->lib_album_count;
    }
    size_t need = base + n;
    if (need > s->lib_album_cap) {
        size_t ncap = need < 64U ? 64U : need;
        mzt_lib_album *na = (mzt_lib_album *)realloc(s->lib_albums, ncap * sizeof(*na));
        if (na == NULL) return;
        s->lib_albums = na;
        s->lib_album_cap = ncap;
    }
    const uint64_t revision = mzt_json_u64(mzt_json_get(msg, "revision"), 0);
    s->lib_album_revision = !append || revision == s->lib_album_revision ? revision : 0;
    s->playlist_editions = mzt_json_bool(mzt_json_get(msg, "playlist_editions"), false);
    s->lib_album_count = need;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_lib_album *dst = &s->lib_albums[base + i];
        memset(dst, 0, sizeof(*dst));
        dst->id = mzt_json_i64(mzt_json_get(it, "id"), 0);
        copy_str(dst->title, sizeof(dst->title), mzt_json_str(mzt_json_get(it, "title"), ""));
        const mzt_json *key = mzt_json_get(it, "selection_key");
        const mzt_json *artist = mzt_json_get(it, "album_artist");
        const char *value = mzt_json_str(key, "");
        dst->invalid_playlist_key = !value[0] || strlen(value) != mzt_json_len(key) ||
            strlen(value) >= sizeof(dst->selection_key) || mzt_json_len(artist) >= sizeof(dst->album_artist) ||
            strlen(mzt_json_str(artist, "")) != mzt_json_len(artist);
        copy_str(dst->selection_key, sizeof(dst->selection_key), mzt_json_str(key, dst->title));
        copy_str(dst->album_artist, sizeof(dst->album_artist),
                 mzt_json_str(mzt_json_get(it, "album_artist"), ""));
        copy_str(dst->date, sizeof(dst->date), mzt_json_str(mzt_json_get(it, "date"), ""));
        copy_str(dst->original_date, sizeof(dst->original_date),
                 mzt_json_str(mzt_json_get(it, "original_date"), ""));
        copy_str(dst->representative_dir, sizeof(dst->representative_dir),
                 mzt_json_str(mzt_json_get(it, "representative_dir"), ""));
        copy_str(dst->representative_path, sizeof(dst->representative_path),
                 mzt_json_str(mzt_json_get(it, "representative_path"), ""));
        copy_str(dst->artwork_token, sizeof(dst->artwork_token),
                 mzt_json_str(mzt_json_get(it, "artwork_token"), ""));
        copy_str(dst->release_id, sizeof(dst->release_id),
                 mzt_json_str(mzt_json_get(it, "release_id"), ""));
        dst->track_count = (int)mzt_json_i64(mzt_json_get(it, "track_count"), 0);
        dst->effective_rating = parse_optional_rating(it, "effective_rating");
        dst->average_rating = parse_optional_rating(it, "average_rating");
        dst->has_user_rating = mzt_json_bool(mzt_json_get(it, "has_user_rating"), false);
    }
    s->lib_albums_loaded = true;
}

static void apply_lib_tracks_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->lib_tracks_loading = false;
    s->lib_revision = mzt_json_u64(mzt_json_get(msg, "revision"), s->lib_revision);
    s->lib_track_total = (int)mzt_json_i64(mzt_json_get(msg, "total_count"), 0);
    const mzt_json *arr = mzt_json_get(msg, "tracks");
    bool append = (pr != NULL && pr->req_offset > 0);
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        if (!append) s->lib_track_count = 0U;
        s->lib_tracks_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    if (!append && (mzt_json_num(mzt_json_get(msg, "offset"), -1) != 0 ||
                    mzt_json_num(mzt_json_get(msg, "total_count"), -1) < (double)n ||
                    (!n && s->lib_track_total != 0)))
        s->startup_reply_invalid = true;
    size_t base = 0U;
    if (append) {
        if ((size_t)pr->req_offset != s->lib_track_count) {
            s->lib_tracks_loaded = true;
            return;
        }
        base = s->lib_track_count;
    }
    size_t need = base + n;
    if (need > s->lib_track_cap) {
        size_t ncap = need < 128U ? 128U : need;
        mzt_track *nt = (mzt_track *)realloc(s->lib_tracks, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->lib_tracks = nt;
        s->lib_track_cap = ncap;
    }
    s->lib_track_count = need;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *track = mzt_json_at(arr, i);
        if (!track || track->type != MZT_JSON_OBJECT || !mzt_json_len(track)) s->startup_reply_invalid = true;
        parse_track_obj(track, (int)(base + i), &s->lib_tracks[base + i]);
    }
    s->lib_tracks_loaded = true;
    if (!append) s->lib_tracks_received = true;
}

static mzt_track_details *track_details_reply_owner(mzt_ipc *c, const pending_req *pr) {
    if (c->st.conn != MZT_CONN_CONNECTED || pr->aux_id == 0) return NULL;
    if (pr->kind == REQ_ACTIVE_TRACK_DETAILS && pr->aux_id == c->active_detail_serial &&
        mzt_ipc_has_active_track(&c->st) &&
        same_rate_target(pr->aux_key, pr->aux_str, c->st.current_path, c->st.current_ext_connection_id)) {
        return &c->st.active_details;
    }
    if (pr->kind == REQ_PROPERTIES_DETAILS && pr->aux_id == c->properties_detail_serial) {
        return &c->st.properties_details;
    }
    return NULL;
}

static void apply_track_details_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_track_details *d = track_details_reply_owner(c, pr);
    if (d == NULL) return;
    const mzt_json *tr = mzt_json_get(msg, "track");
    if (tr == NULL || tr->type != MZT_JSON_OBJECT ||
        !mzt_json_bool(mzt_json_get(msg, "found"), true)) {
        copy_str(d->error_message, sizeof(d->error_message), "Track details unavailable");
        return;
    }
    const char *path = mzt_json_str(mzt_json_get(tr, "path"),
                                    mzt_json_str(mzt_json_get(msg, "path"), ""));
    const char *conn = mzt_json_str(mzt_json_get(tr, "extension_connection_id"), "");
    if (!same_rate_target(path, conn, pr->aux_key, pr->aux_str)) {
        copy_str(d->error_message, sizeof(d->error_message), "Track details did not match the request");
        return;
    }
    d->loaded = true;
    copy_str(d->origin, sizeof(d->origin), mzt_json_str(mzt_json_get(msg, "origin"), "library"));
    const mzt_json *ext_info = mzt_json_get(msg, "extension");
    if (ext_info != NULL && ext_info->type == MZT_JSON_OBJECT) {
        copy_str(d->source_attribution, sizeof(d->source_attribution),
                 mzt_json_str(mzt_json_get(ext_info, "source_attribution"), ""));
        copy_str(d->provider, sizeof(d->provider), mzt_json_str(mzt_json_get(ext_info, "provider"), ""));
        copy_str(d->service, sizeof(d->service), mzt_json_str(mzt_json_get(ext_info, "service"), ""));
    }
    parse_track_obj(tr, 0, &d->track);
    copy_str(d->composer, sizeof(d->composer), mzt_json_str(mzt_json_get(tr, "composer"), ""));
    mzt_comment_assign_json(&d->comment, &d->comment_truncated, mzt_json_get(tr, "comment"));
    d->play_count = (int)mzt_json_i64(mzt_json_get(tr, "play_count"), 0);
    copy_str(d->path, sizeof(d->path), path);

    const mzt_json *audio = mzt_json_get(msg, "audio");
    if (audio != NULL && audio->type == MZT_JSON_OBJECT) {
        const char *codec = mzt_json_str(mzt_json_get(audio, "codec"), NULL);
        if (codec != NULL && codec[0] != '\0') copy_str(d->track.codec, sizeof(d->track.codec), codec);
        d->track.sample_rate_hz = (int)mzt_json_i64(mzt_json_get(audio, "sample_rate_hz"), d->track.sample_rate_hz);
        d->track.bitrate_kbps = (int)mzt_json_i64(mzt_json_get(audio, "bitrate_kbps"), d->track.bitrate_kbps);
        d->track.bit_depth = (int)mzt_json_i64(mzt_json_get(audio, "bit_depth"), d->track.bit_depth);
        d->channels = (int)mzt_json_i64(mzt_json_get(audio, "channels"), 0);
        d->file_size = mzt_json_i64(mzt_json_get(audio, "file_size"), d->track.file_size);
        double dur_ms = mzt_json_num(mzt_json_get(audio, "duration_ms"), 0.0);
        if (dur_ms > 0.0) d->track.duration_sec = dur_ms / 1000.0;
    }
    if (mzt_json_get(msg, "play_count") != NULL) {
        d->play_count = (int)mzt_json_i64(mzt_json_get(msg, "play_count"), d->play_count);
    }

    const mzt_json *genres = mzt_json_get(msg, "genres");
    if (genres != NULL && genres->type == MZT_JSON_ARRAY) {
        size_t ng = mzt_json_len(genres);
        size_t pos = 0U;
        for (size_t i = 0; i < ng && pos + 3U < sizeof(d->genres); ++i) {
            const char *g = mzt_json_str(mzt_json_at(genres, i), "");
            if (g[0] == '\0') continue;
            int w = snprintf(d->genres + pos, sizeof(d->genres) - pos, "%s%s", pos > 0U ? ", " : "", g);
            if (w > 0) pos += (size_t)w;
        }
    }

    const mzt_json *meta = mzt_json_get(msg, "metadata");
    const mzt_json *tags = (meta != NULL && meta->type == MZT_JSON_OBJECT)
        ? mzt_json_get(meta, "tags") : mzt_json_get(msg, "tags");
    if (tags != NULL && tags->type == MZT_JSON_OBJECT) {
        for (size_t i = 0U; i < tags->u.obj.len; ++i) {
            const char *tk = tags->u.obj.entries[i].key;
            const mzt_json *tv = tags->u.obj.entries[i].val;
            if (tk == NULL || tk[0] == '\0' || tv == NULL) continue;
            char vbuf[256] = "";
            if (tv->type == MZT_JSON_STRING) {
                copy_str(vbuf, sizeof(vbuf), mzt_json_str(tv, ""));
            } else if (tv->type == MZT_JSON_ARRAY) {
                size_t pos = 0U;
                size_t alen = mzt_json_len(tv);
                for (size_t j = 0U; j < alen && pos + 3U < sizeof(vbuf); ++j) {
                    const char *vs = mzt_json_str(mzt_json_at(tv, j), "");
                    if (vs[0] == '\0') continue;
                    int w = snprintf(vbuf + pos, sizeof(vbuf) - pos, "%s%s", pos > 0U ? ", " : "", vs);
                    if (w > 0) pos += (size_t)w;
                }
            }
            if (vbuf[0] == '\0') continue;
            if (strcasecmp(tk, "COMPOSER") == 0 && d->composer[0] == '\0') {
                copy_str(d->composer, sizeof(d->composer), vbuf);
            } else if (strcasecmp(tk, "COMMENT") == 0 && mzt_comment_str(d->comment)[0] == '\0' && !d->comment_truncated) {
                if (tv->type == MZT_JSON_STRING) {
                    mzt_comment_assign_json(&d->comment, &d->comment_truncated, tv);
                } else if (tv->type == MZT_JSON_ARRAY) {
                    mzt_comment_assign_tag_array(&d->comment, &d->comment_truncated, tv);
                }
            } else if (strcasecmp(tk, "GENRE") == 0 && d->genres[0] == '\0') {
                copy_str(d->genres, sizeof(d->genres), vbuf);
            }
            if (d->tag_count >= d->tag_cap) {
                size_t ncap = d->tag_cap == 0U ? 16U : d->tag_cap * 2U;
                mzt_tag_kv *nt = (mzt_tag_kv *)realloc(d->tags, ncap * sizeof(*nt));
                if (nt == NULL) break;
                d->tags = nt;
                d->tag_cap = ncap;
            }
            copy_str(d->tags[d->tag_count].key, sizeof(d->tags[d->tag_count].key), tk);
            copy_str(d->tags[d->tag_count].value, sizeof(d->tags[d->tag_count].value), vbuf);
            d->tag_count++;
        }
    }

    const mzt_json *rating = mzt_json_get(msg, "rating");
    if (rating != NULL && rating->type == MZT_JSON_OBJECT) {
        d->file_rating = parse_optional_rating(rating, "file_rating");
        d->effective_rating = parse_optional_rating(rating, "effective_rating");
        d->has_user_rating = mzt_json_bool(mzt_json_get(rating, "has_user_rating"), false);
    }
    copy_str(d->preference, sizeof(d->preference), mzt_json_str(mzt_json_get(msg, "preference"), ""));
    const mzt_json *flags = mzt_json_get(msg, "flags");
    if (flags != NULL && flags->type == MZT_JSON_OBJECT) {
        d->skip = mzt_json_bool(mzt_json_get(flags, "skip"), false);
        d->never_radio = mzt_json_bool(mzt_json_get(flags, "never_radio"), false);
        d->favorite = mzt_json_bool(mzt_json_get(flags, "favorite"),
                                    strcasecmp(d->preference, "like") == 0);
        d->no_learn = mzt_json_bool(mzt_json_get(flags, "no_learn"), false);
    }
}

static uint64_t art_hash_str(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; ++p) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static const char *art_norm_key(const char *raw, char buf[256]) {
    if (raw == NULL) return "";
    size_t len = strlen(raw);
    if (len < 256U) return raw;
    uint64_t h = art_hash_str(raw);
    memcpy(buf, raw, 238U);
    snprintf(buf + 238U, 18U, "#%016llx", (unsigned long long)h);
    return buf;
}

static void art_cid_hash_index_entry(mzt_ipc_state *s, size_t idx) {
    if (s == NULL || s->art_cid_hash == NULL || s->art_cid_hash_cap == 0U || idx >= s->art_cache_count) return;
    const mzt_art_entry *e = &s->art_cache[idx];
    if (!e->occupied || e->status != MZT_ART_READY || e->path[0] == '\0' || e->content_id[0] == '\0') return;
    size_t mask = s->art_cid_hash_cap - 1U;
    size_t pos = (size_t)(art_hash_str(e->content_id) & (uint64_t)mask);
    for (size_t step = 0U; step < s->art_cid_hash_cap; ++step) {
        int32_t cur = s->art_cid_hash[pos];
        if (cur < 0) {
            s->art_cid_hash[pos] = (int32_t)idx;
            return;
        }
        if ((size_t)cur < s->art_cache_count) {
            const mzt_art_entry *ce = &s->art_cache[cur];
            if (ce->occupied && strcmp(ce->content_id, e->content_id) == 0) {
                if (ce->status != MZT_ART_READY || ce->path[0] == '\0' ||
                    e->delivered_tier >= ce->delivered_tier) {
                    s->art_cid_hash[pos] = (int32_t)idx;
                }
                return;
            }
        }
        pos = (pos + 1U) & mask;
    }
}

static bool art_cache_rebuild_indices(mzt_ipc_state *s, size_t desired_hash_cap) {
    size_t hcap = 512U;
    while (hcap < desired_hash_cap) hcap *= 2U;
    if (hcap > (size_t)MZT_ART_CACHE_MAX_ENTRIES * 2U) {
        hcap = (size_t)MZT_ART_CACHE_MAX_ENTRIES * 2U;
    }
    int32_t *nh = (int32_t *)malloc(hcap * sizeof(*nh));
    int32_t *nc = (int32_t *)malloc(hcap * sizeof(*nc));
    if (nh == NULL || nc == NULL) {
        free(nh);
        free(nc);
        return false;
    }
    for (size_t i = 0U; i < hcap; ++i) {
        nh[i] = -1;
        nc[i] = -1;
    }
    free(s->art_hash);
    free(s->art_cid_hash);
    s->art_hash = nh;
    s->art_hash_cap = hcap;
    s->art_cid_hash = nc;
    s->art_cid_hash_cap = hcap;

    size_t mask = hcap - 1U;
    for (size_t i = 0U; i < s->art_cache_count; ++i) {
        if (!s->art_cache[i].occupied) continue;
        size_t pos = (size_t)(art_hash_str(s->art_cache[i].key) & (uint64_t)mask);
        while (s->art_hash[pos] >= 0) {
            pos = (pos + 1U) & mask;
        }
        s->art_hash[pos] = (int32_t)i;
        art_cid_hash_index_entry(s, i);
    }
    return true;
}

static int art_u64_cmp(const void *a, const void *b) {
    uint64_t ua = *(const uint64_t *)a;
    uint64_t ub = *(const uint64_t *)b;
    return (ua > ub) - (ua < ub);
}

static bool art_cache_evict_lru(mzt_ipc_state *s) {
    if (s == NULL || s->art_cache == NULL || s->art_cache_count == 0U) return false;
    size_t target_evict = s->art_cache_count / 8U;
    if (target_evict < 64U) target_evict = 64U;
    uint64_t *stamps = (uint64_t *)malloc(s->art_cache_count * sizeof(*stamps));
    if (stamps == NULL) return false;
    size_t n = 0U;
    for (size_t i = 0U; i < s->art_cache_count; ++i) {
        if (s->art_cache[i].occupied && s->art_cache[i].status != MZT_ART_PENDING) {
            stamps[n++] = s->art_cache[i].stamp;
        }
    }
    bool allow_pending = (n == 0U);
    if (allow_pending) {
        for (size_t i = 0U; i < s->art_cache_count; ++i) {
            if (s->art_cache[i].occupied) stamps[n++] = s->art_cache[i].stamp;
        }
    }
    if (n == 0U) {
        free(stamps);
        return false;
    }
    qsort(stamps, n, sizeof(*stamps), art_u64_cmp);
    size_t cut_idx = target_evict < n ? target_evict : (n / 2U);
    uint64_t cutoff = stamps[cut_idx];
    free(stamps);

    size_t w = 0U;
    size_t evicted = 0U;
    for (size_t i = 0U; i < s->art_cache_count; ++i) {
        mzt_art_entry *e = &s->art_cache[i];
        bool eligible = allow_pending || e->status != MZT_ART_PENDING;
        bool drop = (!e->occupied) ||
                    (evicted < target_evict && eligible && e->stamp <= cutoff);
        if (drop) {
            evicted++;
            continue;
        }
        if (w != i) s->art_cache[w] = *e;
        w++;
    }
    if (w < s->art_cache_count) {
        memset(&s->art_cache[w], 0, (s->art_cache_count - w) * sizeof(*s->art_cache));
    }
    s->art_cache_count = w;
    if (s->art_cache_count >= (size_t)MZT_ART_CACHE_MAX_ENTRIES) {
        (void)art_cache_rebuild_indices(s, s->art_cache_cap * 2U);
        return false;
    }
    return art_cache_rebuild_indices(s, s->art_cache_cap * 2U);
}

static bool art_cache_grow(mzt_ipc_state *s, size_t new_cap) {
    if (new_cap > (size_t)MZT_ART_CACHE_MAX_ENTRIES) new_cap = (size_t)MZT_ART_CACHE_MAX_ENTRIES;
    mzt_art_entry *nt = (mzt_art_entry *)realloc(s->art_cache, new_cap * sizeof(*nt));
    if (nt == NULL) return false;
    if (new_cap > s->art_cache_cap) {
        memset(nt + s->art_cache_cap, 0, (new_cap - s->art_cache_cap) * sizeof(*nt));
    }
    s->art_cache = nt;
    s->art_cache_cap = new_cap;
    return art_cache_rebuild_indices(s, new_cap * 2U);
}

static mzt_art_entry *art_cache_find_mut(mzt_ipc_state *s, const char *req_key) {
    if (s == NULL || s->art_cache == NULL || s->art_hash == NULL || s->art_hash_cap == 0U ||
        req_key == NULL || req_key[0] == '\0') {
        return NULL;
    }
    char kbuf[256];
    const char *nk = art_norm_key(req_key, kbuf);
    size_t mask = s->art_hash_cap - 1U;
    size_t pos = (size_t)(art_hash_str(nk) & (uint64_t)mask);
    for (size_t step = 0U; step < s->art_hash_cap; ++step) {
        int32_t idx = s->art_hash[pos];
        if (idx < 0) return NULL;
        if ((size_t)idx < s->art_cache_count) {
            mzt_art_entry *e = &s->art_cache[idx];
            if (e->occupied && strcmp(e->key, nk) == 0) return e;
        }
        pos = (pos + 1U) & mask;
    }
    return NULL;
}

static mzt_art_entry *art_cache_find_or_alloc(mzt_ipc_state *s, const char *req_key) {
    if (s == NULL || req_key == NULL || req_key[0] == '\0') return NULL;
    char kbuf[256];
    const char *nk = art_norm_key(req_key, kbuf);
    mzt_art_entry *existing = art_cache_find_mut(s, nk);
    if (existing != NULL) {
        existing->stamp = ++s->art_clock;
        return existing;
    }
    if (s->art_cache_count >= (size_t)MZT_ART_CACHE_MAX_ENTRIES) {
        if (!art_cache_evict_lru(s)) return NULL;
    }
    if (s->art_cache_cap == 0U) {
        if (!art_cache_grow(s, 256U)) return NULL;
    } else if (s->art_cache_count >= s->art_cache_cap) {
        size_t ncap = s->art_cache_cap * 2U;
        if (ncap > (size_t)MZT_ART_CACHE_MAX_ENTRIES) ncap = (size_t)MZT_ART_CACHE_MAX_ENTRIES;
        if (!art_cache_grow(s, ncap)) return NULL;
    } else if ((s->art_cache_count + 1U) * 10U >= s->art_hash_cap * 7U) {
        if (!art_cache_rebuild_indices(s, s->art_hash_cap * 2U)) return NULL;
    }
    if (s->art_cache_count >= s->art_cache_cap) return NULL;
    size_t idx = s->art_cache_count++;
    mzt_art_entry *e = &s->art_cache[idx];
    memset(e, 0, sizeof(*e));
    e->occupied = true;
    e->status = MZT_ART_NONE;
    e->avg_rgb = -1;
    e->palette_rgb = -1;
    e->stamp = ++s->art_clock;
    copy_str(e->key, sizeof(e->key), nk);

    size_t mask = s->art_hash_cap - 1U;
    size_t pos = (size_t)(art_hash_str(nk) & (uint64_t)mask);
    while (s->art_hash[pos] >= 0) {
        pos = (pos + 1U) & mask;
    }
    s->art_hash[pos] = (int32_t)idx;
    return e;
}

static int32_t parse_rgb_json(const mzt_json *v) {
    if (v == NULL) return -1;
    if (v->type == MZT_JSON_NUMBER) {
        int64_t n = mzt_json_i64(v, -1);
        return (n >= 0 && n <= 0xFFFFFFLL) ? (int32_t)n : -1;
    }
    if (v->type == MZT_JSON_STRING) {
        const char *s = mzt_json_str(v, "");
        if (s[0] == '#') s++;
        if (strlen(s) == 6U) {
            char *end = NULL;
            unsigned long val = strtoul(s, &end, 16);
            if (end == s + 6 && val <= 0xFFFFFFUL) return (int32_t)val;
        }
        return -1;
    }
    if (v->type == MZT_JSON_ARRAY && mzt_json_len(v) > 0U) {
        return parse_rgb_json(mzt_json_at(v, 0U));
    }
    if (v->type == MZT_JSON_OBJECT) {
        static const char *const fields[4] = {"avg_rgb", "dominant", "primary", "color"};
        for (size_t i = 0U; i < 4U; ++i) {
            int32_t c = parse_rgb_json(mzt_json_get(v, fields[i]));
            if (c >= 0) return c;
        }
    }
    return -1;
}

static int hex_nibble_val(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static bool parse_hex_bytes(const char *s, uint8_t *out, size_t max_bytes, size_t *out_len) {
    if (out_len != NULL) *out_len = 0U;
    if (s == NULL || out == NULL || max_bytes == 0U) return false;
    size_t slen = strlen(s);
    if (slen == 0U || (slen & 1U) != 0U) return false;
    size_t n = slen / 2U;
    if (n > max_bytes) return false;
    for (size_t i = 0U; i < n; ++i) {
        int hi = hex_nibble_val(s[i * 2U]);
        int lo = hex_nibble_val(s[i * 2U + 1U]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)(((unsigned int)hi << 4) | (unsigned int)lo);
    }
    if (out_len != NULL) *out_len = n;
    return true;
}

static int32_t parse_palette_json(const mzt_json *v) {
    if (v == NULL) return -1;
    if (v->type == MZT_JSON_STRING) {
        const char *s = mzt_json_str(v, "");
        uint8_t raw[48];
        size_t raw_len = 0U;
        if (parse_hex_bytes(s, raw, sizeof(raw), &raw_len)) {
            uint8_t r = 0U, g = 0U, b = 0U;
            if (mzt_palette1_dominant_rgb(raw, raw_len, &r, &g, &b)) {
                return ((int32_t)r << 16) | ((int32_t)g << 8) | (int32_t)b;
            }
        }
    }
    return parse_rgb_json(v);
}

static void parse_placeholder_json(const mzt_json *v, uint8_t out_bytes[48],
                                   uint8_t *out_len, int32_t *out_legacy_rgb) {
    if (out_len != NULL) *out_len = 0U;
    if (out_legacy_rgb != NULL) *out_legacy_rgb = -1;
    if (v == NULL) return;
    if (v->type == MZT_JSON_STRING) {
        const char *s = mzt_json_str(v, "");
        uint8_t raw[64];
        size_t raw_len = 0U;
        if (parse_hex_bytes(s, raw, sizeof(raw), &raw_len) &&
            raw_len >= 6U && raw_len <= 48U &&
            mzt_placeholder1_validate(raw, raw_len)) {
            if (out_bytes != NULL) memcpy(out_bytes, raw, raw_len);
            if (out_len != NULL) *out_len = (uint8_t)raw_len;
            return;
        }
    }
    if (out_legacy_rgb != NULL) *out_legacy_rgb = parse_rgb_json(v);
}

int mzt_artwork_canonical_tier(int phys_px, bool allow_1024) {
    if (phys_px <= 64) return 64;
    if (phys_px <= 128) return 128;
    if (phys_px <= 256) return 256;
    if (allow_1024 && phys_px > 512) return 1024;
    return 512;
}

static void note_artwork_file_change(mzt_ipc_state *s, const char *path, bool global) {
    uint64_t slot = ++s->artwork_invalidation_rev % 64ULL;
    copy_str(s->art_inval_ring[slot], sizeof(s->art_inval_ring[slot]), path);
    s->art_inval_is_global[slot] = global;
}

static double art_transient_backoff_ms(uint8_t retries) {
    if (retries <= 1U) return 5000.0;
    if (retries == 2U) return 15000.0;
    return 30000.0;
}

static bool art_cache_reset_all_transient(mzt_ipc_state *s) {
    if (s == NULL || s->art_cache == NULL) return false;
    bool any = false;
    for (size_t i = 0U; i < s->art_cache_count; ++i) {
        mzt_art_entry *e = &s->art_cache[i];
        if (e->occupied && e->status == MZT_ART_TRANSIENT_MISS) {
            e->transient_retries = 0U;
            e->next_retry_ms = 0.0;
            any = true;
        }
    }
    return any;
}

bool mzt_ipc_artwork_apply_result_ex(mzt_ipc *c, const char *req_key, const char *resolved_key,
                                     const char *status_str, bool hit, const char *path,
                                     int width, int height, const char *content_id,
                                     int delivered_tier, bool opaque, int32_t avg_rgb,
                                     double now_ms) {
    if (c == NULL || req_key == NULL || req_key[0] == '\0') return false;
    mzt_ipc_state *s = &c->st;
    mzt_art_entry *e = art_cache_find_or_alloc(s, req_key);
    if (e == NULL) return false;

    const char *rpath = path != NULL ? path : "";
    const char *rkey = resolved_key != NULL ? resolved_key : "";
    mzt_art_status st = MZT_ART_DEFINITIVE_MISS;
    if (status_str != NULL && status_str[0] != '\0') {
        if (strcasecmp(status_str, "ready") == 0) {
            st = (rpath[0] != '\0') ? MZT_ART_READY : MZT_ART_TRANSIENT_MISS;
        } else if (strcasecmp(status_str, "superseded") == 0) {
            st = MZT_ART_NONE;
        } else if (strcasecmp(status_str, "pending") == 0) {
            st = MZT_ART_PENDING;
        } else if (strcasecmp(status_str, "definitive_missing") == 0 ||
                   strcasecmp(status_str, "missing") == 0) {
            st = MZT_ART_DEFINITIVE_MISS;
        } else if (strcasecmp(status_str, "transient_missing") == 0) {
            st = MZT_ART_TRANSIENT_MISS;
        } else {
            st = (hit && rpath[0] != '\0') ? MZT_ART_READY : MZT_ART_DEFINITIVE_MISS;
        }
    } else {
        st = (hit && rpath[0] != '\0') ? MZT_ART_READY : MZT_ART_DEFINITIVE_MISS;
    }

    mzt_art_status prev_status = e->status;
    e->status = st;
    e->needs_recheck = false;
    if (st == MZT_ART_NONE) {
        /* Superseded: brief cooldown prevents 50 ms artwork-sync retry loops. */
        double ts = now_ms > 0.0 ? now_ms : ipc_now_ms();
        e->requested_tier = 0;
        e->damage_checked = false;
        e->transient_retries = 0U;
        e->last_check_ms = ts;
        e->next_retry_ms = ts + 500.0;
        e->pending_since_ms = 0.0;
        e->stamp = ++s->art_clock;
        return true;
    }
    e->width = (int16_t)(width > 32767 ? 32767 : (width < 0 ? 0 : width));
    e->height = (int16_t)(height > 32767 ? 32767 : (height < 0 ? 0 : height));
    e->last_check_ms = now_ms > 0.0 ? now_ms : ipc_now_ms();
    e->stamp = ++s->art_clock;
    if (rkey[0] != '\0') copy_str(e->resolved_key, sizeof(e->resolved_key), rkey);
    if (st == MZT_ART_READY) {
        if ((*e->content_id && strcmp(e->content_id, content_id ? content_id : "")) ||
            (*e->path && strcmp(e->path, rpath) && !*e->content_id)) {
            e->placeholder_len = 0;
            e->palette_rgb = -1;
        }
        if (!strcmp(e->path, rpath) && e->damage_checked) note_artwork_file_change(s, rpath, false);
        copy_str(e->path, sizeof(e->path), rpath);
        e->damage_checked = false;
        e->transient_retries = 0U;
        e->next_retry_ms = 0.0;
        e->pending_since_ms = 0.0;
        if (content_id != NULL && content_id[0] != '\0') {
            copy_str(e->content_id, sizeof(e->content_id), content_id);
        } else {
            e->content_id[0] = '\0';
        }
        int eff_tier = delivered_tier;
        if (eff_tier <= 0 && (width > 0 || height > 0)) {
            int max_dim = width > height ? width : height;
            eff_tier = mzt_artwork_canonical_tier(max_dim, true);
        }
        e->delivered_tier = (int16_t)(eff_tier > 32767 ? 32767 : (eff_tier < 0 ? 0 : eff_tier));
        e->opaque = opaque;
        e->avg_rgb = (avg_rgb >= 0 && avg_rgb <= 0xFFFFFF) ? avg_rgb : -1;
        art_cid_hash_index_entry(s, (size_t)(e - s->art_cache));
    } else if (st == MZT_ART_PENDING) {
        if (prev_status != MZT_ART_PENDING || e->pending_since_ms <= 0.0) {
            e->pending_since_ms = e->last_check_ms;
        }
        if (avg_rgb >= 0 && avg_rgb <= 0xFFFFFF) e->avg_rgb = avg_rgb;
    } else if (st == MZT_ART_TRANSIENT_MISS) {
        if (e->transient_retries < 6U) e->transient_retries++;
        e->next_retry_ms = e->last_check_ms + art_transient_backoff_ms(e->transient_retries);
        e->pending_since_ms = 0.0;
        e->damage_checked = false;
        if (e->path[0] != '\0' && access(e->path, R_OK) != 0) {
            e->path[0] = '\0';
            e->content_id[0] = '\0';
            e->delivered_tier = 0;
            e->requested_tier = 0;
            e->opaque = false;
            e->avg_rgb = -1;
            e->palette_rgb = -1;
            e->placeholder_len = 0U;
        }
    } else {
        e->transient_retries = 0U;
        e->next_retry_ms = 0.0;
        e->pending_since_ms = 0.0;
        e->path[0] = '\0';
        e->content_id[0] = '\0';
        e->delivered_tier = 0;
        e->requested_tier = 0;
        e->opaque = false;
        e->avg_rgb = -1;
        e->palette_rgb = -1;
        e->placeholder_len = 0U;
    }
    return true;
}

bool mzt_ipc_artwork_apply_result(mzt_ipc *c, const char *req_key, const char *resolved_key,
                                  const char *status_str, bool hit, const char *png_path,
                                  int width, int height, double now_ms) {
    return mzt_ipc_artwork_apply_result_ex(c, req_key, resolved_key, status_str, hit, png_path,
                                           width, height, NULL, 0, false, -1, now_ms);
}

bool mzt_ipc_artwork_handle_enoent(mzt_ipc *c, const char *path) {
    if (c == NULL || path == NULL || path[0] == '\0') return false;
    mzt_ipc_state *s = &c->st;
    bool matched = false;
    char saved_path[PATH_MAX];
    copy_str(saved_path, sizeof(saved_path), path);
    path = saved_path;

    if (s->current_artwork_path[0] != '\0' && strcmp(s->current_artwork_path, path) == 0) {
        s->current_artwork_path[0] = '\0';
        s->current_artwork_needs_recheck = false;
        matched = true;
    }

    for (size_t i = 0U; i < s->art_cache_cap; ++i) {
        mzt_art_entry *e = &s->art_cache[i];
        if (!e->occupied || e->path[0] == '\0' || strcmp(e->path, path) != 0) continue;
        if (e->status == MZT_ART_PENDING) {
            e->path[0] = '\0';
            e->delivered_tier = 0;
            e->content_id[0] = '\0';
            e->opaque = false;
            e->avg_rgb = -1;
            matched = true;
            continue;
        }
        e->status = MZT_ART_NONE;
        e->path[0] = '\0';
        e->content_id[0] = '\0';
        e->width = 0;
        e->height = 0;
        e->delivered_tier = 0;
        e->requested_tier = 0;
        e->opaque = false;
        e->avg_rgb = -1;
        e->damage_checked = false;
        e->needs_recheck = false;
        e->transient_retries = 0U;
        e->last_check_ms = 0.0;
        e->next_retry_ms = 0.0;
        e->pending_since_ms = 0.0;
        e->stamp = ++s->art_clock;
        matched = true;
    }

    if (matched) {
        s->state_version++;
    }
    return matched;
}

bool mzt_ipc_artwork_handle_update(mzt_ipc *c, const char *cache_key, const char *path,
                                   bool invalidated) {
    if (c == NULL) return false;
    mzt_ipc_state *s = &c->st;
    const char *ck = cache_key != NULL ? cache_key : "";
    const char *ap = path != NULL ? path : "";
    const bool global = invalidated && ck[0] == '\0' && ap[0] == '\0';
    bool matched_any = false;
    /* A broadcast identifies a cached file, not a consumer. It can
     * invalidate a binding but cannot authorize pixels for a different one. */
    if (global || (ck[0] != '\0' && strcmp(s->current_artwork_key, ck) == 0) ||
        (ap[0] != '\0' && strcmp(s->current_artwork_path, ap) == 0)) {
        if (invalidated || (*ap && strcmp(s->current_artwork_path, ap)))
            s->current_artwork_needs_recheck = true;
        matched_any = true;
    }

    for (size_t i = 0U; i < s->art_cache_cap; ++i) {
        mzt_art_entry *e = &s->art_cache[i];
        if (!e->occupied) continue;
        bool match = global || (ck[0] != '\0' &&
                      (strcmp(e->key, ck) == 0 || strcmp(e->resolved_key, ck) == 0)) ||
                     (ap[0] != '\0' && strcmp(e->path, ap) == 0);
        if (!match) continue;
        matched_any = true;
        if (invalidated || (*ap && strcmp(e->path, ap))) {
            e->needs_recheck = true;
            e->damage_checked = false;
            e->transient_retries = 0U;
            e->next_retry_ms = 0.0;
            if (e->status == MZT_ART_PENDING) {
                e->status = MZT_ART_NONE;
                e->pending_since_ms = 0.0;
                e->requested_tier = 0;
            }
        }
        e->stamp = ++s->art_clock;
    }

    if (global) note_artwork_file_change(s, ap, true);
    s->artwork_push_rev++;
    s->state_version++;
    return matched_any;
}

void mzt_ipc_artwork_mark_damage_checked(mzt_ipc *c, const char *req_key, double now_ms) {
    if (c == NULL || req_key == NULL || req_key[0] == '\0') return;
    mzt_art_entry *e = art_cache_find_mut(&c->st, req_key);
    if (e != NULL) {
        if (e->status == MZT_ART_READY || e->status == MZT_ART_DEFINITIVE_MISS) {
            e->damage_checked = true;
        }
        e->last_check_ms = now_ms > 0.0 ? now_ms : ipc_now_ms();
    }
}

bool mzt_ipc_artwork_needs_recheck(const mzt_art_entry *e, double now_ms, bool extensions_ready_changed) {
    if (e == NULL || !e->occupied) return false;
    if (e->needs_recheck) return true;
    if (e->status == MZT_ART_PENDING) {
        if (e->pending_since_ms > 0.0 && (now_ms - e->pending_since_ms) >= MZT_ART_PENDING_DEADLINE_MS) {
            return true;
        }
        return false;
    }
    if (e->status == MZT_ART_READY) {
        if (e->damage_checked) return false;
        return (e->path[0] == '\0' || access(e->path, R_OK) != 0);
    }
    if (e->status == MZT_ART_TRANSIENT_MISS) {
        if (extensions_ready_changed) return true;
        double deadline = e->next_retry_ms > 0.0 ? e->next_retry_ms : (e->last_check_ms + 5000.0);
        return now_ms >= deadline;
    }
    return false;
}

static void apply_artwork_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg, bool ok) {
    if (pr->kind == REQ_ARTWORK_CURRENT) {
        if (c->art_current_inflight > 0) c->art_current_inflight--;
    } else {
        if (c->art_inflight > 0) c->art_inflight--;
    }
    mzt_ipc_state *s = &c->st;
    bool hit = ok && mzt_json_bool(mzt_json_get(msg, "hit"), false);
    const char *rkey = ok ? mzt_json_str(mzt_json_get(msg, "key"), "") : "";
    const char *rpath = ok ? mzt_json_str(mzt_json_get(msg, "path"), "") : "";
    const char *st_str = ok ? mzt_json_str(mzt_json_get(msg, "status"), "") : "transient_missing";
    const char *cid = ok ? mzt_json_str(mzt_json_get(msg, "content_id"), "") : "";
    int rw = ok ? (int)mzt_json_i64(mzt_json_get(msg, "width"), 0) : 0;
    int rh = ok ? (int)mzt_json_i64(mzt_json_get(msg, "height"), 0) : 0;
    int rtier = ok ? (int)mzt_json_i64(mzt_json_get(msg, "tier"), 0) : 0;
    bool ropaque = ok && mzt_json_bool(mzt_json_get(msg, "opaque"), false);
    int32_t ravg_rgb = -1;
    int32_t rpal_rgb = -1;
    uint8_t rph_bytes[48];
    uint8_t rph_len = 0U;
    int32_t rph_rgb = -1;
    if (ok) {
        ravg_rgb = parse_rgb_json(mzt_json_get(msg, "avg_rgb"));
        rpal_rgb = parse_palette_json(mzt_json_get(msg, "palette"));
        parse_placeholder_json(mzt_json_get(msg, "placeholder"), rph_bytes, &rph_len, &rph_rgb);
        if (ravg_rgb < 0 && rph_rgb >= 0) ravg_rgb = rph_rgb;
        if (rpal_rgb < 0 && rph_rgb >= 0) rpal_rgb = rph_rgb;
    }
    double now = ipc_now_ms();

    mzt_art_entry *e = art_cache_find_mut(s, pr->aux_key);
    const bool current = pr->kind == REQ_ARTWORK_CURRENT
        && (uint64_t)pr->aux_id == s->current_track_gen;
    if ((pr->kind == REQ_ARTWORK_CURRENT && !current) || !e || e->request_generation != pr->req_id)
        return;
    if (!ok) {
        if (e != NULL) {
            e->needs_recheck = false;
            e->damage_checked = false;
        }
        if (current) {
            s->current_artwork_needs_recheck = false;
        }
    } else if (e != NULL && e->needs_recheck) {
        /* Keep the result preceding the invalidation while a fresh request is scheduled. */
        e->status = e->path[0] != '\0' ? MZT_ART_READY : MZT_ART_NONE;
        return;
    }

    bool known_path = e != NULL && strcmp(e->path, rpath) == 0;
    bool applied = mzt_ipc_artwork_apply_result_ex(c, pr->aux_key, rkey, st_str, hit, rpath, rw, rh,
                                                   cid, rtier, ropaque, ravg_rgb, now);
    if (applied) {
        e = art_cache_find_mut(s, pr->aux_key);
        if (e != NULL) {
            if (rpal_rgb >= 0) e->palette_rgb = rpal_rgb;
            if (rph_len > 0U) {
                memcpy(e->placeholder_bytes, rph_bytes, rph_len);
                e->placeholder_len = rph_len;
            }
        }
    }
    if (!ok && applied) {
        e = art_cache_find_mut(s, pr->aux_key);
        if (e != NULL) {
            e->needs_recheck = false;
            e->damage_checked = false;
        }
    }
    if (current && applied && !s->current_artwork_needs_recheck) {
        e = art_cache_find_mut(s, pr->aux_key);
        if (e->status == MZT_ART_READY) {
            if (!known_path && strcmp(s->current_artwork_path, rpath) == 0) {
                note_artwork_file_change(s, rpath, false);
            }
            if (rkey[0] != '\0') copy_str(s->current_artwork_key, sizeof(s->current_artwork_key), rkey);
            copy_str(s->current_artwork_path, sizeof(s->current_artwork_path), rpath);
        } else if (e->status == MZT_ART_DEFINITIVE_MISS ||
                   (s->current_artwork_path[0] != '\0' && access(s->current_artwork_path, R_OK) != 0)) {
            s->current_artwork_path[0] = '\0';
        }
    }
    if (c->verbose) {
        ipc_vlog(c, "artwork: key=%s status=%s hit=%d (%dx%d)",
                 pr->aux_key[0] != '\0' ? pr->aux_key : (rkey[0] != '\0' ? rkey : "current"),
                 st_str[0] != '\0' ? st_str : (hit ? "ready" : "miss"),
                 hit ? 1 : 0, rw, rh);
    }
}

/* Each opaque sync key has a generation and an exact cache key. Withdrawn
 * local misses still receive directory changes, but never accept pixels. */
static mzt_art_entry *artwork_wire_entry(mzt_ipc_state *s, const char *wire) {
    char *end = NULL;
    uint64_t generation = strtoull(wire, &end, 10);
    if (!generation || *end != ':') return NULL;
    mzt_art_entry *e = art_cache_find_mut(s, end + 1);
    if (!e || !e->sync_epoch || e->request_generation != generation ||
        (!strcmp(e->key, "__current__") && e->current_generation != s->current_artwork_generation))
        return NULL;
    return e;
}

static bool apply_local_artwork_changes(mzt_ipc_state *s, const mzt_json *keys) {
    if (!keys || keys->type != MZT_JSON_ARRAY) return false;
    bool changed = false;
    for (size_t i = 0; i < mzt_json_len(keys); ++i) {
        mzt_art_entry *e = artwork_wire_entry(s, mzt_json_str(mzt_json_at(keys, i), ""));
        if (!e || !e->local_source) continue;
        /* The runtime already dirtied the source. Let a normal lookup share
         * worker validation across siblings and retain pixels until settled. */
        e->status = MZT_ART_NONE;
        e->request_generation = 0;
        e->requested_tier = 0;
        e->pending_since_ms = 0;
        e->transient_retries = 0;
        e->next_retry_ms = 0;
        e->damage_checked = false;
        changed = true;
    }
    if (changed) {
        ++s->artwork_push_rev;
        ++s->state_version;
    }
    return changed;
}

static bool apply_artwork_sync_items(mzt_ipc *c, const mzt_json *arr, uint64_t req_track_gen) {
    if (c == NULL || arr == NULL || arr->type != MZT_JSON_ARRAY) return false;
    mzt_ipc_state *s = &c->st;
    size_t n = mzt_json_len(arr);
    double now = ipc_now_ms();
    bool any_changed = false;

    for (size_t i = 0U; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        if (it == NULL || it->type != MZT_JSON_OBJECT) continue;
        mzt_art_entry *before = artwork_wire_entry(s, mzt_json_str(mzt_json_get(it, "key"), ""));
        if (!before || before->sync_epoch != s->art_sync_epoch || before->needs_recheck) continue;
        const char *key = before->key;
        bool is_current = !strcmp(key, "__current__");
        if (is_current && (s->current_artwork_needs_recheck ||
            (req_track_gen && req_track_gen != s->current_track_gen))) continue;

        const char *rkey = mzt_json_str(mzt_json_get(it, "cache_key"), "");
        const char *st_str = mzt_json_str(mzt_json_get(it, "status"), "");
        const char *rpath = mzt_json_str(mzt_json_get(it, "path"), "");
        const char *cid = mzt_json_str(mzt_json_get(it, "content_id"), "");
        int rtier = (int)mzt_json_i64(mzt_json_get(it, "tier"), 0);
        int rw = (int)mzt_json_i64(mzt_json_get(it, "width"), 0);
        int rh = (int)mzt_json_i64(mzt_json_get(it, "height"), 0);
        bool ropaque = mzt_json_bool(mzt_json_get(it, "opaque"), false);
        int32_t ravg_rgb = parse_rgb_json(mzt_json_get(it, "avg_rgb"));
        int32_t rpal_rgb = parse_palette_json(mzt_json_get(it, "palette"));
        uint8_t rph_bytes[48];
        uint8_t rph_len = 0U;
        int32_t rph_rgb = -1;
        parse_placeholder_json(mzt_json_get(it, "placeholder"), rph_bytes, &rph_len, &rph_rgb);
        if (ravg_rgb < 0 && rph_rgb >= 0) ravg_rgb = rph_rgb;
        if (rpal_rgb < 0 && rph_rgb >= 0) rpal_rgb = rph_rgb;

        if (before->status != MZT_ART_PENDING &&
            !(before->status == MZT_ART_READY && !strcasecmp(st_str, "ready") &&
              before->requested_tier > before->delivered_tier && rtier > before->delivered_tier)) continue;
        mzt_art_status prev_status = before->status;
        int prev_tier = before->delivered_tier;
        int32_t prev_rgb = before->avg_rgb;
        int32_t prev_pal = before->palette_rgb;
        uint8_t prev_ph_len = before->placeholder_len;
        uint8_t prev_ph_bytes[48];
        memcpy(prev_ph_bytes, before->placeholder_bytes, prev_ph_len);
        char prev_path[384];
        char prev_cid[65];
        copy_str(prev_path, sizeof(prev_path), before->path);
        copy_str(prev_cid, sizeof(prev_cid), before->content_id);

        if (strcasecmp(st_str, "pending") == 0) {
            mzt_art_entry *e = before;
            /* Pending metadata must not relabel pixels retained during an upgrade. */
            if (*e->path) continue;
            if (ravg_rgb >= 0 && e->avg_rgb != ravg_rgb) {
                e->avg_rgb = ravg_rgb;
                any_changed = true;
            }
            if (rpal_rgb >= 0 && e->palette_rgb != rpal_rgb) {
                e->palette_rgb = rpal_rgb;
                any_changed = true;
            }
            if (rph_len > 0U &&
                (e->placeholder_len != rph_len ||
                 memcmp(e->placeholder_bytes, rph_bytes, rph_len) != 0)) {
                memcpy(e->placeholder_bytes, rph_bytes, rph_len);
                e->placeholder_len = rph_len;
                any_changed = true;
            }
            if (cid[0] != '\0' && strcmp(e->content_id, cid) != 0) {
                copy_str(e->content_id, sizeof(e->content_id), cid);
            }
            e->stamp = ++s->art_clock;
            continue;
        }

        bool is_ready = (strcasecmp(st_str, "ready") == 0 && rpath[0] != '\0');
        /* A normal revalidation may request a smaller tier of an image
         * already on screen. Keep its adequate, undamaged rendition. */
        if (is_ready && *cid && !strcmp(cid, before->content_id) &&
            *before->path && rtier > 0 && rtier < prev_tier && !before->damage_checked) {
            before->status = MZT_ART_READY;
            before->pending_since_ms = 0;
            before->transient_retries = 0;
            before->next_retry_ms = 0;
            any_changed = true;
            continue;
        }
        char rendition[80];
        if (is_ready && !*rkey && strlen(cid) == 64 && rtier > 0) {
            snprintf(rendition, sizeof(rendition), "%.64s-%d", cid, rtier);
            rkey = rendition;
        }
        bool applied = mzt_ipc_artwork_apply_result_ex(
            c, key, rkey, st_str, is_ready, rpath, rw, rh, cid, rtier, ropaque, ravg_rgb, now);
        if (!applied) continue;
        mzt_art_entry *after = art_cache_find_mut(s, key);
        if (after != NULL) {
            if (after->status == MZT_ART_TRANSIENT_MISS && *after->path) {
                rpal_rgb = -1;
                rph_len = 0;
            }
            if (rpal_rgb >= 0) after->palette_rgb = rpal_rgb;
            if (rph_len > 0U) {
                memcpy(after->placeholder_bytes, rph_bytes, rph_len);
                after->placeholder_len = rph_len;
            }
            bool ph_changed = (after->placeholder_len != prev_ph_len) ||
                              (after->placeholder_len > 0U &&
                               memcmp(after->placeholder_bytes, prev_ph_bytes, after->placeholder_len) != 0);
            if (after->status != prev_status ||
                (int)after->delivered_tier != prev_tier ||
                after->avg_rgb != prev_rgb ||
                after->palette_rgb != prev_pal ||
                ph_changed ||
                strcmp(after->path, prev_path) != 0 ||
                strcmp(after->content_id, prev_cid) != 0) {
                any_changed = true;
            }
            if (is_current) {
                if (after->status == MZT_ART_READY && after->path[0] != '\0') {
                    if (strcmp(s->current_artwork_path, after->path) != 0) {
                        copy_str(s->current_artwork_path, sizeof(s->current_artwork_path), after->path);
                        any_changed = true;
                    }
                    if (rkey[0] != '\0' && strcmp(s->current_artwork_key, rkey) != 0) {
                        copy_str(s->current_artwork_key, sizeof(s->current_artwork_key), rkey);
                    }
                    s->current_artwork_needs_recheck = false;
                } else if (after->status == MZT_ART_DEFINITIVE_MISS) {
                    if (s->current_artwork_path[0] != '\0') {
                        s->current_artwork_path[0] = '\0';
                        any_changed = true;
                    }
                }
            }
        }
    }
    return any_changed;
}

static void free_playlists_fields(mzt_ipc_state *s) {
    for (size_t i = 0U; i < s->playlist_count; ++i) {
        free(s->playlists[i].comment);
        s->playlists[i].comment = NULL;
        s->playlists[i].comment_truncated = false;
    }
}

static void clear_playlists_list_stage(mzt_ipc *c) {
    if (c == NULL) return;
    for (size_t i = 0U; i < c->pl_list_stage_count; ++i) {
        free(c->pl_list_stage[i].comment);
        c->pl_list_stage[i].comment = NULL;
        c->pl_list_stage[i].comment_truncated = false;
    }
    free(c->pl_list_stage);
    c->pl_list_stage = NULL;
    c->pl_list_stage_count = 0U;
    c->pl_list_stage_cap = 0U;
    c->pl_list_stage_revision = 0ULL;
    c->pl_list_stage_push = 0ULL;
    c->pl_list_stage_total = 0;
    c->pl_list_stage_has_total = false;
    c->pl_list_stage_rev_valid = false;
}

static void record_playlist_read_failure(mzt_ipc_state *s, mzt_read_scope scope, uint64_t req_id,
                                         bool has_data, const char *message) {
    mzt_read_failure *failed = &s->read_failures[scope];
    failed->failed_request = req_id;
    failed->has_data = has_data;
    copy_str(failed->message, sizeof(failed->message), message);
}

static void apply_playlists_list_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    if (strcmp(c->pl_list_req_store_generation, s->store_generation) != 0) {
        clear_playlists_list_stage(c);
        return;
    }
    const mzt_json *arr = mzt_json_get(msg, "playlists");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        clear_playlists_list_stage(c);
        if (pr->req_offset == 0) {
            free_playlists_fields(s);
            s->playlist_count = 0U;
            s->playlists_loaded = true;
            c->pl_list_restarts = 0;
        } else {
            record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLISTS, pr->req_id, s->playlists_loaded,
                                         "Playlist list page was incomplete. Retry to reload.");
        }
        return;
    }

    const size_t n = mzt_json_len(arr);
    const mzt_json *off_node = mzt_json_get(msg, "offset");
    const mzt_json *total_node = mzt_json_get(msg, "total_count");
    const mzt_json *more_node = mzt_json_get(msg, "has_more");
    const bool has_more = mzt_json_bool(more_node, false);
    const int64_t resp_offset = off_node != NULL ? mzt_json_i64(off_node, -1) : (int64_t)pr->req_offset;
    const int64_t resp_total = total_node != NULL ? mzt_json_i64(total_node, -1)
                                                  : (int64_t)pr->req_offset + (int64_t)n;
    const uint64_t resp_rev = mzt_json_u64(mzt_json_get(msg, "revision"), 0);
    const bool bad_more = more_node != NULL && more_node->type != MZT_JSON_BOOL;
    const bool bad_progress = has_more && n == 0U;

    if (pr->req_offset > 0) {
        const bool snapshot_changed = resp_rev != c->pl_list_stage_revision ||
            (c->pl_list_stage_has_total && (total_node == NULL || resp_total != c->pl_list_stage_total)) ||
            resp_offset != (int64_t)pr->req_offset ||
            (size_t)pr->req_offset != c->pl_list_stage_count;
        if (snapshot_changed && !bad_more && !bad_progress) {
            clear_playlists_list_stage(c);
            if (c->pl_list_restarts < 3) {
                c->pl_list_restarts++;
                uint64_t next_serial = ++c->pl_list_serial;
                if (next_serial == 0ULL) next_serial = ++c->pl_list_serial;
                if (send_playlists_list_page(c, 0, 0, next_serial)) {
                    s->read_failures[MZT_READ_SCOPE_PLAYLISTS].has_data = s->playlists_loaded;
                    return;
                }
            }
            record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLISTS, pr->req_id, s->playlists_loaded,
                                         "Playlists changed while loading. Retry to reload.");
            return;
        }
    }

    const bool bad_offset = resp_offset != (int64_t)pr->req_offset;
    const bool bad_total = total_node != NULL &&
        (resp_total < 0 || resp_total > 10000000 ||
         (int64_t)pr->req_offset + (int64_t)n > resp_total ||
         (!has_more && (int64_t)pr->req_offset + (int64_t)n != resp_total));
    if (bad_more || bad_offset || bad_progress || bad_total ||
        (pr->req_offset == 0 && n > 10000000U) ||
        (pr->req_offset > 0 && n > 10000000U - c->pl_list_stage_count)) {
        clear_playlists_list_stage(c);
        record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLISTS, pr->req_id, s->playlists_loaded,
                                     "Playlist list page was incomplete. Retry to reload.");
        return;
    }

    if (pr->req_offset == 0) {
        clear_playlists_list_stage(c);
        c->pl_list_stage_revision = resp_rev;
        c->pl_list_stage_push = c->pl_list_req_push_rev;
        c->pl_list_stage_total = resp_total;
        c->pl_list_stage_has_total = (total_node != NULL);
        c->pl_list_stage_rev_valid = true;
    }

    const size_t base = c->pl_list_stage_count;
    const size_t need = base + n;
    if (need > c->pl_list_stage_cap) {
        size_t ncap = c->pl_list_stage_cap == 0U ? 32U : c->pl_list_stage_cap * 2U;
        while (ncap < need) ncap *= 2U;
        mzt_playlist_info *np = (mzt_playlist_info *)realloc(c->pl_list_stage, ncap * sizeof(*np));
        if (np == NULL) {
            clear_playlists_list_stage(c);
            record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLISTS, pr->req_id, s->playlists_loaded,
                                         "Could not allocate playlist list page.");
            return;
        }
        c->pl_list_stage = np;
        c->pl_list_stage_cap = ncap;
    }

    for (size_t i = 0U; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_playlist_info *dst = &c->pl_list_stage[base + i];
        memset(dst, 0, sizeof(*dst));
        dst->id = mzt_json_i64(mzt_json_get(it, "id"), 0);
        const mzt_json *core_id = mzt_json_get(it, "core_id");
        if (mzt_json_len(core_id) >= sizeof(dst->core_id) ||
            mzt_json_len(core_id) != strlen(mzt_json_str(core_id, "")))
            c->pl_list_stage_rev_valid = false;
        copy_str(dst->core_id, sizeof(dst->core_id), mzt_json_str(core_id, ""));
        copy_str(dst->name, sizeof(dst->name), mzt_json_str(mzt_json_get(it, "name"), "Untitled"));
        mzt_comment_assign_json(&dst->comment, &dst->comment_truncated, mzt_json_get(it, "comment"));
        dst->track_count = (int)mzt_json_i64(mzt_json_get(it, "track_count"), 0);
        dst->total_duration_ms = mzt_json_i64(mzt_json_get(it, "total_duration_ms"), 0);
        dst->created_at = mzt_json_i64(mzt_json_get(it, "created_at"), 0);
        dst->updated_at = mzt_json_i64(mzt_json_get(it, "updated_at"), 0);
        dst->is_core = mzt_json_bool(mzt_json_get(it, "is_core"), dst->core_id[0] != '\0');
    }
    c->pl_list_stage_count = need;

    if (has_more) {
        s->read_failures[MZT_READ_SCOPE_PLAYLISTS].has_data = s->playlists_loaded;
        if (c->pl_list_stage_count > (size_t)INT_MAX ||
            !send_playlists_list_page(c, (int)c->pl_list_stage_count, 0, c->pl_list_serial)) {
            clear_playlists_list_stage(c);
            record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLISTS, pr->req_id, s->playlists_loaded,
                                         "Could not request next playlist list page. Retry to reload.");
        }
        return;
    }

    free_playlists_fields(s);
    free(s->playlists);
    s->playlists = c->pl_list_stage;
    s->playlist_count = c->pl_list_stage_count;
    s->playlist_cap = c->pl_list_stage_cap;
    c->pl_list_stage = NULL;
    c->pl_list_stage_count = 0U;
    c->pl_list_stage_cap = 0U;
    s->playlist_list_push = c->pl_list_stage_push;
    s->playlist_list_revision = c->pl_list_stage_rev_valid ? c->pl_list_stage_revision : 0ULL;
    s->playlists_loaded = true;
    if (s->loaded_playlist_id > 0 || s->loaded_playlist_core_id[0] != '\0') {
        bool stale_now = (s->playlist_list_revision != 0ULL && s->playlist_tracks_revision != 0ULL &&
                          s->playlist_tracks_revision < s->playlist_list_revision);
        if (!stale_now && s->playlist_list_revision != 0ULL) {
            for (size_t i = 0U; i < s->playlist_count; ++i) {
                if (playlist_identity_matches(s->playlists[i].id, s->playlists[i].core_id,
                                              s->loaded_playlist_id, s->loaded_playlist_core_id)) {
                    if (s->playlists[i].track_count >= 0 &&
                        (size_t)s->playlists[i].track_count != s->playlist_track_count) {
                        stale_now = true;
                    }
                    break;
                }
            }
        }
        if (stale_now) {
            s->playlist_tracks_stale = true;
            s->playlist_basis[0] = '\0';
        }
    }
    c->pl_list_restarts = 0;
    clear_playlists_list_stage(c);
    s->read_failures[MZT_READ_SCOPE_PLAYLISTS].has_data = true;
}

static void apply_snapshots_list_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const mzt_json *arr = mzt_json_get(msg, "snapshots");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        s->snapshot_count = 0U;
        s->snapshots_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    if (n > s->snapshot_cap) {
        size_t ncap = n < 32U ? 32U : n;
        mzt_snapshot_info *ns = (mzt_snapshot_info *)realloc(s->snapshots, ncap * sizeof(*ns));
        if (ns == NULL) return;
        s->snapshots = ns;
        s->snapshot_cap = ncap;
    }
    s->snapshot_count = n;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_snapshot_info *dst = &s->snapshots[i];
        memset(dst, 0, sizeof(*dst));
        copy_str(dst->key, sizeof(dst->key), mzt_json_str(mzt_json_get(it, "key"), ""));
        copy_str(dst->kind, sizeof(dst->kind), mzt_json_str(mzt_json_get(it, "kind"), "saved"));
        copy_str(dst->source_name, sizeof(dst->source_name),
                 mzt_json_str(mzt_json_get(it, "source_name"), ""));
        dst->saved_at = mzt_json_i64(mzt_json_get(it, "saved_at"), 0);
        dst->track_count = (int)mzt_json_i64(mzt_json_get(it, "track_count"), 0);

        const char *raw_name = mzt_json_str(mzt_json_get(it, "name"), "");
        if (raw_name[0] != '\0') {
            copy_str(dst->name, sizeof(dst->name), raw_name);
        } else if (dst->source_name[0] != '\0') {
            copy_str(dst->name, sizeof(dst->name), dst->source_name);
        } else if (dst->saved_at > 0) {
            time_t tsec = (time_t)(dst->saved_at > 1000000000000LL ? dst->saved_at / 1000LL : dst->saved_at);
            struct tm tmv;
            if (localtime_r(&tsec, &tmv) != NULL) {
                char tbuf[48];
                if (strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M", &tmv) > 0U) {
                    const char *prefix = (strcasecmp(dst->kind, "auto") == 0) ? "Auto-saved" : "Saved queue";
                    snprintf(dst->name, sizeof(dst->name), "%s (%s)", prefix, tbuf);
                } else {
                    copy_str(dst->name, sizeof(dst->name), "Saved queue");
                }
            } else {
                copy_str(dst->name, sizeof(dst->name), "Saved queue");
            }
        } else {
            copy_str(dst->name, sizeof(dst->name), "Saved queue");
        }
    }
    s->snapshots_loaded = true;
}

static void apply_snapshot_tracks_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    copy_str(s->loaded_snapshot_key, sizeof(s->loaded_snapshot_key), pr->aux_str);
    const mzt_json *arr = mzt_json_get(msg, "tracks");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        arr = mzt_json_get(msg, "items");
    }
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        s->snapshot_track_count = 0U;
        s->snapshot_tracks_loaded = true;
        return;
    }
    size_t n = mzt_json_len(arr);
    if (n > s->snapshot_track_cap) {
        size_t ncap = n < 64U ? 64U : n;
        mzt_track *nt = (mzt_track *)realloc(s->snapshot_tracks, ncap * sizeof(*nt));
        if (nt == NULL) return;
        s->snapshot_tracks = nt;
        s->snapshot_track_cap = ncap;
    }
    s->snapshot_track_count = n;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        const mzt_json *sub = (it != NULL && it->type == MZT_JSON_OBJECT) ? mzt_json_get(it, "track") : NULL;
        parse_track_obj(sub != NULL ? sub : it, (int)i, &s->snapshot_tracks[i]);
    }
    s->snapshot_tracks_loaded = true;
}

static mzt_playlist_candidate *parse_playlist_candidates(const mzt_json *arr, size_t *count) {
    *count = 0U;
    size_t n = mzt_json_len(arr);
    if (n == 0U) return NULL;
    if (n > MZT_PLAYLIST_CANDIDATE_LIMIT) n = MZT_PLAYLIST_CANDIDATE_LIMIT;
    mzt_playlist_candidate *list = calloc(n, sizeof(*list));
    if (list == NULL) return NULL;
    for (size_t i = 0U; i < n; ++i) {
        const mzt_json *item = mzt_json_at(arr, i);
        const char *path = mzt_json_str(mzt_json_get(item, "path"), "");
        if (path[0] == '\0' || strlen(path) >= sizeof(list[0].path)) continue;
        mzt_playlist_candidate *candidate = &list[(*count)++];
        copy_str(candidate->path, sizeof(candidate->path), path);
        copy_str(candidate->label, sizeof(candidate->label), mzt_json_str(mzt_json_get(item, "label"), path));
    }
    return list;
}

static void free_playlist_track_array(mzt_playlist_track *tracks, size_t count) {
    if (tracks == NULL) return;
    for (size_t i = 0U; i < count; ++i) {
        free(tracks[i].candidates);
        tracks[i].candidates = NULL;
        tracks[i].candidate_count = 0U;
        free(tracks[i].comment);
        tracks[i].comment = NULL;
        tracks[i].comment_truncated = false;
    }
    free(tracks);
}

static void free_playlist_track_candidates(mzt_ipc_state *s) {
    for (size_t i = 0U; i < s->playlist_track_count; ++i) {
        free(s->playlist_tracks[i].candidates);
        s->playlist_tracks[i].candidates = NULL;
        s->playlist_tracks[i].candidate_count = 0U;
        free(s->playlist_tracks[i].comment);
        s->playlist_tracks[i].comment = NULL;
        s->playlist_tracks[i].comment_truncated = false;
    }
}

static bool playlist_identity_matches(int64_t a_id, const char *a_core,
                                      int64_t b_id, const char *b_core) {
    const bool a_has_core = a_core != NULL && a_core[0] != '\0';
    const bool b_has_core = b_core != NULL && b_core[0] != '\0';
    if (a_has_core || b_has_core) {
        return a_has_core && b_has_core && strcmp(a_core, b_core) == 0;
    }
    return a_id > 0 && a_id == b_id;
}

static bool playlist_tracks_match_loaded(const mzt_ipc_state *s, int64_t id, const char *core_id) {
    if (s == NULL) return false;
    return playlist_identity_matches(s->loaded_playlist_id, s->loaded_playlist_core_id, id, core_id);
}

static size_t playlist_tracks_bytes(const mzt_playlist_track *tracks, size_t count) {
    size_t bytes = count * sizeof(mzt_playlist_track);
    for (size_t i = 0U; i < count; ++i) {
        bytes += tracks[i].candidate_count * sizeof(mzt_playlist_candidate);
        if (tracks[i].comment != NULL) bytes += strlen(tracks[i].comment) + 1U;
    }
    return bytes;
}

static mzt_playlist_track *clone_playlist_tracks(const mzt_playlist_track *src, size_t count) {
    if (count == 0U) return NULL;
    mzt_playlist_track *dst = (mzt_playlist_track *)calloc(count, sizeof(*dst));
    if (dst == NULL) return NULL;
    for (size_t i = 0U; i < count; ++i) {
        dst[i] = src[i];
        dst[i].candidates = NULL;
        dst[i].candidate_count = 0U;
        dst[i].comment = NULL;
        if (src[i].candidate_count > 0U && src[i].candidates != NULL) {
            dst[i].candidates = (mzt_playlist_candidate *)malloc(
                src[i].candidate_count * sizeof(*dst[i].candidates));
            if (dst[i].candidates == NULL) {
                free_playlist_track_array(dst, i + 1U);
                return NULL;
            }
            memcpy(dst[i].candidates, src[i].candidates,
                   src[i].candidate_count * sizeof(*dst[i].candidates));
            dst[i].candidate_count = src[i].candidate_count;
        }
        if (src[i].comment != NULL) {
            dst[i].comment = strdup(src[i].comment);
            if (dst[i].comment == NULL) {
                free_playlist_track_array(dst, i + 1U);
                return NULL;
            }
        }
    }
    return dst;
}

static void pl_lru_remove_at(mzt_ipc *c, size_t idx) {
    if (c == NULL || idx >= c->pl_lru_count) return;
    if (c->pl_lru_bytes >= c->pl_lru[idx].bytes) c->pl_lru_bytes -= c->pl_lru[idx].bytes;
    else c->pl_lru_bytes = 0U;
    free_playlist_track_array(c->pl_lru[idx].tracks, c->pl_lru[idx].track_count);
    if (idx + 1U < c->pl_lru_count) {
        memmove(&c->pl_lru[idx], &c->pl_lru[idx + 1U],
                (c->pl_lru_count - idx - 1U) * sizeof(*c->pl_lru));
    }
    c->pl_lru_count--;
}

static void pl_lru_clear(mzt_ipc *c) {
    if (c == NULL) return;
    for (size_t i = 0U; i < c->pl_lru_count; ++i) {
        free_playlist_track_array(c->pl_lru[i].tracks, c->pl_lru[i].track_count);
    }
    free(c->pl_lru);
    c->pl_lru = NULL;
    c->pl_lru_count = 0U;
    c->pl_lru_cap = 0U;
    c->pl_lru_bytes = 0U;
}

static int pl_lru_find(const mzt_ipc *c, int64_t id, const char *core_id) {
    if (c == NULL) return -1;
    for (size_t i = 0U; i < c->pl_lru_count; ++i) {
        if (playlist_identity_matches(c->pl_lru[i].id, c->pl_lru[i].core_id, id, core_id)) {
            return (int)i;
        }
    }
    return -1;
}

static void clear_visible_playlist_tracks(mzt_ipc *c) {
    if (c == NULL) return;
    mzt_ipc_state *s = &c->st;
    free_playlist_track_candidates(s);
    free(s->playlist_tracks);
    s->playlist_tracks = NULL;
    s->playlist_track_count = 0U;
    s->playlist_track_cap = 0U;
    s->loaded_playlist_id = 0;
    s->loaded_playlist_core_id[0] = '\0';
    s->loaded_playlist_store_generation[0] = '\0';
    s->playlist_tracks_revision = 0ULL;
    s->playlist_tracks_push = 0ULL;
    s->playlist_basis[0] = '\0';
    s->playlist_tracks_stale = false;
    ++s->playlist_tracks_serial;
}

static bool is_valid_playlist_basis(const char *s) {
    if (s == NULL) return false;
    for (size_t i = 0U; i < 64U; ++i) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return s[64] == '\0';
}

static void ipc_set_store_generation(mzt_ipc *c, const char *gen) {
    if (c == NULL || gen == NULL || gen[0] == '\0') return;
    mzt_ipc_state *s = &c->st;
    if (strcmp(s->store_generation, gen) == 0) return;
    const bool had_generation = (s->store_generation[0] != '\0');
    invalidate_queue_slice(c);
    copy_str(s->store_generation, sizeof(s->store_generation), gen);
    if ((s->loaded_playlist_id > 0 || s->loaded_playlist_core_id[0] != '\0' || s->playlist_track_count > 0U) &&
        strcmp(s->loaded_playlist_store_generation, gen) != 0) {
        clear_visible_playlist_tracks(c);
    }
    /* Invalidate in-flight playlist requests from the old store generation on a live socket. */
    clear_playlists_list_stage(c);
    c->pl_list_serial++;
    if (c->pl_list_serial == 0ULL) c->pl_list_serial++;
    clear_pl_stage(&c->pl_tracks);
    c->pl_tracks.serial++;
    if (c->pl_tracks.serial == 0ULL) c->pl_tracks.serial++;
    c->pl_tracks.req_id = 0;
    c->pl_tracks.req_core_id[0] = '\0';
    clear_pl_stage(&c->pl_prefetch);
    c->pl_prefetch.serial++;
    if (c->pl_prefetch.serial == 0ULL) c->pl_prefetch.serial++;
    c->pl_prefetch_inflight = false;
    c->pl_prefetch_adopted = false;
    pl_lru_clear(c);
    clear_hist_prefetch(c);
    if (had_generation) {
        mzt_ipc_files_cache_clear(c);
        s->files_loaded = s->files_roots_loaded = false;
        s->files_entry_count = s->files_root_count = 0U;
        s->files_read = MZT_READ_IDLE;
        free_playlists_fields(s);
        s->playlist_count = 0U;
        s->playlists_loaded = false;
        s->playlist_list_revision = 0ULL;
        s->playlist_list_push = 0ULL;
        s->playlists_push_rev++;
    }
}

static bool pl_lru_entry_current(const mzt_ipc_state *s, const mzt_pl_lru_entry *e) {
    if (s == NULL || e == NULL) return false;
    if (strcmp(e->store_generation, s->store_generation) != 0) return false;
    if (e->playlists_push_rev != s->playlists_push_rev) return false;
    if (s->playlist_list_revision != 0ULL && e->playlists_revision != s->playlist_list_revision) {
        return false;
    }
    if ((s->playlist_editions || e->playlists_revision != 0ULL) &&
        !is_valid_playlist_basis(e->playlist_basis)) {
        return false;
    }
    if (s->playlists_loaded && s->playlist_list_revision != 0ULL) {
        for (size_t i = 0U; i < s->playlist_count; ++i) {
            if (playlist_identity_matches(s->playlists[i].id, s->playlists[i].core_id, e->id, e->core_id)) {
                if (s->playlists[i].track_count >= 0 && e->total_count != (int64_t)s->playlists[i].track_count) {
                    return false;
                }
                break;
            }
        }
    }
    return true;
}

static void pl_lru_put(mzt_ipc *c, int64_t id, const char *core_id,
                       uint64_t rev, uint64_t push_rev, const char *basis,
                       int64_t total_count, const mzt_playlist_track *tracks, size_t count) {
    if (c == NULL || (id <= 0 && (core_id == NULL || core_id[0] == '\0'))) return;
    const mzt_ipc_state *s = &c->st;
    const size_t entry_bytes = playlist_tracks_bytes(tracks, count);
    const int existing = pl_lru_find(c, id, core_id);
    if (entry_bytes > (size_t)MZT_PLAYLIST_LRU_MAX_BYTES) {
        /* Skip caching any single playlist exceeding 24 MB without evicting other entries. */
        if (existing >= 0) pl_lru_remove_at(c, (size_t)existing);
        return;
    }
    if (existing >= 0) pl_lru_remove_at(c, (size_t)existing);

    /* Evict least-recently-used non-visible entries until entry_bytes fits within 24 MB. */
    while (c->pl_lru_bytes + entry_bytes > (size_t)MZT_PLAYLIST_LRU_MAX_BYTES) {
        int victim = -1;
        uint64_t oldest = UINT64_MAX;
        for (size_t i = 0U; i < c->pl_lru_count; ++i) {
            if (playlist_tracks_match_loaded(s, c->pl_lru[i].id, c->pl_lru[i].core_id)) continue;
            if (c->pl_lru[i].last_used_seq < oldest) {
                oldest = c->pl_lru[i].last_used_seq;
                victim = (int)i;
            }
        }
        if (victim < 0) {
            /* Only the currently visible playlist remains and cannot be evicted. */
            return;
        }
        pl_lru_remove_at(c, (size_t)victim);
    }

    if (c->pl_lru_count >= c->pl_lru_cap) {
        size_t ncap = c->pl_lru_cap == 0U ? 8U : c->pl_lru_cap * 2U;
        mzt_pl_lru_entry *ne = (mzt_pl_lru_entry *)realloc(c->pl_lru, ncap * sizeof(*ne));
        if (ne == NULL) return;
        c->pl_lru = ne;
        c->pl_lru_cap = ncap;
    }

    mzt_playlist_track *cloned = clone_playlist_tracks(tracks, count);
    if (count > 0U && cloned == NULL) return;

    mzt_pl_lru_entry *e = &c->pl_lru[c->pl_lru_count++];
    memset(e, 0, sizeof(*e));
    e->id = id;
    copy_str(e->core_id, sizeof(e->core_id), core_id);
    copy_str(e->store_generation, sizeof(e->store_generation), s->store_generation);
    e->playlists_revision = rev != 0ULL ? rev : s->playlist_list_revision;
    e->playlists_push_rev = push_rev;
    copy_str(e->playlist_basis, sizeof(e->playlist_basis), basis);
    e->total_count = total_count;
    e->tracks = cloned;
    e->track_count = count;
    e->bytes = entry_bytes;
    e->last_used_seq = ++c->pl_lru_clock;
    c->pl_lru_bytes += entry_bytes;
}

static void clear_pl_stage(mzt_pl_stage *st) {
    if (st == NULL) return;
    free_playlist_track_array(st->tracks, st->count);
    st->tracks = NULL;
    free(st->added);
    st->added = NULL;
    st->count = 0U;
    st->cap = 0U;
    st->revision = 0ULL;
    st->push = 0ULL;
    st->basis[0] = '\0';
    st->basis_ok = false;
    st->has_playlist = false;
    st->playlist_id = 0;
    st->playlist_core_id[0] = '\0';
    st->total = 0;
    st->has_total = false;
}

static void clear_playlist_tracks_stage(mzt_ipc *c) {
    if (c == NULL) return;
    clear_pl_stage(&c->pl_tracks);
}

static void clear_hist_prefetch(mzt_ipc *c) {
    if (c == NULL) return;
    free(c->hist_prefetch.req_line);
    free(c->hist_prefetch.destinations);
    free(c->hist_prefetch.rows);
    memset(&c->hist_prefetch, 0, sizeof(c->hist_prefetch));
}

static void clear_playlist_import_entries(mzt_playlist_import_result *r) {
    for (size_t i = 0U; i < r->entry_count; ++i) free(r->entries[i].candidates);
    r->entry_count = 0U;
}

typedef struct playlist_sort_key {
    int64_t added;
    int row;
} playlist_sort_key;

static int compare_playlist_dates(const void *lhs, const void *rhs) {
    const playlist_sort_key *a = lhs, *b = rhs;
    if (a->added != b->added) return a->added < b->added ? -1 : 1;
    return a->row - b->row;
}

static void apply_playlist_tracks_reply_stage(mzt_ipc *c, const pending_req *pr, const mzt_json *msg,
                                              bool is_prefetch) {
    mzt_ipc_state *s = &c->st;
    mzt_pl_stage *st = is_prefetch ? &c->pl_prefetch : &c->pl_tracks;
    if (strcmp(st->req_store_generation, s->store_generation) != 0) {
        clear_pl_stage(st);
        if (is_prefetch) {
            c->pl_prefetch_inflight = false;
            c->pl_prefetch_adopted = false;
        }
        return;
    }
    const bool commit_visible = !is_prefetch || c->pl_prefetch_adopted;
    const bool had_tracks = playlist_tracks_match_loaded(s, pr->aux_id, pr->aux_str);
    const mzt_json *arr = mzt_json_get(msg, "items");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) {
        clear_pl_stage(st);
        st->restarts = 0;
        if (is_prefetch) {
            c->pl_prefetch_inflight = false;
            c->pl_prefetch_adopted = false;
        }
        if (commit_visible) {
            record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLIST_TRACKS, pr->req_id, had_tracks,
                                         "Playlist page was incomplete. Retry to reload.");
        }
        return;
    }

    const size_t n = mzt_json_len(arr);
    const mzt_json *playlist = mzt_json_get(msg, "playlist");
    const mzt_json *basis_node = mzt_json_get(msg, "playlist_basis");
    const char *basis = mzt_json_str(basis_node, "");
    const uint64_t resp_rev = mzt_json_u64(mzt_json_get(msg, "revision"), 0);
    const mzt_json *off_node = mzt_json_get(msg, "offset");
    const mzt_json *total_node = mzt_json_get(msg, "total_count");
    const mzt_json *more_node = mzt_json_get(msg, "has_more");
    const bool has_more = mzt_json_bool(more_node, false);
    const int64_t resp_offset = off_node != NULL ? mzt_json_i64(off_node, -1) : (int64_t)pr->req_offset;
    const int64_t resp_total = total_node != NULL ? mzt_json_i64(total_node, -1)
                                                  : (int64_t)pr->req_offset + (int64_t)n;
    const bool bad_more = more_node != NULL && more_node->type != MZT_JSON_BOOL;
    const bool bad_progress = has_more && n == 0U;
    const bool is_continuation = pr->req_offset > 0 && st->auto_page;

    if (is_continuation) {
        bool playlist_changed = false;
        if (st->has_playlist) {
            if (playlist == NULL || playlist->type != MZT_JSON_OBJECT ||
                mzt_json_i64(mzt_json_get(playlist, "id"), -1) != st->playlist_id ||
                strcmp(mzt_json_str(mzt_json_get(playlist, "core_id"), ""),
                       st->playlist_core_id) != 0) {
                playlist_changed = true;
            }
        }
        const bool basis_changed = st->basis_ok &&
            (mzt_json_len(basis_node) != sizeof(st->basis) - 1U ||
             strcmp(basis, st->basis) != 0);
        const bool snapshot_changed = playlist_changed || basis_changed ||
            resp_rev != st->revision ||
            (st->has_total && (total_node == NULL || resp_total != st->total)) ||
            resp_offset != (int64_t)pr->req_offset ||
            (size_t)pr->req_offset != st->count;
        if (snapshot_changed && !bad_more && !bad_progress) {
            clear_pl_stage(st);
            if (st->restarts < 3) {
                st->restarts++;
                uint64_t next_serial = ++st->serial;
                if (next_serial == 0ULL) next_serial = ++st->serial;
                if (send_playlist_tracks_page_kind(c, is_prefetch ? REQ_PLAYLIST_PREFETCH : REQ_PLAYLIST_TRACKS,
                                                   pr->aux_id, pr->aux_str, 0, 0, next_serial)) {
                    if (commit_visible) s->read_failures[MZT_READ_SCOPE_PLAYLIST_TRACKS].has_data = had_tracks;
                    return;
                }
            }
            if (is_prefetch) {
                c->pl_prefetch_inflight = false;
                c->pl_prefetch_adopted = false;
            }
            if (commit_visible) {
                record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLIST_TRACKS, pr->req_id, had_tracks,
                                             "Playlist changed while loading. Retry to reload.");
            }
            return;
        }
    }

    const bool bad_offset = resp_offset != (int64_t)pr->req_offset;
    const bool bad_total = total_node != NULL &&
        (resp_total < 0 || resp_total > 10000000 ||
         (int64_t)pr->req_offset + (int64_t)n > resp_total ||
         (!has_more && (int64_t)pr->req_offset + (int64_t)n != resp_total));
    if (bad_more || bad_offset || bad_progress || bad_total ||
        (!is_continuation && n > 10000000U) ||
        (is_continuation && n > 10000000U - st->count)) {
        clear_pl_stage(st);
        if (is_prefetch) {
            c->pl_prefetch_inflight = false;
            c->pl_prefetch_adopted = false;
        }
        if (commit_visible) {
            record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLIST_TRACKS, pr->req_id, had_tracks,
                                         "Playlist page was incomplete. Retry to reload.");
        }
        return;
    }

    /* For un-adopted background prefetch, skip paging if the full playlist exceeds 24 MB. */
    if (is_prefetch && !c->pl_prefetch_adopted && total_node != NULL && resp_total > 0 &&
        (uint64_t)resp_total * (uint64_t)sizeof(mzt_playlist_track) > (uint64_t)MZT_PLAYLIST_LRU_MAX_BYTES) {
        clear_pl_stage(st);
        c->pl_prefetch_inflight = false;
        return;
    }

    if (!is_continuation) {
        clear_pl_stage(st);
        st->revision = resp_rev;
        st->push = st->req_push_rev;
        st->total = resp_total;
        st->has_total = (total_node != NULL);
        if (playlist != NULL && playlist->type == MZT_JSON_OBJECT) {
            st->has_playlist = true;
            st->playlist_id = mzt_json_i64(mzt_json_get(playlist, "id"), -1);
            copy_str(st->playlist_core_id, sizeof(st->playlist_core_id),
                     mzt_json_str(mzt_json_get(playlist, "core_id"), ""));
        }
        if (resp_rev != 0ULL &&
            mzt_json_len(basis_node) == sizeof(st->basis) - 1U &&
            is_valid_playlist_basis(basis) &&
            playlist != NULL && playlist->type == MZT_JSON_OBJECT &&
            mzt_json_i64(mzt_json_get(playlist, "id"), -1) == pr->aux_id &&
            strcmp(mzt_json_str(mzt_json_get(playlist, "core_id"), ""), pr->aux_str) == 0 &&
            off_node != NULL && resp_offset == 0 &&
            total_node != NULL && resp_total >= (int64_t)n &&
            more_node != NULL) {
            copy_str(st->basis, sizeof(st->basis), basis);
            st->basis_ok = true;
        }
    }

    const size_t base = st->count;
    const size_t need = base + n;
    if (need > st->cap) {
        size_t ncap = st->cap == 0U ? 64U : st->cap * 2U;
        while (ncap < need) ncap *= 2U;
        mzt_playlist_track *nt = (mzt_playlist_track *)realloc(st->tracks, ncap * sizeof(*nt));
        if (nt == NULL) {
            clear_pl_stage(st);
            if (is_prefetch) {
                c->pl_prefetch_inflight = false;
                c->pl_prefetch_adopted = false;
            }
            if (commit_visible) {
                record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLIST_TRACKS, pr->req_id, had_tracks,
                                             "Could not allocate playlist page.");
            }
            return;
        }
        st->tracks = nt;
        int64_t *na = (int64_t *)realloc(st->added, ncap * sizeof(*na));
        if (na == NULL) {
            clear_pl_stage(st);
            if (is_prefetch) {
                c->pl_prefetch_inflight = false;
                c->pl_prefetch_adopted = false;
            }
            if (commit_visible) {
                record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLIST_TRACKS, pr->req_id, had_tracks,
                                             "Could not allocate playlist page.");
            }
            return;
        }
        st->added = na;
        st->cap = ncap;
    }

    for (size_t i = 0U; i < n; ++i) {
        const size_t idx = base + i;
        const mzt_json *it = mzt_json_at(arr, i);
        mzt_playlist_track *dst = &st->tracks[idx];
        memset(dst, 0, sizeof(*dst));
        dst->item_id = mzt_json_i64(mzt_json_get(it, "item_id"), 0);
        copy_str(dst->occurrence_id, sizeof(dst->occurrence_id),
                 mzt_json_str(mzt_json_get(it, "occurrence_id"), ""));
        dst->ordinal = (int)mzt_json_i64(mzt_json_get(it, "ordinal"), (int64_t)idx);
        st->added[idx] = mzt_json_i64(mzt_json_get(it, "added_at"), 0);
        dst->added_source = dst->added_rank = (int)idx;
        copy_str(dst->status, sizeof(dst->status), mzt_json_str(mzt_json_get(it, "status"), "ok"));
        copy_str(dst->source_text, sizeof(dst->source_text), mzt_json_str(mzt_json_get(it, "source_text"), ""));
        mzt_comment_assign_json(&dst->comment, &dst->comment_truncated, mzt_json_get(it, "comment"));
        copy_str(dst->recording_id, sizeof(dst->recording_id), mzt_json_str(mzt_json_get(it, "recording_id"), ""));
        const mzt_json *path = mzt_json_get(mzt_json_get(it, "track"), "path");
        const bool path_ok = mzt_json_len(path) < sizeof(dst->track.path) &&
                             mzt_json_len(path) == strlen(mzt_json_str(path, ""));
        if (pr->aux_str[0] ? (!dst->occurrence_id[0] ||
            mzt_json_len(mzt_json_get(it, "occurrence_id")) != strlen(dst->occurrence_id)) : dst->item_id <= 0)
            st->basis_ok = false;
        const mzt_json *issue = mzt_json_get(it, "route_issue");
        copy_str(dst->route_kind, sizeof(dst->route_kind), mzt_json_str(mzt_json_get(issue, "kind"), ""));
        copy_str(dst->route_message, sizeof(dst->route_message), mzt_json_str(mzt_json_get(issue, "message"), ""));
        dst->candidates = parse_playlist_candidates(mzt_json_get(it, "candidates"), &dst->candidate_count);
        parse_track_obj(mzt_json_get(it, "track"), (int)idx, &dst->track);
        if (!path_ok) dst->track.path[0] = 0;
    }
    st->count = need;

    if (has_more && st->auto_page) {
        if (commit_visible) s->read_failures[MZT_READ_SCOPE_PLAYLIST_TRACKS].has_data = had_tracks;
        if (st->count > (size_t)INT_MAX ||
            !send_playlist_tracks_page_kind(c, is_prefetch ? REQ_PLAYLIST_PREFETCH : REQ_PLAYLIST_TRACKS,
                                            pr->aux_id, pr->aux_str, (int)st->count, 0, st->serial)) {
            clear_pl_stage(st);
            if (is_prefetch) {
                c->pl_prefetch_inflight = false;
                c->pl_prefetch_adopted = false;
            }
            if (commit_visible) {
                record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLIST_TRACKS, pr->req_id, had_tracks,
                                             "Could not request next playlist page. Retry to reload.");
            }
        }
        return;
    }

    const size_t total_n = st->count;
    playlist_sort_key *keys = total_n && total_n <= (size_t)INT_MAX ? calloc(total_n, sizeof(*keys)) : NULL;
    if (keys != NULL) {
        for (size_t i = 0U; i < total_n; ++i) {
            keys[i] = (playlist_sort_key){st->added[i], (int)i};
        }
        qsort(keys, total_n, sizeof(*keys), compare_playlist_dates);
        for (size_t i = 0U; i < total_n; ++i) {
            st->tracks[i].added_source = keys[i].row;
            st->tracks[keys[i].row].added_rank = (int)i;
        }
        free(keys);
    }

    char final_basis[65] = "";
    if (st->basis_ok && !has_more && st->has_total && (int64_t)total_n == st->total &&
        is_valid_playlist_basis(st->basis)) {
        copy_str(final_basis, sizeof(final_basis), st->basis);
    }
    const uint64_t final_rev = st->revision;
    const uint64_t final_push = st->push;
    const int64_t final_total = st->has_total ? st->total : (int64_t)total_n;
    const bool list_at_least_as_new = (s->playlist_list_revision != 0ULL &&
                                       (final_rev == 0ULL || final_rev <= s->playlist_list_revision));
    bool list_count_mismatch = false;
    if (s->playlists_loaded && list_at_least_as_new) {
        for (size_t i = 0U; i < s->playlist_count; ++i) {
            if (playlist_identity_matches(s->playlists[i].id, s->playlists[i].core_id,
                                          pr->aux_id, pr->aux_str)) {
                if (s->playlists[i].track_count >= 0 &&
                    final_total != (int64_t)s->playlists[i].track_count) {
                    list_count_mismatch = true;
                }
                break;
            }
        }
    }
    const bool list_covers_push = s->playlists_loaded &&
                                  s->playlist_list_push == s->playlists_push_rev;
    const bool rev_superseded = (s->playlist_list_revision != 0ULL &&
                                 ((final_rev != 0ULL && final_rev < s->playlist_list_revision) ||
                                  (final_rev == 0ULL && st->req_list_revision != 0ULL &&
                                   st->req_list_revision < s->playlist_list_revision)));
    const bool push_superseded = (final_push != s->playlists_push_rev) &&
                                 !(list_covers_push &&
                                   s->playlist_list_revision != 0ULL &&
                                   final_rev == s->playlist_list_revision &&
                                   !list_count_mismatch);
    const bool superseded = rev_superseded || list_count_mismatch || push_superseded;
    bool trigger_recovery = false;

    if (commit_visible) {
        const bool was_stale_same = s->playlist_tracks_stale &&
            playlist_tracks_match_loaded(s, pr->aux_id, pr->aux_str);
        const bool versioned_reply = s->playlist_editions || final_rev != 0ULL ||
            off_node != NULL || total_node != NULL || more_node != NULL;
        const bool basis_required = was_stale_same || versioned_reply;
        const bool missing_basis = (basis_required && final_basis[0] == '\0');
        free_playlist_track_candidates(s);
        free(s->playlist_tracks);
        s->playlist_tracks = st->tracks;
        s->playlist_track_count = st->count;
        s->playlist_track_cap = st->cap;
        st->tracks = NULL;
        st->count = 0U;
        st->cap = 0U;
        ++s->playlist_tracks_serial;
        s->loaded_playlist_id = pr->aux_id;
        copy_str(s->loaded_playlist_core_id, sizeof(s->loaded_playlist_core_id), pr->aux_str);
        copy_str(s->loaded_playlist_store_generation, sizeof(s->loaded_playlist_store_generation),
                 st->req_store_generation);
        s->playlist_tracks_revision = final_rev;
        s->playlist_tracks_push = final_push;
        s->playlist_tracks_stale = missing_basis || superseded;
        if (s->playlist_tracks_stale) {
            s->playlist_basis[0] = '\0';
        } else {
            copy_str(s->playlist_basis, sizeof(s->playlist_basis), final_basis);
        }
        s->read_failures[MZT_READ_SCOPE_PLAYLIST_TRACKS] = (mzt_read_failure){.has_data = true};
        pl_lru_put(c, pr->aux_id, pr->aux_str, final_rev, final_push,
                   superseded ? "" : final_basis, final_total,
                   s->playlist_tracks, s->playlist_track_count);
        if (superseded && c->fd >= 0 && st->restarts < 3) {
            trigger_recovery = true;
        }
    } else {
        /* Background prefetch: populate 24 MB LRU quietly without touching visible playlist rows. */
        pl_lru_put(c, pr->aux_id, pr->aux_str, final_rev, final_push,
                   superseded ? "" : final_basis, final_total,
                   st->tracks, st->count);
    }

    int next_restarts = trigger_recovery ? (st->restarts + 1) : 0;
    clear_pl_stage(st);
    st->restarts = 0;
    if (is_prefetch) {
        c->pl_prefetch_inflight = false;
        c->pl_prefetch_adopted = false;
    }
    if (trigger_recovery) {
        if (mzt_ipc_fetch_playlist_tracks(c, pr->aux_id, pr->aux_str, 0, 0)) {
            c->pl_tracks.restarts = next_restarts;
        }
    }
}

static void apply_playlist_tracks_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    apply_playlist_tracks_reply_stage(c, pr, msg, false);
}

static void apply_files_roots_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    copy_str(s->files_home_dir, sizeof(s->files_home_dir), mzt_json_str(mzt_json_get(msg, "home_dir"), ""));
    s->files_root_count = 0U;
    const mzt_json *roots = mzt_json_get(msg, "library_roots");
    if (roots != NULL && roots->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(roots);
        if (n > s->files_root_cap) {
            size_t ncap = n < 16U ? 16U : n;
            char (*nr)[PATH_MAX] = (char (*)[PATH_MAX])realloc(s->files_roots, ncap * sizeof(*nr));
            if (nr != NULL) {
                s->files_roots = nr;
                s->files_root_cap = ncap;
            }
        }
        for (size_t i = 0; i < n && s->files_root_count < s->files_root_cap; ++i) {
            const mzt_json *r = mzt_json_at(roots, i);
            const char *p = mzt_json_str(mzt_json_get(r, "path"), "");
            if (p[0] != '\0') {
                copy_str(s->files_roots[s->files_root_count++], PATH_MAX, p);
            }
        }
    }
    s->files_roots_loaded = true;
}

static bool append_files_rows_buf(mzt_file_entry **entries, size_t *entry_count, size_t *entry_cap,
                                  const mzt_json *rows, bool dir, bool audio) {
    size_t count = mzt_json_len(rows);
    if (count > 10000000U - *entry_count) return false;
    size_t need = *entry_count + count;
    if (need > *entry_cap) {
        size_t cap = *entry_cap ? *entry_cap : 64U;
        while (cap < need) cap *= 2U;
        if (cap > SIZE_MAX / sizeof(**entries)) return false;
        mzt_file_entry *grown = realloc(*entries, cap * sizeof(*grown));
        if (!grown) return false;
        *entries = grown;
        *entry_cap = cap;
    }
    for (size_t i = 0; i < count; ++i) {
        const mzt_json *row = mzt_json_at(rows, i);
        const mzt_json *value = mzt_json_get(row, "path");
        const char *path = mzt_json_str(value, "");
        if (!path[0] || strlen(path) != mzt_json_len(value) || strlen(path) >= PATH_MAX) return false;
        mzt_file_entry *e = &(*entries)[(*entry_count)++];
        /* Listings are compared bytewise, so padding must be zero too. */
        memset(e, 0, sizeof(*e));
        e->is_dir = dir;
        e->is_audio = audio;
        e->track_count = -1;
        copy_str(e->full_path, sizeof(e->full_path), path);
        const char *base = strrchr(path, '/');
        const char *name = base && base[1] ? base + 1 : path;
        copy_str(e->name, sizeof(e->name), audio ? name : mzt_json_str(mzt_json_get(row, "name"), name));
        if (audio) {
            mzt_track track;
            parse_track_obj(row, 0, &track);
            e->source = track.navigation.source;
            copy_str(e->artist, sizeof(e->artist), track.artist);
            copy_str(e->album, sizeof(e->album), track.album);
            e->duration_sec = track.duration_sec;
            e->rating = track.effective_rating;
            e->size_bytes = track.file_size > 0 ? (uint64_t)track.file_size : 0U;
            e->unavailable = track.missing || track.ext_id[0] || track.ext_connection_id[0];
            e->in_library = mzt_json_bool(mzt_json_get(row, "in_library"), false);
        } else if (dir) {
            const double beneath = mzt_json_num(mzt_json_get(row, "track_count"), -1);
            if (beneath >= 0 && beneath <= 10000000) e->track_count = (int)beneath;
            const char *cover = mzt_json_str(mzt_json_get(row, "representative_path"), "");
            if (strlen(cover) < sizeof(e->cover_path)) copy_str(e->cover_path, sizeof(e->cover_path), cover);
        } else {
            e->size_bytes = mzt_json_u64(mzt_json_get(row, "size"), 0U);
        }
    }
    return true;
}

static bool append_files_rows(mzt_ipc_state *s, const mzt_json *rows, bool dir, bool audio) {
    return append_files_rows_buf(&s->files_entries, &s->files_entry_count, &s->files_entry_cap,
                                 rows, dir, audio);
}

static bool apply_files_list_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const char *mode = mzt_json_str(mzt_json_get(msg, "mode"), "");
    const char *dir = mzt_json_str(mzt_json_get(msg, "directory"), NULL);
    const char *parent = mzt_json_str(mzt_json_get(msg, "parent_directory"), "");
    const mzt_json *dirs = mzt_json_get(msg, "directories");
    const mzt_json *tracks = mzt_json_get(msg, "tracks");
    const mzt_json *other = mzt_json_get(msg, "unsupported_files");
    const bool combined = mzt_json_bool(mzt_json_get(msg, "page_entries"), false);
    const char *key = mzt_json_str(mzt_json_get(msg, "listing_key"), "");
    if (!dirs || dirs->type != MZT_JSON_ARRAY || !tracks || tracks->type != MZT_JSON_ARRAY ||
        (other && other->type != MZT_JSON_ARRAY) || (!s->files_show_unsupported && mzt_json_len(other)) ||
        (combined && (!*key || strlen(key) >= sizeof(c->files_listing_key) ||
                      strlen(key) != mzt_json_len(mzt_json_get(msg, "listing_key")))) ||
        !dir || strlen(dir) >= PATH_MAX || strlen(parent) >= PATH_MAX ||
        mzt_json_len(mzt_json_get(msg, "directory")) != strlen(dir) ||
        strcmp(mode, c->files_system ? "system" : "library") ||
        ((!c->files_system || s->files_directory[0]) && strcmp(dir, s->files_directory))) return false;

    const double total = mzt_json_num(mzt_json_get(msg, "total_count"), -1);
    size_t count = mzt_json_len(tracks);
    if (combined) count += mzt_json_len(dirs) + mzt_json_len(other);
    const int off = pr->req_offset;
    const mzt_json *more = mzt_json_get(msg, "has_more");
    if (mzt_json_num(mzt_json_get(msg, "offset"), -1) != off || off != s->files_offset ||
        count > (size_t)pr->req_limit || total < off + (double)count || total > 10000000 || floor(total) != total ||
        !more || more->type != MZT_JSON_BOOL || more->u.b != (off + (double)count < total) ||
        (more->u.b && !count)) return false;
    if (off && (total != s->files_total || combined != s->files_page_entries ||
                strcmp(key, c->files_listing_key))) return false;

    // A legacy peer repeats every directory and sidecar with each track page.
    size_t before = s->files_entry_count;
    if (((!off || combined) && (!append_files_rows(s, dirs, true, false) ||
            (s->files_show_unsupported && !append_files_rows(s, other, false, false)))) ||
        !append_files_rows(s, tracks, false, true)) {
        s->files_entry_count = before;
        return false;
    }
    copy_str(s->files_mode, sizeof(s->files_mode), mode);
    copy_str(s->files_directory, sizeof(s->files_directory), dir);
    copy_str(s->files_parent_directory, sizeof(s->files_parent_directory), parent);
    copy_str(c->files_listing_key, sizeof(c->files_listing_key), key);
    s->files_page_entries = combined;
    s->files_total = (int)total;
    s->files_offset = off + (int)count;
    s->files_loaded = !more->u.b;
    s->files_read = MZT_READ_READY;
    if (s->files_loaded) ++s->files_revision;
    return true;
}

/* ---- Folder cache ----
 * Every folder read goes through a small queue of fetches. A fetch fills the
 * cached listing directly while nothing complete is held for the folder;
 * otherwise its pages are held aside and replace the listing at the end. */

static bool files_same_folder(const char *a_dir, bool a_show, const char *b_dir, bool b_show) {
    return a_show == b_show && strcmp(a_dir, b_dir) == 0;
}

static bool files_is_shown(const mzt_ipc *c, const char *directory, bool show_unsupported) {
    return c->files != NULL && c->files->shown &&
           files_same_folder(c->st.files_directory, c->st.files_show_unsupported, directory, show_unsupported);
}

static files_cached *files_cache_find(const mzt_ipc *c, const char *directory, bool show_unsupported) {
    if (c->files == NULL) return NULL;
    for (size_t i = 0U; i < c->files->count; ++i) {
        files_cached *e = c->files->cached[i];
        if (files_same_folder(e->listing.directory, e->listing.show_unsupported, directory, show_unsupported)) return e;
    }
    return NULL;
}

static files_fetch *files_fetch_find(const mzt_ipc *c, const char *directory, bool show_unsupported) {
    if (c->files == NULL) return NULL;
    for (size_t i = 0U; i < c->files->fetch_count; ++i) {
        files_fetch *f = c->files->fetches[i];
        if (files_same_folder(f->directory, f->show_unsupported, directory, show_unsupported)) return f;
    }
    return NULL;
}

static files_fetch *files_fetch_by_serial(const mzt_ipc *c, uint64_t serial) {
    if (c->files == NULL) return NULL;
    for (size_t i = 0U; i < c->files->fetch_count; ++i) {
        if (c->files->fetches[i]->serial == serial) return c->files->fetches[i];
    }
    return NULL;
}

static void files_cached_free(files_cached *e) {
    if (e == NULL) return;
    free(e->listing.entries);
    free(e);
}

static void files_fetch_remove(mzt_ipc *c, files_fetch *f) {
    files_store *store = c->files;
    for (size_t i = 0U; i < store->fetch_count; ++i) {
        if (store->fetches[i] != f) continue;
        store->fetches[i] = store->fetches[--store->fetch_count];
        files_cached_free(f->build);
        free(f);
        return;
    }
}

static void files_fetches_drop(mzt_ipc *c) {
    if (c == NULL || c->files == NULL) return;
    while (c->files->fetch_count > 0U) files_fetch_remove(c, c->files->fetches[0]);
    if (c->files->shown && c->st.files_read == MZT_READ_LOADING) c->st.files_read = MZT_READ_IDLE;
}

void mzt_ipc_files_cache_clear(mzt_ipc *c) {
    if (c == NULL || c->files == NULL) return;
    files_fetches_drop(c);
    for (size_t i = 0U; i < c->files->count; ++i) files_cached_free(c->files->cached[i]);
    c->files->count = 0U;
    c->files->shown = false;
}

static void files_cached_touch(files_store *store, files_cached *e) {
    e->listing.used_seq = ++store->clock;
    e->touched_ms = ipc_now_ms();
}

/* The shown folder, its ancestors, folders being read and folders on screen stay. */
static bool files_cached_pinned(const mzt_ipc *c, const files_cached *e, double now_ms) {
    const mzt_files_listing *l = &e->listing;
    if (c->files->shown && l->show_unsupported == c->st.files_show_unsupported) {
        const char *shown = c->st.files_directory;
        size_t len = strlen(l->directory);
        if (strncmp(shown, l->directory, len) == 0 &&
            (shown[len] == '\0' || shown[len] == '/' || strcmp(l->directory, "/") == 0)) return true;
    }
    return now_ms - e->touched_ms < (double)FILES_DRAWN_MS ||
           files_fetch_find(c, l->directory, l->show_unsupported) != NULL;
}

static void files_cache_trim(mzt_ipc *c) {
    files_store *store = c->files;
    const double now_ms = ipc_now_ms();
    size_t bytes = 0U;
    for (size_t i = 0U; i < store->count; ++i) {
        bytes += sizeof(files_cached) + store->cached[i]->listing.cap * sizeof(mzt_file_entry);
    }
    while (bytes > (size_t)FILES_CACHE_MAX_BYTES) {
        size_t victim = store->count;
        for (size_t i = 0U; i < store->count; ++i) {
            if (files_cached_pinned(c, store->cached[i], now_ms)) continue;
            if (victim == store->count ||
                store->cached[i]->listing.used_seq < store->cached[victim]->listing.used_seq) victim = i;
        }
        if (victim == store->count) return;
        bytes -= sizeof(files_cached) + store->cached[victim]->listing.cap * sizeof(mzt_file_entry);
        files_cached_free(store->cached[victim]);
        store->cached[victim] = store->cached[--store->count];
    }
}

static files_cached *files_cached_new(const char *directory, bool show_unsupported) {
    files_cached *e = (files_cached *)calloc(1U, sizeof(*e));
    if (e == NULL) return NULL;
    copy_str(e->listing.directory, sizeof(e->listing.directory), directory);
    e->listing.show_unsupported = show_unsupported;
    return e;
}

static files_cached *files_cache_add(mzt_ipc *c, const char *directory, bool show_unsupported) {
    files_store *store = c->files;
    if (store->count >= store->cap) {
        size_t ncap = store->cap == 0U ? 32U : store->cap * 2U;
        files_cached **grown = (files_cached **)realloc(store->cached, ncap * sizeof(*grown));
        if (grown == NULL) return NULL;
        store->cached = grown;
        store->cap = ncap;
    }
    files_cached *e = files_cached_new(directory, show_unsupported);
    if (e == NULL) return NULL;
    files_cached_touch(store, e);
    store->cached[store->count++] = e;
    return e;
}

static void files_cache_mark_stale(mzt_ipc *c) {
    if (c->files == NULL) return;
    for (size_t i = 0U; i < c->files->count; ++i) c->files->cached[i]->listing.checked_at_ms = 0.0;
    for (size_t i = 0U; i < c->files->fetch_count; ++i) c->files->fetches[i]->stale = true;
}

static void files_cache_rate(mzt_ipc *c, const char *path, const char *conn_id, int rating) {
    if (c->files == NULL || (conn_id != NULL && conn_id[0] != '\0')) return;
    if (path == NULL || path[0] == '\0') path = c->st.current_path;
    if (path[0] == '\0') return;
    if (rating < 0 || rating > 100) rating = -1;
    for (size_t i = 0U; i < c->files->count; ++i) {
        mzt_files_listing *l = &c->files->cached[i]->listing;
        for (size_t row = 0U; row < l->count; ++row) {
            mzt_file_entry *entry = &l->entries[row];
            if (!entry->is_audio || entry->rating == rating || strcmp(entry->full_path, path) != 0) continue;
            entry->rating = rating;
        }
    }
}

/* Copies a listing into the state fields. Rows before `from` are already there
 * when a page was appended to the listing on show. */
static void files_publish(mzt_ipc *c, const files_cached *e, size_t from) {
    mzt_ipc_state *s = &c->st;
    const mzt_files_listing *l = &e->listing;
    if (from != s->files_entry_count || from > l->count) from = 0U;
    ++s->state_version;
    if (l->count > s->files_entry_cap) {
        size_t cap = s->files_entry_cap ? s->files_entry_cap : 64U;
        while (cap < l->count) cap *= 2U;
        mzt_file_entry *grown = (mzt_file_entry *)realloc(s->files_entries, cap * sizeof(*grown));
        if (grown == NULL) {
            s->files_entry_count = 0U;
            s->files_loaded = false;
            s->files_read = MZT_READ_ERROR;
            mzt_read_failure *failure = &s->read_failures[MZT_READ_SCOPE_FILES];
            failure->has_data = false;
            failure->failed_request = c->next_request_id + 1U;
            copy_str(failure->message, sizeof(failure->message), "Not enough memory to list this directory.");
            return;
        }
        s->files_entries = grown;
        s->files_entry_cap = cap;
    }
    if (l->count > from) {
        memcpy(s->files_entries + from, l->entries + from, (l->count - from) * sizeof(*l->entries));
    }
    s->files_entry_count = l->count;
    copy_str(s->files_parent_directory, sizeof(s->files_parent_directory), l->parent_directory);
    s->files_page_entries = e->combined;
    s->files_total = l->total;
    s->files_offset = e->next_offset;
    s->files_loaded = l->complete;
    s->files_read = l->failed ? MZT_READ_ERROR : l->complete ? MZT_READ_READY : MZT_READ_LOADING;
    mzt_read_failure *failure = &s->read_failures[MZT_READ_SCOPE_FILES];
    *failure = (mzt_read_failure){.has_data = l->complete};
    if (l->failed) {
        failure->failed_request = e->failed_request;
        copy_str(failure->message, sizeof(failure->message), e->error);
    }
    ++s->files_revision;
}

/* A check that found the held listing current. The rows on show stay as they are. */
static void files_checked(mzt_ipc *c, files_cached *e, double checked_at_ms) {
    mzt_ipc_state *s = &c->st;
    e->listing.checked_at_ms = checked_at_ms;
    e->listing.failed = false;
    files_cached_touch(c->files, e);
    if (!files_is_shown(c, e->listing.directory, e->listing.show_unsupported)) return;
    if (s->files_read != MZT_READ_READY) {
        s->files_read = MZT_READ_READY;
        s->read_failures[MZT_READ_SCOPE_FILES] = (mzt_read_failure){.has_data = true};
    }
    /* The view may be waiting for the check itself, to say that a file is missing. */
    ++s->state_version;
}

static void files_fetch_failed(mzt_ipc *c, files_fetch *f, uint64_t request, const char *message) {
    files_cached *e = files_cache_find(c, f->directory, f->show_unsupported);
    if (e == NULL) e = files_cache_add(c, f->directory, f->show_unsupported);
    const bool shown = files_is_shown(c, f->directory, f->show_unsupported);
    if (request == 0ULL) request = c->next_request_id + 1U;
    if (e != NULL) {
        e->listing.failed = true;
        e->listing.checked_at_ms = f->asked_ms;
        e->failed_request = request;
        copy_str(e->error, sizeof(e->error), message);
        files_cached_touch(c->files, e);
    }
    files_fetch_remove(c, f);
    if (shown) {
        mzt_read_failure *failure = &c->st.read_failures[MZT_READ_SCOPE_FILES];
        c->st.files_read = MZT_READ_ERROR;
        failure->failed_request = request;
        failure->has_data = c->st.files_loaded;
        copy_str(failure->message, sizeof(failure->message), message);
        ++c->st.state_version;
    }
}

static bool files_fetch_send(mzt_ipc *c, files_fetch *f) {
    char qd[PATH_MAX * 6 + 4], qk[sizeof(((mzt_files_listing *)0)->listing_key) * 6U + 4U];
    char guard[sizeof(qk) + 16U] = "", buf[sizeof(qd) + sizeof(guard) + 256U];
    const files_cached *held = files_cache_find(c, f->directory, f->show_unsupported);
    f->keyed = false;
    if (f->offset > 0) {
        const files_cached *base = f->build != NULL ? f->build : held;
        if (base != NULL && base->listing.listing_key[0] != '\0') {
            if (mzt_json_quote(base->listing.listing_key, qk, sizeof(qk)) == 0U) return false;
            snprintf(guard, sizeof(guard), ",\"basis\":%s", qk);
        }
    } else {
        /* The key names the members of the folder, so a listing whose details may
         * have changed is read in full. */
        if (held != NULL && held->listing.complete && held->listing.checked_at_ms > 0.0 &&
            held->listing.listing_key[0] != '\0' && !f->restarted) {
            if (mzt_json_quote(held->listing.listing_key, qk, sizeof(qk)) == 0U) return false;
            snprintf(guard, sizeof(guard), ",\"if_key\":%s", qk);
            f->keyed = true;
        }
        f->stale = false;
    }
    if (mzt_json_quote(f->directory, qd, sizeof(qd)) == 0U) return false;
    int n = snprintf(buf, sizeof(buf),
                     "{\"command\":\"files-list\",\"args\":{\"mode\":\"system\",\"directory\":%s,"
                     "\"offset\":%d,\"limit\":%d,\"page_entries\":true,\"show_unsupported\":%s%s}}",
                     qd, f->offset, (int)FILES_FOLDER_PAGE, f->show_unsupported ? "true" : "false", guard);
    if (n < 0 || (size_t)n >= sizeof(buf)) return false;
    return send_json_line_full(c, buf, REQ_FILES_FOLDER, f->offset, FILES_FOLDER_PAGE,
                               (int64_t)f->serial, NULL, NULL);
}

/* Urgent folders go first, then the most recently asked for. */
static void files_fetch_pump(mzt_ipc *c) {
    while (c->files != NULL && c->fd >= 0) {
        files_fetch *next = NULL;
        int in_flight = 0;
        for (size_t i = 0U; i < c->files->fetch_count; ++i) {
            files_fetch *f = c->files->fetches[i];
            if (f->sent) {
                ++in_flight;
            } else if (next == NULL || (f->urgent && !next->urgent) ||
                       (f->urgent == next->urgent && f->order > next->order)) {
                next = f;
            }
        }
        if (next == NULL || in_flight >= FILES_FETCH_IN_FLIGHT) return;
        const uint64_t serial = next->serial;
        next->sent = true;
        if (files_fetch_send(c, next)) continue;
        /* A write error disconnects, which already dropped every fetch. */
        next = files_fetch_by_serial(c, serial);
        if (next != NULL) files_fetch_failed(c, next, 0ULL, "Could not request the directory listing.");
        return;
    }
}

static int files_summary_count(const mzt_json *summary, const char *name) {
    const double value = mzt_json_num(mzt_json_get(summary, name), -1);
    return value >= 0 && value <= 10000000 ? (int)value : -1;
}

static void files_summary_read(mzt_files_summary *out, const mzt_json *summary) {
    memset(out, 0, sizeof(*out));
    const bool given = summary != NULL && summary->type == MZT_JSON_OBJECT;
    out->valid = given;
    out->track_count = out->dir_count = out->other_count = out->in_library_count = -1;
    out->duration_sec = -1.0;
    if (!given) return;
    out->track_count = files_summary_count(summary, "track_count");
    out->dir_count = files_summary_count(summary, "dir_count");
    out->other_count = files_summary_count(summary, "other_count");
    out->in_library_count = files_summary_count(summary, "in_library_count");
    const double length_ms = mzt_json_num(mzt_json_get(summary, "duration_ms"), -1);
    if (length_ms >= 0) out->duration_sec = length_ms / 1000.0;
    out->size_bytes = mzt_json_u64(mzt_json_get(summary, "size_bytes"), 0ULL);
    const char *cover = mzt_json_str(mzt_json_get(summary, "representative_path"), "");
    if (strlen(cover) < sizeof(out->cover_path)) copy_str(out->cover_path, sizeof(out->cover_path), cover);
    copy_str(out->title, sizeof(out->title), mzt_json_str(mzt_json_get(summary, "title"), ""));
    copy_str(out->artist, sizeof(out->artist), mzt_json_str(mzt_json_get(summary, "artist"), ""));
    copy_str(out->codec, sizeof(out->codec), mzt_json_str(mzt_json_get(summary, "codec"), ""));
    const mzt_json *year = mzt_json_get(summary, "year");
    if (year != NULL && year->type == MZT_JSON_STRING) {
        copy_str(out->year, sizeof(out->year), mzt_json_str(year, ""));
    } else {
        const int number = files_summary_count(summary, "year");
        if (number > 0) snprintf(out->year, sizeof(out->year), "%d", number);
    }
    const int rate = files_summary_count(summary, "sample_rate_hz");
    const int depth = files_summary_count(summary, "bit_depth");
    const int rating = files_summary_count(summary, "average_rating");
    out->sample_rate_hz = rate > 0 ? rate : 0;
    out->bit_depth = depth > 0 ? depth : 0;
    out->average_rating = rating > 0 ? rating : 0;
}

/* Members the runtime did not send come from the rows received so far. */
static void files_summary_fill(files_cached *e) {
    mzt_files_listing *l = &e->listing;
    int tracks = 0, dirs = 0, other = 0, in_library = 0;
    double duration = 0.0;
    uint64_t bytes = 0U;
    const char *cover = "";
    for (size_t i = 0U; i < l->count; ++i) {
        const mzt_file_entry *entry = &l->entries[i];
        if (entry->is_dir) {
            ++dirs;
        } else if (entry->is_audio) {
            ++tracks;
            if (entry->in_library) ++in_library;
            if (entry->duration_sec > 0.0) duration += entry->duration_sec;
            bytes += entry->size_bytes;
            if (cover[0] == '\0' && strlen(entry->full_path) < sizeof(l->summary.cover_path)) cover = entry->full_path;
        } else {
            ++other;
        }
    }
    l->summary = e->given;
    l->summary.valid = e->given.valid || l->complete;
    if (l->summary.track_count < 0) l->summary.track_count = tracks;
    if (l->summary.dir_count < 0) l->summary.dir_count = dirs;
    if (l->summary.other_count < 0) l->summary.other_count = other;
    if (l->summary.in_library_count < 0) l->summary.in_library_count = in_library;
    if (l->summary.duration_sec < 0.0) l->summary.duration_sec = duration;
    if (l->summary.size_bytes == 0U) l->summary.size_bytes = bytes;
    if (l->summary.cover_path[0] == '\0') copy_str(l->summary.cover_path, sizeof(l->summary.cover_path), cover);
}

static bool files_same_summary(const mzt_files_summary *a, const mzt_files_summary *b) {
    return a->valid == b->valid && a->track_count == b->track_count && a->dir_count == b->dir_count &&
           a->other_count == b->other_count && a->in_library_count == b->in_library_count &&
           fabs(a->duration_sec - b->duration_sec) < 0.0005 && a->size_bytes == b->size_bytes &&
           a->sample_rate_hz == b->sample_rate_hz && a->bit_depth == b->bit_depth &&
           a->average_rating == b->average_rating && strcmp(a->cover_path, b->cover_path) == 0 &&
           strcmp(a->title, b->title) == 0 && strcmp(a->artist, b->artist) == 0 &&
           strcmp(a->year, b->year) == 0 && strcmp(a->codec, b->codec) == 0;
}

static bool files_same_listing(const mzt_files_listing *a, const mzt_files_listing *b) {
    return a->complete && b->complete && a->offline == b->offline && a->total == b->total &&
           a->count == b->count && strcmp(a->parent_directory, b->parent_directory) == 0 &&
           files_same_summary(&a->summary, &b->summary) &&
           (a->count == 0U || memcmp(a->entries, b->entries, a->count * sizeof(*a->entries)) == 0);
}

static void files_fetch_restart(files_fetch *f) {
    f->restarted = true;
    f->offset = 0;
    files_cached_free(f->build);
    f->build = NULL;
}

static void apply_files_folder_page(mzt_ipc *c, files_fetch *f, const pending_req *pr, const mzt_json *msg,
                                    size_t raw_len) {
    static const char *const bad_page = "Directory changed or page incomplete. Retry to reload.";
    files_cached *held = files_cache_find(c, f->directory, f->show_unsupported);
    if (mzt_json_bool(mzt_json_get(msg, "unchanged"), false)) {
        if (f->offset == 0 && f->keyed && held != NULL && held->listing.complete) {
            const double checked = f->stale ? 0.0 : f->asked_ms;
            files_fetch_remove(c, f);
            files_checked(c, held, checked);
        } else if (!f->restarted) {
            files_fetch_restart(f);
        } else {
            files_fetch_failed(c, f, pr->req_id, bad_page);
        }
        return;
    }
    const mzt_json *dir_value = mzt_json_get(msg, "directory");
    const char *dir = mzt_json_str(dir_value, "");
    const char *parent = mzt_json_str(mzt_json_get(msg, "parent_directory"), "");
    const mzt_json *dirs = mzt_json_get(msg, "directories");
    const mzt_json *tracks = mzt_json_get(msg, "tracks");
    const mzt_json *other = mzt_json_get(msg, "unsupported_files");
    const mzt_json *more = mzt_json_get(msg, "has_more");
    const mzt_json *key_value = mzt_json_get(msg, "listing_key");
    const char *key = mzt_json_str(key_value, "");
    const bool combined = mzt_json_bool(mzt_json_get(msg, "page_entries"), false);
    const double total = mzt_json_num(mzt_json_get(msg, "total_count"), -1);
    const int off = f->offset;
    size_t count = mzt_json_len(tracks);
    if (combined) count += mzt_json_len(dirs) + mzt_json_len(other);
    if (raw_len > 1024U * 1024U || !dirs || dirs->type != MZT_JSON_ARRAY ||
        !tracks || tracks->type != MZT_JSON_ARRAY || (other && other->type != MZT_JSON_ARRAY) ||
        (!f->show_unsupported && mzt_json_len(other)) ||
        (combined && key[0] == '\0') || strlen(key) >= sizeof(held->listing.listing_key) ||
        (key[0] != '\0' && strlen(key) != mzt_json_len(key_value)) ||
        strlen(parent) >= PATH_MAX || mzt_json_len(dir_value) != strlen(dir) ||
        strcmp(dir, f->directory) != 0 || strcmp(mzt_json_str(mzt_json_get(msg, "mode"), ""), "system") != 0 ||
        mzt_json_num(mzt_json_get(msg, "offset"), -1) != off || count > (size_t)FILES_FOLDER_PAGE ||
        total < off + (double)count || total > 10000000 || floor(total) != total ||
        !more || more->type != MZT_JSON_BOOL || more->u.b != (off + (double)count < total) ||
        (more->u.b && !count)) {
        files_fetch_failed(c, f, pr->req_id, bad_page);
        return;
    }

    files_cached *target = NULL;
    if (off > 0) {
        target = f->build != NULL ? f->build : (held != NULL && !held->listing.complete ? held : NULL);
        if (target == NULL || target->next_offset != off || target->combined != combined ||
            target->listing.total != (int)total || strcmp(target->listing.listing_key, key) != 0) {
            if (f->restarted) files_fetch_failed(c, f, pr->req_id, bad_page);
            else files_fetch_restart(f);
            return;
        }
    } else {
        files_cached_free(f->build);
        f->build = NULL;
        if (held != NULL && (held->listing.complete || held->listing.count > 0U)) {
            f->build = files_cached_new(f->directory, f->show_unsupported);
            target = f->build;
        } else {
            target = held != NULL ? held : files_cache_add(c, f->directory, f->show_unsupported);
        }
        if (target == NULL) {
            files_fetch_failed(c, f, pr->req_id, "Not enough memory to list this directory.");
            return;
        }
        copy_str(target->listing.parent_directory, sizeof(target->listing.parent_directory), parent);
        copy_str(target->listing.listing_key, sizeof(target->listing.listing_key), key);
        target->listing.total = (int)total;
        target->listing.offline = mzt_json_bool(mzt_json_get(msg, "offline"), false);
        target->combined = combined;
        files_summary_read(&target->given, mzt_json_get(msg, "summary"));
    }

    mzt_files_listing *l = &target->listing;
    const size_t before = l->count;
    /* A runtime without entry pages repeats every folder and sidecar with each track page. */
    if (((off == 0 || combined) &&
         (!append_files_rows_buf(&l->entries, &l->count, &l->cap, dirs, true, false) ||
          (f->show_unsupported && !append_files_rows_buf(&l->entries, &l->count, &l->cap, other, false, false)))) ||
        !append_files_rows_buf(&l->entries, &l->count, &l->cap, tracks, false, true)) {
        l->count = before;
        files_fetch_failed(c, f, pr->req_id, bad_page);
        return;
    }
    f->offset = target->next_offset = off + (int)count;
    l->failed = false;
    l->complete = !more->u.b;
    l->checked_at_ms = f->stale ? 0.0 : f->asked_ms;
    const bool aside = f->build != NULL;
    if (!aside || l->complete) files_summary_fill(target);
    if (l->complete && l->count > 0U && l->cap > l->count) {
        mzt_file_entry *fit = (mzt_file_entry *)realloc(l->entries, l->count * sizeof(*fit));
        if (fit != NULL) {
            l->entries = fit;
            l->cap = l->count;
        }
    }
    if (aside && !l->complete) return;

    const bool complete = l->complete;
    size_t from = before;
    if (aside) {
        /* The held listing stays put: only its contents are replaced. */
        if (held != NULL && files_same_listing(&held->listing, l)) {
            const double checked = l->checked_at_ms;
            copy_str(held->listing.listing_key, sizeof(held->listing.listing_key), l->listing_key);
            files_fetch_remove(c, f);
            files_checked(c, held, checked);
            return;
        }
        if (held == NULL) held = files_cache_add(c, f->directory, f->show_unsupported);
        if (held == NULL) {
            files_fetch_failed(c, f, pr->req_id, "Not enough memory to list this directory.");
            return;
        }
        free(held->listing.entries);
        *held = *target;
        free(f->build);
        f->build = NULL;
        target = held;
        from = 0U;
    }
    files_cached_touch(c->files, target);
    if (files_is_shown(c, f->directory, f->show_unsupported)) files_publish(c, target, from);
    if (complete) {
        files_fetch_remove(c, f);
        files_cache_trim(c);
    }
}

static void apply_files_folder_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg,
                                     size_t raw_len, bool ok) {
    files_fetch *f = files_fetch_by_serial(c, (uint64_t)pr->aux_id);
    if (f == NULL) return;
    f->sent = false;
    if (ok) {
        apply_files_folder_page(c, f, pr, msg, raw_len);
    } else if (f->offset > 0 && !f->restarted &&
               !strcmp(mzt_json_str(mzt_json_get(msg, "code"), ""), "invalid-request")) {
        /* The folder shrank below this page since its first pages arrived. */
        files_fetch_restart(f);
    } else {
        files_fetch_failed(c, f, pr->req_id, mzt_json_str(mzt_json_get(msg, "error"), "IPC request rejected"));
    }
    files_fetch_pump(c);
}

static files_store *files_store_get(mzt_ipc *c) {
    if (c->files == NULL) c->files = (files_store *)calloc(1U, sizeof(*c->files));
    return c->files;
}

const mzt_files_listing *mzt_ipc_files_cached(const mzt_ipc *c, const char *directory, bool show_unsupported) {
    if (c == NULL || directory == NULL) return NULL;
    files_cached *e = files_cache_find(c, directory, show_unsupported);
    if (e == NULL) return NULL;
    files_cached_touch(c->files, e);
    return &e->listing;
}

bool mzt_ipc_files_reading(const mzt_ipc *c, const char *directory, bool show_unsupported) {
    return c != NULL && directory != NULL && files_fetch_find(c, directory, show_unsupported) != NULL;
}

static void files_want(mzt_ipc *c, const char *directory, bool show_unsupported, bool urgent, bool again,
                       double now_ms) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || directory == NULL || directory[0] != '/' ||
        strlen(directory) >= PATH_MAX) return;
    files_store *store = files_store_get(c);
    if (store == NULL) return;
    files_fetch *f = files_fetch_find(c, directory, show_unsupported);
    if (f != NULL) {
        if (urgent) {
            f->urgent = true;
            f->order = ++store->clock;
        }
        return;
    }
    if (now_ms < 1.0) now_ms = 1.0;
    const files_cached *e = files_cache_find(c, directory, show_unsupported);
    const double checked = e != NULL ? e->listing.checked_at_ms : 0.0;
    if (!again && e != NULL && (e->listing.complete || e->listing.failed) && checked > 0.0 &&
        now_ms >= checked && now_ms - checked < (double)FILES_RECHECK_MS) return;
    if (store->fetch_count >= (size_t)FILES_FETCH_MAX) {
        files_fetch *drop = NULL;
        for (size_t i = 0U; i < store->fetch_count; ++i) {
            files_fetch *w = store->fetches[i];
            if (w->sent || (w->urgent && !urgent) || files_is_shown(c, w->directory, w->show_unsupported)) continue;
            if (drop == NULL || (!w->urgent && drop->urgent) ||
                (w->urgent == drop->urgent && w->order < drop->order)) drop = w;
        }
        if (drop == NULL) return;
        files_fetch_remove(c, drop);
    }
    f = (files_fetch *)calloc(1U, sizeof(*f));
    if (f == NULL) return;
    copy_str(f->directory, sizeof(f->directory), directory);
    f->show_unsupported = show_unsupported;
    f->urgent = urgent;
    f->order = ++store->clock;
    f->serial = f->order;
    f->asked_ms = now_ms;
    /* An interrupted read resumes where it stopped. */
    if (e != NULL && !e->listing.complete && checked > 0.0) f->offset = e->next_offset;
    store->fetches[store->fetch_count++] = f;
    if (files_is_shown(c, directory, show_unsupported) && !(e != NULL && e->listing.complete)) {
        c->st.files_read = MZT_READ_LOADING;
        c->st.read_failures[MZT_READ_SCOPE_FILES] = (mzt_read_failure){0};
        ++c->st.state_version;
    }
    files_fetch_pump(c);
}

void mzt_ipc_files_want(mzt_ipc *c, const char *directory, bool show_unsupported, bool urgent, double now_ms) {
    files_want(c, directory, show_unsupported, urgent, false, now_ms);
}

void mzt_ipc_files_recheck(mzt_ipc *c, const char *directory, bool show_unsupported, double now_ms) {
    files_want(c, directory, show_unsupported, true, true, now_ms);
}

bool mzt_ipc_files_show(mzt_ipc *c, const char *directory, bool show_unsupported) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || directory == NULL || directory[0] != '/' ||
        strlen(directory) >= PATH_MAX) return false;
    files_store *store = files_store_get(c);
    if (store == NULL) return false;
    mzt_ipc_state *s = &c->st;
    if (files_is_shown(c, directory, show_unsupported) &&
        s->files_request_generation == s->connection_generation) return true;
    /* Replies to reads that fill the state fields themselves must not replace this folder. */
    ++c->files_list_serial;
    c->read_request_id[MZT_READ_SCOPE_FILES] = 0ULL;
    free(c->read_retry[MZT_READ_SCOPE_FILES].line);
    c->read_retry[MZT_READ_SCOPE_FILES] = (queued_reader_req){0};
    c->files_system = true;
    c->files_restart = false;
    if (directory != s->files_directory) copy_str(s->files_directory, sizeof(s->files_directory), directory);
    copy_str(s->files_mode, sizeof(s->files_mode), "system");
    s->files_show_unsupported = show_unsupported;
    s->files_request_generation = s->connection_generation;
    store->shown = true;
    s->files_entry_count = 0U;
    files_cached *e = files_cache_find(c, s->files_directory, show_unsupported);
    if (e != NULL) {
        files_cached_touch(store, e);
        files_publish(c, e, 0U);
        return true;
    }
    s->files_parent_directory[0] = '\0';
    s->files_offset = 0;
    s->files_total = 0;
    s->files_page_entries = false;
    s->files_loaded = false;
    s->files_read = MZT_READ_LOADING;
    s->read_failures[MZT_READ_SCOPE_FILES] = (mzt_read_failure){0};
    ++s->state_version;
    return true;
}

static bool files_shown_retry(mzt_ipc *c) {
    mzt_ipc_state *s = &c->st;
    if (s->files_read != MZT_READ_ERROR || s->conn != MZT_CONN_CONNECTED ||
        files_fetch_find(c, s->files_directory, s->files_show_unsupported) != NULL) return false;
    files_cached *e = files_cache_find(c, s->files_directory, s->files_show_unsupported);
    /* The user asked, so the recent check does not hold the request back. */
    if (e != NULL) {
        e->listing.failed = false;
        if (e->listing.complete) e->listing.checked_at_ms = 0.0;
    }
    s->files_read = MZT_READ_LOADING;
    s->read_failures[MZT_READ_SCOPE_FILES] = (mzt_read_failure){.has_data = s->files_loaded};
    ++s->state_version;
    mzt_ipc_files_want(c, s->files_directory, s->files_show_unsupported, true, ipc_now_ms());
    return files_fetch_find(c, s->files_directory, s->files_show_unsupported) != NULL;
}

static void parse_history_row_obj(const mzt_json *it, int idx, const char *generation,
                                  mzt_history_row *dst) {
    memset(dst, 0, sizeof(*dst));
    double id = mzt_json_num(mzt_json_get(it, "id"), -1);
    dst->id = id >= 0 && id <= 9007199254740991.0 && id == floor(id) ? (int64_t)id : -1;
    const mzt_json *key = mzt_json_get(it, "listen_id");
    const char *listen = mzt_json_str(key, "");
    if (key) {
        if (mzt_json_len(key) == 33 && strlen(listen) == 33 && !strncmp(listen, "listen_", 7) &&
            listen[7] >= '0' && listen[7] <= '7' && strspn(listen + 7, "0123456789abcdefghjkmnpqrstvwxyz") == 26)
            copy_str(dst->listen_id, sizeof(dst->listen_id), listen);
        else
            dst->id = -1;
    }
    dst->placeholder = !dst->id && !key && !mzt_json_get(it, "locally_recorded") &&
                       !mzt_json_get(it, "listened_at_secs") && !(generation && generation[0]);
    dst->listened_at_secs = mzt_json_i64(mzt_json_get(it, "listened_at_secs"), 0);
    dst->time_known = mzt_json_bool(mzt_json_get(it, "time_known"), !key);
    dst->locally_recorded = mzt_json_bool(mzt_json_get(it, "locally_recorded"),
                                          !key && !mzt_json_get(it, "locally_recorded"));
    parse_track_obj(mzt_json_get(it, "track"), idx, &dst->track);

    const mzt_json *dels = mzt_json_get(it, "deliveries");
    if (dels != NULL && dels->type == MZT_JSON_ARRAY) {
        size_t nd = mzt_json_len(dels);
        int sent_cnt = 0;
        int pend_cnt = 0;
        for (size_t j = 0U; j < nd; ++j) {
            const mzt_json *dl = mzt_json_at(dels, j);
            if (mzt_json_bool(mzt_json_get(dl, "sent"), false)) {
                dst->any_sent = true;
                sent_cnt++;
            } else {
                dst->any_pending = true;
                pend_cnt++;
            }
        }
        if (sent_cnt > 0 && pend_cnt == 0) {
            snprintf(dst->dest_summary, sizeof(dst->dest_summary), "Sent (%d)", sent_cnt);
        } else if (pend_cnt > 0) {
            snprintf(dst->dest_summary, sizeof(dst->dest_summary), "Queued (%d)", pend_cnt);
        } else {
            copy_str(dst->dest_summary, sizeof(dst->dest_summary), "Local");
        }
    } else {
        copy_str(dst->dest_summary, sizeof(dst->dest_summary), "Local");
    }
}

static void promote_history_prefetch_to_visible(mzt_ipc *c) {
    mzt_ipc_state *s = &c->st;
    mzt_hist_prefetch_buf *pf = &c->hist_prefetch;
    free(s->history_rows);
    s->history_rows = pf->rows;
    s->history_count = pf->count;
    s->history_cap = pf->cap;
    pf->rows = NULL;
    pf->count = 0U;
    pf->cap = 0U;
    s->history_total_listens = pf->total_listens;
    s->history_has_more = pf->has_more;
    copy_str(s->history_generation, sizeof(s->history_generation), pf->store_generation);
    s->history_loaded = true;
    s->history_read = MZT_READ_READY;
    s->history_query_serial++;
    /* Supersede any older in-flight ordinary history-list read and clear stale retry state. */
    ++c->history_list_serial;
    c->read_request_id[MZT_READ_SCOPE_HISTORY] = 0ULL;
    free(c->read_retry[MZT_READ_SCOPE_HISTORY].line);
    c->read_retry[MZT_READ_SCOPE_HISTORY] = (queued_reader_req){0};
    free(c->read_base[MZT_READ_SCOPE_HISTORY]);
    c->read_base[MZT_READ_SCOPE_HISTORY] = pf->req_line != NULL ? strdup(pf->req_line) : NULL;
    s->read_failures[MZT_READ_SCOPE_HISTORY] = (mzt_read_failure){.has_data = true};
    ++s->state_version;
    clear_hist_prefetch(c);
}

static void apply_history_prefetch_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    mzt_hist_prefetch_buf *pf = &c->hist_prefetch;
    const bool adopted = pf->adopted &&
                         pf->adopted_list_serial == c->history_list_serial &&
                         pf->scrobble_push_rev == s->scrobble_push_rev &&
                         strcmp(pf->store_generation, s->store_generation) == 0;
    pf->inflight = false;
    if (pf->connection_generation != s->connection_generation ||
        strcmp(pf->store_generation, s->store_generation) != 0) {
        clear_hist_prefetch(c);
        if (adopted) s->history_read = MZT_READ_ERROR;
        return;
    }
    const mzt_json *rows = mzt_json_get(msg, "rows");
    if (rows == NULL || rows->type != MZT_JSON_ARRAY) {
        clear_hist_prefetch(c);
        if (adopted) s->history_read = MZT_READ_ERROR;
        return;
    }
    size_t n = mzt_json_len(rows);
    if (n > 200U) n = 200U;
    if (n > pf->cap) {
        size_t ncap = n < 64U ? 64U : n;
        mzt_history_row *nr = (mzt_history_row *)realloc(pf->rows, ncap * sizeof(*nr));
        if (nr == NULL) {
            clear_hist_prefetch(c);
            if (adopted) s->history_read = MZT_READ_ERROR;
            return;
        }
        pf->rows = nr;
        pf->cap = ncap;
    }
    for (size_t i = 0U; i < n; ++i) {
        parse_history_row_obj(mzt_json_at(rows, i), (int)i, pf->store_generation, &pf->rows[i]);
    }
    pf->count = n;
    pf->total_listens = (int)mzt_json_i64(mzt_json_get(msg, "total_listens"), (int64_t)n);
    if (mzt_json_get(msg, "has_more") != NULL) {
        pf->has_more = mzt_json_bool(mzt_json_get(msg, "has_more"), false);
    } else {
        pf->has_more = (pf->total_listens > 0 && (int)pf->count < pf->total_listens && n > 0U);
    }
    if (n == 0U) pf->has_more = false;
    pf->valid = true;
    if (adopted) {
        promote_history_prefetch_to_visible(c);
    }
}

static void apply_history_list_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->history_read = MZT_READ_ERROR;
    if (strcmp(s->history_generation, s->store_generation)) return;
    s->history_total_listens = (int)mzt_json_i64(mzt_json_get(msg, "total_listens"),
                                                 s->history_total_listens);
    int req_off = (pr != NULL && pr->req_offset > 0) ? pr->req_offset : 0;
    int off = (int)mzt_json_i64(mzt_json_get(msg, "offset"), req_off);
    if (off < 0) off = 0;

    const mzt_json *rows = mzt_json_get(msg, "rows");
    if (rows == NULL || rows->type != MZT_JSON_ARRAY ||
        (off != req_off && !(off < req_off && mzt_json_len(rows) == 0U)) ||
        (req_off > 0 && (size_t)req_off != s->history_count)) return;
    size_t n = mzt_json_len(rows);
    size_t base = (size_t)req_off;
    size_t need = base + n;
    if (need > s->history_cap) {
        size_t ncap = s->history_cap == 0U ? 64U : s->history_cap * 2U;
        while (ncap < need) ncap *= 2U;
        mzt_history_row *nr = (mzt_history_row *)realloc(s->history_rows, ncap * sizeof(*nr));
        if (nr == NULL) return;
        s->history_rows = nr;
        s->history_cap = ncap;
    }
    for (size_t i = 0U; i < n; ++i) {
        parse_history_row_obj(mzt_json_at(rows, i), (int)(base + i), s->history_generation,
                              &s->history_rows[base + i]);
    }
    s->history_count = need;
    if (mzt_json_get(msg, "has_more") != NULL) {
        s->history_has_more = mzt_json_bool(mzt_json_get(msg, "has_more"), false);
    } else {
        s->history_has_more = (s->history_total_listens > 0 &&
                               (int)s->history_count < s->history_total_listens && n > 0U);
    }
    if (n == 0U) s->history_has_more = false;
    s->history_loaded = true;
    s->history_read = MZT_READ_READY;
}

static void apply_history_stats_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const mzt_json *total = mzt_json_get(msg, "total_listens");
    s->history_stats_read = total != NULL ? MZT_READ_READY : MZT_READ_ERROR;
    int total_listens = (int)mzt_json_i64(total, 0);
    s->history_stats_total = total_listens;
    const mzt_json *dests = mzt_json_get(msg, "destinations");
    int dest_cnt = 0;
    int total_sent = 0;
    int total_pend = 0;
    if (dests != NULL && dests->type == MZT_JSON_ARRAY) {
        size_t nd = mzt_json_len(dests);
        dest_cnt = (int)nd;
        for (size_t i = 0U; i < nd; ++i) {
            const mzt_json *d = mzt_json_at(dests, i);
            total_sent += (int)mzt_json_i64(mzt_json_get(d, "sent"), 0);
            total_pend += (int)mzt_json_i64(mzt_json_get(d, "pending"), 0);
        }
    }
    if (dest_cnt > 0) {
        snprintf(s->history_stats_summary, sizeof(s->history_stats_summary),
                 "%d total listens | %d scrobbler(s): %d sent, %d pending",
                 total_listens, dest_cnt, total_sent, total_pend);
    } else {
        snprintf(s->history_stats_summary, sizeof(s->history_stats_summary),
                 "%d total listens recorded locally (no remote scrobblers)",
                 total_listens);
    }
}

static bool push_diff_entry(mzt_ipc_state *s, const char *kind, const char *title,
                            const char *artist, const char *album, const char *path,
                            int old_idx, int new_idx) {
    if (s == NULL) return false;
    if (s->diff_entry_count >= s->diff_entry_cap) {
        size_t ncap = s->diff_entry_cap == 0U ? 32U : s->diff_entry_cap * 2U;
        mzt_diff_entry *ne = (mzt_diff_entry *)realloc(s->diff_entries, ncap * sizeof(*ne));
        if (ne == NULL) return false;
        s->diff_entries = ne;
        s->diff_entry_cap = ncap;
    }
    mzt_diff_entry *dst = &s->diff_entries[s->diff_entry_count++];
    memset(dst, 0, sizeof(*dst));
    copy_str(dst->kind, sizeof(dst->kind), (kind != NULL && kind[0] != '\0') ? kind : "changed");
    copy_str(dst->title, sizeof(dst->title), title != NULL ? title : "");
    copy_str(dst->artist, sizeof(dst->artist), artist != NULL ? artist : "");
    copy_str(dst->album, sizeof(dst->album), album != NULL ? album : "");
    copy_str(dst->path, sizeof(dst->path), path != NULL ? path : "");
    dst->old_index = old_idx;
    dst->new_index = new_idx;
    return true;
}

static void apply_queue_diff_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->diff_loading = false;
    s->diff_loaded = true;
    s->diff_selected_count = 0U;
    copy_str(s->diff_token, sizeof(s->diff_token), mzt_json_str(mzt_json_get(msg, "diff_token"), ""));
    s->diff_can_push_remote = mzt_json_bool(mzt_json_get(msg, "can_push_remote"), false);
    s->diff_entry_count = 0U;
    s->diff_added_count = 0;
    s->diff_removed_count = 0;
    s->diff_moved_count = 0;
    s->diff_ephemeral_count = (int)mzt_json_i64(mzt_json_get(msg, "ephemeral_count"), 0);

    const char *pname = mzt_json_str(mzt_json_get(msg, "playlist_name"), NULL);
    if (pname == NULL || pname[0] == '\0') pname = mzt_json_str(mzt_json_get(msg, "name"), NULL);
    if (pname == NULL || pname[0] == '\0') pname = s->queue_source_name;
    copy_str(s->diff_playlist_name, sizeof(s->diff_playlist_name), pname != NULL ? pname : "");

    const char *sum = mzt_json_str(mzt_json_get(msg, "summary"), NULL);
    if (sum == NULL || sum[0] == '\0') sum = mzt_json_str(mzt_json_get(msg, "compact_summary"), NULL);

    if (mzt_json_get(msg, "added") != NULL && mzt_json_get(msg, "added")->type == MZT_JSON_NUMBER) {
        s->diff_added_count = (int)mzt_json_i64(mzt_json_get(msg, "added"), 0);
    } else if (mzt_json_get(msg, "added_count") != NULL) {
        s->diff_added_count = (int)mzt_json_i64(mzt_json_get(msg, "added_count"), 0);
    }
    if (mzt_json_get(msg, "removed") != NULL && mzt_json_get(msg, "removed")->type == MZT_JSON_NUMBER) {
        s->diff_removed_count = (int)mzt_json_i64(mzt_json_get(msg, "removed"), 0);
    } else if (mzt_json_get(msg, "removed_count") != NULL) {
        s->diff_removed_count = (int)mzt_json_i64(mzt_json_get(msg, "removed_count"), 0);
    }
    if (mzt_json_get(msg, "reordered") != NULL && mzt_json_get(msg, "reordered")->type == MZT_JSON_NUMBER) {
        s->diff_moved_count = (int)mzt_json_i64(mzt_json_get(msg, "reordered"), 0);
    } else if (mzt_json_get(msg, "reordered_count") != NULL) {
        s->diff_moved_count = (int)mzt_json_i64(mzt_json_get(msg, "reordered_count"), 0);
    } else if (mzt_json_get(msg, "moved") != NULL && mzt_json_get(msg, "moved")->type == MZT_JSON_NUMBER) {
        s->diff_moved_count = (int)mzt_json_i64(mzt_json_get(msg, "moved"), 0);
    } else if (mzt_json_get(msg, "moved_count") != NULL) {
        s->diff_moved_count = (int)mzt_json_i64(mzt_json_get(msg, "moved_count"), 0);
    }

    const mzt_json *arr = mzt_json_get(msg, "entries");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) arr = mzt_json_get(msg, "diff_entries");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) arr = mzt_json_get(msg, "hunks");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) arr = mzt_json_get(msg, "changes");
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) arr = mzt_json_get(msg, "items");

    int counted_add = 0, counted_rem = 0, counted_mov = 0;
    if (arr != NULL && arr->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(arr);
        for (size_t i = 0U; i < n; ++i) {
            const mzt_json *it = mzt_json_at(arr, i);
            if (it == NULL || it->type != MZT_JSON_OBJECT) continue;
            const char *kind = mzt_json_str(mzt_json_get(it, "kind"), NULL);
            if (kind == NULL || kind[0] == '\0') kind = mzt_json_str(mzt_json_get(it, "op"), NULL);
            if (kind == NULL || kind[0] == '\0') kind = mzt_json_str(mzt_json_get(it, "type"), "changed");
            const mzt_json *tr = mzt_json_get(it, "track");
            const mzt_json *src = (tr != NULL && tr->type == MZT_JSON_OBJECT) ? tr : it;
            const char *title = mzt_json_str(mzt_json_get(src, "title"), NULL);
            if (title == NULL || title[0] == '\0') title = mzt_json_str(mzt_json_get(it, "label"), "");
            const char *artist = mzt_json_str(mzt_json_get(src, "artist"), "");
            const char *album = mzt_json_str(mzt_json_get(src, "album"), "");
            const char *path = mzt_json_str(mzt_json_get(src, "path"), "");
            if (title[0] == '\0' && path[0] != '\0') {
                const char *sl = strrchr(path, '/');
                title = (sl != NULL && sl[1] != '\0') ? sl + 1 : path;
            }
            int oi = (int)mzt_json_i64(mzt_json_get(it, "old_index"),
                                       mzt_json_i64(mzt_json_get(it, "playlist_index"), -1));
            int ni = (int)mzt_json_i64(mzt_json_get(it, "new_index"),
                                       mzt_json_i64(mzt_json_get(it, "queue_index"), -1));
            if (strcmp(kind, "added") == 0 || strcmp(kind, "add") == 0 || strcmp(kind, "+") == 0) {
                counted_add++;
                kind = "added";
            } else if (strcmp(kind, "removed") == 0 || strcmp(kind, "remove") == 0 || strcmp(kind, "-") == 0) {
                counted_rem++;
                kind = "removed";
            } else if (strcmp(kind, "reordered") == 0 || strcmp(kind, "moved") == 0 || strcmp(kind, "move") == 0 || strcmp(kind, "~") == 0) {
                counted_mov++;
                kind = "reordered";
            }
            if (!push_diff_entry(s, kind, title, artist, album, path, oi, ni)) break;
            const int64_t hunk_id = mzt_json_i64(mzt_json_get(it, "hunk_id"), -1);
            if (s->diff_token[0] && hunk_id >= 0 && hunk_id <= INT_MAX) {
                mzt_diff_entry *entry = &s->diff_entries[s->diff_entry_count - 1U];
                entry->hunk_id = (int)hunk_id;
                entry->selectable = true;
            }
        }
    } else {
        const mzt_json *added_arr = mzt_json_get(msg, "added_tracks");
        if (added_arr == NULL || added_arr->type != MZT_JSON_ARRAY) {
            const mzt_json *ja = mzt_json_get(msg, "added");
            if (ja != NULL && ja->type == MZT_JSON_ARRAY) added_arr = ja;
        }
        if (added_arr != NULL && added_arr->type == MZT_JSON_ARRAY) {
            size_t na = mzt_json_len(added_arr);
            for (size_t i = 0U; i < na; ++i) {
                const mzt_json *it = mzt_json_at(added_arr, i);
                if (it != NULL && it->type == MZT_JSON_OBJECT) {
                    push_diff_entry(s, "added",
                                    mzt_json_str(mzt_json_get(it, "title"), ""),
                                    mzt_json_str(mzt_json_get(it, "artist"), ""),
                                    mzt_json_str(mzt_json_get(it, "album"), ""),
                                    mzt_json_str(mzt_json_get(it, "path"), ""),
                                    -1, (int)i);
                    counted_add++;
                }
            }
        }
        const mzt_json *rem_arr = mzt_json_get(msg, "removed_tracks");
        if (rem_arr == NULL || rem_arr->type != MZT_JSON_ARRAY) {
            const mzt_json *jr = mzt_json_get(msg, "removed");
            if (jr != NULL && jr->type == MZT_JSON_ARRAY) rem_arr = jr;
        }
        if (rem_arr != NULL && rem_arr->type == MZT_JSON_ARRAY) {
            size_t nr = mzt_json_len(rem_arr);
            for (size_t i = 0U; i < nr; ++i) {
                const mzt_json *it = mzt_json_at(rem_arr, i);
                if (it != NULL && it->type == MZT_JSON_OBJECT) {
                    push_diff_entry(s, "removed",
                                    mzt_json_str(mzt_json_get(it, "title"), ""),
                                    mzt_json_str(mzt_json_get(it, "artist"), ""),
                                    mzt_json_str(mzt_json_get(it, "album"), ""),
                                    mzt_json_str(mzt_json_get(it, "path"), ""),
                                    (int)i, -1);
                    counted_rem++;
                }
            }
        }
    }

    if (s->diff_added_count == 0 && counted_add > 0) s->diff_added_count = counted_add;
    if (s->diff_removed_count == 0 && counted_rem > 0) s->diff_removed_count = counted_rem;
    if (s->diff_moved_count == 0 && counted_mov > 0) s->diff_moved_count = counted_mov;

    if (sum != NULL && sum[0] != '\0') {
        copy_str(s->diff_summary, sizeof(s->diff_summary), sum);
    } else if (s->diff_added_count == 0 && s->diff_removed_count == 0 && s->diff_moved_count == 0 &&
               s->diff_entry_count == 0U) {
        copy_str(s->diff_summary, sizeof(s->diff_summary), "Queue matches linked playlist");
    } else {
        snprintf(s->diff_summary, sizeof(s->diff_summary),
                 "+%d added, -%d removed, ~%d reordered",
                 s->diff_added_count, s->diff_removed_count, s->diff_moved_count);
    }
}

static void apply_scrobblers_backfill_obj(mzt_ipc_state *s, const mzt_json *bf) {
    if (s == NULL || bf == NULL || bf->type != MZT_JSON_OBJECT) return;
    mzt_scrobbler_backfill *b = &s->scrobbler_backfill;
    b->running = mzt_json_bool(mzt_json_get(bf, "running"), false);
    copy_str(b->service, sizeof(b->service), mzt_json_str(mzt_json_get(bf, "service"), ""));
    int imp = (int)mzt_json_i64(mzt_json_get(bf, "imported"), -1);
    if (imp < 0) imp = (int)mzt_json_i64(mzt_json_get(bf, "inserted"), -1);
    if (imp < 0) imp = (int)mzt_json_i64(mzt_json_get(bf, "processed"), 0);
    b->imported = imp;
    int tot = (int)mzt_json_i64(mzt_json_get(bf, "total"), -1);
    if (tot < 0) tot = (int)mzt_json_i64(mzt_json_get(bf, "total_listens"), -1);
    if (tot < 0) tot = (int)mzt_json_i64(mzt_json_get(bf, "stored_total"), 0);
    b->total = tot;
    if (mzt_json_get(bf, "progress") != NULL) {
        b->progress = mzt_json_num(mzt_json_get(bf, "progress"), -1.0);
    } else if (b->total > 0 && b->imported >= 0) {
        b->progress = (double)b->imported / (double)b->total;
        if (b->progress > 1.0) b->progress = 1.0;
    } else {
        b->progress = -1.0;
    }
    const char *mtxt = mzt_json_str(mzt_json_get(bf, "message"), NULL);
    if (mtxt == NULL || mtxt[0] == '\0') mtxt = mzt_json_str(mzt_json_get(bf, "last_message"), "");
    copy_str(b->message, sizeof(b->message), mtxt);
    b->can_resume_lb = mzt_json_bool(mzt_json_get(bf, "can_resume_lb"), false);

    /* Sync to transient bottom status bar job state. */
    s->backfill_running = b->running;
    s->backfill_progress = b->progress;
    if (b->running) {
        if (b->message[0] != '\0') {
            copy_str(s->backfill_text, sizeof(s->backfill_text), b->message);
        } else if (b->total > 0) {
            snprintf(s->backfill_text, sizeof(s->backfill_text), "Backfilling %s (%d / %d)",
                     b->service[0] ? b->service : "scrobbles", b->imported, b->total);
        } else {
            snprintf(s->backfill_text, sizeof(s->backfill_text), "Backfilling %s...",
                     b->service[0] ? b->service : "scrobbles");
        }
    } else {
        s->backfill_text[0] = '\0';
    }
}

/* A burst of changes needs at most one automatic read in flight and one
 * follow-up. Invalidate the old serial before processing another reply. */
static void schedule_scrobblers_refresh(mzt_ipc *c) {
    ++c->scrobblers_serial;
    c->scrobblers_refresh_needed = true;
    c->st.scrobblers_requested_rev = c->st.scrobble_push_rev;
    c->st.scrobblers_read = MZT_READ_LOADING;
}

static void apply_scrobbler_switch(mzt_ipc_state *s, const char *key, bool value) {
    if (!key[0]) {
        s->scrobblers_offline = value;
        s->scrobblers_offline_known = true;
        return;
    }
    for (size_t i = 0; i < s->scrobbler_count; ++i) {
        if (!strcmp(s->scrobblers[i].id, key)) {
            mzt_scrobbler_dest *dest = &s->scrobblers[i];
            if (dest->enabled != value && strcmp(dest->health, "busy")) {
                dest->can_resume = false;
                dest->last_error[0] = 0;
                dest->status_text[0] = 0;
                dest->health[0] = 0;
            }
            dest->enabled = value;
            return;
        }
    }
}

static bool scrobble_threshold_valid(int percent, int seconds) {
    return percent >= 1 && percent <= 100 && seconds >= 1 && seconds <= 3600;
}

static bool json_parse_strict_threshold_int(const mzt_json *v, int min_val, int max_val, int *out) {
    if (v == NULL || v->type != MZT_JSON_NUMBER || out == NULL) return false;
    double num = mzt_json_num(v, 0.0);
    if (!isfinite(num) || floor(num) != num) return false;
    if (num < (double)min_val || num > (double)max_val) return false;
    *out = (int)num;
    return true;
}

static void apply_scrobble_threshold(mzt_ipc_state *s, int percent, int seconds) {
    s->scrobble_percent = percent;
    s->scrobble_min_secs = seconds;
}

static bool apply_scrobblers_status_reply(mzt_ipc *c, const mzt_json *msg) {
    const mzt_json *dests = mzt_json_get(msg, "destinations");
    const mzt_json *offline = mzt_json_get(msg, "offline");
    if (!dests || dests->type != MZT_JSON_ARRAY || (offline && offline->type != MZT_JSON_BOOL)) return false;
    size_t n = mzt_json_len(dests);
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *d = mzt_json_at(dests, i);
        const mzt_json *key = mzt_json_get(d, "id");
        const char *id = mzt_json_str(key, "");
        const mzt_json *enabled = mzt_json_get(d, "enabled");
        const mzt_json *reserved = mzt_json_get(d, "reserved");
        if (!id[0] || isspace((unsigned char)id[0]) || isspace((unsigned char)id[strlen(id) - 1]) ||
            strlen(id) != mzt_json_len(key) || strlen(id) >= sizeof(c->st.scrobblers->id) ||
            !mzt_json_str(mzt_json_get(d, "name"), "")[0] ||
            (enabled && enabled->type != MZT_JSON_BOOL) || (reserved && reserved->type != MZT_JSON_BOOL))
            return false;
        for (size_t j = 0; j < i; ++j) {
            if (!strcmp(id, mzt_json_str(mzt_json_get(mzt_json_at(dests, j), "id"), ""))) return false;
        }
    }
    if (n > c->st.scrobbler_cap) {
        if (n > SIZE_MAX / sizeof(mzt_scrobbler_dest)) return false;
        mzt_scrobbler_dest *rows = realloc(c->st.scrobblers, n * sizeof(*rows));
        if (!rows) return false;
        c->st.scrobblers = rows;
        c->st.scrobbler_cap = n;
    }
    mzt_ipc_state *s = &c->st;
    ++c->scrobblers_authority;
    if (offline) apply_scrobbler_switch(s, "", mzt_json_bool(offline, false));
    int parsed_pct = 0;
    int parsed_secs = 0;
    if (json_parse_strict_threshold_int(mzt_json_get(msg, "scrobble_percent"), 1, 100, &parsed_pct)) {
        s->scrobble_percent = parsed_pct;
    } else if (s->scrobble_percent <= 0) {
        s->scrobble_percent = 50;
    }
    if (json_parse_strict_threshold_int(mzt_json_get(msg, "scrobble_min_secs"), 1, 3600, &parsed_secs)) {
        s->scrobble_min_secs = parsed_secs;
    } else if (s->scrobble_min_secs <= 0) {
        s->scrobble_min_secs = 240;
    }

    s->scrobbler_count = n;
    ++s->scrobblers_revision;
    for (size_t i = 0; i < n; ++i) {
        const mzt_json *d = mzt_json_at(dests, i);
        mzt_scrobbler_dest *dst = &s->scrobblers[i];
        memset(dst, 0, sizeof(*dst));
        copy_str(dst->id, sizeof(dst->id), mzt_json_str(mzt_json_get(d, "id"), ""));
        const char *kind = mzt_json_str(mzt_json_get(d, "kind"), NULL);
        if (kind == NULL || kind[0] == '\0') kind = mzt_json_str(mzt_json_get(d, "type"), "listenbrainz");
        copy_str(dst->kind, sizeof(dst->kind), kind);
        copy_str(dst->type, sizeof(dst->type), kind);
        copy_str(dst->name, sizeof(dst->name), mzt_json_str(mzt_json_get(d, "name"), ""));
        const char *ep = mzt_json_str(mzt_json_get(d, "endpoint"), NULL);
        if (ep == NULL || ep[0] == '\0') ep = mzt_json_str(mzt_json_get(d, "api_root"), "");
        copy_str(dst->endpoint, sizeof(dst->endpoint), ep);
        copy_str(dst->api_root, sizeof(dst->api_root), ep);
        copy_str(dst->username, sizeof(dst->username), mzt_json_str(mzt_json_get(d, "username"), ""));
        copy_str(dst->status_text, sizeof(dst->status_text), mzt_json_str(mzt_json_get(d, "status_text"), ""));
        copy_str(dst->last_error, sizeof(dst->last_error), mzt_json_str(mzt_json_get(d, "last_error"), ""));
        copy_str(dst->health, sizeof(dst->health), mzt_json_str(mzt_json_get(d, "health"), "unknown"));
        copy_str(dst->storage_backend, sizeof(dst->storage_backend),
                 mzt_json_str(mzt_json_get(d, "storage_backend"), ""));
        copy_str(dst->storage_leftover, sizeof(dst->storage_leftover),
                 mzt_json_str(mzt_json_get(d, "storage_leftover"), ""));
        dst->unencrypted = mzt_json_bool(mzt_json_get(d, "unencrypted"), false);
        dst->can_adopt = mzt_json_bool(mzt_json_get(d, "can_adopt"), false);
        dst->can_resume = mzt_json_bool(mzt_json_get(d, "can_resume"), false);
        dst->enabled = mzt_json_bool(mzt_json_get(d, "enabled"), false);
        dst->authenticated = mzt_json_bool(mzt_json_get(d, "authenticated"), false);
        dst->reserved = mzt_json_bool(mzt_json_get(d, "reserved"), false);
        dst->token_set = mzt_json_bool(mzt_json_get(d, "token_set"), dst->authenticated);
        int qc = (int)mzt_json_i64(mzt_json_get(d, "queued_count"), -1);
        if (qc < 0) qc = (int)mzt_json_i64(mzt_json_get(d, "pending"), 0);
        dst->queued_count = qc;
        dst->pending = qc;
        const mzt_json *pending = mzt_json_get(d, "pending");
        const mzt_json *queued = mzt_json_get(d, "queued_count");
        dst->removal_incomplete = (!pending && !queued) ||
            (pending && mzt_json_num(pending, -1) != qc) || (queued && mzt_json_num(queued, -1) != qc) ||
            mzt_json_len(mzt_json_get(d, "name")) >= sizeof(dst->name) ||
            strlen(ep) >= sizeof(dst->endpoint) || mzt_json_len(mzt_json_get(d, "username")) >= sizeof(dst->username);
        dst->sent = (int)mzt_json_i64(mzt_json_get(d, "sent"), 0);
    }
    s->scrobblers_loaded = true;
    apply_scrobblers_backfill_obj(s, mzt_json_get(msg, "backfill"));
    return true;
}

static void apply_radio_status_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const mzt_json *st_sub = mzt_json_get(msg, "status");
    const mzt_json *src = (st_sub != NULL && st_sub->type == MZT_JSON_OBJECT) ? st_sub : msg;
    s->radio_active = mzt_json_bool(mzt_json_get(src, "active"), s->radio_active);
    s->radio_loading = mzt_json_bool(mzt_json_get(src, "loading"), s->radio_loading);
    if (mzt_json_get(src, "kind") != NULL) {
        copy_str(s->radio_kind, sizeof(s->radio_kind), mzt_json_str(mzt_json_get(src, "kind"), ""));
    }
    mzt_radio_config *rc = &s->radio_cfg;
    rc->loaded = true;
    if (mzt_json_get(src, "exploration") != NULL) {
        rc->exploration = (int)mzt_json_i64(mzt_json_get(src, "exploration"), 40);
    }
    if (mzt_json_get(src, "batch_size") != NULL) {
        rc->batch_size = (int)mzt_json_i64(mzt_json_get(src, "batch_size"), 20);
    }
    if (mzt_json_get(src, "refill_threshold") != NULL) {
        rc->refill_threshold = (int)mzt_json_i64(mzt_json_get(src, "refill_threshold"), 5);
    }
    if (mzt_json_get(src, "anchor_mode") != NULL) {
        copy_str(rc->anchor_mode, sizeof(rc->anchor_mode), mzt_json_str(mzt_json_get(src, "anchor_mode"), "seed"));
    }
    if (mzt_json_get(src, "adventurous") != NULL) {
        rc->adventurous = mzt_json_bool(mzt_json_get(src, "adventurous"), false);
    }
    const char *ap = mzt_json_str(mzt_json_get(msg, "active_profile"), NULL);
    if (ap == NULL || ap[0] == '\0') ap = mzt_json_str(mzt_json_get(src, "active_profile"), NULL);
    if (ap != NULL && ap[0] != '\0') {
        copy_str(rc->active_profile, sizeof(rc->active_profile), ap);
    }
    const mzt_json *profs = mzt_json_get(src, "profiles");
    if (profs == NULL) profs = mzt_json_get(msg, "profiles");
    if (profs != NULL && profs->type == MZT_JSON_ARRAY) {
        rc->profile_count = 0U;
        size_t n = mzt_json_len(profs);
        if (n > rc->profile_cap) {
            size_t ncap = n < 8U ? 8U : n;
            mzt_radio_profile *np = (mzt_radio_profile *)realloc(rc->profiles, ncap * sizeof(*np));
            if (np != NULL) {
                rc->profiles = np;
                rc->profile_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && rc->profile_count < rc->profile_cap; ++i) {
            const mzt_json *po = mzt_json_at(profs, i);
            mzt_radio_profile *pr = &rc->profiles[rc->profile_count++];
            memset(pr, 0, sizeof(*pr));
            copy_str(pr->id, sizeof(pr->id), mzt_json_str(mzt_json_get(po, "id"), mzt_json_str(mzt_json_get(po, "name"), "")));
            copy_str(pr->name, sizeof(pr->name), mzt_json_str(mzt_json_get(po, "name"), pr->id));
            pr->active = mzt_json_bool(mzt_json_get(po, "active"), false);
            pr->exploration = (int)mzt_json_i64(mzt_json_get(po, "exploration"), rc->exploration);
            pr->batch_size = (int)mzt_json_i64(mzt_json_get(po, "batch_size"), rc->batch_size);
            pr->refill_threshold = (int)mzt_json_i64(mzt_json_get(po, "refill_threshold"), rc->refill_threshold);
            copy_str(pr->anchor_mode, sizeof(pr->anchor_mode), mzt_json_str(mzt_json_get(po, "anchor_mode"), rc->anchor_mode));
            pr->adventurous = mzt_json_bool(mzt_json_get(po, "adventurous"), rc->adventurous);
            if (pr->active && rc->active_profile[0] == '\0') {
                copy_str(rc->active_profile, sizeof(rc->active_profile), pr->name);
            }
        }
    }
}

static void apply_lib_roots_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    const mzt_json *roots = mzt_json_get(msg, "roots");
    if (roots != NULL && roots->type == MZT_JSON_ARRAY) {
        s->lib_root_count = 0U;
        size_t n = mzt_json_len(roots);
        if (n > s->lib_root_cap) {
            size_t ncap = n < 8U ? 8U : n;
            mzt_library_root *nr = (mzt_library_root *)realloc(s->lib_roots, ncap * sizeof(*nr));
            if (nr != NULL) {
                s->lib_roots = nr;
                s->lib_root_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && s->lib_root_count < s->lib_root_cap; ++i) {
            const mzt_json *ro = mzt_json_at(roots, i);
            mzt_library_root *r = &s->lib_roots[s->lib_root_count++];
            memset(r, 0, sizeof(*r));
            if (ro->type == MZT_JSON_STRING) {
                copy_str(r->path, sizeof(r->path), mzt_json_str(ro, ""));
                r->scan_enabled = true;
                r->library_enabled = true;
            } else {
                r->id = mzt_json_i64(mzt_json_get(ro, "id"), (int64_t)(i + 1U));
                copy_str(r->name, sizeof(r->name), mzt_json_str(mzt_json_get(ro, "name"), ""));
                copy_str(r->path, sizeof(r->path), mzt_json_str(mzt_json_get(ro, "path"), ""));
                r->scan_enabled = mzt_json_bool(mzt_json_get(ro, "scan_enabled"), true);
                r->library_enabled = mzt_json_bool(mzt_json_get(ro, "library_enabled"), true);
                r->last_scanned_at = mzt_json_i64(mzt_json_get(ro, "last_scanned_at"), 0);
                copy_str(r->last_error, sizeof(r->last_error), mzt_json_str(mzt_json_get(ro, "last_error"), ""));
            }
        }
    }
    s->lib_roots_loaded = true;
}

static void apply_audio_profile_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_audio_profile *p = &c->st.audio_profile;
    p->loaded = true;
    const mzt_json *prof = mzt_json_get(msg, "profile");
    const mzt_json *src = (prof != NULL && prof->type == MZT_JSON_OBJECT) ? prof : msg;
    if (mzt_json_get(src, "active_device") != NULL) {
        copy_str(p->device_id, sizeof(p->device_id), mzt_json_str(mzt_json_get(src, "active_device"), ""));
    } else if (mzt_json_get(src, "device_id") != NULL) {
        copy_str(p->device_id, sizeof(p->device_id), mzt_json_str(mzt_json_get(src, "device_id"), ""));
    } else if (mzt_json_get(src, "device") != NULL) {
        copy_str(p->device_id, sizeof(p->device_id), mzt_json_str(mzt_json_get(src, "device"), ""));
    }
    p->exclusive_mode = mzt_json_bool(mzt_json_get(src, "exclusive"),
                                      mzt_json_bool(mzt_json_get(src, "exclusive_mode"), p->exclusive_mode));
    const char *ssink = mzt_json_str(mzt_json_get(src, "shared_sink"), NULL);
    if (ssink == NULL || ssink[0] == '\0') ssink = mzt_json_str(mzt_json_get(src, "sink"), "auto");
    copy_str(p->shared_sink, sizeof(p->shared_sink), ssink);
    if (mzt_json_get(src, "shared_endpoint") != NULL) {
        copy_str(p->shared_endpoint, sizeof(p->shared_endpoint),
                 mzt_json_str(mzt_json_get(src, "shared_endpoint"), ""));
    }
    if (mzt_json_get(src, "shared_endpoint_label") != NULL) {
        copy_str(p->shared_endpoint_label, sizeof(p->shared_endpoint_label),
                 mzt_json_str(mzt_json_get(src, "shared_endpoint_label"), ""));
    }
    p->shared_endpoint_fallback = mzt_json_bool(mzt_json_get(src, "shared_endpoint_fallback"),
                                                p->shared_endpoint_fallback);
    p->shared_software_volume = mzt_json_bool(mzt_json_get(src, "shared_software_volume"),
                                              mzt_json_bool(mzt_json_get(src, "software_volume"), true));
    p->shared_allow_resample = mzt_json_bool(mzt_json_get(src, "shared_allow_resample"),
                                             mzt_json_bool(mzt_json_get(src, "allow_resample"), false));
    p->shared_release_sink_on_pause = mzt_json_bool(mzt_json_get(src, "shared_release_sink_on_pause"),
                                                    mzt_json_bool(mzt_json_get(src, "release_sink_on_pause"), false));
    if (mzt_json_get(src, "device") != NULL) {
        copy_str(p->direct_device, sizeof(p->direct_device), mzt_json_str(mzt_json_get(src, "device"), ""));
    }
    if (mzt_json_get(src, "device_id") != NULL) {
        copy_str(p->direct_device_id, sizeof(p->direct_device_id), mzt_json_str(mzt_json_get(src, "device_id"), ""));
    }
    if (mzt_json_get(src, "device_label") != NULL) {
        copy_str(p->direct_device_label, sizeof(p->direct_device_label),
                 mzt_json_str(mzt_json_get(src, "device_label"), ""));
    }
    p->read_ahead_mb = (int)mzt_json_i64(mzt_json_get(src, "read_ahead_mb"), p->read_ahead_mb);
    p->auto_release_exclusive = mzt_json_bool(mzt_json_get(src, "auto_release_exclusive"),
                                              p->auto_release_exclusive);
    p->auto_release_timeout_sec = (int)mzt_json_i64(mzt_json_get(src, "auto_release_timeout_sec"),
                                                    p->auto_release_timeout_sec > 0 ? p->auto_release_timeout_sec : 15);
    p->endpoints_supported = mzt_json_bool(mzt_json_get(src, "endpoints_supported"), true);
    p->tooling_available = mzt_json_bool(mzt_json_get(src, "tooling_available"), false);
    p->can_release_output_device = mzt_json_bool(mzt_json_get(src, "can_release_output_device"), false);
    const char *ost = mzt_json_str(mzt_json_get(src, "output_status_text"), NULL);
    if (ost != NULL) {
        copy_str(p->output_status_text, sizeof(p->output_status_text), ost);
    }
    p->gapless = mzt_json_bool(mzt_json_get(src, "gapless"), true);
    const char *rg = mzt_json_str(mzt_json_get(src, "replaygain_mode"), NULL);
    if (rg == NULL || rg[0] == '\0') rg = mzt_json_str(mzt_json_get(src, "replaygain"), "off");
    copy_str(p->replaygain_mode, sizeof(p->replaygain_mode), rg);
    if (mzt_json_get(src, "replaygain_preamp_db") != NULL) {
        p->preamp_db = mzt_json_num(mzt_json_get(src, "replaygain_preamp_db"), p->preamp_db);
    } else {
        p->preamp_db = mzt_json_num(mzt_json_get(src, "preamp_db"), p->preamp_db);
    }
    p->buffer_ms = (int)mzt_json_i64(mzt_json_get(src, "buffer_ms"), p->buffer_ms > 0 ? p->buffer_ms : 200);
    p->crossfade_ms = (int)mzt_json_i64(mzt_json_get(src, "crossfade_ms"), p->crossfade_ms);
    p->resample_rate = (int)mzt_json_i64(mzt_json_get(src, "resample_rate"), p->resample_rate);

    const mzt_json *devs = mzt_json_get(msg, "devices");
    if (devs != NULL && devs->type == MZT_JSON_ARRAY) {
        p->device_count = 0U;
        size_t n = mzt_json_len(devs);
        if (n > p->device_cap) {
            size_t ncap = n < 8U ? 8U : n;
            mzt_audio_device *nd = (mzt_audio_device *)realloc(p->devices, ncap * sizeof(*nd));
            if (nd != NULL) {
                p->devices = nd;
                p->device_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && p->device_count < p->device_cap; ++i) {
            const mzt_json *dv = mzt_json_at(devs, i);
            mzt_audio_device *ad = &p->devices[p->device_count++];
            memset(ad, 0, sizeof(*ad));
            copy_str(ad->id, sizeof(ad->id), mzt_json_str(mzt_json_get(dv, "id"), ""));
            copy_str(ad->hw_path, sizeof(ad->hw_path), mzt_json_str(mzt_json_get(dv, "hw_path"), ""));
            copy_str(ad->name, sizeof(ad->name), mzt_json_str(mzt_json_get(dv, "name"), ad->id));
            copy_str(ad->description, sizeof(ad->description), mzt_json_str(mzt_json_get(dv, "description"), ""));
            const char *bk = mzt_json_str(mzt_json_get(dv, "backend"), NULL);
            if (bk == NULL || bk[0] == '\0') bk = mzt_json_str(mzt_json_get(dv, "kind"), "");
            copy_str(ad->backend, sizeof(ad->backend), bk);
            ad->is_direct = (strcasecmp(bk, "direct") == 0 || strcasecmp(bk, "alsa") == 0 || ad->hw_path[0] != '\0');
            ad->held_by_pipewire = mzt_json_bool(mzt_json_get(dv, "held_by_pipewire"), false);
            ad->is_default = mzt_json_bool(mzt_json_get(dv, "default"),
                                           mzt_json_bool(mzt_json_get(dv, "is_default"),
                                                         strcmp(ad->id, "default") == 0));
            ad->active = mzt_json_bool(mzt_json_get(dv, "active"),
                                       (p->device_id[0] != '\0' && strcmp(p->device_id, ad->id) == 0));
        }
    }
}

static void apply_properties_flag_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    mzt_track_details *d = &c->st.properties_details;
    if (pr->aux_id != c->properties_detail_serial || !d->loaded) return;
    const mzt_json *results = mzt_json_get(msg, "results");
    const mzt_json *result = mzt_json_at(results, 0);
    if (!mzt_json_bool(mzt_json_get(result, "ok"), false) ||
        strcmp(mzt_json_str(mzt_json_get(result, "path"), ""), pr->aux_key) != 0 ||
        strcmp(mzt_json_str(mzt_json_get(msg, "flag"), ""), pr->aux_str) != 0) return;
    bool on = mzt_json_bool(mzt_json_get(msg, "on"), false);
    if (strcmp(pr->aux_str, "never_radio") == 0) d->never_radio = on;
    else if (strcmp(pr->aux_str, "no_learn") == 0) d->no_learn = on;
}

static void apply_stop_after_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->stop_after_loaded = true;
    const char *mode = mzt_json_str(mzt_json_get(msg, "mode"), NULL);
    const char *kind = mzt_json_str(mzt_json_get(msg, "kind"), NULL);
    int count = (int)mzt_json_i64(mzt_json_get(msg, "count"),
                                  mzt_json_i64(mzt_json_get(msg, "tracks"),
                                               mzt_json_i64(mzt_json_get(msg, "remaining_tracks"), 0)));
    /* Playback deltas carry the broad kind. A command reply also identifies
     * the specific completion rule selected by the listener. */
    if (mode && *mode) {
        copy_str(s->stop_after_mode, sizeof(s->stop_after_mode), mode);
    } else if (kind && strcasecmp(kind, "completions") == 0) {
        if (strcmp(s->stop_after_mode, "album") && strcmp(s->stop_after_mode, "end"))
            copy_str(s->stop_after_mode, sizeof(s->stop_after_mode), count <= 1 ? "current" : "count");
    } else if (kind && *kind) {
        copy_str(s->stop_after_mode, sizeof(s->stop_after_mode), kind);
    }
    s->stop_after_active = mzt_json_bool(mzt_json_get(msg, "active"),
        s->stop_after_mode[0] && strcasecmp(s->stop_after_mode, "off") && strcasecmp(s->stop_after_mode, "none"));
    if (!s->stop_after_active) copy_str(s->stop_after_mode, sizeof(s->stop_after_mode), "off");
    const bool minutes = strcasecmp(s->stop_after_mode, "minutes") == 0;
    copy_str(s->stop_after_kind, sizeof(s->stop_after_kind),
             !s->stop_after_active ? "none" : minutes ? "minutes" : "completions");
    s->stop_after_remaining_tracks = s->stop_after_active && !minutes ? count : 0;
    s->stop_after_tracks = s->stop_after_remaining_tracks;
    s->stop_after_remaining_ms = minutes ? mzt_json_i64(mzt_json_get(msg, "remaining_ms"), 0) : 0;
    s->stop_after_deadline_ms = s->stop_after_remaining_ms > 0
        ? ipc_now_ms() + (double)s->stop_after_remaining_ms : 0.0;
    s->stop_after_minutes = minutes ? (int)mzt_json_i64(mzt_json_get(msg, "remaining"), 0) : 0;
    if (s->stop_after_minutes <= 0 && s->stop_after_remaining_ms > 0)
        s->stop_after_minutes = (int)fmin(MZT_STOP_MAX_MINUTES, ceil((double)s->stop_after_remaining_ms / 60000.0));
}

static void apply_artwork_cache_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_artwork_cache_info *ac = &c->st.artwork_cache;
    ac->loaded = true;
    if (mzt_json_get(msg, "persistent") != NULL) ac->persistent = mzt_json_bool(mzt_json_get(msg, "persistent"), true);
    if (mzt_json_get(msg, "disk_bytes") != NULL) ac->disk_bytes = mzt_json_i64(mzt_json_get(msg, "disk_bytes"), 0);
    if (mzt_json_get(msg, "payload_bytes") != NULL) ac->payload_bytes = mzt_json_i64(mzt_json_get(msg, "payload_bytes"), 0);
    if (mzt_json_get(msg, "budget_bytes") != NULL) ac->budget_bytes = mzt_json_i64(mzt_json_get(msg, "budget_bytes"), 0);
    if (mzt_json_get(msg, "user_budget_bytes") != NULL) ac->user_budget_bytes = mzt_json_i64(mzt_json_get(msg, "user_budget_bytes"), 0);
    if (mzt_json_get(msg, "recommended_budget_bytes") != NULL) ac->recommended_budget_bytes = mzt_json_i64(mzt_json_get(msg, "recommended_budget_bytes"), 0);
    if (mzt_json_get(msg, "entry_count") != NULL) {
        ac->entry_count = (int)mzt_json_i64(mzt_json_get(msg, "entry_count"), 0);
    } else if (mzt_json_get(msg, "covers") != NULL) {
        ac->entry_count = (int)mzt_json_i64(mzt_json_get(msg, "covers"), 0);
    }
    const char *dir = mzt_json_str(mzt_json_get(msg, "cache_dir"), NULL);
    if (dir == NULL || dir[0] == '\0') dir = mzt_json_str(mzt_json_get(msg, "dir"), NULL);
    if (dir != NULL && dir[0] != '\0') copy_str(ac->cache_dir, sizeof(ac->cache_dir), dir);
}

static void parse_taste_items_arr(const mzt_json *arr, mzt_taste_item **items,
                                  size_t *count, size_t *cap) {
    *count = 0U;
    if (arr == NULL || arr->type != MZT_JSON_ARRAY) return;
    size_t n = mzt_json_len(arr);
    if (n > *cap) {
        size_t ncap = n < 16U ? 16U : n;
        mzt_taste_item *ni = (mzt_taste_item *)realloc(*items, ncap * sizeof(*ni));
        if (ni == NULL) return;
        *items = ni;
        *cap = ncap;
    }
    for (size_t i = 0U; i < n && *count < *cap; ++i) {
        const mzt_json *el = mzt_json_at(arr, i);
        mzt_taste_item *ti = &(*items)[(*count)++];
        memset(ti, 0, sizeof(*ti));
        const char *nm = mzt_json_str(mzt_json_get(el, "name"), NULL);
        if (nm == NULL || nm[0] == '\0') nm = mzt_json_str(mzt_json_get(el, "title"), "");
        copy_str(ti->name, sizeof(ti->name), nm);
        copy_str(ti->subtitle, sizeof(ti->subtitle), mzt_json_str(mzt_json_get(el, "artist"),
                                                                  mzt_json_str(mzt_json_get(el, "subtitle"), "")));
        copy_str(ti->path, sizeof(ti->path), mzt_json_str(mzt_json_get(el, "path"), ""));
        ti->play_count = (int)mzt_json_i64(mzt_json_get(el, "play_count"),
                                           mzt_json_i64(mzt_json_get(el, "plays"),
                                                        mzt_json_i64(mzt_json_get(el, "count"), 0)));
        ti->affinity = mzt_json_num(mzt_json_get(el, "affinity"),
                                    mzt_json_num(mzt_json_get(el, "score"), 0.0));
    }
}

static void join_json_strings(const mzt_json *arr, char *out, size_t cap) {
    size_t used = 0;
    out[0] = '\0';
    for (size_t i = 0; i < mzt_json_len(arr); ++i) {
        const char *value = mzt_json_str(mzt_json_at(arr, i), "");
        if (value[0] == '\0') continue;
        int n = snprintf(out + used, cap - used, "%s%s", used ? ", " : "", value);
        if (n < 0 || (size_t)n >= cap - used) break;
        used += (size_t)n;
    }
}

static void apply_taste_profile_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_taste_profile *tp = &c->st.taste_profile;
    tp->loaded = true;
    tp->total_listens = (int)mzt_json_i64(mzt_json_get(msg, "total_listens"),
                                          mzt_json_i64(mzt_json_get(msg, "listens"), tp->total_listens));
    parse_taste_items_arr(mzt_json_get(msg, "top_artists"), &tp->top_artists, &tp->top_artist_count, &tp->top_artist_cap);
    parse_taste_items_arr(mzt_json_get(msg, "top_genres"), &tp->top_genres, &tp->top_genre_count, &tp->top_genre_cap);
    parse_taste_items_arr(mzt_json_get(msg, "top_tracks"), &tp->top_tracks, &tp->top_track_count, &tp->top_track_cap);
    const mzt_json *seeds = mzt_json_get(msg, "taste_seeds");
    if (seeds != NULL && seeds->type == MZT_JSON_ARRAY) {
        size_t count = mzt_json_len(seeds);
        if (count == 0U) {
            free(tp->seeds);
            tp->seeds = NULL;
            tp->seed_count = 0U;
        } else {
            char (*names)[192] = realloc(tp->seeds, count * sizeof(*names));
            if (names != NULL) {
                tp->seeds = names;
                tp->seed_count = count;
                for (size_t i = 0; i < count; ++i) {
                    copy_str(names[i], sizeof(names[i]), mzt_json_str(mzt_json_at(seeds, i), ""));
                }
            }
        }
    }
    copy_str(tp->active_seed, sizeof(tp->active_seed),
             mzt_json_str(mzt_json_get(msg, "active_taste_seed"), tp->active_seed));
    const mzt_json *ex = mzt_json_get(msg, "exclusions");
    if (ex != NULL && ex->type == MZT_JSON_ARRAY) {
        tp->exclusion_count = 0U;
        size_t n = mzt_json_len(ex);
        if (n > tp->exclusion_cap) {
            size_t ncap = n < 8U ? 8U : n;
            mzt_taste_exclusion *ne = (mzt_taste_exclusion *)realloc(tp->exclusions, ncap * sizeof(*ne));
            if (ne != NULL) {
                tp->exclusions = ne;
                tp->exclusion_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && tp->exclusion_count < tp->exclusion_cap; ++i) {
            const mzt_json *eo = mzt_json_at(ex, i);
            mzt_taste_exclusion *dst = &tp->exclusions[tp->exclusion_count++];
            memset(dst, 0, sizeof(*dst));
            if (eo->type == MZT_JSON_STRING) {
                copy_str(dst->kind, sizeof(dst->kind), "artist");
                copy_str(dst->value, sizeof(dst->value), mzt_json_str(eo, ""));
            } else {
                copy_str(dst->kind, sizeof(dst->kind), mzt_json_str(mzt_json_get(eo, "kind"), "artist"));
                copy_str(dst->value, sizeof(dst->value), mzt_json_str(mzt_json_get(eo, "value"),
                                                                     mzt_json_str(mzt_json_get(eo, "name"), "")));
            }
        }
    }
}

void mzt_search_ranking_clear(mzt_search_ranking *cfg) {
    free(cfg->rules);
    free(cfg->excludes);
    *cfg = (mzt_search_ranking){0};
}

static bool alloc_search_ranking(mzt_search_ranking *cfg, size_t rules, size_t excludes) {
    *cfg = (mzt_search_ranking){.rule_count = rules, .exclude_count = excludes};
    if (rules > 0U) cfg->rules = calloc(rules, sizeof(*cfg->rules));
    if (excludes > 0U) cfg->excludes = calloc(excludes, sizeof(*cfg->excludes));
    if ((rules > 0U && cfg->rules == NULL) || (excludes > 0U && cfg->excludes == NULL)) {
        mzt_search_ranking_clear(cfg);
        return false;
    }
    return true;
}

bool mzt_search_ranking_copy(mzt_search_ranking *dst, const mzt_search_ranking *src) {
    mzt_search_ranking cfg;
    if (!alloc_search_ranking(&cfg, src->rule_count, src->exclude_count)) return false;
    if (cfg.rule_count > 0U) memcpy(cfg.rules, src->rules, cfg.rule_count * sizeof(*cfg.rules));
    if (cfg.exclude_count > 0U) memcpy(cfg.excludes, src->excludes, cfg.exclude_count * sizeof(*cfg.excludes));
    mzt_search_ranking_clear(dst);
    *dst = cfg;
    return true;
}

static void apply_ranking_config_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->radio_can_undo = mzt_json_bool(mzt_json_get(msg, "can_undo"), s->radio_can_undo);
    s->radio_can_redo = mzt_json_bool(mzt_json_get(msg, "can_redo"), s->radio_can_redo);
    const mzt_json *rules = mzt_json_get(msg, "rules");
    const mzt_json *excludes = mzt_json_get(msg, "excludes");
    if (rules == NULL || rules->type != MZT_JSON_ARRAY ||
        excludes == NULL || excludes->type != MZT_JSON_ARRAY) return;
    mzt_search_ranking cfg;
    if (!alloc_search_ranking(&cfg, mzt_json_len(rules), mzt_json_len(excludes))) return;
    for (size_t i = 0; i < cfg.rule_count; ++i) {
        const mzt_json *item = mzt_json_at(rules, i);
        mzt_rank_rule *rule = &cfg.rules[i];
        copy_str(rule->kind, sizeof(rule->kind), mzt_json_str(mzt_json_get(item, "kind"), ""));
        copy_str(rule->field, sizeof(rule->field), mzt_json_str(mzt_json_get(item, "field"), "albumArtist"));
        copy_str(rule->param, sizeof(rule->param), mzt_json_str(mzt_json_get(item, "param"), ""));
        rule->descending = strcmp(mzt_json_str(mzt_json_get(item, "dir"), "desc"), "desc") == 0;
        rule->enabled = mzt_json_bool(mzt_json_get(item, "enabled"), true);
    }
    for (size_t i = 0; i < cfg.exclude_count; ++i) {
        const mzt_json *item = mzt_json_at(excludes, i);
        mzt_rank_exclude *exclude = &cfg.excludes[i];
        copy_str(exclude->glob, sizeof(exclude->glob), mzt_json_str(mzt_json_get(item, "glob"), ""));
        exclude->any_field = strcmp(mzt_json_str(mzt_json_get(item, "scope"), "path"), "any") == 0;
    }
    mzt_search_ranking_clear(&s->ranking);
    s->ranking = cfg;
    s->ranking_loaded = true;
    s->ranking_rev++;
}

static void apply_genre_curation_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->genres_loaded = true;
    const mzt_json *genres = mzt_json_get(msg, "genres");
    if (genres != NULL && genres->type == MZT_JSON_ARRAY) {
        s->genre_count = 0U;
        size_t n = mzt_json_len(genres);
        if (n > s->genre_cap) {
            size_t ncap = n < 32U ? 32U : n;
            mzt_genre_entry *ng = (mzt_genre_entry *)realloc(s->genres, ncap * sizeof(*ng));
            if (ng != NULL) {
                s->genres = ng;
                s->genre_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && s->genre_count < s->genre_cap; ++i) {
            const mzt_json *go = mzt_json_at(genres, i);
            mzt_genre_entry *ge = &s->genres[s->genre_count++];
            memset(ge, 0, sizeof(*ge));
            copy_str(ge->name, sizeof(ge->name), mzt_json_str(mzt_json_get(go, "name"), ""));
            copy_str(ge->canonical, sizeof(ge->canonical),
                     mzt_json_str(mzt_json_get(go, "canonical"), ge->name));
            copy_str(ge->status, sizeof(ge->status), mzt_json_str(mzt_json_get(go, "status"), ""));
            ge->idf = mzt_json_num(mzt_json_get(go, "idf"), 0.0);
            join_json_strings(mzt_json_get(go, "sample_artists"), ge->sample_artists, sizeof(ge->sample_artists));
            join_json_strings(mzt_json_get(go, "flags"), ge->flags, sizeof(ge->flags));
            ge->track_count = (int)mzt_json_i64(mzt_json_get(go, "track_count"),
                                                mzt_json_i64(mzt_json_get(go, "count"), 0));
            ge->hidden = mzt_json_bool(mzt_json_get(go, "hidden"), false);
        }
    }
    const mzt_json *aliases = mzt_json_get(msg, "aliases");
    if (aliases != NULL && aliases->type == MZT_JSON_ARRAY) {
        s->genre_alias_count = 0U;
        size_t n = mzt_json_len(aliases);
        if (n > s->genre_alias_cap) {
            size_t ncap = n < 16U ? 16U : n;
            mzt_genre_alias *na = (mzt_genre_alias *)realloc(s->genre_aliases, ncap * sizeof(*na));
            if (na != NULL) {
                s->genre_aliases = na;
                s->genre_alias_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && s->genre_alias_count < s->genre_alias_cap; ++i) {
            const mzt_json *ao = mzt_json_at(aliases, i);
            mzt_genre_alias *ga = &s->genre_aliases[s->genre_alias_count++];
            memset(ga, 0, sizeof(*ga));
            copy_str(ga->from, sizeof(ga->from), mzt_json_str(mzt_json_get(ao, "from"),
                                                              mzt_json_str(mzt_json_get(ao, "source"), "")));
            copy_str(ga->to, sizeof(ga->to), mzt_json_str(mzt_json_get(ao, "to"),
                                                          mzt_json_str(mzt_json_get(ao, "target"), "")));
        }
    } else if (aliases != NULL && aliases->type == MZT_JSON_OBJECT) {
        s->genre_alias_count = 0U;
        size_t n = aliases->u.obj.len;
        if (n > s->genre_alias_cap) {
            size_t ncap = n < 16U ? 16U : n;
            mzt_genre_alias *na = (mzt_genre_alias *)realloc(s->genre_aliases, ncap * sizeof(*na));
            if (na != NULL) {
                s->genre_aliases = na;
                s->genre_alias_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && s->genre_alias_count < s->genre_alias_cap; ++i) {
            mzt_genre_alias *ga = &s->genre_aliases[s->genre_alias_count++];
            memset(ga, 0, sizeof(*ga));
            copy_str(ga->from, sizeof(ga->from), aliases->u.obj.entries[i].key);
            copy_str(ga->to, sizeof(ga->to), mzt_json_str(aliases->u.obj.entries[i].val, ""));
        }
    }
}

static void apply_analysis_status_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_analysis_status *as = &c->st.analysis_status;
    as->loaded = true;
    as->available = mzt_json_bool(mzt_json_get(msg, "available"), as->available);
    as->running = mzt_json_bool(mzt_json_get(msg, "running"), false);
    copy_str(as->provider, sizeof(as->provider), mzt_json_str(mzt_json_get(msg, "provider"), as->provider));
    copy_str(as->message, sizeof(as->message), mzt_json_str(mzt_json_get(msg, "message"), ""));
    as->analyzed = (int)mzt_json_i64(mzt_json_get(msg, "analyzed_tracks"),
                                     mzt_json_i64(mzt_json_get(msg, "analyzed"), as->analyzed));
    as->pending = (int)mzt_json_i64(mzt_json_get(msg, "pending_tracks"),
                                    mzt_json_i64(mzt_json_get(msg, "pending"), as->pending));
    as->failed = (int)mzt_json_i64(mzt_json_get(msg, "failed_tracks"),
                                   mzt_json_i64(mzt_json_get(msg, "failed"), as->failed));
    as->total = (int)mzt_json_i64(mzt_json_get(msg, "total_tracks"),
                                  mzt_json_i64(mzt_json_get(msg, "total"), as->analyzed + as->pending + as->failed));
    copy_str(as->phase, sizeof(as->phase), mzt_json_str(mzt_json_get(msg, "phase"), as->phase));
    copy_str(as->embedding_model, sizeof(as->embedding_model),
             mzt_json_str(mzt_json_get(msg, "embedding_model"), as->embedding_model));
    copy_str(as->dsp_version, sizeof(as->dsp_version),
             mzt_json_str(mzt_json_get(msg, "dsp_version"), as->dsp_version));
    copy_str(as->expected_dsp_version, sizeof(as->expected_dsp_version),
             mzt_json_str(mzt_json_get(msg, "expected_dsp_version"), as->expected_dsp_version));
    as->elapsed_secs = mzt_json_num(mzt_json_get(msg, "elapsed_secs"), as->elapsed_secs);
    as->embedded_groups = (int)mzt_json_i64(mzt_json_get(msg, "embedded_groups"), as->embedded_groups);
    as->index_maintenance_running = mzt_json_bool(mzt_json_get(msg, "index_maintenance_running"),
                                                  as->index_maintenance_running);
    if (mzt_json_get(msg, "progress") != NULL) {
        as->progress = mzt_json_num(mzt_json_get(msg, "progress"), 0.0);
    } else if (as->total > 0) {
        as->progress = (double)as->analyzed / (double)as->total;
    } else {
        as->progress = 0.0;
    }
    c->st.analysis_running = as->running;
    c->st.analysis_progress = as->progress;
    if (as->running) {
        snprintf(c->st.analysis_text, sizeof(c->st.analysis_text),
                 "Analyzing audio (%d / %d)", as->analyzed, as->total);
    } else {
        c->st.analysis_text[0] = '\0';
    }
}

static void apply_semantic_status_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_semantic_state *sm = &c->st.semantic;
    sm->loaded = true;
    sm->available = mzt_json_bool(mzt_json_get(msg, "available"), sm->available) ||
                    mzt_json_bool(mzt_json_get(msg, "ready"), false);
    const char *sprov = mzt_json_str(mzt_json_get(msg, "provider"), NULL);
    if (sprov == NULL || sprov[0] == '\0') sprov = mzt_json_str(mzt_json_get(msg, "model"), sm->provider);
    copy_str(sm->provider, sizeof(sm->provider), sprov);
    copy_str(sm->message, sizeof(sm->message), mzt_json_str(mzt_json_get(msg, "message"), ""));
    sm->indexed_tracks = (int)mzt_json_i64(mzt_json_get(msg, "indexed_tracks"),
                                           mzt_json_i64(mzt_json_get(msg, "indexed"), sm->indexed_tracks));
}

static void apply_semantic_query_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_semantic_state *sm = &c->st.semantic;
    sm->searching = false;
    sm->loaded = true;
    const mzt_json *res = mzt_json_get(msg, "results");
    if (res == NULL) res = mzt_json_get(msg, "items");
    sm->result_count = 0U;
    if (res != NULL && res->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(res);
        if (n > sm->result_cap) {
            size_t ncap = n < 32U ? 32U : n;
            mzt_semantic_hit *nh = (mzt_semantic_hit *)realloc(sm->results, ncap * sizeof(*nh));
            if (nh != NULL) {
                sm->results = nh;
                sm->result_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && sm->result_count < sm->result_cap; ++i) {
            const mzt_json *ro = mzt_json_at(res, i);
            mzt_semantic_hit *sh = &sm->results[sm->result_count++];
            memset(sh, 0, sizeof(*sh));
            const mzt_json *tr = mzt_json_get(ro, "track");
            parse_track_obj(tr != NULL ? tr : ro, (int)i, &sh->track);
            sh->similarity = mzt_json_num(mzt_json_get(ro, "similarity"),
                                          mzt_json_num(mzt_json_get(ro, "score"), 0.0));
        }
    }
    if (mzt_json_get(msg, "message") != NULL) {
        copy_str(sm->message, sizeof(sm->message), mzt_json_str(mzt_json_get(msg, "message"), ""));
    }
}

/* The state of the automatic copies. What a search of the folder found stays. */
static void apply_recovery_status(mzt_recovery_status *recovery, const mzt_json *status) {
    recovery->known = status != NULL && status->type == MZT_JSON_OBJECT;
    recovery->no_copies = mzt_json_bool(mzt_json_get(status, "no_copies"), false);
    recovery->current = mzt_json_bool(mzt_json_get(status, "current"), false);
    recovery->unavailable = mzt_json_bool(mzt_json_get(status, "unavailable"), false);
    recovery->canceled = mzt_json_bool(mzt_json_get(status, "cancelled"), false);
    recovery->busy = mzt_json_bool(mzt_json_get(status, "busy"), false);
    recovery->newer = mzt_json_bool(mzt_json_get(status, "newer"), false);
    copy_str(recovery->last, sizeof(recovery->last),
             mzt_json_str(mzt_json_get(mzt_json_get(status, "last"), "generation"), ""));
    copy_str(recovery->error, sizeof(recovery->error), mzt_json_str(mzt_json_get(status, "error"), ""));
}

/* The page shows one folder. The points of another one go, and its own are asked for. */
static void show_recovery_folder(mzt_ipc *c, const char *folder) {
    mzt_ipc_state *s = &c->st;
    copy_str(s->recovery_folder, sizeof(s->recovery_folder), folder);
    s->recovery_status.discovery_error[0] = '\0';
    s->checkpoint_count = 0U;
    s->checkpoints_loaded = false;
    (void)mzt_ipc_checkpoints_list(c);
}

static void apply_recovery_event(mzt_ipc *c, const mzt_json *status) {
    mzt_ipc_state *s = &c->st;
    const char *folder = mzt_json_str(mzt_json_get(status, "folder"), NULL);
    /* Before the page was opened there is nothing to replace. */
    const bool listed = s->checkpoints_loaded || s->recovery_folder[0] != '\0';
    if (folder != NULL && listed && strcmp(folder, s->recovery_folder) != 0) {
        show_recovery_folder(c, folder);
    }
    apply_recovery_status(&s->recovery_status, status);
}

static void apply_checkpoints_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    mzt_recovery_status *recovery = &s->recovery_status;
    const mzt_json *status = mzt_json_get(msg, "recovery_status");
    apply_recovery_status(recovery, status);
    const char *chosen = mzt_json_str(mzt_json_get(status, "folder"), "");
    const char *listed = mzt_json_str(mzt_json_get(msg, "recovery_folder"), chosen);
    if (chosen[0] != '\0' && strcmp(chosen, listed) != 0) {
        /* The folder changed during the search. Its own list may be on the way. */
        if (s->checkpoints_loaded || strcmp(chosen, s->recovery_folder) != 0) show_recovery_folder(c, chosen);
        return;
    }
    s->checkpoints_loaded = true;
    s->checkpoints_rev++;
    copy_str(recovery->discovery_error, sizeof(recovery->discovery_error),
             mzt_json_str(mzt_json_get(msg, "message"), ""));
    const char *rf = mzt_json_str(mzt_json_get(msg, "recovery_folder"), NULL);
    if (rf == NULL || rf[0] == '\0') rf = mzt_json_str(mzt_json_get(msg, "folder"), NULL);
    copy_str(s->recovery_folder, sizeof(s->recovery_folder), rf);

    const mzt_json *arr = mzt_json_get(msg, "checkpoints");
    if (arr != NULL && arr->type == MZT_JSON_ARRAY) {
        s->checkpoint_count = 0U;
        size_t n = mzt_json_len(arr);
        if (n > s->checkpoint_cap) {
            size_t ncap = n < 16U ? 16U : n;
            mzt_checkpoint_entry *nc = (mzt_checkpoint_entry *)realloc(s->checkpoints, ncap * sizeof(*nc));
            if (nc != NULL) {
                s->checkpoints = nc;
                s->checkpoint_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && s->checkpoint_count < s->checkpoint_cap; ++i) {
            const mzt_json *co = mzt_json_at(arr, i);
            mzt_checkpoint_entry *ce = &s->checkpoints[s->checkpoint_count++];
            memset(ce, 0, sizeof(*ce));
            copy_str(ce->id, sizeof(ce->id), mzt_json_str(mzt_json_get(co, "id"), mzt_json_str(mzt_json_get(co, "name"), "")));
            copy_str(ce->generation, sizeof(ce->generation), mzt_json_str(mzt_json_get(co, "generation"), ""));
            copy_str(ce->path, sizeof(ce->path), mzt_json_str(mzt_json_get(co, "path"), ""));
            copy_str(ce->timestamp, sizeof(ce->timestamp), mzt_json_str(mzt_json_get(co, "timestamp"),
                                                                        mzt_json_str(mzt_json_get(co, "created_at_iso"), "")));
            copy_str(ce->label, sizeof(ce->label), mzt_json_str(mzt_json_get(co, "label"), ""));
            copy_str(ce->kind, sizeof(ce->kind), mzt_json_str(mzt_json_get(co, "kind"), ""));
            const mzt_json *lineage = mzt_json_get(co, "lineage");
            copy_str(ce->installation, sizeof(ce->installation), mzt_json_str(mzt_json_get(lineage, "installation"), ""));
            copy_str(ce->core_origin, sizeof(ce->core_origin), mzt_json_str(mzt_json_get(lineage, "core_origin"), ""));
            copy_str(ce->history_origin, sizeof(ce->history_origin), mzt_json_str(mzt_json_get(lineage, "history_origin"), ""));
            ce->segment_count = (int)mzt_json_i64(mzt_json_get(co, "segment_count"), 0);
            ce->omitted_segments = (int)mzt_json_i64(mzt_json_get(co, "omitted_segments"), 0);
            copy_str(ce->omitted_through, sizeof(ce->omitted_through), mzt_json_str(mzt_json_get(co, "omitted_through"), ""));
            ce->no_listener = !mzt_json_bool(mzt_json_get(co, "listener_known"), true);
            ce->partial = ce->omitted_segments > 0 || strcmp(ce->kind, "prefix") == 0;
            ce->created_at = mzt_json_i64(mzt_json_get(co, "created_at"), 0);
            ce->track_count = (int)mzt_json_i64(mzt_json_get(co, "track_count"),
                                                mzt_json_i64(mzt_json_get(co, "tracks"), 0));
            ce->playlist_count = (int)mzt_json_i64(mzt_json_get(co, "playlist_count"),
                                                   mzt_json_i64(mzt_json_get(co, "playlists"), 0));
            ce->size_bytes = mzt_json_i64(mzt_json_get(co, "size_bytes"),
                                          mzt_json_i64(mzt_json_get(co, "size"), 0));
        }
    }
}

static void apply_legacy_adoption_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_legacy_adoption *la = &c->st.legacy_adoption;
    la->loaded = true;
    la->adopted = mzt_json_bool(mzt_json_get(msg, "adopted"), la->adopted);
    la->legacy_bridge = mzt_json_bool(mzt_json_get(msg, "legacy_bridge"), la->legacy_bridge);
    la->interrupted = mzt_json_bool(mzt_json_get(msg, "interrupted"), la->interrupted);
    la->reconciliation_idle = mzt_json_bool(mzt_json_get(msg, "reconciliation_idle"), la->reconciliation_idle);
    la->running = mzt_json_bool(mzt_json_get(msg, "running"), false);
    la->detected = mzt_json_bool(mzt_json_get(msg, "legacy_detected"),
                                 mzt_json_bool(mzt_json_get(msg, "detected"),
                                               mzt_json_bool(mzt_json_get(msg, "found"), la->detected)));
    const char *lp = mzt_json_str(mzt_json_get(msg, "legacy_path"), NULL);
    if (lp == NULL || lp[0] == '\0') lp = mzt_json_str(mzt_json_get(msg, "path"), NULL);
    if (lp != NULL && lp[0] != '\0') copy_str(la->legacy_path, sizeof(la->legacy_path), lp);
    la->track_count = (int)mzt_json_i64(mzt_json_get(msg, "track_count"),
                                        mzt_json_i64(mzt_json_get(msg, "tracks"), la->track_count));
    la->rating_count = (int)mzt_json_i64(mzt_json_get(msg, "rating_count"),
                                         mzt_json_i64(mzt_json_get(msg, "ratings"), la->rating_count));
    la->playlist_count = (int)mzt_json_i64(mzt_json_get(msg, "playlist_count"),
                                           mzt_json_i64(mzt_json_get(msg, "playlists"), la->playlist_count));
    copy_str(la->message, sizeof(la->message), mzt_json_str(mzt_json_get(msg, "message"), ""));
}

static void apply_link_roots_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->link_roots_loaded = true;
    const mzt_json *arr = mzt_json_get(msg, "link_roots");
    if (arr == NULL) arr = mzt_json_get(msg, "links");
    if (arr == NULL) arr = mzt_json_get(msg, "roots");
    if (arr != NULL && arr->type == MZT_JSON_ARRAY) {
        s->link_root_count = 0U;
        size_t n = mzt_json_len(arr);
        if (n > s->link_root_cap) {
            size_t ncap = n < 8U ? 8U : n;
            mzt_link_root *nl = (mzt_link_root *)realloc(s->link_roots, ncap * sizeof(*nl));
            if (nl != NULL) {
                s->link_roots = nl;
                s->link_root_cap = ncap;
            }
        }
        for (size_t i = 0U; i < n && s->link_root_count < s->link_root_cap; ++i) {
            const mzt_json *lo = mzt_json_at(arr, i);
            mzt_link_root *lr = &s->link_roots[s->link_root_count++];
            memset(lr, 0, sizeof(*lr));
            copy_str(lr->old_prefix, sizeof(lr->old_prefix), mzt_json_str(mzt_json_get(lo, "old_prefix"),
                                                                          mzt_json_str(mzt_json_get(lo, "from"), "")));
            copy_str(lr->new_prefix, sizeof(lr->new_prefix), mzt_json_str(mzt_json_get(lo, "new_prefix"),
                                                                          mzt_json_str(mzt_json_get(lo, "to"), "")));
            lr->affected_tracks = (int)mzt_json_i64(mzt_json_get(lo, "affected_tracks"),
                                                    mzt_json_i64(mzt_json_get(lo, "tracks"), 0));
        }
    }
    if (mzt_json_get(msg, "message") != NULL) {
        copy_str(s->link_roots_notice, sizeof(s->link_roots_notice), mzt_json_str(mzt_json_get(msg, "message"), ""));
    }
}

static void playlist_notice(mzt_ipc *c, const char *text, bool error) {
    copy_str(c->st.playlist_notice, sizeof(c->st.playlist_notice), text);
    c->st.playlist_notice_error = error;
    c->st.playlist_notice_rev++;
}

static void portable_transfer_free(portable_transfer *transfer) {
    if (transfer == NULL) return;
    if (transfer->thread != NULL) {
        atomic_store(&transfer->cancel, true);
        SDL_WaitThread(transfer->thread, NULL);
    }
    for (size_t i = 0U; i < transfer->count; ++i) free(transfer->files[i]);
    free(transfer->files);
    free(transfer);
}

static bool stage_portable_file(portable_transfer *transfer, int directory, size_t index, uint64_t *remaining) {
    const int source = open(transfer->files[index], O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (source < 0) return false;
    struct stat info;
    char number[24];
    snprintf(number, sizeof(number), "%zu", index);
    bool ok = fstat(source, &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0
        && (uint64_t)info.st_size <= *remaining;
    const int dest = ok ? openat(directory, number, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600) : -1;
    ok = dest >= 0;
    char buffer[65536];
    while (ok && !atomic_load(&transfer->cancel)) {
        const ssize_t read_count = read(source, buffer, sizeof(buffer));
        if (read_count == 0) break;
        if (read_count < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if ((uint64_t)read_count > *remaining) { ok = false; break; }
        *remaining -= (uint64_t)read_count;
        ssize_t pos = 0;
        while (pos < read_count) {
            const ssize_t written = write(dest, &buffer[pos], (size_t)(read_count - pos));
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { ok = false; break; }
            pos += written;
        }
    }
    if (dest >= 0 && close(dest) != 0) ok = false;
    close(source);
    return ok && !atomic_load(&transfer->cancel);
}

static int stage_portable_transfer(void *arg) {
    portable_transfer *transfer = arg;
    const int directory = open(transfer->stage, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    struct stat info;
    bool ok = directory >= 0 && fstat(directory, &info) == 0
        && info.st_uid == geteuid() && (info.st_mode & 0077) == 0;
    uint64_t remaining = UINT64_C(2) << 30;
    for (size_t i = 0U; ok && i < transfer->count; ++i) ok = stage_portable_file(transfer, directory, i, &remaining);
    if (directory >= 0) close(directory);
    if (!ok) copy_str(transfer->error, sizeof(transfer->error), "Could not stage the portable document or an ancestor.");
    atomic_store(&transfer->done, true);
    return ok ? 0 : 1;
}

static void apply_portable_prepare(mzt_ipc *c, const mzt_json *msg) {
    portable_transfer *transfer = c->portable;
    if (transfer == NULL) return;
    const char *stage = mzt_json_str(mzt_json_get(msg, "stage"), "");
    const char *operation = mzt_json_str(mzt_json_get(msg, "operation"), "");
    if (stage[0] != '/' || strlen(stage) >= sizeof(transfer->stage)
        || operation[0] == '\0' || strlen(operation) >= sizeof(transfer->operation)) {
        portable_transfer_free(transfer);
        c->portable = NULL;
        c->st.portable_pending = false;
        playlist_notice(c, "The runtime did not provide a valid transfer directory.", true);
        return;
    }
    copy_str(transfer->stage, sizeof(transfer->stage), stage);
    copy_str(transfer->operation, sizeof(transfer->operation), operation);
    transfer->thread = SDL_CreateThread(stage_portable_transfer, "Portable transfer", transfer);
    if (transfer->thread == NULL) {
        copy_str(transfer->error, sizeof(transfer->error), "Could not start the portable transfer.");
        atomic_store(&transfer->done, true);
    }
}

static bool finish_portable_stage(mzt_ipc *c);

static void apply_playlist_import_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_playlist_import_result *r = &c->st.playlist_import;
    r->pending = false;
    r->has_result = true;
    copy_str(r->preview_token, sizeof(r->preview_token), mzt_json_str(mzt_json_get(msg, "preview_token"), ""));
    r->ok = mzt_json_bool(mzt_json_get(msg, "ok"), true);
    r->dry_run = mzt_json_bool(mzt_json_get(msg, "dry_run"), false);
    r->exact_only = mzt_json_bool(mzt_json_get(msg, "exact_only"), false);
    r->imported_count = (int)mzt_json_i64(mzt_json_get(msg, "matched_count"),
                                          mzt_json_i64(mzt_json_get(msg, "imported"),
                                                       mzt_json_i64(mzt_json_get(msg, "imported_count"),
                                                                    mzt_json_i64(mzt_json_get(msg, "matched"), 0))));
    r->unmatched_count = (int)mzt_json_i64(mzt_json_get(msg, "unmatched"),
                                           mzt_json_i64(mzt_json_get(msg, "unmatched_count"), 0));
    r->total_entries = (int)mzt_json_i64(mzt_json_get(msg, "total_entries"),
                                         r->imported_count + r->unmatched_count);
    copy_str(r->playlist_name, sizeof(r->playlist_name), mzt_json_str(mzt_json_get(msg, "name"),
                                                                      mzt_json_str(mzt_json_get(msg, "playlist_name"), "")));
    const char *mtxt = mzt_json_str(mzt_json_get(msg, "message"), "");
    if (mtxt[0] != '\0') {
        copy_str(r->message, sizeof(r->message), mtxt);
    } else if (r->dry_run) {
        snprintf(r->message, sizeof(r->message), "Matched %d tracks (%d unmatched). Press Add to create playlist.",
                 r->imported_count, r->unmatched_count);
    } else {
        snprintf(r->message, sizeof(r->message), "Imported %d tracks (%d unmatched).",
                 r->imported_count, r->unmatched_count);
    }
    clear_playlist_import_entries(r);
    const mzt_json *earr = mzt_json_get(msg, "entries");
    if (earr != NULL && earr->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(earr);
        if (n > r->entry_cap) {
            mzt_playlist_import_entry *ne = (mzt_playlist_import_entry *)realloc(r->entries, n * sizeof(*ne));
            if (ne != NULL) {
                r->entries = ne;
                r->entry_cap = n;
            }
        }
        for (size_t i = 0U; i < n && i < r->entry_cap; ++i) {
            const mzt_json *eo = mzt_json_at(earr, i);
            if (eo == NULL || eo->type != MZT_JSON_OBJECT) continue;
            mzt_playlist_import_entry *dst = &r->entries[r->entry_count++];
            memset(dst, 0, sizeof(*dst));
            copy_str(dst->status, sizeof(dst->status), mzt_json_str(mzt_json_get(eo, "status"), ""));
            copy_str(dst->title, sizeof(dst->title), mzt_json_str(mzt_json_get(eo, "title"), ""));
            copy_str(dst->artist, sizeof(dst->artist), mzt_json_str(mzt_json_get(eo, "artist"), ""));
            copy_str(dst->resolved, sizeof(dst->resolved), mzt_json_str(mzt_json_get(eo, "resolved"), ""));
            dst->score = (int)mzt_json_i64(mzt_json_get(eo, "score"), 0);
            dst->candidates = parse_playlist_candidates(mzt_json_get(eo, "candidates"), &dst->candidate_count);
        }
    }
    if (!r->dry_run) {
        c->st.playlists_push_rev++;
    }
}

static void apply_playback_resume_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_playback_resume *pr = &c->st.playback_resume;
    pr->loaded = true;
    if (mzt_json_get(msg, "available") != NULL || mzt_json_get(msg, "has_resume") != NULL) {
        pr->available = mzt_json_bool(mzt_json_get(msg, "available"),
                                      mzt_json_bool(mzt_json_get(msg, "has_resume"), false));
    }
    if (mzt_json_get(msg, "save_position") != NULL) {
        pr->save_position = mzt_json_bool(mzt_json_get(msg, "save_position"), pr->save_position);
    }
    if (mzt_json_get(msg, "restore_state") != NULL) {
        pr->restore_state = mzt_json_bool(mzt_json_get(msg, "restore_state"), pr->restore_state);
    }
    pr->queue_unlimited[0] = mzt_json_bool(mzt_json_get(msg, "saved_queue_unlimited"), pr->queue_unlimited[0]);
    pr->queue_unlimited[1] = mzt_json_bool(mzt_json_get(msg, "radio_saved_queue_unlimited"), pr->queue_unlimited[1]);
    const int64_t regular_limit = mzt_json_i64(mzt_json_get(msg, "saved_queue_limit"), pr->queue_limits[0]);
    const int64_t radio_limit = mzt_json_i64(mzt_json_get(msg, "radio_saved_queue_limit"), pr->queue_limits[1]);
    if (regular_limit >= 1 && regular_limit <= 10000) pr->queue_limits[0] = (int)regular_limit;
    if (radio_limit >= 1 && radio_limit <= 10000) pr->queue_limits[1] = (int)radio_limit;
    if (mzt_json_get(msg, "title") != NULL) copy_str(pr->title, sizeof(pr->title), mzt_json_str(mzt_json_get(msg, "title"), ""));
    if (mzt_json_get(msg, "artist") != NULL) copy_str(pr->artist, sizeof(pr->artist), mzt_json_str(mzt_json_get(msg, "artist"), ""));
    if (mzt_json_get(msg, "album") != NULL) copy_str(pr->album, sizeof(pr->album), mzt_json_str(mzt_json_get(msg, "album"), ""));
    if (mzt_json_get(msg, "path") != NULL) copy_str(pr->path, sizeof(pr->path), mzt_json_str(mzt_json_get(msg, "path"), ""));
    if (mzt_json_get(msg, "position_ms") != NULL) {
        pr->position_sec = mzt_json_num(mzt_json_get(msg, "position_ms"), 0.0) / 1000.0;
    } else if (mzt_json_get(msg, "position_sec") != NULL) {
        pr->position_sec = mzt_json_num(mzt_json_get(msg, "position_sec"), 0.0);
    }
    if (mzt_json_get(msg, "duration_ms") != NULL) {
        pr->duration_sec = mzt_json_num(mzt_json_get(msg, "duration_ms"), 0.0) / 1000.0;
    } else if (mzt_json_get(msg, "duration_sec") != NULL) {
        pr->duration_sec = mzt_json_num(mzt_json_get(msg, "duration_sec"), 0.0);
    }
    if (mzt_json_get(msg, "queue_index") != NULL) pr->queue_index = (int)mzt_json_i64(mzt_json_get(msg, "queue_index"), 0);
    if (mzt_json_get(msg, "queue_count") != NULL) pr->queue_count = (int)mzt_json_i64(mzt_json_get(msg, "queue_count"), 0);
    const mzt_json *sv = mzt_json_get(msg, "saved_at");
    if (sv != NULL) {
        if (sv->type == MZT_JSON_NUMBER) {
            int64_t ts = mzt_json_i64(sv, 0);
            if (ts > 0) snprintf(pr->saved_at, sizeof(pr->saved_at), "epoch %lld", (long long)ts);
            else pr->saved_at[0] = '\0';
        } else {
            copy_str(pr->saved_at, sizeof(pr->saved_at), mzt_json_str(sv, ""));
        }
    }
    copy_str(pr->message, sizeof(pr->message), mzt_json_str(mzt_json_get(msg, "message"), ""));
}

static bool ext_state_can_invoke(const char *state) {
    if (state == NULL || state[0] == '\0') return false;
    return strcasecmp(state, "stopped") == 0 ||
           strcasecmp(state, "starting") == 0 ||
           strcasecmp(state, "ready") == 0 ||
           strcasecmp(state, "needs-sign-in") == 0 ||
           strcasecmp(state, "needs_sign_in") == 0 ||
           strcasecmp(state, "needs-attention") == 0 ||
           strcasecmp(state, "needs_attention") == 0 ||
           strcasecmp(state, "connected") == 0 ||
           strcasecmp(state, "running") == 0;
}

bool mzt_ext_can_browse(const mzt_ext_info *e) {
    if (e == NULL) return false;
    bool can_invoke = e->has_can_invoke_actions
        ? e->can_invoke_actions
        : (e->can_invoke_actions || (e->enabled && ext_state_can_invoke(e->state)));
    if (!can_invoke) return false;
    return e->has_catalogue || e->destination_count > 0;
}

bool mzt_ext_action_can_invoke(const mzt_ext_info *e, const mzt_ext_action_def *action) {
    if (e == NULL || action == NULL || !e->can_invoke_actions ||
        action->id[0] == '\0' || strcmp(action->placement, "extensions-menu") != 0) return false;
    for (int i = 0; i < e->granted_count; ++i) {
        if (strcmp(e->granted[i], "actions") == 0) return true;
    }
    return false;
}

static void free_extensions_array(mzt_ipc_state *s) {
    if (s == NULL || s->extensions == NULL) return;
    for (size_t i = 0U; i < s->extension_cap; ++i) {
        free(s->extensions[i].granted);
        s->extensions[i].granted = NULL;
        s->extensions[i].granted_count = 0;
        s->extensions[i].granted_cap = 0;
        free(s->extensions[i].destinations);
        s->extensions[i].destinations = NULL;
        s->extensions[i].destination_count = 0;
        s->extensions[i].destination_cap = 0;
        free(s->extensions[i].connections);
        free(s->extensions[i].reports);
        s->extensions[i].reports = NULL;
        s->extensions[i].connections = NULL;
        s->extensions[i].connection_count = 0;
        s->extensions[i].connection_cap = 0;
        free(s->extensions[i].readiness);
        s->extensions[i].readiness = NULL;
        s->extensions[i].readiness_cap = 0U;
        s->extensions[i].readiness_count = 0U;
        free(s->extensions[i].actions);
        s->extensions[i].actions = NULL;
        s->extensions[i].action_count = 0;
        s->extensions[i].action_cap = 0;
    }
}

static void clear_ext_sections(mzt_ipc_state *s) {
    if (s == NULL) return;
    for (size_t i = 0U; i < s->ext_section_count; ++i) {
        s->ext_sections[i].row_count = 0;
        s->ext_sections[i].has_more = false;
        s->ext_sections[i].next_cursor[0] = '\0';
    }
    s->ext_section_count = 0U;
}

static void free_ext_sections(mzt_ipc_state *s) {
    if (s == NULL || s->ext_sections == NULL) return;
    for (size_t i = 0U; i < s->ext_section_cap; ++i) {
        free(s->ext_sections[i].row_indices);
        s->ext_sections[i].row_indices = NULL;
        s->ext_sections[i].row_count = 0;
        s->ext_sections[i].row_cap = 0;
    }
    free(s->ext_sections);
    s->ext_sections = NULL;
    s->ext_section_count = 0U;
    s->ext_section_cap = 0U;
}

static mzt_ext_section *alloc_ext_section(mzt_ipc_state *s) {
    if (s->ext_section_count >= s->ext_section_cap) {
        size_t ncap = s->ext_section_cap == 0U ? 8U : s->ext_section_cap * 2U;
        mzt_ext_section *ns = (mzt_ext_section *)realloc(s->ext_sections, ncap * sizeof(*ns));
        if (ns == NULL) return NULL;
        memset(ns + s->ext_section_cap, 0, (ncap - s->ext_section_cap) * sizeof(*ns));
        s->ext_sections = ns;
        s->ext_section_cap = ncap;
    }
    mzt_ext_section *sec = &s->ext_sections[s->ext_section_count++];
    sec->title[0] = '\0';
    sec->is_list = false;
    sec->has_more = false;
    sec->load_failed = false;
    sec->next_cursor[0] = '\0';
    sec->row_count = 0;
    return sec;
}

static bool ext_section_push_row(mzt_ext_section *sec, int row_idx) {
    if (sec == NULL) return false;
    if (sec->row_count >= sec->row_cap) {
        int ncap = sec->row_cap == 0 ? 32 : sec->row_cap * 2;
        int *nr = (int *)realloc(sec->row_indices, (size_t)ncap * sizeof(*nr));
        if (nr == NULL) return false;
        sec->row_indices = nr;
        sec->row_cap = ncap;
    }
    sec->row_indices[sec->row_count++] = row_idx;
    return true;
}

static bool ext_actions_push(mzt_ipc_state *s, const mzt_ext_comp_action *act) {
    if (s == NULL || act == NULL) return false;
    if (s->ext_action_count >= s->ext_action_cap) {
        size_t ncap = s->ext_action_cap == 0U ? 8U : s->ext_action_cap * 2U;
        mzt_ext_comp_action *na = (mzt_ext_comp_action *)realloc(s->ext_actions, ncap * sizeof(*na));
        if (na == NULL) return false;
        s->ext_actions = na;
        s->ext_action_cap = ncap;
    }
    s->ext_actions[s->ext_action_count++] = *act;
    return true;
}

static void format_vault_description(mzt_ext_vault_state *v) {
    if (v == NULL) return;
    if (v->description[0] != '\0') return;
    const char *bname = "OS Keyring";
    if (strcasecmp(v->backend, "passphrase") == 0) bname = "Passphrase Vault";
    else if (strcasecmp(v->backend, "session-memory") == 0 || strcasecmp(v->backend, "memory") == 0) bname = "Memory (session only)";

    if (v->opening) {
        snprintf(v->description, sizeof(v->description), "%s: opening vault...", bname);
    } else if (v->unlocked || strcasecmp(v->state, "ready") == 0) {
        snprintf(v->description, sizeof(v->description), "%s: Unlocked", bname);
    } else if (strcasecmp(v->state, "locked") == 0) {
        snprintf(v->description, sizeof(v->description), "%s: Locked", bname);
    } else if (v->state[0] != '\0') {
        snprintf(v->description, sizeof(v->description), "%s: %s", bname, v->state);
    } else {
        snprintf(v->description, sizeof(v->description), "%s: Unchecked", bname);
    }
}

static void apply_ext_vault_obj(mzt_ext_vault_state *v, const mzt_json *obj) {
    if (v == NULL || obj == NULL || obj->type != MZT_JSON_OBJECT) return;
    const mzt_json *ss = mzt_json_get(obj, "secret_storage");
    const mzt_json *vo = mzt_json_get(obj, "vault");
    const mzt_json *src = (ss != NULL && ss->type == MZT_JSON_OBJECT) ? ss : obj;

    const char *backend = mzt_json_str(mzt_json_get(obj, "backend"), NULL);
    if (backend == NULL) backend = mzt_json_str(mzt_json_get(src, "backend"), NULL);
    if (backend == NULL) backend = mzt_json_str(mzt_json_get(obj, "backend_id"), NULL);
    if (backend == NULL && vo != NULL && vo->type == MZT_JSON_OBJECT) {
        backend = mzt_json_str(mzt_json_get(vo, "backend"), NULL);
    }
    if (backend != NULL && backend[0] != '\0') copy_str(v->backend, sizeof(v->backend), backend);

    const char *st = mzt_json_str(mzt_json_get(src, "state"), NULL);
    if (st == NULL) st = mzt_json_str(mzt_json_get(src, "health"), NULL);
    if (st == NULL) st = mzt_json_str(mzt_json_get(obj, "vault_result"), NULL);
    if (st == NULL && vo != NULL && vo->type == MZT_JSON_OBJECT) {
        st = mzt_json_str(mzt_json_get(vo, "state"), NULL);
        if (st == NULL) st = mzt_json_str(mzt_json_get(vo, "result"), NULL);
    }
    if (st != NULL && st[0] != '\0') copy_str(v->state, sizeof(v->state), st);

    if (mzt_json_get(src, "persistent") != NULL) {
        v->persistent = mzt_json_bool(mzt_json_get(src, "persistent"), v->persistent);
    } else if (v->backend[0] != '\0') {
        v->persistent = (strcasecmp(v->backend, "session-memory") != 0 &&
                         strcasecmp(v->backend, "memory") != 0);
    }

    const mzt_json *vsrc = (vo != NULL && vo->type == MZT_JSON_OBJECT) ? vo : obj;
    if (mzt_json_get(obj, "vault_unlocked") != NULL) {
        v->unlocked = mzt_json_bool(mzt_json_get(obj, "vault_unlocked"), false);
    } else if (mzt_json_get(vsrc, "unlocked") != NULL) {
        v->unlocked = mzt_json_bool(mzt_json_get(vsrc, "unlocked"), false);
    } else if (mzt_json_get(src, "unlocked") != NULL) {
        v->unlocked = mzt_json_bool(mzt_json_get(src, "unlocked"), false);
    } else if (strcasecmp(v->state, "ready") == 0) {
        v->unlocked = true;
    } else if (strcasecmp(v->state, "locked") == 0) {
        v->unlocked = false;
    }

    if (mzt_json_get(obj, "vault_opening") != NULL) {
        v->opening = mzt_json_bool(mzt_json_get(obj, "vault_opening"), false);
    } else if (mzt_json_get(vsrc, "opening") != NULL) {
        v->opening = mzt_json_bool(mzt_json_get(vsrc, "opening"), false);
    } else if (mzt_json_get(src, "opening") != NULL) {
        v->opening = mzt_json_bool(mzt_json_get(src, "opening"), false);
    } else {
        v->opening = false;
    }

    if (mzt_json_get(obj, "vault_exists") != NULL) {
        v->exists = mzt_json_bool(mzt_json_get(obj, "vault_exists"), false);
    } else if (mzt_json_get(vsrc, "exists") != NULL) {
        v->exists = mzt_json_bool(mzt_json_get(vsrc, "exists"), false);
    } else if (mzt_json_get(vsrc, "has_vault") != NULL) {
        v->exists = mzt_json_bool(mzt_json_get(vsrc, "has_vault"), false);
    } else if (v->unlocked || strcasecmp(v->state, "locked") == 0) {
        v->exists = true;
    }

    const char *desc = mzt_json_str(mzt_json_get(obj, "description"), NULL);
    if (desc == NULL || desc[0] == '\0') desc = mzt_json_str(mzt_json_get(obj, "vault_description"), NULL);
    if (desc == NULL || desc[0] == '\0') desc = mzt_json_str(mzt_json_get(vsrc, "description"), NULL);
    if (desc == NULL || desc[0] == '\0') desc = mzt_json_str(mzt_json_get(vsrc, "message"), NULL);
    if (desc == NULL || desc[0] == '\0') desc = mzt_json_str(mzt_json_get(obj, "message"), NULL);
    if (desc != NULL && desc[0] != '\0') {
        copy_str(v->description, sizeof(v->description), desc);
    } else {
        v->description[0] = '\0';
        format_vault_description(v);
    }
    v->loaded = true;
}

static void apply_ext_signin_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    mzt_ext_signin_state *si = &s->ext_signin;

    const mzt_json *view = mzt_json_get(msg, "view");
    const mzt_json *root = (view != NULL && view->type == MZT_JSON_OBJECT) ? view : msg;
    const mzt_json *pr = mzt_json_get(root, "prompt");
    const mzt_json *psrc = (pr != NULL && pr->type == MZT_JSON_OBJECT) ? pr : root;

    const char *eid = mzt_json_str(mzt_json_get(root, "extension_id"), NULL);
    if (eid == NULL) eid = mzt_json_str(mzt_json_get(msg, "extension_id"), NULL);
    if (eid != NULL && eid[0] != '\0') copy_str(si->extension_id, sizeof(si->extension_id), eid);

    const char *ename = mzt_json_str(mzt_json_get(root, "extension_name"), NULL);
    if (ename != NULL && ename[0] != '\0') copy_str(si->extension_name, sizeof(si->extension_name), ename);

    const char *cid = mzt_json_str(mzt_json_get(root, "connection_id"), NULL);
    if (cid == NULL) cid = mzt_json_str(mzt_json_get(root, "connection"), NULL);
    if (cid != NULL && cid[0] != '\0') copy_str(si->connection_id, sizeof(si->connection_id), cid);

    const char *own = mzt_json_str(mzt_json_get(root, "owner"), NULL);
    if (own == NULL) own = mzt_json_str(mzt_json_get(msg, "owner"), NULL);
    if (own != NULL && own[0] != '\0') copy_str(si->owner, sizeof(si->owner), own);

    const char *stage = mzt_json_str(mzt_json_get(root, "stage"), NULL);
    if (stage == NULL) stage = mzt_json_str(mzt_json_get(root, "state"), "");
    copy_str(si->stage, sizeof(si->stage), stage);

    const char *tk = mzt_json_str(mzt_json_get(psrc, "ticket"), "");
    copy_str(si->ticket, sizeof(si->ticket), tk);

    const char *pkind = mzt_json_str(mzt_json_get(psrc, "prompt_kind"), NULL);
    if (pkind == NULL) pkind = mzt_json_str(mzt_json_get(psrc, "kind"), "");
    copy_str(si->prompt_kind, sizeof(si->prompt_kind), pkind);

    const char *cred = mzt_json_str(mzt_json_get(psrc, "credential"), NULL);
    if (cred == NULL || cred[0] == '\0') cred = mzt_json_str(mzt_json_get(psrc, "input_kind"), "");
    copy_str(si->credential, sizeof(si->credential), cred);

    const char *title = mzt_json_str(mzt_json_get(root, "title"), NULL);
    if (title == NULL) title = mzt_json_str(mzt_json_get(psrc, "title"), NULL);
    if (title != NULL && title[0] != '\0') {
        copy_str(si->title, sizeof(si->title), title);
    } else if (si->extension_name[0] != '\0') {
        snprintf(si->title, sizeof(si->title), "Sign in to %s", si->extension_name);
    } else {
        copy_str(si->title, sizeof(si->title), "Extension Sign-In");
    }

    const char *message = mzt_json_str(mzt_json_get(psrc, "message"), NULL);
    if (message == NULL || message[0] == '\0') message = mzt_json_str(mzt_json_get(psrc, "purpose"), NULL);
    if (message == NULL || message[0] == '\0') message = mzt_json_str(mzt_json_get(root, "message"), NULL);
    if (message == NULL || message[0] == '\0') message = mzt_json_str(mzt_json_get(root, "status_text"), NULL);
    if (message == NULL || message[0] == '\0') message = mzt_json_str(mzt_json_get(root, "error"), "");
    copy_str(si->message, sizeof(si->message), message);

    const char *ucode = mzt_json_str(mzt_json_get(psrc, "user_code"), NULL);
    if (ucode == NULL) ucode = mzt_json_str(mzt_json_get(psrc, "code"), "");
    copy_str(si->user_code, sizeof(si->user_code), ucode);

    const char *vuri = mzt_json_str(mzt_json_get(psrc, "verification_uri"), NULL);
    if (vuri == NULL || vuri[0] == '\0') vuri = mzt_json_str(mzt_json_get(psrc, "launch_url"), NULL);
    if (vuri == NULL || vuri[0] == '\0') vuri = mzt_json_str(mzt_json_get(psrc, "url"), "");
    copy_str(si->verification_uri, sizeof(si->verification_uri), vuri);

    si->waiting = mzt_json_bool(mzt_json_get(psrc, "waiting"), false);
    if (mzt_json_get(root, "active") != NULL) {
        si->active = mzt_json_bool(mzt_json_get(root, "active"), false);
    } else {
        si->active = (strcasecmp(si->stage, "pending") == 0 ||
                      strcasecmp(si->stage, "awaiting_input") == 0 ||
                      strcasecmp(si->stage, "awaiting_browser") == 0 ||
                      strcasecmp(si->stage, "device_code") == 0 ||
                      strcasecmp(si->stage, "starting") == 0);
    }

    if (mzt_json_get(psrc, "prompt_secret") != NULL) {
        si->prompt_secret = mzt_json_bool(mzt_json_get(psrc, "prompt_secret"), false);
    } else if (mzt_json_get(root, "prompt_secret") != NULL) {
        si->prompt_secret = mzt_json_bool(mzt_json_get(root, "prompt_secret"), false);
    } else {
        si->prompt_secret = (strcasecmp(si->prompt_kind, "masked-input") == 0 ||
                             strcasecmp(si->prompt_kind, "masked_input") == 0 ||
                             si->credential[0] != '\0');
    }

    if (mzt_json_get(psrc, "can_answer") != NULL) {
        si->can_answer = mzt_json_bool(mzt_json_get(psrc, "can_answer"), false);
    } else if (mzt_json_get(root, "can_answer") != NULL) {
        si->can_answer = mzt_json_bool(mzt_json_get(root, "can_answer"), false);
    } else {
        si->can_answer = (si->prompt_secret ||
                          strcasecmp(si->prompt_kind, "confirm") == 0 ||
                          strcasecmp(si->prompt_kind, "choose") == 0 ||
                          strcasecmp(si->prompt_kind, "text") == 0);
    }

    if (mzt_json_get(psrc, "can_launch") != NULL) {
        si->can_launch = mzt_json_bool(mzt_json_get(psrc, "can_launch"), false);
    } else if (mzt_json_get(root, "can_launch") != NULL) {
        si->can_launch = mzt_json_bool(mzt_json_get(root, "can_launch"), false);
    } else {
        si->can_launch = (si->verification_uri[0] != '\0' ||
                          strcasecmp(si->prompt_kind, "device-code") == 0 ||
                          strcasecmp(si->prompt_kind, "device_code") == 0 ||
                          strcasecmp(si->prompt_kind, "open-url") == 0 ||
                          strcasecmp(si->prompt_kind, "open_url") == 0);
    }

    si->choice_count = 0;
    const mzt_json *choices = mzt_json_get(psrc, "choices");
    if (choices == NULL || choices->type != MZT_JSON_ARRAY) {
        choices = mzt_json_get(psrc, "options");
    }
    if (choices != NULL && choices->type == MZT_JSON_ARRAY) {
        size_t nc = mzt_json_len(choices);
        if ((int)nc > si->choice_cap) {
            int ncap = (int)nc < 8 ? 8 : (int)nc;
            mzt_ext_signin_choice *arr = (mzt_ext_signin_choice *)realloc(si->choices, (size_t)ncap * sizeof(*arr));
            if (arr != NULL) {
                si->choices = arr;
                si->choice_cap = ncap;
            }
        }
        for (size_t i = 0U; i < nc && si->choice_count < si->choice_cap; ++i) {
            const mzt_json *ch = mzt_json_at(choices, i);
            mzt_ext_signin_choice *dst = &si->choices[si->choice_count++];
            memset(dst, 0, sizeof(*dst));
            copy_str(dst->id, sizeof(dst->id), mzt_json_str(mzt_json_get(ch, "id"), ""));
            copy_str(dst->label, sizeof(dst->label), mzt_json_str(mzt_json_get(ch, "label"), dst->id));
        }
    }
}

static void parse_report_groups(mzt_ext_info *dst, const mzt_json *groups) {
    dst->report_warnings = dst->outbox_backlog;
    if (!groups || groups->type != MZT_JSON_ARRAY) return;
    const size_t count = mzt_json_len(groups);
    if (count == 0U) {
        dst->report_warnings = 0;
        return;
    }
    dst->reports = calloc(count, sizeof(*dst->reports));
    if (!dst->reports) return;
    dst->report_warnings = 0;
    for (size_t i = 0; i < count; ++i) {
        const mzt_json *row = mzt_json_at(groups, i);
        const char *target = mzt_json_str(mzt_json_get(row, "target"), "");
        if (strlen(target) != 64U || strspn(target, "0123456789abcdef") != 64U) continue;
        mzt_report_group *group = &dst->reports[dst->report_count];
        group->count = mzt_json_i64(mzt_json_get(row, "count"), 0);
        group->visible = mzt_json_i64(mzt_json_get(row, "visible"), 0);
        if (group->count <= 0 || group->visible < 0 || group->visible > group->count ||
            group->visible > INT64_MAX - dst->report_warnings) continue;
        copy_str(group->target, sizeof(group->target), target);
        copy_str(group->connection, sizeof(group->connection), mzt_json_str(mzt_json_get(row, "connection"), ""));
        copy_str(group->reason, sizeof(group->reason), mzt_json_str(mzt_json_get(row, "reason"), "unavailable"));
        group->oldest_ms = mzt_json_i64(mzt_json_get(row, "oldest_ms"), 0);
        group->can_retry = mzt_json_bool(mzt_json_get(row, "can_retry"), false);
        dst->report_warnings += group->visible;
        dst->report_count++;
    }
}

static bool ext_settings_str_bounded(const mzt_json *v, size_t min_len, size_t max_len) {
    if (v == NULL || v->type != MZT_JSON_STRING || v->u.str.ptr == NULL) return false;
    if (v->u.str.len < min_len || v->u.str.len > max_len) return false;
    return strlen(v->u.str.ptr) == v->u.str.len;
}

static bool ext_settings_exact_int(const mzt_json *v, int64_t *out) {
    if (v == NULL || v->type != MZT_JSON_NUMBER) return false;
    double n = v->u.num;
    if (!isfinite(n) || floor(n) != n) return false;
    if (n < -9007199254740991.0 || n > 9007199254740991.0) return false;
    if (out != NULL) *out = (int64_t)n;
    return true;
}

static bool ext_settings_json_obj_has_duplicates(const mzt_json *obj) {
    if (obj == NULL || obj->type != MZT_JSON_OBJECT) return false;
    for (size_t i = 0U; i < obj->u.obj.len; ++i) {
        const char *ki = obj->u.obj.entries[i].key;
        if (ki == NULL) continue;
        for (size_t j = i + 1U; j < obj->u.obj.len; ++j) {
            const char *kj = obj->u.obj.entries[j].key;
            if (kj != NULL && strcmp(ki, kj) == 0) return true;
        }
    }
    return false;
}

bool mzt_ext_settings_key_valid(const char *key) {
    if (key == NULL) return false;
    size_t len = strlen(key);
    if (len < 1U || len > MZT_EXT_SETTINGS_KEY_MAX) return false;
    for (size_t i = 0U; i < len; ++i) {
        unsigned char ch = (unsigned char)key[i];
        bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

int mzt_ext_settings_find_choice(const mzt_ext_setting_field *f, const char *id) {
    if (f == NULL || id == NULL || f->type != MZT_EXT_SETTING_CHOICE) return -1;
    for (int i = 0; i < f->option_count; ++i) {
        if (strcmp(f->options[i].id, id) == 0) return i;
    }
    return -1;
}

bool mzt_ext_settings_validate_int_str(const mzt_ext_setting_field *f, const char *raw,
                                       int64_t *out_val, char *err_buf, size_t err_cap) {
    if (err_buf != NULL && err_cap > 0U) err_buf[0] = '\0';
    if (f == NULL || f->type != MZT_EXT_SETTING_INT) {
        if (err_buf != NULL && err_cap > 0U) copy_str(err_buf, err_cap, "Invalid integer field.");
        return false;
    }
    if (raw == NULL) {
        if (err_buf != NULL && err_cap > 0U) copy_str(err_buf, err_cap, "Enter a whole number.");
        return false;
    }
    while (*raw == ' ' || *raw == '\t') ++raw;
    if (*raw == '\0') {
        if (err_buf != NULL && err_cap > 0U) copy_str(err_buf, err_cap, "Enter a whole number.");
        return false;
    }
    errno = 0;
    char *end = NULL;
    long long parsed = strtoll(raw, &end, 10);
    if (end == raw || errno == ERANGE) {
        if (err_buf != NULL && err_cap > 0U) copy_str(err_buf, err_cap, "Enter a valid whole number.");
        return false;
    }
    while (*end == ' ' || *end == '\t') ++end;
    if (*end != '\0') {
        if (err_buf != NULL && err_cap > 0U) copy_str(err_buf, err_cap, "Enter a whole number only.");
        return false;
    }
    if (parsed < -9007199254740991LL || parsed > 9007199254740991LL) {
        if (err_buf != NULL && err_cap > 0U) copy_str(err_buf, err_cap, "Number is out of supported integer range.");
        return false;
    }
    int64_t val = (int64_t)parsed;
    if (f->has_min && val < f->min_val) {
        if (err_buf != NULL && err_cap > 0U) {
            if (f->has_max) {
                snprintf(err_buf, err_cap, "Must be between %lld and %lld.",
                         (long long)f->min_val, (long long)f->max_val);
            } else {
                snprintf(err_buf, err_cap, "Must be at least %lld.", (long long)f->min_val);
            }
        }
        return false;
    }
    if (f->has_max && val > f->max_val) {
        if (err_buf != NULL && err_cap > 0U) {
            if (f->has_min) {
                snprintf(err_buf, err_cap, "Must be between %lld and %lld.",
                         (long long)f->min_val, (long long)f->max_val);
            } else {
                snprintf(err_buf, err_cap, "Must be at most %lld.", (long long)f->max_val);
            }
        }
        return false;
    }
    if (out_val != NULL) *out_val = val;
    return true;
}

bool mzt_ext_settings_validate_text(const mzt_ext_setting_field *f, const char *raw,
                                    char *err_buf, size_t err_cap) {
    if (err_buf != NULL && err_cap > 0U) err_buf[0] = '\0';
    if (f == NULL || f->type != MZT_EXT_SETTING_TEXT || raw == NULL) {
        if (err_buf != NULL && err_cap > 0U) copy_str(err_buf, err_cap, "Invalid text value.");
        return false;
    }
    int lim = (f->has_max_length && f->max_length > 0 && f->max_length <= MZT_EXT_SETTINGS_TEXT_MAX)
        ? f->max_length : MZT_EXT_SETTINGS_TEXT_MAX;
    size_t len = strlen(raw);
    if (len > (size_t)lim) {
        if (err_buf != NULL && err_cap > 0U) {
            snprintf(err_buf, err_cap, "Exceeds maximum of %d UTF-8 bytes (%zu/%d).", lim, len, lim);
        }
        return false;
    }
    return true;
}

static bool ext_settings_parse_and_validate(const mzt_json *msg, const char *expected_ext_id,
                                            mzt_ext_setting_field *out_fields,
                                            mzt_ext_setting_value *out_values,
                                            int *out_count, bool *out_restart_required) {
    if (msg == NULL || msg->type != MZT_JSON_OBJECT || expected_ext_id == NULL || expected_ext_id[0] == '\0') {
        return false;
    }
    const mzt_json *j_eid = mzt_json_get(msg, "extension_id");
    if (!ext_settings_str_bounded(j_eid, 1U, 95U) || strcmp(j_eid->u.str.ptr, expected_ext_id) != 0) {
        return false;
    }
    const mzt_json *j_rr = mzt_json_get(msg, "restart_required");
    bool restart_req = false;
    if (j_rr != NULL && j_rr->type != MZT_JSON_NULL) {
        if (j_rr->type != MZT_JSON_BOOL) return false;
        restart_req = j_rr->u.b;
    }
    const mzt_json *j_settings = mzt_json_get(msg, "settings");
    if (j_settings == NULL || j_settings->type != MZT_JSON_ARRAY) return false;
    size_t count = mzt_json_len(j_settings);
    if (count > MZT_EXT_SETTINGS_MAX_FIELDS) return false;

    const mzt_json *j_values = mzt_json_get(msg, "values");
    if (j_values != NULL && j_values->type != MZT_JSON_NULL) {
        if (j_values->type != MZT_JSON_OBJECT || ext_settings_json_obj_has_duplicates(j_values)) {
            return false;
        }
    } else if (count > 0U) {
        return false;
    }

    for (size_t i = 0U; i < count; ++i) {
        const mzt_json *jf = mzt_json_at(j_settings, i);
        if (jf == NULL || jf->type != MZT_JSON_OBJECT) return false;

        const mzt_json *j_key = mzt_json_get(jf, "key");
        if (!ext_settings_str_bounded(j_key, 1U, MZT_EXT_SETTINGS_KEY_MAX) ||
            !mzt_ext_settings_key_valid(j_key->u.str.ptr)) {
            return false;
        }
        for (size_t prev = 0U; prev < i; ++prev) {
            if (strcmp(out_fields[prev].key, j_key->u.str.ptr) == 0) return false;
        }

        const mzt_json *j_type = mzt_json_get(jf, "type");
        if (!ext_settings_str_bounded(j_type, 1U, 16U)) return false;

        const mzt_json *j_label = mzt_json_get(jf, "label");
        if (!ext_settings_str_bounded(j_label, 1U, MZT_EXT_SETTINGS_LABEL_MAX)) return false;

        const mzt_json *j_desc = mzt_json_get(jf, "description");
        if (j_desc != NULL && j_desc->type != MZT_JSON_NULL &&
            !ext_settings_str_bounded(j_desc, 0U, MZT_EXT_SETTINGS_DESC_MAX)) {
            return false;
        }

        const mzt_json *j_def = mzt_json_get(jf, "default");
        if (j_def == NULL) return false;

        mzt_ext_setting_field *f = &out_fields[i];
        mzt_ext_setting_value *v = &out_values[i];
        memset(f, 0, sizeof(*f));
        memset(v, 0, sizeof(*v));
        copy_str(f->key, sizeof(f->key), j_key->u.str.ptr);
        copy_str(f->label, sizeof(f->label), j_label->u.str.ptr);
        if (j_desc != NULL && j_desc->type == MZT_JSON_STRING) {
            copy_str(f->description, sizeof(f->description), j_desc->u.str.ptr);
        }

        const mzt_json *j_eff = (j_values != NULL && j_values->type == MZT_JSON_OBJECT)
            ? mzt_json_get(j_values, f->key) : NULL;

        if (strcmp(j_type->u.str.ptr, "bool") == 0) {
            if (j_def->type != MZT_JSON_BOOL) return false;
            f->type = MZT_EXT_SETTING_BOOL;
            f->default_bool = j_def->u.b;
            v->type = MZT_EXT_SETTING_BOOL;
            if (j_eff != NULL) {
                if (j_eff->type != MZT_JSON_BOOL) return false;
                v->b = j_eff->u.b;
            } else {
                v->b = f->default_bool;
            }
        } else if (strcmp(j_type->u.str.ptr, "choice") == 0) {
            f->type = MZT_EXT_SETTING_CHOICE;
            v->type = MZT_EXT_SETTING_CHOICE;
            const mzt_json *j_opts = mzt_json_get(jf, "options");
            if (j_opts == NULL || j_opts->type != MZT_JSON_ARRAY) return false;
            size_t oc = mzt_json_len(j_opts);
            if (oc < 1U || oc > MZT_EXT_SETTINGS_MAX_OPTIONS) return false;
            for (size_t oi = 0U; oi < oc; ++oi) {
                const mzt_json *jo = mzt_json_at(j_opts, oi);
                if (jo == NULL || jo->type != MZT_JSON_OBJECT) return false;
                const mzt_json *joid = mzt_json_get(jo, "id");
                const mzt_json *jolbl = mzt_json_get(jo, "label");
                if (!ext_settings_str_bounded(joid, 1U, MZT_EXT_SETTINGS_OPT_ID_MAX) ||
                    !ext_settings_str_bounded(jolbl, 1U, MZT_EXT_SETTINGS_LABEL_MAX)) {
                    return false;
                }
                for (size_t po = 0U; po < oi; ++po) {
                    if (strcmp(f->options[po].id, joid->u.str.ptr) == 0) return false;
                }
                copy_str(f->options[oi].id, sizeof(f->options[oi].id), joid->u.str.ptr);
                copy_str(f->options[oi].label, sizeof(f->options[oi].label), jolbl->u.str.ptr);
                f->option_count++;
            }
            if (!ext_settings_str_bounded(j_def, 1U, MZT_EXT_SETTINGS_OPT_ID_MAX) ||
                mzt_ext_settings_find_choice(f, j_def->u.str.ptr) < 0) {
                return false;
            }
            copy_str(f->default_str, sizeof(f->default_str), j_def->u.str.ptr);
            if (j_eff != NULL) {
                if (!ext_settings_str_bounded(j_eff, 1U, MZT_EXT_SETTINGS_OPT_ID_MAX) ||
                    mzt_ext_settings_find_choice(f, j_eff->u.str.ptr) < 0) {
                    return false;
                }
                copy_str(v->s, sizeof(v->s), j_eff->u.str.ptr);
            } else {
                copy_str(v->s, sizeof(v->s), f->default_str);
            }
        } else if (strcmp(j_type->u.str.ptr, "int") == 0) {
            f->type = MZT_EXT_SETTING_INT;
            v->type = MZT_EXT_SETTING_INT;
            const mzt_json *j_min = mzt_json_get(jf, "min");
            const mzt_json *j_max = mzt_json_get(jf, "max");
            const mzt_json *j_step = mzt_json_get(jf, "step");
            if (j_min != NULL && j_min->type != MZT_JSON_NULL) {
                if (!ext_settings_exact_int(j_min, &f->min_val)) return false;
                f->has_min = true;
            }
            if (j_max != NULL && j_max->type != MZT_JSON_NULL) {
                if (!ext_settings_exact_int(j_max, &f->max_val)) return false;
                f->has_max = true;
            }
            if (f->has_min && f->has_max && f->min_val > f->max_val) return false;
            if (j_step != NULL && j_step->type != MZT_JSON_NULL) {
                if (!ext_settings_exact_int(j_step, &f->step_val) || f->step_val <= 0) return false;
                f->has_step = true;
            }
            if (!ext_settings_exact_int(j_def, &f->default_int)) return false;
            if ((f->has_min && f->default_int < f->min_val) ||
                (f->has_max && f->default_int > f->max_val)) {
                return false;
            }
            if (j_eff != NULL) {
                if (!ext_settings_exact_int(j_eff, &v->i)) return false;
                if ((f->has_min && v->i < f->min_val) || (f->has_max && v->i > f->max_val)) {
                    return false;
                }
            } else {
                v->i = f->default_int;
            }
        } else if (strcmp(j_type->u.str.ptr, "text") == 0) {
            f->type = MZT_EXT_SETTING_TEXT;
            v->type = MZT_EXT_SETTING_TEXT;
            const mzt_json *j_ml = mzt_json_get(jf, "max_length");
            int eff_max = MZT_EXT_SETTINGS_TEXT_MAX;
            if (j_ml != NULL && j_ml->type != MZT_JSON_NULL) {
                int64_t ml = 0;
                if (!ext_settings_exact_int(j_ml, &ml) || ml < 1 || ml > MZT_EXT_SETTINGS_TEXT_MAX) {
                    return false;
                }
                f->has_max_length = true;
                f->max_length = (int)ml;
                eff_max = f->max_length;
            }
            if (!ext_settings_str_bounded(j_def, 0U, (size_t)eff_max)) return false;
            copy_str(f->default_str, sizeof(f->default_str), j_def->u.str.ptr);
            if (j_eff != NULL) {
                if (!ext_settings_str_bounded(j_eff, 0U, (size_t)eff_max)) return false;
                copy_str(v->s, sizeof(v->s), j_eff->u.str.ptr);
            } else {
                copy_str(v->s, sizeof(v->s), f->default_str);
            }
        } else {
            return false;
        }
    }

    *out_count = (int)count;
    *out_restart_required = restart_req;
    return true;
}

static void apply_ext_settings_reply(mzt_ipc *c, const pending_req *pr, const mzt_json *msg,
                                     bool from_write, bool was_reset) {
    mzt_ext_settings_state *es = &c->st.ext_settings;
    mzt_ext_setting_field parsed_fields[MZT_EXT_SETTINGS_MAX_FIELDS];
    mzt_ext_setting_value parsed_values[MZT_EXT_SETTINGS_MAX_FIELDS];
    int parsed_count = 0;
    bool restart_req = false;

    if (!ext_settings_parse_and_validate(msg, pr->aux_str, parsed_fields, parsed_values,
                                         &parsed_count, &restart_req)) {
        es->loading = false;
        es->saving = false;
        es->from_write = from_write;
        es->last_was_reset = was_reset;
        es->has_error = true;
        es->unsupported = false;
        if (!from_write) {
            copy_str(es->extension_id, sizeof(es->extension_id), pr->aux_str);
            es->field_count = 0;
            es->loaded = false;
            es->restart_required = false;
            copy_str(es->error, sizeof(es->error), "Extension returned an invalid preferences schema.");
        } else {
            copy_str(es->error, sizeof(es->error), "Extension returned an invalid preferences reply.");
        }
        es->serial++;
        return;
    }

    copy_str(es->extension_id, sizeof(es->extension_id), pr->aux_str);
    es->field_count = parsed_count;
    if (parsed_count > 0) {
        memcpy(es->fields, parsed_fields, (size_t)parsed_count * sizeof(es->fields[0]));
        memcpy(es->values, parsed_values, (size_t)parsed_count * sizeof(es->values[0]));
    }
    es->loading = false;
    es->saving = false;
    es->loaded = true;
    es->from_write = from_write;
    es->last_was_reset = was_reset;
    es->has_error = false;
    es->unsupported = false;
    es->error[0] = '\0';
    es->restart_required = restart_req;
    es->serial++;
}

static uint64_t ext_readiness_signature(const mzt_ipc_state *s) {
    uint64_t h = UINT64_C(14695981039346656037);
    if (s == NULL) return h;
    for (size_t i = 0U; i < s->extension_count; ++i) {
        const mzt_ext_info *e = &s->extensions[i];
        for (const unsigned char *p = (const unsigned char *)e->id; *p != 0U; ++p) {
            h ^= (uint64_t)(*p);
            h *= UINT64_C(1099511628211);
        }
        h ^= 0xFFU;
        h *= UINT64_C(1099511628211);
        for (const unsigned char *p = (const unsigned char *)e->state; *p != 0U; ++p) {
            h ^= (uint64_t)(*p);
            h *= UINT64_C(1099511628211);
        }
        uint64_t flags = (e->enabled ? 1ULL : 0ULL) |
                         (e->connected ? 2ULL : 0ULL) |
                         (mzt_ext_can_browse(e) ? 4ULL : 0ULL) |
                         ((uint64_t)(unsigned int)e->connection_count << 8);
        h ^= flags;
        h *= UINT64_C(1099511628211);
        for (int j = 0; j < e->connection_count; ++j) {
            const mzt_ext_conn *ec = &e->connections[j];
            for (const unsigned char *p = (const unsigned char *)ec->connection; *p != 0U; ++p) {
                h ^= (uint64_t)(*p);
                h *= UINT64_C(1099511628211);
            }
            h ^= (ec->connected ? 1ULL : 0ULL) | (ec->retired ? 2ULL : 0ULL);
            h *= UINT64_C(1099511628211);
        }
    }
    return h;
}

static mzt_ext_trust ext_trust_parse(const mzt_json *value) {
    const char *trust = mzt_json_str(value, NULL);
    /* An embedded NUL would end the comparison before the value does. */
    if (trust == NULL || strlen(trust) != value->u.str.len) return MZT_EXT_TRUST_UNVERIFIED;
    if (strcmp(trust, "first-party") == 0) return MZT_EXT_TRUST_FIRST_PARTY;
    if (strcmp(trust, "third-party") == 0) return MZT_EXT_TRUST_THIRD_PARTY;
    return MZT_EXT_TRUST_UNVERIFIED;
}

static void apply_extensions_list_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    bool was_loaded = s->extensions_loaded;
    size_t prev_browsable = 0U;
    for (size_t i = 0U; i < s->extension_count; ++i) {
        if (mzt_ext_can_browse(&s->extensions[i])) prev_browsable++;
    }
    uint64_t prev_ready_sig = ext_readiness_signature(s);

    if (mzt_json_get(msg, "online_checks") != NULL) {
        s->ext_online_checks = mzt_json_bool(mzt_json_get(msg, "online_checks"), s->ext_online_checks);
    }
    const mzt_json *storage = mzt_json_get(msg, "storage_ready");
    if (storage && storage->type == MZT_JSON_BOOL) {
        s->ext_storage_reported = true;
        s->ext_storage_ready = storage->u.b;
    }
    if (mzt_json_get(msg, "storage_error") != NULL) {
        copy_str(s->ext_storage_error, sizeof(s->ext_storage_error),
                 mzt_json_str(mzt_json_get(msg, "storage_error"), ""));
    }
    if (mzt_json_get(msg, "secret_storage") != NULL) {
        apply_ext_vault_obj(&s->ext_vault, msg);
    }

    const mzt_json *exts = mzt_json_get(msg, "extensions");
    for (size_t i = 0U; i < s->extension_count; ++i) {
        s->extensions[i].granted_count = 0;
        s->extensions[i].destination_count = 0;
        s->extensions[i].connection_count = 0;
        s->extensions[i].action_count = 0;
    }
    s->extension_count = 0U;
    size_t new_browsable = 0U;
    if (exts != NULL && exts->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(exts);
        if (n > s->extension_cap) {
            size_t ncap = n < 16U ? 16U : n;
            mzt_ext_info *ne = (mzt_ext_info *)realloc(s->extensions, ncap * sizeof(*ne));
            if (ne != NULL) {
                memset(ne + s->extension_cap, 0, (ncap - s->extension_cap) * sizeof(*ne));
                s->extensions = ne;
                s->extension_cap = ncap;
            }
        }
        for (size_t i = 0; i < n && s->extension_count < s->extension_cap; ++i) {
            const mzt_json *e = mzt_json_at(exts, i);
            mzt_ext_info *dst = &s->extensions[s->extension_count++];
            char (*saved_granted)[64] = dst->granted;
            int saved_gcap = dst->granted_cap;
            mzt_ext_dest *saved_dests = dst->destinations;
            int saved_dcap = dst->destination_cap;
            mzt_ext_conn *saved_conns = dst->connections;
            int saved_ccap = dst->connection_cap;
            mzt_ext_action_def *saved_acts = dst->actions;
            int saved_acap = dst->action_cap;
            mzt_ext_readiness *saved_readiness = dst->readiness;
            size_t saved_readiness_cap = dst->readiness_cap;
            free(dst->reports);
            memset(dst, 0, sizeof(*dst));
            dst->readiness = saved_readiness;
            dst->readiness_cap = saved_readiness_cap;
            dst->granted = saved_granted;
            dst->granted_cap = saved_gcap;
            dst->destinations = saved_dests;
            dst->destination_cap = saved_dcap;
            dst->connections = saved_conns;
            dst->connection_cap = saved_ccap;
            dst->actions = saved_acts;
            dst->action_cap = saved_acap;

            copy_str(dst->id, sizeof(dst->id), mzt_json_str(mzt_json_get(e, "id"), ""));
            copy_str(dst->name, sizeof(dst->name), mzt_json_str(mzt_json_get(e, "name"), dst->id));
            copy_str(dst->recommendation_label, sizeof(dst->recommendation_label),
                     mzt_json_str(mzt_json_get(e, "recommendation_label"), ""));
            copy_str(dst->version, sizeof(dst->version), mzt_json_str(mzt_json_get(e, "version"), ""));
            const char *lver = mzt_json_str(mzt_json_get(e, "latest_version"), NULL);
            if (lver == NULL || lver[0] == '\0') lver = mzt_json_str(mzt_json_get(e, "remote_version"), "");
            copy_str(dst->latest_version, sizeof(dst->latest_version), lver);
            copy_str(dst->publisher, sizeof(dst->publisher), mzt_json_str(mzt_json_get(e, "publisher"), ""));
            copy_str(dst->publisher_fingerprint, sizeof(dst->publisher_fingerprint),
                     mzt_json_str(mzt_json_get(e, "publisher_fingerprint"), ""));
            dst->trust = ext_trust_parse(mzt_json_get(e, "trust"));
            copy_str(dst->state, sizeof(dst->state), mzt_json_str(mzt_json_get(e, "state"), ""));
            copy_str(dst->message, sizeof(dst->message), mzt_json_str(mzt_json_get(e, "message"), ""));
            copy_str(dst->last_error, sizeof(dst->last_error), mzt_json_str(mzt_json_get(e, "last_error"), ""));
            copy_str(dst->account_label, sizeof(dst->account_label),
                     mzt_json_str(mzt_json_get(e, "account_label"), ""));
            copy_str(dst->account_handle, sizeof(dst->account_handle),
                     mzt_json_str(mzt_json_get(e, "account_handle"), ""));
            {
                const mzt_json *av = mzt_json_get(e, "account_avatar");
                if (av != NULL && av->type == MZT_JSON_OBJECT) {
                    copy_str(dst->account_avatar_ref, sizeof(dst->account_avatar_ref),
                             mzt_json_str(mzt_json_get(av, "ref"), ""));
                    copy_str(dst->account_avatar_sha256, sizeof(dst->account_avatar_sha256),
                             mzt_json_str(mzt_json_get(av, "sha256"), ""));
                } else {
                    dst->account_avatar_ref[0] = '\0';
                    dst->account_avatar_sha256[0] = '\0';
                }
            }
            copy_str(dst->release_source, sizeof(dst->release_source),
                     mzt_json_str(mzt_json_get(e, "source"), ""));

            dst->outbox_backlog = (int)mzt_json_i64(mzt_json_get(e, "outbox_backlog"), 0);
            dst->oldest_unacked_ms = mzt_json_i64(mzt_json_get(e, "oldest_unacked_ms"), 0);
            parse_report_groups(dst, mzt_json_get(e, "report_groups"));
            const mzt_json *readiness = mzt_json_get(e, "readiness");
            size_t readiness_count = mzt_json_len(readiness);
            if (readiness_count > dst->readiness_cap) {
                mzt_ext_readiness *rows = realloc(dst->readiness, readiness_count * sizeof(*rows));
                if (rows != NULL) {
                    dst->readiness = rows;
                    dst->readiness_cap = readiness_count;
                }
            }
            for (size_t j = 0U; j < readiness_count && j < dst->readiness_cap; ++j) {
                const mzt_json *row = mzt_json_at(readiness, j);
                mzt_ext_readiness *ready = &dst->readiness[dst->readiness_count++];
                copy_str(ready->capability, sizeof(ready->capability), mzt_json_str(mzt_json_get(row, "capability"), ""));
                copy_str(ready->connection, sizeof(ready->connection), mzt_json_str(mzt_json_get(row, "connection"), ""));
                copy_str(ready->state, sizeof(ready->state), mzt_json_str(mzt_json_get(row, "state"), ""));
                copy_str(ready->reason, sizeof(ready->reason), mzt_json_str(mzt_json_get(row, "reason"), ""));
            }

            dst->sign_in_available = mzt_json_bool(mzt_json_get(e, "sign_in_available"), false);
            dst->update_available = mzt_json_bool(mzt_json_get(e, "update_available"), false);
            if (!dst->update_available && dst->latest_version[0] != '\0' &&
                strcmp(dst->latest_version, dst->version) != 0) {
                dst->update_available = true;
            }
            dst->auto_update = mzt_json_bool(mzt_json_get(e, "auto_update"), false);
            dst->auto_update_eligible = mzt_json_bool(mzt_json_get(e, "auto_update_eligible"),
                                                      strcasecmp(dst->release_source, "managed") == 0);
            const mzt_json *j_hs = mzt_json_get(e, "has_settings");
            const mzt_json *j_sc = mzt_json_get(e, "settings_count");
            if (j_hs != NULL && j_hs->type == MZT_JSON_BOOL) {
                dst->has_settings_known = true;
                dst->has_settings = j_hs->u.b;
            } else if (j_sc != NULL && j_sc->type == MZT_JSON_NUMBER) {
                dst->has_settings_known = true;
                dst->has_settings = mzt_json_i64(j_sc, 0) > 0;
            } else {
                dst->has_settings_known = false;
                dst->has_settings = false;
            }

            const mzt_json *j_en = mzt_json_get(e, "enabled");
            if (j_en != NULL && j_en->type == MZT_JSON_BOOL) {
                dst->enabled = mzt_json_bool(j_en, false);
            } else {
                dst->enabled = (dst->state[0] != '\0' &&
                                strcasecmp(dst->state, "disabled") != 0 &&
                                strcasecmp(dst->state, "needs-approval") != 0 &&
                                strcasecmp(dst->state, "needs_approval") != 0 &&
                                strcasecmp(dst->state, "needs-update") != 0 &&
                                strcasecmp(dst->state, "needs_update") != 0 &&
                                strcasecmp(dst->state, "refused") != 0);
            }

            const mzt_json *j_cia = mzt_json_get(e, "can_invoke_actions");
            if (j_cia != NULL && j_cia->type == MZT_JSON_BOOL) {
                dst->has_can_invoke_actions = true;
                dst->can_invoke_actions = mzt_json_bool(j_cia, false);
            } else {
                dst->has_can_invoke_actions = false;
                dst->can_invoke_actions = dst->enabled && ext_state_can_invoke(dst->state);
            }

            dst->connected = (strcasecmp(dst->state, "ready") == 0 ||
                              strcasecmp(dst->state, "connected") == 0 ||
                              strcasecmp(dst->state, "running") == 0);

            /* Parse dynamic connections array (zero cap) */
            const mzt_json *conns = mzt_json_get(e, "connections");
            if (conns != NULL && conns->type == MZT_JSON_ARRAY) {
                size_t nc = mzt_json_len(conns);
                if ((int)nc > dst->connection_cap) {
                    int ncap = (int)nc < 8 ? 8 : (int)nc;
                    mzt_ext_conn *ncp = (mzt_ext_conn *)realloc(dst->connections, (size_t)ncap * sizeof(*ncp));
                    if (ncp != NULL) {
                        dst->connections = ncp;
                        dst->connection_cap = ncap;
                    }
                }
                for (size_t j = 0; j < nc && dst->connection_count < dst->connection_cap; ++j) {
                    const mzt_json *cj = mzt_json_at(conns, j);
                    if (cj == NULL || cj->type != MZT_JSON_OBJECT) continue;
                    mzt_ext_conn *ec = &dst->connections[dst->connection_count++];
                    memset(ec, 0, sizeof(*ec));
                    const char *cid = mzt_json_str(mzt_json_get(cj, "connection"), NULL);
                    if (cid == NULL) cid = mzt_json_str(mzt_json_get(cj, "id"), "");
                    copy_str(ec->connection, sizeof(ec->connection), cid);
                    ec->generation = mzt_json_i64(mzt_json_get(cj, "generation"), 0);
                    ec->connected = mzt_json_bool(mzt_json_get(cj, "connected"), false);
                    ec->retired = mzt_json_bool(mzt_json_get(cj, "retired"), false);
                    copy_str(ec->account_label, sizeof(ec->account_label),
                             mzt_json_str(mzt_json_get(cj, "account_label"), ""));
                    copy_str(ec->account_handle, sizeof(ec->account_handle),
                             mzt_json_str(mzt_json_get(cj, "account_handle"), ""));
                    {
                        const mzt_json *cav = mzt_json_get(cj, "account_avatar");
                        if (cav != NULL && cav->type == MZT_JSON_OBJECT) {
                            copy_str(ec->account_avatar_ref, sizeof(ec->account_avatar_ref),
                                     mzt_json_str(mzt_json_get(cav, "ref"), ""));
                            copy_str(ec->account_avatar_sha256, sizeof(ec->account_avatar_sha256),
                                     mzt_json_str(mzt_json_get(cav, "sha256"), ""));
                        }
                    }
                    const mzt_json *wk = mzt_json_get(cj, "work");
                    ec->work_active = (int)mzt_json_i64(mzt_json_get(wk, "active"), -1);
                    ec->work_pending = (int)mzt_json_i64(mzt_json_get(wk, "pending"), -1);
                    ec->work_unknown = (int)mzt_json_i64(mzt_json_get(wk, "unknown"), -1);
                    if (ec->connected) dst->connected = true;
                }
            }
            if (s->ext_active_id[0] != '\0' && strcmp(dst->id, s->ext_active_id) == 0) {
                const char *av_ref = dst->account_avatar_ref;
                const char *av_sha = dst->account_avatar_sha256;
                for (int ci = 0; ci < dst->connection_count; ++ci) {
                    if (dst->connections[ci].connected && !dst->connections[ci].retired) {
                        if (dst->connections[ci].account_avatar_ref[0] != '\0') {
                            av_ref = dst->connections[ci].account_avatar_ref;
                            av_sha = dst->connections[ci].account_avatar_sha256;
                        }
                        break;
                    }
                }
                copy_str(s->ext_active_avatar_ref, sizeof(s->ext_active_avatar_ref), av_ref);
                copy_str(s->ext_active_avatar_sha256, sizeof(s->ext_active_avatar_sha256), av_sha);
            }

            /* Parse dynamic granted capabilities array (zero cap) */
            bool granted_has_catalogue = false;
            const mzt_json *granted = mzt_json_get(e, "granted");
            if (granted != NULL && granted->type == MZT_JSON_ARRAY) {
                size_t ng = mzt_json_len(granted);
                if ((int)ng > dst->granted_cap) {
                    int ncap = (int)ng < 16 ? 16 : (int)ng;
                    char (*ngp)[64] = (char (*)[64])realloc(dst->granted, (size_t)ncap * sizeof(*ngp));
                    if (ngp != NULL) {
                        dst->granted = ngp;
                        dst->granted_cap = ncap;
                    }
                }
                for (size_t j = 0; j < ng && dst->granted_count < dst->granted_cap; ++j) {
                    const char *g = mzt_json_str(mzt_json_at(granted, j), "");
                    if (g[0] != '\0') {
                        copy_str(dst->granted[dst->granted_count++], 64U, g);
                        if (strcasecmp(g, "catalogue") == 0) granted_has_catalogue = true;
                    }
                }
            }

            /* Parse dynamic destinations array (zero cap; reads label or title, kind, searchable) */
            const mzt_json *dests = mzt_json_get(e, "destinations");
            if (dests != NULL && dests->type == MZT_JSON_ARRAY) {
                size_t nd = mzt_json_len(dests);
                if ((int)nd > dst->destination_cap) {
                    int ncap = (int)nd < 16 ? 16 : (int)nd;
                    mzt_ext_dest *ndp = (mzt_ext_dest *)realloc(dst->destinations, (size_t)ncap * sizeof(*ndp));
                    if (ndp != NULL) {
                        dst->destinations = ndp;
                        dst->destination_cap = ncap;
                    }
                }
                for (size_t j = 0; j < nd && dst->destination_count < dst->destination_cap; ++j) {
                    const mzt_json *dj = mzt_json_at(dests, j);
                    const char *did = NULL;
                    const char *dlbl = NULL;
                    const char *dkind = "";
                    bool dsearch = false;
                    if (dj != NULL && dj->type == MZT_JSON_OBJECT) {
                        did = mzt_json_str(mzt_json_get(dj, "id"), "");
                        dlbl = mzt_json_str(mzt_json_get(dj, "label"), NULL);
                        if (dlbl == NULL || dlbl[0] == '\0') {
                            dlbl = mzt_json_str(mzt_json_get(dj, "title"), did);
                        }
                        dkind = mzt_json_str(mzt_json_get(dj, "kind"), "");
                        dsearch = mzt_json_bool(mzt_json_get(dj, "searchable"), false);
                    } else if (dj != NULL && dj->type == MZT_JSON_STRING) {
                        did = mzt_json_str(dj, "");
                        dlbl = did;
                    }
                    if (did != NULL && did[0] != '\0') {
                        mzt_ext_dest *ed = &dst->destinations[dst->destination_count++];
                        memset(ed, 0, sizeof(*ed));
                        copy_str(ed->id, sizeof(ed->id), did);
                        copy_str(ed->label, sizeof(ed->label),
                                 (dlbl != NULL && dlbl[0] != '\0') ? dlbl : did);
                        copy_str(ed->kind, sizeof(ed->kind), dkind);
                        ed->searchable = dsearch;
                    }
                }
            }

            /* Parse dynamic extension manifest actions (zero cap) */
            const mzt_json *acts = mzt_json_get(e, "actions");
            if (acts != NULL && acts->type == MZT_JSON_ARRAY) {
                size_t na = mzt_json_len(acts);
                if ((int)na > dst->action_cap) {
                    int ncap = (int)na < 8 ? 8 : (int)na;
                    mzt_ext_action_def *nap = (mzt_ext_action_def *)realloc(dst->actions, (size_t)ncap * sizeof(*nap));
                    if (nap != NULL) {
                        dst->actions = nap;
                        dst->action_cap = ncap;
                    }
                }
                for (size_t j = 0; j < na && dst->action_count < dst->action_cap; ++j) {
                    const mzt_json *aj = mzt_json_at(acts, j);
                    if (aj == NULL || aj->type != MZT_JSON_OBJECT) continue;
                    mzt_ext_action_def *ad = &dst->actions[dst->action_count++];
                    memset(ad, 0, sizeof(*ad));
                    copy_str(ad->id, sizeof(ad->id), mzt_json_str(mzt_json_get(aj, "id"), ""));
                    copy_str(ad->label, sizeof(ad->label), mzt_json_str(mzt_json_get(aj, "label"), ad->id));
                    copy_str(ad->placement, sizeof(ad->placement), mzt_json_str(mzt_json_get(aj, "placement"), ""));
                    const mzt_json *jcat = mzt_json_get(aj, "catalogue");
                    ad->needs_input = strcmp(mzt_json_str(mzt_json_get(aj, "input"), ""), "text") == 0;
                    ad->has_catalogue = (jcat != NULL && jcat->type == MZT_JSON_OBJECT);
                }
            }

            const mzt_json *j_hcat = mzt_json_get(e, "has_catalogue");
            if (j_hcat != NULL && j_hcat->type == MZT_JSON_BOOL) {
                dst->has_catalogue = mzt_json_bool(j_hcat, false);
            } else if (granted_has_catalogue || dst->destination_count > 0) {
                dst->has_catalogue = true;
            } else if (granted == NULL) {
                const mzt_json *caps = mzt_json_get(e, "capabilities");
                if (caps != NULL && caps->type == MZT_JSON_ARRAY) {
                    for (size_t j = 0; j < mzt_json_len(caps); ++j) {
                        const char *cap = mzt_json_str(mzt_json_at(caps, j), "");
                        if (strstr(cap, "catalogue") != NULL || strstr(cap, "browse") != NULL ||
                            strstr(cap, "search") != NULL) {
                            dst->has_catalogue = true;
                        }
                    }
                }
            }

            if (mzt_ext_can_browse(dst)) new_browsable++;
        }
    }
    uint64_t new_ready_sig = ext_readiness_signature(s);
    bool readiness_changed = (new_browsable != prev_browsable) ||
                             (was_loaded && new_ready_sig != prev_ready_sig) ||
                             (new_browsable > 0U && !was_loaded);
    if (readiness_changed) {
        s->ext_ready_gen++;
        art_cache_reset_all_transient(s);
        if (was_loaded) {
            if (s->current_ext_id[0] != '\0' || s->current_navigation.artist.key[0] != '\0' ||
                s->current_navigation.album.key[0] != '\0') {
                s->current_navigation = (mzt_track_navigation){0};
                (void)mzt_ipc_fetch_status(c);
            }
            for (size_t i = 0; i < s->queue_count; ++i) {
                mzt_track_navigation *nav = &s->queue_items[i].navigation;
                if (!nav->local_library && !nav->source.file[0]) *nav = (mzt_track_navigation){0};
            }
            c->queue_refresh_needed = true;
        }
    }
    s->extensions_loaded = true;
}

static void parse_ext_item(const mzt_json *it, int row_index, uint64_t serial, mzt_ext_item *dst) {
    if (dst == NULL) return;
    memset(dst, 0, sizeof(*dst));
    dst->row_index = row_index;
    dst->item_serial = serial;
    dst->rating = -1;
    if (it == NULL || it->type != MZT_JSON_OBJECT) return;
    copy_str(dst->kind, sizeof(dst->kind), mzt_json_str(mzt_json_get(it, "kind"), "track"));
    const char *title = mzt_json_str(mzt_json_get(it, "title"), NULL);
    if (title == NULL || title[0] == '\0') title = mzt_json_str(mzt_json_get(it, "name"), "Untitled");
    copy_str(dst->title, sizeof(dst->title), title);
    copy_str(dst->artist, sizeof(dst->artist), mzt_json_str(mzt_json_get(it, "artist"), ""));
    if (dst->artist[0] == '\0') {
        copy_str(dst->artist, sizeof(dst->artist), mzt_json_str(mzt_json_get(it, "subtitle"), ""));
    }
    copy_str(dst->album, sizeof(dst->album), mzt_json_str(mzt_json_get(it, "album"), ""));
    const mzt_json *rel = mzt_json_get(it, "release");
    if (rel != NULL && rel->type == MZT_JSON_OBJECT) {
        const char *rt = mzt_json_str(mzt_json_get(rel, "title"), "");
        if (rt[0] == '\0') rt = mzt_json_str(mzt_json_get(rel, "name"), "");
        copy_str(dst->release_title, sizeof(dst->release_title), rt);
        if (dst->album[0] == '\0') copy_str(dst->album, sizeof(dst->album), rt);
        const mzt_json *rref = mzt_json_get(rel, "ref");
        if (rref != NULL && rref->type == MZT_JSON_OBJECT) {
            copy_str(dst->release_service, sizeof(dst->release_service), mzt_json_str(mzt_json_get(rref, "service"), ""));
            copy_str(dst->release_item, sizeof(dst->release_item), mzt_json_str(mzt_json_get(rref, "item"), ""));
            copy_str(dst->release_key, sizeof(dst->release_key), mzt_json_str(mzt_json_get(rref, "key"), ""));
        }
    }
    const mzt_json *credits = mzt_json_get(it, "credits");
    if (credits != NULL && credits->type == MZT_JSON_ARRAY) {
        size_t ncr = mzt_json_len(credits);
        for (size_t ci = 0U; ci < ncr; ++ci) {
            const mzt_json *cr = mzt_json_at(credits, ci);
            if (cr == NULL || cr->type != MZT_JSON_OBJECT) continue;
            const char *cname = mzt_json_str(mzt_json_get(cr, "name"), "");
            const char *cjoin = mzt_json_str(mzt_json_get(cr, "join"), "");
            bool has_artist = false;
            const char *asvc = "";
            const char *aitem = "";
            const char *akey = "";
            const mzt_json *ca = mzt_json_get(cr, "artist");
            if (ca != NULL && ca->type == MZT_JSON_OBJECT) {
                const char *cand_key = mzt_json_str(mzt_json_get(ca, "key"), "");
                if (cand_key[0] != '\0' && strncmp(cand_key, "name-", 5U) != 0) {
                    has_artist = true;
                    asvc = mzt_json_str(mzt_json_get(ca, "service"), "");
                    aitem = mzt_json_str(mzt_json_get(ca, "item"), "");
                    akey = cand_key;
                }
            }
            if (has_artist && dst->artist_key[0] == '\0') {
                copy_str(dst->artist_service, sizeof(dst->artist_service), asvc);
                copy_str(dst->artist_item, sizeof(dst->artist_item), aitem);
                copy_str(dst->artist_key, sizeof(dst->artist_key), akey);
                copy_str(dst->artist_name, sizeof(dst->artist_name), cname);
            }
            if ((cname[0] != '\0' || has_artist) && dst->credit_count < MZT_EXT_MAX_CREDITS) {
                mzt_ext_credit *cd = &dst->credits[dst->credit_count++];
                memset(cd, 0, sizeof(*cd));
                copy_str(cd->name, sizeof(cd->name), cname);
                copy_str(cd->join, sizeof(cd->join), cjoin);
                cd->has_artist = has_artist;
                if (has_artist) {
                    copy_str(cd->artist_service, sizeof(cd->artist_service), asvc);
                    copy_str(cd->artist_item, sizeof(cd->artist_item), aitem);
                    copy_str(cd->artist_key, sizeof(cd->artist_key), akey);
                }
            }
        }
        if (dst->artist[0] == '\0' && dst->credit_count > 0) {
            size_t pos = 0U;
            for (int ci = 0; ci < dst->credit_count && pos + 1U < sizeof(dst->artist); ++ci) {
                const char *cname = dst->credits[ci].name;
                size_t cl = strlen(cname);
                if (cl > 0U) {
                    size_t take = cl < sizeof(dst->artist) - 1U - pos ? cl : sizeof(dst->artist) - 1U - pos;
                    memcpy(dst->artist + pos, cname, take);
                    pos += take;
                }
                const char *cjoin = dst->credits[ci].join;
                size_t jl = strlen(cjoin);
                if (jl > 0U && pos + 1U < sizeof(dst->artist)) {
                    size_t take = jl < sizeof(dst->artist) - 1U - pos ? jl : sizeof(dst->artist) - 1U - pos;
                    memcpy(dst->artist + pos, cjoin, take);
                    pos += take;
                }
            }
            dst->artist[pos] = '\0';
        }
    }
    copy_str(dst->released, sizeof(dst->released), mzt_json_str(mzt_json_get(it, "released"), ""));
    copy_str(dst->section_header, sizeof(dst->section_header), mzt_json_str(mzt_json_get(it, "section_header"), ""));
    const char *occurrence = mzt_json_str(mzt_json_get(it, "occurrence_key"), "");
    if (strlen(occurrence) < sizeof(dst->occurrence_key))
        copy_str(dst->occurrence_key, sizeof(dst->occurrence_key), occurrence);
    int64_t added = mzt_json_i64(mzt_json_get(it, "added_at_ms"), 0);
    dst->added_at_ms = added > 0 ? added : 0;
    double dms = mzt_json_num(mzt_json_get(it, "duration_ms"), 0.0);
    dst->duration_sec = dms > 0.0 ? dms / 1000.0 : mzt_json_num(mzt_json_get(it, "duration"), 0.0);
    dst->track_number = (int)mzt_json_i64(mzt_json_get(it, "track_number"), 0);
    const mzt_json *jrat = mzt_json_get(it, "effective_rating");
    if (jrat == NULL) jrat = mzt_json_get(it, "rating");
    if (jrat != NULL && jrat->type == MZT_JSON_NUMBER) {
        dst->rating = (int)mzt_json_i64(jrat, -1);
    }

    bool deliverable = mzt_json_bool(mzt_json_get(it, "deliverable"), false);
    dst->deliverable = deliverable;
    const mzt_json *j_play = mzt_json_get(it, "playable");
    bool playable_flag = false;
    if (j_play != NULL && j_play->type == MZT_JSON_STRING) {
        const char *pstr = mzt_json_str(j_play, "");
        playable_flag = (strcasecmp(pstr, "playable") == 0);
    } else if (j_play != NULL && j_play->type == MZT_JSON_BOOL) {
        playable_flag = mzt_json_bool(j_play, false);
    }
    dst->playable = deliverable || playable_flag;

    const mzt_json *src = mzt_json_get(it, "source");
    if (src != NULL && src->type == MZT_JSON_OBJECT) {
        copy_str(dst->service, sizeof(dst->service), mzt_json_str(mzt_json_get(src, "service"), ""));
        copy_str(dst->item_type, sizeof(dst->item_type), mzt_json_str(mzt_json_get(src, "item"), ""));
        copy_str(dst->key, sizeof(dst->key), mzt_json_str(mzt_json_get(src, "key"), ""));
    }
    const char *dkey = mzt_json_str(mzt_json_get(it, "delivering_key"), "");
    if (dkey[0] != '\0') {
        copy_str(dst->delivering_key, sizeof(dst->delivering_key), dkey);
    } else {
        const mzt_json *lst = mzt_json_get(it, "listing");
        if (lst != NULL && lst->type == MZT_JSON_OBJECT) {
            copy_str(dst->delivering_key, sizeof(dst->delivering_key), mzt_json_str(mzt_json_get(lst, "key"), ""));
        }
        if (dst->delivering_key[0] == '\0') {
            copy_str(dst->delivering_key, sizeof(dst->delivering_key), dst->key);
        }
    }
    const mzt_json *art = mzt_json_get(it, "artwork");
    if (art != NULL && art->type == MZT_JSON_OBJECT) {
        copy_str(dst->artwork_ref, sizeof(dst->artwork_ref), mzt_json_str(mzt_json_get(art, "ref"), ""));
        copy_str(dst->artwork_sha256, sizeof(dst->artwork_sha256),
                 mzt_json_str(mzt_json_get(art, "sha256"), ""));
        copy_str(dst->artwork_handle, sizeof(dst->artwork_handle),
                 mzt_json_str(mzt_json_get(art, "handle"), ""));
    }
    copy_str(dst->recording_id, sizeof(dst->recording_id),
             mzt_json_str(mzt_json_get(it, "recording_id"), ""));
    copy_str(dst->release_id, sizeof(dst->release_id),
             mzt_json_str(mzt_json_get(it, "release_id"), ""));
}

static void collect_ext_components(mzt_ipc_state *s, const mzt_json *comps,
                                   const char *inherited_heading, int parent_section_idx,
                                   size_t row_base_offset, uint64_t msg_serial,
                                   bool append_mode, int depth) {
    if (s == NULL || comps == NULL || comps->type != MZT_JSON_ARRAY || depth > 12) return;
    char cur_heading[128];
    copy_str(cur_heading, sizeof(cur_heading), inherited_heading != NULL ? inherited_heading : "");
    int active_sec_idx = parent_section_idx;

    size_t nc = mzt_json_len(comps);
    for (size_t i = 0; i < nc; ++i) {
        const mzt_json *cp = mzt_json_at(comps, i);
        if (cp == NULL || cp->type != MZT_JSON_OBJECT) continue;

        const char *kind = mzt_json_str(mzt_json_get(cp, "kind"), "");
        const char *title = mzt_json_str(mzt_json_get(cp, "title"), "");
        const char *text = mzt_json_str(mzt_json_get(cp, "text"), "");
        const char *subtitle = mzt_json_str(mzt_json_get(cp, "subtitle"), "");
        const char *label = (title[0] != '\0') ? title : text;
        const mzt_json *rows = mzt_json_get(cp, "rows");
        const mzt_json *children = mzt_json_get(cp, "children");
        bool has_rows = (rows != NULL && rows->type == MZT_JSON_ARRAY && mzt_json_len(rows) > 0U);
        bool has_children = (children != NULL && children->type == MZT_JSON_ARRAY && mzt_json_len(children) > 0U);

        if (strcasecmp(kind, "header") == 0) {
            if (label[0] != '\0' && s->ext_in_detail && s->ext_detail_title[0] == '\0') {
                copy_str(s->ext_detail_title, sizeof(s->ext_detail_title), label);
            }
            if (subtitle[0] != '\0') {
                if (s->ext_detail_header_sub[0] == '\0') {
                    copy_str(s->ext_detail_header_sub, sizeof(s->ext_detail_header_sub), subtitle);
                }
                if (s->ext_detail_subtitle[0] == '\0') {
                    copy_str(s->ext_detail_subtitle, sizeof(s->ext_detail_subtitle), subtitle);
                }
            }
            if (has_children) {
                collect_ext_components(s, children, label[0] != '\0' ? label : cur_heading,
                                       -1, row_base_offset, msg_serial, append_mode, depth + 1);
            }
            continue;
        }

        if (strcasecmp(kind, "action") == 0) {
            const char *act_name = mzt_json_str(mzt_json_get(cp, "action"), "unavailable");
            if (label[0] != '\0' && strcasecmp(act_name, "unavailable") != 0) {
                mzt_ext_comp_action act;
                memset(&act, 0, sizeof(act));
                copy_str(act.label, sizeof(act.label), label);
                copy_str(act.action, sizeof(act.action), act_name);
                copy_str(act.target, sizeof(act.target), mzt_json_str(mzt_json_get(cp, "target"), ""));
                copy_str(act.preference, sizeof(act.preference), mzt_json_str(mzt_json_get(cp, "preference"), ""));
                act.action_index = (int)mzt_json_i64(mzt_json_get(cp, "action_index"), 0);
                int raw_row = (int)mzt_json_i64(mzt_json_get(cp, "action_row"), -1);
                if (!s->ext_in_detail && raw_row >= 0 &&
                    (size_t)raw_row >= s->ext_item_count - row_base_offset) continue;
                act.action_row = raw_row < 0 || s->ext_in_detail ? raw_row : raw_row + (int)row_base_offset;
                act.rating = (int)mzt_json_i64(mzt_json_get(cp, "rating"), -1);
                act.section_index = active_sec_idx;
                act.serial = msg_serial;
                bool repeated = false;
                if (append_mode && s->ext_in_detail) {
                    for (size_t k = 0; k < s->ext_action_count; ++k) {
                        const mzt_ext_comp_action *prior = &s->ext_actions[k];
                        if (prior->section_index == act.section_index && prior->action_row == act.action_row &&
                            prior->rating == act.rating && !strcmp(prior->label, act.label) &&
                            !strcmp(prior->action, act.action) && !strcmp(prior->target, act.target) &&
                            !strcmp(prior->preference, act.preference)) {
                            repeated = true;
                            break;
                        }
                    }
                }
                if (!repeated) (void)ext_actions_push(s, &act);
            }
            continue;
        }

        if (!has_rows && !has_children && label[0] != '\0' &&
            strcasecmp(kind, "text") == 0 && s->ext_in_detail && !s->ext_detail_has_shelves) {
            if (append_mode) continue;
            if (s->ext_detail_bio[0] == '\0') {
                copy_str(s->ext_detail_bio, sizeof(s->ext_detail_bio), label);
            } else {
                size_t cur_len = strlen(s->ext_detail_bio);
                if (cur_len + 2U < sizeof(s->ext_detail_bio)) {
                    s->ext_detail_bio[cur_len] = ' ';
                    copy_str(s->ext_detail_bio + cur_len + 1U,
                             sizeof(s->ext_detail_bio) - cur_len - 1U, label);
                }
            }
            continue;
        }

        if (!has_rows && !has_children && label[0] != '\0' &&
            (strcasecmp(kind, "heading") == 0 || strcasecmp(kind, "text") == 0 ||
             strcasecmp(kind, "section_header") == 0)) {
            copy_str(cur_heading, sizeof(cur_heading), label);
            continue;
        }

        int this_sec_idx = active_sec_idx;
        if (has_rows) {
            if (s->ext_in_detail) {
                s->ext_detail_has_shelves = true;
            }
            const char *sec_title = (label[0] != '\0') ? label
                                  : (cur_heading[0] != '\0' ? cur_heading : "Results");
            bool is_list = (strstr(kind, "list") != NULL || strstr(kind, "table") != NULL ||
                            strstr(kind, "tracks") != NULL);
            mzt_ext_section *sec = NULL;
            if (append_mode && s->ext_section_count > 0U &&
                s->ext_sections[s->ext_section_count - 1U].is_list == is_list &&
                strcmp(s->ext_sections[s->ext_section_count - 1U].title, sec_title) == 0) {
                this_sec_idx = (int)(s->ext_section_count - 1U);
                sec = &s->ext_sections[this_sec_idx];
            } else {
                sec = alloc_ext_section(s);
                if (sec != NULL) {
                    this_sec_idx = (int)(s->ext_section_count - 1U);
                    copy_str(sec->title, sizeof(sec->title), sec_title);
                    sec->is_list = is_list;
                }
            }
            if (sec != NULL) {
                const char *scur = mzt_json_str(mzt_json_get(cp, "next_cursor"), "");
                copy_str(sec->next_cursor, sizeof(sec->next_cursor),
                         strlen(scur) < sizeof(sec->next_cursor) ? scur : "");
                sec->has_more = sec->next_cursor[0] != '\0';
                size_t nr = mzt_json_len(rows);
                for (size_t j = 0; j < nr; ++j) {
                    int ridx = (int)mzt_json_i64(mzt_json_at(rows, j), -1);
                    if (ridx >= 0 && (size_t)ridx < s->ext_item_count - row_base_offset &&
                        !ext_section_push_row(sec, ridx + (int)row_base_offset)) break;
                }
                active_sec_idx = this_sec_idx;
            }
        }

        if (has_children) {
            const char *next_heading = (label[0] != '\0') ? label : cur_heading;
            collect_ext_components(s, children, next_heading, this_sec_idx,
                                   row_base_offset, msg_serial, append_mode, depth + 1);
        }
    }
}

static void parse_catalogue_page(mzt_ipc_state *s, const pending_req *pr, const mzt_json *msg, bool is_detail) {
    bool append = pr != NULL && pr->req_offset == 1;
    uint64_t msg_serial = mzt_json_u64(mzt_json_get(msg, "serial"), 0ULL);
    const mzt_json *items = mzt_json_get(msg, "items");
    if (items == NULL || items->type != MZT_JSON_ARRAY) items = mzt_json_get(msg, "tracks");
    const size_t n = items != NULL && items->type == MZT_JSON_ARRAY ? mzt_json_len(items) : 0U;
    const size_t base_offset = append ? s->ext_item_count : 0U;
    const char *next = mzt_json_str(mzt_json_get(msg, "next_cursor"), "");
    const char *error = NULL;
    int shelf = append ? pr->req_limit - 1 : -1;
    mzt_ext_section *target = shelf >= 0 && (size_t)shelf < s->ext_section_count ? &s->ext_sections[shelf] : NULL;
    const char *previous = target ? target->next_cursor : s->ext_next_cursor;
    if (append && (!msg_serial || !items || items->type != MZT_JSON_ARRAY)) {
        error = "Invalid catalogue page.";
    } else if (append && (s->ext_in_detail != is_detail || (shelf >= 0 && !target) ||
                   (next[0] && strcmp(next, previous) == 0))) {
        error = "Catalogue continuation did not advance.";
    } else if (strlen(next) >= sizeof(s->ext_next_cursor) ||
               (!next[0] && mzt_json_bool(mzt_json_get(msg, "has_more"), false))) {
        error = "Invalid catalogue continuation.";
    } else if (n > (size_t)INT_MAX - base_offset || base_offset + n > SIZE_MAX / sizeof(*s->ext_items)) {
        error = "Catalogue is too large.";
    } else if (base_offset + n > s->ext_item_cap) {
        size_t cap = base_offset + n;
        if (cap < 64U) cap = 64U;
        if (cap <= SIZE_MAX / sizeof(*s->ext_items) / 2U) cap *= 2U;
        mzt_ext_item *rows = realloc(s->ext_items, cap * sizeof(*rows));
        if (rows == NULL) error = "Insufficient memory for catalogue rows.";
        else {
            s->ext_items = rows;
            s->ext_item_cap = cap;
        }
    }

    s->ext_loading = false;
    if (error != NULL) {
        copy_str(s->ext_error, sizeof(s->ext_error), error);
        if (target) target->load_failed = true;
        else {
            s->ext_detail_load_failed = append;
            s->ext_cursor_expired = append && next[0] && !strcmp(next, previous);
        }
        return;
    }
    s->ext_error[0] = '\0';
    s->ext_route_closed_err = false;
    s->ext_in_detail = is_detail;
    if (is_detail) s->ext_detail_serial = msg_serial;
    else s->ext_page_serial = msg_serial;

    if (target) {
        copy_str(target->next_cursor, sizeof(target->next_cursor), next);
        target->has_more = next[0] != '\0';
        target->load_failed = n == 0U && target->has_more;
    } else {
        copy_str(s->ext_next_cursor, sizeof(s->ext_next_cursor), next);
        s->ext_has_more = next[0] != '\0';
        s->ext_detail_load_failed = append && n == 0U && s->ext_has_more;
    }
    int64_t total = mzt_json_i64(mzt_json_get(msg, "total_count"), 0);
    if (!target) s->ext_total_count = total > 0 && total <= INT_MAX ? (int)total : 0;
    const char *classification = mzt_json_str(mzt_json_get(msg, "collection_kind"), "unknown");
    s->ext_detail_dynamic = (append && s->ext_detail_dynamic) ||
        mzt_json_bool(mzt_json_get(msg, "detail_dynamic"), false) ||
        mzt_json_bool(mzt_json_get(msg, "is_dynamic"), false) || strcmp(classification, "generated") == 0;
    copy_str(s->ext_collection_kind, sizeof(s->ext_collection_kind),
             s->ext_detail_dynamic ? "generated" : strcmp(classification, "finite") == 0 ? "finite" : "unknown");
    if (!append || mzt_json_get(msg, "ordering") != NULL)
        copy_str(s->ext_ordering, sizeof(s->ext_ordering), mzt_json_str(mzt_json_get(msg, "ordering"), ""));

    const mzt_json *sess = mzt_json_get(msg, "session");
    mzt_extension_session page_session = {0};
    s->ext_session_route[0] = '\0';
    s->ext_observed_revision[0] = '\0';
    if (is_detail) (void)read_navigation_text(msg, "observed_revision", s->ext_observed_revision,
                                               sizeof(s->ext_observed_revision));
    if (pr && msg_serial && parse_navigation_session(sess, &page_session) &&
        read_navigation_text(msg, "route_id", s->ext_session_route, sizeof(s->ext_session_route))) {
        s->ext_page_session = page_session;
    }
    if (sess != NULL && sess->type == MZT_JSON_OBJECT) {
        const char *cid = mzt_json_str(mzt_json_get(sess, "connection_id"), "");
        if (cid[0] != '\0') copy_str(s->ext_connection_id, sizeof(s->ext_connection_id), cid);
    }

    if (!append) {
        s->ext_detail_subtitle[0] = '\0';
        s->ext_detail_header_sub[0] = '\0';
        s->ext_detail_bio[0] = '\0';
        s->ext_detail_has_shelves = false;
        s->ext_action_count = 0U;
        if (!is_detail) {
            s->ext_has_detail_root = false;
            memset(&s->ext_detail_root, 0, sizeof(s->ext_detail_root));
            s->ext_detail_title[0] = '\0';
        }
    }

    if (is_detail && !append) {
        const char *dtitle = NULL;
        const mzt_json *ditem = mzt_json_get(msg, "item");
        if (ditem != NULL && ditem->type == MZT_JSON_OBJECT) {
            parse_ext_item(ditem, -1, msg_serial, &s->ext_detail_root);
            s->ext_has_detail_root = true;
            dtitle = s->ext_detail_root.title;
            if (s->ext_detail_root.artist[0] != '\0' && s->ext_detail_root.released[0] != '\0') {
                snprintf(s->ext_detail_subtitle, sizeof(s->ext_detail_subtitle), "%s · %s",
                         s->ext_detail_root.artist, s->ext_detail_root.released);
            } else if (s->ext_detail_root.artist[0] != '\0') {
                copy_str(s->ext_detail_subtitle, sizeof(s->ext_detail_subtitle), s->ext_detail_root.artist);
            } else if (s->ext_detail_root.released[0] != '\0') {
                copy_str(s->ext_detail_subtitle, sizeof(s->ext_detail_subtitle), s->ext_detail_root.released);
            }
        }
        if (dtitle == NULL || dtitle[0] == '\0') {
            dtitle = mzt_json_str(mzt_json_get(msg, "title"), "Details");
        }
        copy_str(s->ext_detail_title, sizeof(s->ext_detail_title), dtitle);
    }

    if (append) {
        for (size_t k = 0U; k < base_offset; ++k) {
            s->ext_items[k].item_serial = msg_serial;
        }
        if (s->ext_has_detail_root) s->ext_detail_root.item_serial = msg_serial;
        for (size_t k = 0U; k < s->ext_action_count; ++k) {
            s->ext_actions[k].serial = msg_serial;
        }
    }
    s->ext_item_count = base_offset + n;
    for (size_t i = 0; i < n; ++i) {
        parse_ext_item(mzt_json_at(items, i), (int)(base_offset + i), msg_serial, &s->ext_items[base_offset + i]);
    }

    size_t sec_rows_before = 0U;
    if (!append) {
        clear_ext_sections(s);
    } else {
        for (size_t si = 0U; si < s->ext_section_count; ++si) {
            if (s->ext_sections[si].row_count > 0) sec_rows_before += (size_t)s->ext_sections[si].row_count;
        }
    }
    const mzt_json *pres = mzt_json_get(msg, "presentation");
    if (!append) s->ext_presentation_fallback =
        strcmp(mzt_json_str(mzt_json_get(pres, "mode"), ""), "fallback") == 0;
    if (!target && pres != NULL && pres->type == MZT_JSON_OBJECT) {
        const mzt_json *comps = mzt_json_get(pres, "components");
        if (comps != NULL && comps->type == MZT_JSON_ARRAY) {
            collect_ext_components(s, comps, is_detail ? s->ext_detail_title : "",
                                   -1, base_offset, msg_serial, append, 0);
        }
    }
    size_t sec_rows_after = 0U;
    for (size_t si = 0U; si < s->ext_section_count; ++si) {
        if (s->ext_sections[si].row_count > 0) sec_rows_after += (size_t)s->ext_sections[si].row_count;
    }
    if (sec_rows_after == sec_rows_before && n > 0U) {
        mzt_ext_section *sec = NULL;
        if (append && s->ext_section_count > 0U) {
            sec = target ? target : &s->ext_sections[s->ext_section_count - 1U];
        } else {
            sec = alloc_ext_section(s);
            if (sec != NULL) {
                copy_str(sec->title, sizeof(sec->title), is_detail ? s->ext_detail_title : "Items");
                sec->is_list = is_detail;
            }
        }
        if (sec != NULL) {
            for (size_t i = 0; i < n; ++i) {
                if (!ext_section_push_row(sec, (int)(base_offset + i))) break;
            }
        }
    }
    ++s->ext_items_rev;
}

static bool ext_catalogue_open_internal(mzt_ipc *c, const char *extension_id,
                                        const char *destination, bool auto_reopen);

static bool is_catalogue_route_fatal_code(const char *code) {
    return strcmp(code, "capability_denied") == 0 ||
           strcmp(code, "capability-denied") == 0 ||
           strcmp(code, "extension_unavailable") == 0 ||
           strcmp(code, "extension-unavailable") == 0 ||
           strcmp(code, "route_invalidated") == 0 ||
           strcmp(code, "route-invalidated") == 0 ||
           strcmp(code, "stale_connection") == 0 ||
           strcmp(code, "stale-connection") == 0 ||
           strcmp(code, "not_found") == 0 ||
           strcmp(code, "not-found") == 0;
}

static bool is_catalogue_route_recoverable(const char *code, bool route_closed) {
    if (strcmp(code, "capability_denied") == 0 ||
        strcmp(code, "capability-denied") == 0 ||
        strcmp(code, "auth_expired") == 0 ||
        strcmp(code, "needs_sign_in") == 0) {
        return false;
    }
    return route_closed ||
           strcmp(code, "route_invalidated") == 0 ||
           strcmp(code, "route-invalidated") == 0 ||
           strcmp(code, "stale_connection") == 0 ||
           strcmp(code, "stale-connection") == 0 ||
           strcmp(code, "not_found") == 0 ||
           strcmp(code, "not-found") == 0;
}

static bool ext_catalogue_try_reopen(mzt_ipc *c) {
    mzt_ipc_state *s = &c->st;
    if (s->conn != MZT_CONN_CONNECTED || s->ext_active_id[0] == '\0' || s->ext_route_reopen_attempts >= 1) {
        return false;
    }
    char ext_id[sizeof(s->ext_active_id)];
    char dest[sizeof(s->ext_destination)];
    char query[sizeof(s->ext_search_active_query)];
    mzt_entity_link detail = c->catalogue.detail;
    copy_str(ext_id, sizeof(ext_id), s->ext_active_id);
    copy_str(dest, sizeof(dest), s->ext_destination[0] != '\0' ? s->ext_destination : "home");
    copy_str(query, sizeof(query), s->ext_search_active_query);

    bool preserve_view = !s->ext_cached && (s->ext_item_count > 0U || s->ext_has_detail_root);
    s->ext_route_open = false;
    s->ext_route_id[0] = '\0';
    s->ext_route_closed_err = false;
    s->ext_route_reopen_attempts++;
    c->ext_reopen_replay = true;
    c->ext_reopen_preserve_view = preserve_view;
    c->ext_reopen_detail = detail;
    copy_str(c->ext_reopen_query, sizeof(c->ext_reopen_query), query);
    if (!ext_catalogue_open_internal(c, ext_id, dest, true)) {
        c->ext_reopen_replay = false;
        c->ext_reopen_preserve_view = false;
        return false;
    }
    (void)mzt_ipc_ext_accounts_list(c, ext_id);
    return true;
}

static void apply_ext_catalogue_page(mzt_ipc *c, const pending_req *pr, const mzt_json *msg, bool is_detail) {
    mzt_catalogue_cache *cache = &c->catalogue;
    if (!mzt_catalogue_accept(cache, &c->st, msg, pr && pr->req_offset == 1)) return;
    parse_catalogue_page(cache->staged ? cache->staged : &c->st, pr, msg, is_detail);
    mzt_catalogue_publish(cache, &c->st);
    if (!c->st.ext_error[0] && !c->st.ext_detail_load_failed) {
        c->st.ext_route_reopen_attempts = 0;
    }
}

static void apply_ext_accounts_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    s->ext_account_count = 0U;
    const char *eid = mzt_json_str(mzt_json_get(msg, "extension_id"), "");
    copy_str(s->ext_accounts_ext_id, sizeof(s->ext_accounts_ext_id), eid);
    char active_ref[256] = "";
    char active_sha[96] = "";
    const mzt_json *top_av = mzt_json_get(msg, "active_avatar");
    if (top_av != NULL && top_av->type == MZT_JSON_OBJECT) {
        copy_str(active_ref, sizeof(active_ref), mzt_json_str(mzt_json_get(top_av, "ref"), ""));
        copy_str(active_sha, sizeof(active_sha), mzt_json_str(mzt_json_get(top_av, "sha256"), ""));
    }
    const mzt_json *accs = mzt_json_get(msg, "accounts");
    if (accs != NULL && accs->type == MZT_JSON_ARRAY) {
        size_t n = mzt_json_len(accs);
        if (n > s->ext_account_cap) {
            size_t ncap = n < 16U ? 16U : n;
            mzt_ext_account *na = (mzt_ext_account *)realloc(s->ext_accounts, ncap * sizeof(*na));
            if (na != NULL) {
                s->ext_accounts = na;
                s->ext_account_cap = ncap;
            }
        }
        for (size_t i = 0; i < n && s->ext_account_count < s->ext_account_cap; ++i) {
            const mzt_json *a = mzt_json_at(accs, i);
            mzt_ext_account *dst = &s->ext_accounts[s->ext_account_count++];
            memset(dst, 0, sizeof(*dst));
            copy_str(dst->id, sizeof(dst->id), mzt_json_str(mzt_json_get(a, "id"), ""));
            copy_str(dst->label, sizeof(dst->label), mzt_json_str(mzt_json_get(a, "label"), ""));
            copy_str(dst->handle, sizeof(dst->handle), mzt_json_str(mzt_json_get(a, "handle"), ""));
            dst->active = mzt_json_bool(mzt_json_get(a, "active"), false);
            dst->is_brand = mzt_json_bool(mzt_json_get(a, "is_brand"), false);
            const mzt_json *av = mzt_json_get(a, "avatar");
            if (av != NULL && av->type == MZT_JSON_OBJECT) {
                copy_str(dst->avatar_ref, sizeof(dst->avatar_ref), mzt_json_str(mzt_json_get(av, "ref"), ""));
                copy_str(dst->avatar_sha256, sizeof(dst->avatar_sha256), mzt_json_str(mzt_json_get(av, "sha256"), ""));
            }
            if (dst->active && active_ref[0] == '\0' && dst->avatar_ref[0] != '\0') {
                copy_str(active_ref, sizeof(active_ref), dst->avatar_ref);
                copy_str(active_sha, sizeof(active_sha), dst->avatar_sha256);
            }
        }
    }
    if (eid[0] == '\0' || s->ext_active_id[0] == '\0' || strcmp(eid, s->ext_active_id) == 0) {
        copy_str(s->ext_active_avatar_ref, sizeof(s->ext_active_avatar_ref), active_ref);
        copy_str(s->ext_active_avatar_sha256, sizeof(s->ext_active_avatar_sha256), active_sha);
    }
    if (eid[0] != '\0') {
        for (size_t ei = 0U; ei < s->extension_count; ++ei) {
            if (strcmp(s->extensions[ei].id, eid) == 0) {
                copy_str(s->extensions[ei].account_avatar_ref, sizeof(s->extensions[ei].account_avatar_ref), active_ref);
                copy_str(s->extensions[ei].account_avatar_sha256, sizeof(s->extensions[ei].account_avatar_sha256), active_sha);
                for (int ci = 0; ci < s->extensions[ei].connection_count; ++ci) {
                    if (s->extensions[ei].connections[ci].connected && !s->extensions[ei].connections[ci].retired) {
                        copy_str(s->extensions[ei].connections[ci].account_avatar_ref,
                                 sizeof(s->extensions[ei].connections[ci].account_avatar_ref), active_ref);
                        copy_str(s->extensions[ei].connections[ci].account_avatar_sha256,
                                 sizeof(s->extensions[ei].connections[ci].account_avatar_sha256), active_sha);
                    }
                }
                break;
            }
        }
    }
    ++s->ext_accounts_rev;
}

static void apply_diag_reply(mzt_ipc *c, const mzt_json *msg) {
    mzt_ipc_state *s = &c->st;
    if (mzt_json_get(msg, "effect_watermark") != NULL) {
        s->effect_watermark = mzt_json_u64(mzt_json_get(msg, "effect_watermark"), s->effect_watermark);
    }
    if (mzt_json_get(msg, "queue_revision") != NULL) {
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision);
    }
    apply_incarnation(c, msg);
    const char *gen = mzt_json_str(mzt_json_get(msg, "generation"), NULL);
    if (gen == NULL || gen[0] == '\0') gen = mzt_json_str(mzt_json_get(msg, "store_generation"), NULL);
    if (gen != NULL && gen[0] != '\0') ipc_set_store_generation(c, gen);

    apply_status_obj(c, mzt_json_get(msg, "status"));

    const mzt_json *ipc = mzt_json_get(msg, "ipc");
    if (ipc != NULL && ipc->type == MZT_JSON_OBJECT) {
        s->diag_connected_clients = (int)mzt_json_i64(mzt_json_get(ipc, "connected_clients"), 0);
        s->diag_subscribed_clients = (int)mzt_json_i64(mzt_json_get(ipc, "subscribed_clients"), 0);
        s->diag_slow_clients = (int)mzt_json_i64(mzt_json_get(ipc, "slow_clients"), 0);
        s->diag_dropped_deltas = mzt_json_u64(mzt_json_get(ipc, "total_dropped_deltas"), 0);
        s->diag_rebase_transitions = mzt_json_u64(mzt_json_get(ipc, "total_rebase_transitions"), 0);

        const mzt_json *clients = mzt_json_get(ipc, "clients");
        size_t n = mzt_json_len(clients);
        if (n > s->diag_client_cap) {
            size_t ncap = n < 32U ? 32U : n;
            mzt_diag_client *nc = (mzt_diag_client *)realloc(s->diag_clients, ncap * sizeof(*nc));
            if (nc != NULL) {
                s->diag_clients = nc;
                s->diag_client_cap = ncap;
            }
        }
        size_t lim = n < s->diag_client_cap ? n : s->diag_client_cap;
        s->diag_client_count = lim;
        for (size_t i = 0; i < lim; ++i) {
            const mzt_json *ci = mzt_json_at(clients, i);
            mzt_diag_client *dst = &s->diag_clients[i];
            memset(dst, 0, sizeof(*dst));
            copy_str(dst->client_id, sizeof(dst->client_id), mzt_json_str(mzt_json_get(ci, "client_id"), "?"));
            copy_str(dst->actor_id, sizeof(dst->actor_id), mzt_json_str(mzt_json_get(ci, "actor_id"), ""));
            copy_str(dst->tier, sizeof(dst->tier), mzt_json_str(mzt_json_get(ci, "tier"), "semantic"));
            dst->subscribed = mzt_json_bool(mzt_json_get(ci, "subscribed"), false);
            dst->rebase_required = mzt_json_bool(mzt_json_get(ci, "rebase_required"), false);
            dst->ack_revision = mzt_json_u64(mzt_json_get(ci, "acknowledged_revision"), 0);
            dst->outbound_bytes = mzt_json_u64(mzt_json_get(ci, "outbound_queued_bytes"), 0);
            dst->peak_outbound_bytes = mzt_json_u64(mzt_json_get(ci, "peak_outbound_bytes"), 0);
            dst->dropped_deltas = mzt_json_u64(mzt_json_get(ci, "dropped_deltas"), 0);
        }
    }

    const mzt_json *dedup = mzt_json_get(msg, "dedup_cache");
    if (dedup != NULL && dedup->type == MZT_JSON_OBJECT) {
        s->diag_dedup_entries = mzt_json_u64(mzt_json_get(dedup, "total_entries"), 0);
        s->diag_dedup_bytes = mzt_json_u64(mzt_json_get(dedup, "total_bytes"), 0);
    }
}

static bool queue_jump(mzt_ipc *c, const char *occurrence_id, int fallback_index, req_kind kind);

static int compare_occurrence_ids(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* Preserve the first returned occurrence even when several selected rows share a path. */
static const char *first_appended_occurrence(const mzt_json *msg, size_t count) {
    const mzt_json *ids = mzt_json_get(msg, "occurrence_ids");
    if (!ids || ids->type != MZT_JSON_ARRAY || mzt_json_len(ids) != count ||
        mzt_json_num(mzt_json_get(msg, "added"), -1) != (double)count) return NULL;
    const char **sorted = calloc(count, sizeof(*sorted));
    if (!sorted) return NULL;
    const char *first = NULL;
    for (size_t i = 0; i < count; ++i) {
        const mzt_json *id = mzt_json_at(ids, i);
        sorted[i] = mzt_json_str(id, NULL);
        if (!sorted[i] || !sorted[i][0] || strlen(sorted[i]) != mzt_json_len(id)) goto done;
    }
    qsort(sorted, count, sizeof(*sorted), compare_occurrence_ids);
    for (size_t i = 1; i < count; ++i) {
        if (!strcmp(sorted[i - 1], sorted[i])) goto done;
    }
    first = mzt_json_str(mzt_json_at(ids, 0), NULL);
done:
    free(sorted);
    return first;
}

static void close_unused_track_route(mzt_ipc *c, const char *rid) {
    char quoted[768], command[864];
    if (!rid[0] || !strcmp(rid, c->st.ext_route_id) || !mzt_json_quote(rid, quoted, sizeof(quoted))) return;
    snprintf(command, sizeof(command),
             "{\"command\":\"extension-catalogue-close\",\"args\":{\"route_id\":%s}}", quoted);
    (void)send_json_line(c, command, REQ_ACK, 0, 0);
}

/* Changes published while the desktop could not hear them are never sent again.
 * Every page that follows pushed changes has to read its content once more. */
static void refetch_followed_pages(mzt_ipc *c) {
    mzt_ipc_state *s = &c->st;
    s->library_push_rev++;
    s->extensions_push_rev++;
    s->radio_push_rev++;
    s->analysis_push_rev++;
    s->semantic_model_rev++;
    s->mpd_import_rev++;
    files_cache_mark_stale(c);
}

static bool handle_message(mzt_ipc *c, const mzt_json *msg, const char *raw_line, size_t raw_len) {
    if (msg == NULL || msg->type != MZT_JSON_OBJECT) return false;
    mzt_ipc_state *s = &c->st;

    const mzt_json *j_ok = mzt_json_get(msg, "ok");
    if (j_ok == NULL) {
        /* Pushed async event */
        s->events_received++;
        const char *type = mzt_json_str(mzt_json_get(msg, "type"), "");
        const char *domain = mzt_json_str(mzt_json_get(msg, "domain"), "");

        if (strcmp(type, "prompt-opened") == 0) {
            apply_dsd_prompt(s, mzt_json_get(msg, "prompt"));
        } else if (strcmp(type, "prompt-closed") == 0 &&
                   mzt_json_u64(mzt_json_get(msg, "request_id"), 0ULL) == s->dsd_prompt_id) {
            s->dsd_prompt_id = 0ULL;
            s->dsd_deadline_ms = 0;
        }

        if (strcmp(type, "delta") == 0) {
            uint64_t wm = mzt_json_u64(mzt_json_get(msg, "effect_watermark"),
                                       mzt_json_u64(mzt_json_get(msg, "revision"), s->effect_watermark));
            if (wm > s->effect_watermark) s->effect_watermark = wm;
            uint64_t prev_qr = s->queue_revision;
            const mzt_json *j_top_qr = mzt_json_get(msg, "queue_revision");
            if (mzt_json_get(msg, "queue_size") != NULL) {
                s->queue_total = (int)mzt_json_i64(mzt_json_get(msg, "queue_size"), s->queue_total);
            }
            bool was_scan_running = s->scan_running;
            /* Apply status & envelope together so track/index/occurrence changes are detected cleanly. */
            apply_status_obj_ex(c, mzt_json_get(msg, "status"), msg);
            if (j_top_qr != NULL) {
                s->queue_revision = mzt_json_u64(j_top_qr, s->queue_revision);
            }
            if (strcmp(domain, "playback") == 0) apply_stall(s, msg);
            parse_dynamic_queue_fields(s, msg);
            parse_active_jobs_fields(s, msg);
            bool scan_just_finished = was_scan_running && !s->scan_running;
            if (s->queue_revision != prev_qr || strcmp(domain, "queue") == 0 ||
                strcmp(domain, "queue_tracks") == 0) {
                c->queue_refresh_needed = true;
                const mzt_json *qck = mzt_json_get(msg, "changed_keys");
                const mzt_json *qpc = mzt_json_get(msg, "queue_play_config");
                if (qpc != NULL || json_array_has_str(qck, "queue_play_config")) {
                    apply_queue_play_config(s, qpc != NULL ? qpc : msg);
                }
                if (strcmp(domain, "queue_tracks") == 0 ||
                    json_array_has_str(qck, "queue_tracks") ||
                    json_array_has_str(qck, "tracks") ||
                    json_array_has_str(qck, "metadata") ||
                    mzt_json_get(msg, "tracks") != NULL) {
                    art_cache_reset_all_transient(s);
                }
            }
            bool did_full_art_recheck = false;
            if (strcmp(domain, "library") == 0) {
                const mzt_json *ck = mzt_json_get(msg, "changed_keys");
                bool has_ck = (ck != NULL && ck->type == MZT_JSON_ARRAY && mzt_json_len(ck) > 0U);
                const char *lib_ev = mzt_json_str(mzt_json_get(msg, "event"), "");
                bool is_progress_only_ev =
                    strcmp(lib_ev, "scan_progress") == 0 ||
                    strcmp(lib_ev, "scan_busy") == 0 ||
                    strcmp(lib_ev, "active_jobs") == 0 ||
                    strcmp(lib_ev, "analysis") == 0 ||
                    strcmp(lib_ev, "backfill") == 0;
                bool ck_has_library = json_array_has_str(ck, "library");
                if (ck_has_library || (!has_ck && !is_progress_only_ev)) {
                    s->library_push_rev++;
                    files_cache_mark_stale(c);
                }
                if (json_array_has_str(ck, "analysis")) s->analysis_push_rev++;
                if (json_array_has_str(ck, "semantic_model")) s->semantic_model_rev++;
                if (json_array_has_str(ck, "mpd_import")) s->mpd_import_rev++;
                if (json_array_has_str(ck, "scan_config")) apply_scan_config(s, mzt_json_get(msg, "scan_config"));
                const mzt_json *copies = mzt_json_get(msg, "recovery_status");
                if (copies != NULL) apply_recovery_event(c, copies);

                if (ck_has_library) {
                    if (s->scan_running) {
                        for (size_t i = 0U; i < s->art_cache_cap; ++i) {
                            mzt_art_entry *e = &s->art_cache[i];
                            if (e->occupied && e->local_source &&
                                e->status != MZT_ART_READY && e->status != MZT_ART_PENDING) {
                                e->needs_recheck = true;
                                e->damage_checked = false;
                            }
                        }
                        if (s->current_path[0] == '/' && s->current_artwork_path[0] == '\0') {
                            s->current_artwork_needs_recheck = true;
                        }
                    } else {
                        for (size_t i = 0U; i < s->art_cache_cap; ++i) {
                            mzt_art_entry *e = &s->art_cache[i];
                            if (e->occupied && e->local_source) {
                                e->needs_recheck = true;
                                e->damage_checked = false;
                            }
                        }
                        if (s->current_path[0] == '/') s->current_artwork_needs_recheck = true;
                        did_full_art_recheck = true;
                    }
                }
                if (json_array_has_str(ck, "rating") || json_array_has_str(ck, "ratings")) {
                    files_cache_mark_stale(c);
                    const char *rpath = mzt_json_str(mzt_json_get(msg, "path"), NULL);
                    if (rpath != NULL && rpath[0] != '\0' && mzt_json_get(msg, "effective_rating") != NULL) {
                        int rval = parse_optional_rating(msg, "effective_rating");
                        const char *rconn = mzt_json_str(mzt_json_get(msg, "extension_connection_id"), NULL);
                        apply_track_rating_everywhere(s, rpath, NULL, NULL, rconn, rval);
                        files_cache_rate(c, rpath, rconn, rval);
                    }
                }
            }
            if (scan_just_finished && !did_full_art_recheck) {
                for (size_t i = 0U; i < s->art_cache_cap; ++i) {
                    mzt_art_entry *e = &s->art_cache[i];
                    if (e->occupied && e->local_source) {
                        e->needs_recheck = true;
                        e->damage_checked = false;
                    }
                }
                if (s->current_path[0] == '/') s->current_artwork_needs_recheck = true;
            }
            if (strcmp(domain, "library") == 0) {
                /* handled above */
            } else if (strcmp(domain, "search") == 0) {
                if (json_array_has_str(mzt_json_get(msg, "changed_keys"), "ranking")) s->search_ranking_rev++;
                const char *ist = mzt_json_str(mzt_json_get(msg, "index_state"), NULL);
                if (ist != NULL) {
                    copy_str(s->search_index_state, sizeof(s->search_index_state), ist);
                    copy_str(s->search_index_error, sizeof(s->search_index_error),
                             mzt_json_str(mzt_json_get(msg, "last_error"), ""));
                }
                if (mzt_json_get(msg, "indexed_tracks") != NULL) {
                    s->search_indexed_tracks = (int)mzt_json_i64(mzt_json_get(msg, "indexed_tracks"),
                                                                 s->search_indexed_tracks);
                }
            } else if (strcmp(domain, "artwork") == 0) {
                const char *ev = mzt_json_str(mzt_json_get(msg, "event"), "");
                const char *ck = mzt_json_str(mzt_json_get(msg, "cache_key"), NULL);
                const char *ap = mzt_json_str(mzt_json_get(msg, "path"), "");
                bool invalidated = mzt_json_bool(mzt_json_get(msg, "invalidated"), false);
                if (strcmp(ev, "artwork_updated") == 0 || ck != NULL || invalidated || ap[0] != '\0') {
                    if (ck == NULL) ck = mzt_json_str(mzt_json_get(msg, "key"), NULL);
                    if (ck == NULL) ck = mzt_json_str(mzt_json_get(msg, "artwork_key"), NULL);
                    (void)mzt_ipc_artwork_handle_update(c, ck, ap, invalidated);
                } else {
                    s->artwork_push_rev++;
                    const char *ak = mzt_json_str(mzt_json_get(msg, "artwork_key"), NULL);
                    if (ak != NULL) {
                        copy_str(s->current_artwork_key, sizeof(s->current_artwork_key), ak);
                        s->current_artwork_needs_recheck = true;
                    }
                }
            } else if (strcmp(domain, "playlists") == 0) {
                s->playlists_push_rev++;
                if (s->loaded_playlist_id > 0 || s->loaded_playlist_core_id[0] != '\0') {
                    s->playlist_tracks_stale = true;
                    s->playlist_basis[0] = '\0';
                }
            } else if (strcmp(domain, "scrobble") == 0) {
                s->scrobble_push_rev++;
                if (s->scrobblers_read == MZT_READ_LOADING) schedule_scrobblers_refresh(c);
                ++c->scrobblers_authority;
                const mzt_json *offline = mzt_json_get(msg, "offline");
                if (offline && offline->type == MZT_JSON_BOOL)
                    apply_scrobbler_switch(s, "", mzt_json_bool(offline, false));
                const mzt_json *enabled = mzt_json_get(msg, "enabled");
                const char *id = mzt_json_str(mzt_json_get(msg, "id"), "");
                if (enabled && enabled->type == MZT_JSON_BOOL && id[0] &&
                    strlen(id) == mzt_json_len(mzt_json_get(msg, "id")))
                    apply_scrobbler_switch(s, id, mzt_json_bool(enabled, false));
                int ev_pct = 0;
                int ev_secs = 0;
                if (json_parse_strict_threshold_int(mzt_json_get(msg, "scrobble_percent"), 1, 100, &ev_pct) &&
                    json_parse_strict_threshold_int(mzt_json_get(msg, "scrobble_min_secs"), 1, 3600, &ev_secs)) {
                    apply_scrobble_threshold(s, ev_pct, ev_secs);
                    ++s->scrobblers_revision;
                }
            } else if (strcmp(domain, "extensions") == 0) {
                const char *extension = mzt_json_str(mzt_json_get(msg, "extension_id"), "");
                const char *account = mzt_json_str(mzt_json_get(msg, "connection_id"), "");
                const char *route_id = mzt_json_str(mzt_json_get(msg, "route_id"), "");
                const mzt_json *fields = mzt_json_get(msg, "fields");
                bool has_fields = (fields != NULL && fields->type == MZT_JSON_ARRAY);
                bool f_extensions = false, f_signin = false, f_vault = false;
                bool f_service_routing = false, f_catalogue = false, f_route_closed = false;
                if (has_fields) {
                    size_t nf = mzt_json_len(fields);
                    for (size_t fi = 0U; fi < nf; ++fi) {
                        const char *f = mzt_json_str(mzt_json_at(fields, fi), "");
                        if (strcmp(f, "extensions") == 0) f_extensions = true;
                        else if (strcmp(f, "signin") == 0) f_signin = true;
                        else if (strcmp(f, "vault") == 0) f_vault = true;
                        else if (strcmp(f, "service_routing") == 0) f_service_routing = true;
                        else if (strcmp(f, "catalogue") == 0) f_catalogue = true;
                        else if (strcmp(f, "catalogue_route_closed") == 0) f_route_closed = true;
                    }
                }
                if (f_route_closed) {
                    bool route_match = s->ext_route_open &&
                        ((route_id[0] != '\0' && strcmp(route_id, s->ext_route_id) == 0) ||
                         (route_id[0] == '\0' && (!extension[0] || strcmp(extension, s->ext_active_id) == 0)));
                    if (route_match) {
                        s->ext_route_open = false;
                        s->ext_route_id[0] = '\0';
                        mzt_catalogue_discard(&c->catalogue);
                        s->ext_quiet_refresh = false;
                        c->catalogue.dirty = true;
                    }
                }
                bool ext_acc_match = (!extension[0] || !strcmp(extension, s->ext_active_id)) &&
                                     (!account[0] || !strcmp(account, s->ext_connection_id));
                if ((!has_fields || f_signin || f_catalogue) && ext_acc_match) {
                    c->catalogue.dirty = true;
                }
                bool only_route_closed = has_fields && f_route_closed &&
                    !f_extensions && !f_signin && !f_vault && !f_service_routing && !f_catalogue;
                if (!only_route_closed) {
                    s->extensions_push_rev++;
                }
                if (!has_fields || f_signin || f_service_routing) {
                    s->ext_ready_gen++;
                    (void)art_cache_reset_all_transient(s);
                    if (s->current_ext_id[0] != '\0' || s->current_navigation.artist.key[0] != '\0' ||
                        s->current_navigation.album.key[0] != '\0') {
                        s->current_navigation = (mzt_track_navigation){0};
                        (void)mzt_ipc_fetch_status(c);
                    }
                    for (size_t i = 0; i < s->queue_count; ++i) {
                        mzt_track_navigation *nav = &s->queue_items[i].navigation;
                        if (!nav->local_library && !nav->source.file[0]) *nav = (mzt_track_navigation){0};
                    }
                    c->queue_refresh_needed = true;
                } else if (f_extensions) {
                    if (art_cache_reset_all_transient(s)) {
                        s->ext_ready_gen++;
                    }
                }
                if ((!has_fields || f_signin || f_extensions) &&
                    s->ext_signin.active && s->ext_signin.extension_id[0] != '\0') {
                    (void)mzt_ipc_ext_signin_view(c, s->ext_signin.extension_id, s->ext_signin.owner);
                }
            } else if (strcmp(domain, "radio") == 0) {
                s->radio_push_rev++;
                if (mzt_json_get(msg, "active") != NULL) {
                    s->radio_active = mzt_json_bool(mzt_json_get(msg, "active"), s->radio_active);
                }
                if (mzt_json_get(msg, "loading") != NULL) {
                    s->radio_loading = mzt_json_bool(mzt_json_get(msg, "loading"), s->radio_loading);
                }
            } else if (strcmp(domain, "telemetry") == 0) {
                telemetry_apply_wire(c, msg, false);
            }

            const char *ev_name = mzt_json_str(mzt_json_get(msg, "event"), "");
            if (strcmp(domain, "notices") == 0 ||
                (strcmp(domain, "playback") == 0 &&
                 (strcmp(ev_name, "notice") == 0 || strcmp(ev_name, "playback_error") == 0))) {
                uint64_t nid = mzt_json_u64(mzt_json_get(msg, "notice_id"), 0ULL);
                bool duplicate = (nid != 0ULL && nid <= s->last_runtime_notice_id);
                if (nid > s->last_runtime_notice_id) {
                    s->last_runtime_notice_id = nid;
                }
                if (!duplicate) {
                    const char *nmsg = mzt_json_str(mzt_json_get(msg, "message"), "");
                    const char *nsev = mzt_json_str(mzt_json_get(msg, "severity"), "info");
                    const char *ncode = mzt_json_str(mzt_json_get(msg, "code"), "");
                    const char *pstate = mzt_json_str(mzt_json_get(msg, "state"), "");
                    int ntimeout = (int)mzt_json_i64(mzt_json_get(msg, "timeout_ms"), 0);
                    bool is_err = (strcasecmp(nsev, "error") == 0 ||
                                   strcmp(ev_name, "playback_error") == 0 ||
                                   strcasecmp(pstate, "refused") == 0 ||
                                   strcasecmp(pstate, "failed") == 0 ||
                                   strcasecmp(pstate, "stalled") == 0);
                    bool is_warn = (!is_err && strcasecmp(nsev, "warning") == 0);
                    const char *nsrc = (strcmp(ev_name, "playback_error") == 0) ? "playback" : domain;
                    if (nmsg[0] != '\0') {
                        mzt_ipc_push_notice(c, nsrc, nmsg, ncode, is_err, is_warn, ntimeout);
                    }
                }
            }

            if (c->verbose) {
                ipc_vlog(c, "delta domain=%s wm=%llu qrev=%llu",
                         domain, (unsigned long long)s->effect_watermark, (unsigned long long)s->queue_revision);
            }
            snprintf(s->last_event, sizeof(s->last_event), "delta:%s wm=%llu qrev=%llu",
                     domain, (unsigned long long)s->effect_watermark, (unsigned long long)s->queue_revision);
            send_ack_if_needed(c, s->effect_watermark);
            s->state_version++;
            return true;
        }
        if (strcmp(type, "artwork-sources-changed") == 0)
            return apply_local_artwork_changes(s, mzt_json_get(msg, "keys"));
        if (strcmp(type, "artwork-ready") == 0) {
            const mzt_json *items = mzt_json_get(msg, "items");
            if (items == NULL || items->type != MZT_JSON_ARRAY) {
                items = mzt_json_get(msg, "results");
            }
            unsigned n_items = 0U, n_ready = 0U, n_pending = 0U, n_miss = 0U;
            if ((c->verbose || s->debug_telemetry_enabled) &&
                items != NULL && items->type == MZT_JSON_ARRAY) {
                size_t cnt = mzt_json_len(items);
                n_items = (unsigned)cnt;
                for (size_t i = 0U; i < cnt; ++i) {
                    const mzt_json *it = mzt_json_at(items, i);
                    const char *st_s = mzt_json_str(mzt_json_get(it, "status"), "");
                    if (strcasecmp(st_s, "ready") == 0) n_ready++;
                    else if (strcasecmp(st_s, "pending") == 0) n_pending++;
                    else if (strcasecmp(st_s, "missing") == 0 ||
                             strcasecmp(st_s, "definitive_missing") == 0 ||
                             strcasecmp(st_s, "transient_missing") == 0) n_miss++;
                }
            }
            bool changed = apply_artwork_sync_items(c, items, 0ULL);
            if (changed) {
                s->artwork_push_rev++;
                s->state_version++;
            }
            if (c->verbose) {
                ipc_vlog(c, "artwork-ready items=%u ready=%u pending=%u miss=%u",
                         n_items, n_ready, n_pending, n_miss);
            }
            if (s->debug_telemetry_enabled) {
                char extra[160];
                snprintf(extra, sizeof(extra),
                         "\"items\":%u,\"ready\":%u,\"pending\":%u,\"miss\":%u,\"changed\":%s",
                         n_items, n_ready, n_pending, n_miss, changed ? "true" : "false");
                telemetry_emit_fields(c, "umber.ipc.artwork_ready", extra);
            }
            snprintf(s->last_event, sizeof(s->last_event), "artwork-ready");
            return true;
        }
        if (strcmp(domain, "artwork") == 0 ||
            strcmp(mzt_json_str(mzt_json_get(msg, "event"), ""), "artwork_updated") == 0) {
            const char *ck = mzt_json_str(mzt_json_get(msg, "cache_key"), NULL);
            if (ck == NULL) ck = mzt_json_str(mzt_json_get(msg, "key"), NULL);
            if (ck == NULL) ck = mzt_json_str(mzt_json_get(msg, "artwork_key"), NULL);
            const char *ap = mzt_json_str(mzt_json_get(msg, "path"), "");
            bool invalidated = mzt_json_bool(mzt_json_get(msg, "invalidated"), false);
            (void)mzt_ipc_artwork_handle_update(c, ck, ap, invalidated);
            snprintf(s->last_event, sizeof(s->last_event), "artwork_updated:%s", ck != NULL ? ck : "");
            return true;
        }
        if (strcmp(type, "milestone") == 0) {
            const char *stage = mzt_json_str(mzt_json_get(msg, "stage"), "event");
            uint64_t wm = mzt_json_u64(mzt_json_get(msg, "effect_watermark"), s->effect_watermark);
            if (wm > s->effect_watermark) s->effect_watermark = wm;
            if (c->verbose) {
                ipc_vlog(c, "milestone stage=%s wm=%llu", stage, (unsigned long long)wm);
            }
            if (strcmp(stage, "failed") == 0) {
                const char *mmsg = mzt_json_str(mzt_json_get(msg, "message"), NULL);
                if (mmsg == NULL || mmsg[0] == '\0') mmsg = mzt_json_str(mzt_json_get(msg, "error"), NULL);
                if (mmsg == NULL || mmsg[0] == '\0') mmsg = mzt_json_str(mzt_json_get(msg, "detail"), NULL);
                const char *mcode = mzt_json_str(mzt_json_get(msg, "code"), "");
                if (mmsg != NULL && mmsg[0] != '\0') {
                    mzt_ipc_push_notice(c, "milestone", mmsg, mcode, true, false, 7000);
                }
            }
            snprintf(s->last_event, sizeof(s->last_event), "milestone:%s wm=%llu",
                     stage, (unsigned long long)wm);
            send_ack_if_needed(c, wm);
            s->state_version++;
            return true;
        }
        if (strcmp(type, "rebase-required") == 0) {
            snprintf(s->last_event, sizeof(s->last_event), "rebase-required -> sync");
            send_json_line(c, "{\"command\":\"sync\",\"args\":{}}", REQ_SYNC, 0, 0);
            s->state_version++;
            return true;
        }
        parse_dynamic_queue_fields(s, msg);
        parse_active_jobs_fields(s, msg);
        snprintf(s->last_event, sizeof(s->last_event), "event:%s/%s", domain, type);
        s->state_version++;
        return true;
    }

    /* Multiplexed reply matching by request_id (with v1 FIFO fallback when request_id == 0). */
    s->replies_received++;
    pending_req pr;
    memset(&pr, 0, sizeof(pr));
    pr.kind = REQ_ACTION;
    pr.req_limit = 64;
    uint64_t req_id = mzt_json_u64(mzt_json_get(msg, "request_id"), 0ULL);
    bool matched_pending = take_pending_by_id(c, req_id, &pr);
    if (pr.kind == REQ_QUEUE_LOAD_MORE) {
        const mzt_json *status = mzt_json_get(msg, "status");
        uint64_t revision = mzt_json_u64(mzt_json_get(status, "queue_revision"),
                                         mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision));
        s->queue_more_pending = false;
        /* An append or queue replacement may have been published before its acknowledgement. */
        if (revision < s->queue_revision ||
            mzt_json_u64(mzt_json_get(status, "incarnation"), s->incarnation) != s->incarnation) {
            s->state_version++;
            return true;
        }
    }
    if (matched_pending && is_reader_req(pr.kind)) {
        c->reader_inflight = false;
    }

    if ((pr.kind == REQ_ACTIVE_TRACK_DETAILS || pr.kind == REQ_PROPERTIES_DETAILS) &&
        track_details_reply_owner(c, &pr) == NULL) return true;
    if ((pr.kind == REQ_PROPERTIES_FLAG || pr.kind == REQ_PROPERTIES_PREFERENCE) &&
        pr.aux_id != c->properties_detail_serial) return true;
    if ((pr.kind == REQ_EXT_CAT_BROWSE || pr.kind == REQ_EXT_CAT_DETAIL || pr.kind == REQ_EXT_CAT_CLOSE) &&
        strcmp(pr.aux_key, s->ext_route_id) != 0) return true;
    if (pr.kind == REQ_EXT_ACCOUNTS &&
        (pr.aux_id != c->ext_accounts_seq || strcmp(pr.aux_str, s->ext_active_id))) return true;
    if ((pr.kind == REQ_EXT_SETTINGS_GET || pr.kind == REQ_EXT_SETTINGS_SET) &&
        (pr.aux_id != c->ext_settings_seq || strcmp(pr.aux_str, c->ext_settings_req_ext) != 0)) return true;
    if ((pr.kind == REQ_EXT_CAT_OPEN || pr.kind == REQ_EXT_CAT_BROWSE ||
         pr.kind == REQ_EXT_CAT_DETAIL || pr.kind == REQ_EXT_CAT_CLOSE) &&
        pr.aux_id != c->ext_request_seq) {
        if (pr.kind == REQ_EXT_CAT_OPEN)
            close_unused_track_route(c, mzt_json_str(mzt_json_get(msg, "route_id"), ""));
        return true;
    }

    if (pr.kind == REQ_SCROBBLERS_STATUS && pr.aux_id == c->scrobblers_refresh_serial)
        c->scrobblers_refresh_serial = 0;
    if ((pr.kind == REQ_FILES_LIST && pr.aux_id != c->files_list_serial) ||
        (pr.kind == REQ_HISTORY_LIST && pr.aux_id != c->history_list_serial) ||
        (pr.kind == REQ_HISTORY_STATS && pr.aux_id != c->history_stats_serial) ||
        (pr.kind == REQ_SCROBBLERS_STATUS && pr.aux_id != c->scrobblers_serial)) return true;

    if ((pr.kind == REQ_LIB_QUEUE_TRACKS && pr.aux_id != c->library_queue.serial) ||
        (pr.kind == REQ_TRACK_FLAGS_GET && pr.aux_id != c->track_flags_serial) ||
        (pr.kind == REQ_QUEUE_DIFF && pr.aux_id != c->queue_diff_serial) ||
        (pr.kind == REQ_PLAYLISTS_LIST && (uint64_t)pr.aux_id != c->pl_list_serial) ||
        (pr.kind == REQ_PLAYLIST_TRACKS && parse_u64_key(pr.aux_key) != c->pl_tracks.serial) ||
        (pr.kind == REQ_PLAYLIST_PREFETCH && parse_u64_key(pr.aux_key) != c->pl_prefetch.serial) ||
        (pr.kind == REQ_HISTORY_PREFETCH && (uint64_t)pr.aux_id != c->hist_prefetch.serial)) return true;

    mzt_read_scope scope = read_scope(pr.kind);
    if (scope != MZT_READ_SCOPE_NONE && req_id != 0ULL && req_id != c->read_request_id[scope]) return true;
    bool ok = mzt_json_bool(j_ok, false);
    if ((pr.kind == REQ_RANKING_CONFIG_SET || pr.kind == REQ_RANKING_CONFIG_GET) &&
        pr.req_id < c->last_ranking_write) return true;
    if (pr.kind == REQ_PLAYBACK_RESUME_APPLY && pr.req_id == c->last_resume_write)
        s->resume_saving = false;
    if (pr.kind == REQ_PLAYBACK_RESUME_STATUS && pr.req_id < c->last_resume_write) return true;
    if (pr.kind == REQ_ARTWORK_CACHE_STATUS && pr.req_id < c->last_budget_write) return true;
    if (pr.kind == REQ_ARTWORK_CACHE_MUTATE && pr.aux_id > 0) {
        if (pr.req_id == c->last_budget_write) {
            s->artwork_budget_saving = false;
            if (!ok) (void)mzt_ipc_artwork_cache_status(c);
        }
        if (ok) s->artwork_cache.user_budget_bytes = pr.aux_id - 1;
    }
    if (pr.kind == REQ_AUDIO_PROFILE_STATUS || pr.kind == REQ_AUDIO_PROFILE_SET ||
        pr.kind == REQ_AUDIO_DEVICE_MUTATE) {
        /* A late device enumeration must not undo a newer profile selection. */
        if (pr.req_id < c->last_audio_request && ok) return true;
        if (pr.req_id >= c->last_audio_request) {
            c->last_audio_request = pr.req_id;
            if (!ok && pr.kind == REQ_AUDIO_PROFILE_SET) {
                s->audio_profile.loaded = false;
                (void)mzt_ipc_audio_profile_status(c);
            }
        }
    }
    /* A startup measurement needs explicit v2 acknowledgements even when
     * the interactive client can tolerate missing fields from older peers. */
    if (pr.kind == REQ_HELLO || pr.kind == REQ_SUBSCRIBE ||
        (pr.kind == REQ_STATUS && !s->initial_status_done) ||
        (pr.kind == REQ_QUEUE && !s->initial_queue_done) ||
        (pr.kind == REQ_LIB_TRACKS && !pr.req_offset)) {
        const mzt_json *tracks = mzt_json_get(msg, "tracks");
        if (!ok || !req_id ||
            (pr.kind == REQ_HELLO && mzt_json_num(mzt_json_get(msg, "protocol_version"), 0) != 2) ||
            (pr.kind == REQ_SUBSCRIBE && !mzt_json_bool(mzt_json_get(msg, "subscribed"), false)) ||
            (pr.kind == REQ_STATUS && !*mzt_json_str(mzt_json_get(mzt_json_get(msg, "playback"), "state"), "")) ||
            ((pr.kind == REQ_QUEUE || pr.kind == REQ_LIB_TRACKS) && (!tracks || tracks->type != MZT_JSON_ARRAY)))
            s->startup_reply_invalid = true;
    }
    if (pr.kind == REQ_FILES_FOLDER) {
        apply_files_folder_reply(c, &pr, msg, raw_len, ok);
        return true;
    }
    if (pr.kind == REQ_FILES_LIST && !ok) s->files_read = MZT_READ_ERROR;
    if (pr.kind == REQ_PLAYLISTS_LIST && !ok) clear_playlists_list_stage(c);
    if (pr.kind == REQ_PLAYLIST_TRACKS && !ok) clear_playlist_tracks_stage(c);
    if (pr.kind == REQ_PLAYLIST_PREFETCH && !ok) {
        bool adopted = c->pl_prefetch_adopted;
        clear_pl_stage(&c->pl_prefetch);
        c->pl_prefetch_inflight = false;
        c->pl_prefetch_adopted = false;
        if (adopted) {
            record_playlist_read_failure(s, MZT_READ_SCOPE_PLAYLIST_TRACKS, pr.req_id,
                                         playlist_tracks_match_loaded(s, pr.aux_id, pr.aux_str),
                                         mzt_json_str(mzt_json_get(msg, "error"), "IPC request rejected"));
        }
        return true;
    }
    if (pr.kind == REQ_HISTORY_PREFETCH && !ok) {
        bool adopted = c->hist_prefetch.adopted &&
                       c->hist_prefetch.adopted_list_serial == c->history_list_serial &&
                       c->hist_prefetch.scrobble_push_rev == s->scrobble_push_rev &&
                       strcmp(c->hist_prefetch.store_generation, s->store_generation) == 0;
        clear_hist_prefetch(c);
        if (adopted) {
            s->history_read = MZT_READ_ERROR;
            mzt_read_failure *failed = &s->read_failures[MZT_READ_SCOPE_HISTORY];
            failed->failed_request = pr.req_id;
            failed->has_data = s->history_loaded;
            copy_str(failed->message, sizeof(failed->message),
                     mzt_json_str(mzt_json_get(msg, "error"), "IPC request rejected"));
        }
        return true;
    }
    if (scope != MZT_READ_SCOPE_NONE) {
        mzt_read_failure *failure = &s->read_failures[scope];
        failure->failed_request = ok ? 0ULL : pr.req_id;
        if (ok) {
            failure->has_data = true;
        } else if (scope == MZT_READ_SCOPE_PLAYLIST_TRACKS) {
            failure->has_data = playlist_tracks_match_loaded(s, pr.aux_id, pr.aux_str);
        }
        copy_str(failure->message, sizeof(failure->message),
                 ok ? "" : mzt_json_str(mzt_json_get(msg, "error"), "IPC request rejected"));
    }
    double reply_dur_ms = pr.sent_ms > 0.0 ? (ipc_now_ms() - pr.sent_ms) : 0.0;
    const char *cmd_label = pr.cmd_name[0] != '\0' ? pr.cmd_name : "ipc";
    if (pr.kind == REQ_QUEUE) {
        c->queue_slice_inflight = false;
        if (pr.req_id < c->queue_first_request) {
            return true;
        }
    }
    if (pr.kind == REQ_PLAYLIST_ALBUMS) s->album_write_pending = false;
    if (pr.kind == REQ_SCROBBLER_CLEAR || pr.kind == REQ_SCROBBLER_RETRY || pr.kind == REQ_HISTORY_SCROBBLE) {
        if (!pr.backlog_ids) return true;
        --s->backlog_pending;
        const mzt_json *ids = mzt_json_get(msg, "destinations");
        bool matches = ids && ids->type == MZT_JSON_ARRAY && mzt_json_len(ids) == pr.backlog_count;
        for (size_t i = 0; matches && i < pr.backlog_count; ++i) {
            const mzt_json *id = mzt_json_at(ids, i);
            matches = mzt_json_len(id) == strlen(pr.backlog_ids[i]) &&
                      !strcmp(mzt_json_str(id, ""), pr.backlog_ids[i]);
        }
        free(pr.backlog_ids);
        double cleared = mzt_json_num(mzt_json_get(msg, "cleared"), -1);
        if (!ok) {
            backlog_notice(c, mzt_json_str(mzt_json_get(msg, "error"), "Backlog request refused."), true);
        } else if (pr.kind == REQ_HISTORY_SCROBBLE) {
            double marked = mzt_json_num(mzt_json_get(msg, "marked"), -1);
            if (!matches || marked < 0 || marked > pr.aux_id || marked != floor(marked) ||
                strcmp(pr.aux_key, s->store_generation)) {
                backlog_notice(c, "Could not confirm selected scrobbles. Check the refreshed counts.", true);
            } else if (marked == 0) {
                backlog_notice(c, "No new scrobbles queued.", false);
            } else {
                char message[96];
                snprintf(message, sizeof(message), "Queued %d new scrobble%s.", (int)marked, marked == 1 ? "" : "s");
                backlog_notice(c, message, false);
            }
        } else if (pr.kind == REQ_SCROBBLER_RETRY) {
            if (matches && mzt_json_bool(mzt_json_get(msg, "retried"), false))
                backlog_notice(c, "Retry requested for enabled destinations.", false);
            else
                backlog_notice(c, "Could not confirm the retry request. Check the refreshed counts.", true);
        } else if (matches && cleared >= 0 && cleared <= INT_MAX && cleared == floor(cleared)) {
            backlog_cleared(c, (int)cleared);
        } else {
            backlog_notice(c, "Could not confirm the backlog change. Check the refreshed counts.", true);
        }
        ++s->scrobble_push_rev;
        schedule_scrobblers_refresh(c);
        return true;
    }
    if (pr.kind == REQ_SCROBBLER_REMOVE) s->scrobbler_removal_pending = false;
    if (pr.kind == REQ_SCROBBLER_TOGGLE) {
        if (pr.toggle_superseded || s->conn != MZT_CONN_CONNECTED) return true;
        if (s->scrobbler_toggles_pending) --s->scrobbler_toggles_pending;
        if (!ok) schedule_scrobblers_refresh(c);
    }
    if (pr.kind == REQ_SCROBBLER_THRESHOLD) {
        if (pr.toggle_superseded || s->conn != MZT_CONN_CONNECTED) return true;
        s->scrobble_threshold_pending = false;
        if (!ok) schedule_scrobblers_refresh(c);
    }
    if (pr.kind == REQ_EXT_TRACK_LINK) {
        if (!s->ext_track_link_pending || pr.aux_id != c->link_serial) {
            if (ok) close_unused_track_route(c, mzt_json_str(mzt_json_get(msg, "route_id"), ""));
            return true;
        }
        s->ext_track_link_pending = false;
    }
    if (pr.kind == REQ_ANALYSIS_STATUS) s->analysis_status_pending = false;
    if (pr.kind == REQ_RUNTIME_SHUTDOWN) {
        c->shutdown_reply_done = true;
        c->shutdown_reply_clean = ok && mzt_json_bool(mzt_json_get(msg, "drained"), false) &&
                                  mzt_json_bool(mzt_json_get(msg, "clean"), false);
        if (!ok) c->shutting_down = false;
    }
    if (pr.kind == REQ_WORKFLOW) {
        if (pr.req_offset >= 0 && pr.req_offset < MZT_WORKFLOW_COUNT) {
            mzt_workflow_reply *reply = &s->workflows[pr.req_offset];
            if ((uint64_t)pr.aux_id == reply->serial) {
                mzt_json_free(reply->data);
                reply->data = mzt_json_parse(raw_line, raw_len);
                reply->pending = false;
                if (!ok) {
                    const char *error = mzt_json_str(mzt_json_get(msg, "error"), "IPC request rejected");
                    /* The dialog that asked for the change asks for consent. */
                    if (strcmp(mzt_json_str(mzt_json_get(msg, "code"), ""), MZT_SCROBBLER_NEEDS_CONSENT) != 0)
                        mzt_ipc_push_notice(c, pr.cmd_name, error, NULL, true, false, 7000);
                }
                if (ok && pr.req_offset == MZT_WORKFLOW_REMOTE) c->catalogue.dirty = true;
                if (ok && (pr.req_offset == MZT_WORKFLOW_DRAFT || pr.req_offset == MZT_WORKFLOW_REMOTE) &&
                    s->observed_write_serial[pr.req_offset == MZT_WORKFLOW_REMOTE] == reply->serial)
                    ++s->observed_saved_rev;
                if (ok && pr.req_offset == MZT_WORKFLOW_DRAFT && mzt_json_bool(mzt_json_get(msg, "accepted"), false))
                    (void)mzt_ipc_fetch_status(c);
                if (ok && pr.req_offset == MZT_WORKFLOW_SCAN_CONFIG) {
                    apply_scan_config(s, msg);
                } else if (ok && pr.req_offset == MZT_WORKFLOW_QUEUE_PLAY_CONFIG) {
                    apply_queue_play_config(s, msg);
                } else if (ok && pr.req_offset == MZT_WORKFLOW_OBS_EXPORT && mzt_json_bool(mzt_json_get(msg, "written"), false)) {
                    const mzt_json *losses = mzt_json_get(msg, "losses");
                    char note[512] = "Saved private MZT.";
                    const mzt_json *coverage = mzt_json_get(msg, "coverage");
                    if (coverage && coverage->type == MZT_JSON_OBJECT) {
                        const uint64_t matched = mzt_json_u64(mzt_json_get(coverage, "matched"), 0);
                        const uint64_t total = matched + mzt_json_u64(mzt_json_get(coverage, "unbound"), 0)
                            + mzt_json_u64(mzt_json_get(coverage, "excluded"), 0)
                            + mzt_json_u64(mzt_json_get(coverage, "ambiguous"), 0)
                            + mzt_json_u64(mzt_json_get(coverage, "pending"), 0);
                        if (total)
                            snprintf(note, sizeof(note), "Saved private MZT. Artwork information for %llu of %llu tracks.",
                                     (unsigned long long)matched, (unsigned long long)total);
                    }
                    for (size_t i = 0; i < mzt_json_len(losses) && strlen(note) + 1 < sizeof(note); ++i) {
                        size_t len = strlen(note);
                        const char *loss = mzt_json_str(mzt_json_at(losses, i), "");
                        if (coverage && !strncmp(loss, "artwork-", 8)) continue;
                        const char *label = !strcmp(loss, "history-omitted") ? "History omitted." :
                            !strcmp(loss, "ordering-omitted") ? "Ordering metadata omitted." :
                            !strcmp(loss, "binding-omitted") ? "Service binding omitted." : loss;
                        snprintf(note + len, sizeof(note) - len, " %s", label);
                    }
                    mzt_ipc_push_notice(c, pr.cmd_name, note, NULL, false, false, 6000);
                } else if (ok && (pr.req_offset == MZT_WORKFLOW_OBS_PLAY || strcmp(pr.cmd_name, "queue-snapshot-merge") == 0)) {
                    const mzt_json *status = mzt_json_get(msg, "status");
                    if (status != NULL) apply_status_obj(c, status);
                }
                if (ok && strcmp(pr.cmd_name, "scrobbler-credential-action") == 0) {
                    (void)mzt_ipc_fetch_scrobblers(c);
                }
                ++s->state_version;
            }
        }
        return true;
    }
    if (!ok) {
        const char *err = mzt_json_str(mzt_json_get(msg, "error"), "IPC request rejected");
        if (pr.kind == REQ_EXT_ACCOUNTS) mzt_catalogue_accounts(&c->catalogue, s, NULL);
        const char *code = mzt_json_str(mzt_json_get(msg, "code"), "");
        if (pr.kind == REQ_ACK && strcmp(cmd_label, "ack") == 0 &&
            c->shutting_down && strcmp(code, "shutting-down") == 0) {
            if (c->verbose) {
                ipc_vlog(c, "ignoring expected late ack refusal during shutdown req=%llu",
                         (unsigned long long)req_id);
            }
            return true;
        }
        if (c->verbose) {
            ipc_vlog(c, "reply err req=%llu cmd=%s code=%s (%.2f ms): %s",
                     (unsigned long long)req_id, cmd_label, code[0] != '\0' ? code : "-",
                     reply_dur_ms, err);
        }
        if (pr.kind == REQ_HELLO && !strncmp(code, "library-", 8)) {
            follow_upgrade(c, msg);
            return true;
        }
        const char *address = mzt_json_str(mzt_json_get(msg, "endpoint"), "");
        const bool consent = pr.kind == REQ_SCROBBLER_MUTATE && strcmp(code, MZT_SCROBBLER_NEEDS_CONSENT) == 0;
        /* Consent is only asked for a whole address. */
        if (consent && strlen(address) >= sizeof(s->scrobbler_address)) {
            err = "The address is too long. Use a shorter one.";
        } else if (consent) {
            copy_str(s->scrobbler_address_id, sizeof(s->scrobbler_address_id), pr.aux_key);
            copy_str(s->scrobbler_address, sizeof(s->scrobbler_address), address);
            ++s->scrobbler_address_serial;
            ++s->state_version;
            return true;
        }
        /* Disconnects discard pending writes. A rejected command needs fresh user intent. */
        const char *notice = strcmp(code, "expired") == 0
            ? "Command expired. Try the action again." : err;
        bool is_artwork_req = (pr.kind == REQ_ARTWORK_LOCAL ||
                               pr.kind == REQ_ARTWORK_CURRENT ||
                               pr.kind == REQ_ARTWORK_EXT ||
                               pr.kind == REQ_ARTWORK_SYNC);
        bool is_ext_cat_req = (pr.kind == REQ_EXT_CAT_OPEN ||
                               pr.kind == REQ_EXT_CAT_BROWSE ||
                               pr.kind == REQ_EXT_CAT_DETAIL);
        bool is_ext_action_req = (pr.kind == REQ_EXT_CAT_ACTION ||
                                  pr.kind == REQ_EXT_CAT_PLAY);
        bool ext_route_closed = (is_ext_cat_req || is_ext_action_req) &&
                                mzt_json_bool(mzt_json_get(msg, "route_closed"), false);
        bool ext_fatal_code = (is_ext_cat_req || is_ext_action_req) && is_catalogue_route_fatal_code(code);
        bool ext_auth_err = (is_ext_cat_req || is_ext_action_req) &&
                            (!strcmp(code, "auth_expired") || !strcmp(code, "needs_sign_in"));
        bool ext_can_reopen = !ext_auth_err &&
                              is_catalogue_route_recoverable(code, ext_route_closed) &&
                              s->ext_route_reopen_attempts < 1 &&
                              s->ext_active_id[0] != '\0';
        bool suppress_error_toast =
            (is_ext_cat_req && pr.kind != REQ_EXT_CAT_OPEN && ext_can_reopen) ||
            (is_ext_cat_req && s->ext_quiet_refresh && !ext_route_closed && !ext_fatal_code &&
             !ext_auth_err && pr.kind != REQ_EXT_CAT_OPEN);
        if (scope == MZT_READ_SCOPE_NONE && !is_artwork_req && !suppress_error_toast) {
            const char *toast_msg = (is_ext_action_req && ext_can_reopen)
                ? "Catalogue session expired. Reconnecting, try the action again."
                : notice;
            mzt_ipc_push_notice(c, cmd_label, toast_msg, code, true, false, 7000);
        }
        if (pr.kind == REQ_SEARCH || pr.kind == REQ_SEARCH_V2) s->search_pending = false;
        if (pr.kind == REQ_SEARCH_STATUS) {
            copy_str(s->search_index_state, sizeof(s->search_index_state), "error");
            copy_str(s->search_index_error, sizeof(s->search_index_error), err);
        }
        if (pr.kind == REQ_LIB_ARTISTS) {
            s->lib_artists_loading = false;
            s->lib_artists_loaded = true;
        } else if (pr.kind == REQ_LIB_ALBUMS) {
            s->lib_albums_loading = false;
            s->lib_albums_loaded = true;
        } else if (pr.kind == REQ_LIB_QUEUE_TRACKS) {
            clear_library_queue(c);
        } else if (pr.kind == REQ_LIB_TRACKS) {
            s->lib_tracks_loading = false;
            s->lib_tracks_loaded = true;
        } else if (pr.kind == REQ_SNAPSHOT_TRACKS) {
            s->snapshot_track_count = 0U;
            s->snapshot_tracks_loaded = true;
        } else if (pr.kind == REQ_HISTORY_LIST) {
            s->history_read = MZT_READ_ERROR;
        } else if (pr.kind == REQ_HISTORY_STATS) {
            s->history_stats_read = MZT_READ_ERROR;
        } else if (pr.kind == REQ_SCROBBLERS_STATUS) {
            s->scrobblers_read = MZT_READ_ERROR;
        } else if (pr.kind == REQ_RANKING_CONFIG_SET) {
            s->ranking_saving = false;
        } else if (pr.kind == REQ_QUEUE_DIFF) {
            s->diff_entry_count = 0U;
            copy_str(s->diff_summary, sizeof(s->diff_summary), err);
            s->diff_loading = false;
            s->diff_loaded = true;
        } else if (pr.kind == REQ_RATE) {
            const char *t_path = pr.aux_key[0] != '\0' ? pr.aux_key : NULL;
            const char *t_conn = pr.aux_str[0] != '\0' ? pr.aux_str : NULL;
            if (!has_pending_rate_for_target(c, pr.aux_key, pr.aux_str)) {
                if (pr.aux_key[0] != '\0' || pr.aux_id >= -1) {
                    apply_track_rating_everywhere(s, t_path, NULL, NULL, t_conn, (int)pr.aux_id);
                    files_cache_rate(c, t_path, t_conn, (int)pr.aux_id);
                }
                if (c->st.conn == MZT_CONN_CONNECTED) {
                    (void)mzt_ipc_fetch_status(c);
                    c->queue_refresh_needed = true;
                    s->library_push_rev++;
                    files_cache_mark_stale(c);
                }
            }
        } else if (pr.kind == REQ_ACTIVE_TRACK_DETAILS || pr.kind == REQ_PROPERTIES_DETAILS) {
            mzt_track_details *d = track_details_reply_owner(c, &pr);
            if (d != NULL) {
                copy_str(d->error_code, sizeof(d->error_code), code);
                copy_str(d->error_message, sizeof(d->error_message), err);
            }
        }
        if (pr.kind == REQ_ARTWORK_SYNC) {
            if (strcmp(code, "unknown_command") == 0 || strstr(err, "Unknown command") != NULL) {
                s->art_sync_unsupported = true;
                for (size_t i = 0U; i < s->art_cache_count; ++i) {
                    if (s->art_cache[i].occupied && s->art_cache[i].status == MZT_ART_PENDING) {
                        s->art_cache[i].status = s->art_cache[i].path[0] != '\0' ? MZT_ART_READY : MZT_ART_NONE;
                        s->art_cache[i].requested_tier = 0;
                    }
                }
            }
            return true;
        }
        if (pr.kind == REQ_ARTWORK_LOCAL || pr.kind == REQ_ARTWORK_CURRENT || pr.kind == REQ_ARTWORK_EXT) {
            apply_artwork_reply(c, &pr, msg, false);
            s->state_version++;
            return true;
        }
        if (is_ext_cat_req) {
            bool was_quiet = s->ext_quiet_refresh;
            s->ext_loading = false;
            s->ext_quiet_refresh = false;
            if (pr.kind == REQ_EXT_CAT_OPEN) {
                c->ext_reopen_replay = false;
                c->ext_reopen_preserve_view = false;
            }
            if (pr.kind != REQ_EXT_CAT_OPEN && ext_can_reopen && ext_catalogue_try_reopen(c)) {
                s->state_version++;
                return true;
            }
            if (was_quiet && !ext_route_closed && !ext_fatal_code && !ext_auth_err &&
                pr.kind != REQ_EXT_CAT_OPEN && !c->catalogue.saved) {
                mzt_catalogue_discard(&c->catalogue);
                c->catalogue.dirty = true;
                s->state_version++;
                return true;
            }
            if (s->ext_cached) {
                s->ext_detail_load_failed = true;
                c->catalogue.dirty = true;
            }
            copy_str(s->ext_error, sizeof(s->ext_error), err);
            if (pr.req_offset == 1 && pr.req_limit > 0 && (size_t)pr.req_limit <= s->ext_section_count)
                s->ext_sections[pr.req_limit - 1].load_failed = true;
            else if (pr.req_offset == 1) {
                s->ext_detail_load_failed = true;
                s->ext_cursor_expired = !strcmp(code, "stale_cursor") || !strcmp(code, "stale-cursor");
            }
            if (ext_route_closed || ext_fatal_code || pr.kind == REQ_EXT_CAT_OPEN || ext_auth_err) {
                mzt_catalogue_freeze(s);
                mzt_catalogue_discard(&c->catalogue);
                s->ext_detail_load_failed = true;
                s->ext_route_open = false;
                s->ext_route_id[0] = '\0';
                s->ext_route_closed_err = true;
            }
            s->state_version++;
            return true;
        }
        if (is_ext_action_req) {
            copy_str(s->ext_error, sizeof(s->ext_error), err);
            if (ext_can_reopen && ext_catalogue_try_reopen(c)) {
                s->state_version++;
                return true;
            }
            if (ext_route_closed || ext_fatal_code || ext_auth_err) {
                mzt_catalogue_freeze(s);
                mzt_catalogue_discard(&c->catalogue);
                s->ext_detail_load_failed = true;
                s->ext_route_open = false;
                s->ext_route_id[0] = '\0';
                s->ext_route_closed_err = true;
            }
            s->state_version++;
            return true;
        }
        if (pr.kind == REQ_EXT_SETTINGS_GET || pr.kind == REQ_EXT_SETTINGS_SET) {
            s->ext_settings.loading = false;
            s->ext_settings.saving = false;
            s->ext_settings.from_write = (pr.kind == REQ_EXT_SETTINGS_SET);
            s->ext_settings.last_was_reset = (pr.kind == REQ_EXT_SETTINGS_SET && pr.req_offset != 0);
            s->ext_settings.has_error = true;
            bool is_unsup = (pr.kind == REQ_EXT_SETTINGS_GET) &&
                (strstr(err, "Unknown command") != NULL || strstr(err, "unknown command") != NULL ||
                 strstr(err, "unsupported") != NULL || strstr(err, "Unsupported") != NULL);
            s->ext_settings.unsupported = is_unsup;
            if (pr.kind == REQ_EXT_SETTINGS_GET) {
                copy_str(s->ext_settings.extension_id, sizeof(s->ext_settings.extension_id), pr.aux_str);
                s->ext_settings.field_count = 0;
                s->ext_settings.loaded = false;
                s->ext_settings.restart_required = false;
            }
            copy_str(s->ext_settings.error, sizeof(s->ext_settings.error), err);
            s->ext_settings.serial++;
            s->state_version++;
            return true;
        }
        if (pr.kind == REQ_EXT_MANAGER_MUTATE || pr.kind == REQ_EXT_ACCOUNT_SWITCH ||
            pr.kind == REQ_EXT_VAULT_STATUS || pr.kind == REQ_EXT_VAULT_MUTATE ||
            pr.kind == REQ_EXT_SIGNIN_BEGIN || pr.kind == REQ_EXT_SIGNIN_VIEW ||
            pr.kind == REQ_EXT_SIGNIN_ANSWER || pr.kind == REQ_EXT_SIGNIN_LAUNCH ||
            pr.kind == REQ_EXT_SIGNIN_CANCEL) {
            s->ext_release_busy = false;
            if (pr.kind == REQ_EXT_VAULT_MUTATE) s->ext_vault.opening = false;
            if (pr.kind == REQ_EXT_SIGNIN_BEGIN || pr.kind == REQ_EXT_SIGNIN_CANCEL) {
                s->ext_signin.active = false;
                copy_str(s->ext_signin.stage, sizeof(s->ext_signin.stage), "failed");
            }
            copy_str(s->ext_manager_notice, sizeof(s->ext_manager_notice), err);
            s->ext_manager_notice_is_error = true;
            s->ext_manager_notice_rev++;
            s->state_version++;
            return true;
        }
        if (pr.kind == REQ_REPEAT || pr.kind == REQ_SHUFFLE) {
            const bool repeat = pr.kind == REQ_REPEAT;
            if (strcmp(code, "unknown-command") == 0 || strncasecmp(err, "unknown command", 15U) == 0) {
                if (repeat) s->repeat_ipc_unsupported = true;
                else s->shuffle_ipc_unsupported = true;
                snprintf(s->last_event, sizeof(s->last_event), "%s: local fallback (%s)",
                         repeat ? "repeat" : "shuffle", err);
            } else {
                /* The mode was shown before the player agreed to it. */
                (void)mzt_ipc_fetch_status(c);
            }
            s->state_version++;
            return true;
        }
        if (pr.kind == REQ_SEARCH || pr.kind == REQ_SEARCH_V2) {
            s->search_pending = false;
        }
        if (pr.kind == REQ_SCROBBLER_THRESHOLD) {
            bool is_unsup = (strcmp(code, "unknown-command") == 0 || strcmp(code, "unsupported") == 0 ||
                             strstr(err, "Unknown command") != NULL || strstr(err, "unknown command") != NULL ||
                             strstr(err, "unsupported") != NULL || strstr(err, "Unsupported") != NULL);
            if (is_unsup) {
                s->scrobble_threshold_unsupported = true;
                scrobbler_switch_error(c, "This runtime does not support editing the scrobble threshold.");
            } else {
                scrobbler_switch_error(c, err);
            }
        }
        if (pr.kind == REQ_SCROBBLER_REMOVE || pr.kind == REQ_SCROBBLER_MUTATE || pr.kind == REQ_SCROBBLER_TOGGLE ||
            pr.kind == REQ_SCROBBLER_TEST ||
            pr.kind == REQ_SCROBBLER_LASTFM_AUTH || pr.kind == REQ_SCROBBLER_BACKFILL ||
            pr.kind == REQ_HISTORY_MUTATE) {
            copy_str(s->scrobbler_notice, sizeof(s->scrobbler_notice), err);
            s->scrobbler_notice_is_error = true;
            if (pr.kind == REQ_SCROBBLER_REMOVE) (void)mzt_ipc_fetch_scrobblers(c);
            if (pr.kind == REQ_SCROBBLER_TEST && pr.aux_key[0] != '\0') {
                for (size_t si = 0U; si < s->scrobbler_count; ++si) {
                    if (strcmp(s->scrobblers[si].id, pr.aux_key) == 0) {
                        copy_str(s->scrobblers[si].last_error, sizeof(s->scrobblers[si].last_error), err);
                        copy_str(s->scrobblers[si].status_text, sizeof(s->scrobblers[si].status_text), err);
                        break;
                    }
                }
            }
        }
        if (pr.kind == REQ_SEMANTIC_QUERY || pr.kind == REQ_SEMANTIC_STATUS) {
            s->semantic.searching = false;
            copy_str(s->semantic.message, sizeof(s->semantic.message), err);
        }
        if (pr.kind == REQ_OLDER_STATUS) {
            s->older.removing = s->older.removable = false;
            s->older.go_back[0] = s->older.reason[0] = '\0';
            copy_str(s->older.message, sizeof(s->older.message), err);
        }
        if (pr.kind == REQ_OLDER_REMOVE) {
            s->older.removing = false;
            copy_str(s->older.message, sizeof(s->older.message), err);
            /* Part of it may be gone. The message stays beside what is left. */
            (void)send_json_line(c, "{\"command\":\"older-library-status\",\"args\":{}}", REQ_OLDER_STATUS, 0, 0);
        }
        if (pr.kind == REQ_LEGACY_RUN) {
            s->legacy_adoption.running = false;
            copy_str(s->legacy_adoption.message, sizeof(s->legacy_adoption.message), err);
        }
        if (pr.kind == REQ_PLAYLIST_EDIT || pr.kind == REQ_PLAYLIST_MUTATE) ++s->playlists_push_rev;
        if (pr.kind == REQ_PLAYLIST_EDIT || pr.kind == REQ_PLAYLIST_EXPORT || pr.kind == REQ_PLAYLIST_MUTATE) {
            if (pr.kind != REQ_PLAYLIST_MUTATE) playlist_notice(c, err, true);
            mzt_ipc_push_notice(c, cmd_label, notice, code, true, false, 6000);
        }
        if (pr.kind == REQ_PLAYLIST_SEARCH && (uint64_t)pr.aux_id == s->playlist_search_gen) {
            s->playlist_search_pending = false;
            playlist_notice(c, err, true);
        }
        if (pr.kind >= REQ_PORTABLE_PREPARE && pr.kind <= REQ_PORTABLE_MATCH) {
            s->portable_pending = false;
            if (pr.kind == REQ_PORTABLE_PREPARE) {
                portable_transfer_free(c->portable);
                c->portable = NULL;
            }
            playlist_notice(c, err, true);
        }
        if (pr.kind == REQ_PLAYLIST_IMPORT) {
            if ((uint64_t)pr.aux_id != s->playlist_import_gen) {
                return true;
            }
            s->playlist_import.pending = false;
            s->playlist_import.has_result = true;
            s->playlist_import.ok = false;
            copy_str(s->playlist_import.message, sizeof(s->playlist_import.message), err);
        }
        if (pr.kind == REQ_UI_LEGACY_SETTINGS_EXPORT) {
            s->legacy_settings_loaded = true;
            s->state_version++;
            return true;
        }
        if (pr.kind >= REQ_LIB_ROOTS_LIST && pr.kind <= REQ_PLAYBACK_RESUME_APPLY) {
            copy_str(s->dialog_notice, sizeof(s->dialog_notice), err);
            s->dialog_notice_is_error = true;
            s->dialog_notice_rev++;
            if (pr.kind == REQ_STOP_AFTER_STATUS || pr.kind == REQ_PLAYBACK_RESUME_APPLY ||
                pr.kind == REQ_AUDIO_PROFILE_SET) {
                mzt_ipc_push_notice(c, cmd_label, err, code, true, false, 6000);
            }
        }
        if (code[0] != '\0') {
            snprintf(s->last_error, sizeof(s->last_error), "%s (%s)", err, code);
        } else {
            copy_str(s->last_error, sizeof(s->last_error), err);
        }
        s->state_version++;
        return true;
    }

    s->last_error[0] = '\0';
    if (c->verbose && pr.kind != REQ_ACK) {
        ipc_vlog(c, "reply ok req=%llu cmd=%s (%.2f ms)",
                 (unsigned long long)req_id, cmd_label, reply_dur_ms);
    }

    if (mzt_json_get(msg, "effect_watermark") != NULL) {
        uint64_t wm = mzt_json_u64(mzt_json_get(msg, "effect_watermark"), s->effect_watermark);
        if (wm > s->effect_watermark) s->effect_watermark = wm;
    }
    if (pr.kind != REQ_QUEUE && mzt_json_get(msg, "queue_revision") != NULL) {
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision);
    } else if (mzt_json_get(msg, "revision") != NULL &&
               (pr.kind == REQ_UNDO_REDO || pr.kind == REQ_SEARCH_APPEND || pr.kind == REQ_SEARCH_PLAY)) {
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "revision"), s->queue_revision);
    }
    if (mzt_json_get(msg, "undo_depth") != NULL) {
        s->undo_depth = (int)mzt_json_i64(mzt_json_get(msg, "undo_depth"), s->undo_depth);
    }
    if (mzt_json_get(msg, "redo_depth") != NULL) {
        s->redo_depth = (int)mzt_json_i64(mzt_json_get(msg, "redo_depth"), s->redo_depth);
    }

    switch (pr.kind) {
    case REQ_HELLO: {
        apply_scan_config(s, mzt_json_get(msg, "scan_config"));
        apply_queue_play_config(s, mzt_json_get(msg, "queue_play_config"));
        s->hello_done = true;
        const mzt_library_upgrade upgrade = read_upgrade(msg);
        set_upgrade(c, &upgrade);
        const mzt_json *capabilities = mzt_json_get(msg, "v2_capabilities");
        s->history_requires_upgrade = capabilities && !json_array_has_str(capabilities, "history-local-scrobbles");
        s->scrobble_threshold_unsupported = capabilities && !json_array_has_str(capabilities, "scrobble-threshold");
        s->protocol_version = (int)mzt_json_i64(mzt_json_get(msg, "protocol_version"), 1);
        s->multiplexed_requests = mzt_json_bool(mzt_json_get(msg, "multiplexed_requests"), false);
        copy_str(s->access_tier, sizeof(s->access_tier), mzt_json_str(mzt_json_get(msg, "tier"), "admin"));
        const char *gen = mzt_json_str(mzt_json_get(msg, "generation"), "");
        if (gen[0] == '\0') gen = mzt_json_str(mzt_json_get(msg, "store_generation"), "");
        if (gen[0] != '\0') ipc_set_store_generation(c, gen);
        apply_incarnation(c, msg);
        s->queue_revision = mzt_json_u64(mzt_json_get(msg, "queue_revision"), s->queue_revision);
        s->effect_watermark = mzt_json_u64(mzt_json_get(msg, "effect_watermark"), s->effect_watermark);
        telemetry_apply_wire(c, msg, true);
        if (s->multiplexed_requests) {
            pump_reader_queue(c);
        }
        break;
    }
    case REQ_SUBSCRIBE:
        s->subscribed = mzt_json_bool(mzt_json_get(msg, "subscribed"), true);
        s->acked_watermark = mzt_json_u64(mzt_json_get(msg, "acknowledged_revision"), s->effect_watermark);
        break;
    case REQ_STATUS:
        apply_status_obj(c, msg);
        s->initial_status_done = true;
        break;
    case REQ_QUEUE:
        apply_queue_reply(c, msg);
        break;
    case REQ_SEARCH:
        apply_search_reply(c, msg);
        break;
    case REQ_RADIO_REASONS:
        apply_radio_reasons(s, msg);
        break;
    case REQ_SEARCH_STATUS:
        copy_str(s->search_index_error, sizeof(s->search_index_error),
                 mzt_json_str(mzt_json_get(msg, "last_error"), ""));
        copy_str(s->search_index_state, sizeof(s->search_index_state),
                 mzt_json_str(mzt_json_get(msg, "index_state"), ""));
        s->search_indexed_tracks = (int)mzt_json_i64(mzt_json_get(msg, "indexed_tracks"), 0);
        break;
    case REQ_SEARCH_V2:
        apply_search_v2_reply(c, &pr, msg);
        break;
    case REQ_DIAG:
        apply_diag_reply(c, msg);
        break;
    case REQ_SYNC:
        apply_status_obj(c, mzt_json_get(msg, "status"));
        apply_queue_reply(c, msg);
        apply_dsd_prompt(s, mzt_json_get(msg, "active_prompt"));
        s->acked_watermark = s->effect_watermark;
        refetch_followed_pages(c);
        mzt_ipc_mark_playlist_tracks_stale(c);
        s->playlists_push_rev++;
        s->scrobble_push_rev++;
        ++c->scrobblers_authority;
        if (s->scrobblers_read == MZT_READ_LOADING) schedule_scrobblers_refresh(c);
        s->search_ranking_rev++;
        break;
    case REQ_SEARCH_APPEND:
    case REQ_SEARCH_PLAY:
    case REQ_UNDO_REDO:
        apply_status_obj(c, mzt_json_get(msg, "status"));
        if (pr.kind == REQ_SEARCH_PLAY || pr.kind == REQ_SEARCH_APPEND) {
            const char *first = first_appended_occurrence(msg, (size_t)pr.aux_id);
            if (!first)
                mzt_ipc_push_notice(c, "queue-append", "Could not confirm the full selection. Check the queue.",
                                    NULL, true, false, 7000);
            else if (pr.kind == REQ_SEARCH_PLAY && !queue_jump(c, first, -1, REQ_SEARCH_JUMP))
                mzt_ipc_push_notice(c, "queue-jump", "Could not start the queued selection.",
                                    NULL, true, false, 7000);
        }
        c->queue_refresh_needed = true;
        snprintf(s->last_event, sizeof(s->last_event), "undo/redo:%s qrev=%llu",
                 mzt_json_str(mzt_json_get(msg, "undo_status"), "ok"),
                 (unsigned long long)s->queue_revision);
        break;
    case REQ_HISTORY_SCROBBLE:
    case REQ_SCROBBLER_CLEAR:
    case REQ_SCROBBLER_RETRY:
    case REQ_WORKFLOW:
        break;
    case REQ_SEARCH_JUMP:
    case REQ_ACTION:
        if (mzt_json_get(msg, "status") != NULL) {
            apply_status_obj(c, mzt_json_get(msg, "status"));
        } else {
            apply_status_obj(c, msg);
        }
        parse_active_jobs_fields(s, msg);
        break;
    case REQ_RATE: {
        if (mzt_json_get(msg, "status") != NULL) {
            apply_status_obj(c, mzt_json_get(msg, "status"));
        } else {
            apply_status_obj(c, msg);
        }
        const mzt_json *re = mzt_json_get(msg, "ratingEdit");
        if (re != NULL && re->type == MZT_JSON_OBJECT && mzt_json_get(re, "value") != NULL) {
            int val = parse_optional_rating(re, "value");
            const char *auth_path = mzt_json_str(mzt_json_get(re, "path"), NULL);
            const char *auth_conn = mzt_json_str(mzt_json_get(re, "extension_connection_id"), NULL);
            bool target_mismatch = false;
            if (auth_path != NULL && auth_path[0] != '\0' && pr.aux_key[0] != '\0' &&
                strcmp(auth_path, pr.aux_key) != 0) {
                target_mismatch = true;
            } else if (auth_conn != NULL && auth_conn[0] != '\0' && pr.aux_str[0] != '\0' &&
                       strcmp(auth_conn, pr.aux_str) != 0) {
                target_mismatch = true;
            }
            if (target_mismatch && !has_pending_rate_for_target(c, pr.aux_key, pr.aux_str)) {
                apply_track_rating_everywhere(s, pr.aux_key[0] != '\0' ? pr.aux_key : NULL,
                                              NULL, NULL,
                                              pr.aux_str[0] != '\0' ? pr.aux_str : NULL,
                                              (int)pr.aux_id);
            }
            const char *eff_path = (auth_path != NULL && auth_path[0] != '\0')
                ? auth_path
                : (pr.aux_key[0] != '\0' ? pr.aux_key : NULL);
            const char *eff_conn = (auth_conn != NULL && auth_conn[0] != '\0')
                ? auth_conn
                : (target_mismatch ? NULL : (pr.aux_str[0] != '\0' ? pr.aux_str : NULL));
            update_pending_rate_baselines(c, eff_path, eff_conn, val);
            if (!has_pending_rate_for_target(c, eff_path, eff_conn)) {
                apply_track_rating_everywhere(s, eff_path, NULL, NULL, eff_conn, val);
                files_cache_rate(c, eff_path, eff_conn, val);
            }
        }
        break;
    }
    case REQ_REPEAT:
        s->repeat_ipc_unsupported = false;
        apply_status_obj(c, mzt_json_get(msg, "status") != NULL ? mzt_json_get(msg, "status") : msg);
        break;
    case REQ_SHUFFLE:
        s->shuffle_ipc_unsupported = false;
        apply_status_obj(c, mzt_json_get(msg, "status") != NULL ? mzt_json_get(msg, "status") : msg);
        break;
    case REQ_LIB_ARTISTS:
        apply_lib_artists_reply(c, &pr, msg);
        break;
    case REQ_LIB_ALBUMS:
        apply_lib_albums_reply(c, &pr, msg);
        break;
    case REQ_LIB_QUEUE_TRACKS:
        apply_library_queue_page(c, &pr, msg);
        break;
    case REQ_LIB_TRACKS:
        apply_lib_tracks_reply(c, &pr, msg);
        break;
    case REQ_ACTIVE_TRACK_DETAILS:
    case REQ_PROPERTIES_DETAILS:
        apply_track_details_reply(c, &pr, msg);
        break;
    case REQ_ARTWORK_LOCAL:
    case REQ_ARTWORK_CURRENT:
    case REQ_ARTWORK_EXT:
        apply_artwork_reply(c, &pr, msg, true);
        break;
    case REQ_ARTWORK_SYNC: {
        const mzt_json *results = mzt_json_get(msg, "results");
        if (results == NULL || results->type != MZT_JSON_ARRAY) {
            results = mzt_json_get(msg, "items");
        }
        if (!apply_artwork_sync_items(c, results, (uint64_t)pr.aux_id)) {
            return true; /* Nothing changed: skip redundant state_version bump */
        }
        break;
    }
    case REQ_PLAYLISTS_LIST:
        apply_playlists_list_reply(c, &pr, msg);
        break;
    case REQ_QUEUE_SNAPSHOTS:
        apply_snapshots_list_reply(c, msg);
        break;
    case REQ_PLAYLIST_TRACKS:
        apply_playlist_tracks_reply(c, &pr, msg);
        break;
    case REQ_PLAYLIST_PREFETCH:
        apply_playlist_tracks_reply_stage(c, &pr, msg, true);
        break;
    case REQ_SNAPSHOT_TRACKS:
        apply_snapshot_tracks_reply(c, &pr, msg);
        break;
    case REQ_PLAYLIST_ALBUMS: {
        const int64_t added = mzt_json_i64(mzt_json_get(msg, "added"), 0);
        const char *core = mzt_json_str(mzt_json_get(msg, "core_id"), "");
        const int64_t id = mzt_json_i64(mzt_json_get(msg, "id"), 0);
        const bool target_ok = pr.aux_str[0] ? !strcmp(core, pr.aux_str) :
            pr.aux_id > 0 ? id == pr.aux_id : id > 0 || core[0];
        s->playlists_push_rev++;
        if (!target_ok || added <= 0 || strcmp(pr.aux_key, s->store_generation)) {
            mzt_ipc_push_notice(c, cmd_label, "Could not confirm the edit. Check the playlist.",
                                NULL, true, false, 7000);
        } else {
            char message[96];
            snprintf(message, sizeof(message), "Added %lld track%s to the playlist.", (long long)added,
                     added == 1 ? "" : "s");
            mzt_ipc_push_notice(c, cmd_label, message, NULL, false, false, 4000);
        }
        break;
    }
    case REQ_PLAYLIST_MUTATE:
        s->playlists_push_rev++;
        if (strcmp(cmd_label, "playlist-add-items") == 0) {
            int64_t added = mzt_json_i64(mzt_json_get(msg, "added"), 0);
            char note[96];
            if (added > 1) {
                snprintf(note, sizeof(note), "Added %lld tracks to playlist", (long long)added);
            } else {
                snprintf(note, sizeof(note), "Added track to playlist");
            }
            mzt_ipc_push_notice(c, cmd_label, note, NULL, false, false, 3500);
        } else if (strcmp(cmd_label, "playlist-create") == 0) {
            int64_t added = mzt_json_i64(mzt_json_get(msg, "added"), 0);
            char note[96];
            if (added > 0) {
                snprintf(note, sizeof(note), "Created playlist with %lld track%s",
                         (long long)added, added == 1 ? "" : "s");
            } else {
                snprintf(note, sizeof(note), "Playlist created");
            }
            mzt_ipc_push_notice(c, cmd_label, note, NULL, false, false, 3500);
        } else if (strcmp(cmd_label, "playlist-rename") == 0) {
            mzt_ipc_push_notice(c, cmd_label, "Playlist renamed", NULL, false, false, 3500);
        } else if (strcmp(cmd_label, "playlist-delete") == 0) {
            mzt_ipc_push_notice(c, cmd_label, "Playlist deleted", NULL, false, false, 3500);
        } else if (strcmp(cmd_label, "queue-snapshot-save-as") == 0) {
            mzt_ipc_push_notice(c, cmd_label, "Saved current queue", NULL, false, false, 3500);
        } else if (strcmp(cmd_label, "observed-diff") == 0) {
            s->observed_saved_rev++;
            mzt_ipc_push_notice(c, cmd_label,
                                "Added to saved playlist draft (not synced upstream)",
                                NULL, false, false, 4500);
        }
        break;
    case REQ_FILES_ROOTS:
        apply_files_roots_reply(c, msg);
        break;
    case REQ_FILES_LIST:
        if (raw_len > 1024U * 1024U || !apply_files_list_reply(c, &pr, msg)) {
            c->files_restart = true;
            s->files_read = MZT_READ_ERROR;
            mzt_read_failure *failed = &s->read_failures[MZT_READ_SCOPE_FILES];
            failed->failed_request = pr.req_id;
            copy_str(failed->message, sizeof(failed->message), "Directory changed or page incomplete. Retry to reload.");
        }
        s->read_failures[MZT_READ_SCOPE_FILES].has_data = s->files_loaded;
        break;
    case REQ_FILES_FOLDER: break; /* applied before this switch */
    case REQ_HISTORY_LIST:
        apply_history_list_reply(c, &pr, msg);
        break;
    case REQ_HISTORY_PREFETCH:
        apply_history_prefetch_reply(c, msg);
        break;
    case REQ_HISTORY_STATS:
        apply_history_stats_reply(c, msg);
        break;
    case REQ_QUEUE_LOAD_MORE:
        s->dynamic_queue_has_more = mzt_json_bool(mzt_json_get(msg, "has_more"), s->dynamic_queue_has_more);
        s->dynamic_queue_generated = mzt_json_bool(mzt_json_get(msg, "generated"), s->dynamic_queue_generated);
        s->dynamic_queue_loading = mzt_json_bool(mzt_json_get(msg, "loading"), false);
        if (mzt_json_get(msg, "status") != NULL) {
            apply_status_obj(c, mzt_json_get(msg, "status"));
        }
        parse_dynamic_queue_fields(s, msg);
        c->queue_refresh_needed = true;
        break;
    case REQ_TRACK_FLAGS_GET: {
        const mzt_json *flags = mzt_json_get(mzt_json_get(msg, "flags"), pr.aux_key);
        s->track_flags_ready = flags != NULL;
        s->track_flags_never_radio = mzt_json_bool(mzt_json_get(flags, "never_radio"), false);
        s->track_flags_no_learn = mzt_json_bool(mzt_json_get(flags, "no_learn"), false);
        break;
    }
    case REQ_QUEUE_DIFF:
        apply_queue_diff_reply(c, msg);
        break;
    case REQ_QUEUE_SYNC:
        if (mzt_json_get(msg, "status") != NULL) {
            apply_status_obj(c, mzt_json_get(msg, "status"));
        }
        c->queue_refresh_needed = true;
        s->playlists_push_rev++;
        break;
    case REQ_SCROBBLERS_STATUS:
        if (apply_scrobblers_status_reply(c, msg)) {
            s->scrobblers_read = MZT_READ_READY;
        } else {
            s->scrobblers_read = MZT_READ_ERROR;
            mzt_read_failure *failure = &s->read_failures[MZT_READ_SCOPE_SCROBBLERS];
            failure->failed_request = pr.req_id;
            failure->has_data = s->scrobblers_loaded;
            copy_str(failure->message, sizeof(failure->message), "Could not read scrobbler status.");
        }
        break;
    case REQ_RADIO_STATUS:
        apply_radio_status_reply(c, msg);
        break;
    case REQ_EXTENSIONS_LIST:
        apply_extensions_list_reply(c, msg);
        break;
    case REQ_EXT_RADIO_START:
        if (mzt_json_bool(mzt_json_get(msg, "started"), false) ||
            mzt_json_bool(mzt_json_get(msg, "pending"), false)) {
            apply_status_obj(c, mzt_json_get(msg, "status"));
            parse_queue_radio_start(s, msg);
            if (s->queue_slice_revision != s->queue_revision) {
                c->queue_refresh_needed = true;
            }
            mzt_ipc_push_notice(c, cmd_label, "Started Extension Radio",
                                "extension-radio-started", false, false, 3500);
        }
        break;
    case REQ_QUEUE_RADIO_CANCEL:
        apply_status_obj(c, mzt_json_get(msg, "status"));
        parse_queue_radio_start(s, msg);
        if (s->queue_slice_revision != s->queue_revision ||
            mzt_json_bool(mzt_json_get(msg, "restored"), false)) {
            c->queue_refresh_needed = true;
        }
        break;
    case REQ_EXT_TRACK_LINK:
    case REQ_EXT_CAT_OPEN: {
        const char *rid = mzt_json_str(mzt_json_get(msg, "route_id"), "");
        const char *eid = mzt_json_str(mzt_json_get(msg, "extension_id"), pr.aux_str);
        const char *dst = mzt_json_str(mzt_json_get(msg, "destination"), "home");
        const char *cid = mzt_json_str(mzt_json_get(msg, "connection_id"), "");
        if (pr.kind == REQ_EXT_CAT_OPEN &&
            (strcmp(eid, pr.aux_str) || strcmp(dst, s->ext_destination) ||
             !rid[0] || strlen(rid) >= sizeof(s->ext_route_id) ||
             strlen(rid) != mzt_json_len(mzt_json_get(msg, "route_id")) ||
             strlen(cid) >= sizeof(s->ext_connection_id) ||
             strlen(cid) != mzt_json_len(mzt_json_get(msg, "connection_id")))) {
            close_unused_track_route(c, rid);
            c->ext_reopen_replay = false;
            c->ext_reopen_preserve_view = false;
            s->ext_loading = s->ext_route_open = false;
            s->ext_quiet_refresh = false;
            s->ext_route_closed_err = true;
            copy_str(s->ext_error, sizeof(s->ext_error), "Catalogue route changed. Reopen this view.");
            break;
        }
        if (cid[0] == '\0') {
            const mzt_json *sess = mzt_json_get(msg, "session");
            if (sess != NULL && sess->type == MZT_JSON_OBJECT) {
                cid = mzt_json_str(mzt_json_get(sess, "connection_id"), "");
            }
        }
        if (pr.kind == REQ_EXT_TRACK_LINK) {
            const mzt_entity_link *link = &c->expected_link;
            const mzt_json *root = mzt_json_get(msg, "item");
            const mzt_json *source = mzt_json_get(root, "source");
            mzt_extension_session session = {0};
            if (!rid[0] || strlen(rid) >= sizeof(s->ext_route_id) ||
                c->link_extensions_rev != s->extensions_push_rev || c->link_queue_rev != s->queue_revision ||
                !parse_navigation_session(mzt_json_get(msg, "session"), &session) ||
                strcmp(session.extension_id, link->session.extension_id) ||
                strcmp(session.connection_id, link->session.connection_id) ||
                session.connection_generation != link->session.connection_generation ||
                session.process_generation != link->session.process_generation ||
                strcmp(cid, session.connection_id) || strcmp(eid, session.extension_id) ||
                strcmp(dst, link->destination) || strlen(dst) >= sizeof(s->ext_destination) ||
                strcmp(mzt_json_str(mzt_json_get(root, "kind"), ""), link->kind) ||
                strcmp(mzt_json_str(mzt_json_get(source, "service"), ""), link->service) ||
                strcmp(mzt_json_str(mzt_json_get(source, "item"), ""), link->item) ||
                strcmp(mzt_json_str(mzt_json_get(source, "key"), ""), link->key)) {
                close_unused_track_route(c, rid);
                mzt_ipc_push_notice(c, cmd_label, "Catalogue target changed or unavailable", "", true, false, 4500);
                break;
            }
        }
        if (*cid || pr.kind == REQ_EXT_CAT_OPEN || pr.kind == REQ_EXT_TRACK_LINK)
            copy_str(s->ext_connection_id, sizeof(s->ext_connection_id), cid);
        if (rid[0] != '\0') {
            if (s->ext_route_open && strcmp(s->ext_route_id, rid) != 0) {
                char quoted[96], close_cmd[200];
                if (mzt_json_quote(s->ext_route_id, quoted, sizeof(quoted)) > 0U) {
                    snprintf(close_cmd, sizeof(close_cmd),
                             "{\"command\":\"extension-catalogue-close\",\"args\":{\"route_id\":%s}}", quoted);
                    (void)send_json_line(c, close_cmd, REQ_ACK, 0, 0);
                }
            }
            copy_str(s->ext_route_id, sizeof(s->ext_route_id), rid);
            copy_str(s->ext_active_id, sizeof(s->ext_active_id), eid);
            copy_str(s->ext_destination, sizeof(s->ext_destination), dst);
            s->ext_route_open = true;
            s->ext_route_closed_err = false;
            if (pr.kind == REQ_EXT_TRACK_LINK) {
                ++c->ext_accounts_seq;
                mzt_catalogue_reset(&c->catalogue, s);
                c->catalogue.accounts_pending = true;
                c->catalogue.detail = c->expected_link;
                s->ext_search_active_query[0] = '\0';
                s->ext_page_serial = 0;
                ++c->ext_request_seq;
                ++s->ext_content_id;
                apply_ext_catalogue_page(c, &pr, msg, true);
                s->ext_track_link_seq++;
            } else {
                c->catalogue.generation = mzt_json_u64(mzt_json_get(msg, "connection_generation"), 0);
                if (!cid[0] || strlen(cid) >= sizeof(s->ext_connection_id)) c->catalogue.generation = 0;
                if (c->ext_reopen_replay) {
                    bool preserve = c->ext_reopen_preserve_view && !s->ext_cached &&
                                    (s->ext_item_count > 0U || s->ext_has_detail_root);
                    mzt_entity_link d = c->ext_reopen_detail;
                    char q[sizeof(c->ext_reopen_query)];
                    copy_str(q, sizeof(q), c->ext_reopen_query);
                    c->ext_reopen_replay = false;
                    c->ext_reopen_preserve_view = false;
                    c->ext_reopen_detail = (mzt_entity_link){0};
                    c->ext_reopen_query[0] = '\0';
                    if (preserve) c->catalogue.refreshing = true;
                    bool replayed = false;
                    if (d.key[0] != '\0') {
                        replayed = mzt_ipc_ext_catalogue_detail_ex(c, d.service, d.item, d.key, d.kind, NULL);
                    } else if (q[0] != '\0') {
                        replayed = mzt_ipc_ext_catalogue_search(c, q, NULL);
                    } else {
                        replayed = mzt_ipc_ext_catalogue_browse(c, dst, NULL);
                    }
                    c->catalogue.refreshing = false;
                    if (!replayed) {
                        s->ext_loading = false;
                        s->ext_quiet_refresh = false;
                    }
                } else {
                    if (!mzt_ipc_ext_catalogue_browse(c, dst, NULL)) {
                        s->ext_loading = false;
                        s->ext_quiet_refresh = false;
                    }
                }
            }
        } else {
            s->ext_loading = false;
            s->ext_quiet_refresh = false;
        }
        break;
    }
    case REQ_EXT_CAT_BROWSE:
        apply_ext_catalogue_page(c, &pr, msg, false);
        break;
    case REQ_EXT_CAT_DETAIL:
        apply_ext_catalogue_page(c, &pr, msg, true);
        break;
    case REQ_EXT_CAT_CLOSE:
        if (!mzt_json_bool(mzt_json_get(msg, "detail_only"), false)) {
            s->ext_route_open = false;
            s->ext_route_id[0] = '\0';
        }
        s->ext_in_detail = false;
        s->ext_has_detail_root = false;
        break;
    case REQ_EXT_CAT_ACTION:
    case REQ_EXT_CAT_PLAY:
        if (pr.kind == REQ_EXT_CAT_ACTION) c->catalogue.dirty = true;
        c->queue_refresh_needed = true;
        break;
    case REQ_EXT_ACCOUNTS:
        if (strcmp(mzt_json_str(mzt_json_get(msg, "extension_id"), pr.aux_str), pr.aux_str)) break;
        apply_ext_accounts_reply(c, msg);
        if (mzt_catalogue_accounts(&c->catalogue, s, mzt_json_get(msg, "accounts")) && s->ext_route_open) {
            ++c->ext_request_seq;
            s->ext_loading = false;
            (void)mzt_ipc_ext_catalogue_browse(c, s->ext_destination, NULL);
        }
        break;
    case REQ_EXT_ACCOUNT_SWITCH: {
        const char *eid = mzt_json_str(mzt_json_get(msg, "extension_id"), pr.aux_str);
        const mzt_json *av = mzt_json_get(msg, "account_avatar");
        if (av == NULL || av->type != MZT_JSON_OBJECT) {
            const mzt_json *res = mzt_json_get(msg, "result");
            if (res != NULL && res->type == MZT_JSON_OBJECT) av = mzt_json_get(res, "account_avatar");
        }
        const char *av_ref = (av != NULL && av->type == MZT_JSON_OBJECT) ? mzt_json_str(mzt_json_get(av, "ref"), "") : "";
        const char *av_sha = (av != NULL && av->type == MZT_JSON_OBJECT) ? mzt_json_str(mzt_json_get(av, "sha256"), "") : "";
        if (eid[0] != '\0') {
            for (size_t ei = 0U; ei < s->extension_count; ++ei) {
                if (strcmp(s->extensions[ei].id, eid) == 0) {
                    copy_str(s->extensions[ei].account_avatar_ref, sizeof(s->extensions[ei].account_avatar_ref), av_ref);
                    copy_str(s->extensions[ei].account_avatar_sha256, sizeof(s->extensions[ei].account_avatar_sha256), av_sha);
                    for (int ci = 0; ci < s->extensions[ei].connection_count; ++ci) {
                        if (s->extensions[ei].connections[ci].connected && !s->extensions[ei].connections[ci].retired) {
                            copy_str(s->extensions[ei].connections[ci].account_avatar_ref,
                                     sizeof(s->extensions[ei].connections[ci].account_avatar_ref), av_ref);
                            copy_str(s->extensions[ei].connections[ci].account_avatar_sha256,
                                     sizeof(s->extensions[ei].connections[ci].account_avatar_sha256), av_sha);
                        }
                    }
                    break;
                }
            }
        }
        s->extensions_push_rev++;
        if (eid[0] != '\0' && !strcmp(eid, pr.aux_str) && !strcmp(s->ext_active_id, eid)) {
            copy_str(s->ext_active_avatar_ref, sizeof(s->ext_active_avatar_ref), av_ref);
            copy_str(s->ext_active_avatar_sha256, sizeof(s->ext_active_avatar_sha256), av_sha);
            ++s->ext_accounts_rev;
            ++c->ext_request_seq;
            mzt_catalogue_reset(&c->catalogue, s);
            s->ext_loading = false;
            (void)mzt_ipc_ext_accounts_list(c, eid);
            if (s->ext_route_open) {
                (void)mzt_ipc_ext_catalogue_browse(c, s->ext_destination, NULL);
            }
        }
        break;
    }
    case REQ_EXT_MANAGER_MUTATE:
        s->ext_release_busy = false;
        if (mzt_json_get(msg, "extensions") != NULL) {
            apply_extensions_list_reply(c, msg);
        } else {
            if (mzt_json_get(msg, "online_checks") != NULL) {
                s->ext_online_checks = mzt_json_bool(mzt_json_get(msg, "online_checks"), s->ext_online_checks);
            }
            (void)mzt_ipc_fetch_extensions_status(c);
        }
        s->extensions_push_rev++;
        copy_str(s->ext_manager_notice, sizeof(s->ext_manager_notice),
                 pr.aux_str[0] != '\0' ? pr.aux_str : "Extension settings updated.");
        s->ext_manager_notice_is_error = false;
        s->ext_manager_notice_rev++;
        break;
    case REQ_EXT_SIGNIN_BEGIN:
        apply_ext_signin_reply(c, msg);
        if (s->ext_signin.active && s->ext_signin.extension_id[0] != '\0') {
            (void)mzt_ipc_ext_signin_view(c, s->ext_signin.extension_id, s->ext_signin.owner);
        }
        break;
    case REQ_EXT_SIGNIN_VIEW:
    case REQ_EXT_SIGNIN_ANSWER:
        apply_ext_signin_reply(c, msg);
        if (!s->ext_signin.active && strcasecmp(s->ext_signin.stage, "finished") == 0) {
            (void)mzt_ipc_fetch_extensions_status(c);
            copy_str(s->ext_manager_notice, sizeof(s->ext_manager_notice), "Sign-in completed.");
            s->ext_manager_notice_is_error = false;
            s->ext_manager_notice_rev++;
        }
        break;
    case REQ_EXT_SIGNIN_LAUNCH: {
        const char *lurl = mzt_json_str(mzt_json_get(msg, "url"), NULL);
        if (lurl == NULL || lurl[0] == '\0') lurl = mzt_json_str(mzt_json_get(msg, "verification_uri"), "");
        if (lurl[0] != '\0') {
            copy_str(s->ext_signin.pending_launch_url, sizeof(s->ext_signin.pending_launch_url), lurl);
        }
        if (mzt_json_get(msg, "view") != NULL || mzt_json_get(msg, "stage") != NULL) {
            apply_ext_signin_reply(c, msg);
        }
        break;
    }
    case REQ_EXT_SIGNIN_CANCEL:
        s->ext_signin.active = false;
        s->ext_signin.waiting = false;
        s->ext_signin.can_answer = false;
        s->ext_signin.can_launch = false;
        s->ext_signin.user_code[0] = '\0';
        s->ext_signin.verification_uri[0] = '\0';
        copy_str(s->ext_signin.stage, sizeof(s->ext_signin.stage), "cancelled");
        copy_str(s->ext_signin.message, sizeof(s->ext_signin.message), "Sign-in cancelled.");
        break;
    case REQ_EXT_VAULT_STATUS:
        apply_ext_vault_obj(&s->ext_vault, msg);
        break;
    case REQ_EXT_VAULT_MUTATE:
        apply_ext_vault_obj(&s->ext_vault, msg);
        (void)mzt_ipc_ext_vault_status(c);
        (void)mzt_ipc_fetch_extensions_status(c);
        copy_str(s->ext_manager_notice, sizeof(s->ext_manager_notice),
                 pr.aux_str[0] != '\0' ? pr.aux_str : "Secret storage updated.");
        s->ext_manager_notice_is_error = false;
        s->ext_manager_notice_rev++;
        break;
    case REQ_EXT_SETTINGS_GET:
        apply_ext_settings_reply(c, &pr, msg, false, false);
        break;
    case REQ_EXT_SETTINGS_SET:
        apply_ext_settings_reply(c, &pr, msg, true, pr.req_offset != 0);
        break;
    case REQ_RUNTIME_SHUTDOWN:
    case REQ_ACK:
        break;
    case REQ_SCROBBLER_REMOVE:
        s->scrobbler_notice_is_error = !mzt_json_bool(mzt_json_get(msg, "removed"), false) ||
            strcmp(mzt_json_str(mzt_json_get(msg, "id"), ""), pr.aux_key) != 0;
        copy_str(s->scrobbler_notice, sizeof(s->scrobbler_notice), s->scrobbler_notice_is_error
                 ? "Could not confirm scrobbler removal." : "Scrobbler destination removed.");
        mzt_ipc_push_notice(c, cmd_label, s->scrobbler_notice, NULL, s->scrobbler_notice_is_error, false, 5000);
        (void)mzt_ipc_fetch_scrobblers(c);
        break;
    case REQ_SCROBBLER_TOGGLE: {
        bool server = pr.aux_key[0] != 0;
        const mzt_json *value = mzt_json_get(msg, server ? "enabled" : "offline");
        bool requested = pr.toggle_value;
        const mzt_json *id = mzt_json_get(msg, "id");
        bool matches = value && value->type == MZT_JSON_BOOL && mzt_json_bool(value, false) == requested &&
            (!server || (mzt_json_len(id) == strlen(pr.aux_key) && !strcmp(mzt_json_str(id, ""), pr.aux_key)));
        if (!matches) {
            scrobbler_switch_error(c, "Could not confirm the scrobbler setting.");
        } else if (c->scrobblers_authority == pr.aux_id) {
            apply_scrobbler_switch(s, pr.aux_key, requested);
        }
        schedule_scrobblers_refresh(c);
        break;
    }
    case REQ_SCROBBLER_THRESHOLD: {
        int confirmed_pct = 0;
        int confirmed_secs = 0;
        bool matches =
            json_parse_strict_threshold_int(mzt_json_get(msg, "scrobble_percent"), 1, 100, &confirmed_pct) &&
            json_parse_strict_threshold_int(mzt_json_get(msg, "scrobble_min_secs"), 1, 3600, &confirmed_secs) &&
            confirmed_pct == pr.req_offset && confirmed_secs == pr.req_limit;
        if (!matches) {
            scrobbler_switch_error(c, "Could not confirm the scrobble threshold setting.");
        } else if (c->scrobblers_authority == pr.aux_id) {
            apply_scrobble_threshold(s, confirmed_pct, confirmed_secs);
            ++s->scrobblers_revision;
        }
        schedule_scrobblers_refresh(c);
        break;
    }
    case REQ_SCROBBLER_MUTATE:
        /* Action replies can list affected IDs, including an empty set. */
        s->scrobble_push_rev++;
        schedule_scrobblers_refresh(c);
        copy_str(s->scrobbler_notice, sizeof(s->scrobbler_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Scrobbler updated."));
        s->scrobbler_notice_is_error = false;
        break;
    case REQ_SCROBBLER_TEST: {
        /* "ok" acknowledges the command. The result of the test is a separate field. */
        bool ok_test = mzt_json_bool(mzt_json_get(msg, "passed"), true);
        const char *mtxt = mzt_json_str(mzt_json_get(msg, "message"),
                                        ok_test ? "Connection test succeeded." : "Connection test failed.");
        const char *did = mzt_json_str(mzt_json_get(msg, "id"), pr.aux_key);
        const char *uname = mzt_json_str(mzt_json_get(msg, "username"), NULL);
        for (size_t si = 0U; si < s->scrobbler_count; ++si) {
            if (did[0] != '\0' && strcmp(s->scrobblers[si].id, did) == 0) {
                if (uname != NULL && uname[0] != '\0') {
                    copy_str(s->scrobblers[si].username, sizeof(s->scrobblers[si].username), uname);
                }
                s->scrobblers[si].authenticated = ok_test;
                copy_str(s->scrobblers[si].status_text, sizeof(s->scrobblers[si].status_text), mtxt);
                if (ok_test) s->scrobblers[si].last_error[0] = '\0';
                else copy_str(s->scrobblers[si].last_error, sizeof(s->scrobblers[si].last_error), mtxt);
                break;
            }
        }
        copy_str(s->scrobbler_notice, sizeof(s->scrobbler_notice), mtxt);
        s->scrobbler_notice_is_error = !ok_test;
        break;
    }
    case REQ_SCROBBLER_LASTFM_AUTH: {
        const char *url = mzt_json_str(mzt_json_get(msg, "url"), NULL);
        if (url == NULL || url[0] == '\0') url = mzt_json_str(mzt_json_get(msg, "auth_url"), "");
        if (url[0] != '\0') {
            copy_str(s->scrobbler_pending_auth_url, sizeof(s->scrobbler_pending_auth_url), url);
            copy_str(s->scrobbler_notice, sizeof(s->scrobbler_notice),
                     "Opened Last.fm authorization URL in browser.");
            s->scrobbler_notice_is_error = false;
        } else {
            copy_str(s->scrobbler_notice, sizeof(s->scrobbler_notice),
                     mzt_json_str(mzt_json_get(msg, "message"), "Last.fm authorization URL unavailable."));
            s->scrobbler_notice_is_error = true;
        }
        break;
    }
    case REQ_SCROBBLER_BACKFILL:
        if (mzt_json_get(msg, "backfill") != NULL) {
            apply_scrobblers_backfill_obj(s, mzt_json_get(msg, "backfill"));
        } else if (mzt_json_get(msg, "running") != NULL || mzt_json_get(msg, "service") != NULL) {
            apply_scrobblers_backfill_obj(s, msg);
        }
        s->scrobble_push_rev++;
        schedule_scrobblers_refresh(c);
        copy_str(s->scrobbler_notice, sizeof(s->scrobbler_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Backfill updated."));
        s->scrobbler_notice_is_error = false;
        break;
    case REQ_LIB_ROOTS_LIST:
        apply_lib_roots_reply(c, msg);
        break;
    case REQ_LIB_ROOTS_MUTATE:
        if (mzt_json_get(msg, "roots") != NULL) apply_lib_roots_reply(c, msg);
        else (void)mzt_ipc_library_roots_list(c);
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Source directories updated."));
        s->dialog_notice_is_error = false;
        s->dialog_notice_rev++;
        break;
    case REQ_LIB_SCAN_START: {
        bool started = mzt_json_bool(mzt_json_get(msg, "started"), true);
        if (mzt_json_get(msg, "running") != NULL) {
            s->scan_running = mzt_json_bool(mzt_json_get(msg, "running"), s->scan_running);
        }
        parse_active_jobs_fields(s, msg);
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              started
                                  ? (pr.aux_str[0] != '\0' ? pr.aux_str : "Library scan started.")
                                  : "No scan-enabled source directories."));
        s->dialog_notice_is_error = !started;
        s->dialog_notice_rev++;
        if (!started) mzt_ipc_push_notice(c, cmd_label, s->dialog_notice, "", true, false, 6000);
        break;
    }
    case REQ_AUDIO_PROFILE_STATUS:
        apply_audio_profile_reply(c, msg);
        break;
    case REQ_AUDIO_PROFILE_SET:
        apply_audio_profile_reply(c, msg);
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"), "Playback profile applied."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_AUDIO_DEVICE_MUTATE:
        apply_audio_profile_reply(c, msg);
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Audio device updated."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_PROPERTIES_PREFERENCE:
        if (pr.aux_id == c->properties_detail_serial && s->properties_details.loaded) {
            s->properties_details.favorite = strcmp(pr.aux_str, "like") == 0;
        }
        break;
    case REQ_PROPERTIES_FLAG:
        apply_properties_flag_reply(c, &pr, msg);
        break;
    case REQ_STOP_AFTER_STATUS:
        apply_stop_after_reply(c, msg);
        break;
    case REQ_ARTWORK_CACHE_STATUS:
        apply_artwork_cache_reply(c, msg);
        break;
    case REQ_ARTWORK_CACHE_MUTATE:
        if (mzt_json_get(msg, "disk_bytes") != NULL || mzt_json_get(msg, "budget_bytes") != NULL) {
            apply_artwork_cache_reply(c, msg);
        }
        (void)mzt_ipc_artwork_cache_status(c);
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Artwork cache updated."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_RADIO_PROFILE_HISTORY:
        apply_ranking_config_reply(c, msg);
        (void)mzt_ipc_radio_profiles_list(c);
        break;
    case REQ_RADIO_PROFILES_LIST:
        mzt_json_free(s->workflows[MZT_WORKFLOW_RADIO_PROFILE].data);
        s->workflows[MZT_WORKFLOW_RADIO_PROFILE].data = mzt_json_parse(raw_line, raw_len);
        s->radio_can_undo = mzt_json_bool(mzt_json_get(msg, "can_undo"), s->radio_can_undo);
        s->radio_can_redo = mzt_json_bool(mzt_json_get(msg, "can_redo"), s->radio_can_redo);
        apply_radio_status_reply(c, msg);
        break;
    case REQ_RADIO_CONFIG_SET:
        apply_radio_status_reply(c, msg);
        (void)mzt_ipc_radio_profiles_list(c);
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Radio settings updated."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_TASTE_PROFILE_STATUS:
        apply_taste_profile_reply(c, msg);
        break;
    case REQ_TASTE_PROFILE_MUTATE:
        if (mzt_json_get(msg, "exclusions") != NULL || mzt_json_get(msg, "top_artists") != NULL) {
            apply_taste_profile_reply(c, msg);
        } else {
            (void)mzt_ipc_taste_profile_status(c);
        }
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"), "Taste profile updated."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_RANKING_CONFIG_GET:
        apply_ranking_config_reply(c, msg);
        break;
    case REQ_RANKING_CONFIG_SET:
        s->search_ranking_rev++;
        s->ranking_saving = false;
        apply_ranking_config_reply(c, msg);
        s->dialog_notice_rev++;
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"), "Ranking settings saved."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_GENRE_CURATION_STATUS:
        apply_genre_curation_reply(c, msg);
        break;
    case REQ_GENRE_CURATION_MUTATE:
        if (mzt_json_get(msg, "genres") != NULL) apply_genre_curation_reply(c, msg);
        else (void)mzt_ipc_genre_curation_status(c);
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"), "Genre curation updated."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_ANALYSIS_STATUS:
        apply_analysis_status_reply(c, msg);
        break;
    case REQ_ANALYSIS_MUTATE:
        apply_analysis_status_reply(c, msg);
        (void)mzt_ipc_analysis_status(c);
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Audio analysis updated."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_SEMANTIC_STATUS:
        apply_semantic_status_reply(c, msg);
        break;
    case REQ_SEMANTIC_QUERY:
        apply_semantic_query_reply(c, msg);
        break;
    case REQ_CHECKPOINTS_LIST:
        apply_checkpoints_reply(c, msg);
        break;
    case REQ_CHECKPOINT_MUTATE:
        if (mzt_json_get(msg, "checkpoints") != NULL || mzt_json_get(msg, "recovery_folder") != NULL) {
            apply_checkpoints_reply(c, msg);
            s->recovery_saved_rev++;
        } else {
            (void)mzt_ipc_checkpoints_list(c);
        }
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Recovery state updated."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_OLDER_STATUS: {
        mzt_older_library *older = &c->st.older;
        older->present = mzt_json_bool(mzt_json_get(msg, "present"), false);
        older->removing = mzt_json_bool(mzt_json_get(msg, "removing"), false);
        older->removable = mzt_json_bool(mzt_json_get(msg, "removable"), false);
        older->bytes = mzt_json_i64(mzt_json_get(msg, "bytes"), 0);
        const mzt_json *folders = mzt_json_get(msg, "folders");
        const char *second = mzt_json_str(mzt_json_at(folders, 1U), NULL);
        const char *go_back = mzt_json_str(mzt_json_get(msg, "go_back"), "");
        copy_str(older->reason, sizeof(older->reason), mzt_json_str(mzt_json_get(msg, "reason"), ""));
        int length = snprintf(older->folders, sizeof(older->folders), "%s%s%s", mzt_json_str(mzt_json_at(folders, 0U), ""),
                 second != NULL ? " and " : "", second != NULL ? second : "");
        if (length < 0 || (size_t)length >= sizeof(older->folders)) {
            older->folders[0] = '\0';
            older->removable = false;
            copy_str(older->reason, sizeof(older->reason), "The names of its folders are too long to show, so it cannot be removed here.");
        }
        copy_str(older->go_back, sizeof(older->go_back), strlen(go_back) < sizeof(older->go_back) ? go_back : "");
        break;
    }
    case REQ_OLDER_REMOVE:
        c->st.older = (mzt_older_library){0};
        mzt_ipc_push_notice(c, "older-library-remove", "The older library was removed.", NULL, false, false, 6000);
        break;
    case REQ_LEGACY_STATUS:
        apply_legacy_adoption_reply(c, msg);
        break;
    case REQ_LEGACY_RUN:
        apply_legacy_adoption_reply(c, msg);
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"), "Legacy adoption completed."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_LINK_ROOTS_LIST:
        apply_link_roots_reply(c, msg);
        break;
    case REQ_LINK_ROOTS_APPLY:
        if (mzt_json_get(msg, "links") != NULL || mzt_json_get(msg, "roots") != NULL) {
            apply_link_roots_reply(c, msg);
        } else {
            (void)mzt_ipc_library_link_roots_list(c);
        }
        copy_str(s->dialog_notice, sizeof(s->dialog_notice),
                 mzt_json_str(mzt_json_get(msg, "message"), "Library root link applied."));
        s->dialog_notice_is_error = false;
        break;
    case REQ_PLAYLIST_EDIT:
        s->playlists_push_rev++;
        playlist_notice(c, "Playlist updated", false);
        break;
    case REQ_PLAYLIST_EXPORT:
        playlist_notice(c, "Playlist exported", false);
        break;
    case REQ_PLAYLIST_SEARCH:
        if ((uint64_t)pr.aux_id != s->playlist_search_gen) break;
        s->playlist_search_pending = false;
        s->playlist_search_count = 0U;
        const mzt_json *results = mzt_json_get(msg, "results");
        for (size_t i = 0U; i < mzt_json_len(results) && i < MZT_PLAYLIST_SEARCH_LIMIT; ++i) {
            const mzt_json *result = mzt_json_at(results, i);
            const mzt_json *track = mzt_json_get(result, "track");
            parse_track_obj(track != NULL ? track : result, (int)i, &s->playlist_search_items[s->playlist_search_count++]);
        }
        break;
    case REQ_PORTABLE_PREPARE:
        apply_portable_prepare(c, msg);
        break;
    case REQ_PORTABLE_IMPORT:
        s->portable_pending = false;
        if (!mzt_json_bool(mzt_json_get(msg, "cancelled"), false)) {
            char result[256];
            snprintf(result, sizeof(result), "Imported %lld playlists, %lld order proposals, %lld listens.",
                (long long)mzt_json_i64(mzt_json_get(msg, "playlists"), 0),
                (long long)mzt_json_i64(mzt_json_get(msg, "proposals"), 0),
                (long long)mzt_json_i64(mzt_json_get(msg, "listens"), 0));
            playlist_notice(c, mzt_json_bool(mzt_json_get(msg, "replayed"), false)
                ? "This portable document is already imported." : result, false);
            s->playlists_push_rev++;
        }
        break;
    case REQ_PORTABLE_EXPORT:
        s->portable_pending = false;
        playlist_notice(c, "Portable file exported", false);
        break;
    case REQ_PORTABLE_MATCHES: {
        s->portable_pending = false;
        const mzt_json *matches = mzt_json_get(msg, "matches");
        s->portable_match_count = 0U;
        for (size_t i = 0U; i < mzt_json_len(matches) && i < MZT_PORTABLE_MATCH_LIMIT; ++i) {
            const mzt_json *match = mzt_json_at(matches, i);
            mzt_portable_match *dest = &s->portable_matches[s->portable_match_count++];
            copy_str(dest->other, sizeof(dest->other), mzt_json_str(mzt_json_get(match, "other"), ""));
            copy_str(dest->basis, sizeof(dest->basis), mzt_json_str(mzt_json_get(match, "basis"), ""));
            copy_str(dest->label, sizeof(dest->label), mzt_json_str(mzt_json_get(match, "label"), ""));
            dest->withdraw = mzt_json_bool(mzt_json_get(match, "withdraw"), false);
        }
        break;
    }
    case REQ_PORTABLE_MATCH:
        s->portable_pending = false;
        s->portable_match_count = 0U;
        s->playlists_push_rev++;
        playlist_notice(c, "Recording match updated", false);
        break;
    case REQ_PLAYLIST_IMPORT:
        if ((uint64_t)pr.aux_id != s->playlist_import_gen) {
            break;
        }
        apply_playlist_import_reply(c, msg);
        break;
    case REQ_PLAYBACK_RESUME_STATUS:
        apply_playback_resume_reply(c, msg);
        break;
    case REQ_PLAYBACK_RESUME_APPLY: {
        const char *act = mzt_json_str(mzt_json_get(msg, "action"), "");
        if (strcasecmp(act, "settings") == 0) {
            apply_playback_resume_reply(c, msg);
        } else {
            if (mzt_json_get(msg, "save_position") != NULL || mzt_json_get(msg, "restore_state") != NULL) {
                apply_playback_resume_reply(c, msg);
            }
            s->playback_resume.available = false;
        }
        copy_str(s->playback_resume.message, sizeof(s->playback_resume.message),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Playback resume updated."));
        copy_str(s->dialog_notice, sizeof(s->dialog_notice), s->playback_resume.message);
        s->dialog_notice_is_error = false;
        s->dialog_notice_rev++;
        break;
    }
    case REQ_UI_LEGACY_SETTINGS_EXPORT:
        s->tray_always_visible =
            strcmp(mzt_json_str(mzt_json_get(mzt_json_get(msg, "settings"), "tray.alwaysVisible"), ""), "true") == 0;
        free(s->legacy_settings_json);
        s->legacy_settings_json = NULL;
        if (raw_line != NULL && raw_len > 0U) {
            s->legacy_settings_json = (char *)malloc(raw_len + 1U);
            if (s->legacy_settings_json != NULL) {
                memcpy(s->legacy_settings_json, raw_line, raw_len);
                s->legacy_settings_json[raw_len] = '\0';
            }
        }
        s->legacy_settings_loaded = true;
        break;
    case REQ_HISTORY_MUTATE:
        copy_str(s->scrobbler_notice, sizeof(s->scrobbler_notice),
                 mzt_json_str(mzt_json_get(msg, "message"),
                              pr.aux_str[0] != '\0' ? pr.aux_str : "Listening history updated."));
        s->scrobbler_notice_is_error = false;
        s->scrobble_push_rev++;
        break;
    }

    s->state_version++;
    return true;
}

mzt_ipc *mzt_ipc_create(void) {
    mzt_ipc *c = (mzt_ipc *)calloc(1U, sizeof(*c));
    if (c == NULL) return NULL;
    c->fd = -1;
    pthread_mutex_init(&c->upgrade_mutex, NULL);
    c->telemetry_fd = -1;
    c->next_request_id = 1ULL;
    uint64_t entropy = 0;
    int random_fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (random_fd >= 0) {
        ssize_t n = read(random_fd, &entropy, sizeof(entropy));
        close(random_fd);
        if (n != (ssize_t)sizeof(entropy)) entropy = 0;
    }
    static atomic_uint sequence;
    unsigned int serial = atomic_fetch_add_explicit(&sequence, 1U, memory_order_relaxed);
    if (entropy == 0) entropy = monotonic_us() ^ (uint64_t)(uintptr_t)c;
    snprintf(c->client_id, sizeof(c->client_id), "muzaiten-umber-%ld-%016llx-%x",
             (long)getpid(), (unsigned long long)entropy, serial);
    copy_str(c->actor_id, sizeof(c->actor_id), c->client_id);
    c->st.conn = MZT_CONN_DISCONNECTED;
    c->st.current_index = -1;
    c->st.queue_generated_start_index = -1;
    c->st.queue_generated_start_known = false;
    c->st.queue_autoplay_run[0] = '\0';
    c->st.current_rating = -1;
    c->st.volume_percent = 80.0;
    c->st.library_shuffle_percent = 20;
    c->st.radio_shuffle_percent = 80;
    c->st.scrobble_percent = 50;
    c->st.scrobble_min_secs = 240;
    c->st.tb_rate = 1.0;
    copy_str(c->st.playback_state, sizeof(c->st.playback_state), "Stopped");
    c->last_slice_offset = 0;
    c->last_slice_limit = 512;
    c->last_slice_around_current = true;
    copy_str(c->st.repeat_mode, sizeof(c->st.repeat_mode), "off");
    copy_str(c->st.shuffle_mode, sizeof(c->st.shuffle_mode), "off");
    copy_str(c->st.files_mode, sizeof(c->st.files_mode), "library");
    copy_str(c->st.ext_destination, sizeof(c->st.ext_destination), "home");
    c->st.playback_resume.save_position = true;
    c->st.playback_resume.restore_state = true;
    c->st.audio_profile.shared_software_volume = true;
    set_default_scan_excluded_dirs(&c->st, false);
    set_default_queue_play_config(&c->st);
    return c;
}

void mzt_ipc_destroy(mzt_ipc *c) {
    if (c == NULL) return;
    cancel_wait(c);
    reap_runtime(c, true);
    portable_transfer_free(c->portable);
    clear_reader_queue(c);
    free(c->reader_q);
    free_backlog_requests(c);
    free(c->pending);
    if (c->fd >= 0) close(c->fd);
    telemetry_close_fd(c);
    free(c->telemetry_buf);
    free(c->rx_buf);
    if (c->tx_buf != NULL) {
        ipc_secure_zero(c->tx_buf, c->tx_cap);
        free(c->tx_buf);
    }
    free(c->st.queue_items);
    free(c->st.queue_autoplay_sources);
    free(c->st.diff_entries);
    for (size_t i = 0; i < MZT_WORKFLOW_COUNT; ++i) mzt_json_free(c->st.workflows[i].data);
    free(c->st.radio_tuner_chips);
    free(c->st.legacy_settings_json);
    free(c->st.lib_artists);
    free(c->st.lib_albums);
    free(c->st.lib_tracks);
    free(c->st.active_details.tags);
    free(c->st.active_details.comment);
    free(c->st.properties_details.tags);
    free(c->st.properties_details.comment);
    clear_search_hits(&c->st);
    free(c->st.search_items);
    free(c->st.search_hits);
    free(c->st.art_cache);
    free(c->st.art_hash);
    free(c->st.art_cid_hash);
    clear_playlists_list_stage(c);
    clear_playlist_tracks_stage(c);
    clear_pl_stage(&c->pl_prefetch);
    free(c->pl_prefetch_req_line);
    c->pl_prefetch_req_line = NULL;
    pl_lru_clear(c);
    clear_hist_prefetch(c);
    mzt_ipc_files_cache_clear(c);
    if (c->files != NULL) free(c->files->cached);
    free(c->files);
    c->files = NULL;
    free_playlists_fields(&c->st);
    free(c->st.playlists);
    free(c->st.snapshots);
    free_playlist_track_candidates(&c->st);
    free(c->st.playlist_tracks);
    free(c->st.playlist_search_items);
    free(c->st.snapshot_tracks);
    free(c->st.files_roots);
    free(c->st.files_entries);
    free(c->st.history_rows);
    free(c->st.scrobblers);
    free(c->st.lib_roots);
    free(c->st.scan_excluded_dirs);
    free(c->st.audio_profile.devices);
    free(c->st.radio_cfg.profiles);
    free(c->st.taste_profile.top_artists);
    free(c->st.taste_profile.top_genres);
    free(c->st.taste_profile.top_tracks);
    free(c->st.taste_profile.exclusions);
    free(c->st.taste_profile.seeds);
    mzt_search_ranking_clear(&c->st.ranking);
    free(c->st.genres);
    free(c->st.genre_aliases);
    free(c->st.semantic.results);
    free(c->st.checkpoints);
    free(c->st.radio_reasons);
    for (size_t i = 0U; i < MZT_READ_SCOPE_COUNT; ++i) {
        free(c->read_retry[i].line);
        free(c->read_base[i]);
    }
    free(c->st.link_roots);
    clear_playlist_import_entries(&c->st.playlist_import);
    free(c->st.playlist_import.entries);
    free_extensions_array(&c->st);
    free(c->st.extensions);
    mzt_catalogue_discard(&c->catalogue);
    free(c->st.ext_accounts);
    free(c->st.ext_items);
    free_ext_sections(&c->st);
    free(c->st.ext_actions);
    free(c->st.ext_signin.choices);
    free(c->st.diag_clients);
    free(c);
}

bool mzt_ipc_connect(mzt_ipc *c, const char *socket_path) {
    if (c == NULL || socket_path == NULL || socket_path[0] == '\0') return false;
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    c->shutting_down = false;
    clear_detail_owners(c);
    c->st.is_playing = false;
    c->st.playback_state[0] = '\0';
    c->st.current_path[0] = '\0';
    copy_str(c->st.socket_path, sizeof(c->st.socket_path), socket_path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        snprintf(c->st.last_error, sizeof(c->st.last_error), "socket(): %s", strerror(errno));
        c->st.conn = MZT_CONN_ERROR;
        return false;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(socket_path) >= sizeof(addr.sun_path)) {
        snprintf(c->st.last_error, sizeof(c->st.last_error),
                 "IPC socket path exceeds the %zu-byte Unix socket limit (%zu bytes)",
                 sizeof(addr.sun_path) - 1U, strlen(socket_path));
        close(fd);
        c->st.conn = MZT_CONN_ERROR;
        return false;
    }
    copy_str(addr.sun_path, sizeof(addr.sun_path), socket_path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        snprintf(c->st.last_error, sizeof(c->st.last_error), "connect(%s): %s", socket_path, strerror(errno));
        close(fd);
        c->st.conn = MZT_CONN_ERROR;
        return false;
    }

    return mzt_ipc_attach_socket(c, fd);
}

bool mzt_ipc_attach_socket(mzt_ipc *c, int fd) {
    if (c == NULL || fd < 0) {
        if (fd >= 0) close(fd);
        return false;
    }
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    c->shutting_down = false;
    clear_detail_owners(c);
    c->st.current_navigation = (mzt_track_navigation){0};
    c->st.ext_track_link_pending = false;
    ++c->ext_accounts_seq;
    ++c->ext_settings_seq;
    c->ext_settings_req_ext[0] = '\0';
    {
        uint64_t next_ser = c->st.ext_settings.serial + 1U;
        memset(&c->st.ext_settings, 0, sizeof(c->st.ext_settings));
        c->st.ext_settings.serial = next_ser;
    }
    mzt_catalogue_reset(&c->catalogue, &c->st);
    c->st.ext_route_closed_err = false;
    c->st.ext_route_open = false;
    c->st.ext_route_reopen_attempts = 0;
    c->st.ext_loading = false;
    c->st.ext_quiet_refresh = false;
    c->ext_reopen_replay = false;
    c->ext_reopen_preserve_view = false;
    c->ext_reopen_detail = (mzt_entity_link){0};
    c->ext_reopen_query[0] = '\0';
    ++c->st.ext_content_id;
    c->st.ext_in_detail = false;
    c->st.ext_route_id[0] = '\0';
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        c->st.conn = MZT_CONN_ERROR;
        return false;
    }
    c->fd = fd;
    for (size_t i = 0; i < MZT_WORKFLOW_COUNT; ++i) {
        mzt_json_free(c->st.workflows[i].data);
        c->st.workflows[i] = (mzt_workflow_reply){.serial = c->st.workflows[i].serial + 1U};
    }
    c->st.queue_observed_id[0] = 0;
    c->st.portable_annotations = false;
    c->st.scan_power[0] = 0;
    c->st.scan_show_placeholders = false;
    c->st.scan_excluded_dirs_loaded = false;
    set_default_scan_excluded_dirs(&c->st, false);
    set_default_queue_play_config(&c->st);
    c->st.scan_pending_fill_count = 0;
    c->st.scan_fill_paused = false;
    c->st.scan_settling = false;
    c->st.queue_generated_start_index = -1;
    c->st.queue_generated_start_known = false;
    c->st.queue_autoplay_run[0] = '\0';
    c->st.connection_generation++;
    c->st.ext_storage_reported = false;
    c->st.ext_storage_ready = false;
    c->st.ext_storage_error[0] = 0;
    c->st.files_read = MZT_READ_IDLE;
    c->st.files_loaded = c->st.files_roots_loaded = false;
    c->st.files_entry_count = c->st.files_root_count = 0U;
    c->st.lib_tracks_received = false;
    c->st.lib_album_revision = 0;
    c->st.playlist_list_revision = 0;
    clear_visible_playlist_tracks(c);
    clear_pl_stage(&c->pl_tracks);
    clear_pl_stage(&c->pl_prefetch);
    free(c->pl_prefetch_req_line);
    c->pl_prefetch_req_line = NULL;
    c->pl_prefetch_inflight = false;
    c->pl_prefetch_adopted = false;
    pl_lru_clear(c);
    clear_hist_prefetch(c);
    mzt_ipc_files_cache_clear(c);
    c->ext_disk_prefetched = false;
    c->ext_open_preserve_disk_prefetch = false;
    c->ext_disk_prefetch_id[0] = '\0';
    c->ext_disk_prefetch_dest[0] = '\0';
    c->ext_disk_prefetch_conn[0] = '\0';
    c->ext_disk_prefetch_gen = 0ULL;
    c->st.playlists_loaded = false;
    c->st.playlist_editions = false;
    c->st.store_generation[0] = 0;
    c->st.hello_done = false;
    c->st.protocol_version = 0;
    c->st.history_loaded = false;
    c->st.history_count = 0U;
    c->st.history_has_more = false;
    c->st.history_read = MZT_READ_IDLE;
    c->st.history_stats_read = MZT_READ_IDLE;
    c->st.history_stats_summary[0] = '\0';
    c->scrobblers_refresh_serial = 0;
    c->scrobblers_refresh_needed = false;
    interrupt_pending_actions(c);
    c->st.scrobblers_offline = false;
    c->st.scrobblers_offline_known = false;
    c->st.scrobble_percent = 50;
    c->st.scrobble_min_secs = 240;
    c->st.scrobble_threshold_pending = false;
    c->st.scrobble_threshold_unsupported = false;
    c->st.scrobblers_read = MZT_READ_IDLE;
    c->st.scrobblers_loaded = false;
    c->st.scrobbler_removal_pending = false;
    c->st.ranking_saving = false;
    c->st.artwork_budget_saving = false;
    c->st.resume_saving = false;
    c->st.analysis_status_pending = false;
    c->st.search_status_requested = false;
    c->st.search_index_state[0] = '\0';
    c->st.track_flags_ready = false;
    c->st.scrobbler_count = 0U;
    c->st.scrobbler_backfill = (mzt_scrobbler_backfill){0};
    c->st.conn = MZT_CONN_CONNECTED;
    c->handshake_deadline_ms = 0;
    c->st.last_error[0] = '\0';
    c->st.subscribed = false;
    c->st.startup_reply_invalid = false;
    c->st.initial_status_done = false;
    /* Every runtime numbers its notices from one. */
    c->st.last_runtime_notice_id = 0ULL;
    if (c->spawned_runtime_pid > 0) {
        /* A concurrent profile owner may have won the socket. */
        struct ucred peer;
        socklen_t size = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 ||
            peer.pid != c->spawned_runtime_pid) reap_runtime(c, true);
    }
    if (c->portable != NULL) {
        portable_transfer_free(c->portable);
        c->portable = NULL;
    }
    c->st.portable_pending = false;
    clear_reader_queue(c);
    clear_pending_requests(c);
    /* The answer to a song search went away with the old connection. */
    c->st.playlist_search_pending = false;
    c->st.play_next_boundary_known = false;
    c->st.dsd_prompt_id = 0ULL;
    c->st.dsd_deadline_ms = 0;
    c->st.stop_after_active = false;
    c->st.stop_after_loaded = false;
    c->st.stop_after_deadline_ms = 0.0;
    c->st.output_warning[0] = '\0';
    c->st.stalled_occurrence_id[0] = '\0';
    c->st.stall_message[0] = '\0';
    free(c->st.radio_reasons);
    c->st.radio_reasons = NULL;
    c->st.radio_reason_count = 0U;
    for (size_t i = 0U; i < MZT_READ_SCOPE_COUNT; ++i) {
        free(c->read_base[i]);
        c->read_base[i] = NULL;
        free(c->read_retry[i].line);
        c->read_retry[i] = (queued_reader_req){0};
        c->st.read_failures[i] = (mzt_read_failure){0};
        c->read_request_id[i] = 0ULL;
    }
    c->st.multiplexed_requests = false;
    c->st.hello_done = false;
    c->st.initial_queue_done = false;
    c->st.queue_more_pending = c->st.dynamic_queue_loading = false;
    c->st.dynamic_queue_has_more = c->st.queue_can_generate = false;
    c->st.queue_continuation_kind[0] = c->st.queue_session_id[0] = '\0';
    c->st.queue_autoplay_source[0] = '\0';
    c->st.queue_autoplay_source_id[0] = '\0';
    c->st.queue_autoplay_label[0] = '\0';
    c->st.queue_autoplay_reason[0] = '\0';
    c->st.queue_autoplay_source_count = 0U;
    c->st.queue_autoplay_run[0] = '\0';
    memset(&c->st.queue_radio_start, 0, sizeof(c->st.queue_radio_start));
    c->st.radio_start_since_ms = 0.0;
    c->art_inflight = 0;
    c->art_current_inflight = 0;
    c->st.art_sync_unsupported = false;
    ++c->st.art_sync_epoch;
    for (size_t i = 0U; i < c->st.art_cache_count; ++i) {
        mzt_art_entry *e = &c->st.art_cache[i];
        if (e->status == MZT_ART_PENDING) {
            e->status = e->path[0] != '\0' ? MZT_ART_READY : MZT_ART_NONE;
            e->damage_checked = false;
            e->needs_recheck = true;
            e->pending_since_ms = 0.0;
        } else if (e->status == MZT_ART_TRANSIENT_MISS) {
            e->transient_retries = 0U;
            e->next_retry_ms = 0.0;
        }
    }
    c->st.current_artwork_needs_recheck = true;
    c->queue_slice_inflight = false;
    c->st.lib_artists_loading = false;
    c->st.lib_albums_loading = false;
    c->st.lib_tracks_loading = false;
    scrub_tx_secret(c);
    c->rx_len = 0U;
    c->tx_len = 0U;
    c->tx_off = 0U;

    /* Handshake + v2 domain subscription + initial snapshot (pipelined over AF_UNIX). */
    char hello[240];
    snprintf(hello, sizeof(hello),
             "{\"command\":\"hello\",\"args\":{\"client_id\":\"%s\","
             "\"actor_id\":\"%s\",\"access_tier\":\"admin\",\"interactive\":true}}", c->client_id, c->actor_id);
    send_json_line(c, hello, REQ_HELLO, 0, 0);
    send_json_line(c,
        "{\"command\":\"subscribe\",\"args\":{\"domains\":["
        "\"queue\",\"playback\",\"milestones\",\"prompts\",\"notices\","
        "\"library\",\"search\",\"artwork\",\"playlists\","
        "\"scrobble\",\"extensions\",\"radio\",\"telemetry\"]}}",
        REQ_SUBSCRIBE, 0, 0);
    mzt_ipc_fetch_status(c);
    mzt_ipc_fetch_queue(c, 0, 512, true);
    mzt_ipc_fetch_diagnostics(c);
    refetch_followed_pages(c);
    c->st.state_version++;
    return true;
}

void mzt_ipc_smoke_advance_expiry(mzt_ipc *c, double ms) {
    c->smoke_expiry_ms = ms;
}

bool mzt_ipc_attach_smoke_socket(mzt_ipc *c, int fd) {
    if (c == NULL || c->fd >= 0 || fd < 0) return false;
    return mzt_ipc_attach_socket(c, fd);
}

void mzt_ipc_load_demo_fixture(mzt_ipc *c) {
    if (c == NULL) return;
    clear_detail_owners(c);
    static const struct {
        const char *title;
        const char *artist;
        const char *album;
        double dur;
    } fixture[] = {
        {"So What", "Miles Davis", "Kind of Blue", 562.0},
        {"Freddie Freeloader", "Miles Davis", "Kind of Blue", 589.0},
        {"Blue in Green", "Miles Davis", "Kind of Blue", 337.0},
        {"All Blues", "Miles Davis", "Kind of Blue", 693.0},
        {"Flamenco Sketches", "Miles Davis", "Kind of Blue", 566.0},
        {"Naima", "John Coltrane", "Giant Steps", 261.0},
        {"Giant Steps", "John Coltrane", "Giant Steps", 283.0},
        {"Cousin Mary", "John Coltrane", "Giant Steps", 345.0},
        {"Countdown", "John Coltrane", "Giant Steps", 141.0},
        {"Take Five", "Dave Brubeck Quartet", "Time Out", 324.0},
        {"Blue Rondo a la Turk", "Dave Brubeck Quartet", "Time Out", 404.0},
        {"Strange Meadow Lark", "Dave Brubeck Quartet", "Time Out", 442.0},
        {"Autumn Leaves", "Cannonball Adderley", "Somethin' Else", 659.0},
        {"Love for Sale", "Cannonball Adderley", "Somethin' Else", 422.0},
        {"Maiden Voyage", "Herbie Hancock", "Maiden Voyage", 473.0},
        {"Dolphin Dance", "Herbie Hancock", "Maiden Voyage", 556.0},
        {"Waltz for Debby", "Bill Evans Trio", "Waltz for Debby", 418.0},
        {"My Foolish Heart", "Bill Evans Trio", "Waltz for Debby", 296.0},
        {"Moanin'", "Art Blakey & The Jazz Messengers", "Moanin'", 575.0},
        {"Along Came Betty", "Art Blakey & The Jazz Messengers", "Moanin'", 371.0},
        {"Stolen Moments", "Oliver Nelson", "The Blues and the Abstract Truth", 527.0},
        {"Hoe-Down", "Oliver Nelson", "The Blues and the Abstract Truth", 281.0},
        {"In a Sentimental Mood", "Duke Ellington & John Coltrane", "Duke Ellington & John Coltrane", 256.0},
        {"Take the Coltrane", "Duke Ellington & John Coltrane", "Duke Ellington & John Coltrane", 284.0},
    };
    const size_t n = sizeof(fixture) / sizeof(fixture[0]);
    mzt_ipc_state *s = &c->st;
    s->conn = MZT_CONN_DEMO;
    s->scrobbler_toggles_pending = 0;
    s->scrobblers_offline = false;
    s->scrobblers_offline_known = true;
    s->protocol_version = 2;
    copy_str(s->socket_path, sizeof(s->socket_path), "demo://fixture");
    copy_str(s->store_generation, sizeof(s->store_generation), "demo-gen-01a");
    s->portable_annotations = true;
    copy_str(s->access_tier, sizeof(s->access_tier), "admin");
    s->hello_done = true;
    s->subscribed = true;
    s->initial_status_done = true;
    s->initial_queue_done = true;
    s->server_sliced_queue = true;
    s->incarnation = 1U;
    s->queue_revision = 42U;
    s->effect_watermark = 108U;
    s->acked_watermark = 108U;
    copy_str(s->playback_state, sizeof(s->playback_state), "Playing");
    s->is_playing = true;
    s->current_index = 2;
    s->elapsed_sec = 118.4;
    s->duration_sec = fixture[2].dur;
    s->has_timebase = false;
    s->volume_percent = 78.0;
    copy_str(s->repeat_mode, sizeof(s->repeat_mode), "off");
    copy_str(s->shuffle_mode, sizeof(s->shuffle_mode), "off");
    copy_str(s->output_route, sizeof(s->output_route), "system");
    copy_str(s->output_transport, sizeof(s->output_transport), "pipewire");
    copy_str(s->play_instance_id, sizeof(s->play_instance_id), "pi-demo-0003");
    copy_str(s->play_instance_state, sizeof(s->play_instance_state), "audible");

    free(s->queue_items);
    s->queue_items = (mzt_track *)calloc(n, sizeof(mzt_track));
    s->queue_cap = n;
    s->queue_count = n;
    s->queue_slice_offset = 0;
    s->queue_total = (int)n;
    s->queue_generated_start_index = -1;
    s->queue_generated_start_known = false;
    s->queue_autoplay_run[0] = '\0';
    for (size_t i = 0; i < n; ++i) {
        s->queue_items[i].index = (int)i;
        s->queue_items[i].navigation.local_library = true;
        s->queue_items[i].effective_rating = -1;
        copy_str(s->queue_items[i].title, sizeof(s->queue_items[i].title), fixture[i].title);
        copy_str(s->queue_items[i].artist, sizeof(s->queue_items[i].artist), fixture[i].artist);
        copy_str(s->queue_items[i].album, sizeof(s->queue_items[i].album), fixture[i].album);
        copy_str(s->queue_items[i].album_artist, sizeof(s->queue_items[i].album_artist), fixture[i].artist);
        snprintf(s->queue_items[i].path, sizeof(s->queue_items[i].path), "/music/%02zu.flac", i + 1U);
        snprintf(s->queue_items[i].occurrence_id, sizeof(s->queue_items[i].occurrence_id), "occ-demo-%04zu", i + 1U);
        s->queue_items[i].duration_sec = fixture[i].dur;
        copy_str(s->queue_items[i].codec, sizeof(s->queue_items[i].codec), "FLAC");
        s->queue_items[i].bitrate_kbps = 960;
        s->queue_items[i].file_size = 28400000;
    }
    s->current_navigation.local_library = true;
    copy_str(s->current_title, sizeof(s->current_title), s->queue_items[2].title);
    copy_str(s->current_artist, sizeof(s->current_artist), s->queue_items[2].artist);
    copy_str(s->current_album, sizeof(s->current_album), s->queue_items[2].album);
    copy_str(s->current_path, sizeof(s->current_path), s->queue_items[2].path);
    copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), s->queue_items[2].occurrence_id);

    s->diag_connected_clients = 2;
    s->diag_subscribed_clients = 2;
    s->diag_slow_clients = 0;
    s->diag_dropped_deltas = 0;
    s->diag_rebase_transitions = 0;
    s->diag_dedup_entries = 14;
    s->diag_dedup_bytes = 6420;
    if (s->diag_client_cap < 2U) {
        mzt_diag_client *nc = (mzt_diag_client *)realloc(s->diag_clients, 4U * sizeof(*nc));
        if (nc != NULL) {
            s->diag_clients = nc;
            s->diag_client_cap = 4U;
        }
    }
    if (s->diag_clients != NULL && s->diag_client_cap >= 2U) {
        memset(s->diag_clients, 0, 2U * sizeof(s->diag_clients[0]));
        s->diag_client_count = 2U;
        copy_str(s->diag_clients[0].client_id, sizeof(s->diag_clients[0].client_id), c->client_id);
        copy_str(s->diag_clients[0].actor_id, sizeof(s->diag_clients[0].actor_id), c->actor_id);
        copy_str(s->diag_clients[0].tier, sizeof(s->diag_clients[0].tier), "admin");
        s->diag_clients[0].subscribed = true;
        s->diag_clients[0].ack_revision = 108U;
        s->diag_clients[0].peak_outbound_bytes = 4280U;
        copy_str(s->diag_clients[1].client_id, sizeof(s->diag_clients[1].client_id), "muzaiten-ctl");
        copy_str(s->diag_clients[1].actor_id, sizeof(s->diag_clients[1].actor_id), "cli-operator");
        copy_str(s->diag_clients[1].tier, sizeof(s->diag_clients[1].tier), "semantic");
        s->diag_clients[1].subscribed = true;
        s->diag_clients[1].ack_revision = 108U;
        s->diag_clients[1].peak_outbound_bytes = 1240U;
    } else {
        s->diag_client_count = 0U;
    }

    /* Realistic demo fixture for scrobblers and runtime dialogs (zero fake demo-status strings). */
    s->scrobble_percent = 50;
    s->scrobble_min_secs = 240;
    s->scrobble_threshold_pending = false;
    s->scrobble_threshold_unsupported = false;
    if (s->scrobbler_cap < 3U) {
        mzt_scrobbler_dest *ns = (mzt_scrobbler_dest *)realloc(s->scrobblers, 4U * sizeof(*ns));
        if (ns != NULL) {
            s->scrobblers = ns;
            s->scrobbler_cap = 4U;
        }
    }
    if (s->scrobblers != NULL && s->scrobbler_cap >= 3U) {
        memset(s->scrobblers, 0, 3U * sizeof(s->scrobblers[0]));
        s->scrobbler_count = 3U;
        copy_str(s->scrobblers[0].id, sizeof(s->scrobblers[0].id), "listenbrainz");
        copy_str(s->scrobblers[0].kind, sizeof(s->scrobblers[0].kind), "listenbrainz");
        copy_str(s->scrobblers[0].type, sizeof(s->scrobblers[0].type), "listenbrainz");
        copy_str(s->scrobblers[0].name, sizeof(s->scrobblers[0].name), "ListenBrainz");
        copy_str(s->scrobblers[0].endpoint, sizeof(s->scrobblers[0].endpoint), "https://api.listenbrainz.org/1");
        copy_str(s->scrobblers[0].api_root, sizeof(s->scrobblers[0].api_root), "https://api.listenbrainz.org/1");
        copy_str(s->scrobblers[0].username, sizeof(s->scrobblers[0].username), "listener");
        copy_str(s->scrobblers[0].status_text, sizeof(s->scrobblers[0].status_text), "Authenticated as listener");
        s->scrobblers[0].enabled = true;
        s->scrobblers[0].authenticated = true;
        s->scrobblers[0].token_set = true;
        s->scrobblers[0].reserved = true;
        s->scrobblers[0].queued_count = 0;
        s->scrobblers[0].pending = 0;
        s->scrobblers[0].sent = 142;

        copy_str(s->scrobblers[1].id, sizeof(s->scrobblers[1].id), "koito-local");
        copy_str(s->scrobblers[1].kind, sizeof(s->scrobblers[1].kind), "koito");
        copy_str(s->scrobblers[1].type, sizeof(s->scrobblers[1].type), "koito");
        copy_str(s->scrobblers[1].name, sizeof(s->scrobblers[1].name), "Koito");
        copy_str(s->scrobblers[1].endpoint, sizeof(s->scrobblers[1].endpoint), "https://koito.local/apis/listenbrainz/1");
        copy_str(s->scrobblers[1].api_root, sizeof(s->scrobblers[1].api_root), "https://koito.local/apis/listenbrainz/1");
        copy_str(s->scrobblers[1].username, sizeof(s->scrobblers[1].username), "studio");
        copy_str(s->scrobblers[1].status_text, sizeof(s->scrobblers[1].status_text), "Ready");
        s->scrobblers[1].enabled = true;
        s->scrobblers[1].authenticated = true;
        s->scrobblers[1].token_set = true;
        s->scrobblers[1].queued_count = 2;
        s->scrobblers[1].pending = 2;
        s->scrobblers[1].sent = 88;

        copy_str(s->scrobblers[2].id, sizeof(s->scrobblers[2].id), "lastfm");
        copy_str(s->scrobblers[2].kind, sizeof(s->scrobblers[2].kind), "lastfm");
        copy_str(s->scrobblers[2].type, sizeof(s->scrobblers[2].type), "lastfm");
        copy_str(s->scrobblers[2].name, sizeof(s->scrobblers[2].name), "Last.fm");
        copy_str(s->scrobblers[2].endpoint, sizeof(s->scrobblers[2].endpoint), "https://ws.audioscrobbler.com/2.0/");
        copy_str(s->scrobblers[2].api_root, sizeof(s->scrobblers[2].api_root), "https://ws.audioscrobbler.com/2.0/");
        copy_str(s->scrobblers[2].status_text, sizeof(s->scrobblers[2].status_text), "Not signed in");
        s->scrobblers[2].enabled = false;
        s->scrobblers[2].authenticated = false;
        s->scrobblers[2].reserved = true;
        s->scrobblers_loaded = true;
        s->scrobblers_read = MZT_READ_READY;
    }

    copy_str(s->stop_after_mode, sizeof(s->stop_after_mode), "off");
    s->stop_after_tracks = 1;
    s->stop_after_loaded = true;

    s->artwork_cache.loaded = true;
    s->artwork_cache.persistent = true;
    s->artwork_cache.disk_bytes = 48LL * 1024LL * 1024LL;
    s->artwork_cache.payload_bytes = 42LL * 1024LL * 1024LL;
    s->artwork_cache.budget_bytes = 512LL * 1024LL * 1024LL;
    s->artwork_cache.user_budget_bytes = 0LL;
    s->artwork_cache.recommended_budget_bytes = 512LL * 1024LL * 1024LL;
    s->artwork_cache.entry_count = 312;
    copy_str(s->artwork_cache.cache_dir, sizeof(s->artwork_cache.cache_dir), "/var/cache/muzaiten/artwork");

    s->audio_profile.loaded = true;
    copy_str(s->audio_profile.device_id, sizeof(s->audio_profile.device_id), "default");
    copy_str(s->audio_profile.shared_sink, sizeof(s->audio_profile.shared_sink), "auto");
    s->audio_profile.shared_endpoint[0] = '\0';
    s->audio_profile.shared_endpoint_label[0] = '\0';
    s->audio_profile.shared_endpoint_fallback = false;
    s->audio_profile.shared_software_volume = true;
    s->audio_profile.shared_allow_resample = false;
    s->audio_profile.shared_release_sink_on_pause = false;
    copy_str(s->audio_profile.direct_device, sizeof(s->audio_profile.direct_device), "hw:0");
    copy_str(s->audio_profile.direct_device_id, sizeof(s->audio_profile.direct_device_id), "alsa-usb-dac");
    copy_str(s->audio_profile.direct_device_label, sizeof(s->audio_profile.direct_device_label), "FiiO K5 Pro");
    s->audio_profile.read_ahead_mb = 64;
    s->audio_profile.auto_release_exclusive = false;
    s->audio_profile.auto_release_timeout_sec = 15;
    s->audio_profile.endpoints_supported = true;
    s->audio_profile.tooling_available = true;
    s->audio_profile.can_release_output_device = false;
    copy_str(s->audio_profile.output_status_text, sizeof(s->audio_profile.output_status_text),
             "Using PipeWire. Now playing to System managed.");
    s->audio_profile.exclusive_mode = false;
    s->audio_profile.gapless = true;
    copy_str(s->audio_profile.replaygain_mode, sizeof(s->audio_profile.replaygain_mode), "album");
    s->audio_profile.preamp_db = 0.0;
    s->audio_profile.buffer_ms = 200;
    s->audio_profile.crossfade_ms = 0;
    s->audio_profile.resample_rate = 0;
    if (s->audio_profile.device_cap < 4U) {
        mzt_audio_device *nd = (mzt_audio_device *)realloc(s->audio_profile.devices, 4U * sizeof(*nd));
        if (nd != NULL) {
            s->audio_profile.devices = nd;
            s->audio_profile.device_cap = 4U;
        }
    }
    if (s->audio_profile.devices != NULL && s->audio_profile.device_cap >= 4U) {
        memset(s->audio_profile.devices, 0, 4U * sizeof(s->audio_profile.devices[0]));
        s->audio_profile.device_count = 3U;
        copy_str(s->audio_profile.devices[0].id, sizeof(s->audio_profile.devices[0].id), "default");
        copy_str(s->audio_profile.devices[0].name, sizeof(s->audio_profile.devices[0].name), "System managed");
        copy_str(s->audio_profile.devices[0].backend, sizeof(s->audio_profile.devices[0].backend), "shared");
        s->audio_profile.devices[0].is_default = true;
        s->audio_profile.devices[0].is_direct = false;
        s->audio_profile.devices[0].active = true;
        copy_str(s->audio_profile.devices[1].id, sizeof(s->audio_profile.devices[1].id), "fiio-shared");
        copy_str(s->audio_profile.devices[1].name, sizeof(s->audio_profile.devices[1].name), "FiiO K5 Pro");
        copy_str(s->audio_profile.devices[1].backend, sizeof(s->audio_profile.devices[1].backend), "shared");
        s->audio_profile.devices[1].is_direct = false;
        copy_str(s->audio_profile.devices[2].id, sizeof(s->audio_profile.devices[2].id), "alsa-usb-dac");
        copy_str(s->audio_profile.devices[2].hw_path, sizeof(s->audio_profile.devices[2].hw_path), "hw:0");
        copy_str(s->audio_profile.devices[2].name, sizeof(s->audio_profile.devices[2].name), "FiiO K5 Pro");
        copy_str(s->audio_profile.devices[2].description, sizeof(s->audio_profile.devices[2].description), "hw:0 (held by PipeWire)");
        copy_str(s->audio_profile.devices[2].backend, sizeof(s->audio_profile.devices[2].backend), "direct");
        s->audio_profile.devices[2].is_direct = true;
        s->audio_profile.devices[2].held_by_pipewire = true;
    }

    s->radio_cfg.loaded = true;
    copy_str(s->radio_cfg.active_profile, sizeof(s->radio_cfg.active_profile), "Balanced");
    s->radio_cfg.exploration = 40;
    s->radio_cfg.batch_size = 20;
    s->radio_cfg.refill_threshold = 5;
    copy_str(s->radio_cfg.anchor_mode, sizeof(s->radio_cfg.anchor_mode), "seed");
    s->radio_cfg.adventurous = false;
    if (s->radio_cfg.profile_cap < 2U) {
        mzt_radio_profile *np = (mzt_radio_profile *)realloc(s->radio_cfg.profiles, 4U * sizeof(*np));
        if (np != NULL) {
            s->radio_cfg.profiles = np;
            s->radio_cfg.profile_cap = 4U;
        }
    }
    if (s->radio_cfg.profiles != NULL && s->radio_cfg.profile_cap >= 2U) {
        memset(s->radio_cfg.profiles, 0, 2U * sizeof(s->radio_cfg.profiles[0]));
        s->radio_cfg.profile_count = 2U;
        copy_str(s->radio_cfg.profiles[0].id, sizeof(s->radio_cfg.profiles[0].id), "balanced");
        copy_str(s->radio_cfg.profiles[0].name, sizeof(s->radio_cfg.profiles[0].name), "Balanced");
        s->radio_cfg.profiles[0].active = true;
        s->radio_cfg.profiles[0].exploration = 40;
        s->radio_cfg.profiles[0].batch_size = 20;
        s->radio_cfg.profiles[0].refill_threshold = 5;
        copy_str(s->radio_cfg.profiles[0].anchor_mode, sizeof(s->radio_cfg.profiles[0].anchor_mode), "seed");
        copy_str(s->radio_cfg.profiles[1].id, sizeof(s->radio_cfg.profiles[1].id), "discovery");
        copy_str(s->radio_cfg.profiles[1].name, sizeof(s->radio_cfg.profiles[1].name), "Discovery");
        s->radio_cfg.profiles[1].exploration = 75;
        s->radio_cfg.profiles[1].batch_size = 25;
        s->radio_cfg.profiles[1].refill_threshold = 8;
        copy_str(s->radio_cfg.profiles[1].anchor_mode, sizeof(s->radio_cfg.profiles[1].anchor_mode), "taste");
        s->radio_cfg.profiles[1].adventurous = true;
    }

    set_default_scan_excluded_dirs(s, true);
    set_default_queue_play_config(s);
    mzt_ipc_ensure_active_details(c);
    s->state_version++;
}

void mzt_ipc_load_bench_fixture(mzt_ipc *c) {
    if (c == NULL) return;
    mzt_ipc_load_demo_fixture(c);
    mzt_ipc_state *s = &c->st;

    s->conn = MZT_CONN_CONNECTED;
    s->protocol_version = 2;
    copy_str(s->socket_path, sizeof(s->socket_path), "bench://fixture");

    /* 2,500 artists */
    const size_t n_artists = 2500U;
    free(s->lib_artists);
    s->lib_artists = (mzt_lib_artist *)calloc(n_artists, sizeof(*s->lib_artists));
    s->lib_artist_cap = s->lib_artists != NULL ? n_artists : 0U;
    s->lib_artist_count = s->lib_artist_cap;
    s->lib_artist_total = (int)s->lib_artist_count;
    for (size_t i = 0U; i < s->lib_artist_count; ++i) {
        s->lib_artists[i].id = (int64_t)(i + 1U);
        snprintf(s->lib_artists[i].name, sizeof(s->lib_artists[i].name), "Ensemble Artist %04zu", i + 1U);
        snprintf(s->lib_artists[i].selection_key, sizeof(s->lib_artists[i].selection_key), "artist-%04zu", i + 1U);
        snprintf(s->lib_artists[i].sort_name, sizeof(s->lib_artists[i].sort_name), "Ensemble Artist %04zu", i + 1U);
        s->lib_artists[i].album_count = (int)(1U + (i % 7U));
    }
    s->lib_artists_loaded = true;

    /* 600 albums */
    const size_t n_albums = 600U;
    free(s->lib_albums);
    s->lib_albums = (mzt_lib_album *)calloc(n_albums, sizeof(*s->lib_albums));
    s->lib_album_cap = s->lib_albums != NULL ? n_albums : 0U;
    s->lib_album_count = s->lib_album_cap;
    s->lib_album_total = (int)s->lib_album_count;
    for (size_t i = 0U; i < s->lib_album_count; ++i) {
        s->lib_albums[i].id = (int64_t)(i + 1U);
        snprintf(s->lib_albums[i].title, sizeof(s->lib_albums[i].title), "Studio Recording Vol. %03zu", i + 1U);
        snprintf(s->lib_albums[i].selection_key, sizeof(s->lib_albums[i].selection_key), "album-%03zu", i + 1U);
        snprintf(s->lib_albums[i].album_artist, sizeof(s->lib_albums[i].album_artist),
                 "Ensemble Artist %04zu", (i % n_artists) + 1U);
        snprintf(s->lib_albums[i].date, sizeof(s->lib_albums[i].date), "%04u-%02u-15",
                 (unsigned)(1960U + (i % 65U)), (unsigned)(1U + (i % 12U)));
        snprintf(s->lib_albums[i].representative_path, sizeof(s->lib_albums[i].representative_path),
                 "/bench/music/alb%03zu/01.flac", i + 1U);
        s->lib_albums[i].track_count = 10;
        s->lib_albums[i].effective_rating = (int)(20U + (i % 5U) * 20U);
        s->lib_albums[i].average_rating = s->lib_albums[i].effective_rating;
    }
    s->lib_albums_loaded = true;

    /* 1,500 tracks */
    const size_t n_tracks = 1500U;
    free(s->lib_tracks);
    s->lib_tracks = (mzt_track *)calloc(n_tracks, sizeof(*s->lib_tracks));
    s->lib_track_cap = s->lib_tracks != NULL ? n_tracks : 0U;
    s->lib_track_count = s->lib_track_cap;
    s->lib_track_total = (int)s->lib_track_count;
    for (size_t i = 0U; i < s->lib_track_count; ++i) {
        size_t alb = i % n_albums;
        size_t art = alb % n_artists;
        mzt_track *tr = &s->lib_tracks[i];
        tr->index = (int)i;
        tr->track_number = (int)((i % 12U) + 1U);
        snprintf(tr->title, sizeof(tr->title), "Session Movement No. %04zu (Live Take)", i + 1U);
        snprintf(tr->artist, sizeof(tr->artist), "Ensemble Artist %04zu", art + 1U);
        snprintf(tr->album_artist, sizeof(tr->album_artist), "Ensemble Artist %04zu", art + 1U);
        snprintf(tr->album, sizeof(tr->album), "Studio Recording Vol. %03zu", alb + 1U);
        snprintf(tr->date, sizeof(tr->date), "%04u-%02u-15",
                 (unsigned)(1960U + (alb % 65U)), (unsigned)(1U + (alb % 12U)));
        snprintf(tr->path, sizeof(tr->path), "/bench/music/alb%03zu/%02u - movement.flac",
                 alb + 1U, (unsigned)((i % 12U) + 1U));
        snprintf(tr->occurrence_id, sizeof(tr->occurrence_id), "occ-bench-%04zu", i + 1U);
        copy_str(tr->codec, sizeof(tr->codec), "FLAC");
        tr->sample_rate_hz = 96000;
        tr->bit_depth = 24;
        tr->bitrate_kbps = 2850;
        tr->duration_sec = 180.0 + (double)(i % 340U);
        tr->effective_rating = (int)((i % 6U) * 20U);
    }
    s->lib_tracks_loaded = true;

    /* 120 queue items */
    const size_t n_queue = 120U;
    free(s->queue_items);
    s->queue_items = (mzt_track *)calloc(n_queue, sizeof(*s->queue_items));
    s->queue_cap = s->queue_items != NULL ? n_queue : 0U;
    s->queue_count = s->queue_cap;
    bind_queue_slice(s, s->queue_revision);
    s->queue_slice_offset = 0;
    s->queue_total = (int)s->queue_count;
    s->queue_generated_start_index = -1;
    s->queue_generated_start_known = false;
    s->queue_autoplay_run[0] = '\0';
    for (size_t i = 0U; i < s->queue_count && i < s->lib_track_count; ++i) {
        s->queue_items[i] = s->lib_tracks[i];
        s->queue_items[i].navigation.local_library = true;
        s->queue_items[i].index = (int)i;
    }
    if (s->queue_count > 2U) {
        copy_str(s->current_title, sizeof(s->current_title), s->queue_items[2].title);
        copy_str(s->current_artist, sizeof(s->current_artist), s->queue_items[2].artist);
        copy_str(s->current_album, sizeof(s->current_album), s->queue_items[2].album);
        copy_str(s->current_path, sizeof(s->current_path), s->queue_items[2].path);
        copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), s->queue_items[2].occurrence_id);
        s->current_index = 2;
        s->duration_sec = s->queue_items[2].duration_sec;
    }

    /* 40 playlists + 120 playlist tracks */
    const size_t n_playlists = 40U;
    free_playlists_fields(s);
    free(s->playlists);
    s->playlists = (mzt_playlist_info *)calloc(n_playlists, sizeof(*s->playlists));
    s->playlist_cap = s->playlists != NULL ? n_playlists : 0U;
    s->playlist_count = s->playlist_cap;
    for (size_t i = 0U; i < s->playlist_count; ++i) {
        s->playlists[i].id = (int64_t)(i + 1U);
        snprintf(s->playlists[i].core_id, sizeof(s->playlists[i].core_id), "pl-bench-%02zu", i + 1U);
        snprintf(s->playlists[i].name, sizeof(s->playlists[i].name), "Curated Rotation %02zu", i + 1U);
        s->playlists[i].track_count = 120;
    }
    s->playlists_loaded = true;
    s->snapshots_loaded = true;

    const size_t n_pl_tracks = 120U;
    free_playlist_track_candidates(s);
    free(s->playlist_tracks);
    s->playlist_tracks = (mzt_playlist_track *)calloc(n_pl_tracks, sizeof(*s->playlist_tracks));
    s->playlist_track_cap = s->playlist_tracks != NULL ? n_pl_tracks : 0U;
    s->playlist_track_count = s->playlist_track_cap;
    for (size_t i = 0U; i < s->playlist_track_count && i < s->lib_track_count; ++i) {
        s->playlist_tracks[i].item_id = (int64_t)(i + 1U);
        s->playlist_tracks[i].ordinal = (int)i;
        snprintf(s->playlist_tracks[i].occurrence_id, sizeof(s->playlist_tracks[i].occurrence_id),
                 "pl-occ-%04zu", i + 1U);
        s->playlist_tracks[i].track = s->lib_tracks[i];
    }

    /* 200 search hits with highlight spans */
    clear_search_hits(s);
    const size_t n_hits = 200U;
    free(s->search_hits);
    s->search_hits = (mzt_search_hit *)calloc(n_hits, sizeof(*s->search_hits));
    s->search_hit_cap = s->search_hits != NULL ? n_hits : 0U;
    s->search_hit_count = s->search_hit_cap;
    for (size_t i = 0U; i < s->search_hit_count && i < s->lib_track_count; ++i) {
        s->search_hits[i].track = s->lib_tracks[i];
        s->search_hits[i].score = 1.0 - (double)i * 0.002;
        s->search_hits[i].title_spans = (mzt_span *)calloc(1U, sizeof(mzt_span));
        if (s->search_hits[i].title_spans != NULL) {
            s->search_hits[i].title_spans[0] = (mzt_span){8U, 16U};
            s->search_hits[i].title_span_count = 1;
        }
    }
    copy_str(s->search_query, sizeof(s->search_query), "Movement");
    s->search_indexed_tracks = 98000;
    s->search_total_matches = (int)s->search_hit_count;
    s->search_total_us = 1800;

    /* Extensions catalogue: 1 browsable extension, 8 sections, 160 items */
    free_extensions_array(s);
    free(s->extensions);
    s->extensions = NULL;
    s->extension_count = 0U;
    s->extension_cap = 0U;
    free_ext_sections(s);
    s->extensions = (mzt_ext_info *)calloc(1U, sizeof(*s->extensions));
    if (s->extensions != NULL) {
        s->extension_cap = 1U;
        s->extension_count = 1U;
        copy_str(s->extensions[0].id, sizeof(s->extensions[0].id), "example.service");
        copy_str(s->extensions[0].name, sizeof(s->extensions[0].name), "Example Service");
        copy_str(s->extensions[0].state, sizeof(s->extensions[0].state), "ready");
        s->extensions[0].enabled = true;
        s->extensions[0].connected = true;
        s->extensions[0].has_catalogue = true;
        s->extensions[0].destinations = (mzt_ext_dest *)calloc(3U, sizeof(mzt_ext_dest));
        if (s->extensions[0].destinations != NULL) {
            s->extensions[0].destination_cap = 3;
            s->extensions[0].destination_count = 3;
            copy_str(s->extensions[0].destinations[0].id, sizeof(s->extensions[0].destinations[0].id), "home");
            copy_str(s->extensions[0].destinations[0].label, sizeof(s->extensions[0].destinations[0].label), "Home");
            copy_str(s->extensions[0].destinations[1].id, sizeof(s->extensions[0].destinations[1].id), "explore");
            copy_str(s->extensions[0].destinations[1].label, sizeof(s->extensions[0].destinations[1].label), "Explore");
            copy_str(s->extensions[0].destinations[2].id, sizeof(s->extensions[0].destinations[2].id), "library");
            copy_str(s->extensions[0].destinations[2].label, sizeof(s->extensions[0].destinations[2].label), "Library");
        }
    }
    const size_t n_ext_items = 160U;
    free(s->ext_items);
    s->ext_items = (mzt_ext_item *)calloc(n_ext_items, sizeof(*s->ext_items));
    s->ext_item_cap = s->ext_items != NULL ? n_ext_items : 0U;
    s->ext_item_count = s->ext_item_cap;
    for (size_t i = 0U; i < s->ext_item_count; ++i) {
        snprintf(s->ext_items[i].title, sizeof(s->ext_items[i].title), "Catalogue Item %03zu", i + 1U);
        snprintf(s->ext_items[i].artist, sizeof(s->ext_items[i].artist), "Streaming Artist %02zu", (i % 40U) + 1U);
        snprintf(s->ext_items[i].released, sizeof(s->ext_items[i].released), "2025");
        copy_str(s->ext_items[i].kind, sizeof(s->ext_items[i].kind), "album");
        s->ext_items[i].duration_sec = 215.0 + (double)(i % 120U);
        s->ext_items[i].row_index = (int)i;
        s->ext_items[i].playable = true;
    }
    const size_t n_ext_secs = 8U;
    s->ext_sections = (mzt_ext_section *)calloc(n_ext_secs, sizeof(*s->ext_sections));
    s->ext_section_cap = s->ext_sections != NULL ? n_ext_secs : 0U;
    s->ext_section_count = s->ext_section_cap;
    for (size_t si = 0U; si < s->ext_section_count; ++si) {
        snprintf(s->ext_sections[si].title, sizeof(s->ext_sections[si].title), "Shelf %zu", si + 1U);
        s->ext_sections[si].is_list = (si % 2U == 1U);
        s->ext_sections[si].row_indices = (int *)calloc(20U, sizeof(int));
        if (s->ext_sections[si].row_indices != NULL) {
            s->ext_sections[si].row_cap = 20;
            s->ext_sections[si].row_count = 20;
            for (int k = 0; k < 20; ++k) {
                s->ext_sections[si].row_indices[k] = (int)(si * 20U + (size_t)k);
            }
        }
    }
    copy_str(s->ext_active_id, sizeof(s->ext_active_id), "example.service");
    s->extensions_loaded = true;
    clear_active_details(c);
    s->ext_route_open = true;

    set_default_scan_excluded_dirs(s, true);
    set_default_queue_play_config(s);
    mzt_ipc_ensure_active_details(c);
    s->state_version++;
}

/* Closes a request without an answer the same way as a refused one, so that no
 * page keeps loading and no control stays blocked. */
static bool refuse_unanswered(mzt_ipc *c, uint64_t req_id) {
    char line[160];
    int n = snprintf(line, sizeof(line), "{\"request_id\":%llu,\"ok\":false,\"code\":\"no-answer\","
                     "\"error\":\"The player did not answer in time. Check the result before trying again.\"}",
                     (unsigned long long)req_id);
    if (n <= 0 || (size_t)n >= sizeof(line)) return false;
    mzt_json *msg = mzt_json_parse(line, (size_t)n);
    if (msg == NULL) return false;
    bool changed = handle_message(c, msg, line, (size_t)n);
    mzt_json_free(msg);
    return changed;
}

bool mzt_ipc_poll(mzt_ipc *c, int timeout_ms) {
    if (c == NULL) return false;
    if (c->starting) {
        if (atomic_exchange(&c->upgrade_changed, false)) {
            pthread_mutex_lock(&c->upgrade_mutex);
            set_upgrade(c, &c->upgrade_seen);
            pthread_mutex_unlock(&c->upgrade_mutex);
            return true;
        }
        if (!atomic_load(&c->start_done)) return false;
        pthread_join(c->starter, NULL);
        c->starting = false;
        /* The player that opens a library repeats how an upgrade ended. */
        if (c->st.upgrade.state[0]) set_upgrade(c, &(mzt_library_upgrade){0});
        if (c->watching) {
            c->watching = false;
            if (!c->available || !mzt_ipc_connect(c, c->runtime_socket)) c->st.conn = MZT_CONN_DISCONNECTED;
            return true;
        }
        if (!c->available || !mzt_ipc_connect(c, c->runtime_socket)) {
            if (!c->available) copy_str(c->st.last_error, sizeof(c->st.last_error),
                                         c->start_failed ? "runtime exited before startup" : "runtime timed out");
            fprintf(stderr, "muzaiten-umber: auto-spawn warning: %s\n", c->st.last_error);
            c->st.conn = MZT_CONN_ERROR;
        }
        return true;
    }
    bool changed = finish_portable_stage(c);
    if (c->fd < 0) return changed;

    /* Another window may have asked for the removal, and only that one hears its end. */
    if (c->st.older.removing && ipc_now_ms() - c->older_asked_ms > 1000.0) {
        c->older_asked_ms = ipc_now_ms();
        (void)send_json_line(c, "{\"command\":\"older-library-status\",\"args\":{}}", REQ_OLDER_STATUS, 0, 0);
    }
    flush_tx(c);
    if (c->fd < 0) return true;

    struct pollfd pfd;
    pfd.fd = c->fd;
    pfd.events = POLLIN | ((c->tx_off < c->tx_len) ? POLLOUT : 0);
    pfd.revents = 0;

    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) return changed;

    if (pr > 0) {
        if ((pfd.revents & POLLOUT) != 0) {
            flush_tx(c);
            if (c->fd < 0) return true;
        }

        if ((pfd.revents & (POLLIN | POLLHUP)) != 0) {
            enum {
                MZT_IPC_RX_MAX_BYTES = 64U * 1024U * 1024U,
                MZT_IPC_RX_SHRINK_THRESHOLD = 262144U,
                MZT_IPC_RX_SHRINK_TARGET = 65536U,
            };
            bool peer_closed = false;
            mzt_conn_state close_state = MZT_CONN_DISCONNECTED;
            for (;;) {
                if (c->rx_len >= MZT_IPC_RX_MAX_BYTES) {
                    snprintf(c->st.last_error, sizeof(c->st.last_error),
                             "IPC frame exceeded maximum size");
                    disconnect_cleanup(c, MZT_CONN_ERROR);
                    changed = true;
                    break;
                }
                if (c->rx_len + 16384U > c->rx_cap && c->rx_cap < MZT_IPC_RX_MAX_BYTES) {
                    size_t ncap = c->rx_cap == 0U ? 32768U : c->rx_cap * 2U;
                    if (ncap > MZT_IPC_RX_MAX_BYTES) ncap = MZT_IPC_RX_MAX_BYTES;
                    char *nb = (char *)realloc(c->rx_buf, ncap);
                    if (nb == NULL) break;
                    c->rx_buf = nb;
                    c->rx_cap = ncap;
                }
                size_t room = c->rx_cap - c->rx_len;
                if (room == 0U) break;
                ssize_t n = read(c->fd, c->rx_buf + c->rx_len, room);
                if (n > 0) {
                    c->rx_len += (size_t)n;
                } else if (n == 0) {
                    snprintf(c->st.last_error, sizeof(c->st.last_error), "IPC server closed connection");
                    peer_closed = true;
                    close_state = MZT_CONN_DISCONNECTED;
                    changed = true;
                    break;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else {
                    snprintf(c->st.last_error, sizeof(c->st.last_error), "IPC read error: %s", strerror(errno));
                    peer_closed = true;
                    close_state = MZT_CONN_ERROR;
                    changed = true;
                    break;
                }
            }

            size_t consumed = 0U;
            while (consumed < c->rx_len) {
                char *nl = (char *)memchr(c->rx_buf + consumed, '\n', c->rx_len - consumed);
                if (nl == NULL) break;
                size_t line_len = (size_t)(nl - (c->rx_buf + consumed));
                if (line_len > 0U) {
                    mzt_json *doc = mzt_json_parse(c->rx_buf + consumed, line_len);
                    if (doc != NULL) {
                        if (handle_message(c, doc, c->rx_buf + consumed, line_len)) changed = true;
                        mzt_json_free(doc);
                        /* A reply that sends the next request can meet a closed socket. The
                         * cleanup emptied the receive buffer, so its offsets no longer hold. */
                        if (c->fd < 0) return true;
                    }
                }
                consumed += line_len + 1U;
            }
            if (consumed > 0U) {
                memmove(c->rx_buf, c->rx_buf + consumed, c->rx_len - consumed);
                c->rx_len -= consumed;
            }
            if (peer_closed) {
                disconnect_cleanup(c, close_state);
            }
            if (c->rx_len == 0U && c->rx_cap > MZT_IPC_RX_SHRINK_THRESHOLD) {
                char *shrunk = (char *)realloc(c->rx_buf, MZT_IPC_RX_SHRINK_TARGET);
                if (shrunk != NULL) {
                    c->rx_buf = shrunk;
                    c->rx_cap = MZT_IPC_RX_SHRINK_TARGET;
                }
            }
        }
    }

    if (c->pending_count > 0U) {
        double now_ms = ipc_now_ms() + c->smoke_expiry_ms;
        size_t w = 0U;
        bool folder_expired = false;
        uint64_t *unanswered = NULL;
        size_t unanswered_count = 0U;
        for (size_t i = 0U; i < c->pending_count; ++i) {
            pending_req *req = &c->pending[i];
            bool is_art = (req->kind == REQ_ARTWORK_LOCAL || req->kind == REQ_ARTWORK_CURRENT ||
                           req->kind == REQ_ARTWORK_EXT || req->kind == REQ_ARTWORK_SYNC);
            double limit_ms = is_art ? 45000.0 : 120000.0;
            if (req->sent_ms > 0.0 && (now_ms - req->sent_ms) > limit_ms) {
                if (req->kind == REQ_ARTWORK_CURRENT && c->art_current_inflight > 0) c->art_current_inflight--;
                else if ((req->kind == REQ_ARTWORK_LOCAL || req->kind == REQ_ARTWORK_EXT) && c->art_inflight > 0) {
                    c->art_inflight--;
                }
                /* Whoever waits for the answer has to hear that none came. */
                if (!is_art && req->kind != REQ_FILES_FOLDER && req->kind != REQ_ACK &&
                    req->kind != REQ_REPEAT && req->kind != REQ_SHUFFLE && req->req_id != 0ULL) {
                    if (unanswered == NULL) unanswered = malloc(c->pending_count * sizeof(*unanswered));
                    if (unanswered != NULL) {
                        unanswered[unanswered_count++] = req->req_id;
                        if (w != i) c->pending[w] = *req;
                        w++;
                        continue;
                    }
                }
                if (req->kind == REQ_QUEUE) c->queue_slice_inflight = false;
                if (is_reader_req(req->kind)) c->reader_inflight = false;
                if (req->kind == REQ_FILES_FOLDER) {
                    files_fetch *f = files_fetch_by_serial(c, (uint64_t)req->aux_id);
                    if (f != NULL) {
                        f->asked_ms = now_ms;
                        files_fetch_failed(c, f, req->req_id, "The folder did not answer in time.");
                        folder_expired = true;
                    }
                }
                if (req->backlog_ids != NULL) {
                    free(req->backlog_ids);
                    req->backlog_ids = NULL;
                    if (c->st.backlog_pending > 0) c->st.backlog_pending--;
                }
                changed = true;
                continue;
            }
            if (w != i) c->pending[w] = *req;
            w++;
        }
        c->pending_count = w;
        if (folder_expired) files_fetch_pump(c);
        for (size_t i = 0U; i < unanswered_count && c->fd >= 0; ++i) {
            if (refuse_unanswered(c, unanswered[i])) changed = true;
        }
        free(unanswered);
        if (c->fd < 0) return true;
    }

    pump_reader_queue(c);
    if (c->scrobblers_refresh_needed && !c->scrobblers_refresh_serial && mzt_ipc_fetch_scrobblers(c))
        c->scrobblers_refresh_serial = c->scrobblers_serial;
    if (c->queue_refresh_needed && c->fd >= 0 && !c->queue_slice_inflight) {
        c->queue_refresh_needed = false;
        if (c->st.queue_total > 0 && c->st.queue_total <= 512) {
            mzt_ipc_fetch_queue(c, 0, 512, false);
        } else {
            mzt_ipc_fetch_queue(c, c->last_slice_offset, c->last_slice_limit, c->last_slice_around_current);
        }
    }
    flush_tx(c);
    return changed;
}

bool mzt_ipc_wait_ready(mzt_ipc *c, int timeout_ms) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    double deadline = ipc_now_ms() + (double)timeout_ms;
    while (c->fd >= 0) {
        if (c->st.hello_done && c->st.initial_status_done && c->st.initial_queue_done) {
            return true;
        }
        double rem = deadline - ipc_now_ms();
        if (rem <= 0.0) break;
        int step = rem > 25.0 ? 25 : (int)rem;
        if (step < 1) step = 1;
        mzt_ipc_poll(c, step);
    }
    return c->st.hello_done && c->st.initial_status_done && c->st.initial_queue_done;
}

bool mzt_ipc_drain(mzt_ipc *c, int timeout_ms) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    double deadline = ipc_now_ms() + (double)timeout_ms;
    while (c->fd >= 0) {
        pump_reader_queue(c);
        if (c->pending_count == 0U && c->reader_q_count == 0U && !c->queue_refresh_needed) {
            return true;
        }
        double rem = deadline - ipc_now_ms();
        if (rem <= 0.0) break;
        int step = rem > 20.0 ? 20 : (int)rem;
        if (step < 1) step = 1;
        mzt_ipc_poll(c, step);
    }
    return c->pending_count == 0U && c->reader_q_count == 0U && !c->queue_refresh_needed;
}

const mzt_ipc_state *mzt_ipc_get_state(const mzt_ipc *c) {
    return c != NULL ? &c->st : NULL;
}

bool mzt_ipc_fetch_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    return send_json_line(c, "{\"command\":\"status\",\"args\":{}}", REQ_STATUS, 0, 0);
}

bool mzt_ipc_fetch_queue(mzt_ipc *c, int offset, int limit, bool around_current) {
    if (c == NULL) return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 256;
    c->last_slice_offset = offset;
    c->last_slice_limit = limit;
    c->last_slice_around_current = around_current;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.state_version++;
        return true;
    }
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"queue\",\"args\":{\"offset\":%d,\"limit\":%d,\"around_current\":%s}}",
             offset, limit, around_current ? "true" : "false");
    if (!send_json_line_full(c, buf, REQ_QUEUE, offset, limit, (int64_t)c->st.queue_revision, NULL, NULL)) {
        return false;
    }
    c->queue_slice_inflight = true;
    c->queue_slice_req_offset = offset;
    c->queue_slice_req_limit = limit;
    c->queue_slice_req_rev = c->st.queue_revision;
    return true;
}

bool mzt_ipc_queue_window(mzt_ipc *c, int first_visible, int vis_count) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.initial_queue_done) return false;
    int total = c->st.queue_total;
    if (total <= 0) return false;
    if (first_visible < 0) first_visible = 0;
    if (first_visible >= total) first_visible = total - 1;
    if (vis_count < 1) vis_count = 1;
    int end_vis = first_visible + vis_count;
    if (end_vis > total) end_vis = total;

    int have_lo = c->st.queue_slice_offset;
    int have_hi = c->st.queue_slice_offset + (int)c->st.queue_count;
    bool current = mzt_queue_slice_current(&c->st);

    if (total <= 512) {
        if (current && have_lo == 0 && have_hi >= total) return false;
        if (c->queue_slice_inflight && c->queue_slice_req_rev == c->st.queue_revision &&
            c->queue_slice_req_offset == 0 && c->queue_slice_req_limit >= total) {
            return false;
        }
        return mzt_ipc_fetch_queue(c, 0, 512, false);
    }

    int margin = 64;
    int need_lo = first_visible - margin;
    if (need_lo < 0) need_lo = 0;
    int need_hi = end_vis + margin;
    if (need_hi > total) need_hi = total;

    if (current && have_lo <= need_lo && have_hi >= need_hi) return false;

    if (c->queue_slice_inflight && c->queue_slice_req_rev == c->st.queue_revision) {
        int req_lo = c->queue_slice_req_offset;
        int req_hi = req_lo + c->queue_slice_req_limit;
        if (req_lo <= first_visible && req_hi >= end_vis) {
            return false;
        }
    }

    int limit = vis_count * 4;
    if (limit < 256) limit = 256;
    if (limit > 1024) limit = 1024;
    int pad = (limit - vis_count) / 2;
    if (pad < margin) pad = margin;
    int off = first_visible - pad;
    if (off + limit > total) off = total - limit;
    if (off < 0) off = 0;
    return mzt_ipc_fetch_queue(c, off, limit, false);
}

bool mzt_ipc_queue_window_inflight(const mzt_ipc *c, int row) {
    if (c == NULL || row < 0) return false;
    for (size_t i = 0U; i < c->pending_count; ++i) {
        const pending_req *pr = &c->pending[i];
        if (pr->kind == REQ_QUEUE && pr->aux_id == (int64_t)c->st.queue_revision &&
            pr->req_limit > 0 && row >= pr->req_offset && row < pr->req_offset + pr->req_limit) {
            return true;
        }
    }
    return false;
}

bool mzt_ipc_fetch_diagnostics(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    return send_json_line(c, "{\"command\":\"diagnostic-status\",\"args\":{}}", REQ_DIAG, 0, 0);
}

static bool str_contains_icase(const char *hay, const char *needle) {
    if (needle == NULL || needle[0] == '\0') return true;
    if (hay == NULL) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; ++p) {
        size_t i = 0U;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

typedef struct mzt_jbuf {
    char *data;
    size_t len;
    size_t cap;
    bool failed;
} mzt_jbuf;

static void jbuf_free(mzt_jbuf *jb) {
    if (jb == NULL) return;
    free(jb->data);
    jb->data = NULL;
    jb->len = 0U;
    jb->cap = 0U;
    jb->failed = false;
}

static bool jbuf_reserve(mzt_jbuf *jb, size_t extra) {
    if (jb == NULL || jb->failed) return false;
    size_t need = jb->len + extra + 1U;
    if (need <= jb->cap) return true;
    size_t ncap = jb->cap == 0U ? 256U : jb->cap * 2U;
    while (ncap < need) ncap *= 2U;
    char *nd = (char *)realloc(jb->data, ncap);
    if (nd == NULL) {
        jb->failed = true;
        return false;
    }
    jb->data = nd;
    jb->cap = ncap;
    return true;
}

static bool jbuf_append_raw(mzt_jbuf *jb, const char *s) {
    if (s == NULL) return true;
    size_t n = strlen(s);
    if (!jbuf_reserve(jb, n)) return false;
    memcpy(jb->data + jb->len, s, n);
    jb->len += n;
    jb->data[jb->len] = '\0';
    return true;
}

static bool jbuf_append_i64(mzt_jbuf *jb, int64_t v) {
    char num[32];
    snprintf(num, sizeof(num), "%lld", (long long)v);
    return jbuf_append_raw(jb, num);
}

static bool jbuf_append_quoted(mzt_jbuf *jb, const char *s) {
    const char *src = s != NULL ? s : "";
    size_t slen = strlen(src);
    if (slen > (SIZE_MAX - 4U) / 6U) {
        jb->failed = true;
        return false;
    }
    size_t qcap = slen * 6U + 4U;
    char *q = (char *)malloc(qcap);
    if (q == NULL) {
        jb->failed = true;
        return false;
    }
    size_t qn = mzt_json_quote(src, q, qcap);
    bool ok = (qn > 0U) && jbuf_append_raw(jb, q);
    ipc_secure_zero(q, qcap);
    free(q);
    if (!ok) jb->failed = true;
    return ok;
}

bool mzt_ipc_search(mzt_ipc *c, const char *query, int limit) {
    if (c == NULL || query == NULL) return false;
    if (c->st.conn == MZT_CONN_CONNECTED && c->st.protocol_version >= 2) {
        return mzt_ipc_search_v2(c, query, c->st.search_fuzzy, 0, limit);
    }
    copy_str(c->st.search_query, sizeof(c->st.search_query), query);
    if (limit <= 0) limit = 100;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        clear_search_hits(s);
        if (s->queue_count > s->search_cap) {
            mzt_track *nt = (mzt_track *)realloc(s->search_items, s->queue_count * sizeof(*nt));
            if (nt != NULL) {
                s->search_items = nt;
                s->search_cap = s->queue_count;
            }
        }
        s->search_count = 0U;
        for (size_t i = 0; i < s->queue_count && s->search_count < s->search_cap; ++i) {
            const mzt_track *t = &s->queue_items[i];
            if (str_contains_icase(t->title, query) ||
                str_contains_icase(t->artist, query) ||
                str_contains_icase(t->album, query)) {
                s->search_items[s->search_count++] = *t;
            }
        }
        s->search_pending = false;
        s->state_version++;
        return true;
    }

    const char *trim = query;
    while (*trim == ' ' || *trim == '\t') trim++;
    if (*trim == '\0') {
        clear_search_hits(&c->st);
        c->st.search_total_matches = 0;
        c->st.search_hidden_count = 0;
        c->st.search_pending = false;
        c->read_request_id[MZT_READ_SCOPE_SEARCH] = 0ULL;
        c->st.read_failures[MZT_READ_SCOPE_SEARCH] = (mzt_read_failure){0};
        c->st.state_version++;
        return true;
    }

    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"search\",\"args\":{\"query\":");
    jbuf_append_quoted(&jb, trim);
    jbuf_append_raw(&jb, ",\"limit\":");
    jbuf_append_i64(&jb, (int64_t)limit);
    jbuf_append_raw(&jb, "}}");
    c->st.search_pending = true;
    c->st.state_version++;
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_SEARCH, 0, limit);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_search_v2(mzt_ipc *c, const char *query, bool fuzzy, int offset, int limit) {
    if (c == NULL || query == NULL) return false;
    copy_str(c->st.search_query, sizeof(c->st.search_query), query);
    c->st.search_fuzzy = fuzzy;
    if (offset <= 0) c->st.search_has_more = false;
    if (offset < 0) offset = 0;
    if (limit < 0) limit = 0;
    if (c->st.conn == MZT_CONN_DEMO) {
        return mzt_ipc_search(c, query, limit);
    }

    const char *trim = query;
    while (*trim == ' ' || *trim == '\t') trim++;
    if (*trim == '\0') {
        clear_search_hits(&c->st);
        c->st.search_total_matches = 0;
        c->read_request_id[MZT_READ_SCOPE_SEARCH] = 0ULL;
        c->st.read_failures[MZT_READ_SCOPE_SEARCH] = (mzt_read_failure){0};
        c->st.search_pending = false;
        c->st.state_version++;
        return true;
    }

    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"search-query\",\"args\":{\"query\":");
    jbuf_append_quoted(&jb, trim);
    jbuf_append_raw(&jb, ",\"fuzzy\":");
    jbuf_append_raw(&jb, fuzzy ? "true" : "false");
    jbuf_append_raw(&jb, ",\"offset\":");
    jbuf_append_i64(&jb, (int64_t)offset);
    jbuf_append_raw(&jb, ",\"limit\":");
    jbuf_append_i64(&jb, (int64_t)limit);
    jbuf_append_raw(&jb, ",\"include_spans\":true}}");
    c->st.search_pending = true;
    c->st.state_version++;
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_SEARCH_V2, offset, limit);
    jbuf_free(&jb);
    return ok;
}

static bool send_dynamic_action_full(mzt_ipc *c, const char *cmd, const char *args_json, req_kind kind,
                                     int64_t aux_id, const char *aux_key, const char *aux_str) {
    if (c == NULL || cmd == NULL || args_json == NULL) return false;
    uint64_t cid = next_command_id(c);
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":");
    jbuf_append_quoted(&jb, cmd);
    jbuf_append_raw(&jb, ",\"client_id\":");
    jbuf_append_quoted(&jb, c->client_id);
    jbuf_append_raw(&jb, ",\"actor_id\":");
    jbuf_append_quoted(&jb, c->actor_id);
    jbuf_append_raw(&jb, ",\"command_id\":");
    jbuf_append_i64(&jb, (int64_t)cid);
    jbuf_append_raw(&jb, ",\"args\":");
    jbuf_append_raw(&jb, args_json);
    jbuf_append_raw(&jb, "}");
    bool ok = !jb.failed && jb.data != NULL &&
              send_json_line_full(c, jb.data, kind, 0, 0, aux_id, aux_key, aux_str);
    jbuf_free(&jb);
    return ok;
}

static bool send_dynamic_action(mzt_ipc *c, const char *cmd, const char *args_json, req_kind kind) {
    return send_dynamic_action_full(c, cmd, args_json, kind, 0, NULL, NULL);
}

bool mzt_ipc_workflow_request(mzt_ipc *c, mzt_workflow slot, const char *command, const char *args) {
    if (c == NULL || slot >= MZT_WORKFLOW_COUNT || command == NULL || args == NULL) return false;
    mzt_workflow_reply *reply = &c->st.workflows[slot];
    ++reply->serial;
    reply->pending = false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":");
    jbuf_append_quoted(&jb, command);
    jbuf_append_raw(&jb, ",\"client_id\":");
    jbuf_append_quoted(&jb, c->client_id);
    jbuf_append_raw(&jb, ",\"actor_id\":");
    jbuf_append_quoted(&jb, c->actor_id);
    jbuf_append_raw(&jb, ",\"command_id\":");
    jbuf_append_i64(&jb, (int64_t)next_command_id(c));
    jbuf_append_raw(&jb, ",\"args\":");
    jbuf_append_raw(&jb, args);
    jbuf_append_raw(&jb, "}");
    reply->pending = !jb.failed && send_json_line_full(c, jb.data, REQ_WORKFLOW, (int)slot, 0,
                                                       (int64_t)reply->serial, NULL, NULL);
    if ((strcmp(command, "library-mpd") == 0 || strncmp(command, "scrobbler-", 10U) == 0) && jb.data != NULL) {
        ipc_secure_zero(jb.data, jb.cap);
    }
    jbuf_free(&jb);
    return reply->pending;
}

static void edit_string(mzt_jbuf *buf, const char *key, const char *value) {
    if (!value) return;
    jbuf_append_raw(buf, ",");
    jbuf_append_quoted(buf, key);
    jbuf_append_raw(buf, ":");
    jbuf_append_quoted(buf, value);
}

bool mzt_ipc_playlist_edit(mzt_ipc *c, const mzt_playlist_edit_request *r) {
    mzt_workflow slot = r->remote ? MZT_WORKFLOW_REMOTE : MZT_WORKFLOW_DRAFT;
    if (!c || c->st.conn != MZT_CONN_CONNECTED || c->st.workflows[slot].pending) return false;
    mzt_jbuf buf = {0};
    jbuf_append_raw(&buf, "{\"action\":");
    jbuf_append_quoted(&buf, r->action);
    if (r->remote && strcmp(r->action, "commit") == 0) {
        if (!r->review_id || !*r->review_id) buf.failed = true;
        edit_string(&buf, "review_id", r->review_id);
        jbuf_append_raw(&buf, ",\"confirmed\":true");
        if (r->confirm_readd) jbuf_append_raw(&buf, ",\"confirm_readd\":true");
    } else if (r->remote) {
        edit_string(&buf, "observed_id", r->id);
        edit_string(&buf, "core_playlist_id", r->core_playlist_id);
        if (r->playlist_id > 0 && (!r->core_playlist_id || !*r->core_playlist_id)) {
            jbuf_append_raw(&buf, ",\"playlist_id\":");
            jbuf_append_i64(&buf, r->playlist_id);
        }
        if (r->standalone) {
            jbuf_append_raw(&buf, ",\"standalone\":true");
            if (r->mode && strcmp(r->mode, "create") == 0)
                jbuf_append_raw(&buf, ",\"items\":[]");
        }
        edit_string(&buf, "title", r->title);
        edit_string(&buf, "description", r->description);
        if (r->extension) {
            edit_string(&buf, "extension", r->extension);
            edit_string(&buf, "connection", r->connection);
            jbuf_append_raw(&buf, ",\"expected_queue_revision\":");
            jbuf_append_i64(&buf, (int64_t)r->queue_revision);
            edit_string(&buf, "cursor", r->cursor);
            edit_string(&buf, "remote_playlist", r->target);
            edit_string(&buf, "mode", r->mode);
            if (r->include_ephemeral) jbuf_append_raw(&buf, ",\"include_ephemeral\":true");
        }
    } else {
        edit_string(&buf, "id", r->id);
        edit_string(&buf, "name", r->name);
        if (strcmp(r->action, "follow") == 0) edit_string(&buf, "observation", r->target);
        if (strcmp(r->action, "move") == 0 || strcmp(r->action, "remove") == 0) {
            jbuf_append_raw(&buf, ",\"index\":");
            jbuf_append_i64(&buf, r->index);
            if (strcmp(r->action, "move") == 0) {
                jbuf_append_raw(&buf, ",\"to\":");
                jbuf_append_i64(&buf, r->to);
            }
        } else if (strcmp(r->action, "add") == 0) {
            jbuf_append_raw(&buf, ",\"queue_index\":");
            jbuf_append_i64(&buf, r->index);
        }
    }
    edit_string(&buf, "diff_token", r->token);
    if (r->hunks) {
        jbuf_append_raw(&buf, ",\"hunk_ids\":[");
        bool comma = false;
        for (size_t i = 0; i < mzt_json_len(r->hunks); ++i) {
            if (!r->selected[i]) continue;
            int64_t id = mzt_json_i64(mzt_json_get(mzt_json_at(r->hunks, i), "id"), -1);
            if (id < 0) buf.failed = true;
            if (comma) jbuf_append_raw(&buf, ",");
            jbuf_append_i64(&buf, id);
            comma = true;
        }
        jbuf_append_raw(&buf, "]");
    }
    jbuf_append_raw(&buf, "}");
    bool sent = !buf.failed && mzt_ipc_workflow_request(c, slot,
        r->remote ? "queue-playlist-remote" : "observed-diff", buf.data);
    if (sent && (!strcmp(r->action, "apply") || !strcmp(r->action, "fork") || !strcmp(r->action, "commit")))
        c->st.observed_write_serial[r->remote] = c->st.workflows[slot].serial;
    jbuf_free(&buf);
    return sent;
}

bool mzt_ipc_mpd_source(mzt_ipc *c, const char *action, const char *host, int port,
                         const char *directory, const char *password) {
    mzt_jbuf args = {0};
    jbuf_append_raw(&args, "{\"action\":");
    jbuf_append_quoted(&args, action);
    jbuf_append_raw(&args, ",\"host\":");
    jbuf_append_quoted(&args, host);
    jbuf_append_raw(&args, ",\"port\":");
    jbuf_append_i64(&args, port);
    jbuf_append_raw(&args, ",\"music_directory\":");
    jbuf_append_quoted(&args, directory);
    if (password != NULL) {
        jbuf_append_raw(&args, ",\"password\":");
        jbuf_append_quoted(&args, password);
    }
    jbuf_append_raw(&args, "}");
    bool has_secret = (password != NULL && password[0] != '\0');
    if (has_secret && c != NULL) c->tx_has_secret = true;
    const bool ok = !args.failed && mzt_ipc_workflow_request(c, MZT_WORKFLOW_MPD, "library-mpd", args.data);
    if (!ok && has_secret && c != NULL && c->tx_len == 0U) scrub_tx_secret(c);
    if (args.data != NULL) ipc_secure_zero(args.data, args.cap);
    jbuf_free(&args);
    return ok;
}

bool mzt_ipc_resolve_personal(mzt_ipc *c, const char *recording, const char *kind,
                               const mzt_json *heads, const mzt_json *value) {
    if (mzt_json_len(heads) == 0U) return false;
    mzt_jbuf args = {0};
    jbuf_append_raw(&args, "{\"recording\":");
    jbuf_append_quoted(&args, recording);
    jbuf_append_raw(&args, ",\"kind\":");
    jbuf_append_quoted(&args, kind);
    jbuf_append_raw(&args, ",\"expected_heads\":[");
    for (size_t i = 0; i < mzt_json_len(heads); ++i) {
        if (i > 0U) jbuf_append_raw(&args, ",");
        jbuf_append_quoted(&args, mzt_json_str(mzt_json_at(heads, i), ""));
    }
    jbuf_append_raw(&args, "],\"value\":");
    if (value != NULL && value->type == MZT_JSON_NUMBER) jbuf_append_i64(&args, mzt_json_i64(value, -1));
    else if (value != NULL && value->type == MZT_JSON_STRING) jbuf_append_quoted(&args, mzt_json_str(value, ""));
    else jbuf_append_raw(&args, "null");
    jbuf_append_raw(&args, "}");
    const bool ok = !args.failed && mzt_ipc_workflow_request(c, MZT_WORKFLOW_ACTION, "personal-annotation-resolve", args.data);
    jbuf_free(&args);
    return ok;
}

bool mzt_ipc_snapshot_merge(mzt_ipc *c, const char *key) {
    if (key == NULL || !key[0]) return false;
    mzt_jbuf args = {0};
    jbuf_append_raw(&args, "{\"key\":");
    jbuf_append_quoted(&args, key);
    jbuf_append_raw(&args, "}");
    const bool ok = !args.failed && mzt_ipc_workflow_request(c, MZT_WORKFLOW_ACTION, "queue-snapshot-merge", args.data);
    jbuf_free(&args);
    return ok;
}

bool mzt_ipc_queue_ephemeral(mzt_ipc *c, const char *path, const char *connection, bool next) {
    if (c == NULL || path == NULL || !path[0]) return false;
    mzt_jbuf args = {0};
    const bool extension = strncmp(path, "muzaiten-ext:", 13U) == 0;
    jbuf_append_raw(&args, extension ? "{\"ephemeral\":true,\"tracks\":[{\"path\":"
                                    : "{\"ephemeral\":true,\"paths\":[");
    jbuf_append_quoted(&args, path);
    if (extension && connection != NULL && connection[0]) {
        jbuf_append_raw(&args, ",\"extension_connection_id\":");
        jbuf_append_quoted(&args, connection);
    }
    jbuf_append_raw(&args, extension ? "}]}" : "]}");
    const bool ok = !args.failed && send_dynamic_action(c, next ? "queue-play-next" : "queue-append",
                                                         args.data, REQ_UNDO_REDO);
    jbuf_free(&args);
    return ok;
}

static bool send_simple_action(mzt_ipc *c, const char *cmd, const char *args_json, req_kind kind) {
    if (c == NULL) return false;
    uint64_t cid = next_command_id(c);
    char buf[2048];
    int n = snprintf(buf, sizeof(buf),
                     "{\"command\":\"%s\",\"client_id\":\"%s\",\"actor_id\":\"%s\",\"command_id\":%llu,\"args\":%s}",
                     cmd, c->client_id, c->actor_id, (unsigned long long)cid, args_json);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        return send_dynamic_action(c, cmd, args_json, kind);
    }
    return send_json_line(c, buf, kind, 0, 0);
}

static void demo_select_index(mzt_ipc *c, int idx) {
    mzt_ipc_state *s = &c->st;
    if (s->queue_count == 0U) return;
    if (idx < 0) idx = 0;
    if ((size_t)idx >= s->queue_count) idx = (int)s->queue_count - 1;
    clear_active_details(c);
    s->current_track_gen++;
    s->current_index = idx;
    const mzt_track *t = &s->queue_items[idx];
    copy_str(s->current_title, sizeof(s->current_title), t->title);
    copy_str(s->current_artist, sizeof(s->current_artist), t->artist);
    copy_str(s->current_album, sizeof(s->current_album), t->album);
    copy_str(s->current_path, sizeof(s->current_path), t->path);
    copy_str(s->current_occurrence_id, sizeof(s->current_occurrence_id), t->occurrence_id);
    s->duration_sec = t->duration_sec;
    s->elapsed_sec = 0.0;
    s->is_playing = true;
    copy_str(s->playback_state, sizeof(s->playback_state), "Playing");
    mzt_ipc_ensure_active_details(c);
    s->effect_watermark++;
    s->state_version++;
}

bool mzt_ipc_play_pause(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.is_playing = !c->st.is_playing;
        copy_str(c->st.playback_state, sizeof(c->st.playback_state), c->st.is_playing ? "Playing" : "Paused");
        mzt_ipc_ensure_active_details(c);
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    return send_simple_action(c, "play-pause", "{}", REQ_ACTION);
}

bool mzt_ipc_next(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->st.queue_count > 0U) {
            demo_select_index(c, (c->st.current_index + 1) % (int)c->st.queue_count);
        }
        return true;
    }
    return send_simple_action(c, "next", "{}", REQ_ACTION);
}

bool mzt_ipc_prev(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->st.queue_count > 0U) {
            int next_idx = c->st.current_index - 1;
            if (next_idx < 0) next_idx = (int)c->st.queue_count - 1;
            demo_select_index(c, next_idx);
        }
        return true;
    }
    return send_simple_action(c, "prev", "{}", REQ_ACTION);
}

bool mzt_ipc_seek_ms(mzt_ipc *c, int64_t ms) {
    if (c == NULL) return false;
    if (ms < 0) ms = 0;
    if (c->st.conn == MZT_CONN_DEMO) {
        double sec = (double)ms / 1000.0;
        if (sec > c->st.duration_sec) sec = c->st.duration_sec;
        c->st.elapsed_sec = sec;
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    char args[64];
    snprintf(args, sizeof(args), "{\"ms\":%lld}", (long long)ms);
    return send_simple_action(c, "seek", args, REQ_ACTION);
}

bool mzt_ipc_volume(mzt_ipc *c, double percent) {
    if (c == NULL) return false;
    if (percent < 0.0) percent = 0.0;
    if (percent > 100.0) percent = 100.0;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.volume_percent = percent;
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    char args[64];
    snprintf(args, sizeof(args), "{\"percent\":%.1f}", percent);
    return send_simple_action(c, "volume", args, REQ_ACTION);
}

/* Only the demo keeps changes in the client. Without a player nothing would be
 * saved, so the change is refused and said so instead of being shown as done. */
static bool refuse_offline(mzt_ipc *c) {
    if (c->st.conn == MZT_CONN_CONNECTED || c->st.conn == MZT_CONN_DEMO) return false;
    mzt_ipc_push_notice(c, "connection", "The player is not connected. Nothing was changed.", NULL, true, false, 5000);
    return true;
}

bool mzt_ipc_repeat(mzt_ipc *c, const char *mode) {
    if (c == NULL || mode == NULL || mode[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    copy_str(c->st.repeat_mode, sizeof(c->st.repeat_mode), mode);
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    char qmode[64];
    if (mzt_json_quote(mode, qmode, sizeof(qmode)) == 0U) return false;
    char args[96];
    snprintf(args, sizeof(args), "{\"mode\":%s}", qmode);
    c->st.state_version++;
    return send_simple_action(c, "repeat", args, REQ_REPEAT);
}

bool mzt_ipc_shuffle(mzt_ipc *c, const char *mode) {
    if (c == NULL || mode == NULL || mode[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    copy_str(c->st.shuffle_mode, sizeof(c->st.shuffle_mode), mode);
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.effect_watermark++;
        c->st.state_version++;
        return true;
    }
    char qmode[64];
    if (mzt_json_quote(mode, qmode, sizeof(qmode)) == 0U) return false;
    char args[96];
    snprintf(args, sizeof(args), "{\"mode\":%s}", qmode);
    c->st.state_version++;
    return send_simple_action(c, "shuffle", args, REQ_SHUFFLE);
}

void mzt_ipc_set_queue_slice_prefs(mzt_ipc *c, int limit, bool around_current) {
    if (c == NULL) return;
    if (limit < 20) limit = 20;
    if (limit > 500) limit = 500;
    c->last_slice_limit = limit;
    c->last_slice_around_current = around_current;
}

static bool queue_jump(mzt_ipc *c, const char *occurrence_id, int fallback_index, req_kind kind) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->demo_undo_index = c->st.current_index;
        c->demo_has_undo = true;
        c->demo_has_redo = false;
        if (occurrence_id != NULL && occurrence_id[0] != '\0') {
            for (size_t i = 0; i < c->st.queue_count; ++i) {
                if (strcmp(c->st.queue_items[i].occurrence_id, occurrence_id) == 0) {
                    demo_select_index(c, (int)i);
                    return true;
                }
            }
        }
        demo_select_index(c, fallback_index);
        return true;
    }

    char args[384];
    if (occurrence_id != NULL && occurrence_id[0] != '\0') {
        char occ_q[256];
        if (mzt_json_quote(occurrence_id, occ_q, sizeof(occ_q)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"occurrence\":%s}", occ_q);
    } else {
        snprintf(args, sizeof(args), "{\"index\":%d}", fallback_index);
    }
    return send_simple_action(c, "queue-jump", args, kind);
}

bool mzt_ipc_queue_jump(mzt_ipc *c, const char *occurrence_id, int fallback_index) {
    return queue_jump(c, occurrence_id, fallback_index, REQ_ACTION);
}

bool mzt_ipc_queue_undo(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->demo_has_undo) {
            int cur = c->st.current_index;
            demo_select_index(c, c->demo_undo_index);
            c->demo_undo_index = cur;
            c->demo_has_undo = false;
            c->demo_has_redo = true;
        }
        return true;
    }
    return send_simple_action(c, "queue-undo", "{}", REQ_UNDO_REDO);
}

bool mzt_ipc_queue_redo(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->demo_has_redo) {
            int cur = c->st.current_index;
            demo_select_index(c, c->demo_undo_index);
            c->demo_undo_index = cur;
            c->demo_has_redo = false;
            c->demo_has_undo = true;
        }
        return true;
    }
    return send_simple_action(c, "queue-redo", "{}", REQ_UNDO_REDO);
}

bool mzt_ipc_queue_clear(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.queue_count = 0U;
        c->st.queue_total = 0;
        c->st.queue_generated_start_index = -1;
        c->st.queue_generated_start_known = false;
        c->st.queue_autoplay_run[0] = '\0';
        c->st.current_index = -1;
        c->st.is_playing = false;
        clear_active_details(c);
        c->st.current_track_gen++;
        copy_str(c->st.playback_state, sizeof(c->st.playback_state), "Stopped");
        c->st.state_version++;
        return true;
    }
    return send_simple_action(c, "queue-clear", "{}", REQ_UNDO_REDO);
}

static bool queue_append_paths(mzt_ipc *c, const char *const *paths, size_t count, req_kind kind) {
    if (c == NULL || paths == NULL || count == 0U) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.state_version++;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"paths\":[");
    size_t added = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (!paths[i] || !paths[i][0]) {
            jbuf_free(&jb);
            return false;
        }
        if (added > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, paths[i]);
        added++;
    }
    jbuf_append_raw(&jb, "]}");
    bool ok = added > 0U && !jb.failed && (kind == REQ_UNDO_REDO || added == count) &&
              send_dynamic_action_full(c, "queue-append", jb.data, kind, (int64_t)count, NULL, NULL);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_queue_append_paths(mzt_ipc *c, const char *const *paths, size_t count) {
    return queue_append_paths(c, paths, count, REQ_UNDO_REDO);
}

bool mzt_ipc_queue_search_paths(mzt_ipc *c, const char *const *paths, size_t count, bool play) {
    if (!c) return false;
    for (size_t i = 0; i < c->pending_count; ++i) {
        req_kind kind = c->pending[i].kind;
        if (kind == REQ_SEARCH_APPEND || kind == REQ_SEARCH_PLAY || kind == REQ_SEARCH_JUMP) return false;
    }
    return queue_append_paths(c, paths, count, play ? REQ_SEARCH_PLAY : REQ_SEARCH_APPEND);
}

bool mzt_ipc_queue_append_path(mzt_ipc *c, const char *path) {
    if (path == NULL || path[0] == '\0') return false;
    const char *one[1] = {path};
    return mzt_ipc_queue_append_paths(c, one, 1U);
}

static bool queue_edit_destination_ex(mzt_jbuf *jb, const mzt_ipc_state *st,
                                      int destination, const char *after_occurrence) {
    if (!st->initial_queue_done || st->queue_revision != st->queue_slice_revision ||
        destination < 0 || destination > st->queue_total) return false;
    jbuf_append_raw(jb, "],\"destination\":");
    jbuf_append_i64(jb, destination);
    jbuf_append_raw(jb, ",\"expected_queue_revision\":");
    jbuf_append_i64(jb, (int64_t)st->queue_revision);
    if (destination == 0) {
        if (after_occurrence != NULL && after_occurrence[0] != '\0') return false;
        jbuf_append_raw(jb, ",\"before_start\":true");
    } else {
        const mzt_track *anchor = mzt_ipc_queue_item_at(st, destination - 1);
        const char *occ = NULL;
        if (after_occurrence != NULL && after_occurrence[0] != '\0') {
            if (anchor != NULL &&
                (anchor->index != destination - 1 || strcmp(anchor->occurrence_id, after_occurrence) != 0)) {
                return false;
            }
            occ = after_occurrence;
        } else {
            if (!anchor || anchor->index != destination - 1 || !anchor->occurrence_id[0]) return false;
            occ = anchor->occurrence_id;
        }
        jbuf_append_raw(jb, ",\"after_occurrence\":");
        jbuf_append_quoted(jb, occ);
    }
    jbuf_append_raw(jb, "}");
    return !jb->failed;
}

bool mzt_ipc_queue_insert_paths_anchored(mzt_ipc *c, const char *const *paths, size_t count,
                                         int destination, const char *after_occurrence) {
    if (c == NULL || paths == NULL || count == 0U) return false;
    for (size_t i = 0; i < count; ++i) if (!paths[i] || !paths[i][0]) return false;
    if (destination < 0) destination = (int)c->st.queue_total;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        size_t need = s->queue_count + count;
        if (need > s->queue_cap) {
            size_t ncap = need < 32U ? 32U : need * 2U;
            mzt_track *nt = (mzt_track *)realloc(s->queue_items, ncap * sizeof(*nt));
            if (nt == NULL) return false;
            s->queue_items = nt;
            s->queue_cap = ncap;
        }
        size_t pos = (size_t)destination;
        if (pos > s->queue_count) pos = s->queue_count;
        if (pos < s->queue_count) {
            memmove(&s->queue_items[pos + count], &s->queue_items[pos],
                    (s->queue_count - pos) * sizeof(s->queue_items[0]));
        }
        for (size_t i = 0U; i < count; ++i) {
            mzt_track *dst = &s->queue_items[pos + i];
            memset(dst, 0, sizeof(*dst));
            dst->effective_rating = -1;
            const char *p = paths[i] != NULL ? paths[i] : "";
            copy_str(dst->path, sizeof(dst->path), p);
            const char *base = strrchr(p, '/');
            base = (base != NULL && base[1] != '\0') ? (base + 1) : p;
            copy_str(dst->title, sizeof(dst->title), base[0] != '\0' ? base : "Track");
            copy_str(dst->artist, sizeof(dst->artist), "Library");
            copy_str(dst->album, sizeof(dst->album), "Pasted");
            dst->duration_sec = 210.0;
            snprintf(dst->occurrence_id, sizeof(dst->occurrence_id), "occ-paste-%llu-%zu",
                     (unsigned long long)(s->state_version + 1ULL), i);
        }
        s->queue_count += count;
        for (size_t i = 0U; i < s->queue_count; ++i) s->queue_items[i].index = (int)i;
        s->queue_total = (int)s->queue_count;
        if (s->current_index >= (int)pos) s->current_index += (int)count;
        s->queue_revision++;
        s->state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"paths\":[");
    size_t added = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (added > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, paths[i]);
        added++;
    }
    bool ok = queue_edit_destination_ex(&jb, &c->st, destination, after_occurrence) &&
              send_dynamic_action(c, "queue-insert", jb.data, REQ_UNDO_REDO);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_queue_insert_paths(mzt_ipc *c, const char *const *paths, size_t count, int destination) {
    return mzt_ipc_queue_insert_paths_anchored(c, paths, count, destination, NULL);
}

bool mzt_ipc_queue_play_next_paths(mzt_ipc *c, const char *const *paths, size_t count) {
    if (c == NULL || paths == NULL || count == 0U) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.state_version++;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"paths\":[");
    size_t added = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (paths[i] == NULL || paths[i][0] == '\0') continue;
        if (added > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, paths[i]);
        added++;
    }
    jbuf_append_raw(&jb, "]}");
    bool ok = (added > 0U) && !jb.failed && send_dynamic_action(c, "queue-play-next", jb.data, REQ_UNDO_REDO);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_queue_play_next_path(mzt_ipc *c, const char *path) {
    if (path == NULL || path[0] == '\0') return false;
    const char *one[1] = {path};
    return mzt_ipc_queue_play_next_paths(c, one, 1U);
}

static void demo_queue_reindex(mzt_ipc_state *s) {
    for (size_t i = 0U; i < s->queue_count; ++i) {
        s->queue_items[i].index = (int)i;
    }
    s->queue_total = (int)s->queue_count;
    if (s->queue_count == 0U) {
        s->current_index = -1;
    } else if (s->current_index >= (int)s->queue_count) {
        s->current_index = (int)s->queue_count - 1;
    }
    s->queue_revision++;
    s->state_version++;
}

bool mzt_ipc_queue_remove_many(mzt_ipc *c, const char *const *occurrences, const int *rows, size_t count) {
    if (c == NULL || count == 0U) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        if (s->queue_count == 0U) return true;
        bool *kill = (bool *)calloc(s->queue_count, sizeof(bool));
        if (kill == NULL) return false;
        for (size_t k = 0U; k < count; ++k) {
            bool matched = false;
            if (occurrences != NULL && occurrences[k] != NULL && occurrences[k][0] != '\0') {
                for (size_t i = 0U; i < s->queue_count; ++i) {
                    if (strcmp(s->queue_items[i].occurrence_id, occurrences[k]) == 0) {
                        kill[i] = true;
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched && rows != NULL && rows[k] >= 0 && (size_t)rows[k] < s->queue_count) {
                kill[rows[k]] = true;
            }
        }
        size_t w = 0U;
        for (size_t i = 0U; i < s->queue_count; ++i) {
            if (!kill[i]) {
                if (w != i) s->queue_items[w] = s->queue_items[i];
                w++;
            } else if ((int)i < s->current_index) {
                s->current_index--;
            }
        }
        s->queue_count = w;
        free(kill);
        demo_queue_reindex(s);
        return true;
    }

    if (c->st.conn != MZT_CONN_CONNECTED || !c->st.initial_queue_done ||
        c->st.queue_slice_revision != c->st.queue_revision || occurrences == NULL) {
        return false;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"occurrences\":[");
    for (size_t i = 0U; i < count; ++i) {
        if (occurrences[i] == NULL || occurrences[i][0] == '\0') {
            jbuf_free(&jb);
            return false;
        }
        if (i > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, occurrences[i]);
    }
    jbuf_append_raw(&jb, "],\"expected_queue_revision\":");
    jbuf_append_i64(&jb, (int64_t)c->st.queue_revision);
    jbuf_append_raw(&jb, "}");
    bool ok = !jb.failed && send_dynamic_action(c, "queue-remove", jb.data, REQ_UNDO_REDO);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_queue_remove(mzt_ipc *c, const char *occurrence_id, int fallback_row) {
    const char *occ_one[1] = {occurrence_id};
    int row_one[1] = {fallback_row};
    return mzt_ipc_queue_remove_many(c,
                                     (occurrence_id != NULL && occurrence_id[0] != '\0') ? occ_one : NULL,
                                     fallback_row >= 0 ? row_one : NULL, 1U);
}

bool mzt_queue_can_page(const mzt_ipc_state *st) {
    return st->dynamic_queue_has_more && !strcmp(st->queue_continuation_kind, "finite");
}

static bool request_queue_more(mzt_ipc *c, bool paging) {
    if (!c || !mzt_queue_has_action(&c->st) || mzt_queue_busy(&c->st) ||
        (paging && !mzt_queue_can_page(&c->st))) return false;
    if (!send_simple_action(c, "queue-load-more", paging ? "{\"paging\":true}" : "{}", REQ_QUEUE_LOAD_MORE))
        return false;
    c->st.queue_more_pending = true;
    c->st.state_version++;
    return true;
}

bool mzt_ipc_queue_load_more(mzt_ipc *c) {
    return request_queue_more(c, false);
}

bool mzt_ipc_queue_page(mzt_ipc *c) {
    return request_queue_more(c, true);
}

bool mzt_ipc_fetch_radio_reasons(mzt_ipc *c) {
    return c != NULL && c->st.conn == MZT_CONN_CONNECTED &&
        send_json_line(c, "{\"command\":\"radio-reasons\",\"args\":{}}", REQ_RADIO_REASONS, 0, 0);
}

bool mzt_ipc_resolve_dsd_prompt(mzt_ipc *c, uint64_t request_id, bool accepted) {
    if (c == NULL || request_id == 0ULL || request_id != c->st.dsd_prompt_id) return false;
    char args[128];
    snprintf(args, sizeof(args), "{\"request_id\":%llu,\"accepted\":%s}",
             (unsigned long long)request_id, accepted ? "true" : "false");
    return send_simple_action(c, "prompt-resolve", args, REQ_ACTION);
}

bool mzt_ipc_search_status(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (c->st.search_status_requested) return true;
    c->st.search_status_requested = send_json_line(c, "{\"command\":\"search-status\",\"args\":{}}",
                                                   REQ_SEARCH_STATUS, 0, 0);
    return c->st.search_status_requested;
}

bool mzt_ipc_shuffle_percent(mzt_ipc *c, int library_percent, int radio_percent) {
    if (c == NULL || library_percent < 0 || library_percent > 100 ||
        radio_percent < 0 || radio_percent > 100) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.library_shuffle_percent = library_percent;
        c->st.radio_shuffle_percent = radio_percent;
        c->st.state_version++;
        return true;
    }
    char args[96];
    snprintf(args, sizeof(args), "{\"library_percent\":%d,\"radio_percent\":%d}", library_percent, radio_percent);
    return send_simple_action(c, "shuffle-percent", args, REQ_ACTION);
}

bool mzt_ipc_fetch_queue_playlist_diff(mzt_ipc *c, bool include_ephemeral) {
    if (c == NULL) return false;
    if (c->st.conn != MZT_CONN_CONNECTED && c->st.conn != MZT_CONN_DEMO) return false;
    c->st.diff_loading = true;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        s->diff_loading = false;
        s->diff_loaded = true;
        s->diff_entry_count = 0U;
        s->diff_added_count = 1;
        s->diff_removed_count = 0;
        s->diff_moved_count = 1;
        copy_str(s->diff_playlist_name, sizeof(s->diff_playlist_name),
                 s->queue_source_name[0] != '\0' ? s->queue_source_name : "Linked Playlist");
        copy_str(s->diff_summary, sizeof(s->diff_summary), "+1 added, -0 removed, ~1 reordered");
        if (s->queue_count > 0U) {
            push_diff_entry(s, "added", s->queue_items[0].title, s->queue_items[0].artist,
                            s->queue_items[0].album, s->queue_items[0].path, -1, 0);
        }
        if (s->queue_count > 1U) {
            push_diff_entry(s, "reordered", s->queue_items[1].title, s->queue_items[1].artist,
                            s->queue_items[1].album, s->queue_items[1].path, 2, 1);
        }
        s->state_version++;
        return true;
    }
    c->st.diff_include_ephemeral = include_ephemeral;
    c->st.state_version++;
    char line[128];
    snprintf(line, sizeof(line), "{\"command\":\"queue-playlist-diff\",\"args\":{\"include_ephemeral\":%s,\"remote_options\":true}}",
             include_ephemeral ? "true" : "false");
    return send_json_line_full(c, line, REQ_QUEUE_DIFF, 0, 0, ++c->queue_diff_serial, NULL, NULL);
}

bool mzt_ipc_queue_diff_toggle(mzt_ipc *c, size_t row) {
    if (c == NULL || c->st.diff_loading || row >= c->st.diff_entry_count || !c->st.diff_entries[row].selectable) return false;
    mzt_diff_entry *entry = &c->st.diff_entries[row];
    entry->selected = !entry->selected;
    if (entry->selected) ++c->st.diff_selected_count;
    else --c->st.diff_selected_count;
    ++c->st.state_version;
    return true;
}

bool mzt_ipc_queue_diff_edit(mzt_ipc *c, const char *action, const char *token, const char *name) {
    if (c == NULL || action == NULL || token == NULL || !token[0] || strcmp(token, c->st.diff_token) != 0) return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    mzt_jbuf args = {0};
    jbuf_append_raw(&args, "{\"action\":");
    jbuf_append_quoted(&args, action);
    jbuf_append_raw(&args, ",\"diff_token\":");
    jbuf_append_quoted(&args, token);
    jbuf_append_raw(&args, c->st.diff_include_ephemeral ? ",\"include_ephemeral\":true" : ",\"include_ephemeral\":false");
    if (name != NULL) {
        jbuf_append_raw(&args, ",\"name\":");
        jbuf_append_quoted(&args, name);
    }
    jbuf_append_raw(&args, ",\"hunk_ids\":[");
    size_t count = 0U;
    for (size_t i = 0U; i < c->st.diff_entry_count; ++i) {
        const mzt_diff_entry *entry = &c->st.diff_entries[i];
        if (!entry->selectable || (c->st.diff_selected_count && !entry->selected)) continue;
        if (count++ > 0U) jbuf_append_raw(&args, ",");
        jbuf_append_i64(&args, entry->hunk_id);
    }
    jbuf_append_raw(&args, "]}");
    const bool ok = !args.failed && send_dynamic_action(c, "queue-playlist-edit-diff", args.data, REQ_QUEUE_SYNC);
    jbuf_free(&args);
    return ok;
}

bool mzt_ipc_queue_playlist_sync(mzt_ipc *c, const char *direction) {
    if (c == NULL || direction == NULL || direction[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.diff_entry_count = 0U;
        c->st.diff_added_count = 0;
        c->st.diff_removed_count = 0;
        c->st.diff_moved_count = 0;
        copy_str(c->st.diff_summary, sizeof(c->st.diff_summary), "Queue matches linked playlist");
        c->st.state_version++;
        return true;
    }
    char qd[64];
    if (mzt_json_quote(direction, qd, sizeof(qd)) == 0U) return false;
    char args[128];
    snprintf(args, sizeof(args), "{\"direction\":%s}", qd);
    return send_simple_action(c, "queue-playlist-sync", args, REQ_QUEUE_SYNC);
}

bool mzt_ipc_queue_play_config_set(mzt_ipc *c, const char *items_mode, const char *collections_mode) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    const char *items = normalize_queue_play_mode(
        items_mode != NULL && items_mode[0] != '\0' ? items_mode : c->st.queue_play_items, "append");
    const char *colls = normalize_queue_play_mode(
        collections_mode != NULL && collections_mode[0] != '\0' ? collections_mode : c->st.queue_play_collections, "replace");
    copy_str(c->st.queue_play_items, sizeof(c->st.queue_play_items), items);
    copy_str(c->st.queue_play_collections, sizeof(c->st.queue_play_collections), colls);
    c->st.queue_play_config_rev++;
    c->st.state_version++;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    char args[128];
    snprintf(args, sizeof(args), "{\"items\":\"%s\",\"collections\":\"%s\"}", items, colls);
    return mzt_ipc_workflow_request(c, MZT_WORKFLOW_QUEUE_PLAY_CONFIG, "queue-play-config", args);
}

bool mzt_ipc_play_file_ex(mzt_ipc *c, const char *path, const char *placement) {
    if (c == NULL || path == NULL || path[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    char qpath[1024];
    if (mzt_json_quote(path, qpath, sizeof(qpath)) == 0U) return false;
    char args[1264];
    if (placement != NULL && placement[0] != '\0') {
        char qpl[48];
        if (mzt_json_quote(placement, qpl, sizeof(qpl)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"path\":%s,\"placement\":%s}", qpath, qpl);
    } else {
        snprintf(args, sizeof(args), "{\"path\":%s}", qpath);
    }
    return send_simple_action(c, "play-file", args, REQ_ACTION);
}

bool mzt_ipc_play_file(mzt_ipc *c, const char *path) {
    return mzt_ipc_play_file_ex(c, path, NULL);
}

bool mzt_ipc_set_autoplay(mzt_ipc *c, bool enabled) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    c->st.queue_autoplay = enabled;
    c->st.queue_autoplay_known = true;
    c->st.state_version++;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    char args[64];
    snprintf(args, sizeof(args), "{\"enabled\":%s}", enabled ? "true" : "false");
    return send_simple_action(c, "queue-set-autoplay", args, REQ_ACTION);
}

bool mzt_ipc_set_autoplay_source(mzt_ipc *c, const char *source) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    const char *norm = (source != NULL && source[0] != '\0') ? source : "auto";
    copy_str(c->st.queue_autoplay_preference, sizeof(c->st.queue_autoplay_preference), norm);
    for (size_t i = 0U; i < c->st.queue_autoplay_source_count; ++i) {
        c->st.queue_autoplay_sources[i].selected = (strcmp(c->st.queue_autoplay_sources[i].id, norm) == 0);
    }
    c->st.state_version++;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    char qsrc[192];
    if (mzt_json_quote(norm, qsrc, sizeof(qsrc)) == 0U) return false;
    char args[256];
    snprintf(args, sizeof(args), "{\"source\":%s}", qsrc);
    return send_simple_action(c, "queue-set-autoplay-source", args, REQ_ACTION);
}

bool mzt_ipc_set_live_mirror(mzt_ipc *c, bool enabled) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    c->st.queue_live_mirror = enabled;
    c->st.state_version++;
    if (c->st.conn == MZT_CONN_DEMO) return true;
    char args[64];
    snprintf(args, sizeof(args), "{\"enabled\":%s}", enabled ? "true" : "false");
    return send_simple_action(c, "queue-set-live-mirror", args, REQ_ACTION);
}

bool mzt_ipc_fetch_library_artists(mzt_ipc *c, const char *group_mode, const char *filter,
                                   const char *sort, const char *dir, int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (offset < 0) offset = 0;
    if (limit < 0) limit = 0;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"library-artists\",\"args\":{\"group_mode\":");
    jbuf_append_quoted(&jb, (group_mode != NULL && group_mode[0] != '\0') ? group_mode : "album_artist");
    jbuf_append_raw(&jb, ",\"filter\":");
    jbuf_append_quoted(&jb, filter != NULL ? filter : "");
    jbuf_append_raw(&jb, ",\"sort\":");
    jbuf_append_quoted(&jb, (sort != NULL && sort[0] != '\0') ? sort : "name");
    jbuf_append_raw(&jb, ",\"dir\":");
    jbuf_append_quoted(&jb, (dir != NULL && dir[0] != '\0') ? dir : "asc");
    jbuf_append_raw(&jb, ",\"offset\":");
    jbuf_append_i64(&jb, (int64_t)offset);
    jbuf_append_raw(&jb, ",\"limit\":");
    jbuf_append_i64(&jb, (int64_t)limit);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_LIB_ARTISTS, offset, limit);
    jbuf_free(&jb);
    if (ok) c->st.lib_artists_loading = true;
    return ok;
}

bool mzt_ipc_fetch_library_albums_ex(mzt_ipc *c, const char *group_mode, const char *artist,
                                     const char *filter, const char *sort, const char *dir,
                                     bool reverse_groups, int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    const char *wire_sort = (sort != NULL && sort[0] != '\0') ? sort : "title";
    if (strcmp(wire_sort, "track_count") == 0) wire_sort = "tracks";
    else if (strcmp(wire_sort, "recent") == 0) wire_sort = "added";
    if (offset < 0) offset = 0;
    if (limit < 0) limit = 0;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"library-albums\",\"args\":{\"group_mode\":");
    jbuf_append_quoted(&jb, (group_mode != NULL && group_mode[0] != '\0') ? group_mode : "album_artist");
    jbuf_append_raw(&jb, ",\"artist\":");
    jbuf_append_quoted(&jb, artist != NULL ? artist : "");
    jbuf_append_raw(&jb, ",\"filter\":");
    jbuf_append_quoted(&jb, filter != NULL ? filter : "");
    jbuf_append_raw(&jb, ",\"sort\":");
    jbuf_append_quoted(&jb, wire_sort);
    jbuf_append_raw(&jb, ",\"dir\":");
    jbuf_append_quoted(&jb, (dir != NULL && dir[0] != '\0') ? dir : "asc");
    jbuf_append_raw(&jb, ",\"reverse_groups\":");
    jbuf_append_raw(&jb, reverse_groups ? "true" : "false");
    jbuf_append_raw(&jb, ",\"offset\":");
    jbuf_append_i64(&jb, (int64_t)offset);
    jbuf_append_raw(&jb, ",\"limit\":");
    jbuf_append_i64(&jb, (int64_t)limit);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_LIB_ALBUMS, offset, limit);
    jbuf_free(&jb);
    if (ok) c->st.lib_albums_loading = true;
    return ok;
}

bool mzt_ipc_fetch_library_albums(mzt_ipc *c, const char *group_mode, const char *artist,
                                  const char *filter, const char *sort, const char *dir,
                                  int offset, int limit) {
    return mzt_ipc_fetch_library_albums_ex(c, group_mode, artist, filter, sort, dir, false, offset, limit);
}

bool mzt_ipc_fetch_library_tracks(mzt_ipc *c, const char *group_mode, const char *artist,
                                  const char *album, const char *filter, const char *sort,
                                  const char *dir, int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (offset < 0) offset = 0;
    if (limit < 0) limit = 0;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"library-tracks\",\"args\":{\"group_mode\":");
    jbuf_append_quoted(&jb, (group_mode != NULL && group_mode[0] != '\0') ? group_mode : "album_artist");
    jbuf_append_raw(&jb, ",\"artist\":");
    jbuf_append_quoted(&jb, artist != NULL ? artist : "");
    jbuf_append_raw(&jb, ",\"albums\":[");
    if (album != NULL && album[0] != '\0') {
        jbuf_append_quoted(&jb, album);
    }
    jbuf_append_raw(&jb, "],\"filter\":");
    jbuf_append_quoted(&jb, filter != NULL ? filter : "");
    jbuf_append_raw(&jb, ",\"sort\":");
    jbuf_append_quoted(&jb, (sort != NULL && sort[0] != '\0') ? sort : "album_track");
    jbuf_append_raw(&jb, ",\"dir\":");
    jbuf_append_quoted(&jb, (dir != NULL && dir[0] != '\0') ? dir : "asc");
    jbuf_append_raw(&jb, ",\"offset\":");
    jbuf_append_i64(&jb, (int64_t)offset);
    jbuf_append_raw(&jb, ",\"limit\":");
    jbuf_append_i64(&jb, (int64_t)limit);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_LIB_TRACKS, offset, limit);
    jbuf_free(&jb);
    if (ok) c->st.lib_tracks_loading = true;
    return ok;
}

bool mzt_ipc_queue_library_paths_ex(mzt_ipc *c, mzt_library_queue_action action,
                                    const char *const *paths, size_t count, const char *placement) {
    if (c == NULL || paths == NULL || count == 0U) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        int before = c->st.queue_total;
        int dest = action == MZT_LIBRARY_QUEUE_NEXT && c->st.current_index >= 0
            ? c->st.current_index + 1 : before;
        if (!mzt_ipc_queue_insert_paths(c, paths, count, dest)) return false;
        if (action == MZT_LIBRARY_QUEUE_PLAY) return mzt_ipc_queue_jump(c, NULL, before);
        return true;
    }
    if (action == MZT_LIBRARY_QUEUE_NEXT) return mzt_ipc_queue_play_next_paths(c, paths, count);
    if (action == MZT_LIBRARY_QUEUE_APPEND) return mzt_ipc_queue_append_paths(c, paths, count);

    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"play\":true");
    if (placement != NULL && placement[0] != '\0') {
        jbuf_append_raw(&jb, ",\"placement\":");
        jbuf_append_quoted(&jb, placement);
    }
    jbuf_append_raw(&jb, ",\"paths\":[");
    for (size_t i = 0; i < count; ++i) {
        if (i > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, paths[i]);
    }
    jbuf_append_raw(&jb, "]}");
    bool ok = !jb.failed && send_dynamic_action(c, "enqueue", jb.data, REQ_UNDO_REDO);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_queue_library_paths(mzt_ipc *c, mzt_library_queue_action action,
                                 const char *const *paths, size_t count) {
    return mzt_ipc_queue_library_paths_ex(c, action, paths, count, NULL);
}

static bool send_library_queue_page(mzt_ipc *c, int offset) {
    enum { page_size = 128 };
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, c->library_queue.query_prefix);
    jbuf_append_raw(&jb, ",\"offset\":");
    jbuf_append_i64(&jb, offset);
    jbuf_append_raw(&jb, ",\"limit\":");
    jbuf_append_i64(&jb, page_size);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_LIB_QUEUE_TRACKS, offset, page_size,
                                                c->library_queue.serial, NULL, NULL);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_queue_library_ex(mzt_ipc *c, mzt_library_queue_action action, const char *group_mode,
                              const char *artist, const char *const *albums, size_t album_count,
                              const char *placement) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || (artist[0] == '\0' && album_count == 0U)) {
        return false;
    }
    /* A selection that is still loading would be lost. Only Play replaces Play. */
    if (c->library_queue.query_prefix != NULL &&
        (action != MZT_LIBRARY_QUEUE_PLAY || c->library_queue.action != MZT_LIBRARY_QUEUE_PLAY)) {
        mzt_ipc_push_notice(c, "library-tracks", "The previous selection is still loading. Try again.", "",
                            true, false, 7000);
        return false;
    }
    clear_library_queue(c);
    c->library_queue.serial++;
    c->library_queue.action = action;
    if (placement != NULL && placement[0] != '\0') {
        copy_str(c->library_queue.placement, sizeof(c->library_queue.placement), placement);
    }
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"library-tracks\",\"args\":{\"group_mode\":");
    jbuf_append_quoted(&jb, group_mode);
    jbuf_append_raw(&jb, ",\"artist\":");
    jbuf_append_quoted(&jb, artist);
    jbuf_append_raw(&jb, ",\"albums\":[");
    for (size_t i = 0; i < album_count; ++i) {
        if (i > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, albums[i]);
    }
    jbuf_append_raw(&jb, "]");
    if (!jb.failed) c->library_queue.query_prefix = strdup(jb.data);
    jbuf_free(&jb);
    if (c->library_queue.query_prefix == NULL) return false;
    if (send_library_queue_page(c, 0)) return true;
    clear_library_queue(c);
    return false;
}

bool mzt_ipc_queue_library(mzt_ipc *c, mzt_library_queue_action action, const char *group_mode,
                           const char *artist, const char *const *albums, size_t album_count) {
    return mzt_ipc_queue_library_ex(c, action, group_mode, artist, albums, album_count, NULL);
}

static void apply_library_queue_page(mzt_ipc *c, const pending_req *pr, const mzt_json *msg) {
    const mzt_json *tracks = mzt_json_get(msg, "tracks");
    size_t n = mzt_json_len(tracks);
    uint64_t revision = mzt_json_u64(mzt_json_get(msg, "revision"), 0U);
    const char *error = "Could not load the selected library tracks";
    if (tracks == NULL || tracks->type != MZT_JSON_ARRAY ||
        n > (size_t)pr->req_limit || c->library_queue.query_prefix == NULL) goto done;
    if (pr->req_offset == 0) c->library_queue.revision = revision;
    if (c->library_queue.revision != revision) {
        error = "The library changed while loading tracks. Try again.";
        goto done;
    }
    size_t need = c->library_queue.count + n;
    if (need > c->library_queue.cap) {
        size_t cap = need * 2U;
        const char **paths = realloc(c->library_queue.paths, cap * sizeof(*paths));
        if (paths == NULL) goto done;
        c->library_queue.paths = paths;
        c->library_queue.cap = cap;
    }
    for (size_t i = 0; i < n; ++i) {
        const char *path = mzt_json_str(mzt_json_get(mzt_json_at(tracks, i), "path"), "");
        if (path[0] == '\0') continue;
        char *copy = strdup(path);
        if (copy == NULL) goto done;
        c->library_queue.paths[c->library_queue.count++] = copy;
    }
    if (mzt_json_bool(mzt_json_get(msg, "has_more"), false)) {
        if (n > 0U && pr->req_offset <= INT_MAX - (int)n
            && send_library_queue_page(c, pr->req_offset + (int)n)) return;
    } else if (c->library_queue.count == 0U) {
        error = "No playable tracks in the selected library items";
    } else if (mzt_ipc_queue_library_paths_ex(c, c->library_queue.action,
                                              c->library_queue.paths, c->library_queue.count,
                                              c->library_queue.placement[0] ? c->library_queue.placement : NULL)) {
        error = NULL;
    }
done:
    if (error != NULL) mzt_ipc_push_notice(c, "library-tracks", error, "", true, false, 7000);
    clear_library_queue(c);
}

bool mzt_ipc_files_import_directory(mzt_ipc *c, const char *directory) {
    if (c == NULL || directory == NULL || directory[0] == '\0') return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"directory\":");
    jbuf_append_quoted(&jb, directory);
    jbuf_append_raw(&jb, "}");
    bool ok = !jb.failed && send_dynamic_action(c, "files-import-directory", jb.data, REQ_LIB_SCAN_START);
    jbuf_free(&jb);
    return ok;
}

static bool fetch_track_details(mzt_ipc *c, req_kind kind, int64_t serial,
                                const char *path, const char *conn_id, mzt_track_details *d) {
    if (path == NULL || path[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        const mzt_track *tables[] = {c->st.queue_items, c->st.lib_tracks};
        size_t counts[] = {c->st.queue_count, c->st.lib_track_count};
        for (size_t t = 0; t < sizeof(tables) / sizeof(tables[0]) && !d->loaded; ++t) {
            for (size_t i = 0; i < counts[t]; ++i) {
                const mzt_track *row = &tables[t][i];
                if (same_rate_target(path, conn_id, row->path, row->ext_connection_id)) {
                    d->track = *row;
                    d->loaded = true;
                    break;
                }
            }
        }
        if (!d->loaded) {
            copy_str(d->error_message, sizeof(d->error_message), "Track details unavailable");
        } else {
            copy_str(d->path, sizeof(d->path), path);
            d->effective_rating = d->track.effective_rating;
            d->has_user_rating = d->track.has_user_rating;
            d->never_radio = d->track.never_radio;
            d->no_learn = d->track.no_learn;
            d->favorite = strcasecmp(d->track.preference, "like") == 0;
            d->file_size = d->track.file_size;
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"library-track-details\",\"args\":{\"path\":");
    jbuf_append_quoted(&jb, path);
    if (conn_id != NULL && conn_id[0] != '\0') {
        jbuf_append_raw(&jb, ",\"extension_connection_id\":");
        jbuf_append_quoted(&jb, conn_id);
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, kind, 0, 0, serial, path, conn_id);
    jbuf_free(&jb);
    return ok;
}

void mzt_ipc_ensure_active_details(mzt_ipc *c) {
    if (c == NULL || c->active_detail_serial != 0 || !mzt_ipc_has_active_track(&c->st)) return;
    int64_t serial = ++c->next_detail_serial;
    if (fetch_track_details(c, REQ_ACTIVE_TRACK_DETAILS, serial, c->st.current_path,
                            c->st.current_ext_connection_id, &c->st.active_details)) {
        c->active_detail_serial = serial;
    }
}

void mzt_ipc_fetch_properties_details(mzt_ipc *c, const char *path, const char *conn_id) {
    if (c == NULL) return;
    mzt_ipc_clear_properties_details(c);
    int64_t serial = ++c->next_detail_serial;
    if (fetch_track_details(c, REQ_PROPERTIES_DETAILS, serial, path, conn_id, &c->st.properties_details)) {
        c->properties_detail_serial = serial;
    } else {
        copy_str(c->st.properties_details.error_message, sizeof(c->st.properties_details.error_message),
                 "Track details unavailable");
    }
}

const mzt_art_entry *mzt_ipc_artwork_entry(const mzt_ipc_state *st, const char *req_key) {
    if (st == NULL || st->art_cache == NULL || st->art_hash == NULL || st->art_hash_cap == 0U ||
        req_key == NULL || req_key[0] == '\0') {
        return NULL;
    }
    char kbuf[256];
    const char *nk = art_norm_key(req_key, kbuf);
    size_t mask = st->art_hash_cap - 1U;
    size_t pos = (size_t)(art_hash_str(nk) & (uint64_t)mask);
    for (size_t step = 0U; step < st->art_hash_cap; ++step) {
        int32_t idx = st->art_hash[pos];
        if (idx < 0) return NULL;
        if ((size_t)idx < st->art_cache_count) {
            const mzt_art_entry *e = &st->art_cache[idx];
            if (e->occupied && strcmp(e->key, nk) == 0) return e;
        }
        pos = (pos + 1U) & mask;
    }
    return NULL;
}

const mzt_art_entry *mzt_ipc_artwork_find_by_content_id(const mzt_ipc_state *st, const char *content_id) {
    if (st == NULL || st->art_cache == NULL || st->art_cid_hash == NULL || st->art_cid_hash_cap == 0U ||
        content_id == NULL || content_id[0] == '\0') {
        return NULL;
    }
    size_t mask = st->art_cid_hash_cap - 1U;
    size_t pos = (size_t)(art_hash_str(content_id) & (uint64_t)mask);
    for (size_t step = 0U; step < st->art_cid_hash_cap; ++step) {
        int32_t idx = st->art_cid_hash[pos];
        if (idx < 0) return NULL;
        if ((size_t)idx < st->art_cache_count) {
            const mzt_art_entry *e = &st->art_cache[idx];
            if (e->occupied && e->status == MZT_ART_READY && e->path[0] != '\0' &&
                strcmp(e->content_id, content_id) == 0) {
                return e;
            }
        }
        pos = (pos + 1U) & mask;
    }
    return NULL;
}

bool mzt_ipc_artwork_sync(mzt_ipc *c, int idle_ms,
                          const mzt_art_sync_item *items, size_t item_count) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || c->st.art_sync_unsupported) return false;
    if (idle_ms < 0) idle_ms = 0;
    if (item_count > (size_t)MZT_ART_SYNC_MAX_ITEMS) item_count = (size_t)MZT_ART_SYNC_MAX_ITEMS;

    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "{\"command\":\"artwork-sync\",\"args\":{\"idle_ms\":%d,\"items\":[", idle_ms);
    jbuf_append_raw(&jb, hdr);

    size_t emitted = 0U;
    uint64_t epoch = c->st.art_sync_epoch + 1U;
    uint64_t generations[MZT_ART_SYNC_MAX_ITEMS] = {0};
    unsigned n_crit = 0U, n_vp = 0U, n_pref = 0U, n_force = 0U, n_ext = 0U, n_refless_ext = 0U;
    for (size_t i = 0U; i < item_count; ++i) {
        const mzt_art_sync_item *it = &items[i];
        if (it->key[0] == '\0') continue;
        if (emitted++ > 0U) jbuf_append_raw(&jb, ",");
        if (it->priority == MZT_ART_PRIO_CRITICAL) n_crit++;
        else if (it->priority == MZT_ART_PRIO_PREFETCH) n_pref++;
        else n_vp++;
        if (it->force_check) n_force++;
        const char *src_str = (it->source == MZT_ART_SRC_CURRENT) ? "current"
                            : (it->source == MZT_ART_SRC_EXTENSION ? "extension" : "local");
        const char *prio_str = (it->priority == MZT_ART_PRIO_CRITICAL) ? "critical"
                             : (it->priority == MZT_ART_PRIO_PREFETCH ? "prefetch" : "viewport");
        int tier = mzt_artwork_canonical_tier(it->tier > 0 ? it->tier : 256,
                                              it->source == MZT_ART_SRC_CURRENT);
        jbuf_append_raw(&jb, "{\"key\":");
        const mzt_art_entry *prev = mzt_ipc_artwork_entry(&c->st, it->key);
        bool continuing = prev && prev->sync_epoch == c->st.art_sync_epoch &&
                          prev->request_generation && !it->force_check && !prev->needs_recheck &&
                          ((prev->status == MZT_ART_PENDING && prev->requested_tier == tier) ||
                           (prev->status == MZT_ART_READY && it->resident)) &&
                          prev->catalogue_serial == it->serial &&
                          (it->source != MZT_ART_SRC_CURRENT || prev->current_generation == c->st.current_artwork_generation);
        generations[i] = continuing ? prev->request_generation : epoch;
        char wire_key[288];
        snprintf(wire_key, sizeof(wire_key), "%llu:%s", (unsigned long long)generations[i], it->key);
        jbuf_append_quoted(&jb, wire_key);
        jbuf_append_raw(&jb, ",\"source\":");
        jbuf_append_quoted(&jb, src_str);
        jbuf_append_raw(&jb, ",\"priority\":");
        jbuf_append_quoted(&jb, prio_str);
        {
            char tbuf[64];
            snprintf(tbuf, sizeof(tbuf), ",\"tier\":%d,\"resident\":%s",
                     tier, it->resident ? "true" : "false");
            jbuf_append_raw(&jb, tbuf);
        }
        if (!it->force_check) {
            const mzt_art_entry *cur_e = mzt_ipc_artwork_entry(&c->st, it->key);
            if (cur_e != NULL && cur_e->content_id[0] != '\0') {
                jbuf_append_raw(&jb, ",\"content_id\":");
                jbuf_append_quoted(&jb, cur_e->content_id);
            }
        }
        if (it->force_check) {
            jbuf_append_raw(&jb, ",\"force_check\":true");
        }
        if (it->recording_id != NULL && it->recording_id[0] != '\0') {
            jbuf_append_raw(&jb, ",\"recording_id\":");
            jbuf_append_quoted(&jb, it->recording_id);
        }
        if (it->release_id != NULL && it->release_id[0] != '\0') {
            jbuf_append_raw(&jb, ",\"release_id\":");
            jbuf_append_quoted(&jb, it->release_id);
        }
        if (it->listing_id != NULL && it->listing_id[0] != '\0') {
            jbuf_append_raw(&jb, ",\"listing_id\":");
            jbuf_append_quoted(&jb, it->listing_id);
        }
        if (it->media_uri != NULL && it->media_uri[0] != '\0') {
            jbuf_append_raw(&jb, ",\"media_uri\":");
            jbuf_append_quoted(&jb, it->media_uri);
        }
        jbuf_append_raw(&jb, it->prefer_release ? ",\"prefer_release\":true" : ",\"prefer_release\":false");
        if (it->source == MZT_ART_SRC_LOCAL) {
            const char *fp = (it->file_path != NULL && it->file_path[0] != '\0')
                ? it->file_path : (it->directory != NULL ? it->directory : "");
            if (fp[0] != '\0') {
                jbuf_append_raw(&jb, ",\"file_path\":");
                jbuf_append_quoted(&jb, fp);
            }
            if (it->directory != NULL && it->directory[0] != '\0') {
                jbuf_append_raw(&jb, ",\"directory\":");
                jbuf_append_quoted(&jb, it->directory);
            }
        } else if (it->source == MZT_ART_SRC_EXTENSION) {
            n_ext++;
            char parsed_ext[96];
            const char *eff_ext = (it->extension_id != NULL && it->extension_id[0] != '\0')
                ? it->extension_id
                : (ipc_extract_ext_id_from_uri(it->media_uri, parsed_ext, sizeof(parsed_ext)) ? parsed_ext : "");
            const char *eff_ref = (it->artwork_ref != NULL) ? it->artwork_ref : "";
            if (eff_ref[0] == '\0') n_refless_ext++;
            jbuf_append_raw(&jb, ",\"extension_id\":");
            jbuf_append_quoted(&jb, eff_ext);
            jbuf_append_raw(&jb, ",\"connection_id\":");
            jbuf_append_quoted(&jb, it->connection_id != NULL ? it->connection_id : "");
            jbuf_append_raw(&jb, ",\"artwork_ref\":");
            jbuf_append_quoted(&jb, eff_ref);
            if (it->artwork_sha256 != NULL && it->artwork_sha256[0] != '\0') {
                jbuf_append_raw(&jb, ",\"artwork_sha256\":");
                jbuf_append_quoted(&jb, it->artwork_sha256);
            }
            if (it->account_avatar) {
                jbuf_append_raw(&jb, ",\"account_avatar\":true");
            }
            if (it->route_id != NULL && it->route_id[0] != '\0') {
                jbuf_append_raw(&jb, ",\"route_id\":");
                jbuf_append_quoted(&jb, it->route_id);
            }
            if (it->artwork_handle != NULL && it->artwork_handle[0] != '\0') {
                jbuf_append_raw(&jb, ",\"artwork_handle\":");
                jbuf_append_quoted(&jb, it->artwork_handle);
                jbuf_append_raw(&jb, it->detail ? ",\"detail\":true" : ",\"detail\":false");
                if (it->serial > 0ULL) {
                    char sbuf[48];
                    snprintf(sbuf, sizeof(sbuf), ",\"serial\":%llu", (unsigned long long)it->serial);
                    jbuf_append_raw(&jb, sbuf);
                }
            }
        }
        jbuf_append_raw(&jb, "}");
    }
    jbuf_append_raw(&jb, "]}}");

    bool sent = !jb.failed && send_json_line_full(c, jb.data, REQ_ARTWORK_SYNC, 0, 0,
                                                  (int64_t)c->st.current_track_gen, NULL, NULL);
    jbuf_free(&jb);
    if (!sent) return false;

    if (c->st.debug_telemetry_enabled) {
        char extra[256];
        snprintf(extra, sizeof(extra),
                 "\"idle_ms\":%d,\"item_count\":%u,\"critical_count\":%u,\"viewport_count\":%u,"
                 "\"prefetch_count\":%u,\"force_count\":%u,\"extension_count\":%u,\"refless_ext_count\":%u",
                 idle_ms, (unsigned)emitted, n_crit, n_vp, n_pref, n_force, n_ext, n_refless_ext);
        telemetry_emit_fields(c, "umber.ipc.sync_emit", extra);
    }

    c->st.art_sync_epoch = epoch;
    double now = ipc_now_ms();
    for (size_t i = 0U; i < item_count; ++i) {
        const mzt_art_sync_item *it = &items[i];
        if (it->key[0] == '\0') continue;
        int tier = mzt_artwork_canonical_tier(it->tier > 0 ? it->tier : 256,
                                              it->source == MZT_ART_SRC_CURRENT);
        mzt_art_entry *e = art_cache_find_or_alloc(&c->st, it->key);
        if (e == NULL) continue;
        e->local_source = it->source == MZT_ART_SRC_LOCAL ||
                          (it->source == MZT_ART_SRC_CURRENT && c->st.current_path[0] == '/');
        bool continuing = e->request_generation == generations[i] && e->status == MZT_ART_PENDING;
        e->request_generation = generations[i];
        e->sync_epoch = epoch;
        e->catalogue_serial = it->serial;
        e->current_generation = c->st.current_artwork_generation;
        if (!it->resident) {
            if (!continuing) {
                bool was_ready = e->status == MZT_ART_READY;
                e->status = MZT_ART_PENDING;
                e->requested_tier = (int16_t)(tier > 32767 ? 32767 : tier);
                e->needs_recheck = false;
                e->last_check_ms = now;
                e->pending_since_ms = now;
                if (it->force_check && was_ready) {
                    e->damage_checked = true;
                }
            }
        }
        if (it->source == MZT_ART_SRC_CURRENT) {
            c->st.current_artwork_needs_recheck = false;
        }
    }
    return true;
}

const char *mzt_ipc_artwork_lookup(const mzt_ipc_state *st, const char *req_key,
                                   bool *out_pending, bool *out_resolved) {
    if (out_pending != NULL) *out_pending = false;
    if (out_resolved != NULL) *out_resolved = false;
    const mzt_art_entry *e = mzt_ipc_artwork_entry(st, req_key);
    if (e == NULL) return NULL;
    if (out_pending != NULL) *out_pending = (e->status == MZT_ART_PENDING);
    if (out_resolved != NULL) {
        *out_resolved = (e->status == MZT_ART_READY ||
                         e->status == MZT_ART_DEFINITIVE_MISS ||
                         e->status == MZT_ART_TRANSIENT_MISS);
    }
    if (e->path[0] != '\0') return e->path;
    return NULL;
}

bool mzt_ipc_artwork_resolve_local_ex(mzt_ipc *c, const char *req_key,
                                      const char *directory, const char *path,
                                      int size, bool force_check) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || req_key == NULL || req_key[0] == '\0') return false;
    if ((directory == NULL || directory[0] == '\0') && (path == NULL || path[0] == '\0')) return false;
    if (c->art_inflight >= MAX_ART_INFLIGHT) return false;

    size = mzt_artwork_canonical_tier(size > 0 ? size : 256, false);

    const mzt_art_entry *cur = mzt_ipc_artwork_entry(&c->st, req_key);
    if (cur != NULL) {
        if (!force_check && cur->status == MZT_ART_PENDING) return false;
        if (!force_check) {
            if (cur->status == MZT_ART_READY) {
                if (cur->delivered_tier >= size || cur->requested_tier >= size || cur->delivered_tier <= 0) {
                    return false;
                }
            } else if (cur->status != MZT_ART_NONE) {
                return false;
            }
        }
    }

    char qdir[1024], qpath[1024];
    if (mzt_json_quote(directory != NULL ? directory : "", qdir, sizeof(qdir)) == 0U) return false;
    if (mzt_json_quote(path != NULL ? path : "", qpath, sizeof(qpath)) == 0U) return false;

    char buf[2500];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"artwork-resolve\",\"args\":{\"source\":\"local\","
             "\"directory\":%s,\"path\":%s,\"size\":%d,\"delivery\":\"path\"%s}}",
             qdir, qpath, size, force_check ? ",\"force_check\":true" : "");
    if (!send_json_line_full(c, buf, REQ_ARTWORK_LOCAL, 0, 0, 0, req_key, NULL)) return false;

    mzt_art_entry *e = art_cache_find_or_alloc(&c->st, req_key);
    if (e != NULL) {
        double now = ipc_now_ms();
        bool was_ready = (e->status == MZT_ART_READY);
        e->request_generation = c->next_request_id - 1U;
        e->sync_epoch = 0;
        e->status = MZT_ART_PENDING;
        e->requested_tier = (int16_t)size;
        e->needs_recheck = false;
        e->local_source = true;
        e->last_check_ms = now;
        e->pending_since_ms = now;
        if (force_check && was_ready) e->damage_checked = true;
    }
    c->art_inflight++;
    return true;
}

bool mzt_ipc_artwork_resolve_local(mzt_ipc *c, const char *req_key,
                                   const char *directory, const char *path, int size) {
    return mzt_ipc_artwork_resolve_local_ex(c, req_key, directory, path, size, false);
}

bool mzt_ipc_artwork_resolve_current_ex(mzt_ipc *c, int size, bool force_check) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (c->art_current_inflight >= MAX_ART_CURRENT_INFLIGHT) return false;
    size = mzt_artwork_canonical_tier(size > 0 ? size : 256, true);
    const char *ckey = "__current__";
    const mzt_art_entry *cur = mzt_ipc_artwork_entry(&c->st, ckey);
    if (!force_check && cur != NULL && cur->status == MZT_ART_PENDING) return false;
    if (!force_check && cur != NULL && cur->status == MZT_ART_READY &&
        c->st.current_artwork_path[0] != '\0' &&
        (cur->delivered_tier >= size || cur->requested_tier >= size)) {
        return false;
    }

    char buf[320];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"artwork-resolve\",\"args\":{\"source\":\"current\","
             "\"size\":%d,\"delivery\":\"path\"%s}}",
             size, force_check ? ",\"force_check\":true" : "");
    if (!send_json_line_full(c, buf, REQ_ARTWORK_CURRENT, 0, 0,
                             (int64_t)c->st.current_track_gen, ckey, NULL)) {
        return false;
    }
    mzt_art_entry *e = art_cache_find_or_alloc(&c->st, ckey);
    if (e != NULL) {
        double now = ipc_now_ms();
        bool was_ready = (e->status == MZT_ART_READY);
        e->request_generation = c->next_request_id - 1U;
        e->sync_epoch = 0;
        e->status = MZT_ART_PENDING;
        e->requested_tier = (int16_t)size;
        e->needs_recheck = false;
        e->local_source = c->st.current_path[0] == '/';
        e->last_check_ms = now;
        e->pending_since_ms = now;
        if (force_check && was_ready) e->damage_checked = true;
    }
    c->st.current_artwork_needs_recheck = false;
    c->art_current_inflight++;
    return true;
}

bool mzt_ipc_artwork_resolve_current(mzt_ipc *c, int size) {
    return mzt_ipc_artwork_resolve_current_ex(c, size, false);
}

bool mzt_ipc_artwork_resolve_extension_cat(mzt_ipc *c, const char *req_key,
                                           const char *extension_id, const char *connection_id,
                                           const char *artwork_ref, const char *sha256,
                                           const char *route_id, const char *artwork_handle,
                                           bool detail, uint64_t serial,
                                           int size, bool force_check) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || req_key == NULL || req_key[0] == '\0' ||
        extension_id == NULL || extension_id[0] == '\0' ||
        artwork_ref == NULL || artwork_ref[0] == '\0') {
        return false;
    }
    if (c->art_inflight >= MAX_ART_INFLIGHT) return false;

    size = mzt_artwork_canonical_tier(size > 0 ? size : 256, false);

    const mzt_art_entry *cur = mzt_ipc_artwork_entry(&c->st, req_key);
    if (cur != NULL) {
        if (!force_check && cur->status == MZT_ART_PENDING) return false;
        if (!force_check) {
            if (cur->status == MZT_ART_READY) {
                if (cur->delivered_tier >= size || cur->requested_tier >= size || cur->delivered_tier <= 0) {
                    return false;
                }
            } else if (cur->status != MZT_ART_NONE) {
                return false;
            }
        }
    }

    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"artwork-resolve\",\"args\":{\"source\":\"extension\",\"extension_id\":");
    jbuf_append_quoted(&jb, extension_id);
    jbuf_append_raw(&jb, ",\"connection_id\":");
    jbuf_append_quoted(&jb, connection_id != NULL ? connection_id : "");
    jbuf_append_raw(&jb, ",\"artwork_ref\":");
    jbuf_append_quoted(&jb, artwork_ref);
    jbuf_append_raw(&jb, ",\"sha256\":");
    jbuf_append_quoted(&jb, sha256 != NULL ? sha256 : "");
    if (route_id != NULL && route_id[0] != '\0' && artwork_handle != NULL && artwork_handle[0] != '\0') {
        jbuf_append_raw(&jb, ",\"route_id\":");
        jbuf_append_quoted(&jb, route_id);
        jbuf_append_raw(&jb, ",\"artwork_handle\":");
        jbuf_append_quoted(&jb, artwork_handle);
        jbuf_append_raw(&jb, detail ? ",\"detail\":true" : ",\"detail\":false");
        if (serial > 0ULL) {
            char sbuf[48];
            snprintf(sbuf, sizeof(sbuf), ",\"serial\":%llu", (unsigned long long)serial);
            jbuf_append_raw(&jb, sbuf);
        }
    }
    {
        char tail[96];
        snprintf(tail, sizeof(tail), ",\"size\":%d,\"delivery\":\"path\"%s}}",
                 size, force_check ? ",\"force_check\":true" : "");
        jbuf_append_raw(&jb, tail);
    }
    bool sent = !jb.failed && send_json_line_full(c, jb.data, REQ_ARTWORK_EXT, 0, 0, 0, req_key, NULL);
    jbuf_free(&jb);
    if (!sent) return false;

    mzt_art_entry *e = art_cache_find_or_alloc(&c->st, req_key);
    if (e != NULL) {
        double now = ipc_now_ms();
        bool was_ready = (e->status == MZT_ART_READY);
        e->request_generation = c->next_request_id - 1U;
        e->sync_epoch = 0;
        e->status = MZT_ART_PENDING;
        e->requested_tier = (int16_t)size;
        e->needs_recheck = false;
        e->last_check_ms = now;
        e->pending_since_ms = now;
        if (force_check && was_ready) e->damage_checked = true;
    }
    c->art_inflight++;
    return true;
}

bool mzt_ipc_artwork_resolve_extension_ex(mzt_ipc *c, const char *req_key,
                                          const char *extension_id, const char *connection_id,
                                          const char *artwork_ref, const char *sha256,
                                          int size, bool force_check) {
    return mzt_ipc_artwork_resolve_extension_cat(c, req_key, extension_id, connection_id,
                                                 artwork_ref, sha256, NULL, NULL, false, 0ULL,
                                                 size, force_check);
}

bool mzt_ipc_artwork_resolve_extension(mzt_ipc *c, const char *req_key,
                                       const char *extension_id, const char *connection_id,
                                       const char *artwork_ref, const char *sha256, int size) {
    return mzt_ipc_artwork_resolve_extension_ex(c, req_key, extension_id, connection_id,
                                                artwork_ref, sha256, size, false);
}

static bool send_playlists_list_page(mzt_ipc *c, int offset, int limit, uint64_t serial) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (offset < 0) offset = 0;
    if (limit < 0) limit = 0;
    char buf[160];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"playlists-list\",\"args\":{\"offset\":%d,\"limit\":%d}}",
             offset, limit);
    if (offset == 0) {
        c->pl_list_req_push_rev = c->st.playlists_push_rev;
        copy_str(c->pl_list_req_store_generation, sizeof(c->pl_list_req_store_generation),
                 c->st.store_generation);
    }
    return send_json_line_full(c, buf, REQ_PLAYLISTS_LIST, offset, limit, (int64_t)serial, NULL, NULL);
}

static bool send_playlist_tracks_page_kind(mzt_ipc *c, req_kind kind, int64_t id,
                                           const char *core_id, int offset, int limit,
                                           uint64_t serial) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (offset < 0) offset = 0;
    if (limit < 0) limit = 0;
    char serial_key[32];
    snprintf(serial_key, sizeof(serial_key), "%llu", (unsigned long long)serial);
    char buf[512];
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"playlist-tracks\",\"args\":{\"core_id\":%s,\"offset\":%d,\"limit\":%d}}",
                 qc, offset, limit);
    } else {
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"playlist-tracks\",\"args\":{\"id\":%lld,\"offset\":%d,\"limit\":%d}}",
                 (long long)id, offset, limit);
    }
    if (offset == 0) {
        mzt_pl_stage *st = (kind == REQ_PLAYLIST_PREFETCH) ? &c->pl_prefetch : &c->pl_tracks;
        st->req_push_rev = c->st.playlists_push_rev;
        st->req_list_revision = c->st.playlist_list_revision;
        copy_str(st->req_store_generation, sizeof(st->req_store_generation), c->st.store_generation);
    }
    if (kind == REQ_PLAYLIST_PREFETCH && offset == 0) {
        free(c->pl_prefetch_req_line);
        c->pl_prefetch_req_line = strdup(buf);
    }
    return send_json_line_full(c, buf, kind, offset, limit, id, serial_key, core_id);
}

static bool send_playlist_tracks_page(mzt_ipc *c, int64_t id, const char *core_id, int offset, int limit,
                                      uint64_t serial) {
    return send_playlist_tracks_page_kind(c, REQ_PLAYLIST_TRACKS, id, core_id, offset, limit, serial);
}

static bool ipc_has_pending_kind(const mzt_ipc *c, req_kind kind) {
    if (c == NULL) return false;
    for (size_t i = 0U; i < c->pending_count; ++i) {
        if (c->pending[i].kind == kind) return true;
    }
    for (size_t i = 0U; i < c->reader_q_count; ++i) {
        size_t idx = (c->reader_q_head + i) % c->reader_q_cap;
        if (c->reader_q[idx].kind == kind) return true;
    }
    return false;
}

bool mzt_ipc_playlists_list_inflight(const mzt_ipc *c) {
    if (c == NULL || c->pl_list_serial == 0ULL) return false;
    for (size_t i = 0U; i < c->pending_count; ++i) {
        if (c->pending[i].kind == REQ_PLAYLISTS_LIST &&
            (uint64_t)c->pending[i].aux_id == c->pl_list_serial) {
            return true;
        }
    }
    for (size_t i = 0U; i < c->reader_q_count; ++i) {
        size_t idx = (c->reader_q_head + i) % c->reader_q_cap;
        if (c->reader_q[idx].kind == REQ_PLAYLISTS_LIST &&
            (uint64_t)c->reader_q[idx].aux_id == c->pl_list_serial) {
            return true;
        }
    }
    return false;
}

bool mzt_ipc_fetch_playlists(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    clear_playlists_list_stage(c);
    c->pl_list_restarts = 0;
    uint64_t serial = ++c->pl_list_serial;
    if (serial == 0ULL) serial = ++c->pl_list_serial;
    bool a = send_playlists_list_page(c, 0, 0, serial);
    bool b = send_json_line(c, "{\"command\":\"queue-snapshots-list\",\"args\":{}}", REQ_QUEUE_SNAPSHOTS, 0, 0);
    return a && b;
}

bool mzt_ipc_fetch_playlist_tracks(mzt_ipc *c, int64_t id, const char *core_id, int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (offset < 0) offset = 0;
    if (limit < 0) limit = 0;
    c->pl_prefetch_adopted = false;
    clear_playlist_tracks_stage(c);
    c->pl_tracks.restarts = 0;
    c->pl_tracks.auto_page = (offset == 0 && limit == 0);
    c->pl_tracks.req_id = id;
    copy_str(c->pl_tracks.req_core_id, sizeof(c->pl_tracks.req_core_id), core_id);
    uint64_t serial = ++c->pl_tracks.serial;
    if (serial == 0ULL) serial = ++c->pl_tracks.serial;
    return send_playlist_tracks_page(c, id, core_id, offset, limit, serial);
}

void mzt_ipc_playlist_cancel_visible_load(mzt_ipc *c) {
    if (c == NULL) return;
    clear_playlist_tracks_stage(c);
    c->pl_tracks.serial++;
    if (c->pl_tracks.serial == 0ULL) c->pl_tracks.serial++;
    c->pl_tracks.req_id = 0;
    c->pl_tracks.req_core_id[0] = '\0';
    c->pl_prefetch_adopted = false;
    c->st.read_failures[MZT_READ_SCOPE_PLAYLIST_TRACKS] = (mzt_read_failure){
        .has_data = (c->st.playlist_track_count > 0U || c->st.loaded_playlist_id > 0 ||
                     c->st.loaded_playlist_core_id[0] != '\0')
    };
    free(c->read_retry[MZT_READ_SCOPE_PLAYLIST_TRACKS].line);
    c->read_retry[MZT_READ_SCOPE_PLAYLIST_TRACKS] = (queued_reader_req){0};
    c->read_request_id[MZT_READ_SCOPE_PLAYLIST_TRACKS] = 0ULL;
}

void mzt_ipc_mark_playlist_tracks_stale(mzt_ipc *c) {
    if (c == NULL) return;
    c->st.playlist_tracks_stale = true;
    c->st.playlist_basis[0] = '\0';
}

bool mzt_ipc_prefetch_playlist_tracks(mzt_ipc *c, int64_t id, const char *core_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (id <= 0 && (core_id == NULL || core_id[0] == '\0')) return false;
    /* Never cancel or overwrite an in-flight adopted playlist load. */
    if (c->pl_prefetch_inflight && c->pl_prefetch_adopted) return false;
    clear_pl_stage(&c->pl_prefetch);
    c->pl_prefetch.restarts = 0;
    c->pl_prefetch.auto_page = true;
    c->pl_prefetch.req_id = id;
    copy_str(c->pl_prefetch.req_core_id, sizeof(c->pl_prefetch.req_core_id), core_id);
    c->pl_prefetch_adopted = false;
    uint64_t serial = ++c->pl_prefetch.serial;
    if (serial == 0ULL) serial = ++c->pl_prefetch.serial;
    bool ok = send_playlist_tracks_page_kind(c, REQ_PLAYLIST_PREFETCH, id, core_id, 0, 0, serial);
    c->pl_prefetch_inflight = ok;
    return ok;
}

bool mzt_ipc_playlist_adopt_prefetch(mzt_ipc *c, int64_t id, const char *core_id) {
    if (c == NULL || !c->pl_prefetch_inflight) return false;
    if (!playlist_identity_matches(c->pl_prefetch.req_id, c->pl_prefetch.req_core_id, id, core_id)) {
        return false;
    }
    /* Cancel any older visible playlist load so only the adopted prefetch commits. */
    clear_playlist_tracks_stage(c);
    c->pl_tracks.serial++;
    if (c->pl_tracks.serial == 0ULL) c->pl_tracks.serial++;
    c->pl_tracks.req_id = id;
    copy_str(c->pl_tracks.req_core_id, sizeof(c->pl_tracks.req_core_id), core_id);
    c->pl_prefetch_adopted = true;
    c->st.read_failures[MZT_READ_SCOPE_PLAYLIST_TRACKS] = (mzt_read_failure){0};
    queued_reader_req *retry = &c->read_retry[MZT_READ_SCOPE_PLAYLIST_TRACKS];
    free(retry->line);
    char *saved_line = c->pl_prefetch_req_line != NULL ? strdup(c->pl_prefetch_req_line) : strdup("{}");
    *retry = (queued_reader_req){.line = saved_line, .kind = REQ_PLAYLIST_TRACKS,
                                 .req_offset = 0, .req_limit = 0, .aux_id = id};
    copy_str(retry->aux_str, sizeof(retry->aux_str), core_id);
    return true;
}

bool mzt_ipc_playlist_prefetch_inflight(const mzt_ipc *c, int64_t *out_id,
                                        char *out_core_id, size_t core_cap) {
    if (c == NULL || !c->pl_prefetch_inflight) return false;
    if (out_id != NULL) *out_id = c->pl_prefetch.req_id;
    if (out_core_id != NULL && core_cap > 0U) {
        copy_str(out_core_id, core_cap, c->pl_prefetch.req_core_id);
    }
    return true;
}

bool mzt_ipc_playlist_prefetch_adopted(const mzt_ipc *c) {
    return c != NULL && c->pl_prefetch_inflight && c->pl_prefetch_adopted;
}

bool mzt_ipc_playlist_tracks_inflight_current(const mzt_ipc *c, int64_t id, const char *core_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (c->pl_tracks.serial == 0ULL) return false;
    if (c->pl_tracks.req_push_rev != c->st.playlists_push_rev) return false;
    if (strcmp(c->pl_tracks.req_store_generation, c->st.store_generation) != 0) return false;
    if (!playlist_identity_matches(c->pl_tracks.req_id, c->pl_tracks.req_core_id, id, core_id)) {
        return false;
    }
    char serial_key[32];
    snprintf(serial_key, sizeof(serial_key), "%llu", (unsigned long long)c->pl_tracks.serial);
    for (size_t i = 0U; i < c->pending_count; ++i) {
        if (c->pending[i].kind == REQ_PLAYLIST_TRACKS &&
            strcmp(c->pending[i].aux_key, serial_key) == 0) {
            return true;
        }
    }
    for (size_t i = 0U; i < c->reader_q_count; ++i) {
        size_t idx = (c->reader_q_head + i) % c->reader_q_cap;
        if (c->reader_q[idx].kind == REQ_PLAYLIST_TRACKS &&
            strcmp(c->reader_q[idx].aux_key, serial_key) == 0) {
            return true;
        }
    }
    return false;
}

mzt_pl_cache_hit mzt_ipc_playlist_cache_status(const mzt_ipc *c, int64_t id, const char *core_id) {
    if (c == NULL) return MZT_PL_CACHE_MISS;
    int idx = pl_lru_find(c, id, core_id);
    if (idx < 0) return MZT_PL_CACHE_MISS;
    const mzt_pl_lru_entry *e = &c->pl_lru[idx];
    if (strcmp(e->store_generation, c->st.store_generation) != 0) return MZT_PL_CACHE_MISS;
    return pl_lru_entry_current(&c->st, e) ? MZT_PL_CACHE_CURRENT : MZT_PL_CACHE_STALE;
}

mzt_pl_cache_hit mzt_ipc_playlist_cache_activate(mzt_ipc *c, int64_t id, const char *core_id) {
    if (c == NULL) return MZT_PL_CACHE_MISS;
    int idx = pl_lru_find(c, id, core_id);
    if (idx < 0) return MZT_PL_CACHE_MISS;
    mzt_ipc_state *s = &c->st;
    mzt_pl_lru_entry *e = &c->pl_lru[idx];
    if (strcmp(e->store_generation, s->store_generation) != 0) {
        pl_lru_remove_at(c, (size_t)idx);
        return MZT_PL_CACHE_MISS;
    }
    const bool current = pl_lru_entry_current(s, e);
    mzt_playlist_track *cloned = clone_playlist_tracks(e->tracks, e->track_count);
    if (e->track_count > 0U && cloned == NULL) return MZT_PL_CACHE_MISS;

    /* Supersede any older in-flight visible fetch or unrelated adopted prefetch. */
    mzt_ipc_playlist_cancel_visible_load(c);

    e->last_used_seq = ++c->pl_lru_clock;
    free_playlist_track_candidates(s);
    free(s->playlist_tracks);
    s->playlist_tracks = cloned;
    s->playlist_track_count = e->track_count;
    s->playlist_track_cap = e->track_count;
    ++s->playlist_tracks_serial;
    s->loaded_playlist_id = e->id;
    copy_str(s->loaded_playlist_core_id, sizeof(s->loaded_playlist_core_id), e->core_id);
    copy_str(s->loaded_playlist_store_generation, sizeof(s->loaded_playlist_store_generation),
             e->store_generation);
    s->playlist_tracks_revision = e->playlists_revision;
    s->playlist_tracks_push = e->playlists_push_rev;
    s->playlist_tracks_stale = !current;
    if (current) {
        copy_str(s->playlist_basis, sizeof(s->playlist_basis), e->playlist_basis);
    } else {
        s->playlist_basis[0] = '\0';
    }
    s->read_failures[MZT_READ_SCOPE_PLAYLIST_TRACKS] = (mzt_read_failure){.has_data = true};
    ++s->state_version;
    return current ? MZT_PL_CACHE_CURRENT : MZT_PL_CACHE_STALE;
}

size_t mzt_ipc_playlist_cache_bytes(const mzt_ipc *c) {
    return c != NULL ? c->pl_lru_bytes : 0U;
}

size_t mzt_ipc_playlist_cache_count(const mzt_ipc *c) {
    return c != NULL ? c->pl_lru_count : 0U;
}

bool mzt_ipc_playlist_play_ex(mzt_ipc *c, int64_t id, const char *core_id, int start_index,
                              const char *placement) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char args[448];
    char index_arg[48] = "";
    char place_arg[64] = "";
    if (start_index >= 0) snprintf(index_arg, sizeof(index_arg), ",\"index\":%d", start_index);
    if (placement != NULL && placement[0] != '\0') {
        char qpl[48];
        if (mzt_json_quote(placement, qpl, sizeof(qpl)) == 0U) return false;
        snprintf(place_arg, sizeof(place_arg), ",\"placement\":%s", qpl);
    }
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"core_id\":%s%s%s}", qc, index_arg, place_arg);
    } else {
        snprintf(args, sizeof(args), "{\"id\":%lld%s%s}", (long long)id, index_arg, place_arg);
    }
    return send_simple_action(c, "playlist-play", args, REQ_ACTION);
}

bool mzt_ipc_playlist_play(mzt_ipc *c, int64_t id, const char *core_id, int start_index) {
    return mzt_ipc_playlist_play_ex(c, id, core_id, start_index, NULL);
}

bool mzt_ipc_playlist_enqueue(mzt_ipc *c, int64_t id, const char *core_id, bool play_next) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char args[384];
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"core_id\":%s,\"play_next\":%s}", qc, play_next ? "true" : "false");
    } else {
        snprintf(args, sizeof(args), "{\"id\":%lld,\"play_next\":%s}", (long long)id, play_next ? "true" : "false");
    }
    return send_simple_action(c, "playlist-enqueue", args, REQ_ACTION);
}

bool mzt_ipc_playlist_albums(mzt_ipc *c, const mzt_playlist_album *albums, size_t count,
                             const mzt_playlist_info *target, const char *name) {
    if (!c || c->st.conn != MZT_CONN_CONNECTED || c->st.protocol_version < 2 ||
        c->st.album_write_pending || !albums || !count) return false;
    if (target) {
        if (target->id <= 0 || (target->is_core && !target->core_id[0])) return false;
    } else if (!name || !name[0] || !c->st.playlist_editions) {
        /* A runtime without edition support could interpret this as an empty create. */
        return false;
    }
    mzt_jbuf args = {0};
    jbuf_append_raw(&args, "{\"albums\":[");
    for (size_t i = 0; i < count; ++i) {
        if (i) jbuf_append_raw(&args, ",");
        jbuf_append_quoted(&args, albums[i].key);
    }
    jbuf_append_raw(&args, "],\"album_artists\":[");
    for (size_t i = 0; i < count; ++i) {
        if (i) jbuf_append_raw(&args, ",");
        jbuf_append_quoted(&args, albums[i].artist);
    }
    jbuf_append_raw(&args, "],\"store_generation\":");
    jbuf_append_quoted(&args, c->st.store_generation);
    jbuf_append_raw(&args, ",\"library_revision\":");
    jbuf_append_i64(&args, (int64_t)c->st.lib_album_revision);
    if (target) {
        jbuf_append_raw(&args, ",\"playlists_revision\":");
        jbuf_append_i64(&args, (int64_t)c->st.playlist_list_revision);
        jbuf_append_raw(&args, ",\"id\":");
        jbuf_append_i64(&args, target->id);
        if (target->core_id[0]) {
            jbuf_append_raw(&args, ",\"core_id\":");
            jbuf_append_quoted(&args, target->core_id);
        }
    } else {
        jbuf_append_raw(&args, ",\"name\":");
        jbuf_append_quoted(&args, name);
    }
    jbuf_append_raw(&args, "}");
    const bool sent = !args.failed && send_dynamic_action_full(c, target ? "playlist-add-items" : "playlist-create",
        args.data, REQ_PLAYLIST_ALBUMS, target ? target->id : 0, c->st.store_generation, target ? target->core_id : NULL);
    jbuf_free(&args);
    c->st.album_write_pending = sent;
    return sent;
}

static size_t append_playlist_add_items_json(mzt_jbuf *jb, const mzt_playlist_add_item *items,
                                             size_t count, bool include_paths) {
    size_t valid = 0U;
    if (items == NULL || count == 0U) return 0U;
    if (include_paths) {
        jbuf_append_raw(jb, ",\"paths\":[");
        for (size_t i = 0U; i < count; ++i) {
            if (items[i].path[0] == '\0') continue;
            if (valid > 0U) jbuf_append_raw(jb, ",");
            jbuf_append_quoted(jb, items[i].path);
            valid++;
        }
        jbuf_append_raw(jb, "]");
        if (valid == 0U) return 0U;
    }
    jbuf_append_raw(jb, ",\"items\":[");
    size_t emitted = 0U;
    for (size_t i = 0U; i < count; ++i) {
        const mzt_playlist_add_item *it = &items[i];
        if (it->path[0] == '\0') continue;
        if (emitted > 0U) jbuf_append_raw(jb, ",");
        jbuf_append_raw(jb, "{\"path\":");
        jbuf_append_quoted(jb, it->path);
        if (it->ext_connection_id[0] != '\0') {
            jbuf_append_raw(jb, ",\"extension_connection_id\":");
            jbuf_append_quoted(jb, it->ext_connection_id);
        }
        if (it->recording_id[0] != '\0') {
            jbuf_append_raw(jb, ",\"recording_id\":");
            jbuf_append_quoted(jb, it->recording_id);
        }
        if (it->listing_id[0] != '\0') {
            jbuf_append_raw(jb, ",\"listing_id\":");
            jbuf_append_quoted(jb, it->listing_id);
        }
        if (it->title[0] != '\0') {
            jbuf_append_raw(jb, ",\"title\":");
            jbuf_append_quoted(jb, it->title);
        }
        if (it->artist[0] != '\0') {
            jbuf_append_raw(jb, ",\"artist\":");
            jbuf_append_quoted(jb, it->artist);
        }
        if (it->album[0] != '\0') {
            jbuf_append_raw(jb, ",\"album\":");
            jbuf_append_quoted(jb, it->album);
        }
        if (it->duration_sec > 0.0) {
            int64_t ms = (int64_t)(it->duration_sec * 1000.0 + 0.5);
            if (ms > 0) {
                jbuf_append_raw(jb, ",\"duration_ms\":");
                jbuf_append_i64(jb, ms);
            }
        }
        if (it->has_catalogue_coords && it->catalogue_route[0] != '\0' && it->catalogue_serial > 0U) {
            jbuf_append_raw(jb, ",\"route_id\":");
            jbuf_append_quoted(jb, it->catalogue_route);
            jbuf_append_raw(jb, ",\"serial\":");
            jbuf_append_i64(jb, (int64_t)it->catalogue_serial);
            jbuf_append_raw(jb, it->catalogue_detail ? ",\"detail\":true" : ",\"detail\":false");
            if (it->catalogue_row >= 0) {
                jbuf_append_raw(jb, ",\"row\":");
                jbuf_append_i64(jb, (int64_t)it->catalogue_row);
            }
        }
        jbuf_append_raw(jb, "}");
        emitted++;
    }
    jbuf_append_raw(jb, "]");
    return emitted;
}

bool mzt_ipc_playlist_create_with_items(mzt_ipc *c, const char *name, const char *comment,
                                        const mzt_playlist_add_item *items, size_t item_count) {
    if (c == NULL || name == NULL || name[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        if (s->playlist_count >= s->playlist_cap) {
            size_t ncap = s->playlist_cap == 0U ? 16U : s->playlist_cap * 2U;
            mzt_playlist_info *np = (mzt_playlist_info *)realloc(s->playlists, ncap * sizeof(*np));
            if (np == NULL) return false;
            s->playlists = np;
            s->playlist_cap = ncap;
        }
        mzt_playlist_info *p = &s->playlists[s->playlist_count++];
        memset(p, 0, sizeof(*p));
        p->id = (int64_t)s->playlist_count;
        copy_str(p->name, sizeof(p->name), name);
        if (comment != NULL) (void)mzt_comment_assign(&p->comment, &p->comment_truncated, comment, strlen(comment));
        p->track_count = (int)item_count;
        s->playlists_loaded = true;
        s->playlists_push_rev++;
        s->state_version++;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"name\":");
    jbuf_append_quoted(&jb, name);
    jbuf_append_raw(&jb, ",\"comment\":");
    jbuf_append_quoted(&jb, comment != NULL ? comment : "");
    if (items != NULL && item_count > 0U) {
        (void)append_playlist_add_items_json(&jb, items, item_count, true);
    }
    jbuf_append_raw(&jb, "}");
    bool ok = !jb.failed && send_dynamic_action(c, "playlist-create", jb.data, REQ_PLAYLIST_MUTATE);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_playlist_create_with_paths(mzt_ipc *c, const char *name, const char *comment,
                                        const char *const *paths, size_t path_count) {
    if (c == NULL || name == NULL || name[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        if (s->playlist_count >= s->playlist_cap) {
            size_t ncap = s->playlist_cap == 0U ? 16U : s->playlist_cap * 2U;
            mzt_playlist_info *np = (mzt_playlist_info *)realloc(s->playlists, ncap * sizeof(*np));
            if (np == NULL) return false;
            s->playlists = np;
            s->playlist_cap = ncap;
        }
        mzt_playlist_info *p = &s->playlists[s->playlist_count++];
        memset(p, 0, sizeof(*p));
        p->id = (int64_t)s->playlist_count;
        copy_str(p->name, sizeof(p->name), name);
        if (comment != NULL) (void)mzt_comment_assign(&p->comment, &p->comment_truncated, comment, strlen(comment));
        p->track_count = (int)path_count;
        s->playlists_loaded = true;
        s->playlists_push_rev++;
        s->state_version++;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"name\":");
    jbuf_append_quoted(&jb, name);
    jbuf_append_raw(&jb, ",\"comment\":");
    jbuf_append_quoted(&jb, comment != NULL ? comment : "");
    if (paths != NULL && path_count > 0U) {
        jbuf_append_raw(&jb, ",\"paths\":[");
        size_t added = 0U;
        for (size_t i = 0U; i < path_count; ++i) {
            if (paths[i] == NULL || paths[i][0] == '\0') continue;
            if (added > 0U) jbuf_append_raw(&jb, ",");
            jbuf_append_quoted(&jb, paths[i]);
            added++;
        }
        jbuf_append_raw(&jb, "]");
    }
    jbuf_append_raw(&jb, "}");
    bool ok = !jb.failed && send_dynamic_action(c, "playlist-create", jb.data, REQ_PLAYLIST_MUTATE);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_playlist_create(mzt_ipc *c, const char *name, const char *comment) {
    return mzt_ipc_playlist_create_with_paths(c, name, comment, NULL, 0U);
}

bool mzt_ipc_playlist_rename(mzt_ipc *c, int64_t id, const char *core_id, const char *new_name) {
    if (c == NULL || new_name == NULL || new_name[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        for (size_t i = 0U; i < s->playlist_count; ++i) {
            bool match = (core_id != NULL && core_id[0] != '\0' && strcmp(s->playlists[i].core_id, core_id) == 0) ||
                         (id > 0 && s->playlists[i].id == id);
            if (match) {
                copy_str(s->playlists[i].name, sizeof(s->playlists[i].name), new_name);
                s->playlists_push_rev++;
                s->state_version++;
                return true;
            }
        }
        return false;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{");
    if (core_id != NULL && core_id[0] != '\0') {
        jbuf_append_raw(&jb, "\"core_id\":");
        jbuf_append_quoted(&jb, core_id);
    } else {
        jbuf_append_raw(&jb, "\"id\":");
        jbuf_append_i64(&jb, id);
    }
    jbuf_append_raw(&jb, ",\"name\":");
    jbuf_append_quoted(&jb, new_name);
    jbuf_append_raw(&jb, "}");
    bool ok = !jb.failed && send_dynamic_action(c, "playlist-rename", jb.data, REQ_PLAYLIST_MUTATE);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_playlist_delete(mzt_ipc *c, int64_t id, const char *core_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char args[384];
    if (core_id != NULL && core_id[0] != '\0') {
        char qc[256];
        if (mzt_json_quote(core_id, qc, sizeof(qc)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"core_id\":%s}", qc);
    } else {
        snprintf(args, sizeof(args), "{\"id\":%lld}", (long long)id);
    }
    return send_simple_action(c, "playlist-delete", args, REQ_PLAYLIST_MUTATE);
}

bool mzt_ipc_snapshot_restore(mzt_ipc *c, const char *key, int play_index) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || key == NULL || key[0] == '\0') return false;
    char qk[384];
    if (mzt_json_quote(key, qk, sizeof(qk)) == 0U) return false;
    char args[512];
    if (play_index >= 0) {
        snprintf(args, sizeof(args), "{\"key\":%s,\"play_index\":%d}", qk, play_index);
    } else {
        snprintf(args, sizeof(args), "{\"key\":%s}", qk);
    }
    return send_simple_action(c, "queue-snapshot-restore", args, REQ_ACTION);
}

bool mzt_ipc_fetch_snapshot_tracks(mzt_ipc *c, const char *key, int offset, int limit) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || key == NULL || key[0] == '\0') return false;
    if (offset < 0) offset = 0;
    if (limit < 0) limit = 0;
    char qk[384];
    if (mzt_json_quote(key, qk, sizeof(qk)) == 0U) return false;
    char buf[640];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"queue-snapshot-tracks\",\"args\":{\"key\":%s,\"offset\":%d,\"limit\":%d}}",
             qk, offset, limit);
    return send_json_line_full(c, buf, REQ_SNAPSHOT_TRACKS, offset, limit, 0, NULL, key);
}

bool mzt_ipc_snapshot_save_as(mzt_ipc *c, const char *name) {
    if (c == NULL || name == NULL || name[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        if (s->snapshot_count >= s->snapshot_cap) {
            size_t ncap = s->snapshot_cap == 0U ? 16U : s->snapshot_cap * 2U;
            mzt_snapshot_info *ns = (mzt_snapshot_info *)realloc(s->snapshots, ncap * sizeof(*ns));
            if (ns == NULL) return false;
            s->snapshots = ns;
            s->snapshot_cap = ncap;
        }
        mzt_snapshot_info *sn = &s->snapshots[s->snapshot_count++];
        memset(sn, 0, sizeof(*sn));
        snprintf(sn->key, sizeof(sn->key), "demo_saved_%zu", s->snapshot_count);
        copy_str(sn->kind, sizeof(sn->kind), "saved");
        copy_str(sn->name, sizeof(sn->name), name);
        sn->track_count = (int)s->queue_count;
        s->snapshots_loaded = true;
        s->playlists_push_rev++;
        s->state_version++;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"name\":");
    jbuf_append_quoted(&jb, name);
    jbuf_append_raw(&jb, "}");
    bool ok = !jb.failed && send_dynamic_action(c, "queue-snapshot-save-as", jb.data, REQ_PLAYLIST_MUTATE);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_snapshot_remove(mzt_ipc *c, const char *key) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || key == NULL || key[0] == '\0') return false;
    char qk[384];
    if (mzt_json_quote(key, qk, sizeof(qk)) == 0U) return false;
    char args[512];
    snprintf(args, sizeof(args), "{\"keys\":[%s]}", qk);
    return send_simple_action(c, "queue-snapshots-remove", args, REQ_PLAYLIST_MUTATE);
}

bool mzt_ipc_fetch_files_roots(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"files-roots\",\"args\":{}}", REQ_FILES_ROOTS, 0, 0);
}

bool mzt_ipc_files_roots_inflight(const mzt_ipc *c) {
    return ipc_has_pending_kind(c, REQ_FILES_ROOTS);
}

bool mzt_ipc_fetch_files_list(mzt_ipc *c, const char *mode, const char *directory,
                              int offset, int limit) {
    return mzt_ipc_fetch_files_page(c, mode, directory, offset, limit, false);
}

bool mzt_ipc_fetch_files_page(mzt_ipc *c, const char *mode, const char *directory,
                              int offset, int limit, bool show_unsupported) {
    if (!c || c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_ipc_state *s = &c->st;
    const bool system = mode && !strcmp(mode, "system");
    if (!directory) directory = "";
    if (strlen(directory) >= PATH_MAX || offset < 0 || offset > 10000000) return false;
    if (!system) show_unsupported = false;
    if (offset && (offset != s->files_offset || s->files_loaded || system != c->files_system ||
                   strcmp(directory, s->files_directory) || s->files_show_unsupported != show_unsupported)) return false;
    if (limit <= 0 || limit > 500) limit = 500;
    char qd[PATH_MAX * 6 + 4], buf[sizeof(qd) + 256];
    if (!mzt_json_quote(directory, qd, sizeof(qd))) return false;
    snprintf(buf, sizeof(buf),
             "{\"command\":\"files-list\",\"args\":{\"mode\":\"%s\",\"directory\":%s,"
             "\"offset\":%d,\"limit\":%d,\"page_entries\":true,\"show_unsupported\":%s}}",
             system ? "system" : "library", qd, offset, limit, show_unsupported ? "true" : "false");
    int64_t serial = c->files_list_serial + 1;
    if (!send_json_line_full(c, buf, REQ_FILES_LIST, offset, limit, serial, NULL, NULL)) return false;
    c->files_list_serial = serial;
    if (c->files != NULL) c->files->shown = false;
    c->files_system = system;
    c->files_restart = false;
    s->files_read = MZT_READ_LOADING;
    s->files_loaded = false;
    s->read_failures[MZT_READ_SCOPE_FILES] = (mzt_read_failure){0};
    if (!offset) {
        if (directory != s->files_directory) copy_str(s->files_directory, sizeof(s->files_directory), directory);
        s->files_offset = 0;
        s->files_total = 0;
        s->files_entry_count = 0U;
        s->files_show_unsupported = show_unsupported;
        s->files_request_generation = s->connection_generation;
    }
    return true;
}

static bool send_history_read(mzt_ipc *c, const char *line, req_kind kind, int offset, int limit,
                              int64_t serial, mzt_read_state *state) {
    bool ok = line != NULL && send_json_line_full(c, line, kind, offset, limit, serial, NULL, NULL);
    *state = ok ? MZT_READ_LOADING : MZT_READ_ERROR;
    c->st.state_version++;
    return ok;
}

bool mzt_ipc_fetch_history(mzt_ipc *c, int offset, int limit, const char *filter,
                           const char (*destinations)[96], size_t count) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 200;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"history-list\",\"args\":{\"offset\":");
    jbuf_append_i64(&jb, offset);
    jbuf_append_raw(&jb, ",\"limit\":");
    jbuf_append_i64(&jb, limit);
    jbuf_append_raw(&jb, ",\"filter\":");
    jbuf_append_quoted(&jb, filter != NULL ? filter : "");
    if (offset == 0)
        copy_str(c->st.history_generation, sizeof(c->st.history_generation), c->st.store_generation);
    jbuf_append_raw(&jb, ",\"delivery_scope_only\":true,\"store_generation\":");
    jbuf_append_quoted(&jb, c->st.history_generation);
    if (count == 1U) {
        jbuf_append_raw(&jb, ",\"destination_id\":");
        jbuf_append_quoted(&jb, destinations[0]);
    } else if (count > 1U) {
        jbuf_append_raw(&jb, ",\"destination_ids\":[");
        for (size_t i = 0U; i < count; ++i) {
            if (i != 0U) jbuf_append_raw(&jb, ",");
            jbuf_append_quoted(&jb, destinations[i]);
        }
        jbuf_append_raw(&jb, "]");
    }
    jbuf_append_raw(&jb, "}}");
    if (offset == 0) {
        if (jb.failed || !is_same_base_read(c, MZT_READ_SCOPE_HISTORY, jb.data)) {
            c->st.history_loaded = false;
            c->st.history_total_listens = 0;
            c->st.history_has_more = false;
            c->st.history_count = 0U;
        }
        c->st.history_query_serial++;
    }
    c->hist_prefetch.adopted = false;
    c->hist_prefetch.adopted_list_serial = 0;
    if (c->hist_prefetch.valid) clear_hist_prefetch(c);
    bool ok = send_history_read(c, jb.failed ? NULL : jb.data, REQ_HISTORY_LIST, offset, limit,
                                ++c->history_list_serial, &c->st.history_read);
    jbuf_free(&jb);
    return ok;
}

static bool hist_dests_match(const mzt_hist_prefetch_buf *pf,
                             const char (*destinations)[96], size_t count) {
    if (pf->dest_count != count) return false;
    for (size_t i = 0U; i < count; ++i) {
        if (strcmp(pf->destinations[i], destinations[i]) != 0) return false;
    }
    return true;
}

static bool hist_prefetch_matches(const mzt_hist_prefetch_buf *pf, const mzt_ipc_state *s,
                                  const char (*destinations)[96], size_t count) {
    if (!pf || !s) return false;
    return pf->connection_generation == s->connection_generation &&
           pf->scrobble_push_rev == s->scrobble_push_rev &&
           strcmp(pf->store_generation, s->store_generation) == 0 &&
           hist_dests_match(pf, destinations, count);
}

bool mzt_ipc_history_prefetch_current(const mzt_ipc *c, const char (*destinations)[96],
                                      size_t count, double now_ms) {
    if (c == NULL || !c->hist_prefetch.valid) return false;
    if (now_ms - c->hist_prefetch.fetched_at_ms >= 30000.0) return false;
    return hist_prefetch_matches(&c->hist_prefetch, &c->st, destinations, count);
}

bool mzt_ipc_history_prefetch_inflight(const mzt_ipc *c) {
    return c != NULL && c->hist_prefetch.inflight;
}

bool mzt_ipc_prefetch_history(mzt_ipc *c, int limit, const char (*destinations)[96],
                              size_t count, double now_ms) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    if (limit <= 0 || limit > 200) limit = 200;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"history-list\",\"args\":{\"offset\":0,\"limit\":");
    jbuf_append_i64(&jb, limit);
    jbuf_append_raw(&jb, ",\"filter\":\"\",\"delivery_scope_only\":true,\"store_generation\":");
    jbuf_append_quoted(&jb, c->st.store_generation);
    if (count == 1U) {
        jbuf_append_raw(&jb, ",\"destination_id\":");
        jbuf_append_quoted(&jb, destinations[0]);
    } else if (count > 1U) {
        jbuf_append_raw(&jb, ",\"destination_ids\":[");
        for (size_t i = 0U; i < count; ++i) {
            if (i != 0U) jbuf_append_raw(&jb, ",");
            jbuf_append_quoted(&jb, destinations[i]);
        }
        jbuf_append_raw(&jb, "]");
    }
    jbuf_append_raw(&jb, "}}");
    uint64_t next_serial = c->hist_prefetch.serial + 1ULL;
    if (next_serial == 0ULL) next_serial = 1ULL;
    clear_hist_prefetch(c);
    if (count > 0U && destinations != NULL) {
        c->hist_prefetch.destinations = (char (*)[96])calloc(count, sizeof(*c->hist_prefetch.destinations));
        if (c->hist_prefetch.destinations == NULL) {
            jbuf_free(&jb);
            return false;
        }
        memcpy(c->hist_prefetch.destinations, destinations, count * sizeof(*c->hist_prefetch.destinations));
        c->hist_prefetch.dest_count = count;
    }
    c->hist_prefetch.serial = next_serial;
    c->hist_prefetch.req_limit = limit;
    c->hist_prefetch.req_line = (!jb.failed && jb.data != NULL) ? strdup(jb.data) : NULL;
    c->hist_prefetch.connection_generation = c->st.connection_generation;
    c->hist_prefetch.scrobble_push_rev = c->st.scrobble_push_rev;
    copy_str(c->hist_prefetch.store_generation, sizeof(c->hist_prefetch.store_generation), c->st.store_generation);
    c->hist_prefetch.fetched_at_ms = now_ms;
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_HISTORY_PREFETCH, 0, limit,
                                                (int64_t)next_serial, NULL, NULL);
    jbuf_free(&jb);
    c->hist_prefetch.inflight = ok;
    if (!ok) clear_hist_prefetch(c);
    return ok;
}

mzt_prefetch_adopt mzt_ipc_adopt_history_prefetch(mzt_ipc *c, const char (*destinations)[96],
                                                  size_t count, double now_ms) {
    if (c == NULL) return MZT_PREFETCH_ADOPT_MISS;
    mzt_hist_prefetch_buf *pf = &c->hist_prefetch;
    if (pf->valid) {
        if (now_ms - pf->fetched_at_ms < 30000.0 &&
            hist_prefetch_matches(pf, &c->st, destinations, count)) {
            promote_history_prefetch_to_visible(c);
            return MZT_PREFETCH_ADOPT_HIT;
        }
        clear_hist_prefetch(c);
        return MZT_PREFETCH_ADOPT_MISS;
    }
    if (pf->inflight && hist_prefetch_matches(pf, &c->st, destinations, count)) {
        int64_t serial = ++c->history_list_serial;
        pf->adopted = true;
        pf->adopted_list_serial = serial;
        copy_str(c->st.history_generation, sizeof(c->st.history_generation), c->st.store_generation);
        c->st.history_query_serial++;
        c->st.history_read = MZT_READ_LOADING;
        c->st.read_failures[MZT_READ_SCOPE_HISTORY] = (mzt_read_failure){0};
        queued_reader_req *retry = &c->read_retry[MZT_READ_SCOPE_HISTORY];
        free(retry->line);
        char *saved_line = pf->req_line != NULL ? strdup(pf->req_line) : strdup("{}");
        *retry = (queued_reader_req){.line = saved_line, .kind = REQ_HISTORY_LIST,
                                     .req_offset = 0, .req_limit = pf->req_limit > 0 ? pf->req_limit : 200,
                                     .aux_id = serial};
        free(c->read_base[MZT_READ_SCOPE_HISTORY]);
        c->read_base[MZT_READ_SCOPE_HISTORY] = pf->req_line != NULL ? strdup(pf->req_line) : NULL;
        return MZT_PREFETCH_ADOPT_INFLIGHT;
    }
    return MZT_PREFETCH_ADOPT_MISS;
}

bool mzt_ipc_prefetch_expire(mzt_ipc *c, double now_ms, double *out_next_expiry_ms) {
    if (out_next_expiry_ms != NULL) *out_next_expiry_ms = 0.0;
    if (c == NULL) return false;
    bool expired = false;
    double next_exp = 0.0;
    if (c->hist_prefetch.valid) {
        double rem = 30000.0 - (now_ms - c->hist_prefetch.fetched_at_ms);
        if (rem <= 0.0) {
            clear_hist_prefetch(c);
            expired = true;
        } else {
            next_exp = rem;
        }
    }
    if (out_next_expiry_ms != NULL) *out_next_expiry_ms = next_exp;
    return expired;
}

bool mzt_ipc_fetch_history_stats(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_history_read(c, "{\"command\":\"history-stats\",\"args\":{}}",
                             REQ_HISTORY_STATS, 0, 0, ++c->history_stats_serial, &c->st.history_stats_read);
}

bool mzt_ipc_fetch_scrobblers(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    c->scrobblers_refresh_needed = false;
    c->scrobblers_refresh_serial = 0;
    c->st.scrobblers_requested_rev = c->st.scrobble_push_rev;
    return send_history_read(c, "{\"command\":\"scrobblers-status\",\"args\":{}}",
                             REQ_SCROBBLERS_STATUS, 0, 0, ++c->scrobblers_serial, &c->st.scrobblers_read);
}

static pending_req *pending_scrobbler_toggle(mzt_ipc *c, const char *key) {
    for (size_t i = 0; i < c->pending_count; ++i) {
        pending_req *pr = &c->pending[i];
        if (pr->kind == REQ_SCROBBLER_TOGGLE && !pr->toggle_superseded &&
            !strcmp(pr->aux_key, key)) return pr;
    }
    return NULL;
}

static bool set_scrobbler_switch(mzt_ipc *c, const char *key, bool value) {
    if (c->st.conn == MZT_CONN_DEMO) {
        apply_scrobbler_switch(&c->st, key, value);
        ++c->st.state_version;
        return true;
    }
    const char *cmd = key[0] ? "scrobbler-set-enabled" : "scrobblers-set-offline";
    const char *flag = value ? "true" : "false";
    char quoted[580], args[640];
    if (key[0]) {
        if (!mzt_json_quote(key, quoted, sizeof(quoted))) return false;
        snprintf(args, sizeof(args), "{\"id\":%s,\"enabled\":%s}", quoted, flag);
    } else {
        snprintf(args, sizeof(args), "{\"offline\":%s}", flag);
    }
    if (c->st.conn != MZT_CONN_CONNECTED || c->st.protocol_version < 2 ||
        !send_simple_action(c, cmd, args, REQ_SCROBBLER_TOGGLE)) {
        scrobbler_switch_error(c, "Could not send the scrobbler setting.");
        return false;
    }
    /* Actions append one request synchronously. Only the latest request
     * for this switch can confirm it or report a rejection. */
    pending_req *sent = &c->pending[c->pending_count - 1];
    copy_str(sent->aux_key, sizeof(sent->aux_key), key);
    sent->toggle_value = value;
    sent->aux_id = c->scrobblers_authority;
    pending_req *previous = pending_scrobbler_toggle(c, key);
    if (previous && previous != sent) previous->toggle_superseded = true;
    else ++c->st.scrobbler_toggles_pending;
    c->st.scrobbler_notice[0] = '\0';
    c->st.scrobbler_notice_is_error = false;
    ++c->st.state_version;
    return true;
}

bool mzt_ipc_toggle_scrobbler(mzt_ipc *c, const char *id) {
    if (!c) return false;
    const mzt_scrobbler_dest *dest = id ? mzt_scrobbler_target(&c->st, id) : NULL;
    if (id && !dest) return false;
    if (!id && c->st.conn == MZT_CONN_CONNECTED && !c->st.scrobblers_offline_known && !c->st.scrobblers_loaded) {
        if (c->st.scrobblers_read != MZT_READ_LOADING) (void)mzt_ipc_fetch_scrobblers(c);
        scrobbler_switch_error(c, "Check Offline mode after scrobbler status loads.");
        return false;
    }
    pending_req *pending = pending_scrobbler_toggle(c, id ? id : "");
    bool current = dest ? dest->enabled : c->st.scrobblers_offline;
    if (pending && pending->aux_id == c->scrobblers_authority) current = pending->toggle_value;
    return id ? mzt_ipc_scrobbler_set_enabled(c, id, !current) : mzt_ipc_scrobblers_set_offline(c, !current);
}

bool mzt_ipc_scrobblers_set_offline(mzt_ipc *c, bool offline) {
    return c && set_scrobbler_switch(c, "", offline);
}

/* Detents before the acknowledgement advance the outstanding request.
 * A refresh from another writer supersedes the local target. */
void mzt_ipc_scrobble_wheel_target(const mzt_ipc *c, int *percent, int *seconds) {
    if (!c || !c->st.scrobble_threshold_pending) return;
    for (size_t i = c->pending_count; i > 0; --i) {
        const pending_req *pr = &c->pending[i - 1];
        if (pr->kind != REQ_SCROBBLER_THRESHOLD || pr->toggle_superseded) continue;
        if (pr->aux_id == c->scrobblers_authority) {
            *percent = pr->req_offset;
            *seconds = pr->req_limit;
        }
        break;
    }
}

bool mzt_ipc_scrobblers_set_threshold(mzt_ipc *c, int percent, int seconds) {
    if (c == NULL) return false;
    if (!scrobble_threshold_valid(percent, seconds)) {
        scrobbler_switch_error(c, "Scrobble threshold must be 1 to 100% and 1 to 3600 seconds.");
        ++c->st.state_version;
        return false;
    }
    if (c->st.conn == MZT_CONN_DEMO) {
        apply_scrobble_threshold(&c->st, percent, seconds);
        c->st.scrobbler_notice[0] = '\0';
        c->st.scrobbler_notice_is_error = false;
        ++c->st.scrobblers_revision;
        ++c->st.state_version;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) {
        scrobbler_switch_error(c, "Connect to the runtime to edit the scrobble threshold.");
        ++c->st.state_version;
        return false;
    }
    if (c->st.protocol_version < 2 || c->st.scrobble_threshold_unsupported) {
        if (c->st.hello_done) {
            c->st.scrobble_threshold_unsupported = true;
        }
        scrobbler_switch_error(c, "This runtime does not support editing the scrobble threshold.");
        ++c->st.state_version;
        return false;
    }
    char args[128];
    snprintf(args, sizeof(args), "{\"scrobble_percent\":%d,\"scrobble_min_secs\":%d}", percent, seconds);
    if (!send_simple_action(c, "scrobblers-set-threshold", args, REQ_SCROBBLER_THRESHOLD)) {
        scrobbler_switch_error(c, "Could not send the scrobble threshold setting.");
        ++c->st.state_version;
        return false;
    }
    pending_req *sent = &c->pending[c->pending_count - 1];
    sent->req_offset = percent;
    sent->req_limit = seconds;
    sent->aux_id = c->scrobblers_authority;
    for (size_t i = 0; i + 1 < c->pending_count; ++i) {
        if (c->pending[i].kind == REQ_SCROBBLER_THRESHOLD) {
            c->pending[i].toggle_superseded = true;
        }
    }
    c->st.scrobble_threshold_pending = true;
    c->st.scrobbler_notice[0] = '\0';
    c->st.scrobbler_notice_is_error = false;
    ++c->st.state_version;
    return true;
}

void mzt_ipc_apply_track_rating_ex(mzt_ipc *c, const char *path, const char *ext_id,
                                   const char *item_id, const char *conn_id, int rating0to100) {
    if (c == NULL) return;
    apply_track_rating_everywhere(&c->st, path, ext_id, item_id, conn_id, rating0to100);
    files_cache_rate(c, path, conn_id, rating0to100);
}

void mzt_ipc_apply_track_rating(mzt_ipc *c, const char *path, const char *ext_id,
                                const char *item_id, int rating0to100) {
    mzt_ipc_apply_track_rating_ex(c, path, ext_id, item_id, NULL, rating0to100);
}

bool mzt_ipc_ingest_json_line(mzt_ipc *c, const char *json_line) {
    if (c == NULL || json_line == NULL || json_line[0] == '\0') return false;
    size_t len = strlen(json_line);
    mzt_json *msg = mzt_json_parse(json_line, len);
    if (msg == NULL) return false;
    bool ok = handle_message(c, msg, json_line, len);
    mzt_json_free(msg);
    return ok;
}

bool mzt_ipc_rate_track_ex(mzt_ipc *c, const char *path, const char *conn_id,
                           int rating0to100, bool clear) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    if (rating0to100 < 0) rating0to100 = 0;
    if (rating0to100 > 100) rating0to100 = 100;
    const char *target_path = (path != NULL && path[0] != '\0') ? path : c->st.current_path;
    const char *target_conn = (conn_id != NULL && conn_id[0] != '\0')
        ? conn_id
        : ((path == NULL || path[0] == '\0') ? c->st.current_ext_connection_id : "");
    int prev_rating = -1;
    if (!find_pending_rate_baseline(c, target_path, target_conn, &prev_rating)) {
        prev_rating = lookup_cached_track_rating(&c->st, target_path, target_conn);
    }
    apply_track_rating_everywhere(&c->st, target_path, NULL, NULL,
                                  target_conn[0] != '\0' ? target_conn : NULL,
                                  clear ? -1 : rating0to100);
    if (c->st.conn == MZT_CONN_DEMO) return true;

    uint64_t cid = next_command_id(c);
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    char hdr[240];
    snprintf(hdr, sizeof(hdr),
             "{\"command\":\"rate\",\"client_id\":\"%s\",\"actor_id\":\"%s\",\"command_id\":%llu,\"args\":{",
             c->client_id, c->actor_id, (unsigned long long)cid);
    jbuf_append_raw(&jb, hdr);
    bool first = true;
    if (path != NULL && path[0] != '\0') {
        jbuf_append_raw(&jb, "\"path\":");
        jbuf_append_quoted(&jb, path);
        first = false;
    }
    if (conn_id != NULL && conn_id[0] != '\0') {
        if (!first) jbuf_append_raw(&jb, ",");
        jbuf_append_raw(&jb, "\"extension_connection_id\":");
        jbuf_append_quoted(&jb, conn_id);
        first = false;
    }
    if (!first) jbuf_append_raw(&jb, ",");
    if (clear) {
        jbuf_append_raw(&jb, "\"clear\":true}}");
    } else {
        char rbuf[48];
        snprintf(rbuf, sizeof(rbuf), "\"rating\":%d}}", rating0to100);
        jbuf_append_raw(&jb, rbuf);
    }
    if (jb.failed || jb.data == NULL) {
        jbuf_free(&jb);
        return false;
    }
    bool ok = send_json_line_full(c, jb.data, REQ_RATE, 0, 0, (int64_t)prev_rating,
                                  target_path, target_conn[0] != '\0' ? target_conn : NULL);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_rate_track(mzt_ipc *c, const char *path, int rating0to100, bool clear) {
    return mzt_ipc_rate_track_ex(c, path, NULL, rating0to100, clear);
}

static bool prefer_track(mzt_ipc *c, const char *path, const char *conn_id,
                         const char *preference, int64_t properties_serial) {
    if (c == NULL || preference == NULL || preference[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (conn_id_matches(c->st.current_ext_connection_id, conn_id) &&
        (path == NULL || path[0] == '\0' || strcmp(path, c->st.current_path) == 0)) {
        copy_str(c->st.current_preference, sizeof(c->st.current_preference),
                 strcmp(preference, "clear") == 0 ? "" : preference);
        c->st.state_version++;
    }
    if (c->st.conn == MZT_CONN_DEMO) return true;

    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{");
    bool first = true;
    if (path != NULL && path[0] != '\0') {
        jbuf_append_raw(&jb, "\"path\":");
        jbuf_append_quoted(&jb, path);
        first = false;
    }
    if (conn_id != NULL && conn_id[0] != '\0') {
        if (!first) jbuf_append_raw(&jb, ",");
        jbuf_append_raw(&jb, "\"extension_connection_id\":");
        jbuf_append_quoted(&jb, conn_id);
        first = false;
    }
    if (!first) jbuf_append_raw(&jb, ",");
    jbuf_append_raw(&jb, "\"preference\":");
    jbuf_append_quoted(&jb, preference);
    jbuf_append_raw(&jb, "}");
    if (jb.failed || jb.data == NULL) {
        jbuf_free(&jb);
        return false;
    }
    bool ok;
    if (properties_serial != 0) {
        ok = send_dynamic_action_full(c, "prefer", jb.data, REQ_PROPERTIES_PREFERENCE,
                                      properties_serial, path, preference);
    } else {
        ok = send_dynamic_action(c, "prefer", jb.data, REQ_ACTION);
    }
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_prefer_track_ex(mzt_ipc *c, const char *path, const char *conn_id,
                            const char *preference) {
    return prefer_track(c, path, conn_id, preference, 0);
}

bool mzt_ipc_prefer_track(mzt_ipc *c, const char *path, const char *preference) {
    return mzt_ipc_prefer_track_ex(c, path, NULL, preference);
}

bool mzt_ipc_rate_album(mzt_ipc *c, const char *album_artist, const char *album_title, const char *album_key,
                        int rating0to100, bool clear) {
    if (c == NULL || album_artist == NULL || album_title == NULL) return false;
    if (refuse_offline(c)) return false;
    if (rating0to100 < 0) rating0to100 = 0;
    if (rating0to100 > 100) rating0to100 = 100;
    if (c->st.conn == MZT_CONN_DEMO) return true;

    char qaa[512], qat[512], qkey[512];
    if (mzt_json_quote(album_artist, qaa, sizeof(qaa)) == 0U) return false;
    if (mzt_json_quote(album_title, qat, sizeof(qat)) == 0U) return false;
    if (mzt_json_quote(album_key != NULL ? album_key : "", qkey, sizeof(qkey)) == 0U) return false;
    char args[1700];
    if (clear) {
        snprintf(args, sizeof(args), "{\"album_artist\":%s,\"album_title\":%s,\"release\":%s,\"clear\":true}",
                 qaa, qat, qkey);
    } else {
        snprintf(args, sizeof(args), "{\"album_artist\":%s,\"album_title\":%s,\"release\":%s,\"rating\":%d}",
                 qaa, qat, qkey, rating0to100);
    }
    return send_simple_action(c, "rate-album", args, REQ_ACTION);
}

bool mzt_ipc_radio_status(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"radio-status\",\"args\":{}}", REQ_RADIO_STATUS, 0, 0);
}

bool mzt_ipc_radio_toggle(mzt_ipc *c, const char *artist, const char *seed_path) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.radio_active = !c->st.radio_active;
        c->st.state_version++;
        return true;
    }
    char args[1400];
    if (artist != NULL && artist[0] != '\0') {
        char qa[512];
        if (mzt_json_quote(artist, qa, sizeof(qa)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"artist\":%s}", qa);
    } else if (seed_path != NULL && seed_path[0] != '\0') {
        char qp[1024];
        if (mzt_json_quote(seed_path, qp, sizeof(qp)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"seed_paths\":[%s]}", qp);
    } else {
        copy_str(args, sizeof(args), "{}");
    }
    return send_simple_action(c, "radio-toggle", args, REQ_RADIO_STATUS);
}

bool mzt_ipc_start_radio(mzt_ipc *c, const char *path) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.radio_active = true;
        c->st.state_version++;
        return true;
    }
    char args[1200];
    if (path != NULL && path[0] != '\0') {
        char qp[1024];
        if (mzt_json_quote(path, qp, sizeof(qp)) == 0U) return false;
        snprintf(args, sizeof(args), "{\"path\":%s}", qp);
    } else {
        copy_str(args, sizeof(args), "{}");
    }
    return send_simple_action(c, "start-radio", args, REQ_ACTION);
}

bool mzt_ipc_start_taste_radio(mzt_ipc *c, const char *seed) {
    if (c == NULL || seed == NULL || seed[0] == '\0') return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"name\":");
    jbuf_append_quoted(&jb, seed);
    jbuf_append_raw(&jb, "}");
    bool ok = !jb.failed && send_dynamic_action(c, "start-taste-radio", jb.data, REQ_ACTION);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_start_artist_radio(mzt_ipc *c, const char *artist) {
    if (c == NULL || artist == NULL || artist[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.radio_active = true;
        c->st.state_version++;
        return true;
    }
    char qa[512];
    if (mzt_json_quote(artist, qa, sizeof(qa)) == 0U) return false;
    char args[600];
    snprintf(args, sizeof(args), "{\"artist\":%s}", qa);
    return send_simple_action(c, "start-artist-radio", args, REQ_ACTION);
}

bool mzt_ipc_stop_radio(mzt_ipc *c) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.radio_active = false;
        c->st.state_version++;
        return true;
    }
    return send_simple_action(c, "stop-radio", "{}", REQ_ACTION);
}

bool mzt_ipc_stop(mzt_ipc *c) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.is_playing = false;
        clear_active_details(c);
        c->st.current_track_gen++;
        copy_str(c->st.playback_state, sizeof(c->st.playback_state), "Stopped");
        c->st.elapsed_sec = 0.0;
        c->st.state_version++;
        return true;
    }
    return send_simple_action(c, "stop", "{}", REQ_ACTION);
}

bool mzt_ipc_library_scan_start_root(mzt_ipc *c, const char *root_path, int64_t root_id, bool force) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.scan_running = true;
        if (root_path != NULL && root_path[0] != '\0') {
            snprintf(c->st.scan_text, sizeof(c->st.scan_text), "Scanning %s...", root_path);
            snprintf(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Started scan of %s.", root_path);
        } else {
            copy_str(c->st.scan_text, sizeof(c->st.scan_text), "Scanning enabled source directories...");
            copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Started scan of enabled source directories.");
        }
        c->st.dialog_notice_is_error = false;
        c->st.dialog_notice_rev++;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"library-scan-start\",\"args\":{\"force\":");
    jbuf_append_raw(&jb, force ? "true" : "false");
    if (root_path != NULL && root_path[0] != '\0') {
        jbuf_append_raw(&jb, ",\"root\":");
        jbuf_append_quoted(&jb, root_path);
    }
    if (root_id > 0) {
        jbuf_append_raw(&jb, ",\"root_id\":");
        jbuf_append_i64(&jb, root_id);
    }
    jbuf_append_raw(&jb, "}}");
    char fallback[160];
    if (root_path != NULL && root_path[0] != '\0') {
        snprintf(fallback, sizeof(fallback), "Started scan of %s.", root_path);
    } else {
        snprintf(fallback, sizeof(fallback), "Started scan of enabled source directories.");
    }
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_LIB_SCAN_START, 0, 0, 0, NULL, fallback);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_library_scan_start(mzt_ipc *c, bool force) {
    return mzt_ipc_library_scan_start_root(c, NULL, 0, force);
}

bool mzt_ipc_library_scan_cancel(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_simple_action(c, "library-scan-cancel", "{}", REQ_ACTION);
}

bool mzt_ipc_library_scan_resume(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.scan_fill_paused = false;
        c->st.scan_running = true;
        copy_str(c->st.scan_text, sizeof(c->st.scan_text), "Resuming metadata fill...");
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_simple_action(c, "library-scan-resume", "{}", REQ_ACTION);
}

bool mzt_ipc_library_scan_discard(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.scan_fill_paused = false;
        c->st.scan_pending_fill_count = 0;
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Pending metadata fill discarded.");
        c->st.dialog_notice_is_error = false;
        c->st.dialog_notice_rev++;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_simple_action(c, "library-scan-discard", "{}", REQ_ACTION);
}

bool mzt_ipc_queue_deduplicate(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_simple_action(c, "queue-deduplicate", "{}", REQ_ACTION);
}

bool mzt_ipc_queue_collapse_play_next(mzt_ipc *c) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_simple_action(c, "queue-collapse-play-next", "{}", REQ_ACTION);
}

bool mzt_ipc_queue_move_many_anchored(mzt_ipc *c, const char *const *occurrences, const int *rows,
                                      size_t count, int destination, const char *after_occurrence) {
    if (c == NULL || count == 0U) return false;
    if (destination < 0) destination = 0;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        if (s->queue_count == 0U) return true;
        if (destination > (int)s->queue_count) destination = (int)s->queue_count;
        bool *picked = (bool *)calloc(s->queue_count, sizeof(bool));
        mzt_track *reordered = (mzt_track *)malloc(s->queue_count * sizeof(mzt_track));
        if (picked == NULL || reordered == NULL) {
            free(picked);
            free(reordered);
            return false;
        }
        for (size_t k = 0U; k < count; ++k) {
            bool matched = false;
            if (occurrences != NULL && occurrences[k] != NULL && occurrences[k][0] != '\0') {
                for (size_t i = 0U; i < s->queue_count; ++i) {
                    if (strcmp(s->queue_items[i].occurrence_id, occurrences[k]) == 0) {
                        picked[i] = true;
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched && rows != NULL && rows[k] >= 0 && (size_t)rows[k] < s->queue_count) {
                picked[rows[k]] = true;
            }
        }
        int cur_before = s->current_index;
        char cur_occ[128];
        copy_str(cur_occ, sizeof(cur_occ),
                 (cur_before >= 0 && (size_t)cur_before < s->queue_count)
                     ? s->queue_items[cur_before].occurrence_id
                     : "");
        size_t w = 0U;
        for (size_t i = 0U; i < (size_t)destination && i < s->queue_count; ++i) {
            if (!picked[i]) reordered[w++] = s->queue_items[i];
        }
        for (size_t i = 0U; i < s->queue_count; ++i) {
            if (picked[i]) reordered[w++] = s->queue_items[i];
        }
        for (size_t i = (size_t)destination; i < s->queue_count; ++i) {
            if (!picked[i]) reordered[w++] = s->queue_items[i];
        }
        memcpy(s->queue_items, reordered, s->queue_count * sizeof(mzt_track));
        free(picked);
        free(reordered);
        if (cur_occ[0] != '\0') {
            for (size_t i = 0U; i < s->queue_count; ++i) {
                if (strcmp(s->queue_items[i].occurrence_id, cur_occ) == 0) {
                    s->current_index = (int)i;
                    break;
                }
            }
        }
        demo_queue_reindex(s);
        return true;
    }

    if (c->st.conn != MZT_CONN_CONNECTED || occurrences == NULL) return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"occurrences\":[");
    for (size_t i = 0U; i < count; ++i) {
        if (!occurrences[i] || !occurrences[i][0] ||
            (destination > 0 && after_occurrence != NULL && after_occurrence[0] != '\0' &&
             strcmp(occurrences[i], after_occurrence) == 0)) {
            jbuf_free(&jb);
            return false;
        }
        if (i) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, occurrences[i]);
    }
    bool ok = queue_edit_destination_ex(&jb, &c->st, destination, after_occurrence) &&
              send_dynamic_action(c, "queue-move", jb.data, REQ_UNDO_REDO);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_queue_move_many(mzt_ipc *c, const char *const *occurrences, const int *rows,
                             size_t count, int destination) {
    return mzt_ipc_queue_move_many_anchored(c, occurrences, rows, count, destination, NULL);
}

bool mzt_ipc_queue_move(mzt_ipc *c, const char *occurrence_id, int fallback_row, int destination) {
    const char *occ_one[1] = {occurrence_id};
    int row_one[1] = {fallback_row};
    return mzt_ipc_queue_move_many(c,
                                   (occurrence_id != NULL && occurrence_id[0] != '\0') ? occ_one : NULL,
                                   fallback_row >= 0 ? row_one : NULL, 1U, destination);
}

static bool track_flags_set(mzt_ipc *c, const char *path, const char *flag, bool on,
                            int64_t properties_serial) {
    if (c == NULL || flag == NULL || flag[0] == '\0') return false;
    const char *p = (path != NULL && path[0] != '\0') ? path : c->st.current_path;
    if (p[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_track_details *d = &c->st.properties_details;
        if (properties_serial != 0) {
            if (strcmp(flag, "skip") == 0) d->skip = on;
            else if (strcmp(flag, "favorite") == 0) d->favorite = on;
            else if (strcmp(flag, "never_radio") == 0) d->never_radio = on;
            else if (strcmp(flag, "no_learn") == 0) d->no_learn = on;
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    char qp[1024], qf[64];
    if (mzt_json_quote(p, qp, sizeof(qp)) == 0U) return false;
    if (mzt_json_quote(flag, qf, sizeof(qf)) == 0U) return false;
    char args[2304];
    snprintf(args, sizeof(args), "{\"flag\":%s,\"on\":%s,\"value\":%s,\"path\":%s,\"paths\":[%s]}",
             qf, on ? "true" : "false", on ? "true" : "false", qp, qp);
    if (properties_serial != 0) {
        return send_dynamic_action_full(c, "track-flags-set", args, REQ_PROPERTIES_FLAG,
                                        properties_serial, p, flag);
    }
    return send_simple_action(c, "track-flags-set", args, REQ_ACTION);
}

bool mzt_ipc_track_flags_get(mzt_ipc *c, const char *path) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || path == NULL || path[0] == '\0') return false;
    c->st.track_flags_ready = false;
    copy_str(c->st.track_flags_path, sizeof(c->st.track_flags_path), path);
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"track-flags-get\",\"args\":{\"paths\":[");
    jbuf_append_quoted(&jb, path);
    jbuf_append_raw(&jb, "]}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_TRACK_FLAGS_GET, 0, 0,
                                                ++c->track_flags_serial, path, NULL);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_track_flags_set(mzt_ipc *c, const char *path, const char *flag, bool on) {
    return track_flags_set(c, path, flag, on, 0);
}

void mzt_ipc_properties_flag_set(mzt_ipc *c, const char *flag, bool on) {
    if (c == NULL || !c->st.properties_details.loaded || c->properties_detail_serial == 0) return;
    const mzt_track_details *d = &c->st.properties_details;
    if (c->st.conn == MZT_CONN_CONNECTED && strcmp(flag, "favorite") == 0) {
        (void)prefer_track(c, d->path, d->track.ext_connection_id, on ? "like" : "clear",
                          c->properties_detail_serial);
    } else {
        (void)track_flags_set(c, d->path, flag, on, c->properties_detail_serial);
    }
}

bool mzt_ipc_playlist_add_items(mzt_ipc *c, int64_t id, const char *core_id,
                                const char *const *paths, size_t count) {
    if (c == NULL || paths == NULL || count == 0U) return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->st.conn == MZT_CONN_DEMO) {
            if (id == c->st.loaded_playlist_id && count <= INT_MAX &&
                c->st.playlist_track_count <= (size_t)INT_MAX - count) {
                const mzt_track **matches = calloc(count, sizeof(*matches));
                if (matches == NULL) return false;
                size_t found = 0U;
                for (size_t i = 0U; i < count; ++i) {
                    if (paths[i] == NULL || !paths[i][0]) continue;
                    for (size_t j = 0U; j < c->st.lib_track_count; ++j) {
                        const mzt_track *track = &c->st.lib_tracks[j];
                        if (strcmp(track->path, paths[i]) != 0) continue;
                        matches[found++] = track;
                        break;
                    }
                }
                const size_t needed = c->st.playlist_track_count + found;
                if (needed > c->st.playlist_track_cap) {
                    mzt_playlist_track *rows = realloc(c->st.playlist_tracks, needed * sizeof(*rows));
                    if (rows == NULL) { free(matches); return false; }
                    c->st.playlist_tracks = rows;
                    c->st.playlist_track_cap = needed;
                }
                for (size_t i = 0U; i < found; ++i) {
                    const size_t ordinal = c->st.playlist_track_count++;
                    mzt_playlist_track *row = &c->st.playlist_tracks[ordinal];
                    *row = (mzt_playlist_track){.item_id = (int64_t)next_command_id(c), .ordinal = (int)ordinal, .track = *matches[i]};
                    copy_str(row->status, sizeof(row->status), "matched");
                }
                free(matches);
            }
        }
        for (size_t i = 0U; i < c->st.playlist_count; ++i) {
            if ((core_id != NULL && core_id[0] != '\0' && strcmp(c->st.playlists[i].core_id, core_id) == 0) ||
                (id > 0 && c->st.playlists[i].id == id)) {
                c->st.playlists[i].track_count += (int)count;
                break;
            }
        }
        c->st.playlists_push_rev++;
        c->st.state_version++;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"id\":");
    jbuf_append_i64(&jb, id);
    if (core_id != NULL && core_id[0] != '\0') {
        jbuf_append_raw(&jb, ",\"core_id\":");
        jbuf_append_quoted(&jb, core_id);
    }
    jbuf_append_raw(&jb, ",\"paths\":[");
    size_t added = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (paths[i] == NULL || paths[i][0] == '\0') continue;
        if (added > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, paths[i]);
        added++;
    }
    jbuf_append_raw(&jb, "]}");
    bool ok = (added > 0U) && !jb.failed && send_dynamic_action(c, "playlist-add-items", jb.data, REQ_PLAYLIST_MUTATE);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_playlist_add_track_items(mzt_ipc *c, int64_t id, const char *core_id,
                                      const mzt_playlist_add_item *items, size_t count) {
    if (c == NULL || items == NULL || count == 0U) return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        const char **ptrs = (const char **)calloc(count, sizeof(*ptrs));
        if (ptrs == NULL) return false;
        size_t n = 0U;
        for (size_t i = 0U; i < count; ++i) {
            if (items[i].path[0] != '\0') ptrs[n++] = items[i].path;
        }
        bool ok = n > 0U && mzt_ipc_playlist_add_items(c, id, core_id, ptrs, n);
        free((void *)ptrs);
        return ok;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"id\":");
    jbuf_append_i64(&jb, id);
    if (core_id != NULL && core_id[0] != '\0') {
        jbuf_append_raw(&jb, ",\"core_id\":");
        jbuf_append_quoted(&jb, core_id);
    }
    size_t added = append_playlist_add_items_json(&jb, items, count, true);
    jbuf_append_raw(&jb, "}");
    bool ok = (added > 0U) && !jb.failed && send_dynamic_action(c, "playlist-add-items", jb.data, REQ_PLAYLIST_MUTATE);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_observed_add_items(mzt_ipc *c, const char *observed_id,
                                const mzt_playlist_add_item *items, size_t count) {
    if (c == NULL || observed_id == NULL || observed_id[0] == '\0' || items == NULL || count == 0U) {
        return false;
    }
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.observed_saved_rev++;
        c->st.state_version++;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"action\":\"add\",\"id\":");
    jbuf_append_quoted(&jb, observed_id);
    size_t added = append_playlist_add_items_json(&jb, items, count, false);
    jbuf_append_raw(&jb, "}");
    bool ok = (added > 0U) && !jb.failed && send_dynamic_action(c, "observed-diff", jb.data, REQ_PLAYLIST_MUTATE);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_playlist_add_item(mzt_ipc *c, int64_t id, const char *core_id, const char *path) {
    if (path == NULL || path[0] == '\0') return false;
    const char *one[1] = {path};
    return mzt_ipc_playlist_add_items(c, id, core_id, one, 1U);
}

bool mzt_ipc_playlist_remove_items(mzt_ipc *c, int64_t id, const char *core_id,
                                   const int64_t *item_ids, const char *const *occurrence_ids,
                                   size_t count) {
    if (c == NULL || count == 0U) return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_ipc_state *s = &c->st;
        if (s->playlist_track_count > 0U) {
            size_t w = 0U;
            for (size_t i = 0U; i < s->playlist_track_count; ++i) {
                bool drop = false;
                for (size_t k = 0U; k < count; ++k) {
                    if (occurrence_ids != NULL && occurrence_ids[k] != NULL && occurrence_ids[k][0] != '\0' &&
                        strcmp(s->playlist_tracks[i].occurrence_id, occurrence_ids[k]) == 0) {
                        drop = true;
                        break;
                    }
                    if (item_ids != NULL && item_ids[k] > 0 && s->playlist_tracks[i].item_id == item_ids[k]) {
                        drop = true;
                        break;
                    }
                }
                if (!drop) {
                    if (w != i) s->playlist_tracks[w] = s->playlist_tracks[i];
                    s->playlist_tracks[w].ordinal = (int)w;
                    w++;
                } else {
                    free(s->playlist_tracks[i].candidates);
                    free(s->playlist_tracks[i].comment);
                }
            }
            s->playlist_track_count = w;
        }
        s->playlists_push_rev++;
        s->state_version++;
        return true;
    }

    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"id\":");
    jbuf_append_i64(&jb, id);
    if (core_id != NULL && core_id[0] != '\0') {
        jbuf_append_raw(&jb, ",\"core_id\":");
        jbuf_append_quoted(&jb, core_id);
    }
    bool have_any = false;
    if (occurrence_ids != NULL) {
        size_t added = 0U;
        for (size_t i = 0U; i < count; ++i) {
            if (occurrence_ids[i] != NULL && occurrence_ids[i][0] != '\0') added++;
        }
        if (added > 0U) {
            jbuf_append_raw(&jb, ",\"occurrence_ids\":[");
            size_t emitted = 0U;
            for (size_t i = 0U; i < count; ++i) {
                if (occurrence_ids[i] == NULL || occurrence_ids[i][0] == '\0') continue;
                if (emitted > 0U) jbuf_append_raw(&jb, ",");
                jbuf_append_quoted(&jb, occurrence_ids[i]);
                emitted++;
            }
            jbuf_append_raw(&jb, "]");
            have_any = true;
        }
    }
    if (item_ids != NULL) {
        size_t added = 0U;
        for (size_t i = 0U; i < count; ++i) {
            if (item_ids[i] > 0) added++;
        }
        if (added > 0U) {
            jbuf_append_raw(&jb, ",\"item_ids\":[");
            size_t emitted = 0U;
            for (size_t i = 0U; i < count; ++i) {
                if (item_ids[i] <= 0) continue;
                if (emitted > 0U) jbuf_append_raw(&jb, ",");
                jbuf_append_i64(&jb, item_ids[i]);
                emitted++;
            }
            jbuf_append_raw(&jb, "]");
            have_any = true;
        }
    }
    jbuf_append_raw(&jb, "}");
    bool ok = have_any && !jb.failed && send_dynamic_action(c, "playlist-remove-items", jb.data, REQ_PLAYLIST_MUTATE);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_start_mix(mzt_ipc *c, const char *mode) {
    if (c == NULL || mode == NULL || mode[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.radio_active = true;
        copy_str(c->st.radio_kind, sizeof(c->st.radio_kind), mode);
        c->st.state_version++;
        return true;
    }
    char qm[64];
    if (mzt_json_quote(mode, qm, sizeof(qm)) == 0U) return false;
    char args[128];
    snprintf(args, sizeof(args), "{\"mode\":%s}", qm);
    return send_simple_action(c, "start-mix", args, REQ_ACTION);
}

bool mzt_ipc_radio_set_adventurous(mzt_ipc *c, bool adventurous) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.state_version++;
        return true;
    }
    char args[96];
    snprintf(args, sizeof(args), "{\"adventurous\":%s,\"persist\":false}",
             adventurous ? "true" : "false");
    return send_simple_action(c, "radio-config-set", args, REQ_ACTION);
}

bool mzt_ipc_fetch_extensions_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->st.extension_count == 0U) {
            mzt_ext_info *exts = (mzt_ext_info *)calloc(2U, sizeof(*exts));
            if (exts != NULL) {
                /* 0: Example Service (Ready) */
                copy_str(exts[0].id, sizeof(exts[0].id), "example.service");
                copy_str(exts[0].name, sizeof(exts[0].name), "Example Service");
                copy_str(exts[0].version, sizeof(exts[0].version), "1.4.2");
                copy_str(exts[0].publisher, sizeof(exts[0].publisher), "Example Publisher");
                copy_str(exts[0].publisher_fingerprint, sizeof(exts[0].publisher_fingerprint),
                         "0123456789ABCDEF0123456789ABCDEF01234567");
                copy_str(exts[0].release_source, sizeof(exts[0].release_source), "managed");
                exts[0].trust = MZT_EXT_TRUST_FIRST_PARTY;
                copy_str(exts[0].state, sizeof(exts[0].state), "ready");
                copy_str(exts[0].account_label, sizeof(exts[0].account_label), "Studio Listener");
                copy_str(exts[0].account_handle, sizeof(exts[0].account_handle), "@studio");
                exts[0].enabled = true;
                exts[0].connected = true;
                exts[0].has_catalogue = true;
                exts[0].can_invoke_actions = true;
                exts[0].has_can_invoke_actions = true;
                exts[0].sign_in_available = true;
                exts[0].auto_update = true;
                exts[0].auto_update_eligible = true;
                exts[0].granted = (char (*)[64])calloc(2U, 64U);
                if (exts[0].granted != NULL) {
                    exts[0].granted_cap = 2;
                    exts[0].granted_count = 2;
                    copy_str(exts[0].granted[0], 64U, "catalogue.browse");
                    copy_str(exts[0].granted[1], 64U, "stream.play");
                }
                exts[0].connections = (mzt_ext_conn *)calloc(1U, sizeof(mzt_ext_conn));
                if (exts[0].connections != NULL) {
                    exts[0].connection_cap = 1;
                    exts[0].connection_count = 1;
                    copy_str(exts[0].connections[0].connection, sizeof(exts[0].connections[0].connection), "conn-example-1");
                    exts[0].connections[0].generation = 1;
                    exts[0].connections[0].connected = true;
                    copy_str(exts[0].connections[0].account_label, sizeof(exts[0].connections[0].account_label), "Studio Listener");
                    copy_str(exts[0].connections[0].account_handle, sizeof(exts[0].connections[0].account_handle), "@studio");
                }
                exts[0].destinations = (mzt_ext_dest *)calloc(2U, sizeof(mzt_ext_dest));
                if (exts[0].destinations != NULL) {
                    exts[0].destination_cap = 2;
                    exts[0].destination_count = 2;
                    copy_str(exts[0].destinations[0].id, sizeof(exts[0].destinations[0].id), "home");
                    copy_str(exts[0].destinations[0].label, sizeof(exts[0].destinations[0].label), "Home");
                    copy_str(exts[0].destinations[1].id, sizeof(exts[0].destinations[1].id), "library");
                    copy_str(exts[0].destinations[1].label, sizeof(exts[0].destinations[1].label), "Library");
                }

                /* 1: Subsonic / Navidrome (Needs sign-in) */
                copy_str(exts[1].id, sizeof(exts[1].id), "subsonic");
                copy_str(exts[1].name, sizeof(exts[1].name), "Subsonic / Navidrome");
                copy_str(exts[1].version, sizeof(exts[1].version), "0.9.1");
                copy_str(exts[1].publisher, sizeof(exts[1].publisher), "Example Publisher");
                copy_str(exts[1].publisher_fingerprint, sizeof(exts[1].publisher_fingerprint),
                         "89ABCDEF0123456789ABCDEF0123456789ABCDEF");
                copy_str(exts[1].release_source, sizeof(exts[1].release_source), "managed");
                exts[1].trust = MZT_EXT_TRUST_THIRD_PARTY;
                copy_str(exts[1].state, sizeof(exts[1].state), "needs-sign-in");
                exts[1].enabled = true;
                exts[1].connected = false;
                exts[1].has_catalogue = true;
                exts[1].sign_in_available = true;
                exts[1].auto_update = false;
                exts[1].auto_update_eligible = true;
                exts[1].granted = (char (*)[64])calloc(2U, 64U);
                if (exts[1].granted != NULL) {
                    exts[1].granted_cap = 2;
                    exts[1].granted_count = 2;
                    copy_str(exts[1].granted[0], 64U, "catalogue.browse");
                    copy_str(exts[1].granted[1], 64U, "stream.play");
                }

                c->st.extensions = exts;
                c->st.extension_count = 2U;
                c->st.extension_cap = 2U;
            }
        }
        c->st.extensions_loaded = true;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"extensions-status\",\"args\":{}}", REQ_EXTENSIONS_LIST, 0, 0);
}

bool mzt_ipc_extensions_invoke(mzt_ipc *c, const char *id, const char *action, const char *input) {
    if (c == NULL || id == NULL || action == NULL) return false;
    const mzt_ext_info *ext = NULL;
    for (size_t i = 0; i < c->st.extension_count; ++i) {
        if (strcmp(c->st.extensions[i].id, id) == 0) {
            ext = &c->st.extensions[i];
            break;
        }
    }
    if (ext == NULL) return false;
    bool allowed = false;
    for (int i = 0; i < ext->action_count; ++i) {
        if (strcmp(ext->actions[i].id, action) == 0 &&
            mzt_ext_action_can_invoke(ext, &ext->actions[i]) &&
            ext->actions[i].needs_input == (input != NULL)) {
            allowed = true;
            break;
        }
    }
    if (!allowed) return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"id\":");
    jbuf_append_quoted(&jb, id);
    jbuf_append_raw(&jb, ",\"action\":");
    jbuf_append_quoted(&jb, action);
    jbuf_append_raw(&jb, ",\"input\":{");
    if (input != NULL) {
        jbuf_append_raw(&jb, "\"text\":");
        jbuf_append_quoted(&jb, input);
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_dynamic_action(c, "extensions-invoke", jb.data, REQ_ACTION);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_fetch_extensions_list(mzt_ipc *c) {
    return mzt_ipc_fetch_extensions_status(c);
}

bool mzt_ipc_ext_status_inflight(const mzt_ipc *c) {
    return ipc_has_pending_kind(c, REQ_EXTENSIONS_LIST);
}

bool mzt_ipc_prefetch_ext_saved_view(mzt_ipc *c, const mzt_paths *paths, const char *ext_id,
                                     const char *conn_id, uint64_t generation, const char *dest) {
    if (c == NULL) return false;
    bool ok = mzt_catalogue_prefetch_saved(&c->catalogue, &c->st, paths, ext_id, conn_id, generation, dest);
    if (ok) {
        c->ext_disk_prefetched = true;
        copy_str(c->ext_disk_prefetch_id, sizeof(c->ext_disk_prefetch_id), ext_id);
        copy_str(c->ext_disk_prefetch_dest, sizeof(c->ext_disk_prefetch_dest),
                 (dest && dest[0]) ? dest : "home");
        copy_str(c->ext_disk_prefetch_conn, sizeof(c->ext_disk_prefetch_conn), conn_id);
        c->ext_disk_prefetch_gen = generation;
    }
    return ok;
}

void mzt_ipc_catalogue_tick(mzt_ipc *c, const mzt_paths *paths, double now, bool visible) {
    if (c) mzt_catalogue_tick(&c->catalogue, c, &c->st, paths, now, visible);
}

static bool send_catalogue_request(mzt_ipc *c, const char *line, req_kind kind, const char *cursor,
                                   const char *extension_id) {
    mzt_ipc_state *s = &c->st;
    bool append = cursor && *cursor;
    if (append && (s->ext_loading || s->ext_in_detail != (kind == REQ_EXT_CAT_DETAIL))) return false;
    /* The pending request carries a one-based shelf index. Zero addresses the page. */
    int shelf = 0;
    if (append && c->catalogue.staged && strcmp(cursor, c->catalogue.staged->ext_next_cursor)) return false;
    if (append && !c->catalogue.staged && strcmp(cursor, s->ext_next_cursor)) {
        for (size_t i = 0; i < s->ext_section_count; ++i) {
            if (s->ext_sections[i].has_more && !strcmp(cursor, s->ext_sections[i].next_cursor)) {
                shelf = (int)i + 1;
                break;
            }
        }
        if (!shelf) return false;
    }
    const char *route = kind == REQ_EXT_CAT_OPEN ? NULL : s->ext_route_id;
    if (!send_json_line_full(c, line, kind, append ? 1 : 0, shelf, c->ext_request_seq + 1, route, extension_id)) {
        if (shelf) s->ext_sections[shelf - 1].load_failed = true;
        else if (append) s->ext_detail_load_failed = true;
        return false;
    }
    ++c->ext_request_seq;
    bool preserve_reopen = (kind == REQ_EXT_CAT_OPEN && c->ext_reopen_preserve_view &&
                            !s->ext_cached && (s->ext_item_count > 0U || s->ext_has_detail_root));
    bool preserve_disk_prefetch = (kind == REQ_EXT_CAT_OPEN && c->ext_open_preserve_disk_prefetch);
    c->ext_open_preserve_disk_prefetch = false;
    c->ext_disk_prefetched = false;
    if (kind == REQ_EXT_CAT_OPEN || kind == REQ_EXT_CAT_CLOSE) {
        ++c->ext_accounts_seq;
        if (preserve_reopen || preserve_disk_prefetch) mzt_catalogue_reset_route_meta(&c->catalogue, s);
        else mzt_catalogue_reset(&c->catalogue, s);
    }
    bool live_refresh = (!append && c->catalogue.refreshing && !s->ext_cached && !c->catalogue.saved &&
                         (s->ext_item_count > 0U || s->ext_has_detail_root)) || preserve_reopen;
    if (!append) {
        if (!live_refresh) {
            ++s->ext_content_id;
            s->ext_cursor_expired = false;
        }
        if (!c->catalogue.refreshing && !preserve_reopen) {
            s->ext_next_cursor[0] = '\0';
            s->ext_has_more = false;
            s->ext_detail_load_failed = false;
        }
        s->ext_quiet_refresh = live_refresh;
    } else if (c->catalogue.live_refresh && c->catalogue.staged) {
        s->ext_quiet_refresh = true;
    } else {
        s->ext_quiet_refresh = false;
    }
    s->ext_loading = kind != REQ_EXT_CAT_CLOSE;
    s->ext_error[0] = '\0';
    ++s->state_version;
    return true;
}

static bool ext_catalogue_open_internal(mzt_ipc *c, const char *extension_id,
                                        const char *destination, bool auto_reopen) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    char qe[256], qd[128];
    const char *dst = (destination != NULL && destination[0] != '\0') ? destination : "home";
    if (strlen(extension_id) >= sizeof(c->st.ext_active_id) || strlen(dst) >= sizeof(c->st.ext_destination))
        return false;
    if (mzt_json_quote(extension_id, qe, sizeof(qe)) == 0U) return false;
    if (mzt_json_quote(dst, qd, sizeof(qd)) == 0U) return false;
    if (!auto_reopen) {
        c->st.ext_route_reopen_attempts = 0;
        c->ext_reopen_replay = false;
        c->ext_reopen_preserve_view = false;
        c->ext_reopen_detail = (mzt_entity_link){0};
        c->ext_reopen_query[0] = '\0';
    }
    char prev_ext_id[128], prev_dest[128];
    copy_str(prev_ext_id, sizeof(prev_ext_id), c->st.ext_active_id);
    copy_str(prev_dest, sizeof(prev_dest), c->st.ext_destination);
    bool acct_match = false;
    const mzt_ext_info *ei = NULL;
    for (size_t i = 0U; i < c->st.extension_count; ++i) {
        if (strcmp(c->st.extensions[i].id, extension_id) == 0) {
            ei = &c->st.extensions[i];
            break;
        }
    }
    if (ei != NULL) {
        const char *active_conn = "";
        int64_t active_gen = 0;
        for (int ci = 0; ci < ei->connection_count; ++ci) {
            const mzt_ext_conn *ec = &ei->connections[ci];
            if (ec->connected && !ec->retired) {
                active_conn = ec->connection;
                active_gen = ec->generation;
                break;
            }
        }
        if (active_conn[0] != '\0' && active_gen > 0) {
            acct_match = (strcmp(active_conn, c->ext_disk_prefetch_conn) == 0 &&
                          (uint64_t)active_gen == c->ext_disk_prefetch_gen);
        } else if (ei->connection_count == 0 && !ei->connected &&
                   c->ext_disk_prefetch_conn[0] == '\0' && c->ext_disk_prefetch_gen == 0ULL) {
            acct_match = true;
        }
    }
    c->ext_open_preserve_disk_prefetch =
        c->ext_disk_prefetched &&
        c->st.ext_cached &&
        !c->st.ext_in_detail &&
        !c->st.ext_has_detail_root &&
        c->st.ext_item_count > 0U &&
        acct_match &&
        strcmp(c->ext_disk_prefetch_id, extension_id) == 0 &&
        strcmp(c->ext_disk_prefetch_dest, dst) == 0 &&
        strcmp(prev_ext_id, extension_id) == 0 &&
        strcmp(prev_dest, dst) == 0;
    copy_str(c->st.ext_active_id, sizeof(c->st.ext_active_id), extension_id);
    copy_str(c->st.ext_destination, sizeof(c->st.ext_destination), dst);
    if (!auto_reopen || !c->ext_reopen_preserve_view) {
        c->st.ext_search_active_query[0] = '\0';
    }
    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extension-catalogue-open\",\"args\":{\"extension_id\":%s,\"destination\":%s}}",
             qe, qd);
    return send_catalogue_request(c, buf, REQ_EXT_CAT_OPEN, NULL, extension_id);
}

bool mzt_ipc_ext_catalogue_open(mzt_ipc *c, const char *extension_id, const char *destination) {
    return ext_catalogue_open_internal(c, extension_id, destination, false);
}

bool mzt_ipc_ext_catalogue_reopen(mzt_ipc *c) {
    return c != NULL && ext_catalogue_try_reopen(c);
}

bool mzt_ipc_ext_catalogue_browse(mzt_ipc *c, const char *destination, const char *cursor) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open) return false;
    char qr[256], qd[128], qc[256];
    if (mzt_json_quote(c->st.ext_route_id, qr, sizeof(qr)) == 0U) return false;
    const char *dst = (destination != NULL && destination[0] != '\0') ? destination : c->st.ext_destination;
    if (strlen(dst) >= sizeof(c->st.ext_destination)) return false;
    if (mzt_json_quote(dst, qd, sizeof(qd)) == 0U) return false;
    bool has_cursor = (cursor != NULL && cursor[0] != '\0');
    if (has_cursor && (strcmp(c->st.ext_destination, dst) || c->st.ext_search_active_query[0])) return false;

    char buf[800];
    if (has_cursor) {
        if (mzt_json_quote(cursor, qc, sizeof(qc)) == 0U) return false;
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"extension-catalogue-browse\",\"args\":{\"route_id\":%s,"
                 "\"destination\":%s,\"cursor\":%s}}",
                 qr, qd, qc);
    } else {
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"extension-catalogue-browse\",\"args\":{\"route_id\":%s,"
                 "\"destination\":%s}}",
                 qr, qd);
    }
    bool ok = send_catalogue_request(c, buf, REQ_EXT_CAT_BROWSE, cursor, NULL);
    if (ok && !has_cursor) {
        if (dst != c->st.ext_destination) copy_str(c->st.ext_destination, sizeof(c->st.ext_destination), dst);
        c->st.ext_search_active_query[0] = '\0';
        mzt_catalogue_begin(&c->catalogue, &c->st, NULL);
    }
    return ok;
}

bool mzt_ipc_ext_catalogue_search(mzt_ipc *c, const char *query, const char *cursor) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open ||
        query == NULL || query[0] == '\0') {
        return false;
    }
    bool has_cursor = (cursor != NULL && cursor[0] != '\0');
    if (strlen(query) >= sizeof(c->st.ext_search_active_query) ||
        (has_cursor && strcmp(query, c->st.ext_search_active_query))) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-catalogue-search\",\"args\":{\"route_id\":");
    jbuf_append_quoted(&jb, c->st.ext_route_id);
    jbuf_append_raw(&jb, ",\"query\":");
    jbuf_append_quoted(&jb, query);
    if (has_cursor) {
        jbuf_append_raw(&jb, ",\"cursor\":");
        jbuf_append_quoted(&jb, cursor);
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_catalogue_request(c, jb.data, REQ_EXT_CAT_BROWSE, cursor, NULL);
    if (ok && !has_cursor && query != c->st.ext_search_active_query)
        copy_str(c->st.ext_search_active_query, sizeof(c->st.ext_search_active_query), query);
    if (ok && !has_cursor) mzt_catalogue_begin(&c->catalogue, &c->st, NULL);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_catalogue_detail_ex(mzt_ipc *c, const char *service, const char *item_type,
                                     const char *key, const char *kind, const char *cursor) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open ||
        key == NULL || key[0] == '\0' || strlen(key) >= sizeof(c->catalogue.detail.key) ||
        (service && strlen(service) >= sizeof(c->catalogue.detail.service)) ||
        (item_type && strlen(item_type) >= sizeof(c->catalogue.detail.item)) ||
        (kind && strlen(kind) >= sizeof(c->catalogue.detail.kind))) {
        return false;
    }
    bool has_cursor = (cursor != NULL && cursor[0] != '\0');
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-catalogue-detail\",\"args\":{\"route_id\":");
    jbuf_append_quoted(&jb, c->st.ext_route_id);
    jbuf_append_raw(&jb, ",\"service\":");
    jbuf_append_quoted(&jb, service != NULL ? service : "");
    jbuf_append_raw(&jb, ",\"item\":");
    jbuf_append_quoted(&jb, item_type != NULL ? item_type : "");
    jbuf_append_raw(&jb, ",\"key\":");
    jbuf_append_quoted(&jb, key);
    jbuf_append_raw(&jb, ",\"kind\":");
    jbuf_append_quoted(&jb, (kind != NULL && kind[0] != '\0') ? kind : "release");
    if (has_cursor) {
        jbuf_append_raw(&jb, ",\"cursor\":");
        jbuf_append_quoted(&jb, cursor);
    } else {
        jbuf_append_raw(&jb, ",\"refresh\":true");
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_catalogue_request(c, jb.data, REQ_EXT_CAT_DETAIL, cursor, NULL);
    if (ok && !has_cursor) {
        mzt_entity_link d = {0};
        copy_str(d.service, sizeof(d.service), service ? service : "");
        copy_str(d.item, sizeof(d.item), item_type ? item_type : "");
        copy_str(d.key, sizeof(d.key), key);
        copy_str(d.kind, sizeof(d.kind), kind && kind[0] ? kind : "release");
        mzt_catalogue_begin(&c->catalogue, &c->st, &d);
    }
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_catalogue_detail(mzt_ipc *c, const char *service, const char *item_type,
                                  const char *key, const char *kind) {
    return mzt_ipc_ext_catalogue_detail_ex(c, service, item_type, key, kind, NULL);
}

bool mzt_ipc_observed_export(mzt_ipc *c, const char *id, const char *revision, const char *file) {
    if (!c || c->st.workflows[MZT_WORKFLOW_OBS_EXPORT].pending || !id[0] || !revision[0] || file[0] != '/') return false;
    mzt_jbuf args = {0};
    jbuf_append_raw(&args, "{\"action\":\"export\"");
    edit_string(&args, "id", id);
    edit_string(&args, "revision", revision);
    edit_string(&args, "file", file);
    jbuf_append_raw(&args, "}");
    bool ok = !args.failed && mzt_ipc_workflow_request(c, MZT_WORKFLOW_OBS_EXPORT, "observed-playlists", args.data);
    jbuf_free(&args);
    return ok;
}

bool mzt_ipc_observed_save(mzt_ipc *c, const char *route_id, uint64_t serial) {
    if (!c || c->st.conn != MZT_CONN_CONNECTED || c->st.workflows[MZT_WORKFLOW_OBS_SAVE].pending ||
        !route_id || !route_id[0] || !serial) {
        return false;
    }
    mzt_jbuf args = {0};
    jbuf_append_raw(&args, "{\"action\":\"save\"");
    edit_string(&args, "route_id", route_id);
    char num[64];
    snprintf(num, sizeof(num), ",\"serial\":%llu}", (unsigned long long)serial);
    jbuf_append_raw(&args, num);
    bool ok = !args.failed &&
              mzt_ipc_workflow_request(c, MZT_WORKFLOW_OBS_SAVE, "observed-playlists", args.data);
    jbuf_free(&args);
    return ok;
}

/* A saved row can request a faster read up to its position. No action or
 * item identity survives the gesture. The visible tick owns each next page. */
bool mzt_ipc_catalogue_check_row(mzt_ipc *c, size_t row) {
    if (!c || !mzt_catalogue_saved_row(&c->st, row) || !c->st.ext_route_open ||
        !c->st.ext_in_detail || c->st.ext_detail_dynamic || strcmp(c->st.ext_collection_kind, "finite") ||
        !c->catalogue.key[0]) return false;
    if (!c->st.ext_loading && c->st.ext_detail_load_failed && !mzt_ipc_ext_catalogue_more(c, -1)) return false;
    if (!c->st.ext_loading && !c->catalogue.staged) return false;
    c->catalogue.check_through = row + 1;
    return true;
}

bool mzt_ipc_ext_catalogue_more(mzt_ipc *c, int section) {
    if (!c || c->st.ext_loading || !c->st.ext_route_open) return false;
    const mzt_ipc_state *s = &c->st;
    if (s->ext_cached || (c->catalogue.staged && s->ext_cursor_expired))
        return section < 0 && s->ext_detail_load_failed && mzt_catalogue_refresh(&c->catalogue, c, &c->st);
    const char *cursor = s->ext_next_cursor;
    if (section >= 0) {
        if ((size_t)section >= s->ext_section_count || !s->ext_sections[section].has_more) return false;
        cursor = s->ext_sections[section].next_cursor;
    }
    if (!cursor[0]) return false;
    if (section < 0 && s->ext_cursor_expired) cursor = NULL;
    if (s->ext_in_detail) {
        const mzt_entity_link *d = &c->catalogue.detail;
        return mzt_ipc_ext_catalogue_detail_ex(c, d->service, d->item, d->key, d->kind, cursor);
    }
    if (s->ext_search_active_query[0])
        return mzt_ipc_ext_catalogue_search(c, s->ext_search_active_query, cursor);
    return mzt_ipc_ext_catalogue_browse(c, s->ext_destination, cursor);
}

bool mzt_ipc_ext_catalogue_close(mzt_ipc *c, bool detail_only) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open) return false;
    char qr[256];
    if (mzt_json_quote(c->st.ext_route_id, qr, sizeof(qr)) == 0U) return false;
    char buf[384];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extension-catalogue-close\",\"args\":{\"route_id\":%s,\"detail_only\":%s}}",
             qr, detail_only ? "true" : "false");
    return send_catalogue_request(c, buf, REQ_EXT_CAT_CLOSE, NULL, NULL);
}

bool mzt_ipc_ext_catalogue_action_ex(mzt_ipc *c, bool detail, uint64_t serial, int action_index,
                                     const char *service, const char *item_type, const char *key,
                                     const char *placement) {
    if (c == NULL || c->st.ext_cached || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open) return false;
    if (serial && serial != (detail ? c->st.ext_detail_serial : c->st.ext_page_serial)) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-catalogue-action\",\"args\":{\"route_id\":");
    jbuf_append_quoted(&jb, c->st.ext_route_id);
    char numbuf[128];
    if (serial > 0ULL) {
        snprintf(numbuf, sizeof(numbuf), ",\"detail\":%s,\"serial\":%llu,\"index\":%d",
                 detail ? "true" : "false", (unsigned long long)serial, action_index);
    } else {
        snprintf(numbuf, sizeof(numbuf), ",\"detail\":%s,\"index\":%d",
                 detail ? "true" : "false", action_index);
    }
    jbuf_append_raw(&jb, numbuf);
    jbuf_append_raw(&jb, ",\"service\":");
    jbuf_append_quoted(&jb, service != NULL ? service : "");
    jbuf_append_raw(&jb, ",\"item\":");
    jbuf_append_quoted(&jb, item_type != NULL ? item_type : "");
    jbuf_append_raw(&jb, ",\"key\":");
    jbuf_append_quoted(&jb, key != NULL ? key : "");
    if (placement != NULL && placement[0] != '\0') {
        jbuf_append_raw(&jb, ",\"placement\":");
        jbuf_append_quoted(&jb, placement);
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_EXT_CAT_ACTION, 0, 0);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_catalogue_action(mzt_ipc *c, bool detail, uint64_t serial, int action_index,
                                  const char *service, const char *item_type, const char *key) {
    return mzt_ipc_ext_catalogue_action_ex(c, detail, serial, action_index, service, item_type, key, NULL);
}

static req_kind catalogue_action_kind(const char *action) {
    return !strcmp(action, "play_now") ? REQ_EXT_CAT_PLAY : REQ_EXT_CAT_ACTION;
}

static bool catalogue_row_live(const mzt_ipc *c, int row, bool detail) {
    if (mzt_catalogue_saved_row(&c->st, (size_t)row)) return false;
    const mzt_ipc_state *fresh = c->catalogue.staged;
    return !fresh || (detail == fresh->ext_in_detail && (size_t)row < fresh->ext_item_count);
}

bool mzt_ipc_ext_catalogue_direct_action_ex(mzt_ipc *c, const char *action, int row_index, bool detail,
                                            const char *placement) {
    if (c == NULL || c->st.ext_cached || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open ||
        action == NULL || action[0] == '\0') {
        return false;
    }
    if (!catalogue_row_live(c, row_index, detail)) return false;
    char qr[256], qa[64];
    if (mzt_json_quote(c->st.ext_route_id, qr, sizeof(qr)) == 0U) return false;
    if (mzt_json_quote(action, qa, sizeof(qa)) == 0U) return false;
    char place_arg[64] = "";
    if (placement != NULL && placement[0] != '\0') {
        char qpl[48];
        if (mzt_json_quote(placement, qpl, sizeof(qpl)) == 0U) return false;
        snprintf(place_arg, sizeof(place_arg), ",\"placement\":%s", qpl);
    }
    uint64_t active_serial = detail ? c->st.ext_detail_serial : c->st.ext_page_serial;
    char args[576];
    if (active_serial > 0ULL) {
        snprintf(args, sizeof(args),
                 "{\"route_id\":%s,\"action\":%s,\"rows\":[%d],\"detail\":%s,\"serial\":%llu%s}",
                 qr, qa, row_index, detail ? "true" : "false", (unsigned long long)active_serial, place_arg);
    } else {
        snprintf(args, sizeof(args),
                 "{\"route_id\":%s,\"action\":%s,\"rows\":[%d],\"detail\":%s%s}",
                 qr, qa, row_index, detail ? "true" : "false", place_arg);
    }
    return send_simple_action(c, "extension-catalogue-direct-action", args, catalogue_action_kind(action));
}

bool mzt_ipc_ext_catalogue_direct_action(mzt_ipc *c, const char *action, int row_index, bool detail) {
    return mzt_ipc_ext_catalogue_direct_action_ex(c, action, row_index, detail, NULL);
}

bool mzt_ipc_ext_catalogue_direct_action_item_ex(mzt_ipc *c, const char *action,
                                                 const mzt_ext_item *it, bool detail,
                                                 const char *placement) {
    if (c == NULL || c->st.ext_cached || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open ||
        action == NULL || action[0] == '\0' || it == NULL || it->display_identity[0]) {
        return false;
    }
    uint64_t active_serial = detail ? c->st.ext_detail_serial : c->st.ext_page_serial;
    if (it->item_serial && it->item_serial != active_serial) return false;
    if (it->row_index >= 0) {
        return mzt_ipc_ext_catalogue_direct_action_ex(c, action, it->row_index, detail, placement);
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-catalogue-direct-action\",\"args\":{\"route_id\":");
    jbuf_append_quoted(&jb, c->st.ext_route_id);
    jbuf_append_raw(&jb, ",\"action\":");
    jbuf_append_quoted(&jb, action);
    if (placement != NULL && placement[0] != '\0') {
        jbuf_append_raw(&jb, ",\"placement\":");
        jbuf_append_quoted(&jb, placement);
    }
    if (active_serial > 0ULL) {
        char sbuf[48];
        snprintf(sbuf, sizeof(sbuf), ",\"serial\":%llu", (unsigned long long)active_serial);
        jbuf_append_raw(&jb, sbuf);
    }
    jbuf_append_raw(&jb, detail ? ",\"detail\":true,\"items\":[{\"service\":" : ",\"detail\":false,\"items\":[{\"service\":");
    jbuf_append_quoted(&jb, it->service);
    jbuf_append_raw(&jb, ",\"item\":");
    jbuf_append_quoted(&jb, it->item_type);
    jbuf_append_raw(&jb, ",\"key\":");
    jbuf_append_quoted(&jb, it->key);
    jbuf_append_raw(&jb, "}]}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, catalogue_action_kind(action), 0, 0);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_catalogue_direct_action_item(mzt_ipc *c, const char *action,
                                              const mzt_ext_item *it, bool detail) {
    return mzt_ipc_ext_catalogue_direct_action_item_ex(c, action, it, detail, NULL);
}

bool mzt_ipc_ext_catalogue_direct_action_rows_ex(mzt_ipc *c, const char *action,
                                                 const int *rows, size_t row_count, bool detail,
                                                 int start_index, bool with_continuation,
                                                 const char *placement) {
    if (c == NULL || c->st.ext_cached || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open ||
        action == NULL || action[0] == '\0' || rows == NULL || row_count == 0U) {
        return false;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-catalogue-direct-action\",\"args\":{\"route_id\":");
    jbuf_append_quoted(&jb, c->st.ext_route_id);
    jbuf_append_raw(&jb, ",\"action\":");
    jbuf_append_quoted(&jb, action);
    if (placement != NULL && placement[0] != '\0') {
        jbuf_append_raw(&jb, ",\"placement\":");
        jbuf_append_quoted(&jb, placement);
    }
    uint64_t active_serial = detail ? c->st.ext_detail_serial : c->st.ext_page_serial;
    {
        char mbuf[128];
        if (active_serial > 0ULL) {
            snprintf(mbuf, sizeof(mbuf),
                     ",\"detail\":%s,\"serial\":%llu,\"start_index\":%d,\"with_continuation\":%s,\"rows\":[",
                     detail ? "true" : "false", (unsigned long long)active_serial,
                     start_index >= 0 ? start_index : 0,
                     with_continuation ? "true" : "false");
        } else {
            snprintf(mbuf, sizeof(mbuf),
                     ",\"detail\":%s,\"start_index\":%d,\"with_continuation\":%s,\"rows\":[",
                     detail ? "true" : "false",
                     start_index >= 0 ? start_index : 0,
                     with_continuation ? "true" : "false");
        }
        jbuf_append_raw(&jb, mbuf);
    }
    for (size_t i = 0U; i < row_count; ++i) {
        if (!catalogue_row_live(c, rows[i], detail)) {
            jbuf_free(&jb);
            return false;
        }
        char nbuf[32];
        snprintf(nbuf, sizeof(nbuf), "%s%d", i == 0U ? "" : ",", rows[i]);
        jbuf_append_raw(&jb, nbuf);
    }
    jbuf_append_raw(&jb, "]}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, catalogue_action_kind(action), 0, 0);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_catalogue_direct_action_rows(mzt_ipc *c, const char *action,
                                              const int *rows, size_t row_count, bool detail,
                                              int start_index, bool with_continuation) {
    return mzt_ipc_ext_catalogue_direct_action_rows_ex(c, action, rows, row_count, detail,
                                                       start_index, with_continuation, NULL);
}

bool mzt_ipc_ext_catalogue_direct_action_root_ex(mzt_ipc *c, const char *action, const char *placement) {
    if (c == NULL || c->st.ext_cached || c->st.conn != MZT_CONN_CONNECTED || !c->st.ext_route_open ||
        action == NULL || action[0] == '\0') {
        return false;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-catalogue-direct-action\",\"args\":{\"route_id\":");
    jbuf_append_quoted(&jb, c->st.ext_route_id);
    jbuf_append_raw(&jb, ",\"action\":");
    jbuf_append_quoted(&jb, action);
    if (placement != NULL && placement[0] != '\0') {
        jbuf_append_raw(&jb, ",\"placement\":");
        jbuf_append_quoted(&jb, placement);
    }
    if (c->st.ext_detail_serial > 0ULL) {
        char sbuf[96];
        snprintf(sbuf, sizeof(sbuf), ",\"detail\":true,\"detail_root\":true,\"serial\":%llu}}",
                 (unsigned long long)c->st.ext_detail_serial);
        jbuf_append_raw(&jb, sbuf);
    } else {
        jbuf_append_raw(&jb, ",\"detail\":true,\"detail_root\":true}}");
    }
    bool ok = !jb.failed && send_json_line(c, jb.data, catalogue_action_kind(action), 0, 0);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_catalogue_direct_action_root(mzt_ipc *c, const char *action) {
    return mzt_ipc_ext_catalogue_direct_action_root_ex(c, action, NULL);
}

void mzt_ipc_ext_item_set_rating(mzt_ipc *c, int item_idx, int rating0to100) {
    if (c == NULL || c->st.ext_cached || mzt_catalogue_saved_row(&c->st, (size_t)item_idx)) return;
    if (item_idx >= 0 && (size_t)item_idx < c->st.ext_item_count) {
        c->st.ext_items[item_idx].rating = rating0to100;
        c->st.state_version++;
    } else if (item_idx < 0 && c->st.ext_has_detail_root) {
        c->st.ext_detail_root.rating = rating0to100;
        c->st.state_version++;
    }
}

bool mzt_ipc_ext_accounts_list(mzt_ipc *c, const char *extension_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    char qe[256];
    if (mzt_json_quote(extension_id, qe, sizeof(qe)) == 0U) return false;
    char buf[384];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extension-accounts-list\",\"args\":{\"extension_id\":%s}}", qe);
    bool ok = send_json_line_full(c, buf, REQ_EXT_ACCOUNTS, 0, 0, ++c->ext_accounts_seq, NULL, extension_id);
    if (ok && !strcmp(extension_id, c->st.ext_active_id) && !c->catalogue.key[0])
        c->catalogue.accounts_pending = true;
    return ok;
}

bool mzt_ipc_ext_account_switch(mzt_ipc *c, const char *extension_id, const char *account_id,
                                const char *label, const char *handle) {
    if (c == NULL || extension_id == NULL || extension_id[0] == '\0' ||
        account_id == NULL || account_id[0] == '\0') {
        return false;
    }
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.ext_account_count; ++i) {
            c->st.ext_accounts[i].active = (strcmp(c->st.ext_accounts[i].id, account_id) == 0);
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-account-switch\",\"args\":{\"extension_id\":");
    jbuf_append_quoted(&jb, extension_id);
    jbuf_append_raw(&jb, ",\"account_id\":");
    jbuf_append_quoted(&jb, account_id);
    if (label != NULL && label[0] != '\0') {
        jbuf_append_raw(&jb, ",\"label\":");
        jbuf_append_quoted(&jb, label);
    }
    if (handle != NULL && handle[0] != '\0') {
        jbuf_append_raw(&jb, ",\"handle\":");
        jbuf_append_quoted(&jb, handle);
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_EXT_ACCOUNT_SWITCH, 0, 0, 0, NULL, extension_id);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_set_enabled(mzt_ipc *c, const char *extension_id, bool enabled, bool ack_backlog) {
    if (c && mzt_ext_storage_waiting(&c->st)) return false;
    if (c == NULL || extension_id == NULL || extension_id[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.extension_count; ++i) {
            if (strcmp(c->st.extensions[i].id, extension_id) == 0) {
                c->st.extensions[i].enabled = enabled;
                c->st.extensions[i].can_invoke_actions = enabled;
                c->st.extensions[i].has_can_invoke_actions = true;
                copy_str(c->st.extensions[i].state, sizeof(c->st.extensions[i].state),
                         enabled ? "stopped" : "disabled");
                break;
            }
        }
        copy_str(c->st.ext_manager_notice, sizeof(c->st.ext_manager_notice),
                 enabled ? "Extension enabled." : "Extension disabled.");
        c->st.ext_manager_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    char qid[256];
    if (mzt_json_quote(extension_id, qid, sizeof(qid)) == 0U) return false;
    char buf[512];
    if (enabled) {
        snprintf(buf, sizeof(buf), "{\"command\":\"extensions-enable\",\"args\":{\"id\":%s}}", qid);
    } else {
        snprintf(buf, sizeof(buf),
                 "{\"command\":\"extensions-disable\",\"args\":{\"id\":%s,\"acknowledge_backlog\":%s}}",
                 qid, ack_backlog ? "true" : "false");
    }
    return send_json_line_full(c, buf, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL,
                               enabled ? "Extension enabled." : "Extension disabled.");
}

bool mzt_ipc_ext_reports(mzt_ipc *c, const char *extension_id, const char *target,
                         const char *action, bool confirmed) {
    if (!c || c->st.conn != MZT_CONN_CONNECTED || mzt_ext_storage_waiting(&c->st) ||
        !extension_id || !target || !action) return false;
    for (size_t i = 0U; i < c->pending_count; ++i)
        if (c->pending[i].kind == REQ_EXT_MANAGER_MUTATE) return false;
    const bool discard = strcmp(action, "discard") == 0;
    const bool hide = strcmp(action, "hide") == 0;
    if (discard != confirmed || (!discard && !hide && strcmp(action, "retry") != 0)) return false;
    for (size_t i = 0U; i < c->st.extension_count; ++i) {
        const mzt_ext_info *ext = &c->st.extensions[i];
        if (strcmp(extension_id, ext->id) != 0) continue;
        for (size_t j = 0U; j < ext->report_count; ++j) {
            const mzt_report_group *group = &ext->reports[j];
            if (strcmp(target, group->target) != 0) continue;
            if (!discard && !(hide ? group->visible > 0 : group->can_retry)) return false;
            char qid[256], buf[512];
            if (!mzt_json_quote(extension_id, qid, sizeof(qid))) return false;
            snprintf(buf, sizeof(buf), "{\"command\":\"extensions-reports\",\"args\":{\"id\":%s,"
                     "\"target\":\"%s\",\"action\":\"%s\"%s}}", qid, target, action,
                     discard ? ",\"confirmed\":true" : "");
            return send_json_line_full(c, buf, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL,
                discard ? "Reports discarded. Local history kept." :
                hide ? "Warning hidden. Reports retained." : "Retry requested. Waiting for acknowledgement.");
        }
    }
    return false;
}

bool mzt_ipc_ext_approve_update(mzt_ipc *c, const char *extension_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    char qid[256];
    if (mzt_json_quote(extension_id, qid, sizeof(qid)) == 0U) return false;
    char buf[384];
    snprintf(buf, sizeof(buf), "{\"command\":\"extensions-update\",\"args\":{\"id\":%s}}", qid);
    return send_json_line_full(c, buf, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL, "Extension update approved.");
}

bool mzt_ipc_ext_check_updates(mzt_ipc *c, const char *extension_id_opt) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.ext_manager_notice, sizeof(c->st.ext_manager_notice), "Update check complete.");
        c->st.ext_manager_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    c->st.ext_release_busy = true;
    char buf[384];
    if (extension_id_opt != NULL && extension_id_opt[0] != '\0') {
        char qid[256];
        if (mzt_json_quote(extension_id_opt, qid, sizeof(qid)) == 0U) {
            c->st.ext_release_busy = false;
            return false;
        }
        snprintf(buf, sizeof(buf), "{\"command\":\"extensions-check-updates\",\"args\":{\"id\":%s}}", qid);
    } else {
        snprintf(buf, sizeof(buf), "{\"command\":\"extensions-check-updates\",\"args\":{}}");
    }
    return send_json_line_full(c, buf, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL, "Checked for extension updates.");
}

bool mzt_ipc_ext_install_update(mzt_ipc *c, const char *extension_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    char qid[256];
    if (mzt_json_quote(extension_id, qid, sizeof(qid)) == 0U) return false;
    c->st.ext_release_busy = true;
    char buf[384];
    snprintf(buf, sizeof(buf), "{\"command\":\"extensions-install-update\",\"args\":{\"id\":%s}}", qid);
    return send_json_line_full(c, buf, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL, "Installing extension update...");
}

bool mzt_ipc_ext_install(mzt_ipc *c, const char *archive_or_url) {
    if (c == NULL || archive_or_url == NULL || archive_or_url[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.ext_manager_notice, sizeof(c->st.ext_manager_notice),
                 "Install requires a connected runtime.");
        c->st.ext_manager_notice_is_error = true;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extensions-install\",\"args\":{\"archive\":");
    jbuf_append_quoted(&jb, archive_or_url);
    jbuf_append_raw(&jb, "}}");
    c->st.ext_release_busy = true;
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL,
                                                "Extension installed.");
    jbuf_free(&jb);
    if (!ok) c->st.ext_release_busy = false;
    return ok;
}

bool mzt_ipc_ext_set_auto_update(mzt_ipc *c, const char *extension_id, bool enabled) {
    if (c == NULL || extension_id == NULL || extension_id[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.extension_count; ++i) {
            if (strcmp(c->st.extensions[i].id, extension_id) == 0) {
                c->st.extensions[i].auto_update = enabled;
                break;
            }
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    char qid[256];
    if (mzt_json_quote(extension_id, qid, sizeof(qid)) == 0U) return false;
    char buf[384];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extensions-auto-update\",\"args\":{\"id\":%s,\"enabled\":%s}}",
             qid, enabled ? "true" : "false");
    return send_json_line_full(c, buf, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL,
                               enabled ? "Auto-update enabled." : "Auto-update disabled.");
}

bool mzt_ipc_ext_set_online_checks(mzt_ipc *c, bool enabled) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.ext_online_checks = enabled;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    char buf[160];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extensions-online-checks\",\"args\":{\"enabled\":%s}}",
             enabled ? "true" : "false");
    return send_json_line_full(c, buf, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL,
                               enabled ? "Online release checks enabled." : "Online release checks disabled.");
}

bool mzt_ipc_ext_remove_connection(mzt_ipc *c, const char *extension_id,
                                   const char *connection_id, int64_t generation) {
    if (c == NULL || extension_id == NULL || extension_id[0] == '\0' ||
        connection_id == NULL || connection_id[0] == '\0') {
        return false;
    }
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.extension_count; ++i) {
            mzt_ext_info *ext = &c->st.extensions[i];
            if (strcmp(ext->id, extension_id) != 0) continue;
            for (int j = 0; j < ext->connection_count; ++j) {
                if (strcmp(ext->connections[j].connection, connection_id) == 0 &&
                    ext->connections[j].generation == generation) {
                    if (j + 1 < ext->connection_count) {
                        memmove(&ext->connections[j], &ext->connections[j + 1],
                                (size_t)(ext->connection_count - j - 1) * sizeof(ext->connections[0]));
                    }
                    ext->connection_count--;
                    break;
                }
            }
        }
        copy_str(c->st.ext_manager_notice, sizeof(c->st.ext_manager_notice), "Connection removed.");
        c->st.ext_manager_notice_is_error = false;
        c->st.ext_manager_notice_rev++;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    char qid[256], qcid[256];
    if (mzt_json_quote(extension_id, qid, sizeof(qid)) == 0U) return false;
    if (mzt_json_quote(connection_id, qcid, sizeof(qcid)) == 0U) return false;
    char buf[640];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extensions-remove-connection\",\"args\":{\"id\":%s,"
             "\"connection\":%s,\"generation\":%lld}}",
             qid, qcid, (long long)generation);
    return send_json_line_full(c, buf, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL, "Connection removed.");
}

bool mzt_ipc_ext_connect(mzt_ipc *c, const char *extension_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    char qid[256];
    if (mzt_json_quote(extension_id, qid, sizeof(qid)) == 0U) return false;
    char buf[384];
    snprintf(buf, sizeof(buf), "{\"command\":\"extensions-connect\",\"args\":{\"id\":%s}}", qid);
    return send_json_line_full(c, buf, REQ_EXT_MANAGER_MUTATE, 0, 0, 0, NULL, "Connecting extension...");
}

bool mzt_ipc_ext_signin_begin(mzt_ipc *c, const char *extension_id, const char *connection_id,
                              int64_t generation, const char *owner) {
    if (c == NULL || extension_id == NULL || extension_id[0] == '\0') return false;
    copy_str(c->st.ext_signin.extension_id, sizeof(c->st.ext_signin.extension_id), extension_id);
    if (owner != NULL && owner[0] != '\0') {
        copy_str(c->st.ext_signin.owner, sizeof(c->st.ext_signin.owner), owner);
    } else if (c->st.ext_signin.owner[0] == '\0') {
        snprintf(c->st.ext_signin.owner, sizeof(c->st.ext_signin.owner),
                 "umber-%llu", (unsigned long long)next_command_id(c));
    }
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.ext_signin.active = true;
        c->st.ext_signin.waiting = false;
        c->st.ext_signin.can_answer = false;
        c->st.ext_signin.can_launch = true;
        copy_str(c->st.ext_signin.stage, sizeof(c->st.ext_signin.stage), "device_code");
        copy_str(c->st.ext_signin.prompt_kind, sizeof(c->st.ext_signin.prompt_kind), "device-code");
        copy_str(c->st.ext_signin.title, sizeof(c->st.ext_signin.title), "Sign in to Extension");
        copy_str(c->st.ext_signin.message, sizeof(c->st.ext_signin.message),
                 "Enter this verification code in your browser.");
        copy_str(c->st.ext_signin.user_code, sizeof(c->st.ext_signin.user_code), "ABCD-EFGH");
        copy_str(c->st.ext_signin.verification_uri, sizeof(c->st.ext_signin.verification_uri),
                 "https://example.invalid/device");
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-signin-begin\",\"args\":{\"id\":");
    jbuf_append_quoted(&jb, extension_id);
    if (connection_id != NULL && connection_id[0] != '\0') {
        jbuf_append_raw(&jb, ",\"connection_id\":");
        jbuf_append_quoted(&jb, connection_id);
        if (generation > 0) {
            char gb[48];
            snprintf(gb, sizeof(gb), ",\"generation\":%lld", (long long)generation);
            jbuf_append_raw(&jb, gb);
        }
    }
    jbuf_append_raw(&jb, "}}");
    c->st.ext_signin.active = true;
    copy_str(c->st.ext_signin.stage, sizeof(c->st.ext_signin.stage), "starting");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_EXT_SIGNIN_BEGIN, 0, 0);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_signin_view(mzt_ipc *c, const char *extension_id, const char *owner) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-signin-view\",\"args\":{\"id\":");
    jbuf_append_quoted(&jb, extension_id);
    if (owner != NULL && owner[0] != '\0') {
        jbuf_append_raw(&jb, ",\"owner\":");
        jbuf_append_quoted(&jb, owner);
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_EXT_SIGNIN_VIEW, 0, 0);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_signin_answer(mzt_ipc *c, const char *extension_id, const char *owner,
                               const char *ticket, const char *value, bool secret) {
    if (c == NULL || extension_id == NULL || extension_id[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.ext_signin.active = false;
        copy_str(c->st.ext_signin.stage, sizeof(c->st.ext_signin.stage), "finished");
        copy_str(c->st.ext_signin.message, sizeof(c->st.ext_signin.message), "Sign-in submitted.");
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-signin-answer\",\"args\":{\"id\":");
    jbuf_append_quoted(&jb, extension_id);
    if (owner != NULL && owner[0] != '\0') {
        jbuf_append_raw(&jb, ",\"owner\":");
        jbuf_append_quoted(&jb, owner);
    }
    if (ticket != NULL && ticket[0] != '\0') {
        jbuf_append_raw(&jb, ",\"ticket\":");
        jbuf_append_quoted(&jb, ticket);
    }
    jbuf_append_raw(&jb, ",\"value\":");
    jbuf_append_quoted(&jb, value != NULL ? value : "");
    jbuf_append_raw(&jb, "}}");
    if (secret) c->tx_has_secret = true;
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_EXT_SIGNIN_ANSWER, 0, 0);
    if (secret && jb.data != NULL && jb.cap > 0U) {
        ipc_secure_zero(jb.data, jb.cap);
    }
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_signin_launch(mzt_ipc *c, const char *extension_id, const char *owner,
                               const char *ticket) {
    if (c == NULL || extension_id == NULL || extension_id[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->st.ext_signin.verification_uri[0] != '\0') {
            copy_str(c->st.ext_signin.pending_launch_url, sizeof(c->st.ext_signin.pending_launch_url),
                     c->st.ext_signin.verification_uri);
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-signin-launch\",\"args\":{\"id\":");
    jbuf_append_quoted(&jb, extension_id);
    if (ticket != NULL && ticket[0] != '\0') {
        jbuf_append_raw(&jb, ",\"ticket\":");
        jbuf_append_quoted(&jb, ticket);
    }
    jbuf_append_raw(&jb, ",\"opened\":true}}");
    (void)owner;
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_EXT_SIGNIN_LAUNCH, 0, 0);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ext_signin_cancel(mzt_ipc *c, const char *extension_id, const char *owner) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO || extension_id == NULL || extension_id[0] == '\0') {
        c->st.ext_signin.active = false;
        c->st.ext_signin.waiting = false;
        c->st.ext_signin.can_answer = false;
        c->st.ext_signin.can_launch = false;
        copy_str(c->st.ext_signin.stage, sizeof(c->st.ext_signin.stage), "cancelled");
        copy_str(c->st.ext_signin.message, sizeof(c->st.ext_signin.message), "Sign-in cancelled.");
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-signin-cancel\",\"args\":{\"id\":");
    jbuf_append_quoted(&jb, extension_id);
    jbuf_append_raw(&jb, "}}");
    (void)owner;
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_EXT_SIGNIN_CANCEL, 0, 0);
    jbuf_free(&jb);
    return ok;
}

void mzt_ipc_ext_signin_take_launch_url(mzt_ipc *c, char *out_url, size_t out_cap) {
    if (out_url != NULL && out_cap > 0U) out_url[0] = '\0';
    if (c == NULL || c->st.ext_signin.pending_launch_url[0] == '\0') return;
    if (out_url != NULL && out_cap > 0U) {
        copy_str(out_url, out_cap, c->st.ext_signin.pending_launch_url);
    }
    c->st.ext_signin.pending_launch_url[0] = '\0';
}

bool mzt_ipc_ext_vault_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!c->st.ext_vault.loaded) {
            copy_str(c->st.ext_vault.backend, sizeof(c->st.ext_vault.backend), "keyring");
            copy_str(c->st.ext_vault.state, sizeof(c->st.ext_vault.state), "ready");
            c->st.ext_vault.persistent = true;
            c->st.ext_vault.unlocked = true;
            c->st.ext_vault.loaded = true;
            c->st.ext_vault.description[0] = '\0';
            format_vault_description(&c->st.ext_vault);
        }
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"extension-vault-status\",\"args\":{}}", REQ_EXT_VAULT_STATUS, 0, 0);
}

bool mzt_ipc_ext_vault_select_backend(mzt_ipc *c, const char *backend) {
    if (c == NULL || backend == NULL || backend[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.ext_vault.backend, sizeof(c->st.ext_vault.backend), backend);
        c->st.ext_vault.persistent = (strcasecmp(backend, "session-memory") != 0 &&
                                      strcasecmp(backend, "memory") != 0);
        if (strcasecmp(backend, "passphrase") == 0) {
            copy_str(c->st.ext_vault.state, sizeof(c->st.ext_vault.state), "locked");
            c->st.ext_vault.unlocked = false;
        } else {
            copy_str(c->st.ext_vault.state, sizeof(c->st.ext_vault.state), "ready");
            c->st.ext_vault.unlocked = true;
        }
        c->st.ext_vault.loaded = true;
        c->st.ext_vault.description[0] = '\0';
        format_vault_description(&c->st.ext_vault);
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    char qb[64];
    if (mzt_json_quote(backend, qb, sizeof(qb)) == 0U) return false;
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"command\":\"extension-vault-select-backend\",\"args\":{\"backend\":%s}}", qb);
    return send_json_line_full(c, buf, REQ_EXT_VAULT_MUTATE, 0, 0, 0, NULL, "Secret storage backend changed.");
}

bool mzt_ipc_ext_vault_open(mzt_ipc *c, bool create, const char *passphrase) {
    if (c == NULL || passphrase == NULL || passphrase[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.ext_vault.backend, sizeof(c->st.ext_vault.backend), "passphrase");
        copy_str(c->st.ext_vault.state, sizeof(c->st.ext_vault.state), "ready");
        c->st.ext_vault.persistent = true;
        c->st.ext_vault.unlocked = true;
        c->st.ext_vault.opening = false;
        c->st.ext_vault.exists = true;
        c->st.ext_vault.loaded = true;
        c->st.ext_vault.description[0] = '\0';
        format_vault_description(&c->st.ext_vault);
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, create
        ? "{\"command\":\"extension-vault-open\",\"args\":{\"create\":true,\"passphrase\":"
        : "{\"command\":\"extension-vault-open\",\"args\":{\"create\":false,\"passphrase\":");
    jbuf_append_quoted(&jb, passphrase);
    jbuf_append_raw(&jb, "}}");
    c->tx_has_secret = true;
    c->st.ext_vault.opening = true;
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_EXT_VAULT_MUTATE, 0, 0, 0, NULL,
                                                create ? "Vault created and unlocked." : "Vault unlocked.");
    if (jb.data != NULL && jb.cap > 0U) {
        ipc_secure_zero(jb.data, jb.cap);
    }
    jbuf_free(&jb);
    if (!ok) c->st.ext_vault.opening = false;
    return ok;
}

bool mzt_ipc_ext_vault_lock(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.ext_vault.state, sizeof(c->st.ext_vault.state), "locked");
        c->st.ext_vault.unlocked = false;
        c->st.ext_vault.opening = false;
        c->st.ext_vault.description[0] = '\0';
        format_vault_description(&c->st.ext_vault);
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line_full(c, "{\"command\":\"extension-vault-lock\",\"args\":{}}",
                               REQ_EXT_VAULT_MUTATE, 0, 0, 0, NULL, "Vault locked.");
}

void mzt_ipc_ext_settings_clear(mzt_ipc *c) {
    if (c == NULL) return;
    ++c->ext_settings_seq;
    c->ext_settings_req_ext[0] = '\0';
    uint64_t next_ser = c->st.ext_settings.serial + 1U;
    memset(&c->st.ext_settings, 0, sizeof(c->st.ext_settings));
    c->st.ext_settings.serial = next_ser;
    c->st.state_version++;
}

bool mzt_ipc_ext_settings_get(mzt_ipc *c, const char *extension_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED ||
        extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    char qe[256];
    if (mzt_json_quote(extension_id, qe, sizeof(qe)) == 0U) return false;
    char buf[384];
    int n = snprintf(buf, sizeof(buf),
                     "{\"command\":\"extension-settings-get\",\"args\":{\"extension_id\":%s}}", qe);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return false;

    int64_t seq = ++c->ext_settings_seq;
    copy_str(c->ext_settings_req_ext, sizeof(c->ext_settings_req_ext), extension_id);
    if (strcmp(c->st.ext_settings.extension_id, extension_id) != 0) {
        uint64_t next_ser = c->st.ext_settings.serial + 1U;
        memset(&c->st.ext_settings, 0, sizeof(c->st.ext_settings));
        copy_str(c->st.ext_settings.extension_id, sizeof(c->st.ext_settings.extension_id), extension_id);
        c->st.ext_settings.serial = next_ser;
    }
    c->st.ext_settings.loading = true;
    c->st.ext_settings.saving = false;
    c->st.ext_settings.has_error = false;
    c->st.ext_settings.unsupported = false;
    c->st.ext_settings.error[0] = '\0';
    bool ok = send_json_line_full(c, buf, REQ_EXT_SETTINGS_GET, 0, 0, seq, NULL, extension_id);
    if (!ok) c->st.ext_settings.loading = false;
    c->st.state_version++;
    return ok;
}

bool mzt_ipc_ext_settings_set(mzt_ipc *c, const char *extension_id,
                              const char *const *keys,
                              const mzt_ext_setting_value *values, int count) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED ||
        extension_id == NULL || extension_id[0] == '\0' ||
        keys == NULL || values == NULL || count <= 0 || count > MZT_EXT_SETTINGS_MAX_FIELDS) {
        return false;
    }
    mzt_ext_settings_state *es = &c->st.ext_settings;
    if (!es->loaded || strcmp(es->extension_id, extension_id) != 0 || es->field_count <= 0) {
        return false;
    }

    for (int i = 0; i < count; ++i) {
        if (!mzt_ext_settings_key_valid(keys[i])) return false;
        for (int j = 0; j < i; ++j) {
            if (strcmp(keys[i], keys[j]) == 0) return false;
        }
        const mzt_ext_setting_field *f = NULL;
        for (int fi = 0; fi < es->field_count; ++fi) {
            if (strcmp(es->fields[fi].key, keys[i]) == 0) {
                f = &es->fields[fi];
                break;
            }
        }
        if (f == NULL || values[i].type != f->type) return false;
        if (f->type == MZT_EXT_SETTING_CHOICE) {
            if (mzt_ext_settings_find_choice(f, values[i].s) < 0) return false;
        } else if (f->type == MZT_EXT_SETTING_INT) {
            if (values[i].i < -9007199254740991LL || values[i].i > 9007199254740991LL) return false;
            if ((f->has_min && values[i].i < f->min_val) || (f->has_max && values[i].i > f->max_val)) {
                return false;
            }
        } else if (f->type == MZT_EXT_SETTING_TEXT) {
            if (!mzt_ext_settings_validate_text(f, values[i].s, NULL, 0U)) return false;
        }
    }

    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"extension-settings-set\",\"args\":{\"extension_id\":");
    jbuf_append_quoted(&jb, extension_id);
    jbuf_append_raw(&jb, ",\"values\":{");
    for (int i = 0; i < count; ++i) {
        if (i > 0) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, keys[i]);
        jbuf_append_raw(&jb, ":");
        if (values[i].type == MZT_EXT_SETTING_BOOL) {
            jbuf_append_raw(&jb, values[i].b ? "true" : "false");
        } else if (values[i].type == MZT_EXT_SETTING_INT) {
            char nbuf[48];
            snprintf(nbuf, sizeof(nbuf), "%lld", (long long)values[i].i);
            jbuf_append_raw(&jb, nbuf);
        } else {
            jbuf_append_quoted(&jb, values[i].s);
        }
    }
    jbuf_append_raw(&jb, "}}}");

    int64_t seq = ++c->ext_settings_seq;
    copy_str(c->ext_settings_req_ext, sizeof(c->ext_settings_req_ext), extension_id);
    es->saving = true;
    es->loading = false;
    es->has_error = false;
    es->unsupported = false;
    es->error[0] = '\0';
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_EXT_SETTINGS_SET, 0, 0, seq, NULL, extension_id);
    jbuf_free(&jb);
    if (!ok) es->saving = false;
    c->st.state_version++;
    return ok;
}

bool mzt_ipc_ext_settings_reset(mzt_ipc *c, const char *extension_id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED ||
        extension_id == NULL || extension_id[0] == '\0') {
        return false;
    }
    mzt_ext_settings_state *es = &c->st.ext_settings;
    if (!es->loaded || strcmp(es->extension_id, extension_id) != 0 || es->field_count <= 0) {
        return false;
    }
    char qe[256];
    if (mzt_json_quote(extension_id, qe, sizeof(qe)) == 0U) return false;
    char buf[384];
    int n = snprintf(buf, sizeof(buf),
                     "{\"command\":\"extension-settings-set\",\"args\":{\"extension_id\":%s,\"reset\":true}}", qe);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return false;

    int64_t seq = ++c->ext_settings_seq;
    copy_str(c->ext_settings_req_ext, sizeof(c->ext_settings_req_ext), extension_id);
    es->saving = true;
    es->loading = false;
    es->has_error = false;
    es->unsupported = false;
    es->error[0] = '\0';
    bool ok = send_json_line_full(c, buf, REQ_EXT_SETTINGS_SET, 1, 0, seq, NULL, extension_id);
    if (!ok) es->saving = false;
    c->st.state_version++;
    return ok;
}

/* ==================== Slice 5: Real Scrobblers & Qt Dialogs RPCs ==================== */

static bool jbuf_append_f64(mzt_jbuf *jb, double v) {
    char tmp[48];
    snprintf(tmp, sizeof(tmp), "%.4f", v);
    return jbuf_append_raw(jb, tmp);
}

bool mzt_ipc_scrobbler_set_enabled(mzt_ipc *c, const char *id, bool enabled) {
    return c && mzt_scrobbler_target(&c->st, id) && set_scrobbler_switch(c, id, enabled);
}

static bool demo_scrobbler_add(mzt_ipc *c, const mzt_scrobbler_save *save) {
    if (c->st.scrobbler_count >= c->st.scrobbler_cap) {
        size_t ncap = c->st.scrobbler_cap == 0U ? 8U : c->st.scrobbler_cap * 2U;
        mzt_scrobbler_dest *nd = (mzt_scrobbler_dest *)realloc(c->st.scrobblers, ncap * sizeof(*nd));
        if (nd == NULL) return false;
        c->st.scrobblers = nd;
        c->st.scrobbler_cap = ncap;
    }
    mzt_scrobbler_dest *d = &c->st.scrobblers[c->st.scrobbler_count++];
    memset(d, 0, sizeof(*d));
    snprintf(d->id, sizeof(d->id), "%s-%zu", save->kind, c->st.scrobbler_count);
    copy_str(d->kind, sizeof(d->kind), save->kind);
    copy_str(d->type, sizeof(d->type), save->kind);
    copy_str(d->name, sizeof(d->name), (save->name != NULL && save->name[0] != '\0') ? save->name : save->kind);
    copy_str(d->endpoint, sizeof(d->endpoint), save->endpoint != NULL ? save->endpoint : "");
    copy_str(d->api_root, sizeof(d->api_root), d->endpoint);
    copy_str(d->username, sizeof(d->username), save->username != NULL ? save->username : "");
    d->enabled = true;
    d->token_set = save->token != NULL && save->token[0] != '\0';
    d->authenticated = d->token_set;
    copy_str(d->status_text, sizeof(d->status_text), d->authenticated ? "Configured" : "Credentials needed");
    c->st.scrobblers_loaded = true;
    copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), "Scrobbler destination added.");
    c->st.scrobbler_notice_is_error = false;
    c->st.state_version++;
    return true;
}

static bool scrobbler_credentials_set(mzt_ipc *c, const char *id, const char *name,
                                          const char *username, const char *endpoint, const char *token) {
    if (c == NULL || id == NULL || id[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.scrobbler_count; ++i) {
            if (strcmp(c->st.scrobblers[i].id, id) == 0) {
                if (name != NULL && name[0] != '\0' && !c->st.scrobblers[i].reserved) {
                    copy_str(c->st.scrobblers[i].name, sizeof(c->st.scrobblers[i].name), name);
                }
                if (username != NULL) copy_str(c->st.scrobblers[i].username, sizeof(c->st.scrobblers[i].username), username);
                if (endpoint != NULL && endpoint[0] != '\0' && !c->st.scrobblers[i].reserved) {
                    copy_str(c->st.scrobblers[i].endpoint, sizeof(c->st.scrobblers[i].endpoint), endpoint);
                    copy_str(c->st.scrobblers[i].api_root, sizeof(c->st.scrobblers[i].api_root), endpoint);
                }
                if (token != NULL && token[0] != '\0') {
                    c->st.scrobblers[i].token_set = true;
                    c->st.scrobblers[i].authenticated = true;
                    copy_str(c->st.scrobblers[i].status_text, sizeof(c->st.scrobblers[i].status_text), "Credentials saved");
                }
                break;
            }
        }
        copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), "Scrobbler destination updated.");
        c->st.scrobbler_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"scrobbler-credentials-set\",\"args\":{\"id\":");
    jbuf_append_quoted(&jb, id);
    if (name != NULL && name[0] != '\0') {
        jbuf_append_raw(&jb, ",\"name\":");
        jbuf_append_quoted(&jb, name);
    }
    if (username != NULL) {
        jbuf_append_raw(&jb, ",\"username\":");
        jbuf_append_quoted(&jb, username);
    }
    if (endpoint != NULL && endpoint[0] != '\0') {
        jbuf_append_raw(&jb, ",\"endpoint\":");
        jbuf_append_quoted(&jb, endpoint);
    }
    if (token != NULL && token[0] != '\0') {
        jbuf_append_raw(&jb, ",\"token\":");
        jbuf_append_quoted(&jb, token);
    }
    jbuf_append_raw(&jb, "}}");
    bool has_tok = (token != NULL && token[0] != '\0');
    if (has_tok) c->tx_has_secret = true;
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_SCROBBLER_MUTATE, 0, 0, 0, id,
                                                "Scrobbler destination updated.");
    if (jb.data != NULL && jb.cap > 0U) {
        ipc_secure_zero(jb.data, jb.cap);
    }
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_scrobbler_save(mzt_ipc *c, const mzt_scrobbler_save *save) {
    if (c == NULL || save == NULL || (save->id == NULL && save->kind == NULL)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        return save->id != NULL
            ? scrobbler_credentials_set(c, save->id, save->name, save->username, save->endpoint, save->token)
            : demo_scrobbler_add(c, save);
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf args = {0};
    jbuf_append_raw(&args, save->id != NULL ? "{\"id\":" : "{\"kind\":");
    jbuf_append_quoted(&args, save->id != NULL ? save->id : save->kind);
    edit_string(&args, "name", save->name);
    edit_string(&args, "endpoint", save->endpoint);
    edit_string(&args, "username", save->username);
    edit_string(&args, "token", save->token);
    edit_string(&args, "api_key", save->api_key);
    edit_string(&args, "api_secret", save->api_secret);
    edit_string(&args, "backend", save->backend);
    if (save->allow_unencrypted) jbuf_append_raw(&args, ",\"allow_unencrypted\":true");
    jbuf_append_raw(&args, "}");
    if (save->token != NULL || save->api_key != NULL || save->api_secret != NULL) c->tx_has_secret = true;
    const bool ok = !args.failed && mzt_ipc_workflow_request(c, MZT_WORKFLOW_ACTION,
        save->id != NULL ? "scrobbler-credentials-set" : "scrobbler-add", args.data);
    if (args.data != NULL && args.cap > 0U) ipc_secure_zero(args.data, args.cap);
    jbuf_free(&args);
    return ok;
}

bool mzt_ipc_scrobbler_credentials_set_ex(mzt_ipc *c, const char *id, const char *name,
                                          const char *username, const char *endpoint, const char *token) {
    return scrobbler_credentials_set(c, id, name, username, endpoint, token);
}

bool mzt_ipc_scrobbler_credentials_set(mzt_ipc *c, const char *id, const char *username,
                                       const char *endpoint, const char *token) {
    return mzt_ipc_scrobbler_credentials_set_ex(c, id, NULL, username, endpoint, token);
}

bool mzt_ipc_history_forget_behavior(mzt_ipc *c, const mzt_history_row *row, bool include_imported) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || row == NULL ||
        row->id <= 0 || row->track.path[0] == '\0') return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"history-forget-behavior\",\"args\":{\"id\":");
    jbuf_append_i64(&jb, row->id);
    jbuf_append_raw(&jb, ",\"path\":");
    jbuf_append_quoted(&jb, row->track.path);
    jbuf_append_raw(&jb, include_imported ? ",\"include_imported\":true}}" : "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_HISTORY_MUTATE, 0, 0, 0, NULL,
                                                "Forgot listening behavior for track.");
    jbuf_free(&jb);
    return ok;
}

static bool send_backlog(mzt_ipc *c, req_kind kind, mzt_jbuf *jb, char (*scope)[96], size_t n, size_t listens) {
    for (size_t i = 0; i < n; ++i) {
        if (i) jbuf_append_raw(jb, ",");
        jbuf_append_quoted(jb, scope[i]);
    }
    jbuf_append_raw(jb, "]}}");
    bool ok = !jb->failed && send_json_line_full(c, jb->data, kind, 0, 0, (int64_t)(listens * n),
                                               c->st.history_generation, NULL);
    jbuf_free(jb);
    if (!ok) {
        free(scope);
        return false;
    }
    pending_req *pr = &c->pending[c->pending_count - 1];
    pr->backlog_ids = scope;
    pr->backlog_count = n;
    ++c->st.backlog_pending;
    c->st.backlog_notice_until_ms = 0;
    ++c->st.state_version;
    return true;
}

bool mzt_ipc_history_scrobble_selected(mzt_ipc *c, const size_t *rows, size_t count,
                                        const char *const *destinations, size_t dest_count) {
    if (!c || !rows || !count || count > 5000 || !destinations || !dest_count || dest_count > 50000 / count ||
        c->st.conn != MZT_CONN_CONNECTED || c->st.backlog_pending || c->st.history_read != MZT_READ_READY ||
        strcmp(c->st.history_generation, c->st.store_generation)) return false;
    char (*scope)[96] = calloc(dest_count, sizeof(*scope));
    if (!scope) return false;
    for (size_t i = 0; i < dest_count; ++i) {
        const mzt_scrobbler_dest *dest = mzt_scrobbler_target(&c->st, destinations[i]);
        if (!dest || !dest->enabled) {
            free(scope);
            return false;
        }
        copy_str(scope[i], sizeof(*scope), dest->id);
    }

    mzt_jbuf jb = {0};
    size_t n = 0;
    bool selected = false;
    for (size_t i = 0; i < count; ++i) {
        if (rows[i] >= c->st.history_count) goto invalid;
        const mzt_history_row *row = &c->st.history_rows[rows[i]];
        if (row->placeholder) continue;
        bool native = row->listen_id[0] != 0;
        if (!row->locally_recorded || !row->time_known || (n && native != selected)) goto invalid;
        if (native) {
            if (row->id != 0 || !c->st.history_generation[0] || c->st.history_requires_upgrade) goto invalid;
        } else if (row->id <= 0 || !strncmp(c->st.history_generation, "localgen_", 9)) {
            goto invalid;
        }
        if (!n) {
            selected = native;
            jbuf_append_raw(&jb, "{\"command\":\"history-scrobble-selected\",\"args\":{\"store_generation\":");
            jbuf_append_quoted(&jb, c->st.history_generation);
            jbuf_append_raw(&jb, native ? ",\"listen_ids\":[" : ",\"ids\":[");
        } else {
            jbuf_append_raw(&jb, ",");
        }
        if (native) jbuf_append_quoted(&jb, row->listen_id);
        else jbuf_append_i64(&jb, row->id);
        ++n;
    }
    if (!n) goto invalid;
    jbuf_append_raw(&jb, "],\"destination_ids\":[");
    return send_backlog(c, REQ_HISTORY_SCROBBLE, &jb, scope, dest_count, n);
invalid:
    free(scope);
    jbuf_free(&jb);
    return false;
}

static bool request_backlog(mzt_ipc *c, const char *const *ids, size_t count, req_kind kind) {
    if (!c || !ids || !count || c->st.scrobblers_read != MZT_READ_READY) return false;
    for (size_t i = 0; i < c->pending_count; ++i)
        if (c->pending[i].kind == kind && c->pending[i].backlog_ids) return false;
    bool retry = kind == REQ_SCROBBLER_RETRY;

    /* Own the exact submission across status refreshes and changes of filter. */
    char (*scope)[96] = calloc(count, sizeof(*scope));
    if (!scope) return false;
    size_t n = 0;
    for (size_t i = 0; i < count; ++i) {
        const mzt_scrobbler_dest *dest = mzt_scrobbler_target(&c->st, ids[i]);
        if (!dest || isspace((unsigned char)ids[i][0]) || isspace((unsigned char)ids[i][strlen(ids[i]) - 1])) {
            free(scope);
            return false;
        }
        size_t j = 0;
        while (j < n && strcmp(scope[j], ids[i])) ++j;
        if (j == n) copy_str(scope[n++], sizeof(*scope), ids[i]);
    }
    if (c->st.conn == MZT_CONN_DEMO) {
        int64_t changed = 0;
        bool eligible = false;
        for (size_t i = 0; i < c->st.scrobbler_count; ++i) {
            mzt_scrobbler_dest *dest = &c->st.scrobblers[i];
            for (size_t j = 0; j < n; ++j) {
                if (strcmp(dest->id, scope[j])) continue;
                if (retry && (c->st.scrobblers_offline || !dest->enabled)) break;
                eligible = true;
                changed += dest->pending;
                if (retry) dest->sent += dest->pending;
                dest->pending = dest->queued_count = 0;
                break;
            }
        }
        free(scope);
        if (!eligible) {
            backlog_notice(c, "Retry requires an enabled destination and Offline mode turned off.", true);
            return true;
        }
        ++c->st.scrobblers_revision;
        if (retry) backlog_notice(c, "Demo retry processed for enabled destinations.", false);
        else backlog_cleared(c, changed);
        return true;
    }
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, retry
        ? "{\"command\":\"scrobbler-retry-pending\",\"args\":{\"destination_ids\":["
        : "{\"command\":\"scrobbler-clear-backlog\",\"args\":{\"require_configured\":true,\"destination_ids\":[");
    return send_backlog(c, kind, &jb, scope, n, 0);
}

bool mzt_ipc_scrobbler_retry_pending(mzt_ipc *c, const char *const *ids, size_t count) {
    return request_backlog(c, ids, count, REQ_SCROBBLER_RETRY);
}

bool mzt_ipc_scrobbler_clear_backlog(mzt_ipc *c, const char *const *ids, size_t count) {
    return request_backlog(c, ids, count, REQ_SCROBBLER_CLEAR);
}

bool mzt_ipc_fetch_ui_legacy_settings(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    c->st.legacy_settings_requested = true;
    return send_json_line(c, "{\"command\":\"ui-legacy-settings-export\",\"args\":{}}",
                          REQ_UI_LEGACY_SETTINGS_EXPORT, 0, 0);
}

static void append_navigation_session(mzt_jbuf *jb, const mzt_extension_session *session) {
    jbuf_append_raw(jb, "\"extension_id\":");
    jbuf_append_quoted(jb, session->extension_id);
    jbuf_append_raw(jb, ",\"connection_id\":");
    jbuf_append_quoted(jb, session->connection_id);
    char generations[128];
    snprintf(generations, sizeof(generations),
             ",\"connection_generation\":%llu,\"process_generation\":%llu",
             (unsigned long long)session->connection_generation, (unsigned long long)session->process_generation);
    jbuf_append_raw(jb, generations);
}

void mzt_ipc_cancel_track_link(mzt_ipc *c) {
    if (c) c->st.ext_track_link_pending = false;
}

bool mzt_ipc_open_track_entity(mzt_ipc *c, const char *occurrence, bool album,
                               const mzt_entity_link *link) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || c->st.ext_track_link_pending ||
        occurrence == NULL || occurrence[0] == '\0' || link == NULL || link->key[0] == '\0')
        return false;

    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"extension-catalogue-detail\",\"args\":{\"occurrence_id\":");
    jbuf_append_quoted(&jb, occurrence);
    jbuf_append_raw(&jb, album ? ",\"field\":\"album\",\"target\":{" : ",\"field\":\"artist\",\"target\":{");
    append_navigation_session(&jb, &link->session);
    jbuf_append_raw(&jb, ",\"type\":\"catalogue-detail\",\"destination\":");
    jbuf_append_quoted(&jb, link->destination);
    jbuf_append_raw(&jb, ",\"service\":");
    jbuf_append_quoted(&jb, link->service);
    jbuf_append_raw(&jb, ",\"item\":");
    jbuf_append_quoted(&jb, link->item);
    jbuf_append_raw(&jb, ",\"key\":");
    jbuf_append_quoted(&jb, link->key);
    jbuf_append_raw(&jb, ",\"kind\":");
    jbuf_append_quoted(&jb, link->kind);
    jbuf_append_raw(&jb, "}}}");
    bool sent = !jb.failed && send_json_line_full(c, jb.data, REQ_EXT_TRACK_LINK, 0, 0,
                                                  ++c->link_serial, NULL, NULL);
    jbuf_free(&jb);
    if (sent) {
        c->expected_link = *link;
        c->link_extensions_rev = c->st.extensions_push_rev;
        c->link_queue_rev = c->st.queue_revision;
    }
    c->st.ext_track_link_pending = sent;
    return sent;
}

bool mzt_ipc_start_extension_radio(mzt_ipc *c, const char *occurrence,
                                   const mzt_extension_session *session) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED || occurrence == NULL || occurrence[0] == '\0' ||
        session == NULL || session->extension_id[0] == '\0') return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"extension-radio-start\",\"args\":{\"occurrence_id\":");
    jbuf_append_quoted(&jb, occurrence);
    jbuf_append_raw(&jb, ",\"target\":{");
    append_navigation_session(&jb, session);
    jbuf_append_raw(&jb, "}}}");
    bool sent = !jb.failed && send_json_line(c, jb.data, REQ_EXT_RADIO_START, 0, 0);
    jbuf_free(&jb);
    return sent;
}

bool mzt_ipc_queue_radio_cancel(mzt_ipc *c, int64_t id) {
    if (c == NULL || c->st.conn != MZT_CONN_CONNECTED) return false;
    char buf[128];
    if (id > 0) {
        snprintf(buf, sizeof(buf), "{\"command\":\"queue-radio-cancel\",\"args\":{\"id\":%" PRId64 "}}", id);
    } else {
        snprintf(buf, sizeof(buf), "{\"command\":\"queue-radio-cancel\",\"args\":{}}");
    }
    return send_json_line(c, buf, REQ_QUEUE_RADIO_CANCEL, 0, 0);
}

bool mzt_ipc_radio_tuner_toggle_chip(mzt_ipc *c, int chip_idx) {
    if (c == NULL || chip_idx < 0 || (size_t)chip_idx >= c->st.radio_tuner_chip_count) return false;
    c->st.radio_tuner_chips[chip_idx].active = !c->st.radio_tuner_chips[chip_idx].active;
    c->st.state_version++;
    if (c->st.conn == MZT_CONN_CONNECTED) {
        return mzt_ipc_radio_refresh(c);
    }
    return true;
}

bool mzt_ipc_radio_tuner_dismiss(mzt_ipc *c) {
    if (c == NULL) return false;
    c->st.radio_tuner_active = false;
    c->st.radio_tuner_dismissed = true;
    c->st.state_version++;
    return true;
}

bool mzt_ipc_search_rebuild_index(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.search_index_state, sizeof(c->st.search_index_state), "ready");
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_simple_action(c, "search-rebuild", "{}", REQ_ACTION);
}

bool mzt_scrobbler_removable(const mzt_ipc_state *st, const mzt_scrobbler_dest *dest) {
    if (st == NULL || dest == NULL || st->scrobbler_removal_pending || !st->scrobblers_loaded ||
        dest->reserved || dest->removal_incomplete || dest->pending < 0 || !dest->id[0] ||
        strcmp(dest->health, "busy") == 0 ||
        strcmp(dest->id, "lastfm") == 0 || strcmp(dest->id, "listenbrainz") == 0) return false;
    if (st->conn == MZT_CONN_DEMO) return true;
    if (st->conn != MZT_CONN_CONNECTED || st->protocol_version < 2 || st->scrobblers_read != MZT_READ_READY)
        return false;
    /* Runtime custom IDs are canonical non-null UUIDs. Demo servers have local labels. */
    const char *id = dest->id;
    if (strlen(id) != 36U || strcmp(id, "00000000-0000-0000-0000-000000000000") == 0) return false;
    for (int i = 0; i < 36; ++i) {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? id[i] != '-' : strchr("0123456789abcdef", id[i]) == NULL) return false;
    }
    return true;
}

const mzt_scrobbler_dest *mzt_scrobbler_target(const mzt_ipc_state *st, const char *id) {
    if (st == NULL || id == NULL || !id[0] || !st->scrobblers_loaded) return NULL;
    if (st->conn != MZT_CONN_DEMO &&
        (st->conn != MZT_CONN_CONNECTED || st->protocol_version < 2 || st->scrobblers_read != MZT_READ_READY))
        return NULL;
    const mzt_scrobbler_dest *target = NULL;
    for (size_t i = 0; i < st->scrobbler_count; ++i) {
        if (strcmp(st->scrobblers[i].id, id) != 0) continue;
        if (target != NULL) return NULL;
        target = &st->scrobblers[i];
    }
    return target;
}

const mzt_scrobbler_dest *mzt_scrobbler_removal_target(const mzt_ipc_state *st, const char *id) {
    const mzt_scrobbler_dest *target = mzt_scrobbler_target(st, id);
    return mzt_scrobbler_removable(st, target) ? target : NULL;
}

bool mzt_ipc_scrobbler_remove(mzt_ipc *c, const char *id) {
    const mzt_scrobbler_dest *target = mzt_scrobbler_removal_target(mzt_ipc_get_state(c), id);
    if (target == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        size_t i = (size_t)(target - c->st.scrobblers);
        if (i + 1U < c->st.scrobbler_count) {
            memmove(&c->st.scrobblers[i], &c->st.scrobblers[i + 1U],
                    (c->st.scrobbler_count - i - 1U) * sizeof(c->st.scrobblers[0]));
        }
        c->st.scrobbler_count--;
        ++c->st.scrobblers_revision;
        copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), "Scrobbler destination removed.");
        c->st.scrobbler_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"scrobbler-remove\",\"args\":{\"id\":");
    jbuf_append_quoted(&jb, id);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_SCROBBLER_REMOVE, 0, 0, 0, id, NULL);
    if (ok) {
        c->st.scrobbler_removal_pending = true;
        c->st.state_version++;
    }
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_scrobbler_test(mzt_ipc *c, const char *id) {
    if (c == NULL || id == NULL || id[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.scrobbler_count; ++i) {
            if (strcmp(c->st.scrobblers[i].id, id) == 0) {
                if (c->st.scrobblers[i].token_set || c->st.scrobblers[i].authenticated) {
                    c->st.scrobblers[i].authenticated = true;
                    c->st.scrobblers[i].last_error[0] = '\0';
                    snprintf(c->st.scrobblers[i].status_text, sizeof(c->st.scrobblers[i].status_text),
                             "Verified (%s)", c->st.scrobblers[i].username[0] ? c->st.scrobblers[i].username : "ok");
                    copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), "Connection test passed.");
                    c->st.scrobbler_notice_is_error = false;
                } else {
                    copy_str(c->st.scrobblers[i].last_error, sizeof(c->st.scrobblers[i].last_error), "Missing credentials");
                    copy_str(c->st.scrobblers[i].status_text, sizeof(c->st.scrobblers[i].status_text), "Missing credentials");
                    copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), "Connection test failed: missing credentials.");
                    c->st.scrobbler_notice_is_error = true;
                }
                break;
            }
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"scrobbler-test\",\"args\":{\"id\":");
    jbuf_append_quoted(&jb, id);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_SCROBBLER_TEST, 0, 0, 0, id, NULL);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_scrobbler_lastfm_auth_begin(mzt_ipc *c, const char *backend) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.scrobbler_pending_auth_url, sizeof(c->st.scrobbler_pending_auth_url),
                 "https://www.last.fm/api/auth/?api_key=demo");
        copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), "Last.fm authorization ready.");
        c->st.scrobbler_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    char line[160];
    snprintf(line, sizeof(line), "{\"command\":\"scrobbler-lastfm-auth-begin\",\"args\":{\"backend\":\"%s\"}}", backend);
    return send_json_line_full(c, line, REQ_SCROBBLER_LASTFM_AUTH, 0, 0, 0, NULL, NULL);
}

void mzt_ipc_scrobbler_take_auth_url(mzt_ipc *c, char *out_url, size_t out_cap) {
    if (out_url != NULL && out_cap > 0U) out_url[0] = '\0';
    if (c == NULL) return;
    if (out_url != NULL && out_cap > 0U && c->st.scrobbler_pending_auth_url[0] != '\0') {
        copy_str(out_url, out_cap, c->st.scrobbler_pending_auth_url);
    }
    c->st.scrobbler_pending_auth_url[0] = '\0';
}

bool mzt_ipc_scrobbler_backfill_start(mzt_ipc *c, const char *service) {
    if (c == NULL || service == NULL || service[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.scrobbler_backfill.running = true;
        copy_str(c->st.scrobbler_backfill.service, sizeof(c->st.scrobbler_backfill.service), service);
        c->st.scrobbler_backfill.progress = 0.25;
        c->st.scrobbler_backfill.imported = 250;
        c->st.scrobbler_backfill.total = 1000;
        snprintf(c->st.scrobbler_backfill.message, sizeof(c->st.scrobbler_backfill.message),
                 "Importing %s history (250 / 1000)", service);
        c->st.backfill_running = true;
        c->st.backfill_progress = 0.25;
        copy_str(c->st.backfill_text, sizeof(c->st.backfill_text), c->st.scrobbler_backfill.message);
        copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), c->st.scrobbler_backfill.message);
        c->st.scrobbler_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"scrobbler-backfill-start\",\"args\":{\"service\":");
    jbuf_append_quoted(&jb, service);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_SCROBBLER_BACKFILL, 0, 0, 0, NULL,
                                                "Backfill started.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_scrobbler_backfill_cancel(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.scrobbler_backfill.running = false;
        c->st.scrobbler_backfill.can_resume_lb = true;
        copy_str(c->st.scrobbler_backfill.message, sizeof(c->st.scrobbler_backfill.message), "Backfill cancelled.");
        c->st.backfill_running = false;
        c->st.backfill_text[0] = '\0';
        copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), "Backfill cancelled.");
        c->st.scrobbler_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line_full(c, "{\"command\":\"scrobbler-backfill-cancel\",\"args\":{}}",
                               REQ_SCROBBLER_BACKFILL, 0, 0, 0, NULL, "Backfill cancelled.");
}

bool mzt_ipc_scrobbler_backfill_reset(mzt_ipc *c, const char *service) {
    if (c == NULL || service == NULL || service[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.scrobbler_backfill.running = false;
        c->st.scrobbler_backfill.imported = 0;
        c->st.scrobbler_backfill.progress = 0.0;
        c->st.scrobbler_backfill.can_resume_lb = false;
        copy_str(c->st.scrobbler_backfill.message, sizeof(c->st.scrobbler_backfill.message), "Backfill checkpoint reset.");
        c->st.backfill_running = false;
        c->st.backfill_text[0] = '\0';
        copy_str(c->st.scrobbler_notice, sizeof(c->st.scrobbler_notice), "Backfill reset.");
        c->st.scrobbler_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"scrobbler-backfill-reset\",\"args\":{\"service\":");
    jbuf_append_quoted(&jb, service);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_SCROBBLER_BACKFILL, 0, 0, 0, NULL,
                                                "Backfill reset.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_library_roots_list(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!c->st.lib_roots_loaded) {
            if (c->st.lib_root_cap < 2U) {
                mzt_library_root *nr = (mzt_library_root *)realloc(c->st.lib_roots, 4U * sizeof(*nr));
                if (nr != NULL) {
                    c->st.lib_roots = nr;
                    c->st.lib_root_cap = 4U;
                }
            }
            if (c->st.lib_roots != NULL && c->st.lib_root_cap >= 1U) {
                memset(&c->st.lib_roots[0], 0, sizeof(c->st.lib_roots[0]));
                c->st.lib_roots[0].id = 1;
                copy_str(c->st.lib_roots[0].name, sizeof(c->st.lib_roots[0].name), "Music");
                copy_str(c->st.lib_roots[0].path, sizeof(c->st.lib_roots[0].path), "/music");
                c->st.lib_roots[0].scan_enabled = true;
                c->st.lib_roots[0].library_enabled = true;
                c->st.lib_root_count = 1U;
            }
            c->st.lib_roots_loaded = true;
            c->st.state_version++;
        }
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"library-roots-list\",\"args\":{}}", REQ_LIB_ROOTS_LIST, 0, 0);
}

bool mzt_ipc_library_roots_add(mzt_ipc *c, const char *path) {
    if (c == NULL || path == NULL || path[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->st.lib_root_count >= c->st.lib_root_cap) {
            size_t ncap = c->st.lib_root_cap == 0U ? 8U : c->st.lib_root_cap * 2U;
            mzt_library_root *nr = (mzt_library_root *)realloc(c->st.lib_roots, ncap * sizeof(*nr));
            if (nr == NULL) return false;
            c->st.lib_roots = nr;
            c->st.lib_root_cap = ncap;
        }
        mzt_library_root *r = &c->st.lib_roots[c->st.lib_root_count++];
        memset(r, 0, sizeof(*r));
        r->id = (int64_t)c->st.lib_root_count;
        copy_str(r->path, sizeof(r->path), path);
        r->scan_enabled = true;
        r->library_enabled = true;
        c->st.lib_roots_loaded = true;
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Added source directory.");
        c->st.dialog_notice_is_error = false;
        c->st.dialog_notice_rev++;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"library-roots-add\",\"args\":{\"path\":");
    jbuf_append_quoted(&jb, path);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_LIB_ROOTS_MUTATE, 0, 0, 0, NULL,
                                                "Added source directory.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_library_roots_update(mzt_ipc *c, int64_t id, const char *path,
                                  int scan_enabled, int library_enabled) {
    if (c == NULL || (id <= 0 && (path == NULL || path[0] == '\0'))) return false;
    if (scan_enabled < 0 && library_enabled < 0) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        bool found = false;
        for (size_t i = 0U; i < c->st.lib_root_count; ++i) {
            if ((id > 0 && c->st.lib_roots[i].id == id) ||
                (id <= 0 && path != NULL && path[0] != '\0' && strcmp(c->st.lib_roots[i].path, path) == 0)) {
                if (scan_enabled >= 0) c->st.lib_roots[i].scan_enabled = (scan_enabled != 0);
                if (library_enabled >= 0) c->st.lib_roots[i].library_enabled = (library_enabled != 0);
                found = true;
                break;
            }
        }
        if (!found) {
            copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Source directory not found.");
            c->st.dialog_notice_is_error = true;
            c->st.dialog_notice_rev++;
            c->st.state_version++;
            return false;
        }
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Source directory settings updated.");
        c->st.dialog_notice_is_error = false;
        c->st.dialog_notice_rev++;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"library-roots-add\",\"args\":{");
    bool need_comma = false;
    if (id > 0) {
        jbuf_append_raw(&jb, "\"id\":");
        jbuf_append_i64(&jb, id);
        need_comma = true;
    } else if (path != NULL && path[0] != '\0') {
        jbuf_append_raw(&jb, "\"path\":");
        jbuf_append_quoted(&jb, path);
        need_comma = true;
    }
    if (scan_enabled >= 0) {
        if (need_comma) jbuf_append_raw(&jb, ",");
        jbuf_append_raw(&jb, "\"scan_enabled\":");
        jbuf_append_raw(&jb, scan_enabled ? "true" : "false");
        need_comma = true;
    }
    if (library_enabled >= 0) {
        if (need_comma) jbuf_append_raw(&jb, ",");
        jbuf_append_raw(&jb, "\"library_enabled\":");
        jbuf_append_raw(&jb, library_enabled ? "true" : "false");
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_LIB_ROOTS_MUTATE, 0, 0, 0, NULL,
                                                "Source directory settings updated.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_library_roots_remove(mzt_ipc *c, int64_t id, const char *path) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.lib_root_count; ++i) {
            if ((id > 0 && c->st.lib_roots[i].id == id) ||
                (path != NULL && path[0] != '\0' && strcmp(c->st.lib_roots[i].path, path) == 0)) {
                if (i + 1U < c->st.lib_root_count) {
                    memmove(&c->st.lib_roots[i], &c->st.lib_roots[i + 1U],
                            (c->st.lib_root_count - i - 1U) * sizeof(c->st.lib_roots[0]));
                }
                c->st.lib_root_count--;
                break;
            }
        }
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Removed source directory.");
        c->st.dialog_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"library-roots-remove\",\"args\":{\"id\":");
    jbuf_append_i64(&jb, id);
    if (path != NULL && path[0] != '\0') {
        jbuf_append_raw(&jb, ",\"path\":");
        jbuf_append_quoted(&jb, path);
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_LIB_ROOTS_MUTATE, 0, 0, 0, NULL,
                                                "Removed source directory.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_library_scan_set_excluded_dirs(mzt_ipc *c, const char (*dirs)[MZT_EXCLUDED_DIR_CAP], size_t count) {
    if (c == NULL) return false;
    if (count > 256U) count = 256U;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!set_scan_excluded_dirs_fixed(&c->st, dirs, count, true)) return false;
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Updated excluded directories.");
        c->st.dialog_notice_is_error = false;
        c->st.dialog_notice_rev++;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"excluded_directories\":[");
    size_t emitted = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if (dirs == NULL || dirs[i][0] == '\0') continue;
        if (emitted++ > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_quoted(&jb, dirs[i]);
    }
    jbuf_append_raw(&jb, "]}");
    bool ok = !jb.failed && mzt_ipc_workflow_request(c, MZT_WORKFLOW_SCAN_CONFIG, "library-scan-config", jb.data);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_library_scan_reset_excluded_dirs(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        set_default_scan_excluded_dirs(&c->st, true);
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Restored default excluded directories.");
        c->st.dialog_notice_is_error = false;
        c->st.dialog_notice_rev++;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return mzt_ipc_workflow_request(c, MZT_WORKFLOW_SCAN_CONFIG, "library-scan-config",
                                    "{\"reset_excluded_directories\":true}");
}

bool mzt_ipc_audio_profile_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.audio_profile.loaded = true;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"audio-profile-status\",\"args\":{}}", REQ_AUDIO_PROFILE_STATUS, 0, 0);
}

bool mzt_ipc_audio_profile_set(mzt_ipc *c, const char *device_id, bool exclusive_mode,
                               bool gapless, const char *replaygain_mode, double preamp_db,
                               int buffer_ms, int crossfade_ms, int resample_rate) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    copy_str(c->st.audio_profile.device_id, sizeof(c->st.audio_profile.device_id), device_id != NULL ? device_id : "");
    c->st.audio_profile.exclusive_mode = exclusive_mode;
    c->st.audio_profile.gapless = gapless;
    copy_str(c->st.audio_profile.replaygain_mode, sizeof(c->st.audio_profile.replaygain_mode),
             (replaygain_mode != NULL && replaygain_mode[0] != '\0') ? replaygain_mode : "off");
    c->st.audio_profile.preamp_db = preamp_db;
    c->st.audio_profile.buffer_ms = buffer_ms;
    c->st.audio_profile.crossfade_ms = crossfade_ms;
    c->st.audio_profile.resample_rate = resample_rate;
    for (size_t i = 0U; i < c->st.audio_profile.device_count; ++i) {
        c->st.audio_profile.devices[i].active =
            (device_id != NULL && strcmp(c->st.audio_profile.devices[i].id, device_id) == 0);
    }
    c->st.state_version++;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Playback profile applied.");
        c->st.dialog_notice_is_error = false;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"audio-profile-set\",\"args\":{\"device\":");
    jbuf_append_quoted(&jb, device_id != NULL ? device_id : "");
    jbuf_append_raw(&jb, ",\"active_device\":");
    jbuf_append_quoted(&jb, device_id != NULL ? device_id : "");
    jbuf_append_raw(&jb, ",\"exclusive\":");
    jbuf_append_raw(&jb, exclusive_mode ? "true" : "false");
    jbuf_append_raw(&jb, ",\"gapless\":");
    jbuf_append_raw(&jb, gapless ? "true" : "false");
    jbuf_append_raw(&jb, ",\"replaygain_mode\":");
    jbuf_append_quoted(&jb, (replaygain_mode != NULL && replaygain_mode[0] != '\0') ? replaygain_mode : "off");
    jbuf_append_raw(&jb, ",\"replaygain_preamp_db\":");
    jbuf_append_f64(&jb, preamp_db);
    jbuf_append_raw(&jb, ",\"buffer_ms\":");
    jbuf_append_i64(&jb, (int64_t)buffer_ms);
    jbuf_append_raw(&jb, ",\"crossfade_ms\":");
    jbuf_append_i64(&jb, (int64_t)crossfade_ms);
    jbuf_append_raw(&jb, ",\"resample_rate\":");
    jbuf_append_i64(&jb, (int64_t)resample_rate);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_AUDIO_PROFILE_SET, 0, 0, 0, NULL,
                                                "Playback profile applied.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_audio_profile_set_full(mzt_ipc *c, bool bit_perfect,
                                    const char *shared_sink, const char *shared_endpoint,
                                    bool shared_endpoint_fallback, bool shared_software_volume,
                                    bool shared_allow_resample, bool shared_release_sink_on_pause,
                                    const char *direct_device,
                                    bool auto_release_exclusive, int auto_release_timeout_sec,
                                    int read_ahead_mb) {
    if (!c || (c->st.conn != MZT_CONN_CONNECTED && c->st.conn != MZT_CONN_DEMO)) return false;
    mzt_audio_profile candidate = c->st.audio_profile;
    mzt_audio_profile *p = &candidate;
    p->exclusive_mode = bit_perfect;
    copy_str(p->shared_sink, sizeof(p->shared_sink),
             (shared_sink != NULL && shared_sink[0] != '\0') ? shared_sink : "auto");
    copy_str(p->shared_endpoint, sizeof(p->shared_endpoint),
             (shared_endpoint != NULL && strcmp(shared_endpoint, "default") != 0) ? shared_endpoint : "");
    p->shared_endpoint_fallback = shared_endpoint_fallback;
    p->shared_software_volume = shared_software_volume;
    p->shared_allow_resample = shared_allow_resample;
    p->shared_release_sink_on_pause = shared_release_sink_on_pause;
    if (direct_device != NULL && direct_device[0] != '\0') {
        copy_str(p->direct_device_id, sizeof(p->direct_device_id), direct_device);
        copy_str(p->direct_device, sizeof(p->direct_device), direct_device);
    }
    p->auto_release_exclusive = auto_release_exclusive;
    p->auto_release_timeout_sec = auto_release_timeout_sec < 1 ? 1 : (auto_release_timeout_sec > 600 ? 600 : auto_release_timeout_sec);
    p->read_ahead_mb = read_ahead_mb < 0 ? 0 : (read_ahead_mb > 1024 ? 1024 : read_ahead_mb);
    const char *active_dev = bit_perfect
        ? (direct_device != NULL ? direct_device : "")
        : (p->shared_endpoint[0] != '\0' ? p->shared_endpoint : "default");
    copy_str(p->device_id, sizeof(p->device_id), active_dev);
    if (bit_perfect) {
        copy_str(p->output_status_text, sizeof(p->output_status_text), "Playing directly to an ALSA device.");
    } else {
        snprintf(p->output_status_text, sizeof(p->output_status_text),
                 "Using %.31s. Now playing to %.127s.",
                 p->shared_sink[0] ? p->shared_sink : "auto",
                 p->shared_endpoint[0] ? p->shared_endpoint : "System managed");
    }
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.audio_profile = candidate;
        for (size_t i = 0; i < p->device_count; ++i)
            p->devices[i].active = active_dev[0] && !strcmp(p->devices[i].id, active_dev);
        c->st.state_version++;
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Playback profile applied.");
        c->st.dialog_notice_is_error = false;
        return true;
    }

    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"audio-profile-set\",\"args\":{\"mode\":");
    jbuf_append_quoted(&jb, bit_perfect ? "bit-perfect" : "shared");
    jbuf_append_raw(&jb, ",\"exclusive\":");
    jbuf_append_raw(&jb, bit_perfect ? "true" : "false");
    jbuf_append_raw(&jb, ",\"shared_sink\":");
    jbuf_append_quoted(&jb, p->shared_sink);
    jbuf_append_raw(&jb, ",\"shared_endpoint\":");
    jbuf_append_quoted(&jb, p->shared_endpoint[0] ? p->shared_endpoint : "default");
    jbuf_append_raw(&jb, ",\"shared_endpoint_fallback\":");
    jbuf_append_raw(&jb, shared_endpoint_fallback ? "true" : "false");
    jbuf_append_raw(&jb, ",\"shared_software_volume\":");
    jbuf_append_raw(&jb, shared_software_volume ? "true" : "false");
    jbuf_append_raw(&jb, ",\"shared_allow_resample\":");
    jbuf_append_raw(&jb, shared_allow_resample ? "true" : "false");
    jbuf_append_raw(&jb, ",\"shared_release_sink_on_pause\":");
    jbuf_append_raw(&jb, shared_release_sink_on_pause ? "true" : "false");
    jbuf_append_raw(&jb, ",\"direct_device\":");
    jbuf_append_quoted(&jb, direct_device != NULL ? direct_device : "");
    jbuf_append_raw(&jb, ",\"device\":");
    jbuf_append_quoted(&jb, active_dev);
    jbuf_append_raw(&jb, ",\"auto_release_exclusive\":");
    jbuf_append_raw(&jb, auto_release_exclusive ? "true" : "false");
    jbuf_append_raw(&jb, ",\"auto_release_timeout_sec\":");
    jbuf_append_i64(&jb, (int64_t)p->auto_release_timeout_sec);
    jbuf_append_raw(&jb, ",\"read_ahead_mb\":");
    jbuf_append_i64(&jb, (int64_t)p->read_ahead_mb);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_AUDIO_PROFILE_SET, 0, 0, 0, NULL,
                                                "Playback profile applied.");
    jbuf_free(&jb);
    if (ok) {
        c->last_audio_request = c->next_request_id - 1U;
        c->st.audio_profile = candidate;
        c->st.state_version++;
    }
    return ok;
}

bool mzt_ipc_audio_device_takeover(mzt_ipc *c, const char *device_id) {
    if (c == NULL || device_id == NULL || device_id[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.audio_profile.device_count; ++i) {
            if (strcmp(c->st.audio_profile.devices[i].id, device_id) == 0 ||
                strcmp(c->st.audio_profile.devices[i].hw_path, device_id) == 0) {
                c->st.audio_profile.devices[i].held_by_pipewire = false;
                break;
            }
        }
        c->st.audio_profile.can_release_output_device = true;
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Device ready for direct playback.");
        c->st.dialog_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"audio-device-takeover\",\"args\":{\"device\":");
    jbuf_append_quoted(&jb, device_id);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_AUDIO_DEVICE_MUTATE, 0, 0, 0, NULL,
                                                "Device taken over for direct playback.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_audio_device_release(mzt_ipc *c, const char *device_id) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.audio_profile.device_count; ++i) {
            if (device_id == NULL || device_id[0] == '\0' ||
                strcmp(c->st.audio_profile.devices[i].id, device_id) == 0 ||
                strcmp(c->st.audio_profile.devices[i].hw_path, device_id) == 0) {
                if (c->st.audio_profile.devices[i].is_direct) {
                    c->st.audio_profile.devices[i].held_by_pipewire = true;
                }
            }
        }
        if (device_id == NULL || device_id[0] == '\0') {
            c->st.audio_profile.exclusive_mode = false;
            c->st.audio_profile.can_release_output_device = false;
        }
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Device released back to PipeWire.");
        c->st.dialog_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"audio-device-release\",\"args\":{");
    if (device_id != NULL && device_id[0] != '\0') {
        jbuf_append_raw(&jb, "\"device\":");
        jbuf_append_quoted(&jb, device_id);
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_AUDIO_DEVICE_MUTATE, 0, 0, 0, NULL,
                                                "Device released back to PipeWire.");
    jbuf_free(&jb);
    return ok;
}

void mzt_ipc_clear_ext_manager_notice(mzt_ipc *c) {
    if (c == NULL) return;
    c->st.ext_manager_notice[0] = '\0';
    c->st.ext_manager_notice_is_error = false;
}

bool mzt_ipc_stop_after_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.stop_after_loaded = true;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"stop-after-status\",\"args\":{}}", REQ_STOP_AFTER_STATUS, 0, 0);
}

bool mzt_ipc_stop_after_set_mode(mzt_ipc *c, const char *mode, int count) {
    if (c == NULL || mode == NULL || mode[0] == '\0') return false;
    const char *wire_mode = mode;
    if (strcasecmp(mode, "current_track") == 0) wire_mode = "current";
    else if (strcasecmp(mode, "after_n") == 0) wire_mode = "count";
    else if (strcasecmp(mode, "current_album") == 0) wire_mode = "album";
    else if (strcasecmp(mode, "end_of_queue") == 0) wire_mode = "end";
    const bool minutes = strcasecmp(wire_mode, "minutes") == 0;
    const bool songs = strcasecmp(wire_mode, "count") == 0;
    const bool off = strcasecmp(wire_mode, "off") == 0 || strcasecmp(wire_mode, "none") == 0;
    if ((minutes && (count < 1 || count > MZT_STOP_MAX_MINUTES)) ||
        (songs && (count < 1 || count > MZT_STOP_MAX_SONGS)) ||
        (off && !c->st.stop_after_active)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.stop_after_kind, sizeof(c->st.stop_after_kind),
                 off ? "none" : minutes ? "minutes" : "completions");
        copy_str(c->st.stop_after_mode, sizeof(c->st.stop_after_mode), wire_mode);
        c->st.stop_after_active = !off;
        if (minutes) {
            c->st.stop_after_minutes = count;
            c->st.stop_after_remaining_ms = (int64_t)count * 60000LL;
            c->st.stop_after_tracks = 0;
            c->st.stop_after_remaining_tracks = 0;
            c->st.stop_after_deadline_ms = ipc_now_ms() + (double)c->st.stop_after_remaining_ms;
        } else {
            c->st.stop_after_deadline_ms = 0.0;
            c->st.stop_after_minutes = 0;
            c->st.stop_after_tracks = (strcasecmp(wire_mode, "count") == 0) ? count
                                    : (strcasecmp(wire_mode, "current") == 0 ? 1 : 0);
            c->st.stop_after_remaining_tracks = c->st.stop_after_tracks;
            c->st.stop_after_remaining_ms = 0;
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"stop-after-set\",\"args\":{\"mode\":");
    jbuf_append_quoted(&jb, wire_mode);
    if (strcasecmp(wire_mode, "minutes") == 0) {
        jbuf_append_raw(&jb, ",\"minutes\":");
        jbuf_append_i64(&jb, (int64_t)count);
    } else if (strcasecmp(wire_mode, "count") == 0) {
        jbuf_append_raw(&jb, ",\"count\":");
        jbuf_append_i64(&jb, (int64_t)count);
    } else if (strcasecmp(wire_mode, "current") == 0) {
        jbuf_append_raw(&jb, ",\"count\":1");
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_STOP_AFTER_STATUS, 0, 0, 0, NULL, NULL);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_artwork_cache_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.artwork_cache.loaded = true;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"artwork-cache-status\",\"args\":{}}", REQ_ARTWORK_CACHE_STATUS, 0, 0);
}

bool mzt_ipc_artwork_cache_set_budget(mzt_ipc *c, int64_t budget_bytes) {
    if (c == NULL) return false;
    const int64_t min_fixed = 64LL * 1024LL * 1024LL;
    if (budget_bytes < 0) budget_bytes = 0;
    if (budget_bytes > 0 && budget_bytes < min_fixed) budget_bytes = min_fixed;
    if (c->st.conn == MZT_CONN_CONNECTED) {
        if (budget_bytes == INT64_MAX) return false;
        char line[192];
        snprintf(line, sizeof(line),
                 "{\"command\":\"artwork-cache-set-budget\",\"args\":{\"budget_bytes\":%lld}}",
                 (long long)budget_bytes);
        return send_json_line_full(c, line, REQ_ARTWORK_CACHE_MUTATE, 0, 0, budget_bytes + 1, NULL, "Artwork cache budget saved.");
    }
    if (c->st.conn != MZT_CONN_DEMO) return false;
    c->st.artwork_cache.user_budget_bytes = budget_bytes;
    if (budget_bytes > 0) {
        c->st.artwork_cache.budget_bytes = budget_bytes;
    } else if (c->st.artwork_cache.recommended_budget_bytes > 0) {
        c->st.artwork_cache.budget_bytes = c->st.artwork_cache.recommended_budget_bytes;
    }
    c->st.state_version++;
    copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Artwork cache budget saved.");
    c->st.dialog_notice_is_error = false;
    return true;
}

bool mzt_ipc_artwork_cache_clear(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.artwork_cache.disk_bytes = 0;
        c->st.artwork_cache.payload_bytes = 0;
        c->st.artwork_cache.entry_count = 0;
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Artwork cache cleared.");
        c->st.dialog_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line_full(c, "{\"command\":\"artwork-cache-clear\",\"args\":{}}",
                               REQ_ARTWORK_CACHE_MUTATE, 0, 0, 0, NULL, "Artwork cache cleared.");
}

bool mzt_ipc_radio_profiles_list(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.radio_cfg.loaded = true;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"radio-profiles-list\",\"args\":{}}", REQ_RADIO_PROFILES_LIST, 0, 0);
}

bool mzt_ipc_radio_profile_select(mzt_ipc *c, const char *name_or_id) {
    if (c == NULL || name_or_id == NULL || name_or_id[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.radio_cfg.profile_count; ++i) {
            bool match = (strcmp(c->st.radio_cfg.profiles[i].name, name_or_id) == 0 ||
                          strcmp(c->st.radio_cfg.profiles[i].id, name_or_id) == 0);
            c->st.radio_cfg.profiles[i].active = match;
            if (match) {
                copy_str(c->st.radio_cfg.active_profile, sizeof(c->st.radio_cfg.active_profile),
                         c->st.radio_cfg.profiles[i].name);
                c->st.radio_cfg.exploration = c->st.radio_cfg.profiles[i].exploration;
                c->st.radio_cfg.batch_size = c->st.radio_cfg.profiles[i].batch_size;
                c->st.radio_cfg.refill_threshold = c->st.radio_cfg.profiles[i].refill_threshold;
                copy_str(c->st.radio_cfg.anchor_mode, sizeof(c->st.radio_cfg.anchor_mode),
                         c->st.radio_cfg.profiles[i].anchor_mode);
                c->st.radio_cfg.adventurous = c->st.radio_cfg.profiles[i].adventurous;
            }
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"radio-profile-select\",\"args\":{\"name\":");
    jbuf_append_quoted(&jb, name_or_id);
    jbuf_append_raw(&jb, ",\"id\":");
    jbuf_append_quoted(&jb, name_or_id);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_RADIO_CONFIG_SET, 0, 0, 0, NULL,
                                                "Radio profile selected.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_radio_config_set(mzt_ipc *c, int exploration, int batch_size, int refill_threshold,
                              const char *anchor_mode, bool adventurous) {
    if (c == NULL) return false;
    if (refuse_offline(c)) return false;
    if (exploration < 0) exploration = 0;
    if (exploration > 100) exploration = 100;
    if (batch_size < 1) batch_size = 1;
    if (refill_threshold < 1) refill_threshold = 1;
    c->st.radio_cfg.exploration = exploration;
    c->st.radio_cfg.batch_size = batch_size;
    c->st.radio_cfg.refill_threshold = refill_threshold;
    copy_str(c->st.radio_cfg.anchor_mode, sizeof(c->st.radio_cfg.anchor_mode),
             (anchor_mode != NULL && anchor_mode[0] != '\0') ? anchor_mode : "seed");
    c->st.radio_cfg.adventurous = adventurous;
    c->st.state_version++;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Radio settings saved.");
        c->st.dialog_notice_is_error = false;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"radio-config-set\",\"args\":{\"exploration\":");
    jbuf_append_i64(&jb, (int64_t)exploration);
    jbuf_append_raw(&jb, ",\"batch_size\":");
    jbuf_append_i64(&jb, (int64_t)batch_size);
    jbuf_append_raw(&jb, ",\"refill_threshold\":");
    jbuf_append_i64(&jb, (int64_t)refill_threshold);
    jbuf_append_raw(&jb, ",\"anchor_mode\":");
    jbuf_append_quoted(&jb, c->st.radio_cfg.anchor_mode);
    jbuf_append_raw(&jb, ",\"adventurous\":");
    jbuf_append_raw(&jb, adventurous ? "true" : "false");
    jbuf_append_raw(&jb, ",\"persist\":true}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_RADIO_CONFIG_SET, 0, 0, 0, NULL,
                                                "Radio settings saved.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_radio_refresh(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn != MZT_CONN_CONNECTED) return true;
    return send_simple_action(c, "radio-refresh", "{}", REQ_ACTION);
}

bool mzt_ipc_taste_profile_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_taste_profile *tp = &c->st.taste_profile;
        if (!tp->loaded) {
            tp->loaded = true;
            tp->total_listens = 1248;
            if (tp->top_artist_cap < 3U) {
                mzt_taste_item *na = (mzt_taste_item *)realloc(tp->top_artists, 4U * sizeof(*na));
                if (na != NULL) { tp->top_artists = na; tp->top_artist_cap = 4U; }
            }
            if (tp->top_artists != NULL && tp->top_artist_cap >= 2U) {
                memset(tp->top_artists, 0, 2U * sizeof(tp->top_artists[0]));
                tp->top_artist_count = 2U;
                copy_str(tp->top_artists[0].name, sizeof(tp->top_artists[0].name), "Miles Davis");
                tp->top_artists[0].play_count = 184; tp->top_artists[0].affinity = 0.94;
                copy_str(tp->top_artists[1].name, sizeof(tp->top_artists[1].name), "John Coltrane");
                tp->top_artists[1].play_count = 142; tp->top_artists[1].affinity = 0.86;
            }
            if (tp->top_genre_cap < 2U) {
                mzt_taste_item *ng = (mzt_taste_item *)realloc(tp->top_genres, 4U * sizeof(*ng));
                if (ng != NULL) { tp->top_genres = ng; tp->top_genre_cap = 4U; }
            }
            if (tp->top_genres != NULL && tp->top_genre_cap >= 2U) {
                memset(tp->top_genres, 0, 2U * sizeof(tp->top_genres[0]));
                tp->top_genre_count = 2U;
                copy_str(tp->top_genres[0].name, sizeof(tp->top_genres[0].name), "Jazz");
                tp->top_genres[0].play_count = 640; tp->top_genres[0].affinity = 0.96;
                copy_str(tp->top_genres[1].name, sizeof(tp->top_genres[1].name), "Hard Bop");
                tp->top_genres[1].play_count = 290; tp->top_genres[1].affinity = 0.72;
            }
            if (tp->top_track_cap < 2U) {
                mzt_taste_item *nt = (mzt_taste_item *)realloc(tp->top_tracks, 4U * sizeof(*nt));
                if (nt != NULL) { tp->top_tracks = nt; tp->top_track_cap = 4U; }
            }
            if (tp->top_tracks != NULL && tp->top_track_cap >= 2U) {
                memset(tp->top_tracks, 0, 2U * sizeof(tp->top_tracks[0]));
                tp->top_track_count = 2U;
                copy_str(tp->top_tracks[0].name, sizeof(tp->top_tracks[0].name), "So What");
                copy_str(tp->top_tracks[0].subtitle, sizeof(tp->top_tracks[0].subtitle), "Miles Davis");
                tp->top_tracks[0].play_count = 54; tp->top_tracks[0].affinity = 0.91;
                copy_str(tp->top_tracks[1].name, sizeof(tp->top_tracks[1].name), "Naima");
                copy_str(tp->top_tracks[1].subtitle, sizeof(tp->top_tracks[1].subtitle), "John Coltrane");
                tp->top_tracks[1].play_count = 47; tp->top_tracks[1].affinity = 0.84;
            }
            c->st.state_version++;
        }
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"taste-profile-status\",\"args\":{}}", REQ_TASTE_PROFILE_STATUS, 0, 0);
}

bool mzt_ipc_taste_profile_exclude(mzt_ipc *c, const char *action, const char *kind, const char *value) {
    if (c == NULL || action == NULL || value == NULL || value[0] == '\0') return false;
    const char *k = (kind != NULL && kind[0] != '\0') ? kind : "artist";
    if (c->st.conn == MZT_CONN_DEMO) {
        mzt_taste_profile *tp = &c->st.taste_profile;
        if (strcmp(action, "remove") == 0) {
            for (size_t i = 0U; i < tp->exclusion_count; ++i) {
                if (strcmp(tp->exclusions[i].value, value) == 0) {
                    if (i + 1U < tp->exclusion_count) {
                        memmove(&tp->exclusions[i], &tp->exclusions[i + 1U],
                                (tp->exclusion_count - i - 1U) * sizeof(tp->exclusions[0]));
                    }
                    tp->exclusion_count--;
                    break;
                }
            }
        } else {
            if (tp->exclusion_count >= tp->exclusion_cap) {
                size_t ncap = tp->exclusion_cap == 0U ? 8U : tp->exclusion_cap * 2U;
                mzt_taste_exclusion *ne = (mzt_taste_exclusion *)realloc(tp->exclusions, ncap * sizeof(*ne));
                if (ne == NULL) return false;
                tp->exclusions = ne;
                tp->exclusion_cap = ncap;
            }
            mzt_taste_exclusion *e = &tp->exclusions[tp->exclusion_count++];
            memset(e, 0, sizeof(*e));
            copy_str(e->kind, sizeof(e->kind), k);
            copy_str(e->value, sizeof(e->value), value);
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"taste-profile-exclude\",\"args\":{\"action\":");
    jbuf_append_quoted(&jb, action);
    jbuf_append_raw(&jb, ",\"remove\":");
    jbuf_append_raw(&jb, (strcmp(action, "remove") == 0) ? "true" : "false");
    jbuf_append_raw(&jb, ",\"kind\":");
    jbuf_append_quoted(&jb, k);
    jbuf_append_raw(&jb, ",\"value\":");
    jbuf_append_quoted(&jb, value);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_TASTE_PROFILE_MUTATE, 0, 0);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_ranking_config_get(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!c->st.ranking_loaded) {
            mzt_rank_rule rules[] = {
                {.kind = "relevance", .field = "albumArtist", .descending = true, .enabled = true},
                {.kind = "audioQuality", .field = "albumArtist", .descending = true, .enabled = true},
                {.kind = "libraryOrder", .field = "albumArtist", .enabled = true},
            };
            mzt_search_ranking cfg = {.rules = rules, .rule_count = sizeof(rules) / sizeof(rules[0])};
            if (!mzt_search_ranking_copy(&c->st.ranking, &cfg)) return false;
            c->st.ranking_loaded = true;
            c->st.ranking_rev++;
            c->st.state_version++;
        }
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"ranking-config-get\",\"args\":{}}", REQ_RANKING_CONFIG_GET, 0, 0);
}

bool mzt_ipc_ranking_config_set(mzt_ipc *c, const mzt_search_ranking *cfg) {
    if (c == NULL || cfg == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!mzt_search_ranking_copy(&c->st.ranking, cfg)) return false;
        c->st.ranking_rev++;
        c->st.state_version++;
        return true;
    }
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"ranking-config-set\",\"args\":{\"rules\":[");
    for (size_t i = 0; i < cfg->rule_count; ++i) {
        const mzt_rank_rule *rule = &cfg->rules[i];
        if (i > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_raw(&jb, "{\"kind\":");
        jbuf_append_quoted(&jb, rule->kind);
        jbuf_append_raw(&jb, ",\"field\":");
        jbuf_append_quoted(&jb, rule->field);
        jbuf_append_raw(&jb, ",\"param\":");
        jbuf_append_quoted(&jb, rule->param);
        jbuf_append_raw(&jb, rule->descending ? ",\"dir\":\"desc\"" : ",\"dir\":\"asc\"");
        jbuf_append_raw(&jb, rule->enabled ? ",\"enabled\":true}" : ",\"enabled\":false}");
    }
    jbuf_append_raw(&jb, "],\"excludes\":[");
    for (size_t i = 0; i < cfg->exclude_count; ++i) {
        const mzt_rank_exclude *exclude = &cfg->excludes[i];
        if (i > 0U) jbuf_append_raw(&jb, ",");
        jbuf_append_raw(&jb, "{\"glob\":");
        jbuf_append_quoted(&jb, exclude->glob);
        jbuf_append_raw(&jb, exclude->any_field ? ",\"scope\":\"any\"}" : ",\"scope\":\"path\"}");
    }
    jbuf_append_raw(&jb, "]}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_RANKING_CONFIG_SET, 0, 0);
    jbuf_free(&jb);
    if (ok) c->st.ranking_saving = true;
    return ok;
}

bool mzt_ipc_radio_profile_history(mzt_ipc *c, bool redo) {
    return send_simple_action(c, redo ? "radio-profile-redo" : "radio-profile-undo", "{}", REQ_RADIO_PROFILE_HISTORY);
}

bool mzt_ipc_genre_curation_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!c->st.genres_loaded) {
            if (c->st.genre_cap < 4U) {
                mzt_genre_entry *ng = (mzt_genre_entry *)realloc(c->st.genres, 8U * sizeof(*ng));
                if (ng != NULL) { c->st.genres = ng; c->st.genre_cap = 8U; }
            }
            if (c->st.genres != NULL && c->st.genre_cap >= 3U) {
                memset(c->st.genres, 0, 3U * sizeof(c->st.genres[0]));
                c->st.genre_count = 3U;
                copy_str(c->st.genres[0].name, sizeof(c->st.genres[0].name), "Jazz"); c->st.genres[0].track_count = 420;
                copy_str(c->st.genres[1].name, sizeof(c->st.genres[1].name), "Hard Bop"); c->st.genres[1].track_count = 185;
                copy_str(c->st.genres[2].name, sizeof(c->st.genres[2].name), "Modal Jazz"); c->st.genres[2].track_count = 94;
            }
            c->st.genres_loaded = true;
            c->st.state_version++;
        }
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"genre-curation-status\",\"args\":{}}", REQ_GENRE_CURATION_STATUS, 0, 0);
}

bool mzt_ipc_genre_curation_set(mzt_ipc *c, const char *action, const char *genre,
                                const char *target, bool hidden) {
    if (c == NULL || action == NULL || action[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (strcmp(action, "reset") == 0) {
            for (size_t i = 0U; i < c->st.genre_count; ++i) {
                c->st.genres[i].hidden = false;
                c->st.genres[i].canonical[0] = '\0';
            }
            c->st.genre_alias_count = 0U;
        } else if ((strcmp(action, "hide") == 0 || strcmp(action, "unhide") == 0) && genre != NULL) {
            bool set_hid = (strcmp(action, "hide") == 0) ? true : false;
            for (size_t i = 0U; i < c->st.genre_count; ++i) {
                if (strcmp(c->st.genres[i].name, genre) == 0) c->st.genres[i].hidden = set_hid;
            }
        } else if (strcmp(action, "alias") == 0 && genre != NULL && target != NULL && target[0] != '\0') {
            for (size_t i = 0U; i < c->st.genre_count; ++i) {
                if (strcmp(c->st.genres[i].name, genre) == 0) {
                    copy_str(c->st.genres[i].canonical, sizeof(c->st.genres[i].canonical), target);
                }
            }
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"genre-curation-set\",\"args\":{\"action\":");
    jbuf_append_quoted(&jb, action);
    if (genre != NULL && genre[0] != '\0') {
        jbuf_append_raw(&jb, ",\"genre\":");
        jbuf_append_quoted(&jb, genre);
    }
    if (target != NULL && target[0] != '\0') {
        jbuf_append_raw(&jb, ",\"target\":");
        jbuf_append_quoted(&jb, target);
        jbuf_append_raw(&jb, ",\"alias\":");
        jbuf_append_quoted(&jb, target);
    }
    jbuf_append_raw(&jb, ",\"hidden\":");
    jbuf_append_raw(&jb, hidden ? "true" : "false");
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_GENRE_CURATION_MUTATE, 0, 0);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_analysis_status(mzt_ipc *c) {
    if (c == NULL || c->st.analysis_status_pending) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!c->st.analysis_status.loaded) {
            c->st.analysis_status.loaded = true;
            c->st.analysis_status.available = true;
            copy_str(c->st.analysis_status.provider, sizeof(c->st.analysis_status.provider), "local-audio-analyzer");
            c->st.analysis_status.analyzed = 1420;
            c->st.analysis_status.pending = 80;
            c->st.analysis_status.failed = 0;
            c->st.analysis_status.total = 1500;
            c->st.analysis_status.progress = 1420.0 / 1500.0;
            c->st.state_version++;
        }
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    c->st.analysis_status_pending = send_json_line(c, "{\"command\":\"analysis-status\",\"args\":{}}", REQ_ANALYSIS_STATUS, 0, 0);
    return c->st.analysis_status_pending;
}

bool mzt_ipc_analysis_start(mzt_ipc *c, bool force, int power) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.analysis_status.running = true;
        c->st.analysis_running = true;
        copy_str(c->st.analysis_text, sizeof(c->st.analysis_text),
                 force ? "Re-analyzing library audio..." : "Analyzing pending tracks...");
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    char line[128];
    snprintf(line, sizeof(line), "{\"command\":\"analysis-start\",\"args\":{\"force\":%s,\"power\":%d}}",
             force ? "true" : "false", power);
    return send_json_line_full(c, line, REQ_ANALYSIS_MUTATE, 0, 0, 0, NULL, "Audio analysis started.");
}

bool mzt_ipc_analysis_cancel(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.analysis_status.running = false;
        c->st.analysis_running = false;
        c->st.analysis_text[0] = '\0';
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line_full(c, "{\"command\":\"analysis-cancel\",\"args\":{}}",
                               REQ_ANALYSIS_MUTATE, 0, 0, 0, NULL, "Audio analysis cancelled.");
}

bool mzt_ipc_semantic_search_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.semantic.loaded = true;
        c->st.semantic.available = true;
        copy_str(c->st.semantic.provider, sizeof(c->st.semantic.provider), "local-clap");
        c->st.semantic.indexed_tracks = (int)c->st.queue_count;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"semantic-search-status\",\"args\":{}}", REQ_SEMANTIC_STATUS, 0, 0);
}

bool mzt_ipc_semantic_search_query(mzt_ipc *c, const char *query, int limit) {
    if (c == NULL || query == NULL || query[0] == '\0') return false;
    copy_str(c->st.semantic.query, sizeof(c->st.semantic.query), query);
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.semantic.searching = false;
        c->st.semantic.loaded = true;
        c->st.semantic.result_count = 0U;
        size_t want = c->st.queue_count < 6U ? c->st.queue_count : 6U;
        if (want > c->st.semantic.result_cap) {
            size_t ncap = want < 16U ? 16U : want;
            mzt_semantic_hit *nh = (mzt_semantic_hit *)realloc(c->st.semantic.results, ncap * sizeof(*nh));
            if (nh != NULL) { c->st.semantic.results = nh; c->st.semantic.result_cap = ncap; }
        }
        for (size_t i = 0U; i < want && c->st.semantic.result_count < c->st.semantic.result_cap; ++i) {
            mzt_semantic_hit *sh = &c->st.semantic.results[c->st.semantic.result_count++];
            memset(sh, 0, sizeof(*sh));
            sh->track = c->st.queue_items[i];
            sh->similarity = 0.92 - (double)i * 0.06;
        }
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    c->st.semantic.searching = true;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"semantic-search-query\",\"args\":{\"query\":");
    jbuf_append_quoted(&jb, query);
    jbuf_append_raw(&jb, ",\"limit\":");
    jbuf_append_i64(&jb, (int64_t)(limit < 0 ? 0 : limit));
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_SEMANTIC_QUERY, 0, limit);
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_checkpoints_list(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!c->st.checkpoints_loaded) {
            copy_str(c->st.recovery_folder, sizeof(c->st.recovery_folder), "/var/lib/muzaiten/recovery");
            if (c->st.checkpoint_cap < 2U) {
                mzt_checkpoint_entry *nc = (mzt_checkpoint_entry *)realloc(c->st.checkpoints, 4U * sizeof(*nc));
                if (nc != NULL) { c->st.checkpoints = nc; c->st.checkpoint_cap = 4U; }
            }
            if (c->st.checkpoints != NULL && c->st.checkpoint_cap >= 1U) {
                memset(&c->st.checkpoints[0], 0, sizeof(c->st.checkpoints[0]));
                c->st.checkpoint_count = 1U;
                copy_str(c->st.checkpoints[0].id, sizeof(c->st.checkpoints[0].id), "ckpt-2026-12-09");
                copy_str(c->st.checkpoints[0].timestamp, sizeof(c->st.checkpoints[0].timestamp), "2026-12-09 12:00 UTC");
                c->st.checkpoints[0].track_count = 1500;
                c->st.checkpoints[0].playlist_count = 8;
                c->st.checkpoints[0].size_bytes = 4 * 1024 * 1024;
            }
            c->st.checkpoints_loaded = true;
            c->st.state_version++;
        }
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    copy_str(c->st.checkpoints_asked, sizeof(c->st.checkpoints_asked), c->st.recovery_status.last);
    return send_json_line(c, "{\"command\":\"checkpoints-list\",\"args\":{}}", REQ_CHECKPOINTS_LIST, 0, 0);
}

bool mzt_ipc_checkpoints_behind(const mzt_ipc_state *st) {
    const char *last = st->recovery_status.last;
    if (!st->checkpoints_loaded || last[0] == '\0' || strcmp(last, st->checkpoints_asked) == 0) return false;
    for (size_t i = 0U; i < st->checkpoint_count; ++i) {
        if (strcmp(st->checkpoints[i].generation, last) == 0) return false;
    }
    return true;
}

bool mzt_ipc_recovery_folder_set(mzt_ipc *c, const char *path) {
    if (c == NULL || path == NULL || path[0] == '\0') return false;
    if (refuse_offline(c)) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.recovery_folder, sizeof(c->st.recovery_folder), path);
        c->st.state_version++;
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Recovery folder updated.");
        c->st.dialog_notice_is_error = false;
        return true;
    }
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"recovery-folder-set\",\"args\":{\"path\":");
    jbuf_append_quoted(&jb, path);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_CHECKPOINT_MUTATE, 0, 0, 0, NULL,
                                                "Recovery folder updated.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_checkpoint_restore(mzt_ipc *c, const char *id, const char *path,
                                const char *destination, bool accept_prefix, const char *omitted_through) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Checkpoint restore requested.");
        c->st.dialog_notice_is_error = false;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"checkpoint-restore\",\"args\":{\"id\":");
    jbuf_append_quoted(&jb, id != NULL ? id : "");
    jbuf_append_raw(&jb, ",\"path\":");
    jbuf_append_quoted(&jb, path != NULL ? path : "");
    jbuf_append_raw(&jb, ",\"destination\":");
    jbuf_append_quoted(&jb, destination != NULL ? destination : "");
    if (accept_prefix && destination != NULL && destination[0] != '\0') {
        jbuf_append_raw(&jb, ",\"accept_prefix\":true,\"omitted_through\":");
        jbuf_append_quoted(&jb, omitted_through);
    }
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_CHECKPOINT_MUTATE, 0, 0, 0, NULL,
                                                destination != NULL && destination[0] != '\0'
                                                    ? "Checkpoint restored." : "Checkpoint verified.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_legacy_adoption_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!c->st.legacy_adoption.loaded) {
            c->st.legacy_adoption.loaded = true;
            c->st.legacy_adoption.detected = true;
            copy_str(c->st.legacy_adoption.legacy_path, sizeof(c->st.legacy_adoption.legacy_path),
                     "/var/lib/muzaiten/legacy.sqlite");
            c->st.legacy_adoption.track_count = 1500;
            c->st.legacy_adoption.rating_count = 320;
            c->st.legacy_adoption.playlist_count = 5;
            c->st.state_version++;
        }
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"legacy-adoption-status\",\"args\":{}}", REQ_LEGACY_STATUS, 0, 0);
}

bool mzt_ipc_legacy_adoption_run(mzt_ipc *c, bool adopt_ratings, bool adopt_playlists) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.legacy_adoption.running = false;
        snprintf(c->st.legacy_adoption.message, sizeof(c->st.legacy_adoption.message),
                 "Adopted legacy data (ratings: %s, playlists: %s).",
                 adopt_ratings ? "yes" : "no", adopt_playlists ? "yes" : "no");
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    c->st.legacy_adoption.running = true;
    char line[160];
    snprintf(line, sizeof(line),
             "{\"command\":\"legacy-adoption-run\",\"args\":{\"adopt_ratings\":%s,\"adopt_playlists\":%s}}",
             adopt_ratings ? "true" : "false", adopt_playlists ? "true" : "false");
    return send_json_line(c, line, REQ_LEGACY_RUN, 0, 0);
}

bool mzt_ipc_older_library_status(mzt_ipc *c) {
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    if (!c->st.older.removing) c->st.older.message[0] = '\0';
    return send_json_line(c, "{\"command\":\"older-library-status\",\"args\":{}}", REQ_OLDER_STATUS, 0, 0);
}

bool mzt_ipc_older_library_remove(mzt_ipc *c) {
    if (c->st.conn != MZT_CONN_CONNECTED || c->st.older.removing) return false;
    c->st.older.message[0] = '\0';
    c->st.older.removing = send_json_line(c, "{\"command\":\"older-library-remove\",\"args\":{}}", REQ_OLDER_REMOVE, 0, 0);
    c->st.state_version++;
    return c->st.older.removing;
}

void mzt_ipc_dismiss_upgrade(mzt_ipc *c) {
    if (!c->st.upgrade.state[0]) return;
    c->upgrade_dismissed = c->st.upgrade;
    set_upgrade(c, &(mzt_library_upgrade){0});
    if (c->st.conn == MZT_CONN_CONNECTED)
        (void)send_json_line(c, "{\"command\":\"library-notice-dismiss\",\"args\":{}}", REQ_ACK, 0, 0);
}

bool mzt_ipc_library_link_roots_list(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.link_roots_loaded = true;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"library-link-roots-list\",\"args\":{}}", REQ_LINK_ROOTS_LIST, 0, 0);
}

bool mzt_ipc_library_link_roots_apply(mzt_ipc *c, const char *old_prefix, const char *new_prefix) {
    if (c == NULL || old_prefix == NULL || old_prefix[0] == '\0' ||
        new_prefix == NULL || new_prefix[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (c->st.link_root_count >= c->st.link_root_cap) {
            size_t ncap = c->st.link_root_cap == 0U ? 8U : c->st.link_root_cap * 2U;
            mzt_link_root *nl = (mzt_link_root *)realloc(c->st.link_roots, ncap * sizeof(*nl));
            if (nl == NULL) return false;
            c->st.link_roots = nl;
            c->st.link_root_cap = ncap;
        }
        mzt_link_root *lr = &c->st.link_roots[c->st.link_root_count++];
        memset(lr, 0, sizeof(*lr));
        copy_str(lr->old_prefix, sizeof(lr->old_prefix), old_prefix);
        copy_str(lr->new_prefix, sizeof(lr->new_prefix), new_prefix);
        lr->affected_tracks = 12;
        copy_str(c->st.link_roots_notice, sizeof(c->st.link_roots_notice), "Linked library root prefix.");
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"library-link-roots-apply\",\"args\":{\"old_prefix\":");
    jbuf_append_quoted(&jb, old_prefix);
    jbuf_append_raw(&jb, ",\"new_prefix\":");
    jbuf_append_quoted(&jb, new_prefix);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line(c, jb.data, REQ_LINK_ROOTS_APPLY, 0, 0);
    jbuf_free(&jb);
    return ok;
}

void mzt_ipc_playlist_import_clear(mzt_ipc *c) {
    if (c == NULL) return;
    c->st.playlist_import_gen++;
    mzt_playlist_import_result *r = &c->st.playlist_import;
    clear_playlist_import_entries(r);
    mzt_playlist_import_entry *entries = r->entries;
    size_t capacity = r->entry_cap;
    *r = (mzt_playlist_import_result){.entries = entries, .entry_cap = capacity};
}

bool mzt_ipc_playlist_import_choice(mzt_ipc *c, size_t row, bool clear) {
    if (c == NULL) return false;
    mzt_playlist_import_result *r = &c->st.playlist_import;
    if (!r->ok || !r->dry_run || r->pending || row >= r->entry_count) return false;
    mzt_playlist_import_entry *entry = &r->entries[row];
    if (clear) entry->choice = entry->choice == -1 ? 0 : -1;
    else if (entry->candidate_count > 0U)
        entry->choice = entry->choice < 0 ? 1 : (entry->choice + 1) % ((int)entry->candidate_count + 1);
    else return false;
    c->st.state_version++;
    return true;
}

static bool demo_playlist_action(mzt_ipc *c, const char *notice) {
    if (notice != NULL) playlist_notice(c, notice, false);
    c->st.state_version++;
    return true;
}

static bool demo_playlist_import(mzt_ipc *c, mzt_playlist_source mode,
                                 const char *name, bool exact_only, bool dry_run) {
    mzt_playlist_import_result *r = &c->st.playlist_import;
    const size_t row_count = mode == MZT_PLAYLIST_SOURCE_FILE ? 3U : 24U;
    if (dry_run && r->entry_cap < row_count) {
        mzt_playlist_import_entry *rows = realloc(r->entries, row_count * sizeof(*rows));
        if (rows == NULL) return false;
        r->entries = rows;
        r->entry_cap = row_count;
    }
    r->has_result = true;
    r->pending = false;
    r->ok = true;
    r->dry_run = dry_run;
    r->exact_only = exact_only;
    copy_str(r->playlist_name, sizeof(r->playlist_name), name[0] ? name : "Imported Playlist");
    r->total_entries = (int)row_count;
    r->imported_count = exact_only ? 1 : 2;
    r->unmatched_count = r->total_entries - r->imported_count;
    if (dry_run) {
        clear_playlist_import_entries(r);
        memset(r->entries, 0, row_count * sizeof(*r->entries));
        r->entry_count = row_count;
        for (size_t i = 0; i < row_count; ++i) {
            mzt_playlist_import_entry *row = &r->entries[i];
            copy_str(row->title, sizeof(row->title), i == 0U ? "So What" : i == 1U ? "Blue in Green (Alt)" : "Unresolved track");
            copy_str(row->artist, sizeof(row->artist), "Miles Davis");
            copy_str(row->status, sizeof(row->status), i == 0U ? "matched"
                : i == 1U && !exact_only ? "approximate" : i == 2U && !exact_only ? "multi_match" : "pending");
            if (i < 2U) copy_str(row->resolved, sizeof(row->resolved), row->title);
            if (!exact_only && (i == 1U || i == 2U) && c->st.lib_track_count > 0U) {
                row->score = 68;
                row->candidates = calloc(1U, sizeof(*row->candidates));
                if (row->candidates != NULL) {
                    row->candidate_count = 1U;
                    copy_str(row->candidates[0].path, sizeof(row->candidates[0].path), c->st.lib_tracks[0].path);
                    copy_str(row->candidates[0].label, sizeof(row->candidates[0].label), c->st.lib_tracks[0].title);
                }
            }
        }
        copy_str(r->preview_token, sizeof(r->preview_token), "demo-preview");
        snprintf(r->message, sizeof(r->message), "Matched %d of %d tracks. All entries can be imported.",
                 r->imported_count, r->total_entries);
    } else {
        r->preview_token[0] = '\0';
        snprintf(r->message, sizeof(r->message), "Imported %d tracks into \"%.120s\".",
                 r->total_entries, r->playlist_name);
        c->st.playlists_push_rev++;
    }
    return demo_playlist_action(c, NULL);
}

bool mzt_ipc_playlist_import_source(mzt_ipc *c, mzt_playlist_source mode, const char *source,
                                    const char *name, bool exact_only, bool dry_run) {
    static const char *const keys[] = {"path", "text", "url"};
    if (c == NULL || source == NULL || source[0] == '\0' || (unsigned)mode >= SDL_arraysize(keys)) return false;
    if (name == NULL) name = "";
    mzt_playlist_import_result *r = &c->st.playlist_import;
    if (r->pending) return false;
    if (c->st.conn == MZT_CONN_DEMO)
        return demo_playlist_import(c, mode, name, exact_only, dry_run);
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{");
    const bool from_preview = !dry_run && r->ok && r->dry_run && r->preview_token[0] != '\0';
    if (from_preview) {
        jbuf_append_raw(&jb, "\"preview_token\":");
        jbuf_append_quoted(&jb, r->preview_token);
        jbuf_append_raw(&jb, ",\"overrides\":[");
        bool first = true;
        for (size_t i = 0U; i < r->entry_count; ++i) {
            const mzt_playlist_import_entry *entry = &r->entries[i];
            if (entry->choice == 0) continue;
            if (!first) jbuf_append_raw(&jb, ",");
            first = false;
            jbuf_append_raw(&jb, "{\"index\":");
            jbuf_append_i64(&jb, (int64_t)i);
            if (entry->choice == -1) jbuf_append_raw(&jb, ",\"action\":\"clear\"}");
            else {
                jbuf_append_raw(&jb, ",\"action\":\"select\",\"path\":");
                jbuf_append_quoted(&jb, entry->candidates[entry->choice - 1].path);
                jbuf_append_raw(&jb, "}");
            }
        }
        jbuf_append_raw(&jb, "]");
    } else {
        jbuf_append_quoted(&jb, keys[mode]);
        jbuf_append_raw(&jb, ":");
        jbuf_append_quoted(&jb, source);
        if (name[0] != '\0') {
            jbuf_append_raw(&jb, ",\"name\":");
            jbuf_append_quoted(&jb, name);
        }
        jbuf_append_raw(&jb, exact_only ? ",\"exact_only\":true" : ",\"exact_only\":false");
    }
    jbuf_append_raw(&jb, dry_run ? ",\"dry_run\":true}" : ",\"dry_run\":false}");
    ++c->st.playlist_import_gen;
    bool ok = !jb.failed && send_dynamic_action_full(c, "playlist-import-file", jb.data, REQ_PLAYLIST_IMPORT,
                     (int64_t)c->st.playlist_import_gen, NULL, NULL);
    jbuf_free(&jb);
    r->pending = ok;
    return ok;
}

bool mzt_ipc_playlist_import_file_ex(mzt_ipc *c, const char *path, const char *name,
                                     bool exact_only, bool dry_run) {
    return mzt_ipc_playlist_import_source(c, MZT_PLAYLIST_SOURCE_FILE, path, name, exact_only, dry_run);
}

bool mzt_ipc_playlist_import_file(mzt_ipc *c, const char *path, const char *name) {
    return mzt_ipc_playlist_import_file_ex(c, path, name, false, false);
}

bool mzt_ipc_playlist_search(mzt_ipc *c, const char *query) {
    if (c == NULL || query == NULL) return false;
    mzt_ipc_state *s = &c->st;
    ++s->playlist_search_gen;
    s->playlist_search_count = 0U;
    s->playlist_search_pending = false;
    if (!query[0]) return true;
    if (s->playlist_search_items == NULL)
        s->playlist_search_items = calloc(MZT_PLAYLIST_SEARCH_LIMIT, sizeof(*s->playlist_search_items));
    if (s->playlist_search_items == NULL) return false;
    if (s->conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < s->lib_track_count && s->playlist_search_count < MZT_PLAYLIST_SEARCH_LIMIT; ++i) {
            const mzt_track *track = &s->lib_tracks[i];
            if (str_contains_icase(track->title, query) || str_contains_icase(track->artist, query)
                || str_contains_icase(track->album, query)) s->playlist_search_items[s->playlist_search_count++] = *track;
        }
        return demo_playlist_action(c, NULL);
    }
    if (s->conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb = {0};
    jbuf_append_raw(&jb, "{\"command\":\"search-query\",\"args\":{\"query\":");
    jbuf_append_quoted(&jb, query);
    jbuf_append_raw(&jb, ",\"include_spans\":false,\"fuzzy\":true,\"limit\":");
    jbuf_append_i64(&jb, MZT_PLAYLIST_SEARCH_LIMIT);
    jbuf_append_raw(&jb, "}}");
    s->playlist_search_pending = !jb.failed && send_json_line_full(c, jb.data, REQ_PLAYLIST_SEARCH,
                                                    0, 0, (int64_t)s->playlist_search_gen, NULL, NULL);
    jbuf_free(&jb);
    return s->playlist_search_pending;
}

static void playlist_edit_args(mzt_jbuf *args, int64_t id, const char *core_id, int64_t item_id,
                               const char *occurrence) {
    jbuf_append_raw(args, "{\"id\":");
    jbuf_append_i64(args, id);
    if (core_id != NULL && core_id[0]) {
        jbuf_append_raw(args, ",\"core_id\":");
        jbuf_append_quoted(args, core_id);
    }
    if (occurrence != NULL && occurrence[0]) {
        jbuf_append_raw(args, ",\"occurrence_id\":");
        jbuf_append_quoted(args, occurrence);
    } else if (item_id > 0) {
        jbuf_append_raw(args, ",\"item_id\":");
        jbuf_append_i64(args, item_id);
    }
}

static bool playlist_action(mzt_ipc *c, const char *cmd, mzt_jbuf *args, req_kind kind) {
    jbuf_append_raw(args, "}");
    bool ok = c != NULL && (c->st.conn == MZT_CONN_DEMO ? demo_playlist_action(c, NULL)
        : (c->st.conn == MZT_CONN_CONNECTED && !args->failed && send_dynamic_action(c, cmd, args->data, kind)));
    jbuf_free(args);
    return ok;
}

static bool guarded_playlist_args(mzt_ipc *c, const mzt_playlist_info *pl, mzt_jbuf *args) {
    if (!c || !pl || c->st.conn != MZT_CONN_CONNECTED || !c->st.playlist_basis[0] ||
        c->st.playlist_tracks_push != c->st.playlists_push_rev ||
        pl->id != c->st.loaded_playlist_id || strcmp(pl->core_id, c->st.loaded_playlist_core_id)) return false;
    playlist_edit_args(args, pl->id, pl->core_id, 0, NULL);
    jbuf_append_raw(args, ",\"expected_playlist_revision\":");
    jbuf_append_i64(args, (int64_t)c->st.playlist_tracks_revision);
    jbuf_append_raw(args, ",\"playlist_basis\":");
    jbuf_append_quoted(args, c->st.playlist_basis);
    jbuf_append_raw(args, ",\"store_generation\":");
    jbuf_append_quoted(args, c->st.store_generation);
    return true;
}

static void playlist_identity(mzt_jbuf *args, const mzt_playlist_track *item, bool core) {
    if (core) jbuf_append_quoted(args, item->occurrence_id);
    else jbuf_append_i64(args, item->item_id);
}

bool mzt_ipc_playlist_reorder_items(mzt_ipc *c, const mzt_playlist_info *pl,
                                    const int *order, size_t count) {
    mzt_jbuf args = {0};
    if (!order || !count || !c || count != c->st.playlist_track_count ||
        !guarded_playlist_args(c, pl, &args)) return false;
    jbuf_append_raw(&args, pl->core_id[0] ? ",\"occurrence_ids\":[" : ",\"item_ids\":[");
    for (size_t i = 0; i < count; ++i) {
        if (order[i] < 0 || (size_t)order[i] >= count) { jbuf_free(&args); return false; }
        if (i) jbuf_append_raw(&args, ",");
        playlist_identity(&args, &c->st.playlist_tracks[order[i]], pl->core_id[0] != 0);
    }
    jbuf_append_raw(&args, "]");
    return playlist_action(c, "playlist-move-items", &args, REQ_PLAYLIST_EDIT);
}

bool mzt_ipc_playlist_insert_items(mzt_ipc *c, const mzt_playlist_info *pl, int after,
                                   char (*paths)[512], size_t count) {
    mzt_jbuf args = {0};
    if (!paths || !count || !c ||
        (c->st.playlist_track_count ? after < 0 || (size_t)after >= c->st.playlist_track_count : after != -1) ||
        !guarded_playlist_args(c, pl, &args)) return false;
    jbuf_append_raw(&args, pl->core_id[0] ? ",\"after_occurrence_id\":" : ",\"after_item_id\":");
    if (after < 0) jbuf_append_raw(&args, "null");
    else playlist_identity(&args, &c->st.playlist_tracks[after], pl->core_id[0] != 0);
    jbuf_append_raw(&args, ",\"paths\":[");
    for (size_t i = 0; i < count; ++i) {
        if (!paths[i][0]) { jbuf_free(&args); return false; }
        if (i) jbuf_append_raw(&args, ",");
        jbuf_append_quoted(&args, paths[i]);
    }
    jbuf_append_raw(&args, "]");
    return playlist_action(c, "playlist-insert-items", &args, REQ_PLAYLIST_EDIT);
}

bool mzt_ipc_playlist_insert_track_items(mzt_ipc *c, const mzt_playlist_info *pl, int after,
                                         const mzt_playlist_add_item *items, size_t count) {
    mzt_jbuf args = {0};
    if (!items || !count || !c ||
        (c->st.playlist_track_count ? after < 0 || (size_t)after >= c->st.playlist_track_count : after != -1) ||
        !guarded_playlist_args(c, pl, &args)) return false;
    jbuf_append_raw(&args, pl->core_id[0] ? ",\"after_occurrence_id\":" : ",\"after_item_id\":");
    if (after < 0) jbuf_append_raw(&args, "null");
    else playlist_identity(&args, &c->st.playlist_tracks[after], pl->core_id[0] != 0);
    size_t emitted = append_playlist_add_items_json(&args, items, count, true);
    if (emitted != count) { jbuf_free(&args); return false; }
    return playlist_action(c, "playlist-insert-items", &args, REQ_PLAYLIST_EDIT);
}

static bool playlist_list_action(mzt_ipc *c, const char *command, int64_t id, const char *core_id) {
    mzt_jbuf args = {0};
    playlist_edit_args(&args, id, core_id, 0, NULL);
    return playlist_action(c, command, &args, REQ_PLAYLIST_EDIT);
}

bool mzt_ipc_playlist_edit_match(mzt_ipc *c, int64_t id, const char *core_id, int64_t item_id,
                                 const char *occurrence, const char *path) {
    if (c != NULL && c->st.conn == MZT_CONN_DEMO) {
        for (size_t i = 0U; i < c->st.playlist_track_count; ++i) {
            mzt_playlist_track *item = &c->st.playlist_tracks[i];
            if (item->item_id != item_id) continue;
            if (path != NULL) {
                for (size_t j = 0U; j < c->st.lib_track_count; ++j)
                    if (strcmp(path, c->st.lib_tracks[j].path) == 0) item->track = c->st.lib_tracks[j];
            } else item->track.path[0] = '\0';
            copy_str(item->status, sizeof(item->status), path != NULL ? "matched" : "pending");
            item->route_kind[0] = '\0';
            item->route_message[0] = '\0';
        }
    }
    mzt_jbuf args = {0};
    playlist_edit_args(&args, id, core_id, item_id, occurrence);
    if (path != NULL) {
        jbuf_append_raw(&args, ",\"path\":");
        jbuf_append_quoted(&args, path);
    } else jbuf_append_raw(&args, ",\"clear\":true");
    return playlist_action(c, "playlist-edit-match", &args, REQ_PLAYLIST_EDIT);
}

bool mzt_ipc_playlist_edit_comment(mzt_ipc *c, int64_t id, const char *core_id, int64_t item_id,
                                   const char *occurrence, const char *comment) {
    if (comment == NULL) return false;
    mzt_jbuf args = {0};
    playlist_edit_args(&args, id, core_id, item_id, occurrence);
    jbuf_append_raw(&args, ",\"comment\":");
    jbuf_append_quoted(&args, comment);
    return playlist_action(c, "playlist-edit-comment", &args, REQ_PLAYLIST_EDIT);
}

bool mzt_ipc_playlist_resolve_multi(mzt_ipc *c, int64_t id, const char *core_id) {
    return playlist_list_action(c, "playlist-resolve-multi-matches", id, core_id);
}

bool mzt_ipc_playlist_remove_missing(mzt_ipc *c, int64_t id, const char *core_id) {
    return playlist_list_action(c, "playlist-remove-missing", id, core_id);
}

bool mzt_ipc_playlist_remove_duplicates(mzt_ipc *c, int64_t id, const char *core_id) {
    return playlist_list_action(c, "playlist-remove-duplicates", id, core_id);
}

bool mzt_ipc_playlist_history(mzt_ipc *c, int64_t id, const char *core_id, bool redo) {
    return playlist_list_action(c, redo ? "playlist-redo" : "playlist-undo", id, core_id);
}

bool mzt_ipc_playlist_export(mzt_ipc *c, int64_t id, const char *core_id, const char *path, const char *format) {
    if (path == NULL || !path[0] || format == NULL) return false;
    mzt_jbuf args = {0};
    playlist_edit_args(&args, id, core_id, 0, NULL);
    jbuf_append_raw(&args, ",\"path\":");
    jbuf_append_quoted(&args, path);
    jbuf_append_raw(&args, ",\"format\":");
    jbuf_append_quoted(&args, format);
    return playlist_action(c, "playlist-export", &args, REQ_PLAYLIST_EXPORT);
}

static void portable_args(mzt_jbuf *args, const char *generation) {
    jbuf_append_raw(args, "{\"store_generation\":");
    jbuf_append_quoted(args, generation);
}

static bool portable_action(mzt_ipc *c, const char *command, mzt_jbuf *args, req_kind kind) {
    if (c->st.portable_pending || c->st.store_generation[0] == '\0') {
        jbuf_free(args);
        return false;
    }
    if (c->st.conn == MZT_CONN_DEMO) {
        jbuf_free(args);
        return demo_playlist_action(c, "Portable request completed (demo)");
    }
    c->st.portable_pending = playlist_action(c, command, args, kind);
    return c->st.portable_pending;
}

bool mzt_ipc_portable_import(mzt_ipc *c, const char *path, const char *ancestors) {
    if (c == NULL || path == NULL || path[0] != '/' || c->portable != NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        return demo_playlist_action(c, "Portable document imported (demo)");
    }
    portable_transfer *transfer = calloc(1U, sizeof(*transfer));
    if (transfer == NULL) return false;
    atomic_init(&transfer->done, false);
    atomic_init(&transfer->cancel, false);
    transfer->files = calloc(65U, sizeof(*transfer->files));
    if (transfer->files == NULL) {
        portable_transfer_free(transfer);
        return false;
    }
    for (const char *line = ancestors; line != NULL && *line != '\0';) {
        size_t length = strcspn(line, "\r\n");
        if (length > 0U) {
            if (transfer->count >= 64U || line[0] != '/' || length >= PATH_MAX) {
                portable_transfer_free(transfer);
                return false;
            }
            char *segment = strndup(line, length);
            if (segment == NULL) { portable_transfer_free(transfer); return false; }
            transfer->files[transfer->count++] = segment;
        }
        line += length;
        while (*line == '\r' || *line == '\n') line++;
    }
    char *payload = strdup(path);
    if (payload == NULL) { portable_transfer_free(transfer); return false; }
    transfer->files[transfer->count++] = payload;
    copy_str(transfer->generation, sizeof(transfer->generation), c->st.store_generation);
    mzt_jbuf args = {0};
    portable_args(&args, transfer->generation);
    jbuf_append_raw(&args, ",\"ancestors\":");
    jbuf_append_i64(&args, (int64_t)(transfer->count - 1U));
    if (!portable_action(c, "portable-prepare", &args, REQ_PORTABLE_PREPARE)) {
        portable_transfer_free(transfer);
        return false;
    }
    c->portable = transfer;
    return true;
}

bool mzt_ipc_portable_export(mzt_ipc *c, const char *path, const char *format, const char *selection, bool sharing) {
    if (c == NULL || path == NULL || path[0] != '/' || format == NULL) return false;
    mzt_jbuf args = {0};
    portable_args(&args, c->st.store_generation);
    jbuf_append_raw(&args, ",\"file\":");
    jbuf_append_quoted(&args, path);
    jbuf_append_raw(&args, ",\"format\":");
    jbuf_append_quoted(&args, format);
    jbuf_append_raw(&args, ",\"selection\":");
    jbuf_append_quoted(&args, selection != NULL ? selection : "");
    jbuf_append_raw(&args, sharing ? ",\"sharing\":true" : ",\"sharing\":false");
    return portable_action(c, "portable-export", &args, REQ_PORTABLE_EXPORT);
}

bool mzt_ipc_portable_matches(mzt_ipc *c, const char *recording) {
    if (c == NULL || recording == NULL || !recording[0] || c->st.portable_pending) return false;
    c->st.portable_match_count = 0U;
    copy_str(c->st.portable_match_recording, sizeof(c->st.portable_match_recording), recording);
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.portable_match_count = 2U;
        c->st.portable_matches[0] = (mzt_portable_match){.other = "recording_demo", .basis = "Demo evidence", .label = "Demo recording"};
        c->st.portable_matches[1] = (mzt_portable_match){.other = "recording_previous", .basis = "Demo accepted match", .withdraw = true};
        return demo_playlist_action(c, NULL);
    }
    mzt_jbuf args = {0};
    portable_args(&args, c->st.store_generation);
    jbuf_append_raw(&args, ",\"recording\":");
    jbuf_append_quoted(&args, recording);
    return portable_action(c, "portable-matches", &args, REQ_PORTABLE_MATCHES);
}

bool mzt_ipc_portable_match(mzt_ipc *c, const char *recording, const mzt_portable_match *match) {
    if (c == NULL || recording == NULL || !recording[0] || match == NULL || !match->other[0]) return false;
    mzt_jbuf args = {0};
    portable_args(&args, c->st.store_generation);
    jbuf_append_raw(&args, ",\"recording\":");
    jbuf_append_quoted(&args, recording);
    jbuf_append_raw(&args, ",\"other\":");
    jbuf_append_quoted(&args, match->other);
    jbuf_append_raw(&args, ",\"basis\":");
    jbuf_append_quoted(&args, match->basis);
    jbuf_append_raw(&args, match->withdraw ? ",\"withdraw\":true" : ",\"withdraw\":false");
    return portable_action(c, "portable-match", &args, REQ_PORTABLE_MATCH);
}

static bool finish_portable_stage(mzt_ipc *c) {
    portable_transfer *transfer = c->portable;
    if (transfer == NULL || !atomic_load(&transfer->done)) return false;
    c->portable = NULL;
    c->st.portable_pending = false;
    bool cancel = transfer->error[0] != '\0';
    if (cancel) playlist_notice(c, transfer->error, true);
    mzt_jbuf args = {0};
    portable_args(&args, transfer->generation);
    jbuf_append_raw(&args, ",\"operation\":");
    jbuf_append_quoted(&args, transfer->operation);
    if (cancel) jbuf_append_raw(&args, ",\"cancel\":true");
    c->st.portable_pending = playlist_action(c, "portable-import", &args, REQ_PORTABLE_IMPORT);
    if (!cancel && !c->st.portable_pending) playlist_notice(c, "Could not submit the staged portable document.", true);
    portable_transfer_free(transfer);
    c->st.state_version++;
    return true;
}

bool mzt_ipc_playback_resume_status(mzt_ipc *c) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        if (!c->st.playback_resume.loaded) {
            c->st.playback_resume.loaded = true;
            c->st.playback_resume.available = true;
            c->st.playback_resume.save_position = true;
            c->st.playback_resume.restore_state = true;
            copy_str(c->st.playback_resume.title, sizeof(c->st.playback_resume.title), "Blue in Green");
            copy_str(c->st.playback_resume.artist, sizeof(c->st.playback_resume.artist), "Miles Davis");
            copy_str(c->st.playback_resume.album, sizeof(c->st.playback_resume.album), "Kind of Blue");
            copy_str(c->st.playback_resume.path, sizeof(c->st.playback_resume.path), "/music/03.flac");
            c->st.playback_resume.position_sec = 118.4;
            c->st.playback_resume.duration_sec = 337.0;
            c->st.playback_resume.queue_index = 2;
            c->st.playback_resume.queue_count = (int)c->st.queue_count;
            copy_str(c->st.playback_resume.saved_at, sizeof(c->st.playback_resume.saved_at), "Previous session");
            c->st.state_version++;
        }
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    return send_json_line(c, "{\"command\":\"playback-resume-status\",\"args\":{}}", REQ_PLAYBACK_RESUME_STATUS, 0, 0);
}

bool mzt_ipc_playback_resume_set_queue_limits(mzt_ipc *c, bool save_position, bool restore_state,
                                             const bool unlimited[2], const int limits[2]) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        for (int i = 0; i < 2; ++i) {
            c->st.playback_resume.queue_unlimited[i] = unlimited[i];
            c->st.playback_resume.queue_limits[i] = limits[i];
        }
        return mzt_ipc_playback_resume_set_settings(c, save_position, restore_state);
    }
    char args[288];
    snprintf(args, sizeof(args),
             "{\"action\":\"settings\",\"save_position\":%s,\"restore_state\":%s,\"saved_queue_unlimited\":%s,"
             "\"radio_saved_queue_unlimited\":%s,\"saved_queue_limit\":%d,\"radio_saved_queue_limit\":%d}",
             save_position ? "true" : "false", restore_state ? "true" : "false",
             unlimited[0] ? "true" : "false", unlimited[1] ? "true" : "false", limits[0], limits[1]);
    return send_dynamic_action(c, "playback-resume-apply", args, REQ_PLAYBACK_RESUME_APPLY);
}

bool mzt_ipc_playback_resume_set_settings(mzt_ipc *c, bool save_position, bool restore_state) {
    if (c == NULL) return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.playback_resume.loaded = true;
        c->st.playback_resume.save_position = save_position;
        c->st.playback_resume.restore_state = restore_state;
        copy_str(c->st.playback_resume.message, sizeof(c->st.playback_resume.message),
                 "Playback resume settings saved.");
        copy_str(c->st.dialog_notice, sizeof(c->st.dialog_notice), "Playback resume settings saved.");
        c->st.dialog_notice_is_error = false;
        c->st.dialog_notice_rev++;
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"playback-resume-apply\",\"args\":{\"action\":\"settings\",\"save_position\":");
    jbuf_append_raw(&jb, save_position ? "true" : "false");
    jbuf_append_raw(&jb, ",\"restore_state\":");
    jbuf_append_raw(&jb, restore_state ? "true" : "false");
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_PLAYBACK_RESUME_APPLY, 0, 0, 0, NULL,
                                                "Playback resume settings saved.");
    jbuf_free(&jb);
    return ok;
}

bool mzt_ipc_playback_resume_apply(mzt_ipc *c, const char *action) {
    if (c == NULL || action == NULL || action[0] == '\0') return false;
    if (c->st.conn == MZT_CONN_DEMO) {
        c->st.playback_resume.available = false;
        copy_str(c->st.playback_resume.message, sizeof(c->st.playback_resume.message),
                 strcmp(action, "resume") == 0 ? "Playback resumed." : "Saved session dismissed.");
        c->st.state_version++;
        return true;
    }
    if (c->st.conn != MZT_CONN_CONNECTED) return false;
    mzt_jbuf jb;
    memset(&jb, 0, sizeof(jb));
    jbuf_append_raw(&jb, "{\"command\":\"playback-resume-apply\",\"args\":{\"action\":");
    jbuf_append_quoted(&jb, action);
    jbuf_append_raw(&jb, "}}");
    bool ok = !jb.failed && send_json_line_full(c, jb.data, REQ_PLAYBACK_RESUME_APPLY, 0, 0, 0, NULL,
                                                strcmp(action, "resume") == 0 ? "Playback resumed." : "Resume dismissed.");
    jbuf_free(&jb);
    return ok;
}

const mzt_track *mzt_ipc_queue_item_at(const mzt_ipc_state *st, int global_index) {
    if (st == NULL || global_index < 0 || st->queue_count == 0U) return NULL;
    int local = global_index - st->queue_slice_offset;
    if (local >= 0 && (size_t)local < st->queue_count && st->queue_items[local].index == global_index) {
        return &st->queue_items[local];
    }
    for (size_t i = 0; i < st->queue_count; ++i) {
        if (st->queue_items[i].index == global_index) return &st->queue_items[i];
    }
    if (local >= 0 && (size_t)local < st->queue_count) {
        return &st->queue_items[local];
    }
    return NULL;
}

const mzt_track *mzt_ipc_queue_item_for_radio_seed(const mzt_ipc_state *st,
                                                   const mzt_queue_radio_start *rs,
                                                   mzt_track *fallback_out) {
    if (st == NULL) return NULL;
    if (rs != NULL && rs->seed_occurrence_id[0] != '\0') {
        for (size_t i = 0; i < st->queue_count; ++i) {
            if (strcmp(st->queue_items[i].occurrence_id, rs->seed_occurrence_id) == 0) {
                if (fallback_out != NULL && st->queue_items[i].index != 0) {
                    *fallback_out = st->queue_items[i];
                    fallback_out->index = 0;
                    return fallback_out;
                }
                return &st->queue_items[i];
            }
        }
        if (fallback_out != NULL && strcmp(st->current_occurrence_id, rs->seed_occurrence_id) == 0) {
            memset(fallback_out, 0, sizeof(*fallback_out));
            fallback_out->index = 0;
            copy_str(fallback_out->title, sizeof(fallback_out->title), st->current_title);
            copy_str(fallback_out->artist, sizeof(fallback_out->artist), st->current_artist);
            copy_str(fallback_out->album, sizeof(fallback_out->album), st->current_album);
            copy_str(fallback_out->path, sizeof(fallback_out->path), st->current_path);
            copy_str(fallback_out->date, sizeof(fallback_out->date), st->current_date);
            copy_str(fallback_out->codec, sizeof(fallback_out->codec), st->current_codec);
            fallback_out->duration_sec = st->duration_sec;
            fallback_out->effective_rating = st->current_rating;
            fallback_out->has_user_rating = st->current_rating >= 0;
            copy_str(fallback_out->preference, sizeof(fallback_out->preference), st->current_preference);
            copy_str(fallback_out->occurrence_id, sizeof(fallback_out->occurrence_id), st->current_occurrence_id);
            copy_str(fallback_out->ext_id, sizeof(fallback_out->ext_id), st->current_ext_id);
            copy_str(fallback_out->ext_connection_id, sizeof(fallback_out->ext_connection_id), st->current_ext_connection_id);
            copy_str(fallback_out->ext_artwork_ref, sizeof(fallback_out->ext_artwork_ref), st->current_artwork_ref);
            copy_str(fallback_out->ext_artwork_sha256, sizeof(fallback_out->ext_artwork_sha256), st->current_artwork_sha256);
            copy_str(fallback_out->artwork_key, sizeof(fallback_out->artwork_key), st->current_artwork_key);
            copy_str(fallback_out->recording_id, sizeof(fallback_out->recording_id), st->current_recording_id);
            copy_str(fallback_out->release_id, sizeof(fallback_out->release_id), st->current_release_id);
            copy_str(fallback_out->listing_id, sizeof(fallback_out->listing_id), st->current_listing_id);
            fallback_out->navigation = st->current_navigation;
            return fallback_out;
        }
        if (st->conn == MZT_CONN_CONNECTED && st->queue_slice_revision != st->queue_revision) {
            return NULL;
        }
    }
    return mzt_ipc_queue_item_at(st, 0);
}
