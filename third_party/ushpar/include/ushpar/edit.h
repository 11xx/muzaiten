#ifndef USP_EDIT_H
#define USP_EDIT_H

#include <ushpar/program.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Editors own copies of the source and signal schema. A validator and its context
   live until close and must not reenter the editor. Serialize calls per editor.
   Inputs are borrowed for the call. Returned views live until mutation or close.
   Optional errors receive diagnostics on failure. Close accepts NULL. Identifiers
   are NUL-terminated. Source and expression lengths count bytes excluding NUL. */
enum { USP_EDIT_HISTORY = 32, USP_EDIT_MAX = USP_PARAMS + USP_BINDINGS };

typedef struct usp_editor usp_editor;
typedef bool (*usp_edit_validate)(const usp_program *program, void *context, usp_error *error);

typedef enum usp_edit_kind {
    USP_EDIT_PARAM,
    USP_EDIT_BINDING,
} usp_edit_kind;

typedef struct usp_param_edit {
    double expected, value;
} usp_param_edit;

typedef struct usp_binding_edit {
    const char *expected, *value;
    size_t expected_length, length;
} usp_binding_edit;

typedef struct usp_edit {
    const char *site, *name;
    usp_edit_kind kind;
    union {
        usp_param_edit param;
        usp_binding_edit binding;
    };
} usp_edit;

usp_editor *usp_editor_open(const char *source, size_t length, const usp_signal *signal_specs, size_t signal_count,
                            usp_edit_validate validate, void *context, usp_error *error);
void usp_editor_close(usp_editor *editor);

/* Views include a pending preview. Revision and dirty state track committed source. */
const char *usp_editor_source(const usp_editor *editor, size_t *length);
const usp_program *usp_editor_program(const usp_editor *editor);
const usp_map *usp_editor_map(const usp_editor *editor);
uint64_t usp_editor_revision(const usp_editor *editor);
bool usp_editor_dirty(const usp_editor *editor);
bool usp_editor_pending(const usp_editor *editor);

/* Preview always targets the committed source. NULL base requires an exact revision.
   For an explicit rebase pass a separate, committed editor holding that revision.
   A failed preview leaves any previous preview visible. */
bool usp_editor_preview(usp_editor *editor, uint64_t revision, const usp_edit *edits, size_t count,
                        const usp_editor *base, usp_error *error);
bool usp_editor_commit(usp_editor *editor, usp_error *error);
void usp_editor_cancel(usp_editor *editor);

/* Apply, undo, redo and save require no pending preview. */
bool usp_editor_apply(usp_editor *editor, uint64_t revision, const usp_edit *edits, size_t count,
                      const usp_editor *base, usp_error *error);
/* Validate a history entry against a live host snapshot before moving it
   between stacks. A rejected candidate leaves both stacks intact. */
typedef enum usp_history_direction { USP_HISTORY_UNDO, USP_HISTORY_REDO } usp_history_direction;
bool usp_editor_restore(usp_editor *editor, usp_history_direction direction, usp_edit_validate check, void *context,
                        usp_error *error);
bool usp_editor_undo(usp_editor *editor, usp_error *error);
bool usp_editor_redo(usp_editor *editor, usp_error *error);

/* Create refuses existing files. An update requires the exact source bytes from
   open or the last successful save at the caller-selected destination. */
bool usp_editor_save(usp_editor *editor, const char *path, bool create_only, usp_error *error);

#ifdef __cplusplus
}
#endif

#endif
