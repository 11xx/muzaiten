#ifndef MUZAITEN_TEXT_H
#define MUZAITEN_TEXT_H

#include <stdbool.h>
#include <stddef.h>

/* Shared, read-only text for rows.
 *
 * A pool keeps one copy of each distinct string. The strings it returns stay in
 * place until a sweep finds them unmarked, so a row that holds them can be
 * copied, moved and compared by value.
 *
 * A pool belongs to one owner on one thread. The owner marks every string it
 * still holds and then sweeps, at a moment when nobody keeps a borrowed one. */
typedef struct mzt_text_pool mzt_text_pool;

mzt_text_pool *mzt_text_pool_create(void);
void mzt_text_pool_free(mzt_text_pool *pool);

/* An empty string, NULL and a failed allocation all give "", never NULL. */
const char *mzt_text(mzt_text_pool *pool, const char *text);
/* For contents that may hold NUL bytes. The copy is aligned for uint32_t and a
 * NUL byte follows it. NULL when there is nothing to keep or no memory. */
const char *mzt_text_bytes(mzt_text_pool *pool, const void *bytes, size_t size);
const char *mzt_textf(mzt_text_pool *pool, const char *format, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* Memory held, tables included. */
size_t mzt_text_pool_size(const mzt_text_pool *pool);

/* True once the pool has doubled since the last sweep. */
bool mzt_text_pool_due(const mzt_text_pool *pool);
void mzt_text_mark(mzt_text_pool *pool, const char *text);
void mzt_text_mark_bytes(mzt_text_pool *pool, const void *bytes, size_t size);
void mzt_text_sweep(mzt_text_pool *pool);

#endif
