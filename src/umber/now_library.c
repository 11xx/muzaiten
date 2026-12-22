#define _POSIX_C_SOURCE 200809L
#include "now_library.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mzt_paths.h"
#include <gw_source.h>
#include <umber-shell/plat.h>

typedef struct design {
    mzt_now_design entry;
    usp_editor *original, *editor;
    bool stored, migrated, invalid_material, save_failed;
} design;

typedef struct catalog {
    design entries[GW_STYLES + USP_CATALOG_MAX];
    size_t count;
    bool omitted;
} catalog;

struct mzt_now_library {
    gw_view *view;
    usp_program *preview;
    catalog designs;
    size_t current;
    char root[PATH_MAX], packages[PATH_MAX], exported[PATH_MAX];
    char error[256];
    bool selection_unsaved, fallback;
};

static bool fail(mzt_now_library *lib, const char *reason) {
    size_t size = strlen(reason) + 1;
    if (size > sizeof lib->error) {
        reason = "Cannot load design";
        size = strlen(reason) + 1;
    }
    memcpy(lib->error, reason, size);
    return false;
}

static bool diagnostic(mzt_now_library *lib, const usp_error *error) {
    if (!error->where.line) {
        return fail(lib, error->message[0] ? error->message : "Design not supported");
    }
    int n = snprintf(lib->error, sizeof lib->error, "Line %" PRIu32 ", column %" PRIu32 ". %s", error->where.line,
                     error->where.column, error->message);
    return n < 0 || (size_t)n >= sizeof lib->error ? fail(lib, error->message) : false;
}

static bool package_result(mzt_now_library *lib, usp_package_status status) {
    if (status == USP_PACKAGE_OK) {
        return true;
    }
    if (status == USP_PACKAGE_REJECTED && lib->error[0]) {
        return false;
    }
    return fail(lib, usp_package_message(status));
}

static bool join(char path[PATH_MAX], const char *dir, const char *name, const char *suffix) {
    int n = snprintf(path, PATH_MAX, "%s/%s%s", dir, name, suffix);
    if (!*dir || n < 0 || n >= PATH_MAX) {
        *path = '\0';
        return false;
    }
    return true;
}

static bool directory(const char *path, bool create) {
    struct stat info;
    if (!*path || (create && !mzt_paths_mkdir_p(path, 0700))) {
        return false;
    }
    return !lstat(path, &info) ? S_ISDIR(info.st_mode) : !create && errno == ENOENT;
}

/* Profile input may come from another application. Never block the player
   on pipes or accept a truncated prefix of a file being edited. */
static bool read_text(const char *path, size_t limit, char **out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return errno == ENOENT;
    }
    bool ok = false;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || (uintmax_t)st.st_size > limit) {
        goto done;
    }
    size_t length = (size_t)st.st_size;
    char *text = malloc(length + 1);
    if (!text) {
        goto done;
    }
    size_t used = 0;
    while (used <= length) {
        ssize_t n = read(fd, text + used, length + 1 - used);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            ok = n == 0 && used == length && !memchr(text, 0, used);
            break;
        }
        used += (size_t)n;
    }
    if (ok) {
        text[used] = '\0';
        *out = text;
    } else {
        free(text);
    }
done:
    close(fd);
    return ok;
}

static void release(design *item) {
    usp_editor_close(item->editor);
    usp_editor_close(item->original);
}

static mzt_now_design describe(const usp_manifest *manifest, bool builtin) {
    mzt_now_design entry = {.builtin = builtin};
    memcpy(entry.id, manifest->id, strlen(manifest->id) + 1);
    memcpy(entry.name, manifest->title, strlen(manifest->title) + 1);
    return entry;
}

static size_t lookup(const catalog *list, const char *id) {
    for (size_t i = 0; i < list->count; i++) {
        if (!strcmp(list->entries[i].entry.id, id)) {
            return i;
        }
    }
    return list->count;
}

static bool discover(mzt_now_library *lib, catalog *list) {
    for (size_t i = 0; i < GW_STYLES; i++) {
        list->entries[i].entry = describe(&gw_builtin((gw_style)i)->manifest, true);
    }
    list->count = GW_STYLES;
    if (!directory(lib->root, false) || !lib->packages[0]) {
        return fail(lib, "Design directory unavailable");
    }
    usp_catalog *found = malloc(sizeof *found);
    if (!found) {
        return fail(lib, "Cannot allocate design catalog");
    }
    usp_package_status status = usp_catalog_scan(lib->packages, found);
    if (status == USP_PACKAGE_OK) {
        for (size_t i = 0; i < found->count; i++) {
            const usp_catalog_entry *item = &found->entries[i];
            const usp_manifest *m = &item->manifest;
            if (item->status == USP_PACKAGE_OK && !strcmp(m->surface, "player") && lookup(list, m->id) == list->count) {
                list->entries[list->count++].entry = describe(m, false);
            } else {
                list->omitted = true;
            }
        }
    }
    free(found);
    return status == USP_PACKAGE_MISSING || package_result(lib, status);
}

static usp_editor *open_editor(mzt_now_library *lib, const char *source, size_t size) {
    size_t count;
    const usp_signal *signals = gw_signals(&count);
    usp_error error = {0};
    usp_editor *editor = usp_editor_open(source, size, signals, count, gw_validate, NULL, &error);
    if (!editor) {
        diagnostic(lib, &error);
    }
    return editor;
}

static usp_editor *open_package(mzt_now_library *lib, const usp_package_view *view) {
    if (view->resource_count) {
        fail(lib, "Player designs cannot include image resources");
        return NULL;
    }
    usp_editor *editor = open_editor(lib, view->source, view->source_size);
    if (editor && !usp_manifest_equal(&view->manifest, &usp_editor_program(editor)->manifest)) {
        usp_editor_close(editor);
        fail(lib, "Package metadata disagrees with its source");
        return NULL;
    }
    return editor;
}

static usp_editor *original(mzt_now_library *lib, const mzt_now_design *entry, size_t index) {
    if (entry->builtin) {
        size_t length;
        const char *source = gw_builtin_source((gw_style)index, &length);
        return open_editor(lib, source, length);
    }
    char path[PATH_MAX];
    if (!directory(lib->packages, false) || !join(path, lib->packages, entry->id, ".ushpack")) {
        fail(lib, "Package directory unavailable");
        return NULL;
    }
    usp_package *package = NULL;
    if (!package_result(lib, usp_package_open(path, &package))) {
        return NULL;
    }
    const usp_package_view *view = usp_package_content(package);
    usp_editor *result = NULL;
    if (strcmp(view->manifest.id, entry->id) || strcmp(view->manifest.title, entry->name)) {
        fail(lib, "The package changed. Reload the design catalog");
    } else {
        result = open_package(lib, view);
    }
    usp_package_close(package);
    return result;
}

enum { MATERIAL_SITES = 2 };

typedef struct property {
    const char *name, *sites[MATERIAL_SITES];
    bool sleeve;
} property;

static const property properties[] = {
    {.name = "water", .sites = {"water"}},
    {.name = "reflection", .sites = {"water"}},
    {.name = "caustics", .sites = {"water"}},
    {.name = "amber", .sites = {"play"}},
    {.name = "edge", .sites = {"cover", "queue"}, .sleeve = true},
    {.name = "tint", .sites = {"cover", "queue"}, .sleeve = true},
    {.name = "lens", .sites = {"lens"}},
    {.name = "response", .sites = {"scene"}},
    {.name = "motion", .sites = {"scene"}, .sleeve = true},
};

enum { PROPERTY_COUNT = sizeof properties / sizeof *properties };

static bool migrate(usp_editor *editor, char *text, bool sleeve) {
    const usp_program *program = usp_editor_program(editor);
    bool seen[PROPERTY_COUNT] = {0};
    usp_edit edits[PROPERTY_COUNT * MATERIAL_SITES];
    size_t count = 0;
    char *state = NULL;
    for (char *line = strtok_r(text, "\r\n", &state); line; line = strtok_r(NULL, "\r\n", &state)) {
        if (*line == '#') {
            continue;
        }
        char *value = strchr(line, '=');
        if (!value) {
            return false;
        }
        *value++ = '\0';
        size_t i = 0;
        while (i < PROPERTY_COUNT && strcmp(properties[i].name, line)) {
            ++i;
        }
        char *end;
        long percent = strtol(value, &end, 10);
        if (i == PROPERTY_COUNT || seen[i] || (sleeve && !properties[i].sleeve) || end == value || *end ||
            percent < 0 || percent > 200) {
            return false;
        }
        seen[i] = true;
        const property *prop = &properties[i];
        for (size_t j = 0; j < MATERIAL_SITES && prop->sites[j]; ++j) {
            int site = usp_find_site(program, prop->sites[j]);
            int index = usp_find_param(program, site, prop->name);
            if (index < 0) {
                return false;
            }
            edits[count++] = (usp_edit){
                .site = prop->sites[j],
                .name = prop->name,
                .kind = USP_EDIT_PARAM,
                .param = {.expected = program->params[index].value, .value = (double)percent / 100.0},
            };
        }
    }
    return !count || usp_editor_apply(editor, usp_editor_revision(editor), edits, count, NULL, NULL);
}

static bool load(mzt_now_library *lib, design *out, size_t index, bool defaults_only) {
    design fresh = {.entry = out->entry};
    if (fresh.entry.builtin && !directory(lib->root, false)) {
        defaults_only = true;
    }
    fresh.save_failed = defaults_only;
    fresh.original = original(lib, &fresh.entry, index);
    if (!fresh.original) {
        return false;
    }
    size_t length;
    const char *source = usp_editor_source(fresh.original, &length);
    char path[PATH_MAX];
    char *variant = NULL;
    if (!defaults_only && (!directory(lib->root, false) || !join(path, lib->root, fresh.entry.id, ".ush") ||
                           !read_text(path, USP_PACKAGE_SOURCE_MAX, &variant))) {
        release(&fresh);
        return fail(lib, "Cannot read saved design. Check the .ush file");
    }
    fresh.stored = variant != NULL;
    fresh.editor = variant ? open_editor(lib, variant, strlen(variant)) : open_editor(lib, source, length);
    free(variant);
    if (!fresh.editor) {
        release(&fresh);
        return false;
    }
    const usp_program *base = usp_editor_program(fresh.original);
    const usp_program *work = usp_editor_program(fresh.editor);
    if (!usp_manifest_equal(&base->manifest, &work->manifest) || gw_program_style(base) != gw_program_style(work)) {
        release(&fresh);
        return fail(lib, "Saved design does not match its original");
    }
    if (!defaults_only && !fresh.stored && (index == GW_GLASS || index == GW_SLEEVE)) {
        char *material = NULL;
        if (!join(path, lib->root, fresh.entry.id, ".material") || !read_text(path, 4096, &material)) {
            fresh.invalid_material = true;
        } else if (material) {
            fresh.migrated = migrate(fresh.editor, material, index == GW_SLEEVE);
            fresh.invalid_material = !fresh.migrated;
        }
        free(material);
    }
    release(out);
    *out = fresh;
    return true;
}

static bool compatible(mzt_now_library *lib, const design *item) {
    usp_error error = {0};
    return gw_preflight(lib->view, usp_editor_program(item->editor), &error) || diagnostic(lib, &error);
}
static bool activate(mzt_now_library *lib, const design *item) {
    usp_error error = {0};
    return gw_activate(lib->view, usp_editor_program(item->editor), &error) || diagnostic(lib, &error);
}

static bool same_source(const usp_editor *a, const usp_editor *b) {
    size_t na, nb;
    const char *sa = usp_editor_source(a, &na);
    const char *sb = usp_editor_source(b, &nb);
    return na == nb && !memcmp(sa, sb, na);
}

static bool matches_original(const usp_package_view *view, void *context) {
    const usp_editor *editor = context;
    size_t size;
    const char *source = usp_editor_source(editor, &size);
    return !view->resource_count && usp_manifest_equal(&view->manifest, &usp_editor_program(editor)->manifest) &&
           view->source_size == size && !memcmp(source, view->source, size);
}

static bool package_intact(const mzt_now_library *lib, const design *item) {
    char path[PATH_MAX];
    usp_package *package = NULL;
    if (!directory(lib->packages, false) || !join(path, lib->packages, item->entry.id, ".ushpack") ||
        usp_package_open(path, &package) != USP_PACKAGE_OK) {
        return false;
    }
    bool same = matches_original(usp_package_content(package), item->original);
    usp_package_close(package);
    return same;
}

static bool save(mzt_now_library *lib, design *item) {
    item->save_failed = true;
    if (!item->entry.builtin && !package_intact(lib, item)) {
        return fail(lib, "Package missing or changed. Export edits as a variant");
    }
    char path[PATH_MAX];
    if (!directory(lib->root, true) || !join(path, lib->root, item->entry.id, ".ush")) {
        return fail(lib, "Cannot write the design directory");
    }
    usp_error error = {0};
    if (!usp_editor_save(item->editor, path, !item->stored, &error)) {
        return diagnostic(lib, &error);
    }
    item->save_failed = false;
    item->stored = true;
    item->migrated = false;
    item->invalid_material = false;
    return true;
}

static void remember(mzt_now_library *lib) {
    char path[PATH_MAX];
    const char *id = mzt_now_library_id(lib);
    lib->selection_unsaved = !directory(lib->root, true) || !join(path, lib->root, "selected", "") ||
                             ush_file_write_atomic(path, id, strlen(id)) != USH_OK;
    if (lib->selection_unsaved) {
        fail(lib, "Design active. Cannot save the selection");
    }
}

static bool choose(mzt_now_library *lib, size_t index, bool persist) {
    if (index >= lib->designs.count) {
        return fail(lib, "Design unavailable");
    }
    design *item = &lib->designs.entries[index];
    if (!item->editor && !load(lib, item, index, false)) {
        return false;
    }
    if (!compatible(lib, item) || !activate(lib, item)) {
        return false;
    }
    lib->current = index;
    if (persist) {
        lib->fallback = false;
        remember(lib);
    }
    if (item->migrated) {
        save(lib, item);
    }
    if (item->invalid_material) {
        fail(lib, "Unreadable .material file. Using the built-in design");
    }
    return true;
}

mzt_now_library *mzt_now_library_create(gw_view *view, const mzt_paths *paths) {
    if (!view || !paths || (unsigned)gw_current_style(view) >= GW_STYLES) {
        return NULL;
    }
    mzt_now_library *lib = calloc(1, sizeof *lib);
    if (!lib) {
        return NULL;
    }
    lib->view = view;
    size_t fallback = (size_t)gw_current_style(view);
    join(lib->root, paths->config_dir, "now-playing", "");
    join(lib->packages, lib->root, "packages", "");
    if (!discover(lib, &lib->designs)) {
        lib->designs.omitted = true;
    }
    char path[PATH_MAX];
    char *id = NULL;
    bool readable = directory(lib->root, false) && join(path, lib->root, "selected", "") &&
                    read_text(path, USP_NAME - 1, &id);
    lib->fallback = !readable;
    if (readable && id) {
        size_t index = lookup(&lib->designs, id);
        free(id);
        if (choose(lib, index, false)) {
            return lib;
        }
        lib->fallback = true;
    }
    if (choose(lib, fallback, false)) {
        return lib;
    }
    /* A broken profile must still leave a usable factory design. Its first
       save is create-only so an unreadable override cannot be overwritten. */
    design *item = &lib->designs.entries[fallback];
    if (!load(lib, item, fallback, true) || !activate(lib, item)) {
        mzt_now_library_destroy(lib);
        return NULL;
    }
    lib->current = fallback;
    lib->fallback = true;
    return lib;
}

void mzt_now_library_destroy(mzt_now_library *lib) {
    if (lib) {
        for (size_t i = 0; i < lib->designs.count; i++) {
            release(&lib->designs.entries[i]);
        }
        free(lib->preview);
        free(lib);
    }
}

size_t mzt_now_library_count(const mzt_now_library *lib) {
    return lib->designs.count;
}

const mzt_now_design *mzt_now_library_entry(const mzt_now_library *lib, size_t index) {
    return index < lib->designs.count ? &lib->designs.entries[index].entry : NULL;
}

size_t mzt_now_library_current(const mzt_now_library *lib) {
    return lib->current;
}

const char *mzt_now_library_name(const mzt_now_library *lib) {
    return lib->designs.entries[lib->current].entry.name;
}

const char *mzt_now_library_id(const mzt_now_library *lib) {
    return lib->designs.entries[lib->current].entry.id;
}

usp_editor *mzt_now_library_editor(mzt_now_library *lib) {
    return lib->designs.entries[lib->current].editor;
}

const usp_editor *mzt_now_library_defaults_editor(const mzt_now_library *lib) {
    return lib->designs.entries[lib->current].original;
}

static bool ready(mzt_now_library *lib) {
    lib->error[0] = '\0';
    return !usp_editor_pending(mzt_now_library_editor(lib)) || fail(lib, "Finish the current edit first");
}

bool mzt_now_library_select(mzt_now_library *lib, size_t index) {
    return ready(lib) && choose(lib, index, true);
}

bool mzt_now_library_select_builtin(mzt_now_library *lib, gw_style style) {
    if ((unsigned)style >= GW_STYLES) {
        return fail(lib, "Unknown built-in design");
    }
    return mzt_now_library_select(lib, (size_t)style);
}

bool mzt_now_library_select_id(mzt_now_library *lib, const char *id) {
    return id ? mzt_now_library_select(lib, lookup(&lib->designs, id)) : fail(lib, "Missing design ID");
}

bool mzt_now_library_next(mzt_now_library *lib) {
    if (!ready(lib)) {
        return false;
    }
    for (size_t step = 1; step < lib->designs.count; ++step) {
        size_t index = (lib->current + step) % lib->designs.count;
        lib->error[0] = '\0';
        if (choose(lib, index, true)) {
            return true;
        }
    }
    return false;
}

const usp_program *mzt_now_library_preview(mzt_now_library *lib, size_t index) {
    if (index >= lib->designs.count) {
        return NULL;
    }
    design *item = &lib->designs.entries[index];
    if (item->editor) {
        return usp_editor_program(item->editor);
    }
    if (!lib->preview) {
        lib->preview = malloc(sizeof *lib->preview);
        if (!lib->preview) {
            return NULL;
        }
    }
    char error[sizeof lib->error];
    memcpy(error, lib->error, sizeof error);
    design fresh = {.entry = item->entry};
    bool ok = load(lib, &fresh, index, false);
    if (ok) {
        *lib->preview = *usp_editor_program(fresh.editor);
        release(&fresh);
    }
    memcpy(lib->error, error, sizeof lib->error);
    return ok ? lib->preview : NULL;
}

bool mzt_now_library_publish(mzt_now_library *lib, bool persist) {
    design *item = &lib->designs.entries[lib->current];
    if (!persist) {
        lib->error[0] = '\0';
        return activate(lib, item);
    }
    return ready(lib) && activate(lib, item) && save(lib, item);
}

static bool unsaved(const design *item) {
    return item->editor && (usp_editor_dirty(item->editor) || usp_editor_pending(item->editor));
}

static bool refresh(mzt_now_library *lib, catalog *next) {
    catalog *old = &lib->designs;
    size_t current = lookup(next, mzt_now_library_id(lib));
    if (current == next->count) {
        return fail(lib, "Active package missing or invalid. Keeping the current design");
    }
    for (size_t i = 0; i < old->count; ++i) {
        const design *item = &old->entries[i];
        if (unsaved(item) && (i == lib->current || lookup(next, item->entry.id) == next->count)) {
            return fail(lib, "Unsaved edits. Save or undo before reloading");
        }
    }
    design *candidate = &next->entries[current];
    if (!load(lib, candidate, current, false)) {
        return false;
    }
    if (old->entries[lib->current].stored && !candidate->stored) {
        release(candidate);
        return fail(lib, "Saved design missing. Keeping the current design");
    }
    if (!compatible(lib, candidate) || !activate(lib, candidate)) {
        release(candidate);
        return false;
    }
    for (size_t i = 0; i < old->count; ++i) {
        design *item = &old->entries[i];
        size_t j = lookup(next, item->entry.id);
        if (i == lib->current && !candidate->migrated && same_source(item->editor, candidate->editor) &&
            same_source(item->original, candidate->original)) {
            usp_editor_close(candidate->editor);
            candidate->editor = item->editor;
            item->editor = NULL;
        }
        if (i != lib->current && j < next->count && item->editor &&
            (item->entry.builtin || unsaved(item) || package_intact(lib, item))) {
            next->entries[j] = *item;
        } else {
            release(item);
        }
    }
    lib->designs = *next;
    lib->current = current;
    if (candidate->migrated) {
        save(lib, &lib->designs.entries[current]);
    }
    return true;
}

bool mzt_now_library_reload(mzt_now_library *lib) {
    if (!ready(lib)) {
        return false;
    }
    catalog *next = calloc(1, sizeof *next);
    if (!next) {
        return fail(lib, "Cannot allocate design catalog");
    }
    bool ok = discover(lib, next) && refresh(lib, next);
    free(next);
    return ok;
}

const char *mzt_now_library_error(const mzt_now_library *lib) {
    return lib->error;
}

const char *mzt_now_library_notice(const mzt_now_library *lib) {
    if (lib->fallback) {
        return "Saved design unavailable. Select a design to replace the saved choice.";
    }
    return lib->designs.omitted ? "Some packages were skipped. Check their format and IDs, then reload." : "";
}

const char *mzt_now_library_status(const mzt_now_library *lib) {
    const design *item = &lib->designs.entries[lib->current];
    if (usp_editor_pending(item->editor)) {
        return "Preview";
    }
    if (usp_editor_dirty(item->editor)) {
        return "Unsaved edits";
    }
    if (item->save_failed) {
        return "Check saved file";
    }
    if (item->invalid_material) {
        return "Invalid .material";
    }
    if (lib->selection_unsaved) {
        return "Selection not saved";
    }
    if (item->stored) {
        return "Saved";
    }
    return item->entry.builtin ? "Built-in" : "Installed";
}

static bool validate_package(const usp_package_view *view, void *context) {
    usp_editor *editor = open_package(context, view);
    if (!editor) {
        return false;
    }
    usp_editor_close(editor);
    return true;
}

char *mzt_now_library_splice_metadata(const char *source, size_t size,
                                      usp_span id_span, const char *new_id,
                                      usp_span title_span, const char *new_title,
                                      size_t *out_size) {
    if (!source || !new_id || !new_title || !out_size) {
        return NULL;
    }
    *out_size = 0;
    if (id_span.offset > size || id_span.length > size - id_span.offset ||
        title_span.offset > size || title_span.length > size - title_span.offset) {
        return NULL;
    }
    size_t id_size = strlen(new_id);
    size_t title_size = strlen(new_title);
    usp_span first = id_span, second = title_span;
    const char *first_rep = new_id, *second_rep = new_title;
    size_t first_rep_len = id_size, second_rep_len = title_size;
    if (title_span.offset < id_span.offset) {
        first = title_span;
        second = id_span;
        first_rep = new_title;
        second_rep = new_id;
        first_rep_len = title_size;
        second_rep_len = id_size;
    }
    size_t first_end = first.offset + first.length;
    size_t second_end = second.offset + second.length;
    if (first_end > second.offset) {
        return NULL;
    }
    size_t removed = first.length + second.length;
    size_t added = first_rep_len + second_rep_len;
    if (removed > size || added > USP_PACKAGE_SOURCE_MAX ||
        size - removed > USP_PACKAGE_SOURCE_MAX - added) {
        return NULL;
    }
    size_t total = size - removed + added;
    char *text = malloc(total ? total : 1U);
    if (!text) {
        return NULL;
    }
    size_t offset = first.offset;
    memcpy(text, source, offset);
    memcpy(text + offset, first_rep, first_rep_len);
    offset += first_rep_len;
    size_t between = second.offset - first_end;
    memcpy(text + offset, source + first_end, between);
    offset += between;
    memcpy(text + offset, second_rep, second_rep_len);
    memcpy(text + offset + second_rep_len, source + second_end, size - second_end);
    *out_size = total;
    return text;
}

/* Replace just the two metadata spans, keeping comments, layout, numeric
   literals and expression source byte-for-byte. */
static bool variant(mzt_now_library *lib, usp_package **out) {
    const usp_editor *editor = mzt_now_library_editor(lib);
    const usp_map *map = usp_editor_map(editor);
    size_t size;
    const char *source = usp_editor_source(editor, &size);
    const usp_manifest *base = &usp_editor_program(editor)->manifest;
    usp_package_view view = {.manifest = *base};
    usp_manifest *copy = &view.manifest;
    int n = snprintf(copy->id, sizeof copy->id, "mix_%016" PRIx64, map->hash);
    if (n < 0 || (size_t)n >= sizeof copy->id || !strcmp(copy->id, base->id)) {
        return fail(lib, "Cannot create distinct design ID");
    }

    size_t keep = strlen(base->title);
    if (keep > USP_PACKAGE_TITLE_MAX - 9) {
        keep = USP_PACKAGE_TITLE_MAX - 9;
        while (keep > 0 && ((unsigned char)base->title[keep] & 0xc0) == 0x80) {
            --keep;
        }
    }
    n = snprintf(copy->title, sizeof copy->title, "%.*s (%06" PRIx64 ")", (int)keep, base->title,
                 map->hash & UINT64_C(0xffffff));
    if (n < 0 || (size_t)n >= sizeof copy->title) {
        return fail(lib, "Cannot create variant title");
    }
    char *text = mzt_now_library_splice_metadata(source, size, map->id, copy->id,
                                                 map->title, copy->title, &view.source_size);
    if (!text) {
        return fail(lib, "Cannot build variant source from design metadata spans");
    }
    view.source = text;
    usp_package_status status = usp_package_pack(&view, out);
    free(text);
    return package_result(lib, status);
}

bool mzt_now_library_export(mzt_now_library *lib, const char *path) {
    usp_package *package = NULL;
    if (!ready(lib) || !variant(lib, &package)) {
        return false;
    }
    char destination[PATH_MAX];
    if (!path) {
        const char *id = usp_package_content(package)->manifest.id;
        char exports[PATH_MAX];
        if (!directory(lib->root, true) || !join(exports, lib->root, "exports", "") || !directory(exports, true) ||
            !join(destination, exports, id, ".ushpack")) {
            usp_package_close(package);
            return fail(lib, "Cannot create export in the design directory");
        }
        path = destination;
    }
    if (strlen(path) >= sizeof lib->exported) {
        usp_package_close(package);
        return fail(lib, "Export path too long");
    }
    usp_package_status status = usp_package_export(path, package, NULL, validate_package, lib);
    /* The default path derives from the design. Reuse the same bytes without
       overwriting a changed file or relaxing explicit create-only exports. */
    if (status == USP_PACKAGE_CONFLICT && path == destination) {
        usp_package *prior = NULL;
        if (usp_package_open(path, &prior) == USP_PACKAGE_OK) {
            size_t old_size, new_size;
            const unsigned char *a = usp_package_bytes(prior, &old_size);
            const unsigned char *b = usp_package_bytes(package, &new_size);
            if (old_size == new_size && !memcmp(a, b, new_size)) {
                status = USP_PACKAGE_OK;
            }
            usp_package_close(prior);
        }
    }
    usp_package_close(package);
    if (!package_result(lib, status)) {
        return false;
    }
    memmove(lib->exported, path, strlen(path) + 1);
    return true;
}

const char *mzt_now_library_export_path(const mzt_now_library *lib) {
    return lib->exported;
}

static bool install(mzt_now_library *lib, const usp_package *package) {
    const usp_package_view *view = usp_package_content(package);
    const char *id = view->manifest.id;
    catalog *list = &lib->designs;
    if (lookup(list, id) != list->count) {
        return fail(lib, "Design ID already in use. Export a new variant");
    }
    if (list->count == GW_STYLES + USP_CATALOG_MAX) {
        return fail(lib, "Design catalog full");
    }
    char path[PATH_MAX];
    struct stat info;
    if (!directory(lib->root, true) || !join(path, lib->root, id, ".ush")) {
        return fail(lib, "Design directory unavailable");
    }
    if (!lstat(path, &info) || errno != ENOENT) {
        return fail(lib, "Saved edits exist for this ID. Preserve them before importing");
    }

    design fresh = {.entry = describe(&view->manifest, false)};
    fresh.original = open_package(lib, view);
    if (!fresh.original) {
        return false;
    }
    fresh.editor = open_editor(lib, view->source, view->source_size);
    if (!fresh.editor || !compatible(lib, &fresh) || !directory(lib->packages, true)) {
        release(&fresh);
        return lib->error[0] ? false : fail(lib, "Cannot create the package directory");
    }
    usp_package_status status = usp_package_install(lib->packages, package, NULL, matches_original, fresh.original);
    if (!package_result(lib, status)) {
        release(&fresh);
        return false;
    }

    size_t index = GW_STYLES;
    while (index < list->count && strcmp(list->entries[index].entry.id, id) < 0) {
        ++index;
    }
    memmove(list->entries + index + 1, list->entries + index, (list->count - index) * sizeof *list->entries);
    list->entries[index] = fresh;
    ++list->count;
    if (lib->current >= index) {
        ++lib->current;
    }
    if (!choose(lib, index, true)) {
        return fail(lib, "Package installed. Previous design kept because activation failed");
    }
    return true;
}

bool mzt_now_library_import(mzt_now_library *lib, const char *path) {
    usp_package *package = NULL;
    if (!ready(lib) || !package_result(lib, usp_package_open(path, &package))) {
        return false;
    }
    bool ok = install(lib, package);
    usp_package_close(package);
    return ok;
}
