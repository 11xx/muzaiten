#ifndef MZT_UI_CATALOGUE_CACHE_H
#define MZT_UI_CATALOGUE_CACHE_H

#include "ipc.h"

/* Only the current request and an in-progress refresh live in memory. */
typedef struct mzt_catalogue_cache {
    char directory[PATH_MAX], profile[65], account[128], key[65];
    uint64_t generation;
    mzt_entity_link detail;
    mzt_ipc_state *staged;
    struct display_item *saved;
    double now, checked, next_page;
    size_t check_through;
    bool visible, dirty, paged, accounts_pending, account_ambiguous, refreshing, live_refresh;
} mzt_catalogue_cache;

static inline bool mzt_catalogue_saved_row(const mzt_ipc_state *s, size_t row) {
    return s && row < s->ext_item_count && (s->ext_cached || s->ext_item_count - row <= s->ext_saved_tail);
}

void mzt_catalogue_reset(mzt_catalogue_cache *cache, mzt_ipc_state *s);
void mzt_catalogue_reset_route_meta(mzt_catalogue_cache *cache, mzt_ipc_state *s);
void mzt_catalogue_freeze(mzt_ipc_state *s);
void mzt_catalogue_discard(mzt_catalogue_cache *cache);
void mzt_catalogue_begin(mzt_catalogue_cache *cache, mzt_ipc_state *s, const mzt_entity_link *detail);
bool mzt_catalogue_accounts(mzt_catalogue_cache *cache, mzt_ipc_state *s, const mzt_json *accounts);
bool mzt_catalogue_accept(mzt_catalogue_cache *cache, mzt_ipc_state *s, const mzt_json *msg, bool append);
bool mzt_catalogue_refresh(mzt_catalogue_cache *cache, mzt_ipc *ipc, mzt_ipc_state *s);
void mzt_catalogue_publish(mzt_catalogue_cache *cache, mzt_ipc_state *s);
void mzt_catalogue_tick(mzt_catalogue_cache *cache, mzt_ipc *ipc, mzt_ipc_state *s,
                        const mzt_paths *paths, double now, bool visible);
bool mzt_catalogue_prefetch_saved(mzt_catalogue_cache *cache, mzt_ipc_state *s,
                                  const mzt_paths *paths, const char *ext_id,
                                  const char *conn_id, uint64_t generation,
                                  const char *dest);
void mzt_catalogue_identity(const mzt_ext_item *row, char out[65]);

#endif
