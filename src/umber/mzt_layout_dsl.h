#ifndef MUZAITEN_MZT_LAYOUT_DSL_H
#define MUZAITEN_MZT_LAYOUT_DSL_H

#include "layout_config.h"

#include <stdbool.h>
#include <stddef.h>

/* Strictly declarative 2-space indented .layout DSL parser.
 * Rejects tabs, odd indentation, jumping more than 1 nesting level, and
 * non-declarative syntax (braces, parens, expressions) with file:line errors. */
bool mzt_layout_dsl_parse(mzt_layout_config *cfg, const char *src, size_t len,
                          const char *source_name, char *err, size_t err_cap);

/* Deterministic canonical .layout DSL serializer (round-trips identically). */
enum { MZT_LAYOUT_DSL_CAP = 32768 };

/* Stable byte representation used to identify built-in workspace bases. */
size_t mzt_layout_dsl_format_builtin_base(const mzt_layout_config *cfg, char *out, size_t cap);
size_t mzt_layout_dsl_format(const mzt_layout_config *cfg, char *out, size_t cap);

/* Loads a .layout DSL file (or legacy JSON if file content starts with '{'). */
bool mzt_layout_dsl_load_file(mzt_layout_config *cfg, const char *path,
                              char *err, size_t err_cap);

/* Atomically writes canonical .layout DSL via temp file + rename. */
bool mzt_layout_dsl_save_file(const mzt_layout_config *cfg, const char *path,
                              char *err, size_t err_cap);

/* Helper for atomic temp+rename file publication in the same directory. */
bool mzt_atomic_write_file(const char *path, const void *data, size_t len,
                           char *err, size_t err_cap);

#endif
