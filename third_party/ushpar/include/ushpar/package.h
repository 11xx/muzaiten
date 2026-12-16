#ifndef USP_PACKAGE_H
#define USP_PACKAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* All strings are NUL-terminated except input source spans. Outputs remain unchanged
   on failure. Inputs are borrowed for the call. Package views and bytes live until
   close. Readers may share immutable snapshots. Close accepts NULL. File operations
   require an explicit existing directory on a POSIX filesystem. */
enum {
    USP_PACKAGE_SCHEMA = 1,
    USP_PACKAGE_ID_MAX = 40,
    USP_PACKAGE_TITLE_MAX = 120,
    USP_PACKAGE_CAP_MAX = 16,
    USP_PACKAGE_RESOURCE_MAX = 8,
    USP_PACKAGE_SOURCE_MAX = 1024 * 1024,
    USP_PACKAGE_PIXELS_MAX = 65536,
    USP_PACKAGE_SIZE_MAX = 4 * 1024 * 1024,
    USP_CATALOG_MAX = 256,
};

typedef enum usp_package_status {
    USP_PACKAGE_OK = 0,
    USP_PACKAGE_INVALID,
    USP_PACKAGE_LIMIT,
    USP_PACKAGE_SCHEMA_ERROR,
    USP_PACKAGE_CORRUPT,
    USP_PACKAGE_MEMORY,
    USP_PACKAGE_IO,
    USP_PACKAGE_MISSING,
    USP_PACKAGE_CONFLICT,
    USP_PACKAGE_REJECTED,
    USP_PACKAGE_DUPLICATE,
    USP_PACKAGE_MISNAMED,
} usp_package_status;

typedef struct usp_manifest {
    uint32_t schema;
    uint32_t version;
    char id[USP_PACKAGE_ID_MAX + 1];
    char title[USP_PACKAGE_TITLE_MAX + 1];
    char surface[USP_PACKAGE_ID_MAX + 1];
    size_t required_count;
    char required[USP_PACKAGE_CAP_MAX][USP_PACKAGE_ID_MAX + 1];
    size_t preferred_count;
    char preferred[USP_PACKAGE_CAP_MAX][USP_PACKAGE_ID_MAX + 1];
} usp_manifest;

typedef struct usp_package_resource {
    char name[USP_PACKAGE_ID_MAX + 1];
    uint32_t width;
    uint32_t height;
    const unsigned char *rgba;
    size_t size;
} usp_package_resource;

typedef struct usp_package_view {
    usp_manifest manifest;
    const char *source;
    size_t source_size;
    size_t resource_count;
    usp_package_resource resources[USP_PACKAGE_RESOURCE_MAX];
} usp_package_view;

typedef struct usp_package usp_package;
typedef bool (*usp_package_validate)(const usp_package_view *view, void *context);

/* Equality requires valid metadata and preserves capability declaration order. */
bool usp_manifest_equal(const usp_manifest *a, const usp_manifest *b);
const char *usp_package_message(usp_package_status status);
usp_package_status usp_package_pack(const usp_package_view *view, usp_package **out);
usp_package_status usp_package_unpack(const void *bytes, size_t size, usp_package **out);
void usp_package_close(usp_package *package);
const usp_package_view *usp_package_content(const usp_package *package);
const unsigned char *usp_package_bytes(const usp_package *package, size_t *size);

#ifndef USP_PACKAGE_MEMORY_ONLY
usp_package_status usp_package_open(const char *path, usp_package **out);

/* Both writes require validation. NULL expected creates only. Updating requires
   a byte-identical snapshot of the current destination and matching id and surface.
   Install writes <id>.ushpack under directory. Export uses the specified path. */
usp_package_status usp_package_install(const char *directory, const usp_package *package, const usp_package *expected,
                                       usp_package_validate validate, void *context);
usp_package_status usp_package_export(const char *path, const usp_package *package, const usp_package *expected,
                                      usp_package_validate validate, void *context);

typedef struct usp_catalog_entry {
    char filename[256];
    usp_manifest manifest;
    usp_package_status status;
} usp_catalog_entry;

typedef struct usp_catalog {
    size_t count;
    usp_catalog_entry entries[USP_CATALOG_MAX];
} usp_catalog;

/* Discovery checks structure and identity. Validate the reopened package with the
   host before activating it. Allocate large catalogs off the stack. */
usp_package_status usp_catalog_scan(const char *directory, usp_catalog *out);
#endif

#ifdef __cplusplus
}
#endif
#endif
