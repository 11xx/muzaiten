#include "ui_catalogue_cache.h"
#include "sha256.h"

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Direct mapped, private and disposable. A collision evicts a view. Every hit
 * requires the full digest, including profile and account scope. */
enum { SLOTS = 64, ROWS = 4096, SHELVES = 256, REFERENCES = ROWS * 2 };
typedef struct display_item {
    char identity[65], kind[32], title[192], artist[192], album[192], released[32];
    double seconds;
    int32_t track, rating;
} display_item;

typedef struct {
    char digest[65], title[192], subtitle[256], header[192], bio[512], classification[16], ordering[32];
    uint32_t rows, sections, complete, detail, shelves, dynamic;
    int32_t total;
    display_item root;
} projection;

typedef struct {
    char title[128];
    uint32_t list, count;
} shelf;

static void digest(const char *const *fields, size_t count, char out[65]) {
    uint8_t bytes[4096];
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t n = strlen(fields[i]) + 1U;
        if (n > sizeof(bytes) - used) { out[0] = 0; return; }
        memcpy(bytes + used, fields[i], n);
        used += n;
    }
    mzt_sha256_hex(bytes, used, out);
}

void mzt_catalogue_identity(const mzt_ext_item *row, char out[65]) {
    if (row->display_identity[0]) {
        memcpy(out, row->display_identity, 65);
        return;
    }
    const char *fields[] = {row->service, row->item_type, row->key, row->occurrence_key,
                            row->key[0] ? "" : row->title, row->key[0] ? "" : row->artist};
    digest(fields, sizeof(fields) / sizeof(*fields), out);
}

static bool identify(mzt_catalogue_cache *cache, const mzt_ipc_state *s) {
    cache->key[0] = 0;
    if (!cache->directory[0] || !s->ext_active_id[0] || !s->ext_connection_id[0] ||
        !cache->generation || cache->accounts_pending || cache->account_ambiguous) return false;
    const mzt_entity_link *d = &cache->detail;
    char generation[32];
    snprintf(generation, sizeof(generation), "%llu", (unsigned long long)cache->generation);
    const char *fields[] = {cache->profile, s->ext_active_id, s->ext_connection_id, generation,
                            cache->account, d->key[0] ? "" : s->ext_destination,
                            d->key[0] ? "" : s->ext_search_active_query, d->service, d->item, d->key, d->kind};
    digest(fields, sizeof(fields) / sizeof(*fields), cache->key);
    return cache->key[0] != 0;
}

static bool slot_path(const mzt_catalogue_cache *cache, char *path, size_t size) {
    if (!cache->key[0]) return false;
    char prefix[] = {cache->key[0], cache->key[1], 0};
    unsigned slot = (unsigned)strtoul(prefix, NULL, 16) % SLOTS;
    int n = snprintf(path, size, "%s/%02u", cache->directory, slot);
    return n > 0 && (size_t)n < size;
}

static void project_item(display_item *d, const mzt_ext_item *it) {
    mzt_catalogue_identity(it, d->identity);
    snprintf(d->kind, sizeof(d->kind), "%s", it->kind);
    snprintf(d->title, sizeof(d->title), "%s", it->title);
    snprintf(d->artist, sizeof(d->artist), "%s", it->artist);
    snprintf(d->album, sizeof(d->album), "%s", it->album);
    snprintf(d->released, sizeof(d->released), "%s", it->released);
    d->seconds = it->duration_sec;
    d->track = it->track_number;
    d->rating = it->rating;
}

#define TERMINATED(field) ((field)[sizeof(field) - 1U] == 0)

static bool inflate_item(mzt_ext_item *it, const display_item *d) {
    if (!TERMINATED(d->identity) || !TERMINATED(d->kind) || !TERMINATED(d->title) ||
        !TERMINATED(d->artist) || !TERMINATED(d->album) || !TERMINATED(d->released) ||
        !isfinite(d->seconds) || d->seconds < 0 || d->seconds > INT_MAX) return false;
    *it = (mzt_ext_item){.duration_sec = d->seconds, .track_number = d->track,
                         .rating = d->rating, .row_index = -1};
    memcpy(it->display_identity, d->identity, sizeof(d->identity));
    memcpy(it->kind, d->kind, sizeof(d->kind));
    memcpy(it->title, d->title, sizeof(d->title));
    memcpy(it->artist, d->artist, sizeof(d->artist));
    memcpy(it->album, d->album, sizeof(d->album));
    memcpy(it->released, d->released, sizeof(d->released));
    return true;
}

static bool complete(const mzt_ipc_state *s) {
    for (size_t i = 0; i < s->ext_section_count; ++i)
        if (s->ext_sections[i].has_more) return false;
    return !s->ext_has_more && !s->ext_detail_dynamic && !s->ext_detail_load_failed &&
           (s->ext_total_count > 0 ? (size_t)s->ext_total_count == s->ext_item_count :
            !strcmp(s->ext_collection_kind, "finite"));
}

static bool write_view(FILE *file, const mzt_catalogue_cache *cache, const mzt_ipc_state *s) {
    projection p = {.rows = (uint32_t)s->ext_item_count, .sections = (uint32_t)s->ext_section_count,
                    .complete = complete(s), .detail = s->ext_in_detail, .total = s->ext_total_count,
                    .shelves = s->ext_detail_has_shelves, .dynamic = s->ext_detail_dynamic};
    memcpy(p.digest, cache->key, sizeof(p.digest));
    snprintf(p.title, sizeof(p.title), "%s", s->ext_detail_title);
    snprintf(p.subtitle, sizeof(p.subtitle), "%s", s->ext_detail_subtitle);
    snprintf(p.header, sizeof(p.header), "%s", s->ext_detail_header_sub);
    snprintf(p.bio, sizeof(p.bio), "%s", s->ext_detail_bio);
    snprintf(p.classification, sizeof(p.classification), "%s", s->ext_collection_kind);
    snprintf(p.ordering, sizeof(p.ordering), "%s", s->ext_ordering);
    if (s->ext_has_detail_root) project_item(&p.root, &s->ext_detail_root);
    if (fwrite(&p, sizeof(p), 1, file) != 1) return false;
    for (size_t i = 0; i < p.rows; ++i) {
        display_item d = {0};
        project_item(&d, &s->ext_items[i]);
        if (fwrite(&d, sizeof(d), 1, file) != 1) return false;
    }
    size_t remaining = REFERENCES;
    for (size_t i = 0; i < p.sections; ++i) {
        const mzt_ext_section *sec = &s->ext_sections[i];
        shelf sh = {.list = sec->is_list, .count = (uint32_t)sec->row_count};
        snprintf(sh.title, sizeof(sh.title), "%s", sec->title);
        if (sh.count > remaining || fwrite(&sh, sizeof(sh), 1, file) != 1 ||
            (sh.count && fwrite(sec->row_indices, sizeof(int), sh.count, file) != sh.count)) return false;
        remaining -= sh.count;
    }
    return true;
}

static FILE *open_view(const char *path) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    FILE *file = NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077))
        file = fdopen(fd, "rb");
    if (!file) close(fd);
    return file;
}

static void save(const mzt_catalogue_cache *cache, const mzt_ipc_state *s) {
    char path[PATH_MAX], temp[PATH_MAX];
    if (!slot_path(cache, path, sizeof(path)) || s->ext_cached || s->ext_item_count > ROWS ||
        s->ext_section_count > SHELVES || s->ext_detail_load_failed || s->ext_error[0] ||
        !mzt_paths_mkdir_p(cache->directory, 0700)) return;
    if (!complete(s) || !s->ext_total_count) {
        FILE *previous = open_view(path);
        if (previous) {
            projection p;
            bool retain = fread(&p, sizeof(p), 1, previous) == 1 &&
                          !memcmp(p.digest, cache->key, sizeof(p.digest)) &&
                          ((p.complete && !complete(s)) || p.rows > s->ext_item_count);
            fclose(previous);
            if (retain) return;
        }
    }
    int n = snprintf(temp, sizeof(temp), "%s.XXXXXX", path);
    if (n < 0 || (size_t)n >= sizeof(temp)) return;
    int fd = mkstemp(temp);
    if (fd < 0) return;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    FILE *file = fdopen(fd, "wb");
    bool ok = file && write_view(file, cache, s);
    if (file) ok = fclose(file) == 0 && ok;
    else close(fd);
    if (!ok || rename(temp, path)) unlink(temp);
}

static bool read_view(FILE *file, const mzt_catalogue_cache *cache, mzt_ipc_state *s) {
    projection p;
    if (fread(&p, sizeof(p), 1, file) != 1 || memcmp(p.digest, cache->key, sizeof(p.digest)) ||
        p.rows > ROWS || p.sections > SHELVES || p.detail != (cache->detail.key[0] != 0) ||
        !TERMINATED(p.title) || !TERMINATED(p.subtitle) || !TERMINATED(p.header) ||
        !TERMINATED(p.bio) || !TERMINATED(p.classification) || !TERMINATED(p.ordering) ||
        !inflate_item(&s->ext_detail_root, &p.root)) return false;
    s->ext_in_detail = s->ext_has_detail_root = p.detail != 0;
    s->ext_detail_has_shelves = p.shelves != 0;
    s->ext_detail_dynamic = p.dynamic != 0;
    s->ext_total_count = p.total;
    memcpy(s->ext_detail_title, p.title, sizeof(p.title));
    memcpy(s->ext_detail_subtitle, p.subtitle, sizeof(p.subtitle));
    memcpy(s->ext_detail_header_sub, p.header, sizeof(p.header));
    memcpy(s->ext_detail_bio, p.bio, sizeof(p.bio));
    memcpy(s->ext_collection_kind, p.classification, sizeof(p.classification));
    memcpy(s->ext_ordering, p.ordering, sizeof(p.ordering));
    s->ext_items = calloc(p.rows, sizeof(*s->ext_items));
    s->ext_sections = calloc(p.sections, sizeof(*s->ext_sections));
    if ((p.rows && !s->ext_items) || (p.sections && !s->ext_sections)) return false;
    s->ext_item_count = s->ext_item_cap = p.rows;
    s->ext_section_count = s->ext_section_cap = p.sections;
    for (size_t i = 0; i < p.rows; ++i) {
        display_item d;
        if (fread(&d, sizeof(d), 1, file) != 1 || !inflate_item(&s->ext_items[i], &d)) return false;
    }
    size_t remaining = REFERENCES;
    for (size_t i = 0; i < p.sections; ++i) {
        shelf sh;
        if (fread(&sh, sizeof(sh), 1, file) != 1 || !TERMINATED(sh.title) || sh.count > remaining)
            return false;
        remaining -= sh.count;
        mzt_ext_section *sec = &s->ext_sections[i];
        memcpy(sec->title, sh.title, sizeof(sh.title));
        sec->is_list = sh.list != 0;
        sec->row_count = sec->row_cap = (int)sh.count;
        if (!sh.count) continue;
        sec->row_indices = calloc(sh.count, sizeof(int));
        if (!sec->row_indices || fread(sec->row_indices, sizeof(int), sh.count, file) != sh.count) return false;
        for (size_t k = 0; k < sh.count; ++k)
            if ((unsigned)sec->row_indices[k] >= p.rows) return false;
    }
    s->ext_cached = true;
    s->ext_cached_complete = p.complete != 0;
    return fgetc(file) == EOF && !ferror(file);
}

static void free_view(mzt_ipc_state *s) {
    for (size_t i = 0; i < s->ext_section_cap; ++i) free(s->ext_sections[i].row_indices);
    free(s->ext_sections);
    free(s->ext_actions);
    free(s->ext_items);
}

void mzt_catalogue_discard(mzt_catalogue_cache *cache) {
    free(cache->saved);
    cache->saved = NULL;
    cache->check_through = 0;
    if (cache->staged) {
        free_view(cache->staged);
        free(cache->staged);
        cache->staged = NULL;
    }
    cache->live_refresh = false;
}

/* Only the catalogue result is transferred. Route, pending request, history
 * and account state belong to the client throughout a refresh. */
static void replace(mzt_ipc_state *s, mzt_ipc_state *view) {
    free_view(s);
    s->ext_items = view->ext_items;
    s->ext_item_count = view->ext_item_count;
    s->ext_item_cap = view->ext_item_cap;
    s->ext_sections = view->ext_sections;
    s->ext_section_count = view->ext_section_count;
    s->ext_section_cap = view->ext_section_cap;
    s->ext_actions = view->ext_actions;
    s->ext_action_count = view->ext_action_count;
    s->ext_action_cap = view->ext_action_cap;
    s->ext_total_count = view->ext_total_count;
    s->ext_in_detail = view->ext_in_detail;
    s->ext_has_detail_root = view->ext_has_detail_root;
    s->ext_detail_dynamic = view->ext_detail_dynamic;
    s->ext_presentation_fallback = view->ext_presentation_fallback;
    s->ext_detail_has_shelves = view->ext_detail_has_shelves;
    s->ext_detail_load_failed = view->ext_detail_load_failed;
    s->ext_detail_root = view->ext_detail_root;
    s->ext_has_more = view->ext_has_more;
    s->ext_page_serial = view->ext_page_serial;
    s->ext_detail_serial = view->ext_detail_serial;
    s->ext_page_session = view->ext_page_session;
    s->ext_cached = view->ext_cached;
    s->ext_saved_tail = 0;
    s->ext_cached_complete = view->ext_cached_complete;
    s->ext_quiet_refresh = false;
    ++s->ext_items_rev;
#define COPY_TEXT(field) memcpy(s->field, view->field, sizeof(s->field))
    COPY_TEXT(ext_session_route);
    COPY_TEXT(ext_observed_revision);
    COPY_TEXT(ext_next_cursor);
    COPY_TEXT(ext_collection_kind);
    COPY_TEXT(ext_ordering);
    COPY_TEXT(ext_detail_title);
    COPY_TEXT(ext_detail_subtitle);
    COPY_TEXT(ext_detail_header_sub);
    COPY_TEXT(ext_detail_bio);
#undef COPY_TEXT
    free(view);
}

static void clear_view(mzt_ipc_state *s) {
    s->ext_item_count = s->ext_section_count = s->ext_action_count = 0;
    s->ext_in_detail = s->ext_has_detail_root = s->ext_has_more = false;
    s->ext_cached = s->ext_cached_complete = false;
    s->ext_saved_tail = 0;
    s->ext_quiet_refresh = false;
    s->ext_detail_root = (mzt_ext_item){0};
    s->ext_page_serial = s->ext_detail_serial = 0;
    s->ext_session_route[0] = s->ext_detail_title[0] = s->ext_next_cursor[0] = 0;
    s->ext_page_session = (mzt_extension_session){0};
    ++s->ext_items_rev;
}

/* Quiet checks keep the exact visible rows, even if another page has evicted
 * the file. Strip capabilities before replacing the live request serial. */
void mzt_catalogue_freeze(mzt_ipc_state *s) {
    if (s->ext_cached || (!s->ext_item_count && !s->ext_has_detail_root)) return;
    s->ext_cached_complete = s->ext_cached_complete || complete(s);
    s->ext_saved_tail = 0;
    for (size_t i = 0; i <= s->ext_item_count; ++i) {
        mzt_ext_item *it = i == s->ext_item_count ? &s->ext_detail_root : &s->ext_items[i];
        display_item d = {0};
        project_item(&d, it);
        if (!inflate_item(it, &d)) *it = (mzt_ext_item){.row_index = -1};
    }
    for (size_t i = 0; i < s->ext_section_count; ++i) {
        s->ext_sections[i].has_more = false;
        s->ext_sections[i].next_cursor[0] = 0;
    }
    s->ext_action_count = 0;
    s->ext_page_serial = s->ext_detail_serial = 0;
    s->ext_session_route[0] = s->ext_observed_revision[0] = s->ext_next_cursor[0] = 0;
    s->ext_page_session = (mzt_extension_session){0};
    s->ext_has_more = false;
    s->ext_detail_load_failed = false;
    s->ext_cached = true;
}

void mzt_catalogue_reset_route_meta(mzt_catalogue_cache *cache, mzt_ipc_state *s) {
    mzt_catalogue_discard(cache);
    cache->key[0] = cache->account[0] = 0;
    cache->account_ambiguous = cache->accounts_pending = cache->dirty = cache->paged = false;
    cache->generation = 0;
    cache->detail = (mzt_entity_link){0};
    s->ext_connection_id[0] = 0;
    s->ext_account_count = 0;
}

void mzt_catalogue_reset(mzt_catalogue_cache *cache, mzt_ipc_state *s) {
    mzt_catalogue_reset_route_meta(cache, s);
    clear_view(s);
}

static void load(mzt_catalogue_cache *cache, mzt_ipc_state *s) {
    char path[PATH_MAX];
    if (!slot_path(cache, path, sizeof(path))) return;
    FILE *file = open_view(path);
    if (!file) return;
    mzt_ipc_state *view = calloc(1, sizeof(*view));
    if (view && read_view(file, cache, view)) replace(s, view);
    else if (view) { free_view(view); free(view); }
    fclose(file);
}

static void restore_display(mzt_catalogue_cache *cache, mzt_ipc_state *s) {
    mzt_catalogue_freeze(s);
    if (!cache->saved) return;
    for (size_t i = 0; i < s->ext_item_count; ++i)
        (void)inflate_item(&s->ext_items[i], &cache->saved[i]);
    (void)inflate_item(&s->ext_detail_root, &cache->saved[s->ext_item_count]);
}

void mzt_catalogue_begin(mzt_catalogue_cache *cache, mzt_ipc_state *s, const mzt_entity_link *detail) {
    /* Keep an already-live view intact while a background refresh is in flight
     * so covers, actions, header chrome, and selection never flash or strip. */
    bool keep_live = cache->refreshing && !s->ext_cached && !cache->saved &&
                     (s->ext_item_count > 0U || s->ext_has_detail_root);
    if (cache->refreshing && !keep_live) restore_display(cache, s);
    mzt_catalogue_discard(cache);
    cache->detail = detail ? *detail : (mzt_entity_link){0};
    cache->checked = cache->now;
    cache->dirty = cache->paged = false;
    cache->live_refresh = keep_live;
    s->ext_quiet_refresh = keep_live;
    s->ext_detail_load_failed = false;
    if (cache->refreshing) return;
    clear_view(s);
    if (identify(cache, s)) load(cache, s);
}

bool mzt_catalogue_accounts(mzt_catalogue_cache *cache, mzt_ipc_state *s, const mzt_json *accounts) {
    bool pending = cache->accounts_pending;
    cache->accounts_pending = false;
    const char *active = NULL;
    cache->account_ambiguous = !accounts || accounts->type != MZT_JSON_ARRAY;
    for (size_t i = 0; i < mzt_json_len(accounts); ++i) {
        const mzt_json *a = mzt_json_at(accounts, i);
        if (!mzt_json_bool(mzt_json_get(a, "active"), false)) continue;
        const mzt_json *id = mzt_json_get(a, "id");
        const char *value = mzt_json_str(id, "");
        if (active || !value[0] || strlen(value) >= sizeof(cache->account) ||
            strlen(value) != mzt_json_len(id)) cache->account_ambiguous = true;
        active = value;
    }
    if (!active && mzt_json_len(accounts)) cache->account_ambiguous = true;
    if (cache->account_ambiguous) {
        cache->key[0] = 0;
        if (s->ext_cached || cache->staged) {
            mzt_catalogue_discard(cache);
            clear_view(s);
        }
        return false;
    }
    if (!active) active = "";
    bool changed = !pending && strcmp(cache->account, active);
    snprintf(cache->account, sizeof(cache->account), "%s", active);
    if (changed) {
        mzt_catalogue_discard(cache);
        clear_view(s);
        cache->detail = (mzt_entity_link){0};
        cache->key[0] = 0;
        return true;
    }
    if (identify(cache, s) && pending && !cache->staged) {
        if (s->ext_loading && !cache->live_refresh && !s->ext_item_count && !s->ext_has_detail_root)
            load(cache, s);
        else if (!s->ext_loading && s->ext_session_route[0] && !strcmp(s->ext_session_route, s->ext_route_id))
            save(cache, s);
    }
    return false;
}

/* A successful wire reply can advance the runtime serial even when the
 * local decoder rejects the page. Only a new first page can recover it. */
static void restart_required(mzt_catalogue_cache *cache, mzt_ipc_state *s) {
    restore_display(cache, s);
    mzt_catalogue_discard(cache);
    s->ext_loading = false;
    s->ext_detail_load_failed = true;
    cache->dirty = true;
}

bool mzt_catalogue_accept(mzt_catalogue_cache *cache, mzt_ipc_state *s, const mzt_json *msg, bool append) {
    const mzt_json *session = mzt_json_get(msg, "session");
    const mzt_json *id = mzt_json_get(session, "connection_id");
    const char *connection = mzt_json_str(id, "");
    uint64_t generation = mzt_json_u64(mzt_json_get(session, "connection_generation"), 0);
    const char *route = mzt_json_str(mzt_json_get(msg, "route_id"), "");
    const char *extension = mzt_json_str(mzt_json_get(session, "extension_id"), "");
    bool bound = connection[0] && strlen(connection) == mzt_json_len(id) &&
                 strlen(connection) < sizeof(s->ext_connection_id) && generation &&
                 strlen(extension) == mzt_json_len(mzt_json_get(session, "extension_id")) &&
                 strlen(route) == mzt_json_len(mzt_json_get(msg, "route_id")) &&
                 !strcmp(extension, s->ext_active_id) && !strcmp(route, s->ext_route_id) &&
                 mzt_json_u64(mzt_json_get(session, "process_generation"), 0) != 0 &&
                 mzt_json_u64(mzt_json_get(msg, "serial"), 0) != 0;
    if ((cache->generation && (!bound || strcmp(connection, s->ext_connection_id) ||
                               generation != cache->generation)) ||
        (bound && s->ext_connection_id[0] && strcmp(connection, s->ext_connection_id)) ||
        (route[0] && strcmp(route, s->ext_route_id)) || (extension[0] && strcmp(extension, s->ext_active_id))) {
        mzt_catalogue_reset(cache, s);
        s->ext_route_open = false;
        s->ext_route_closed_err = true;
        s->ext_loading = false;
        snprintf(s->ext_error, sizeof(s->ext_error), "Catalogue account changed. Reopen this view.");
        return false;
    }
    const mzt_json *items = mzt_json_get(msg, "items");
    const mzt_json *root = mzt_json_get(mzt_json_get(msg, "item"), "source");
    const mzt_entity_link *d = &cache->detail;
    if (bound && (!items || items->type != MZT_JSON_ARRAY ||
                  (d->key[0] && !append &&
                   (strcmp(mzt_json_str(mzt_json_get(root, "key"), ""), d->key) ||
                    strcmp(mzt_json_str(mzt_json_get(root, "service"), ""), d->service) ||
                    strcmp(mzt_json_str(mzt_json_get(root, "item"), ""), d->item))))) {
        if (cache->live_refresh && !cache->saved) {
            mzt_catalogue_discard(cache);
            s->ext_quiet_refresh = false;
            s->ext_loading = false;
            cache->dirty = true;
        } else {
            restart_required(cache, s);
            snprintf(s->ext_error, sizeof(s->ext_error), "Catalogue result does not match this view.");
        }
        return false;
    }
    if (bound) {
        cache->generation = generation;
        snprintf(s->ext_connection_id, sizeof(s->ext_connection_id), "%s", connection);
        identify(cache, s);
    } else cache->key[0] = 0;
    if (append) cache->paged = true;
    if (!s->ext_cached && !cache->live_refresh && !cache->staged) return true;
    if (!append && !cache->staged) cache->staged = calloc(1, sizeof(*cache->staged));
    if (cache->staged) return true;
    if (cache->live_refresh && !cache->saved) {
        mzt_catalogue_discard(cache);
        s->ext_quiet_refresh = false;
        s->ext_loading = false;
        cache->dirty = true;
        return false;
    }
    restart_required(cache, s);
    return false;
}

/* The runtime authorizes the accumulated prefix at the newest serial.
 * Keep the remaining display rows inert and the full layout intact until
 * the staged result can replace it. Only the staged result may be saved. */
static void show_prefix(mzt_catalogue_cache *cache, mzt_ipc_state *s) {
    const mzt_ipc_state *fresh = cache->staged;
    if (!cache->saved) {
        if (cache->live_refresh) s->ext_cached_complete = complete(s);
        cache->saved = calloc(s->ext_item_count + 1, sizeof(*cache->saved));
        if (!cache->saved) {
            restart_required(cache, s);
            return;
        }
        for (size_t i = 0; i < s->ext_item_count; ++i) project_item(&cache->saved[i], &s->ext_items[i]);
        project_item(&cache->saved[s->ext_item_count], &s->ext_detail_root);
    }
    size_t count = fresh->ext_item_count;
    if (count) memcpy(s->ext_items, fresh->ext_items, count * sizeof(*s->ext_items));
    if (cache->live_refresh) {
        /* Keep remaining live display metadata and artwork intact while
         * preventing stale-serial actions on tail rows until their pages land. */
        for (size_t k = count; k < s->ext_item_count; ++k) {
            s->ext_items[k].item_serial = 0;
        }
    }
    if (fresh->ext_action_count > s->ext_action_cap) {
        mzt_ext_comp_action *actions = realloc(s->ext_actions, fresh->ext_action_count * sizeof(*actions));
        if (actions) {
            s->ext_actions = actions;
            s->ext_action_cap = fresh->ext_action_count;
        }
    }
    s->ext_action_count = fresh->ext_action_count <= s->ext_action_cap ? fresh->ext_action_count : 0;
    if (s->ext_action_count)
        memcpy(s->ext_actions, fresh->ext_actions, s->ext_action_count * sizeof(*s->ext_actions));
    s->ext_detail_root = fresh->ext_detail_root;
    s->ext_has_detail_root = fresh->ext_has_detail_root;
    s->ext_detail_serial = fresh->ext_detail_serial;
    s->ext_page_serial = fresh->ext_page_serial;
    s->ext_page_session = fresh->ext_page_session;
    memcpy(s->ext_session_route, fresh->ext_session_route, sizeof(s->ext_session_route));
    memcpy(s->ext_next_cursor, fresh->ext_next_cursor, sizeof(s->ext_next_cursor));
    s->ext_has_more = true;
    s->ext_detail_load_failed = false;
    s->ext_cached = false;
    s->ext_saved_tail = s->ext_item_count - count;
    if (count >= cache->check_through) cache->check_through = 0;
    ++s->ext_items_rev;
}

void mzt_catalogue_publish(mzt_catalogue_cache *cache, mzt_ipc_state *s) {
    cache->checked = cache->now;
    if (cache->staged) {
        mzt_ipc_state *fresh = cache->staged;
        s->ext_loading = false;
        if (fresh->ext_error[0] || fresh->ext_detail_load_failed) {
            if (cache->live_refresh && !cache->saved) {
                mzt_catalogue_discard(cache);
                s->ext_quiet_refresh = false;
                cache->dirty = true;
                return;
            }
            restart_required(cache, s);
            return;
        }
        bool shorter = fresh->ext_item_count < s->ext_item_count;
        bool partial = !complete(fresh) || (shorter && !fresh->ext_total_count);
        if (shorter && fresh->ext_has_more && !fresh->ext_detail_dynamic) {
            show_prefix(cache, s);
            cache->next_page = cache->now + 1500.0;
            return;
        }
        if (partial && !fresh->ext_has_more && (s->ext_cached_complete || shorter)) {
            if (cache->live_refresh && !cache->saved) {
                mzt_catalogue_discard(cache);
                s->ext_quiet_refresh = false;
                cache->dirty = true;
                return;
            }
            restart_required(cache, s);
            return;
        }
        replace(s, fresh);
        cache->staged = NULL;
        mzt_catalogue_discard(cache);
    } else {
        s->ext_quiet_refresh = false;
        cache->live_refresh = false;
    }
    save(cache, s);
}

static bool request(mzt_ipc *ipc, const mzt_ipc_state *s, const mzt_entity_link *d, const char *cursor) {
    if (d->key[0])
        return mzt_ipc_ext_catalogue_detail_ex(ipc, d->service, d->item, d->key, d->kind, cursor);
    if (s->ext_search_active_query[0])
        return mzt_ipc_ext_catalogue_search(ipc, s->ext_search_active_query, cursor);
    return mzt_ipc_ext_catalogue_browse(ipc, s->ext_destination, cursor);
}

bool mzt_catalogue_refresh(mzt_catalogue_cache *cache, mzt_ipc *ipc, mzt_ipc_state *s) {
    cache->refreshing = true;
    bool ok = request(ipc, s, &cache->detail, NULL);
    cache->refreshing = false;
    return ok;
}

void mzt_catalogue_tick(mzt_catalogue_cache *cache, mzt_ipc *ipc, mzt_ipc_state *s,
                        const mzt_paths *paths, double now, bool visible) {
    cache->now = now;
    if (!cache->directory[0] && paths && paths->cache_dir[0] && paths->state_dir[0]) {
        int n = snprintf(cache->directory, sizeof(cache->directory), "%s/umber/catalogue-v1", paths->cache_dir);
        if (n < 0 || (size_t)n >= sizeof(cache->directory)) cache->directory[0] = 0;
        mzt_sha256_hex((const uint8_t *)paths->state_dir, strlen(paths->state_dir), cache->profile);
    }
    bool returning = visible && !cache->visible;
    cache->visible = visible;
    if (!visible || (!s->ext_loading && s->ext_detail_load_failed)) cache->check_through = 0;
    if (!visible || s->conn != MZT_CONN_CONNECTED || !s->ext_route_open || s->ext_loading ||
        s->ext_track_link_pending || !cache->key[0]) return;
    if (cache->staged && strcmp(cache->staged->ext_collection_kind, "finite")) return;
    if (cache->staged && now - cache->checked >= 30000.0) {
        restart_required(cache, s);
    }
    if (cache->staged) {
        if (!s->ext_detail_load_failed && (cache->check_through || now >= cache->next_page) &&
            !request(ipc, s, &cache->detail, cache->staged->ext_next_cursor))
            s->ext_detail_load_failed = true;
        return;
    }
    /* A quiet first page supersedes every live cursor. Unknown listings
     * cannot be walked back to the user's depth without chasing feeds. */
    if (cache->paged && strcmp(s->ext_collection_kind, "finite") && !s->ext_cached) return;
    if (returning && now - cache->checked >= 30000.0) cache->dirty = true;
    if (s->ext_detail_dynamic || s->ext_item_count > ROWS ||
        now - cache->checked < (cache->dirty ? 5000.0 : 180000.0)) return;
    cache->checked = now;
    if (!mzt_catalogue_refresh(cache, ipc, s)) cache->dirty = true;
}

bool mzt_catalogue_prefetch_saved(mzt_catalogue_cache *cache, mzt_ipc_state *s,
                                  const mzt_paths *paths, const char *ext_id,
                                  const char *conn_id, uint64_t generation,
                                  const char *dest) {
    if (!cache || !s || !ext_id || !ext_id[0] || !conn_id || !conn_id[0] || !generation) return false;
    if (s->ext_route_open || s->ext_loading || s->ext_item_count > 0U || s->ext_has_detail_root) return false;
    if (!cache->directory[0] && paths && paths->cache_dir[0] && paths->state_dir[0]) {
        int n = snprintf(cache->directory, sizeof(cache->directory), "%s/umber/catalogue-v1", paths->cache_dir);
        if (n < 0 || (size_t)n >= sizeof(cache->directory)) cache->directory[0] = 0;
        mzt_sha256_hex((const uint8_t *)paths->state_dir, strlen(paths->state_dir), cache->profile);
    }
    if (!cache->directory[0] || !cache->profile[0]) return false;
    const char *dst = (dest && dest[0]) ? dest : "home";
    mzt_catalogue_cache probe = {0};
    memcpy(probe.directory, cache->directory, sizeof(probe.directory));
    memcpy(probe.profile, cache->profile, sizeof(probe.profile));
    memcpy(probe.account, cache->account, sizeof(probe.account));
    probe.generation = generation;
    char gen_s[32];
    snprintf(gen_s, sizeof(gen_s), "%llu", (unsigned long long)generation);
    const char *fields[] = {probe.profile, ext_id, conn_id, gen_s, probe.account,
                            dst, "", "", "", "", ""};
    digest(fields, sizeof(fields) / sizeof(*fields), probe.key);
    if (!probe.key[0]) return false;
    char path[PATH_MAX];
    if (!slot_path(&probe, path, sizeof(path))) return false;
    FILE *file = open_view(path);
    if (!file) return false;
    mzt_ipc_state *view = calloc(1, sizeof(*view));
    bool ok = view && read_view(file, &probe, view);
    fclose(file);
    if (!ok) {
        if (view) {
            free_view(view);
            free(view);
        }
        return false;
    }
    replace(s, view);
    snprintf(s->ext_active_id, sizeof(s->ext_active_id), "%s", ext_id);
    snprintf(s->ext_connection_id, sizeof(s->ext_connection_id), "%s", conn_id);
    snprintf(s->ext_destination, sizeof(s->ext_destination), "%s", dst);
    cache->generation = generation;
    memcpy(cache->key, probe.key, sizeof(cache->key));
    s->state_version++;
    return true;
}
