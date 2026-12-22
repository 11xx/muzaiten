#ifndef MZT_NOW_LIBRARY_H
#define MZT_NOW_LIBRARY_H

#include <stdbool.h>
#include <stddef.h>

#include <glasswave.h>
#include <ushpar/edit.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One library per player window. The view outlives the library. Calls run on
   the window thread. Reacquire borrowed entries, strings and editors after a
   change to the library. Built-ins occupy indices [0, GW_STYLES) in style
   order. Installed designs follow in ID order. Use IDs across catalog changes.
   Destroy accepts NULL. */
typedef struct mzt_paths mzt_paths;
typedef struct mzt_now_library mzt_now_library;
typedef struct mzt_now_design {
    char id[USP_NAME];
    char name[USP_PACKAGE_TITLE_MAX + 1];
    bool builtin;
} mzt_now_design;

mzt_now_library *mzt_now_library_create(gw_view *view, const mzt_paths *paths);
void mzt_now_library_destroy(mzt_now_library *lib);
size_t mzt_now_library_count(const mzt_now_library *lib);
const mzt_now_design *mzt_now_library_entry(const mzt_now_library *lib, size_t index);
size_t mzt_now_library_current(const mzt_now_library *lib);
const char *mzt_now_library_name(const mzt_now_library *lib);
const char *mzt_now_library_id(const mzt_now_library *lib);
bool mzt_now_library_select(mzt_now_library *lib, size_t index);
bool mzt_now_library_select_builtin(mzt_now_library *lib, gw_style style);
bool mzt_now_library_select_id(mzt_now_library *lib, const char *id);
bool mzt_now_library_next(mzt_now_library *lib);

/* The preview is borrowed until the next preview or mutation. It leaves
   selection, diagnostics and profile intact. NULL means unavailable. */
const usp_program *mzt_now_library_preview(mzt_now_library *lib, size_t index);

/* Reload rescans packages and reads the current design from disk. A failed
   validation or an unsaved edit preserves the working design and history. */
bool mzt_now_library_reload(mzt_now_library *lib);
usp_editor *mzt_now_library_editor(mzt_now_library *lib);
const usp_editor *mzt_now_library_defaults_editor(const mzt_now_library *lib);

/* Publish previews with persist=false. A failed save keeps the committed edit
   active in this window. */
bool mzt_now_library_publish(mzt_now_library *lib, bool persist);

/* Export creates a distinct variant. NULL chooses a path in the profile's
   export directory and accepts a byte-identical prior export there. Explicit
   destinations must be new. Import validates, installs and selects. */
bool mzt_now_library_export(mzt_now_library *lib, const char *path);
const char *mzt_now_library_export_path(const mzt_now_library *lib);
bool mzt_now_library_import(mzt_now_library *lib, const char *path);
const char *mzt_now_library_error(const mzt_now_library *lib);
const char *mzt_now_library_notice(const mzt_now_library *lib);
const char *mzt_now_library_status(const mzt_now_library *lib);

/* Splices replacement id and title strings into source for the two spans,
   validating ordering, non-overlap, and bounds. Returns a malloc'd buffer. */
char *mzt_now_library_splice_metadata(const char *source, size_t size,
                                      usp_span id_span, const char *new_id,
                                      usp_span title_span, const char *new_title,
                                      size_t *out_size);

#ifdef __cplusplus
}
#endif
#endif
