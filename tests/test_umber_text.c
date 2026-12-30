/* The text pool behind the desktop's rows: sharing, sweeping and long or binary contents. */
#undef NDEBUG
#include "mzt_text.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void sharing(void) {
    mzt_text_pool *pool = mzt_text_pool_create();
    assert(pool != NULL);
    char name[] = "Paper Lanterns";
    const char *first = mzt_text(pool, name);
    assert(first != name && !strcmp(first, name));
    const size_t held = mzt_text_pool_size(pool);
    assert(mzt_text(pool, name) == first && mzt_textf(pool, "%s %s", "Paper", "Lanterns") == first);
    assert(mzt_text_pool_size(pool) == held);
    name[0] = 'V';
    assert(!strcmp(first, "Paper Lanterns") && mzt_text(pool, name) != first);

    assert(!strcmp(mzt_text(pool, NULL), "") && !strcmp(mzt_text(pool, ""), ""));
    assert(!strcmp(mzt_text(NULL, "no pool"), ""));
    assert(mzt_text_bytes(pool, NULL, 4U) == NULL && mzt_text_bytes(pool, "x", 0U) == NULL);

    const char bytes[] = {'a', 0, 'b', 0, 'c'};
    const char *kept = mzt_text_bytes(pool, bytes, sizeof bytes);
    assert(kept != NULL && !memcmp(kept, bytes, sizeof bytes) && kept[sizeof bytes] == 0);
    assert((uintptr_t)kept % sizeof(uint32_t) == 0U);
    assert(mzt_text_bytes(pool, bytes, 3U) != kept);

    char longer[5001];
    memset(longer, 'p', sizeof longer - 1U);
    longer[sizeof longer - 1U] = 0;
    assert(!strcmp(mzt_textf(pool, "%s", longer), longer));
    mzt_text_pool_free(pool);
    mzt_text_pool_free(NULL);
}

static void sweeping(void) {
    enum { TOTAL = 60000 };
    static const char *text[TOTAL];
    mzt_text_pool *pool = mzt_text_pool_create();
    char title[128];
    for (int i = 0; i < TOTAL; ++i) {
        snprintf(title, sizeof title, "Song %d %080d", i, i);
        text[i] = mzt_text(pool, title);
    }
    assert(mzt_text_pool_due(pool));
    const size_t full = mzt_text_pool_size(pool);

    for (int i = 0; i < TOTAL; i += 10) mzt_text_mark(pool, text[i]);
    mzt_text_mark(pool, "never kept");
    mzt_text_sweep(pool);
    assert(mzt_text_pool_size(pool) < full / 5U && !mzt_text_pool_due(pool));
    for (int i = 0; i < TOTAL; i += 10) {
        snprintf(title, sizeof title, "Song %d %080d", i, i);
        assert(!strcmp(text[i], title) && mzt_text(pool, title) == text[i]);
    }

    /* A mark counts for one sweep. */
    mzt_text_sweep(pool);
    const size_t empty = mzt_text_pool_size(pool);
    assert(!strcmp(mzt_text(pool, "after"), "after") && mzt_text_pool_size(pool) > empty);
    mzt_text_pool_free(pool);
}

int main(void) {
    sharing();
    sweeping();
    puts("test_umber_text: PASS");
    return 0;
}
