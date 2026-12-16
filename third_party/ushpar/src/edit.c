#define _POSIX_C_SOURCE 200809L
#include <ushpar/edit.h>

#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ushpar/compiler.h>

typedef struct source {
    char *bytes;
    size_t length;
} source;

typedef struct document {
    source text;
    usp_program program;
    usp_map map;
} document;

typedef struct history {
    source entries[USP_EDIT_HISTORY];
    size_t count;
} history;

struct usp_editor {
    document *current, *preview;
    source saved;
    history undo, redo;
    usp_edit_validate validate;
    void *context;
};

static bool fail_at(usp_error *error, usp_span where, const char *message) {
    if (error) {
        *error = (usp_error){.where = where};
        size_t length = strlen(message);
        if (length >= sizeof error->message) {
            message = "Edit failed";
        }
        memcpy(error->message, message, strlen(message) + 1);
    }
    return false;
}

static bool fail(usp_error *error, const char *message) {
    return fail_at(error, (usp_span){0}, message);
}

static bool same_number(double a, double b) {
    return a == b && (a != 0 || signbit(a) == signbit(b));
}

static bool same_text(source a, source b) {
    return a.length == b.length && !memcmp(a.bytes, b.bytes, a.length);
}

static source copy_source(const char *bytes, size_t length) {
    char *copy = malloc(length + 1);
    if (copy) {
        memcpy(copy, bytes, length);
        copy[length] = '\0';
    }
    return (source){.bytes = copy, .length = length};
}

static bool validated(const document *doc, usp_edit_validate validate, void *context, usp_error *error) {
    usp_error reason = {0};
    if (!validate || validate(&doc->program, context, &reason)) {
        return true;
    }
    if (!reason.message[0]) {
        return fail_at(error, reason.where, "Host rejected the document");
    }
    if (error) {
        *error = reason;
    }
    return false;
}

static bool accepted(const usp_editor *editor, const document *doc, usp_error *error) {
    return validated(doc, editor->validate, editor->context, error);
}

static document *compile(source text, const usp_signal *signals, size_t count, usp_error *error) {
    document *doc = malloc(sizeof *doc);
    if (!doc) {
        fail(error, "Cannot allocate document");
        return NULL;
    }
    if (!usp_compile(text.bytes, text.length, signals, count, &doc->program, &doc->map, error)) {
        free(doc);
        return NULL;
    }
    doc->text = text;
    return doc;
}

static void discard(document *doc) {
    if (doc) {
        free(doc->text.bytes);
        free(doc);
    }
}

static void clear(history *stack) {
    while (stack->count) {
        free(stack->entries[--stack->count].bytes);
    }
}

static void push(history *stack, source text) {
    if (stack->count == USP_EDIT_HISTORY) {
        free(stack->entries[0].bytes);
        --stack->count;
        memmove(stack->entries, stack->entries + 1, stack->count * sizeof *stack->entries);
    }
    stack->entries[stack->count++] = text;
}

usp_editor *usp_editor_open(const char *bytes, size_t length, const usp_signal *signals, size_t signal_count,
                            usp_edit_validate validate, void *context, usp_error *error) {
    if (!bytes || !length || length > USP_PACKAGE_SOURCE_MAX) {
        fail(error, "Missing or oversized source");
        return NULL;
    }
    usp_editor *editor = calloc(1, sizeof *editor);
    if (!editor) {
        fail(error, "Cannot allocate editor");
        return NULL;
    }
    editor->validate = validate;
    editor->context = context;
    source text = copy_source(bytes, length);
    editor->saved = copy_source(bytes, length);
    if (!text.bytes || !editor->saved.bytes) {
        fail(error, "Cannot allocate source snapshot");
    } else {
        editor->current = compile(text, signals, signal_count, error);
    }
    if (!editor->current) {
        free(text.bytes);
        usp_editor_close(editor);
        return NULL;
    }
    if (!accepted(editor, editor->current, error)) {
        usp_editor_close(editor);
        return NULL;
    }
    return editor;
}

void usp_editor_close(usp_editor *editor) {
    if (editor) {
        clear(&editor->undo);
        clear(&editor->redo);
        discard(editor->preview);
        discard(editor->current);
        free(editor->saved.bytes);
        free(editor);
    }
}

static const document *visible(const usp_editor *editor) {
    return editor->preview ? editor->preview : editor->current;
}

const char *usp_editor_source(const usp_editor *editor, size_t *length) {
    source text = visible(editor)->text;
    if (length) {
        *length = text.length;
    }
    return text.bytes;
}

const usp_program *usp_editor_program(const usp_editor *editor) {
    return &visible(editor)->program;
}

const usp_map *usp_editor_map(const usp_editor *editor) {
    return &visible(editor)->map;
}

uint64_t usp_editor_revision(const usp_editor *editor) {
    return editor->current->map.hash;
}

bool usp_editor_dirty(const usp_editor *editor) {
    return !same_text(editor->current->text, editor->saved);
}

bool usp_editor_pending(const usp_editor *editor) {
    return editor->preview != NULL;
}

static bool same_schema(const usp_program *a, const usp_program *b) {
    const usp_manifest *x = &a->manifest;
    const usp_manifest *y = &b->manifest;
    if (x->schema != y->schema || x->version != y->version || strcmp(x->id, y->id) || strcmp(x->surface, y->surface) ||
        x->required_count != y->required_count || x->preferred_count != y->preferred_count ||
        a->signal_count != b->signal_count || a->site_count != b->site_count || a->param_count != b->param_count ||
        a->binding_count != b->binding_count) {
        return false;
    }
    for (size_t i = 0; i < x->required_count; ++i) {
        if (strcmp(x->required[i], y->required[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < x->preferred_count; ++i) {
        if (strcmp(x->preferred[i], y->preferred[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < a->signal_count; ++i) {
        if (strcmp(a->signal_specs[i].name, b->signal_specs[i].name) ||
            a->signal_specs[i].type != b->signal_specs[i].type) {
            return false;
        }
    }
    for (size_t i = 0; i < a->site_count; ++i) {
        if (strcmp(a->sites[i].name, b->sites[i].name) || strcmp(a->sites[i].kind, b->sites[i].kind)) {
            return false;
        }
    }
    for (size_t i = 0; i < a->param_count; ++i) {
        const usp_param *p = &a->params[i];
        const usp_param *q = &b->params[i];
        if (p->site != q->site || strcmp(p->name, q->name) || !same_number(p->minimum, q->minimum) ||
            !same_number(p->maximum, q->maximum)) {
            return false;
        }
    }
    for (size_t i = 0; i < a->binding_count; ++i) {
        if (a->bindings[i].site != b->bindings[i].site || strcmp(a->bindings[i].name, b->bindings[i].name)) {
            return false;
        }
    }
    return true;
}

typedef struct targets {
    bool params[USP_PARAMS], bindings[USP_BINDINGS];
} targets;

static bool uses_target(const usp_program *program, size_t binding, const targets *edited) {
    const usp_expr *expr = &program->bindings[binding].expr;
    for (size_t i = 0; i < expr->dep_count; ++i) {
        size_t input = expr->deps[i];
        if (input >= program->signal_count && edited->params[input - program->signal_count]) {
            return true;
        }
    }
    return false;
}

static bool inputs_match(const usp_program *base, const usp_program *current, const usp_expr *expr) {
    for (size_t i = 0; i < expr->dep_count; ++i) {
        size_t input = expr->deps[i];
        if (input >= base->signal_count) {
            size_t index = input - base->signal_count;
            if (!same_number(base->params[index].value, current->params[index].value)) {
                return false;
            }
        }
    }
    return true;
}

static bool compatible(const document *base, const document *current, const document *next, const targets *edited,
                       usp_error *error) {
    const usp_program *a = &base->program;
    const usp_program *b = &current->program;
    for (size_t i = 0; i < b->param_count; ++i) {
        if (edited->params[i] && !same_number(a->params[i].value, b->params[i].value)) {
            return fail_at(error, current->map.params[i], "Rebase conflict: parameter changed");
        }
    }
    for (size_t i = 0; i < b->binding_count; ++i) {
        if (!edited->bindings[i] && !uses_target(a, i, edited) && !uses_target(b, i, edited)) {
            continue;
        }
        usp_span old = base->map.bindings[i];
        usp_span now = current->map.bindings[i];
        if (old.length != now.length ||
            memcmp(base->text.bytes + old.offset, current->text.bytes + now.offset, old.length) ||
            !inputs_match(a, b, &b->bindings[i].expr) || !inputs_match(a, b, &next->program.bindings[i].expr)) {
            return fail_at(error, now, "Rebase conflict: binding or input changed");
        }
    }
    return true;
}

typedef struct replacement {
    usp_span span;
    size_t length;
    const char *text;
    char number[DBL_DECIMAL_DIG + 16];
} replacement;

static bool format_number(replacement *item, double value) {
    locale_t numeric = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (!numeric) {
        return false;
    }
    locale_t old = uselocale(numeric);
    bool ok = false;
    if (old) {
        for (int precision = 6; precision <= DBL_DECIMAL_DIG; ++precision) {
            int n = snprintf(item->number, sizeof item->number, "%.*g", precision, value);
            if (n <= 0 || (size_t)n >= sizeof item->number) {
                break;
            }
            if (strtod(item->number, NULL) == value) {
                item->length = (size_t)n;
                ok = true;
                break;
            }
        }
        uselocale(old);
    }
    freelocale(numeric);
    return ok;
}

static bool prepare_param(const document *doc, int site, const usp_edit *edit, targets *edited, replacement *item,
                          usp_error *error) {
    int index = usp_find_param(&doc->program, site, edit->name);
    if (index < 0) {
        return fail(error, "Unknown parameter. Bindings require an expression edit.");
    }
    item->span = doc->map.params[index];
    if (edited->params[index]) {
        return fail_at(error, item->span, "Duplicate parameter edit");
    }
    edited->params[index] = true;
    const usp_param *param = &doc->program.params[index];
    if (!same_number(param->value, edit->param.expected)) {
        return fail_at(error, item->span, "Edit conflict: expected a different parameter value");
    }
    double value = edit->param.value;
    if (!isfinite(value) || value < param->minimum || value > param->maximum) {
        return fail_at(error, item->span, "Expected a finite value within the parameter bounds");
    }
    if (same_number(value, param->value)) {
        item->text = doc->text.bytes + item->span.offset;
        item->length = item->span.length;
        return true;
    }
    return format_number(item, value) || fail_at(error, item->span, "Cannot represent parameter as a decimal");
}

static bool prepare_binding(const document *doc, int site, const usp_edit *edit, targets *edited, replacement *item,
                            usp_error *error) {
    int index = usp_find_binding(&doc->program, site, edit->name);
    if (index < 0) {
        return fail(error, "Unknown binding");
    }
    item->span = doc->map.bindings[index];
    if (edited->bindings[index]) {
        return fail_at(error, item->span, "Duplicate expression edit");
    }
    edited->bindings[index] = true;
    if (!edit->binding.expected || edit->binding.expected_length != item->span.length ||
        memcmp(doc->text.bytes + item->span.offset, edit->binding.expected, item->span.length)) {
        return fail_at(error, item->span, "Edit conflict: expected a different expression");
    }
    item->text = edit->binding.value;
    item->length = edit->binding.length;
    if (!item->text || !item->length || item->length > USP_EXPR_MAX_SOURCE || memchr(item->text, '\r', item->length) ||
        memchr(item->text, '\n', item->length)) {
        return fail_at(error, item->span, "Expected one nonempty expression");
    }
    return true;
}

static int by_offset(const void *left, const void *right) {
    const replacement *a = left;
    const replacement *b = right;
    return (a->span.offset > b->span.offset) - (a->span.offset < b->span.offset);
}

static bool prepare(const document *doc, const usp_edit *edit, targets *edited, replacement *item, usp_error *error) {
    int site = usp_find_site(&doc->program, edit->site);
    if (site < 0) {
        return fail(error, "Unknown site");
    }
    switch (edit->kind) {
    case USP_EDIT_PARAM:
        return prepare_param(doc, site, edit, edited, item, error);
    case USP_EDIT_BINDING:
        return prepare_binding(doc, site, edit, edited, item, error);
    }
    return fail(error, "Unknown edit kind");
}

static bool build_source(const document *doc, const usp_edit *edits, size_t count, targets *edited, source *out,
                         usp_error *error) {
    replacement *items = calloc(count, sizeof *items);
    if (!items) {
        return fail(error, "Cannot allocate edits");
    }

    size_t length = doc->text.length;
    for (size_t i = 0; i < count; ++i) {
        if (!prepare(doc, &edits[i], edited, &items[i], error)) {
            free(items);
            return false;
        }
        length = length - items[i].span.length + items[i].length;
    }
    if (length > USP_PACKAGE_SOURCE_MAX) {
        free(items);
        return fail(error, "Edited source exceeds capacity");
    }
    char *bytes = malloc(length + 1);
    if (!bytes) {
        free(items);
        return fail(error, "Cannot allocate edited source");
    }

    qsort(items, count, sizeof *items, by_offset);
    size_t from = 0;
    size_t to = 0;
    for (size_t i = 0; i < count; ++i) {
        const replacement *item = &items[i];
        size_t keep = item->span.offset - from;
        memcpy(bytes + to, doc->text.bytes + from, keep);
        to += keep;
        memcpy(bytes + to, item->text ? item->text : item->number, item->length);
        to += item->length;
        from = item->span.offset + item->span.length;
    }
    memcpy(bytes + to, doc->text.bytes + from, doc->text.length - from + 1);
    free(items);
    *out = (source){.bytes = bytes, .length = length};
    return true;
}

static bool applied_exactly(const document *doc, const usp_edit *edits, size_t count, usp_error *error) {
    for (size_t i = 0; i < count; ++i) {
        const usp_edit *edit = &edits[i];
        int site = usp_find_site(&doc->program, edit->site);
        if (edit->kind == USP_EDIT_PARAM) {
            int index = usp_find_param(&doc->program, site, edit->name);
            if (index < 0 || !same_number(doc->program.params[index].value, edit->param.value)) {
                return fail(error, "Parameter lost precision");
            }
        } else {
            int index = usp_find_binding(&doc->program, site, edit->name);
            if (index < 0 || doc->map.bindings[index].length != edit->binding.length) {
                return fail(error, "Expected a trimmed expression without a comment");
            }
        }
    }
    return true;
}

bool usp_editor_preview(usp_editor *editor, uint64_t revision, const usp_edit *edits, size_t count,
                        const usp_editor *base, usp_error *error) {
    if (!editor || !edits || !count || count > USP_EDIT_MAX) {
        return fail(error, "Expected a nonempty, bounded edit list");
    }
    const document *doc = editor->current;
    const usp_program *program = &doc->program;
    if (base && (base == editor || base->preview || !same_schema(&base->current->program, program))) {
        return fail(error, "Rebase requires a separate committed document with matching schema");
    }
    if (revision != (base ? usp_editor_revision(base) : doc->map.hash)) {
        return fail(error, "Edit conflict: source revision changed");
    }
    targets edited = {0};
    source text = {0};
    if (!build_source(doc, edits, count, &edited, &text, error)) {
        return false;
    }
    document *next = compile(text, program->signal_specs, program->signal_count, error);
    if (!next) {
        free(text.bytes);
        return false;
    }
    if (!applied_exactly(next, edits, count, error) ||
        (base && !compatible(base->current, doc, next, &edited, error)) || !accepted(editor, next, error)) {
        discard(next);
        return false;
    }
    discard(editor->preview);
    editor->preview = next;
    return true;
}

void usp_editor_cancel(usp_editor *editor) {
    discard(editor->preview);
    editor->preview = NULL;
}

static void publish(usp_editor *editor) {
    if (same_text(editor->current->text, editor->preview->text)) {
        usp_editor_cancel(editor);
        return;
    }
    clear(&editor->redo);
    push(&editor->undo, editor->current->text);
    free(editor->current);
    editor->current = editor->preview;
    editor->preview = NULL;
}

bool usp_editor_commit(usp_editor *editor, usp_error *error) {
    if (!editor || !editor->preview) {
        return fail(error, "No pending preview");
    }
    if (!accepted(editor, editor->preview, error)) {
        return false;
    }
    publish(editor);
    return true;
}

static bool ready(const usp_editor *editor, usp_error *error) {
    return (editor && !editor->preview) || fail(error, "Expected an open editor without a pending preview");
}

bool usp_editor_apply(usp_editor *editor, uint64_t revision, const usp_edit *edits, size_t count,
                      const usp_editor *base, usp_error *error) {
    if (!ready(editor, error) || !usp_editor_preview(editor, revision, edits, count, base, error)) {
        return false;
    }
    publish(editor);
    return true;
}

bool usp_editor_restore(usp_editor *editor, usp_history_direction direction, usp_edit_validate check, void *context,
                        usp_error *error) {
    if (!ready(editor, error)) {
        return false;
    }
    if (direction != USP_HISTORY_UNDO && direction != USP_HISTORY_REDO) {
        return fail(error, "Invalid history direction");
    }
    history *from = direction == USP_HISTORY_UNDO ? &editor->undo : &editor->redo;
    history *to = direction == USP_HISTORY_UNDO ? &editor->redo : &editor->undo;
    if (!from->count) {
        return fail(error, "History is empty");
    }
    const usp_program *program = &editor->current->program;
    source text = from->entries[from->count - 1];
    document *next = compile(text, program->signal_specs, program->signal_count, error);
    if (!next || !accepted(editor, next, error) || !validated(next, check, context, error)) {
        free(next);
        return false;
    }
    --from->count;
    push(to, editor->current->text);
    free(editor->current);
    editor->current = next;
    return true;
}

bool usp_editor_undo(usp_editor *editor, usp_error *error) {
    return usp_editor_restore(editor, USP_HISTORY_UNDO, NULL, NULL, error);
}

bool usp_editor_redo(usp_editor *editor, usp_error *error) {
    return usp_editor_restore(editor, USP_HISTORY_REDO, NULL, NULL, error);
}

static bool matches_file(int fd, source expected) {
    struct stat info;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_size != (off_t)expected.length) {
        return false;
    }
    char buffer[8192];
    size_t offset = 0;
    while (offset < expected.length) {
        ssize_t n = read(fd, buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0 || (size_t)n > expected.length - offset || memcmp(buffer, expected.bytes + offset, (size_t)n)) {
            return false;
        }
        offset += (size_t)n;
    }
    return read(fd, buffer, 1) == 0;
}

static bool matches_snapshot(int dir, const char *name, source expected) {
    struct stat info;
    if (fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) || !S_ISREG(info.st_mode)) {
        return false;
    }
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) {
        return false;
    }
    bool same = matches_file(fd, expected);
    close(fd);
    return same;
}

static bool write_source(int fd, source text) {
    size_t offset = 0;
    while (offset < text.length) {
        ssize_t n = write(fd, text.bytes + offset, text.length - offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        offset += (size_t)n;
    }
    return fsync(fd) == 0;
}

enum { TEMP_SIZE = 64 };

static int temporary_file(int dir, const char *name, char temp[TEMP_SIZE]) {
    for (unsigned i = 0; i < 64; ++i) {
        int n = snprintf(temp, TEMP_SIZE, ".ushpar-%ld-%u.tmp", (long)getpid(), i);
        if (n <= 0 || n >= TEMP_SIZE) {
            return -1;
        }
        if (!strcmp(name, temp)) {
            continue;
        }
        int fd = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0 || errno != EEXIST) {
            return fd;
        }
    }
    return -1;
}

static bool save_source(int dir, const char *name, source text, const source *expected, usp_error *error) {
    if (flock(dir, LOCK_EX | LOCK_NB)) {
        return fail(error, "Cannot lock destination directory");
    }
    char temp[TEMP_SIZE];
    int fd = temporary_file(dir, name, temp);
    if (fd < 0) {
        return fail(error, "Cannot create temporary source file");
    }
    bool ok = write_source(fd, text);
    if (close(fd) || !ok) {
        ok = fail(error, "Cannot write temporary source file");
    } else if (!expected) {
        if (linkat(dir, temp, dir, name, 0)) {
            ok = fail(error, errno == EEXIST ? "Save conflict: file already exists" : "Cannot create destination");
        }
    } else if (!matches_snapshot(dir, name, *expected)) {
        ok = fail(error, "Save conflict: destination missing, unreadable or changed");
    } else if (renameat(dir, temp, dir, name)) {
        ok = fail(error, "Cannot replace destination");
    }
    if (!expected || !ok) {
        unlinkat(dir, temp, 0);
    }
    if (ok) {
        /* Publication is irreversible even on filesystems without directory sync. */
        fsync(dir);
    }
    return ok;
}

bool usp_editor_save(usp_editor *editor, const char *path, bool create_only, usp_error *error) {
    if (!ready(editor, error)) {
        return false;
    }
    if (!path || !*path || path[strlen(path) - 1] == '/') {
        return fail(error, "Expected a destination file path");
    }
    if (!accepted(editor, editor->current, error)) {
        return false;
    }
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    char *directory = slash ? strndup(path, (size_t)(slash - path) + 1) : strdup(".");
    if (!directory) {
        return fail(error, "Cannot allocate destination path");
    }
    int dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    free(directory);
    if (dir < 0) {
        return fail(error, "Cannot open destination directory");
    }
    source text = editor->current->text;
    source snapshot = copy_source(text.bytes, text.length);
    bool ok = snapshot.bytes ? save_source(dir, name, text, create_only ? NULL : &editor->saved, error)
                             : fail(error, "Cannot allocate save snapshot");
    close(dir);
    if (!ok) {
        free(snapshot.bytes);
        return false;
    }
    free(editor->saved.bytes);
    editor->saved = snapshot;
    return true;
}
