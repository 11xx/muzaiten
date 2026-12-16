#if !defined(USP_PACKAGE_MEMORY_ONLY) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <ushpar/package.h>

#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifndef USP_PACKAGE_MEMORY_ONLY
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "text.h"

static_assert(CHAR_BIT == 8, "ushpack uses octets");

struct usp_package {
    usp_package_view view;
    size_t size;
    unsigned char bytes[];
};

static const unsigned char magic[] = {'U', 'S', 'H', 'P', 'A', 'C', 'K', '\n'};

const char *usp_package_message(usp_package_status status) {
    static const char *const messages[] = {
        [USP_PACKAGE_OK] = "ok",
        [USP_PACKAGE_INVALID] = "invalid manifest, source or resource",
        [USP_PACKAGE_LIMIT] = "package or catalog exceeds its limit",
        [USP_PACKAGE_SCHEMA_ERROR] = "unsupported package schema",
        [USP_PACKAGE_CORRUPT] = "damaged package or unrecognized format",
        [USP_PACKAGE_MEMORY] = "out of memory",
        [USP_PACKAGE_IO] = "package or directory I/O failed",
        [USP_PACKAGE_MISSING] = "file or directory missing",
        [USP_PACKAGE_CONFLICT] = "destination exists or changed, reopen before updating",
        [USP_PACKAGE_REJECTED] = "host rejected the package",
        [USP_PACKAGE_DUPLICATE] = "duplicate package id",
        [USP_PACKAGE_MISNAMED] = "filename must match package id",
    };
    static_assert(sizeof messages / sizeof *messages == USP_PACKAGE_MISNAMED + 1, "package messages");
    return (unsigned)status <= USP_PACKAGE_MISNAMED ? messages[status] : "unrecognized package status";
}

static bool valid_text(const char *text, size_t size, bool multiline) {
    return text && size && usp_text_valid_prefix(text, size, multiline) == size;
}

static bool valid_id(const char *id) {
    if (*id < 'a' || *id > 'z') {
        return false;
    }
    for (size_t i = 1; i <= USP_PACKAGE_ID_MAX; ++i) {
        char c = id[i];
        if (!c) {
            return true;
        }
        if ((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '_') {
            return false;
        }
    }
    return false;
}

static const char *capability_at(const usp_manifest *m, size_t index) {
    return index < m->required_count ? m->required[index] : m->preferred[index - m->required_count];
}

static usp_package_status validate_manifest(const usp_manifest *m) {
    if (m->schema != USP_PACKAGE_SCHEMA) {
        return USP_PACKAGE_SCHEMA_ERROR;
    }
    if (m->required_count > USP_PACKAGE_CAP_MAX || m->preferred_count > USP_PACKAGE_CAP_MAX) {
        return USP_PACKAGE_LIMIT;
    }
    const char *end = memchr(m->title, 0, sizeof m->title);
    if (!m->version || !valid_id(m->id) || !valid_id(m->surface) || !end ||
        !valid_text(m->title, (size_t)(end - m->title), false)) {
        return USP_PACKAGE_INVALID;
    }
    for (size_t i = 0; i < m->required_count + m->preferred_count; ++i) {
        const char *name = capability_at(m, i);
        if (!valid_id(name)) {
            return USP_PACKAGE_INVALID;
        }
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(name, capability_at(m, j)) == 0) {
                return USP_PACKAGE_INVALID;
            }
        }
    }
    return USP_PACKAGE_OK;
}

bool usp_manifest_equal(const usp_manifest *a, const usp_manifest *b) {
    if (!a || !b || validate_manifest(a) != USP_PACKAGE_OK || validate_manifest(b) != USP_PACKAGE_OK ||
        a->schema != b->schema || a->version != b->version || strcmp(a->id, b->id) || strcmp(a->surface, b->surface) ||
        strcmp(a->title, b->title) || a->required_count != b->required_count ||
        a->preferred_count != b->preferred_count) {
        return false;
    }
    for (size_t i = 0; i < a->required_count + a->preferred_count; ++i) {
        if (strcmp(capability_at(a, i), capability_at(b, i))) {
            return false;
        }
    }
    return true;
}

static usp_package_status validate_view(const usp_package_view *v) {
    usp_package_status status = validate_manifest(&v->manifest);
    if (status != USP_PACKAGE_OK) {
        return status;
    }
    if (v->resource_count > USP_PACKAGE_RESOURCE_MAX || v->source_size > USP_PACKAGE_SOURCE_MAX) {
        return USP_PACKAGE_LIMIT;
    }
    if (!valid_text(v->source, v->source_size, true)) {
        return USP_PACKAGE_INVALID;
    }
    for (size_t i = 0; i < v->resource_count; ++i) {
        const usp_package_resource *r = &v->resources[i];
        uint64_t pixels = (uint64_t)r->width * r->height;
        if (pixels > USP_PACKAGE_PIXELS_MAX) {
            return USP_PACKAGE_LIMIT;
        }
        if (!valid_id(r->name) || !r->rgba || !pixels || pixels * 4 != r->size) {
            return USP_PACKAGE_INVALID;
        }
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(r->name, v->resources[j].name) == 0) {
                return USP_PACKAGE_INVALID;
            }
        }
    }
    return USP_PACKAGE_OK;
}

static uint32_t checksum(const unsigned char *data, size_t size) {
    static const uint32_t crc_table[] = {
        0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
        0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c,
    };
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        crc = (crc >> 4) ^ crc_table[crc & 15];
        crc = (crc >> 4) ^ crc_table[crc & 15];
    }
    return ~crc;
}

typedef struct writer {
    unsigned char *data;
    size_t used;
} writer;

static void put(writer *w, const void *data, size_t size) {
    if (w->data) {
        memcpy(w->data + w->used, data, size);
    }
    w->used += size;
}

static void put_number(writer *w, uint32_t n) {
    for (unsigned i = 0; i < 4; ++i) {
        unsigned char octet = (unsigned char)(n & 255);
        put(w, &octet, 1);
        n >>= 8;
    }
}

static void put_name(writer *w, const char *name) {
    put(w, name, strlen(name) + 1);
}

static size_t encode(const usp_package_view *v, unsigned char *data) {
    const usp_manifest *m = &v->manifest;
    writer w = {.data = data};
    put(&w, magic, sizeof magic);
    put_number(&w, m->schema);
    put_number(&w, m->version);
    put_name(&w, m->id);
    put_name(&w, m->title);
    put_name(&w, m->surface);
    put_number(&w, (uint32_t)m->required_count);
    put_number(&w, (uint32_t)m->preferred_count);
    for (size_t i = 0; i < m->required_count + m->preferred_count; ++i) {
        put_name(&w, capability_at(m, i));
    }
    put_number(&w, (uint32_t)v->source_size);
    put(&w, v->source, v->source_size);
    put(&w, "", 1);
    put_number(&w, (uint32_t)v->resource_count);
    for (size_t i = 0; i < v->resource_count; ++i) {
        const usp_package_resource *r = &v->resources[i];
        put_name(&w, r->name);
        put_number(&w, r->width);
        put_number(&w, r->height);
        put(&w, r->rgba, r->size);
    }
    put_number(&w, data ? checksum(data, w.used) : 0);
    return w.used;
}

typedef struct reader {
    const unsigned char *data;
    size_t left;
} reader;

static const unsigned char *take(reader *r, size_t size) {
    if (size > r->left) {
        return NULL;
    }
    const unsigned char *p = r->data;
    r->data += size;
    r->left -= size;
    return p;
}

static uint32_t number(const unsigned char *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static bool read_name(reader *r, char *name, size_t capacity) {
    const unsigned char *end = memchr(r->data, 0, r->left < capacity ? r->left : capacity);
    if (!end) {
        return false;
    }
    size_t size = (size_t)(end - r->data) + 1;
    memcpy(name, take(r, size), size);
    return true;
}

static usp_package_status read_manifest(reader *r, usp_manifest *m) {
    const unsigned char *header = take(r, 8);
    if (!header) {
        return USP_PACKAGE_CORRUPT;
    }
    m->schema = number(header);
    m->version = number(header + 4);
    if (m->schema != USP_PACKAGE_SCHEMA) {
        return USP_PACKAGE_SCHEMA_ERROR;
    }
    if (!read_name(r, m->id, sizeof m->id) || !read_name(r, m->title, sizeof m->title) ||
        !read_name(r, m->surface, sizeof m->surface)) {
        return USP_PACKAGE_CORRUPT;
    }
    const unsigned char *counts = take(r, 8);
    if (!counts) {
        return USP_PACKAGE_CORRUPT;
    }
    m->required_count = number(counts);
    m->preferred_count = number(counts + 4);
    if (m->required_count > USP_PACKAGE_CAP_MAX || m->preferred_count > USP_PACKAGE_CAP_MAX) {
        return USP_PACKAGE_LIMIT;
    }
    for (size_t i = 0; i < m->required_count; ++i) {
        if (!read_name(r, m->required[i], sizeof m->required[i])) {
            return USP_PACKAGE_CORRUPT;
        }
    }
    for (size_t i = 0; i < m->preferred_count; ++i) {
        if (!read_name(r, m->preferred[i], sizeof m->preferred[i])) {
            return USP_PACKAGE_CORRUPT;
        }
    }
    return USP_PACKAGE_OK;
}

static usp_package_status decode(usp_package *package) {
    usp_package_view *v = &package->view;
    const unsigned char *data = package->bytes;
    if (package->size < sizeof magic + 4 || memcmp(data, magic, sizeof magic) ||
        checksum(data, package->size - 4) != number(data + package->size - 4)) {
        return USP_PACKAGE_CORRUPT;
    }
    reader r = {
        .data = data + sizeof magic,
        .left = package->size - sizeof magic - 4,
    };
    usp_package_status status = read_manifest(&r, &v->manifest);
    if (status != USP_PACKAGE_OK) {
        return status;
    }
    const unsigned char *length = take(&r, 4);
    if (!length) {
        return USP_PACKAGE_CORRUPT;
    }
    v->source_size = number(length);
    if (v->source_size > USP_PACKAGE_SOURCE_MAX) {
        return USP_PACKAGE_LIMIT;
    }
    v->source = (const char *)take(&r, v->source_size + 1);
    const unsigned char *count = take(&r, 4);
    if (!v->source || v->source[v->source_size] || !count) {
        return USP_PACKAGE_CORRUPT;
    }
    v->resource_count = number(count);
    if (v->resource_count > USP_PACKAGE_RESOURCE_MAX) {
        return USP_PACKAGE_LIMIT;
    }
    for (size_t i = 0; i < v->resource_count; ++i) {
        usp_package_resource *resource = &v->resources[i];
        if (!read_name(&r, resource->name, sizeof resource->name)) {
            return USP_PACKAGE_CORRUPT;
        }
        const unsigned char *dimensions = take(&r, 8);
        if (!dimensions) {
            return USP_PACKAGE_CORRUPT;
        }
        resource->width = number(dimensions);
        resource->height = number(dimensions + 4);
        uint64_t pixels = (uint64_t)resource->width * resource->height;
        if (pixels > USP_PACKAGE_PIXELS_MAX) {
            return USP_PACKAGE_LIMIT;
        }
        resource->size = (size_t)pixels * 4;
        resource->rgba = take(&r, resource->size);
        if (!resource->rgba) {
            return USP_PACKAGE_CORRUPT;
        }
    }
    return r.left ? USP_PACKAGE_CORRUPT : validate_view(v);
}

static usp_package *allocate_package(size_t size) {
    usp_package *package = malloc(sizeof *package + size);
    if (package) {
        package->size = size;
        package->view = (usp_package_view){0};
    }
    return package;
}

static usp_package_status publish(usp_package *package, usp_package **out) {
    usp_package_status status = decode(package);
    if (status != USP_PACKAGE_OK) {
        free(package);
        return status;
    }
    *out = package;
    return USP_PACKAGE_OK;
}

usp_package_status usp_package_pack(const usp_package_view *view, usp_package **out) {
    if (!view || !out) {
        return USP_PACKAGE_INVALID;
    }
    usp_package_status status = validate_view(view);
    if (status != USP_PACKAGE_OK) {
        return status;
    }
    size_t size = encode(view, NULL);
    if (size > USP_PACKAGE_SIZE_MAX) {
        return USP_PACKAGE_LIMIT;
    }
    usp_package *package = allocate_package(size);
    if (!package) {
        return USP_PACKAGE_MEMORY;
    }
    encode(view, package->bytes);
    return publish(package, out);
}

usp_package_status usp_package_unpack(const void *bytes, size_t size, usp_package **out) {
    if (!bytes || !out) {
        return USP_PACKAGE_INVALID;
    }
    if (size > USP_PACKAGE_SIZE_MAX) {
        return USP_PACKAGE_LIMIT;
    }
    usp_package *package = allocate_package(size);
    if (!package) {
        return USP_PACKAGE_MEMORY;
    }
    if (size) {
        memcpy(package->bytes, bytes, size);
    }
    return publish(package, out);
}

void usp_package_close(usp_package *package) {
    free(package);
}

const usp_package_view *usp_package_content(const usp_package *package) {
    return &package->view;
}

const unsigned char *usp_package_bytes(const usp_package *package, size_t *size) {
    *size = package->size;
    return package->bytes;
}

#ifndef USP_PACKAGE_MEMORY_ONLY
static const char suffix[] = ".ushpack";

static usp_package_status file_error(void) {
    return errno == ENOENT ? USP_PACKAGE_MISSING : USP_PACKAGE_IO;
}

static usp_package_status read_file(int fd, usp_package **out) {
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0) {
        return USP_PACKAGE_IO;
    }
    if (info.st_size > USP_PACKAGE_SIZE_MAX) {
        return USP_PACKAGE_LIMIT;
    }
    usp_package *package = allocate_package((size_t)info.st_size);
    if (!package) {
        return USP_PACKAGE_MEMORY;
    }
    size_t offset = 0;
    while (offset < package->size) {
        ssize_t n = read(fd, package->bytes + offset, package->size - offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            free(package);
            return USP_PACKAGE_IO;
        }
        offset += (size_t)n;
    }
    unsigned char extra;
    if (read(fd, &extra, 1) != 0) {
        free(package);
        return USP_PACKAGE_IO;
    }
    return publish(package, out);
}

static usp_package_status open_at(int directory, const char *filename, usp_package **out) {
    struct stat info;
    if (fstatat(directory, filename, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        return file_error();
    }
    if (!S_ISREG(info.st_mode)) {
        return USP_PACKAGE_INVALID;
    }
    int fd = openat(directory, filename, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return file_error();
    }
    usp_package_status status = read_file(fd, out);
    close(fd);
    return status;
}

usp_package_status usp_package_open(const char *path, usp_package **out) {
    if (!path || !*path || !out) {
        return USP_PACKAGE_INVALID;
    }
    return open_at(AT_FDCWD, path, out);
}

static bool has_suffix(const char *filename) {
    size_t size = strlen(filename);
    return size >= sizeof suffix - 1 && strcmp(filename + size - (sizeof suffix - 1), suffix) == 0;
}

static void filename_for(const char *id, char *name) {
    size_t size = strlen(id);
    memcpy(name, id, size);
    memcpy(name + size, suffix, sizeof suffix);
}

static int compare_entries(const void *a, const void *b) {
    const usp_catalog_entry *first = a;
    const usp_catalog_entry *second = b;
    int cmp = strcmp(first->manifest.id, second->manifest.id);
    return cmp ? cmp : strcmp(first->filename, second->filename);
}

static usp_package_status add_entry(int directory, const char *filename, usp_catalog *catalog) {
    if (catalog->count == USP_CATALOG_MAX || strlen(filename) >= sizeof catalog->entries[0].filename) {
        return USP_PACKAGE_LIMIT;
    }
    usp_catalog_entry *entry = &catalog->entries[catalog->count++];
    memcpy(entry->filename, filename, strlen(filename) + 1);
    usp_package *package = NULL;
    entry->status = open_at(directory, filename, &package);
    if (entry->status == USP_PACKAGE_MEMORY) {
        return entry->status;
    }
    if (entry->status == USP_PACKAGE_OK) {
        entry->manifest = package->view.manifest;
        char name[USP_PACKAGE_ID_MAX + sizeof suffix];
        filename_for(entry->manifest.id, name);
        if (strcmp(filename, name) != 0) {
            entry->status = USP_PACKAGE_MISNAMED;
        }
        usp_package_close(package);
    }
    return USP_PACKAGE_OK;
}

static usp_package_status scan(int directory, usp_catalog *catalog) {
    int fd = fcntl(directory, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        return USP_PACKAGE_IO;
    }
    DIR *stream = fdopendir(fd);
    if (!stream) {
        close(fd);
        return USP_PACKAGE_IO;
    }
    usp_package_status status = USP_PACKAGE_OK;
    while (status == USP_PACKAGE_OK) {
        errno = 0;
        const struct dirent *entry = readdir(stream);
        if (!entry) {
            if (errno) {
                status = USP_PACKAGE_IO;
            }
            break;
        }
        if (has_suffix(entry->d_name)) {
            status = add_entry(directory, entry->d_name, catalog);
        }
    }
    if (closedir(stream) < 0 || status != USP_PACKAGE_OK) {
        return status == USP_PACKAGE_OK ? USP_PACKAGE_IO : status;
    }
    qsort(catalog->entries, catalog->count, sizeof catalog->entries[0], compare_entries);
    for (size_t i = 1; i < catalog->count; ++i) {
        usp_catalog_entry *entry = &catalog->entries[i];
        usp_catalog_entry *prev = &catalog->entries[i - 1];
        if (entry->manifest.id[0] && strcmp(entry->manifest.id, prev->manifest.id) == 0) {
            entry->status = USP_PACKAGE_DUPLICATE;
            prev->status = USP_PACKAGE_DUPLICATE;
        }
    }
    return USP_PACKAGE_OK;
}

static usp_package_status open_directory(const char *path, int mode, int *out) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return file_error();
    }
    if (flock(fd, mode) != 0) {
        close(fd);
        return USP_PACKAGE_IO;
    }
    *out = fd;
    return USP_PACKAGE_OK;
}

usp_package_status usp_catalog_scan(const char *directory, usp_catalog *out) {
    if (!directory || !*directory || !out) {
        return USP_PACKAGE_INVALID;
    }
    int fd;
    usp_package_status status = open_directory(directory, LOCK_SH, &fd);
    if (status != USP_PACKAGE_OK) {
        return status;
    }
    usp_catalog *catalog = calloc(1, sizeof *catalog);
    status = catalog ? scan(fd, catalog) : USP_PACKAGE_MEMORY;
    if (status == USP_PACKAGE_OK) {
        *out = *catalog;
    }
    free(catalog);
    close(fd);
    return status;
}

static usp_package_status check_catalog(int directory, const char *id, const char *filename) {
    usp_catalog *catalog = calloc(1, sizeof *catalog);
    if (!catalog) {
        return USP_PACKAGE_MEMORY;
    }
    usp_package_status status = scan(directory, catalog);
    if (status == USP_PACKAGE_OK) {
        bool present = false;
        for (size_t i = 0; i < catalog->count; ++i) {
            const usp_catalog_entry *entry = &catalog->entries[i];
            if (strcmp(filename, entry->filename) == 0) {
                present = true;
            } else if (strcmp(id, entry->manifest.id) == 0) {
                status = USP_PACKAGE_DUPLICATE;
                break;
            } else if (entry->status == USP_PACKAGE_IO || entry->status == USP_PACKAGE_MISSING) {
                status = USP_PACKAGE_IO;
                break;
            }
        }
        if (status == USP_PACKAGE_OK && !present && catalog->count == USP_CATALOG_MAX) {
            status = USP_PACKAGE_LIMIT;
        }
    }
    free(catalog);
    return status;
}

static usp_package_status check_target(int directory, const char *filename, const usp_package *expected) {
    if (!expected) {
        struct stat info;
        if (fstatat(directory, filename, &info, AT_SYMLINK_NOFOLLOW) == 0) {
            return USP_PACKAGE_CONFLICT;
        }
        return errno == ENOENT ? USP_PACKAGE_OK : USP_PACKAGE_IO;
    }
    usp_package *current = NULL;
    usp_package_status status = open_at(directory, filename, &current);
    if (status == USP_PACKAGE_MEMORY || status == USP_PACKAGE_IO) {
        return status;
    }
    bool same = current && current->size == expected->size && !memcmp(current->bytes, expected->bytes, current->size);
    usp_package_close(current);
    return same ? USP_PACKAGE_OK : USP_PACKAGE_CONFLICT;
}

enum { TEMP_NAME_SIZE = 64 };

static int create_temp(int directory, char *temp) {
    for (int i = 0; i < 64; ++i) {
        int length = snprintf(temp, TEMP_NAME_SIZE, ".ushpack-%ld-%d.tmp", (long)getpid(), i);
        if (length < 0 || length >= TEMP_NAME_SIZE) {
            return -1;
        }
        int fd = openat(directory, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0 || errno != EEXIST) {
            return fd;
        }
    }
    return -1;
}

static bool write_file(int fd, const usp_package *package) {
    size_t offset = 0;
    while (offset < package->size) {
        ssize_t n = write(fd, package->bytes + offset, package->size - offset);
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

static usp_package_status commit(int directory, const char *name, const usp_package *package,
                                 const usp_package *expected) {
    char temp[TEMP_NAME_SIZE];
    int fd = create_temp(directory, temp);
    if (fd < 0) {
        return USP_PACKAGE_IO;
    }
    bool written = write_file(fd, package);
    usp_package_status status = USP_PACKAGE_IO;
    if (close(fd) == 0 && written) {
        if (expected) {
            status = check_target(directory, name, expected);
            if (status == USP_PACKAGE_OK && renameat(directory, temp, directory, name) < 0) {
                status = USP_PACKAGE_IO;
            }
        } else if (linkat(directory, temp, directory, name, 0) == 0) {
            status = USP_PACKAGE_OK;
        } else if (errno == EEXIST) {
            status = USP_PACKAGE_CONFLICT;
        }
    }
    if (!expected || status != USP_PACKAGE_OK) {
        unlinkat(directory, temp, 0);
    }
    if (status == USP_PACKAGE_OK) {
        /* Publication has already committed even if the filesystem cannot sync directories. */
        fsync(directory);
    }
    return status;
}

static usp_package_status save(const char *directory, const char *name, const usp_package *package,
                               const usp_package *expected, bool install) {
    const usp_manifest *manifest = &package->view.manifest;
    if (expected && (strcmp(expected->view.manifest.id, manifest->id) ||
                     strcmp(expected->view.manifest.surface, manifest->surface))) {
        return USP_PACKAGE_CONFLICT;
    }
    int fd;
    usp_package_status status = open_directory(directory, LOCK_EX, &fd);
    if (status != USP_PACKAGE_OK) {
        return status;
    }
    if (install) {
        status = check_catalog(fd, manifest->id, name);
    }
    if (status == USP_PACKAGE_OK) {
        status = check_target(fd, name, expected);
    }
    if (status == USP_PACKAGE_OK) {
        status = commit(fd, name, package, expected);
    }
    close(fd);
    return status;
}

usp_package_status usp_package_install(const char *directory, const usp_package *package, const usp_package *expected,
                                       usp_package_validate validate, void *context) {
    if (!directory || !*directory || !package || !validate) {
        return USP_PACKAGE_INVALID;
    }
    if (!validate(&package->view, context)) {
        return USP_PACKAGE_REJECTED;
    }
    char name[USP_PACKAGE_ID_MAX + sizeof suffix];
    filename_for(package->view.manifest.id, name);
    return save(directory, name, package, expected, true);
}

usp_package_status usp_package_export(const char *path, const usp_package *package, const usp_package *expected,
                                      usp_package_validate validate, void *context) {
    if (!path || !package || !validate) {
        return USP_PACKAGE_INVALID;
    }
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    if (!has_suffix(name) || strlen(name) == sizeof suffix - 1) {
        return USP_PACKAGE_INVALID;
    }
    if (!validate(&package->view, context)) {
        return USP_PACKAGE_REJECTED;
    }
    if (!slash) {
        return save(".", name, package, expected, false);
    }
    char *parent = strndup(path, slash == path ? 1 : (size_t)(slash - path));
    if (!parent) {
        return USP_PACKAGE_MEMORY;
    }
    usp_package_status status = save(parent, name, package, expected, false);
    free(parent);
    return status;
}
#endif
