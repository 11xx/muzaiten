#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "extension growth line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static unsigned long long comparisons;

/* Counts the comparisons of the linked desktop objects. */
int strcmp(const char *a, const char *b) {
    const volatile unsigned char *x = (const volatile unsigned char *)a, *y = (const volatile unsigned char *)b;
    ++comparisons;
    while (*x != 0U && *x == *y) {
        ++x;
        ++y;
    }
    return (int)*x - (int)*y;
}

static mzt_ui *ui;
static mzt_ipc_state *st;

/* Rows repeat in groups, and some have no key at all. */
static void fill(size_t count, size_t distinct) {
    free(st->ext_items);
    st->ext_items = calloc(count, sizeof(*st->ext_items));
    CHECK(st->ext_items);
    for (size_t i = 0U; i < count; ++i) {
        mzt_ext_item *it = &st->ext_items[i];
        snprintf(it->service, sizeof(it->service), "svc");
        snprintf(it->title, sizeof(it->title), "Song %zu", i % distinct);
        if (i % 7U != 3U) snprintf(it->key, sizeof(it->key), "song-%zu", (i * 13U) % distinct);
    }
}

static void show(size_t count) {
    st->ext_item_count = count;
    ++st->ext_items_rev;
    mzt_ext_sync_selection(ui, st);
}

int main(void) {
    ui = calloc(1U, sizeof(*ui));
    st = calloc(1U, sizeof(*st));
    CHECK(ui && st && ush_selection_open(&ui->ext_sel) == USH_OK);
    st->ext_content_id = 1ULL;

    /* A selection stays on its row among repeated songs when a page is added. */
    fill(600U, 50U);
    show(500U);
    CHECK(ush_selection_click(ui->ext_sel, 73U, 500U, USH_MOD_NONE) == USH_OK);
    CHECK(ush_selection_click(ui->ext_sel, 473U, 500U, USH_MOD_CTRL) == USH_OK);
    show(600U);
    CHECK(ush_selection_count(ui->ext_sel) == 2U && ush_selection_contains(ui->ext_sel, 73U) &&
          ush_selection_contains(ui->ext_sel, 473U));

    /* The work for one more page follows the length of the list. */
    fill(4100U, 4100U);
    st->ext_content_id = 2ULL;
    show(4000U);
    comparisons = 0ULL;
    show(4100U);
    if (comparisons > 20ULL * 4100ULL) {
        fprintf(stderr, "one more page of a list with 4000 songs took %llu comparisons\n", comparisons);
        abort();
    }

    free(ui->ext_item_keys);
    ush_selection_close(ui->ext_sel);
    free(st->ext_items);
    free(st);
    free(ui);
    return 0;
}
