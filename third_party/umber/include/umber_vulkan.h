/* umber's Vulkan backend (1.1 and later). Lifecycle and recovery details are in DEVELOPMENT.md.
 * Single-threaded per backend; loads the Vulkan loader at run time without linking it. */
#ifndef UMBER_VULKAN_H
#define UMBER_VULKAN_H

#include "umber.h"

#include <stdbool.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum umber_vulkan_compat {
    UMBER_VULKAN_COMPAT_RENDERPASS = 1, /* force VkRenderPass over dynamic rendering */
    UMBER_VULKAN_COMPAT_LEGACY_SYNC = 2, /* force legacy barriers, submits and timestamps over sync2 */
    UMBER_VULKAN_COMPAT_PAGED_TEXTURES = 4, /* force 16-texture pages over bindless indexing */
    UMBER_VULKAN_COMPAT_LENS_SETS = 8, /* force allocated lens descriptor sets over push descriptors */
    UMBER_VULKAN_COMPAT_VK11 = 15, /* force all four Vulkan 1.1 compatibility paths */
} umber_vulkan_compat;

typedef struct umber_vulkan_options {
    int frames_in_flight; /* 1 to 3 */
    bool validation; /* enables Khronos validation with sync checks */
    const char *const *instance_extensions;
    uint32_t instance_extension_count;
    const char *pipeline_cache_dir; /* existing directory or NULL; borrowed during open */
    bool cpu; /* require VK_PHYSICAL_DEVICE_TYPE_CPU */
    bool cpu_retry; /* fall back to a CPU device if GPU open/present fails */
    PFN_vkGetInstanceProcAddr get_instance_proc_addr; /* optional caller loader */
    bool cpu_lenses; /* enable glass on CPU devices, which default to drawing lens fallbacks */
    uint32_t compat_flags; /* umber_vulkan_compat mask; 0 selects automatic best path */
} umber_vulkan_options;

/* Loads libvulkan.so.1 globally for the process; returns false and writes WHY on failure. */
bool umber_vulkan_load(char *why, size_t why_size);

/* Opens a Vulkan backend with OPTIONS (borrowed); starts pipeline build asynchronously.
 * Returns NULL and writes WHY (non-NULL when why_size > 0) on failure. */
umber_backend *umber_vulkan_open(const umber_vulkan_options *options, char *why, size_t why_size);

/* Returns the VkInstance owned by B for creating window surfaces. */
VkInstance umber_vulkan_instance(umber_backend *b);

typedef struct umber_window_options {
    int width, height; /* fallback pixel size when surface extent is undefined */
    bool transparent; /* request premultiplied composite alpha when offered */
    bool vsync; /* FIFO when true; else mailbox, immediate, or FIFO */
    VkFormat format; /* preferred swapchain format, or VK_FORMAT_UNDEFINED */
    VkSurfaceKHR (*make_surface)(void *context, VkInstance instance);
    void *surface_context;
    uint64_t acquire_timeout_ns; /* max ns to wait on window acquire or slot; 0 uses 100 ms, UINT64_MAX unbounded */
} umber_window_options;

/* Creates a window target taking ownership of SURFACE (destroyed even on failure).
 * Returns NULL and writes WHY (non-NULL when why_size > 0) on failure. */
umber_target *umber_window_target(umber_backend *b, VkSurfaceKHR surface, const umber_window_options *options,
                                  char *why, size_t why_size);

/* Returns non-zero if window target T's surface offered premultiplied alpha. */
int umber_vulkan_window_alpha(const umber_target *t);

/* Returns non-zero if the last umber_draw on Vulkan target T accepted a window present.
 * Skipped and failed draws, targets before their first draw, and offscreen targets return 0. */
int umber_vulkan_window_presented(const umber_target *t);

/* Returns non-zero if the last umber_draw on Vulkan target T skipped because waiting for a
 * swapchain image or in-flight frame slot timed out. Other skips, draws, errors, and offscreen
 * targets return 0. */
int umber_vulkan_window_busy(const umber_target *t);

/* Returns non-zero if window target T lost its surface without recovery. */
int umber_vulkan_surface_lost(const umber_target *t);

/* Requests next frame readback from T's swapchain image; returns its VkFormat or 0.
 * A submitted frame can be read even if its present is rejected as out of date. */
int umber_vulkan_capture_presented(umber_target *t);

/* Returns why B fell back to a CPU device (cpu_retry), or NULL if it did not. */
const char *umber_vulkan_retried(umber_backend *b);

/* Writes Khronos validation error and warning counts since open into *ERRORS / *WARNINGS. */
void umber_vulkan_validation(umber_backend *b, uint32_t *errors, uint32_t *warnings);

/* Returns a static-buffer description of B's device, driver and cache state. */
const char *umber_vulkan_describe(umber_backend *b);
/* Returns a static-buffer description of window target T's current swapchain. */
const char *umber_vulkan_describe_target(umber_target *t);

#ifdef __cplusplus
}
#endif

#endif
