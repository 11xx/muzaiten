/* Vulkan backend for umber (umber_vulkan.h): dual-lane rendering, swapchain maintenance,
 * background pipeline compilation, pipeline cache persistence and fault recovery. */
#define _GNU_SOURCE /* platform: O_TMPFILE, linkat AT_EMPTY_PATH, flock, dladdr on Linux */
#define VK_NO_PROTOTYPES
#include "umber_vulkan.h"
#include "backend.h"
#include "shaders.h"
#include "umber_base.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>

enum {
    RING = 3, /* front lane slots */
    BACK = 2, /* background lane slots */
    SLOTS = RING + BACK,
    LENS_SLOTS = UMBER_IMAGES + 1,
    TEXTURE_PAGE = 16,
    SHAPE_PUSH_BASE = 24,
    SHAPE_PUSH_PAGED = 32 + 4 * TEXTURE_PAGE,
    TEXTURES = LENS_SLOTS + RING * 2 * UMBER_MAX_LENSES,
    QUERIES = 2 * UMBER_MAX_PASSES + 4,
    MAX_SWAP = 8,
    PAGE = 4 << 20, /* staging page size unless a single upload needs more */
    KEPT_PAGES = 4, /* idle staging pages retained */
    IMAGE_BLOCK_MAX = 4 << 20,
    IMAGE_CELL_MIN = 1 << 10,
    IMAGE_CELL_MAX = 1 << 20,
};

enum { FRONT, BACKGROUND };
enum { RECOVERED_DEVICES, RECOVERED_MEMORY, RECOVERED_SURFACES, RECOVERED_CPU };
enum present_wait_mode { PRESENT_WAIT_OFF = 0, PRESENT_WAIT_V1 = 1, PRESENT_WAIT_V2 = 2 };

static const uint64_t DEFAULT_ACQUIRE_TIMEOUT_NS = UINT64_C(100000000); /* 100 ms default WSI draw bound */
static const uint64_t TEARDOWN_FENCE_TIMEOUT_NS = UINT64_C(1000000000); /* 1 s teardown/retirement fence bound */

_Static_assert(offsetof(umber_record, passes) < offsetof(umber_record, lens_rows) &&
                   offsetof(umber_record, lens_rows) < offsetof(umber_record, elements) &&
                   offsetof(umber_record, elements) + sizeof(((umber_record *)0)->elements) == sizeof(umber_record),
               "passes, lens_rows and elements must be the trailing fields of umber_record");

/* platform: runtime-loaded Vulkan dispatch so binaries run without libvulkan.so.1;
 * symbols exported ahead of the loader (tests/interpose.h) override loader trampolines. */
/* clang-format off */
#define GLOBAL_ENTRIES(X) X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties)
#define SURFACE_ENTRIES(X)                                                                                             \
    X(vkAcquireNextImageKHR) X(vkCreateSwapchainKHR) X(vkDestroySurfaceKHR) X(vkDestroySwapchainKHR)                   \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR)                               \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetSwapchainImagesKHR)    \
    X(vkQueuePresentKHR)
#define INSTANCE_ENTRIES(X)                                                                                            \
    X(vkAllocateCommandBuffers) X(vkAllocateDescriptorSets) X(vkAllocateMemory) X(vkBeginCommandBuffer)                \
    X(vkBindBufferMemory) X(vkBindImageMemory) X(vkCmdBeginRenderPass) X(vkCmdBindDescriptorSets)                      \
    X(vkCmdBindPipeline) X(vkCmdBlitImage) X(vkCmdClearColorImage) X(vkCmdCopyBufferToImage)                           \
    X(vkCmdCopyImageToBuffer) X(vkCmdDraw) X(vkCmdEndRenderPass) X(vkCmdPipelineBarrier) X(vkCmdPushConstants)         \
    X(vkCmdResetQueryPool) X(vkCmdSetScissor) X(vkCmdSetViewport) X(vkCmdWriteTimestamp) X(vkCreateBuffer)             \
    X(vkCreateCommandPool) X(vkCreateDescriptorPool) X(vkCreateDescriptorSetLayout) X(vkCreateDevice)                  \
    X(vkCreateFence) X(vkCreateFramebuffer) X(vkCreateGraphicsPipelines) X(vkCreateImage) X(vkCreateImageView)         \
    X(vkCreatePipelineCache) X(vkCreatePipelineLayout) X(vkCreateQueryPool) X(vkCreateRenderPass) X(vkCreateSampler)   \
    X(vkCreateSemaphore) X(vkCreateShaderModule) X(vkDestroyBuffer) X(vkDestroyCommandPool)                            \
    X(vkDestroyDescriptorPool) X(vkDestroyDescriptorSetLayout) X(vkDestroyDevice) X(vkDestroyFence)                    \
    X(vkDestroyFramebuffer) X(vkDestroyImage) X(vkDestroyImageView) X(vkDestroyInstance) X(vkDestroyPipeline)          \
    X(vkDestroyPipelineCache) X(vkDestroyPipelineLayout) X(vkDestroyQueryPool) X(vkDestroyRenderPass)                  \
    X(vkDestroySampler) X(vkDestroySemaphore) X(vkDestroyShaderModule) X(vkDeviceWaitIdle) X(vkEndCommandBuffer)       \
    X(vkEnumerateDeviceExtensionProperties) X(vkEnumeratePhysicalDevices) X(vkFreeMemory)                              \
    X(vkGetBufferMemoryRequirements) X(vkGetDeviceProcAddr) X(vkGetDeviceQueue) X(vkGetFenceStatus)                    \
    X(vkGetImageMemoryRequirements2) X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceFormatProperties)            \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceProperties2)          \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPipelineCacheData) X(vkGetQueryPoolResults) X(vkMapMemory)      \
    X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkResetCommandPool) X(vkResetDescriptorPool) X(vkResetFences)                \
    X(vkUpdateDescriptorSets) X(vkWaitForFences)
/* clang-format on */
#define DECLARE(f) static PFN_##f f;
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
GLOBAL_ENTRIES(DECLARE)
SURFACE_ENTRIES(DECLARE)
INSTANCE_ENTRIES(DECLARE)
#undef DECLARE

static struct {
    mtx_t lock;
    bool tried;
    void *library;
    char error[384];
} loader;
static once_flag loader_lock_made = ONCE_FLAG_INIT;

static void make_loader_lock(void) {
    mtx_init(&loader.lock, mtx_plain);
}

static PFN_vkVoidFunction entry(VkInstance instance, const char *name) {
    void *own = dlsym(RTLD_DEFAULT, name);
    if (own != NULL && loader.library != NULL && own != dlsym(loader.library, name)) {
        return (PFN_vkVoidFunction)own;
    }
    return vkGetInstanceProcAddr(instance, name);
}

static bool load_vulkan(PFN_vkGetInstanceProcAddr given, char *why, size_t why_size) {
    call_once(&loader_lock_made, make_loader_lock);
    mtx_lock(&loader.lock);
    if (!loader.tried) {
        loader.tried = true;
        Dl_info found;
        if (given != NULL) {
            vkGetInstanceProcAddr = given;
            /* platform: promote loader handle to RTLD_GLOBAL so interposers find it via RTLD_NEXT */
            if (dladdr((void *)given, &found) && found.dli_fname != NULL) {
                loader.library = dlopen(found.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_GLOBAL);
            }
        } else {
#ifdef __ANDROID__
            /* platform: Android ships the Vulkan loader as libvulkan.so rather than libvulkan.so.1. */
            const char *soname = "libvulkan.so";
#else
            const char *soname = "libvulkan.so.1";
#endif
            if ((loader.library = dlopen(soname, RTLD_NOW | RTLD_GLOBAL)) == NULL) {
                const char *said = dlerror();
                snprintf(loader.error, sizeof loader.error, "no Vulkan loader: %s", said != NULL ? said : soname);
            } else if ((vkGetInstanceProcAddr =
                            (PFN_vkGetInstanceProcAddr)dlsym(loader.library, "vkGetInstanceProcAddr")) == NULL) {
                snprintf(loader.error, sizeof loader.error, "the Vulkan loader has no vkGetInstanceProcAddr");
            }
        }
#define GLOBAL(f)                                                                                                      \
    if (loader.error[0] == '\0' && (f = (PFN_##f)entry(VK_NULL_HANDLE, #f)) == NULL) {                                 \
        snprintf(loader.error, sizeof loader.error, "the Vulkan loader has no %s", #f);                                \
    }
        if (loader.error[0] == '\0') {
            GLOBAL_ENTRIES(GLOBAL)
        }
#undef GLOBAL
    }
    bool loaded = loader.error[0] == '\0';
    if (!loaded) {
        snprintf(why, why_size, "%s", loader.error);
    }
    if (loaded && given != NULL && given != vkGetInstanceProcAddr) {
        snprintf(why, why_size, "another Vulkan loader than the one umber draws through");
        loaded = false;
    }
    mtx_unlock(&loader.lock);
    return loaded;
}

bool umber_vulkan_load(char *why, size_t why_size) {
    return load_vulkan(NULL, why, why_size);
}

static bool load_instance(VkInstance instance, bool surfaces, char *why, size_t why_size) {
    mtx_lock(&loader.lock);
    const char *missing = NULL;
#define FIND(f)                                                                                                        \
    if (f == NULL) {                                                                                                   \
        f = (PFN_##f)entry(instance, #f);                                                                              \
    }                                                                                                                  \
    if (f == NULL && missing == NULL) {                                                                                \
        missing = #f;                                                                                                  \
    }
    INSTANCE_ENTRIES(FIND)
    if (surfaces) {
        SURFACE_ENTRIES(FIND)
    }
#undef FIND
    mtx_unlock(&loader.lock);
    if (missing != NULL) {
        snprintf(why, why_size, "the Vulkan loader has no %s", missing);
    }
    return missing == NULL;
}

enum found { CACHE_NONE, CACHE_ABSENT, CACHE_LOADED, CACHE_STALE, CACHE_CORRUPT, CACHE_FOREIGN };
static const char *const FOUND[] = {"none", "absent", "loaded", "stale", "corrupt", "foreign"};
_Static_assert(sizeof FOUND / sizeof *FOUND == CACHE_FOREIGN + 1, "FOUND must cover enum found");

enum {
    CACHE_TIER_NONE,
    CACHE_TIER_BASE,
    CACHE_TIER_GLASS,
};

enum {
    CACHE_PIPE_BINDLESS = 1u << 0,
    CACHE_PIPE_FLAT = 1u << 1,
    CACHE_PIPE_SOLID = 1u << 2,
    CACHE_PIPE_TEXTURED = 1u << 3,
    CACHE_PIPE_PUNCH = 1u << 4,
    CACHE_PIPE_LIT_BORDER = 1u << 5,
    CACHE_PIPE_LENS_SHAPE = 1u << 6,
    CACHE_PIPE_LENS_DOWN = 1u << 7,
    CACHE_PIPE_LENS_BLUR = 1u << 8,
    CACHE_PIPE_MATERIAL_OPAQUE = 1u << 9,
    CACHE_PIPE_MATERIAL_GLASS = 1u << 10,
    CACHE_PIPE_MATERIAL_GLASS_PUNCH = 1u << 11,
    CACHE_PIPE_MATERIAL_GLOW = 1u << 12,
    CACHE_PIPE_COMPACT_RECT_OPAQUE = 1u << 13,
    CACHE_PIPE_COMPACT_FAST = 1u << 14,
    CACHE_PIPE_COMPACT_GLYPH = 1u << 15,
    CACHE_PIPE_ALL = (1u << 16) - 1u,
    CACHE_CFG_DYNAMIC = 1u << 16,
    CACHE_CFG_BINDLESS = 1u << 17,
    CACHE_CFG_LENS_PUSH = 1u << 18,
    CACHE_CFG_BINDLESS11 = 1u << 19,
    CACHE_CFG_LENSES = 1u << 20,
    CACHE_CFG_DUAL_SRC = 1u << 21,
    CACHE_CFG_MASK = CACHE_CFG_DYNAMIC | CACHE_CFG_BINDLESS | CACHE_CFG_LENS_PUSH | CACHE_CFG_BINDLESS11 |
        CACHE_CFG_LENSES | CACHE_CFG_DUAL_SRC,
    CACHE_PIPE_KNOWN_MASK = CACHE_PIPE_ALL | CACHE_CFG_MASK,
};

typedef struct image_block {
    struct image_block *next;
    VkDeviceMemory memory;
    VkDeviceSize stride;
    uint64_t available;
    uint32_t cells;
} image_block;

typedef struct image {
    VkImage image;
    VkImageView view;
    VkFramebuffer framebuffer;
    VkDeviceMemory memory;
    VkImageLayout layout;
    VkDeviceSize allocation_size;
    image_block *block;
    uint32_t cell;
    uint32_t memory_type;
    int w;
    int h;
    int active_w;
    int active_h;
    VkFormat format;
} image;

typedef struct buffer {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *mapped;
    VkDeviceSize size;
} buffer;

typedef struct page {
    buffer buf;
    VkDeviceSize used;
    uint32_t holders;
} page;

typedef struct pending {
    uint32_t slot;
    uint32_t page;
    VkDeviceSize offset;
    int x;
    int y;
    int w;
    int h;
    bool in_place;
    VkImageLayout prev_layout;
} pending;

typedef struct retired {
    image im;
    buffer buf;
    uint64_t serial[2];
} retired;

typedef struct vk vk;

typedef struct presented {
    VkSwapchainKHR swapchain;
    VkSurfaceKHR surface;
    VkSurfaceKHR parent_surface;
    VkImageView views[MAX_SWAP];
    VkFramebuffer framebuffers[MAX_SWAP];
    VkSemaphore semaphores[MAX_SWAP];
    VkFence fences[MAX_SWAP];
    uint32_t view_count;
    uint32_t framebuffer_count;
    uint32_t semaphore_count;
    uint32_t fence_count;
    uint64_t serial;
    bool needs_idle;
} presented;

typedef struct lane {
    int first;
    int count;
    uint32_t next;
    VkQueue queue;
    VkSemaphore timeline;
    uint64_t submitted;
    uint64_t completed;
} lane;

typedef struct kept_frame {
    umber_instance *instances;
    umber_op *ops;
    umber_gpu_material *materials;
    uint32_t instance_count;
    uint32_t op_count;
    uint32_t main_op;
    uint32_t material_count;
    umber_gpu_studio studio;
    bool has_materials;
    int w;
    int h;
    float clear[4];
    float folded_clear[4];
    float scratch_clear[4];
    float fold_cover[2];
    uint64_t frame;
    bool presented;
    VkFormat swap_format;
    bool split_pipelines;
    bool fold_first_fill;
    uint64_t images_given;
    uint64_t atlas_generation;
    bool draws_glyphs;
    float text_inv_gamma;
    float text_contrast;
} kept_frame;

typedef struct target {
    umber_target base;
    vk *v;
    struct target *next;
    int w;
    int h;
    image image;
    image scratch;
    buffer readback;
    bool capture;
    bool capture_presented;
    VkFormat capture_presented_format;
    bool captured;
    int captured_w;
    int captured_h;
    uint64_t captured_serial;
    int last;
    int lane;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkImage swap_images[MAX_SWAP];
    VkImageView swap_views[MAX_SWAP];
    VkFramebuffer swap_framebuffers[MAX_SWAP];
    VkSemaphore rendered[MAX_SWAP];
    VkFence presented[MAX_SWAP];
    uint32_t swap_count;
    VkFormat swap_format;
    VkFormat wanted_format;
    bool vsync;
    bool transparent;
    bool swap_readable;
    bool swap_direct;
    bool swap_used;
    bool alpha_offered;
    bool surface_lost;
    bool stale;
    enum present_wait_mode present_wait_mode;
    uint64_t present_id_next;
    uint64_t last_present_id;
    uint64_t acquire_timeout_ns;
    uint32_t made;
    VkSurfaceKHR (*make_surface)(void *context, VkInstance instance);
    void *surface_context;
    kept_frame kept;
    bool redraw;
    VkExtent2D restore_extent;
    int restore_saved_w;
    int restore_saved_h;
    bool restore_saved_stale;
    bool restore_saved_surface_lost;
    VkFormat restore_saved_swap_format;
    bool restore_saved_swap_readable;
    bool restore_saved_alpha_offered;
    bool restore_surface_lost;
    char described[512];
} target;

typedef struct buf_fp {
    uint64_t h0;
    uint64_t h1;
} buf_fp;

typedef struct lens_cache_entry {
    bool valid;
    buf_fp fp;
} lens_cache_entry;

typedef struct buffer_stamp {
    uint64_t h0;
    uint64_t h1;
    VkDeviceSize bytes;
    VkBuffer buffer;
    bool valid;
} buffer_stamp;

enum {
    COMPACT_GLYPH_MINI = 1u,
    COMPACT_GLYPH_EXACT = 2u,
    COMPACT_IS_RECT = 4u,
    COMPACT_RUN_MIN = 8u,
    COMPACT_OPAQUE_SPLIT_MIN = 64u,
};

static const float COMPACT_AREA_MIN = 65536.0f;
static const float COMPACT_OPAQUE_AREA_MIN = 262144.0f;

typedef struct compact_instance {
    float quad[4];
    uint32_t data[4];
} compact_instance;
_Static_assert(sizeof(compact_instance) == 32, "compact_instance must match shaders/shapes.slang CompactInstance");

typedef enum vk_run_kind {
    VK_RUN_FULL = 0,
    VK_RUN_COMPACT_RECT_OPAQUE,
    VK_RUN_COMPACT_FAST,
    VK_RUN_COMPACT_GLYPH,
} vk_run_kind;

typedef struct vk_raw_run {
    uint32_t src_first;
    uint32_t tmp_first;
    uint32_t count;
    vk_run_kind kind;
    float area;
    bool promoted;
} vk_raw_run;

typedef struct vk_draw_run {
    uint32_t op_index;
    uint32_t src_first;
    uint32_t dst_first;
    uint32_t count;
    vk_run_kind kind;
} vk_draw_run;

typedef struct slot {
    int lane;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkFence acquire_fence;
    VkSemaphore acquired;
    bool submitted;
    bool has_frame;
    bool fence_signaled;
    bool acquire_pending;
    bool acquire_fence_signaled;
    bool acquired_unwaited;
    uint64_t serial;
    uint64_t frame;
    VkDescriptorSet set;
    VkDescriptorSet material_set;
    VkDescriptorPool draw_pool;
    uint32_t page_capacity;
    uint32_t lens_image_capacity;
    uint32_t lens_capacity;
    buffer instances;
    VkBuffer instances_bound;
    buffer_stamp instances_stamp;
    buffer compact;
    VkBuffer compact_bound;
    buffer_stamp compact_stamp;
    uint64_t instances_plan_gen;
    buffer materials;
    VkBuffer materials_bound;
    VkDeviceSize materials_bound_range;
    buffer_stamp materials_stamp;
    buffer studio;
    VkBuffer studio_bound;
    buffer_stamp studio_stamp;
    uint64_t materials_plan_gen;
    buffer staging;
    VkQueryPool queries;
    uint32_t query_count;
    uint32_t query_limit;
    char names[UMBER_MAX_PASSES][24];
    uint32_t elements[UMBER_MAX_PASSES];
    uint32_t pass_count;
    image low[UMBER_MAX_LENSES];
    image other[UMBER_MAX_LENSES];
    image rim_low[UMBER_MAX_LENSES];
    image rim_other[UMBER_MAX_LENSES];
    image down_mid;
    lens_cache_entry lens_cache[UMBER_MAX_LENSES];
    pending *done;
    uint32_t done_count;
} slot;

struct vk {
    umber_backend base;
    char error[512];
    char described[768];
    char cache_id[UMBER_BACKEND_CACHE_ID_SIZE];
    uint64_t device_generation;
    VkInstance instance;
    VkDebugUtilsMessengerEXT messenger;
    atomic_uint errors;
    atomic_uint warnings;
    uint32_t instance_api;
    uint32_t api;
    bool bindless;
    bool dual_src_blend;
    PFN_vkCmdBeginRendering begin_rendering;
    PFN_vkCmdEndRendering end_rendering;
    PFN_vkCmdPipelineBarrier2 barrier2;
    PFN_vkCmdWriteTimestamp2 timestamp2;
    PFN_vkQueueSubmit2 submit2;
    PFN_vkResetQueryPool reset_queries;
    VkDescriptorSetLayout page_layout;
    VkDescriptorSetLayout lens_image_layout;
    VkDescriptorSetLayout material_layout;
    VkDescriptorSetLayout empty_layout;
    VkRenderPass clear_pass;
    VkRenderPass load_pass;
    VkRenderPass lens_pass;
    image dummy;
    buffer lens_extents;
    VkDeviceSize lens_extents_stride;
    VkPhysicalDevice physical;
    VkPhysicalDeviceMemoryProperties memory_types;
    float period;
    uint32_t timestamp_bits;
    VkDevice device;
    uint32_t family;
    bool own_queue;
    bool presents;
    bool present_fences;
    bool present_wait_v1;
    bool present_wait_v2;
    enum present_wait_mode present_wait_mode;
    PFN_vkReleaseSwapchainImagesKHR release_images;
    PFN_vkWaitForPresentKHR wait_for_present;
    PFN_vkWaitForPresent2KHR wait_for_present2;
    bool lost;
    bool device_lost;
    presented *presented;
    presented presented_inline[4];
    uint32_t presented_count;
    uint32_t presented_capacity;
    uint64_t memory;
    image_block *image_blocks[VK_MAX_MEMORY_TYPES];
    int frames;
    image textures[UMBER_IMAGES + 1];
    uint8_t stale[UMBER_IMAGES + 1];
    uint8_t stale_slots;
    pending *pending;
    uint32_t pending_count;
    uint32_t pending_capacity;
    retired *retired;
    uint32_t retired_count;
    uint32_t retired_capacity;
    page *pages;
    uint32_t page_count;
    uint64_t taken_back[UMBER_IMAGES + 1];
    uint64_t taken_back_latest;
    lane lanes[2];
    VkSampler sampler;
    VkDescriptorSetLayout set_layout;
    VkDescriptorSetLayout lens_layout;
    VkDescriptorPool pool;
    VkPipelineLayout shapes_layout;
    VkPipelineLayout lens_shape_layout;
    VkPipelineLayout lens_pipeline_layout;
    VkPipelineLayout material_pipe_layout;
    VkPipelineLayout material_opaque_layout;
    VkPipelineLayout material_glass_layout;
    VkPipeline pipes[UMBER_PIPE_COUNT];
    VkPipeline compact_rect_opaque;
    VkPipeline compact_fast;
    VkPipeline compact_glyph;
    VkPipeline material_glass_punch;
    VkPipeline down;
    VkPipeline blur;
    VkPipelineCache cache;
    char *cache_path;
    char *cache_glass_path;
    void *cache_data;
    size_t cache_size;
    uint32_t cache_data_pipes;
    int cache_found;
    int cache_tier;
    uint32_t cache_base_pipes;
    uint32_t cache_seeded_pipes;
    uint32_t cache_made_pipes;
    thrd_t making;
    bool making_started;
    bool making_joined;
    bool pipelines_made;
    bool maker_lost;
    char maker_error[256];
    PFN_vkCmdPushDescriptorSetKHR push_descriptor;
    slot slots[SLOTS];
    int last;
    bool cpu;
    bool device_is_cpu;
    VkPhysicalDeviceType device_type;
    uint64_t device_generation_seq;
    umber_device_identity pending_identity;
    umber_device_identity device_identity;
    bool cpu_retry;
    bool cpu_lenses;
    uint32_t compat_flags;
    uint32_t max_image_side;
    uint32_t max_render_w;
    uint32_t max_render_h;
    VkDeviceSize max_buffer_size;
    VkDeviceSize max_storage_range;
    VkDeviceSize min_ubo_align;
    bool validation;
    bool surfaces;
    bool surface_caps2_ext;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR get_surface_capabilities2;
    uint32_t surface_maintenance;
    char *cache_dir;
    bool cache_disabled;
    bool cache_no_link;
    bool cache_dirty;
    bool cache_frame_flush;
    uint32_t cache_excl_retries;
    int cache_unsynced_tier;
    dev_t cache_unsynced_dev;
    ino_t cache_unsynced_ino;
    bool unrecoverable;
    bool abandoned_device;
    bool unproven;
    char retried[384];
    uint32_t recovered[4];
    target *targets;
    struct {
        uint8_t *rgba;
        void (*free_fn)(void *ctx, uint8_t *rgba);
        void *free_ctx;
        int w;
        int h;
    } kept[UMBER_IMAGES + 1];
    bool volatile_image[UMBER_IMAGES + 1];
    bool image_lost[UMBER_IMAGES + 1];
    bool evicted[UMBER_IMAGES + 1];
    bool reclaim_kept[UMBER_IMAGES + 1];
    uint32_t evicted_count;
    uint64_t images_given;
    uint64_t given_at[UMBER_IMAGES + 1];
    bool atlas_whole;
    bool starved;
    bool reclaiming;
    int drawing;
    const umber_plan *plan;
    const buffer *making_buffer;
    uint32_t uploading;
    int fitting;
    bool compact_active;
    bool full_contiguous;
    vk_raw_run *raw_runs;
    uint32_t raw_run_capacity;
    vk_draw_run *runs;
    uint32_t run_count;
    uint32_t run_capacity;
    compact_instance *compact_scratch;
    uint32_t compact_count;
    uint32_t compact_capacity;
    umber_instance *full_scratch;
    uint32_t full_count;
    uint32_t full_capacity;
    bool cached_plan_valid;
    bool cached_plan_bindless;
    uint64_t cached_plan_gen;
    uint64_t atlas_version;
    bool lens_fp_valid;
    uint64_t lens_fp_plan_gen;
    int lens_fp_w;
    int lens_fp_h;
    VkFormat lens_fp_scratch_fmt;
    VkFormat lens_fp_img_fmt;
    uint64_t lens_fp_atlas_ver;
    uint64_t lens_fp_images_given;
    bool lens_fp_main_folded;
    uint64_t lens_fp_mask;
    buf_fp lens_fp[UMBER_MAX_LENSES];
};

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static _Thread_local bool on_maker;

static const char *result_meaning(VkResult r) {
    switch (r) {
    case VK_ERROR_INCOMPATIBLE_DRIVER:
        return " (no Vulkan driver installed runs it)";
    case VK_ERROR_LAYER_NOT_PRESENT:
        return " (a layer asked for is not installed)";
    case VK_ERROR_EXTENSION_NOT_PRESENT:
        return " (an extension asked for is not offered)";
    case VK_ERROR_INITIALIZATION_FAILED:
        return " (the driver did not start)";
    case VK_ERROR_OUT_OF_HOST_MEMORY:
        return " (out of host memory)";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return " (out of device memory)";
    default:
        return "";
    }
}

static void mark_device_lost(vk *v) {
    v->lost = true;
    v->device_lost = true;
}

static bool check(vk *v, VkResult r, const char *what) {
    if (r == VK_ERROR_DEVICE_LOST) {
        bool *lost = on_maker ? &v->maker_lost : &v->lost;
        if (!*lost) {
            snprintf(on_maker ? v->maker_error : v->error, on_maker ? sizeof v->maker_error : sizeof v->error,
                     "%s: the device was lost (VkResult %d)", what, r);
        }
        *lost = true;
        if (!on_maker) {
            v->device_lost = true;
        }
        return false;
    }
    if (r != VK_SUCCESS) {
        if (!on_maker) {
            v->starved = r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        char *error = on_maker ? v->maker_error : v->error;
        if (error[0] == '\0') {
            snprintf(error, on_maker ? sizeof v->maker_error : sizeof v->error, "%s: VkResult %d%s", what, r,
                     result_meaning(r));
        }
        return false;
    }
    return true;
}

#if defined(__GNUC__) || defined(__clang__)
static bool fail_error(vk *v, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#endif

static bool fail_error(vk *v, const char *fmt, ...) {
    if (v->error[0] == '\0') {
        va_list args;
        va_start(args, fmt);
        vsnprintf(v->error, sizeof v->error, fmt, args);
        va_end(args);
    }
    return false;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                 VkDebugUtilsMessageTypeFlagsEXT types,
                                                 const VkDebugUtilsMessengerCallbackDataEXT *data, void *user) {
    vk *v = user;
    (void)types;
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        if (v->errors++ < 20) {
            fprintf(stderr, "umber: validation error: %s\n", data->pMessage);
        }
    } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        if (v->warnings++ < 20) {
            fprintf(stderr, "umber: validation warning: %s\n", data->pMessage);
        }
    }
    return VK_FALSE;
}

static bool starve(vk *v, const char *what) {
    snprintf(v->error, sizeof v->error, "%s: no memory", what);
    v->starved = true;
    return false;
}

static bool reclaim(vk *v);

static bool out_of_memory(VkResult r) {
    return r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

static bool freed_for(vk *v, VkResult r) {
    return out_of_memory(r) && reclaim(v);
}

static VkResult tried_again(vk *v, VkResult r) {
    if (r == VK_SUCCESS) {
        v->recovered[RECOVERED_MEMORY]++;
    }
    return r;
}

static uint32_t find_memory_type(const vk *v, uint32_t bits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < v->memory_types.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (v->memory_types.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    return VK_MAX_MEMORY_TYPES;
}

static uint32_t memory_type(vk *v, uint32_t bits, VkMemoryPropertyFlags flags) {
    uint32_t type = find_memory_type(v, bits, flags);
    if (type == VK_MAX_MEMORY_TYPES) {
        snprintf(v->error, sizeof v->error, "no memory type for %#x", flags);
    }
    return type;
}

static bool allocate(vk *v, const VkMemoryAllocateInfo *info, VkDeviceMemory *out, bool retry) {
    VkResult r = vkAllocateMemory(v->device, info, NULL, out);
    if (retry && freed_for(v, r)) {
        r = tried_again(v, vkAllocateMemory(v->device, info, NULL, out));
    }
    if (!check(v, r, "vkAllocateMemory")) {
        return false;
    }
    v->memory += info->allocationSize;
    return true;
}

static VkResult try_buffer_memory_types(vk *v, VkMemoryRequirements need, VkMemoryPropertyFlags required,
                                        uint32_t preferred, VkDeviceMemory *out) {
    uint32_t tried = 0;
    VkResult last = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (uint32_t pass = 0; pass < v->memory_types.memoryTypeCount; pass++) {
        uint32_t type = (pass == 0 && preferred != VK_MAX_MEMORY_TYPES)
                            ? preferred
                            : find_memory_type(v, need.memoryTypeBits & ~tried, required);
        if (type == VK_MAX_MEMORY_TYPES) {
            break;
        }
        tried |= 1u << type;
        VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, need.size, type};
        last = vkAllocateMemory(v->device, &info, NULL, out);
        if (last == VK_SUCCESS) {
            v->memory += info.allocationSize;
            return VK_SUCCESS;
        }
        if (!out_of_memory(last)) {
            return last;
        }
    }
    return last;
}

static bool allocate_buffer_memory(vk *v, VkMemoryRequirements need, VkBufferUsageFlags usage, VkDeviceMemory *out) {
    VkMemoryPropertyFlags required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkMemoryPropertyFlags preferred_flags = (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT)
                                                ? (required | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                                                : (required | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    uint32_t preferred = find_memory_type(v, need.memoryTypeBits, preferred_flags);
    if (find_memory_type(v, need.memoryTypeBits, required) == VK_MAX_MEMORY_TYPES) {
        snprintf(v->error, sizeof v->error, "no memory type for %#x", required);
        return false;
    }
    VkResult r = try_buffer_memory_types(v, need, required, preferred, out);
    if (freed_for(v, r)) {
        r = tried_again(v, try_buffer_memory_types(v, need, required, preferred, out));
    }
    return check(v, r, "vkAllocateMemory");
}

static void free_buffer(vk *v, buffer *b);
static bool made_buffer(vk *v, buffer *b, VkDeviceSize size, VkBufferUsageFlags usage);

static bool make_buffer(vk *v, buffer *b, VkDeviceSize size, VkBufferUsageFlags usage) {
    const buffer *outer = v->making_buffer;
    v->making_buffer = b;
    bool made = made_buffer(v, b, size, usage);
    v->making_buffer = outer;
    return made;
}

static bool made_buffer(vk *v, buffer *b, VkDeviceSize size, VkBufferUsageFlags usage) {
    VkBufferCreateInfo info = {
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkResult made = vkCreateBuffer(v->device, &info, NULL, &b->buffer);
    if (freed_for(v, made)) {
        made = tried_again(v, vkCreateBuffer(v->device, &info, NULL, &b->buffer));
    }
    if (!check(v, made, "vkCreateBuffer")) {
        b->buffer = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(v->device, b->buffer, &need);
    if (!allocate_buffer_memory(v, need, usage, &b->memory)) {
        vkDestroyBuffer(v->device, b->buffer, NULL);
        memset(b, 0, sizeof *b);
        return false;
    }
    if (!check(v, vkBindBufferMemory(v->device, b->buffer, b->memory, 0), "vkBindBufferMemory") ||
        !check(v, vkMapMemory(v->device, b->memory, 0, size, 0, &b->mapped), "vkMapMemory")) {
        free_buffer(v, b);
        return false;
    }
    b->size = size;
    return true;
}

static void free_buffer(vk *v, buffer *b) {
    if (b->buffer == VK_NULL_HANDLE) {
        return;
    }
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(v->device, b->buffer, &need);
    v->memory -= need.size;
    vkDestroyBuffer(v->device, b->buffer, NULL);
    vkFreeMemory(v->device, b->memory, NULL);
    memset(b, 0, sizeof *b);
}

static bool take_staging(vk *v, pending *p, VkDeviceSize size) {
    uint32_t free_entry = v->page_count;
    for (uint32_t i = 0; i < v->page_count; i++) {
        page *g = &v->pages[i];
        if (g->buf.buffer == VK_NULL_HANDLE) {
            if (i < free_entry) {
                free_entry = i;
            }
            continue;
        }
        uint64_t at = 0;
        uint64_t end = 0;
        if (umber_base_align_up_u64(g->used, 16u, &at) && umber_base_add_u64(at, size, &end) && end <= g->buf.size) {
            g->used = end;
            g->holders++;
            p->page = i;
            p->offset = at;
            return true;
        }
    }
    if (free_entry == v->page_count) {
        size_t next_pages = 0;
        size_t bytes = 0;
        if (v->page_count == UINT32_MAX || !umber_base_add_size((size_t)v->page_count, 1u, &next_pages) ||
            !umber_base_mul_size(next_pages, sizeof *v->pages, &bytes)) {
            return starve(v, "a staging page");
        }
        page *grown = realloc(v->pages, bytes);
        if (grown == NULL) {
            return starve(v, "a staging page");
        }
        v->pages = grown;
        memset(&v->pages[v->page_count++], 0, sizeof *grown);
    }
    page *g = &v->pages[free_entry];
    VkDeviceSize page_size = size > PAGE ? size : PAGE;
    if (v->max_buffer_size > 0) {
        if (size > v->max_buffer_size) {
            return starve(v, "a staging page");
        }
        if (page_size > v->max_buffer_size) {
            page_size = v->max_buffer_size;
        }
    }
    if (!make_buffer(v, &g->buf, page_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
        return false;
    }
    g->used = size;
    g->holders = 1;
    p->page = free_entry;
    p->offset = 0;
    return true;
}

static void let_staging_go(vk *v, const pending *p) {
    page *g = &v->pages[p->page];
    if (--g->holders > 0) {
        return;
    }
    g->used = 0;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < v->page_count; i++) {
        kept += v->pages[i].buf.buffer != VK_NULL_HANDLE;
    }
    if (kept > KEPT_PAGES) {
        free_buffer(v, &g->buf);
    }
}

static bool fit_buffer(vk *v, buffer *b, VkDeviceSize size, VkBufferUsageFlags usage) {
    if (b->size >= size) {
        return true;
    }
    VkDeviceSize cap = (VkDeviceSize)(SIZE_MAX / 2);
    bool has_limit = v->max_buffer_size > 0 && v->max_buffer_size < cap;
    VkDeviceSize limit = has_limit ? v->max_buffer_size : cap;
    if (size > limit) {
        return starve(v, "a device buffer");
    }
    uint64_t grown = 1u << 16;
    while (grown < size) {
        uint64_t doubled = 0;
        if (!umber_base_mul_u64(grown, 2u, &doubled) || doubled > limit) {
            grown = has_limit ? limit : size;
            break;
        }
        grown = doubled;
    }
    if (grown > limit) {
        grown = limit;
    }
    free_buffer(v, b);
    if (make_buffer(v, b, grown, usage)) {
        return true;
    }
    if (grown > size && !v->lost && !v->abandoned_device) {
        v->error[0] = '\0';
        v->starved = false;
        return make_buffer(v, b, size, usage);
    }
    return false;
}

static uint64_t cells_mask(uint32_t cells) {
    return UINT64_MAX >> (64 - cells);
}

static image_block *find_image_block(vk *v, uint32_t type, VkDeviceSize stride) {
    for (image_block *block = v->image_blocks[type]; block != NULL; block = block->next) {
        if (block->stride == stride && block->available != 0) {
            return block;
        }
    }
    return NULL;
}

static VkResult new_image_block(vk *v, uint32_t type, VkDeviceSize stride, image_block **out) {
    image_block *block = calloc(1, sizeof *block);
    if (block == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    uint32_t cells = IMAGE_BLOCK_MAX / stride;
    if (cells > 64) {
        cells = 64;
    }
    VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, stride * cells, type};
    VkResult made = vkAllocateMemory(v->device, &info, NULL, &block->memory);
    if (made != VK_SUCCESS) {
        free(block);
        return made;
    }
    block->stride = stride;
    block->cells = cells;
    block->available = cells_mask(cells);
    block->next = v->image_blocks[type];
    v->image_blocks[type] = block;
    v->memory += info.allocationSize;
    *out = block;
    return VK_SUCCESS;
}

static bool allocate_image(vk *v, image *im, bool pooled) {
    VkImageMemoryRequirementsInfo2 query = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, NULL, im->image};
    VkMemoryDedicatedRequirements dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 requirements = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
    vkGetImageMemoryRequirements2(v->device, &query, &requirements);
    VkMemoryRequirements need = requirements.memoryRequirements;
    uint32_t type = memory_type(v, need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == VK_MAX_MEMORY_TYPES) {
        return false;
    }
    bool pooled_oom = false;
    bool reclaimed = false;
    if (pooled && !dedicated.requiresDedicatedAllocation && need.size <= IMAGE_CELL_MAX &&
        need.alignment <= IMAGE_CELL_MAX) {
        VkDeviceSize stride = IMAGE_CELL_MIN;
        while (stride < need.size || stride < need.alignment) {
            stride *= 2;
        }
        image_block *block = find_image_block(v, type, stride);
        if (block == NULL) {
            VkResult made = new_image_block(v, type, stride, &block);
            pooled_oom = out_of_memory(made);
            if (pooled_oom) {
                reclaimed = reclaim(v);
                if (v->lost) {
                    return false;
                }
                block = find_image_block(v, type, stride);
            } else if (!check(v, made, "vkAllocateMemory")) {
                return false;
            }
        }
        if (block != NULL) {
            uint32_t cell = umber_base_ctz64(block->available);
            block->available &= ~(UINT64_C(1) << cell);
            im->block = block;
            im->memory = block->memory;
            im->memory_type = type;
            im->cell = cell;
            if (reclaimed) {
                v->recovered[RECOVERED_MEMORY]++;
            }
            return true;
        }
    }
    VkMemoryDedicatedAllocateInfo alone = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, im->image};
    VkMemoryAllocateInfo info = {
        VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        pooled || dedicated.requiresDedicatedAllocation ? &alone : NULL,
        need.size,
        type,
    };
    if (!allocate(v, &info, &im->memory, !pooled_oom)) {
        return false;
    }
    if (reclaimed) {
        v->recovered[RECOVERED_MEMORY]++;
    }
    im->allocation_size = need.size;
    return true;
}

static void release_image_memory(vk *v, const image *im) {
    image_block *block = im->block;
    if (block == NULL) {
        v->memory -= im->allocation_size;
        vkFreeMemory(v->device, im->memory, NULL);
        return;
    }
    block->available |= UINT64_C(1) << im->cell;
    if (block->available != cells_mask(block->cells)) {
        return;
    }
    image_block **link = &v->image_blocks[im->memory_type];
    while (*link != block) {
        link = &(*link)->next;
    }
    *link = block->next;
    v->memory -= block->stride * block->cells;
    vkFreeMemory(v->device, block->memory, NULL);
    free(block);
}

static uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

static bool image_fits(vk *v, int w, int h) {
    return (w >= 1 && h >= 1 && (uint32_t)w <= v->max_image_side && (uint32_t)h <= v->max_image_side) ||
           fail_error(v, "%dx%d exceeds maxImageDimension2D (%u)", w, h, v->max_image_side);
}

static bool render_extent_fits(vk *v, uint32_t w, uint32_t h) {
    return (w >= 1 && h >= 1 && w <= v->max_render_w && h <= v->max_render_h) ||
           fail_error(v, "%ux%u exceeds render extent limits (%ux%u)", w, h, v->max_render_w, v->max_render_h);
}

static bool render_target_fits(vk *v, int w, int h) {
    return (w >= 1 && h >= 1 && (uint32_t)w <= v->max_render_w && (uint32_t)h <= v->max_render_h) ||
           fail_error(v, "%dx%d exceeds render extent limits (%ux%u)", w, h, v->max_render_w, v->max_render_h);
}

static void free_image(vk *v, image *im);

static bool make_image_with_memory(vk *v, image *im, int w, int h, VkFormat format, VkImageUsageFlags usage,
                                   bool pooled) {
    if (!((usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ? render_target_fits(v, w, h) : image_fits(v, w, h))) {
        return false;
    }
    VkImageCreateInfo info = {
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {(uint32_t)w, (uint32_t)h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkResult made = vkCreateImage(v->device, &info, NULL, &im->image);
    if (freed_for(v, made)) {
        made = tried_again(v, vkCreateImage(v->device, &info, NULL, &im->image));
    }
    if (!check(v, made, "vkCreateImage")) {
        memset(im, 0, sizeof *im);
        return false;
    }
    if (!allocate_image(v, im, pooled)) {
        vkDestroyImage(v->device, im->image, NULL);
        memset(im, 0, sizeof *im);
        return false;
    }
    VkImageViewCreateInfo view = {
        VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = im->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkDeviceSize offset = im->block != NULL ? im->block->stride * im->cell : 0;
    if (!check(v, vkBindImageMemory(v->device, im->image, im->memory, offset), "vkBindImageMemory") ||
        !check(v, vkCreateImageView(v->device, &view, NULL, &im->view), "vkCreateImageView")) {
        im->view = VK_NULL_HANDLE;
        free_image(v, im);
        return false;
    }
    if (!v->begin_rendering && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        VkFramebufferCreateInfo fb = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                      .renderPass = format == VK_FORMAT_R8G8B8A8_UNORM ? v->clear_pass : v->lens_pass,
                                      .attachmentCount = 1,
                                      .pAttachments = &im->view,
                                      .width = (uint32_t)w,
                                      .height = (uint32_t)h,
                                      .layers = 1};
        if (!check(v, vkCreateFramebuffer(v->device, &fb, NULL, &im->framebuffer), "vkCreateFramebuffer")) {
            im->framebuffer = VK_NULL_HANDLE;
            free_image(v, im);
            return false;
        }
    }
    im->w = w;
    im->h = h;
    im->active_w = w;
    im->active_h = h;
    im->format = format;
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

static bool make_image(vk *v, image *im, int w, int h, VkFormat format, VkImageUsageFlags usage) {
    return make_image_with_memory(v, im, w, h, format, usage, false);
}

static void free_image(vk *v, image *im) {
    if (im->image == VK_NULL_HANDLE) {
        return;
    }
    if (im->framebuffer) {
        vkDestroyFramebuffer(v->device, im->framebuffer, NULL);
    }
    vkDestroyImageView(v->device, im->view, NULL);
    vkDestroyImage(v->device, im->image, NULL);
    release_image_memory(v, im);
    memset(im, 0, sizeof *im);
}

static VkPipelineStageFlags legacy_stage(VkPipelineStageFlags2 stage, VkPipelineStageFlags empty) {
    VkPipelineStageFlags flags = (VkPipelineStageFlags)stage;
    if (stage & (VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT)) {
        flags |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    return flags ? flags : empty;
}

static VkAccessFlags legacy_access(VkAccessFlags2 access) {
    return (VkAccessFlags)access | ((access & VK_ACCESS_2_SHADER_SAMPLED_READ_BIT) ? VK_ACCESS_SHADER_READ_BIT : 0);
}

/* Each lane submits one command buffer and at most one WSI and one timeline semaphore per direction. */
static VkResult queue_submit(vk *v, VkQueue queue, const VkSubmitInfo2 *info, VkFence fence) {
    if (v->submit2) {
        return v->submit2(queue, 1, info, fence);
    }
    VkSemaphore waits[2], signals[2];
    uint64_t wait_values[2], signal_values[2];
    VkPipelineStageFlags stages[2];
    for (uint32_t i = 0; i < info->waitSemaphoreInfoCount; i++) {
        waits[i] = info->pWaitSemaphoreInfos[i].semaphore;
        wait_values[i] = info->pWaitSemaphoreInfos[i].value;
        stages[i] = legacy_stage(info->pWaitSemaphoreInfos[i].stageMask, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }
    for (uint32_t i = 0; i < info->signalSemaphoreInfoCount; i++) {
        signals[i] = info->pSignalSemaphoreInfos[i].semaphore;
        signal_values[i] = info->pSignalSemaphoreInfos[i].value;
    }
    VkTimelineSemaphoreSubmitInfo timeline = {
        VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = info->waitSemaphoreInfoCount,
        .pWaitSemaphoreValues = wait_values, .signalSemaphoreValueCount = info->signalSemaphoreInfoCount,
        .pSignalSemaphoreValues = signal_values};
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO,
                           .pNext = &timeline,
                           .waitSemaphoreCount = info->waitSemaphoreInfoCount,
                           .pWaitSemaphores = waits,
                           .pWaitDstStageMask = stages,
                           .commandBufferCount = info->commandBufferInfoCount,
                           .pCommandBuffers =
                               info->commandBufferInfoCount ? &info->pCommandBufferInfos[0].commandBuffer : NULL,
                           .signalSemaphoreCount = info->signalSemaphoreInfoCount,
                           .pSignalSemaphores = signals};
    return vkQueueSubmit(queue, 1, &submit, fence);
}

static void submit_image_barriers(vk *v, VkCommandBuffer cmd, VkImageMemoryBarrier2 *barriers, uint32_t count) {
    if (count == 0) {
        return;
    }
    if (v->barrier2) {
        VkDependencyInfo d = {
            VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = count,
            .pImageMemoryBarriers = barriers,
        };
        v->barrier2(cmd, &d);
        return;
    }
    VkImageMemoryBarrier legacy[4 * UMBER_MAX_LENSES];
    VkPipelineStageFlags src_stage = 0, dst_stage = 0;
    for (uint32_t i = 0; i < count; i++) {
        src_stage |= legacy_stage(barriers[i].srcStageMask, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
        dst_stage |= legacy_stage(barriers[i].dstStageMask, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        legacy[i] = (VkImageMemoryBarrier){
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = legacy_access(barriers[i].srcAccessMask),
            .dstAccessMask = legacy_access(barriers[i].dstAccessMask),
            .oldLayout = barriers[i].oldLayout,
            .newLayout = barriers[i].newLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = barriers[i].image,
            .subresourceRange = barriers[i].subresourceRange,
        };
    }
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, count, legacy);
}

static void add_image_barrier(VkImageMemoryBarrier2 *barriers, uint32_t *count, image *im, VkImageLayout layout,
                              VkPipelineStageFlags2 from_stage, VkAccessFlags2 from_access,
                              VkPipelineStageFlags2 to_stage, VkAccessFlags2 to_access) {
    barriers[(*count)++] = (VkImageMemoryBarrier2){
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = from_stage,
        .srcAccessMask = from_access,
        .dstStageMask = to_stage,
        .dstAccessMask = to_access,
        .oldLayout = im->layout,
        .newLayout = layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = im->image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    im->layout = layout;
}

static void move(vk *v, VkCommandBuffer cmd, image *im, VkImageLayout layout, VkPipelineStageFlags2 from_stage,
                 VkAccessFlags2 from_access, VkPipelineStageFlags2 to_stage, VkAccessFlags2 to_access) {
    VkImageMemoryBarrier2 b;
    uint32_t count = 0;
    add_image_barrier(&b, &count, im, layout, from_stage, from_access, to_stage, to_access);
    submit_image_barriers(v, cmd, &b, count);
}

static void write_texture(vk *v, uint32_t index, const image *im, int only_slot) {
    if (!v->bindless) {
        return;
    }
    VkDescriptorImageInfo info = {v->sampler, im->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    int from = only_slot >= 0 ? only_slot : 0;
    int to = only_slot >= 0 ? only_slot + 1 : v->frames;
    for (int s = from; s < to; s++) {
        VkWriteDescriptorSet w = {
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = v->slots[s].set,
            .dstBinding = 1,
            .dstArrayElement = index,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &info,
        };
        vkUpdateDescriptorSets(v->device, 1, &w, 0, NULL);
    }
}

static VkShaderModule module(vk *v, const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    check(v, vkCreateShaderModule(v->device, &info, NULL, &m), "vkCreateShaderModule");
    return m;
}

typedef enum blending { REPLACE, OVER, PUNCH, ADD, DUAL_REPLACE } blending;

static uint32_t cache_config_bits(const vk *v) {
    uint32_t cfg = 0;
    if (v->begin_rendering != NULL) {
        cfg |= CACHE_CFG_DYNAMIC;
    }
    if (v->bindless) {
        cfg |= CACHE_CFG_BINDLESS;
        if (v->api < VK_API_VERSION_1_2) {
            cfg |= CACHE_CFG_BINDLESS11;
        }
    }
    if (v->push_descriptor != NULL) {
        cfg |= CACHE_CFG_LENS_PUSH;
    }
    if (!v->base.no_lenses) {
        cfg |= CACHE_CFG_LENSES;
    }
    if (v->dual_src_blend) {
        cfg |= CACHE_CFG_DUAL_SRC;
    }
    return cfg;
}

static bool cache_cfg_matches(const vk *v, uint32_t pipes) {
    return pipes != 0 && (pipes & CACHE_CFG_MASK) == cache_config_bits(v);
}

static uint32_t cache_glass_pipes(const vk *v) {
    uint32_t pipes = CACHE_PIPE_LENS_DOWN | CACHE_PIPE_LENS_BLUR | CACHE_PIPE_MATERIAL_GLASS;
    if (!v->dual_src_blend) {
        pipes |= CACHE_PIPE_MATERIAL_GLASS_PUNCH;
    }
    return pipes;
}

static bool cache_glass_ready(const vk *v) {
    uint32_t glass = cache_glass_pipes(v);
    return !v->base.no_lenses && (v->cache_made_pipes & glass) == glass;
}

static bool cache_covers_glass(const vk *v, uint32_t pipes) {
    uint32_t glass = cache_glass_pipes(v);
    return cache_cfg_matches(v, pipes) && (pipes & glass) == glass;
}

static void note_cache_pipeline(vk *v) {
    if (v->cache_path == NULL || v->cache_disabled || v->cache_tier >= CACHE_TIER_GLASS) {
        return;
    }
    if (v->cache_tier == CACHE_TIER_NONE) {
        v->cache_dirty = true;
        v->cache_frame_flush = true;
        return;
    }
    if (cache_glass_ready(v) && !cache_covers_glass(v, v->cache_base_pipes)) {
        v->cache_dirty = true;
        v->cache_frame_flush = true;
    }
}

static VkPipeline pipeline(vk *v, VkPipelineLayout layout, VkShaderModule m, const char *vertex, const char *fragment,
                           VkFormat format, blending blend, uint32_t cache_pipe) {
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = m,
         .pName = vertex},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = m,
         .pName = fragment},
    };
    VkPipelineVertexInputStateCreateInfo input = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly = {
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo viewport = {
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo raster = {
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .lineWidth = 1,
    };
    VkPipelineMultisampleStateCreateInfo samples = {
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkBlendFactor src_factor = blend == PUNCH ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
    VkBlendFactor dst_factor = blend == ADD            ? VK_BLEND_FACTOR_ONE
                               : blend == DUAL_REPLACE ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA
                                                       : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    VkPipelineColorBlendAttachmentState attachment = {
        .blendEnable = blend != REPLACE,
        .srcColorBlendFactor = src_factor,
        .dstColorBlendFactor = dst_factor,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = src_factor,
        .dstAlphaBlendFactor = dst_factor,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = 0xf,
    };
    VkPipelineColorBlendStateCreateInfo colour = {
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &attachment,
    };
    VkDynamicState dynamic[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamics = {
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = dynamic,
    };
    VkPipelineRenderingCreateInfo rendering = {
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &format,
    };
    VkGraphicsPipelineCreateInfo info = {
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = v->begin_rendering ? &rendering : NULL,
        .renderPass = format == VK_FORMAT_R8G8B8A8_UNORM ? v->clear_pass : v->lens_pass,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &input,
        .pInputAssemblyState = &assembly,
        .pViewportState = &viewport,
        .pRasterizationState = &raster,
        .pMultisampleState = &samples,
        .pColorBlendState = &colour,
        .pDynamicState = &dynamics,
        .layout = layout,
    };
    VkPipeline p = VK_NULL_HANDLE;
    if (check(v, vkCreateGraphicsPipelines(v->device, v->cache, 1, &info, NULL, &p), "vkCreateGraphicsPipelines") &&
        p != VK_NULL_HANDLE) {
        v->cache_made_pipes |= cache_pipe;
        note_cache_pipeline(v);
    }
    return p;
}

static uint64_t remaining_budget(uint64_t timeout_ns, uint64_t start_ns) {
    if (timeout_ns == UINT64_MAX) {
        return UINT64_MAX;
    }
    if (timeout_ns == 0) {
        return 0;
    }
    uint64_t elapsed = now_ns() - start_ns;
    return elapsed < timeout_ns ? timeout_ns - elapsed : 0;
}

static VkResult check_fence_done_timeout(vk *v, VkFence fence, uint64_t timeout_ns) {
    VkResult done = vkGetFenceStatus(v->device, fence);
    if (done == VK_NOT_READY && timeout_ns > 0) {
        done = vkWaitForFences(v->device, 1, &fence, VK_TRUE, timeout_ns);
    }
    if (done == VK_ERROR_DEVICE_LOST) {
        check(v, done, timeout_ns > 0 ? "vkWaitForFences" : "vkGetFenceStatus");
    }
    return done;
}

static bool reset_or_replace_fence(vk *v, VkFence *fence, bool *signaled) {
    VkResult res = vkResetFences(v->device, 1, fence);
    if (res == VK_SUCCESS) {
        *signaled = false;
        return true;
    }
    if (res == VK_ERROR_DEVICE_LOST) {
        check(v, res, "vkResetFences");
        return false;
    }
    /* The completed fence is idle, so replacing it avoids passing a signaled fence again. */
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fresh = VK_NULL_HANDLE;
    if (vkCreateFence(v->device, &fi, NULL, &fresh) == VK_SUCCESS) {
        vkDestroyFence(v->device, *fence, NULL);
        *fence = fresh;
        *signaled = false;
        return true;
    }
    *signaled = true;
    check(v, res, "vkResetFences");
    return false;
}

static bool settle_slot_timeout(vk *v, int s, uint64_t timeout_ns, bool *timed_out) {
    if (timed_out != NULL) {
        *timed_out = false;
    }
    uint64_t start_ns = timeout_ns != UINT64_MAX && timeout_ns > 0 ? now_ns() : 0;
    slot *r = &v->slots[s];
    lane *l = &v->lanes[r->lane];
    if (r->submitted) {
        uint64_t rem = remaining_budget(timeout_ns, start_ns);
        VkResult done = check_fence_done_timeout(v, r->fence, rem);
        if (done == VK_NOT_READY || done == VK_TIMEOUT) {
            if (timed_out != NULL) {
                *timed_out = true;
            }
            return false;
        }
        /* driver: a lost device runs no further work, so its slot resources may be freed */
        if (done != VK_SUCCESS && done != VK_ERROR_DEVICE_LOST) {
            check(v, done, timeout_ns > 0 ? "vkWaitForFences" : "vkGetFenceStatus");
            return false;
        }
        r->submitted = false;
        if (r->serial > l->completed) {
            l->completed = r->serial;
        }
        if (done == VK_SUCCESS) {
            r->fence_signaled = true;
        }
    }
    if (r->fence_signaled && !v->lost && !reset_or_replace_fence(v, &r->fence, &r->fence_signaled)) {
        return false;
    }
    if (r->acquire_pending) {
        uint64_t rem = remaining_budget(timeout_ns, start_ns);
        VkResult done = check_fence_done_timeout(v, r->acquire_fence, rem);
        if (done == VK_NOT_READY || done == VK_TIMEOUT) {
            if (timed_out != NULL) {
                *timed_out = true;
            }
            return false;
        }
        if (done != VK_SUCCESS && done != VK_ERROR_DEVICE_LOST) {
            check(v, done, timeout_ns > 0 ? "vkWaitForFences" : "vkGetFenceStatus");
            return false;
        }
        r->acquire_pending = false;
        if (done == VK_SUCCESS) {
            r->acquire_fence_signaled = true;
        }
    }
    if (r->acquire_fence_signaled && !v->lost &&
        !reset_or_replace_fence(v, &r->acquire_fence, &r->acquire_fence_signaled)) {
        return false;
    }
    if (r->acquired_unwaited && !v->lost) {
        VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore fresh = VK_NULL_HANDLE;
        if (!check(v, vkCreateSemaphore(v->device, &sci, NULL, &fresh), "vkCreateSemaphore")) {
            return false;
        }
        vkDestroySemaphore(v->device, r->acquired, NULL);
        r->acquired = fresh;
        r->acquired_unwaited = false;
    }
    for (uint32_t i = 0; i < r->done_count; i++) {
        let_staging_go(v, &r->done[i]);
    }
    free(r->done);
    r->done = NULL;
    r->done_count = 0;
    for (uint32_t i = 0; i < v->retired_count;) {
        if (v->retired[i].serial[FRONT] <= v->lanes[FRONT].completed &&
            v->retired[i].serial[BACKGROUND] <= v->lanes[BACKGROUND].completed) {
            free_image(v, &v->retired[i].im);
            free_buffer(v, &v->retired[i].buf);
            v->retired[i] = v->retired[--v->retired_count];
        } else {
            i++;
        }
    }
    return true;
}

static bool settle_slot(vk *v, int s, bool wait) {
    return settle_slot_timeout(v, s, wait ? UINT64_MAX : 0, NULL);
}

static bool settle(vk *v, int s) {
    return settle_slot(v, s, true);
}

typedef enum settle_outcome {
    SETTLE_OK = 0,
    SETTLE_TIMEOUT,
    SETTLE_ERROR,
} settle_outcome;

static settle_outcome settle_slots_bounded(vk *v, int first, int end, uint64_t timeout_ns, uint64_t start_ns);
static settle_outcome wait_all_present_fences_bounded(vk *v, uint64_t timeout_ns, uint64_t start_ns);

static void retire_both(vk *v, image *im, buffer *buf) {
    bool has_image = im != NULL && im->image != VK_NULL_HANDLE;
    bool has_buffer = buf != NULL && buf->buffer != VK_NULL_HANDLE;
    if (!has_image && !has_buffer) {
        return;
    }
    if (v->retired_count == v->retired_capacity) {
        uint32_t needed = 0;
        uint32_t capacity = 0;
        size_t bytes = 0;
        bool ok = umber_base_add_u32(v->retired_count, 1u, &needed) &&
                  umber_base_grow_cap_u32(v->retired_capacity, needed, 64u, UINT32_MAX, &capacity) &&
                  umber_base_mul_size((size_t)capacity, sizeof *v->retired, &bytes);
        retired *grown = ok ? realloc(v->retired, bytes) : NULL;
        if (grown == NULL) {
            VkResult idle = VK_ERROR_OUT_OF_HOST_MEMORY;
            if (!v->abandoned_device) {
                uint64_t start_ns = now_ns();
                if (settle_slots_bounded(v, 0, SLOTS, TEARDOWN_FENCE_TIMEOUT_NS, start_ns) == SETTLE_OK &&
                    wait_all_present_fences_bounded(v, TEARDOWN_FENCE_TIMEOUT_NS, start_ns) == SETTLE_OK) {
                    idle = v->device_lost ? VK_ERROR_DEVICE_LOST : vkDeviceWaitIdle(v->device);
                }
            }
            if (idle == VK_ERROR_DEVICE_LOST) {
                mark_device_lost(v);
            }
            if (idle == VK_SUCCESS || v->device_lost) {
                if (has_image) {
                    free_image(v, im);
                }
                if (has_buffer) {
                    free_buffer(v, buf);
                }
            } else {
                v->abandoned_device = true;
                v->unrecoverable = true;
                v->lost = true;
                if (v->error[0] == '\0') {
                    snprintf(v->error, sizeof v->error, "active GPU work could not be confirmed idle");
                }
                if (has_image) {
                    memset(im, 0, sizeof *im);
                }
                if (has_buffer) {
                    memset(buf, 0, sizeof *buf);
                }
            }
            return;
        }
        v->retired = grown;
        v->retired_capacity = capacity;
    }
    v->retired[v->retired_count++] = (retired){
        has_image ? *im : (image){0},
        has_buffer ? *buf : (buffer){0},
        {v->lanes[FRONT].submitted, v->lanes[BACKGROUND].submitted},
    };
    if (has_image) {
        memset(im, 0, sizeof *im);
    }
    if (has_buffer) {
        memset(buf, 0, sizeof *buf);
    }
}

static void retire(vk *v, image *im) {
    if (!v->abandoned_device && v->lanes[FRONT].submitted == v->lanes[FRONT].completed &&
        v->lanes[BACKGROUND].submitted == v->lanes[BACKGROUND].completed) {
        free_image(v, im);
    } else {
        retire_both(v, im, NULL);
    }
}

static bool signalled(vk *v, VkFence fence) {
    VkResult r = vkGetFenceStatus(v->device, fence);
    if (r == VK_ERROR_DEVICE_LOST) {
        check(v, r, "vkGetFenceStatus");
    }
    return r == VK_SUCCESS || r == VK_ERROR_DEVICE_LOST;
}

static bool finished(vk *v, int s) {
    return settle_slot(v, s, false);
}

static bool surface_check(vk *v, target *t, VkResult r, const char *what) {
    if (r == VK_ERROR_SURFACE_LOST_KHR) {
        if (!t->surface_lost) {
            snprintf(v->error, sizeof v->error, "%s: the window's surface was lost (VkResult %d)", what, r);
        }
        t->surface_lost = true;
        return false;
    }
    return check(v, r, what);
}

static void drop_presentation(vk *v, const presented *g) {
    for (uint32_t k = 0; k < g->framebuffer_count; k++) {
        vkDestroyFramebuffer(v->device, g->framebuffers[k], NULL);
    }
    for (uint32_t k = 0; k < g->view_count; k++) {
        vkDestroyImageView(v->device, g->views[k], NULL);
    }
    for (uint32_t f = 0; f < g->fence_count; f++) {
        vkDestroyFence(v->device, g->fences[f], NULL);
    }
    for (uint32_t k = 0; k < g->semaphore_count; k++) {
        vkDestroySemaphore(v->device, g->semaphores[k], NULL);
    }
    if (g->swapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(v->device, g->swapchain, NULL);
    }
    if (g->surface != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(v->instance, g->surface, NULL);
    }
}

static void transfer_surface_if_referenced(vk *v, presented *g) {
    if (g->surface == VK_NULL_HANDLE) {
        return;
    }
    for (uint32_t j = 0; j < v->presented_count; j++) {
        presented *other = &v->presented[j];
        if (other != g && other->parent_surface == g->surface && other->swapchain != VK_NULL_HANDLE) {
            other->surface = g->surface;
            g->surface = VK_NULL_HANDLE;
            return;
        }
    }
}

static void drop_all_presentation(vk *v) {
    for (uint32_t i = 0; i < v->presented_count; i++) {
        VkSurfaceKHR surface = v->presented[i].surface;
        v->presented[i].surface = VK_NULL_HANDLE;
        drop_presentation(v, &v->presented[i]);
        v->presented[i].surface = surface;
    }
    for (uint32_t i = 0; i < v->presented_count; i++) {
        if (v->presented[i].surface != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(v->instance, v->presented[i].surface, NULL);
        }
    }
    v->presented_count = 0;
}

static presented *let_presentation_go(vk *v, presented *at, bool allow_inline_fallback) {
    presented *g = at;
    if (v->presented_count == v->presented_capacity) {
        uint32_t needed = 0;
        uint32_t capacity = 0;
        size_t bytes = 0;
        if (umber_base_add_u32(v->presented_count, 1u, &needed) &&
            umber_base_grow_cap_u32(v->presented_capacity, needed, 8u, UINT32_MAX, &capacity) &&
            umber_base_mul_size((size_t)capacity, sizeof *v->presented, &bytes)) {
            presented *grown = NULL;
            if (v->presented == v->presented_inline) {
                grown = malloc(bytes);
                if (grown != NULL) {
                    memcpy(grown, v->presented_inline, (size_t)v->presented_count * sizeof *grown);
                }
            } else {
                grown = realloc(v->presented, bytes);
            }
            if (grown != NULL) {
                v->presented = grown;
                v->presented_capacity = capacity;
            }
        }
    }
    if (v->presented_count == v->presented_capacity && allow_inline_fallback && v->presented == NULL) {
        v->presented = v->presented_inline;
        v->presented_capacity = (uint32_t)(sizeof v->presented_inline / sizeof *v->presented_inline);
    }
    if (v->presented_count < v->presented_capacity) {
        g = &v->presented[v->presented_count++];
    }
    memset(g, 0, sizeof *g);
    g->serial = v->lanes[FRONT].submitted;
    return g;
}

static void reclaim_presentation_bounded(vk *v, bool device_idled, bool queue_idled, bool wait_fences);
static void reclaim_presentation(vk *v, bool idle);

static bool has_deferred_idle_presentation(const vk *v) {
    for (uint32_t i = 0; i < v->presented_count; i++) {
        if (v->presented[i].needs_idle) {
            return true;
        }
    }
    return false;
}

static settle_outcome settle_slots_bounded(vk *v, int first, int end, uint64_t timeout_ns, uint64_t start_ns) {
    settle_outcome out = SETTLE_OK;
    for (int s = first; s < end; s++) {
        slot *r = &v->slots[s];
        if (!r->submitted && !r->acquire_pending) {
            continue;
        }
        uint64_t rem = remaining_budget(timeout_ns, start_ns);
        bool slot_to = false;
        if (!settle_slot_timeout(v, s, rem, &slot_to)) {
            if (v->device_lost) {
                continue;
            }
            if (!slot_to) {
                return SETTLE_ERROR;
            }
            if (r->submitted || r->acquire_pending) {
                out = SETTLE_TIMEOUT;
            }
        }
    }
    return v->device_lost ? SETTLE_OK : out;
}

static bool wait_presentation_fences_bounded(vk *v, presented *g, uint64_t timeout_ns, uint64_t start_ns) {
    if (v->device_lost || g->fence_count == 0) {
        return true;
    }
    uint64_t rem = remaining_budget(timeout_ns, start_ns);
    VkResult wf = rem > 0 ? vkWaitForFences(v->device, g->fence_count, g->fences, VK_TRUE, rem) : VK_TIMEOUT;
    if (wf == VK_ERROR_DEVICE_LOST) {
        mark_device_lost(v);
        return true;
    }
    if (wf == VK_SUCCESS) {
        return true;
    }
    if (wf != VK_TIMEOUT) {
        check(v, wf, "a present's vkWaitForFences");
    }
    return false;
}

static settle_outcome wait_all_present_fences_bounded(vk *v, uint64_t timeout_ns, uint64_t start_ns) {
    if (v->device_lost) {
        return SETTLE_OK;
    }
    settle_outcome out = SETTLE_OK;
    for (uint32_t i = 0; i < v->presented_count; i++) {
        presented *g = &v->presented[i];
        if (g->fence_count == 0) {
            continue;
        }
        uint64_t rem = remaining_budget(timeout_ns, start_ns);
        VkResult wf = rem > 0 ? vkWaitForFences(v->device, g->fence_count, g->fences, VK_TRUE, rem) : VK_TIMEOUT;
        if (wf == VK_ERROR_DEVICE_LOST) {
            mark_device_lost(v);
            return SETTLE_OK;
        }
        if (wf == VK_TIMEOUT) {
            out = SETTLE_TIMEOUT;
        } else if (wf != VK_SUCCESS) {
            check(v, wf, "a present's vkWaitForFences");
            return SETTLE_ERROR;
        }
    }
    for (target *t = v->targets; t != NULL; t = t->next) {
        for (uint32_t i = 0; i < t->swap_count; i++) {
            if (t->presented[i] == VK_NULL_HANDLE) {
                continue;
            }
            uint64_t rem = remaining_budget(timeout_ns, start_ns);
            VkResult wf = check_fence_done_timeout(v, t->presented[i], rem);
            if (wf == VK_ERROR_DEVICE_LOST) {
                return SETTLE_OK;
            }
            if (wf == VK_TIMEOUT) {
                out = SETTLE_TIMEOUT;
            } else if (wf != VK_SUCCESS) {
                check(v, wf, "a present's vkWaitForFences");
                return SETTLE_ERROR;
            }
        }
    }
    return v->device_lost ? SETTLE_OK : out;
}

static void abandon_unconfirmed_idle(vk *v) {
    v->abandoned_device = true;
    v->unrecoverable = true;
    v->lost = true;
    if (v->error[0] == '\0') {
        snprintf(v->error, sizeof v->error, "active GPU work could not be confirmed idle");
    }
}

static settle_outcome reclaim_idle_presentation(vk *v, uint64_t budget_ns, uint64_t start_ns) {
    if (v->abandoned_device) {
        return SETTLE_ERROR;
    }
    settle_outcome got = settle_slots_bounded(v, 0, SLOTS, budget_ns, start_ns);
    if (got != SETTLE_OK) {
        return got;
    }
    settle_outcome pres = wait_all_present_fences_bounded(v, budget_ns, start_ns);
    if (pres != SETTLE_OK) {
        return pres;
    }
    if (v->device_lost || v->lost) {
        reclaim_presentation_bounded(v, true, true, false);
        return SETTLE_ERROR;
    }
    VkResult idle = vkDeviceWaitIdle(v->device);
    if (idle == VK_ERROR_DEVICE_LOST) {
        mark_device_lost(v);
        reclaim_presentation_bounded(v, true, true, false);
        return SETTLE_ERROR;
    }
    if (idle != VK_SUCCESS) {
        abandon_unconfirmed_idle(v);
        return SETTLE_ERROR;
    }
    reclaim_presentation_bounded(v, true, true, true);
    return SETTLE_OK;
}

static void let_presentation_now(vk *v, presented *g) {
    if (v->abandoned_device) {
        return;
    }
    uint64_t start_ns = now_ns();
    int end_slot = (g->needs_idle || !v->own_queue) ? SLOTS : RING;
    settle_outcome got = settle_slots_bounded(v, 0, end_slot, TEARDOWN_FENCE_TIMEOUT_NS, start_ns);
    bool settled = got == SETTLE_OK && wait_presentation_fences_bounded(v, g, TEARDOWN_FENCE_TIMEOUT_NS, start_ns) &&
                   wait_all_present_fences_bounded(v, TEARDOWN_FENCE_TIMEOUT_NS, start_ns) == SETTLE_OK;
    bool did_device_idle = v->device_lost;
    bool did_queue_idle = v->device_lost;
    if (settled && !v->device_lost) {
        if (g->needs_idle) {
            VkResult idle = vkDeviceWaitIdle(v->device);
            if (idle == VK_ERROR_DEVICE_LOST) {
                mark_device_lost(v);
                did_device_idle = true;
                did_queue_idle = true;
            } else if (idle == VK_SUCCESS) {
                did_device_idle = true;
                did_queue_idle = true;
            } else {
                settled = false;
            }
        } else {
            VkResult qidle = vkQueueWaitIdle(v->lanes[FRONT].queue);
            if (qidle == VK_ERROR_DEVICE_LOST) {
                mark_device_lost(v);
                did_device_idle = true;
                did_queue_idle = true;
            } else if (qidle == VK_SUCCESS) {
                did_queue_idle = true;
            } else {
                settled = false;
            }
        }
    }
    if (!settled) {
        abandon_unconfirmed_idle(v);
        return;
    }
    transfer_surface_if_referenced(v, g);
    drop_presentation(v, g);
    if (v->presented_count > 0) {
        reclaim_presentation_bounded(v, did_device_idle, did_queue_idle, true);
    }
}

static void retire_presentation_surface(vk *v, target *t, VkSwapchainKHR swapchain, VkSurfaceKHR surface, bool defer) {
    bool unused_swap = surface == VK_NULL_HANDLE && !t->swap_used;
    bool allow_inline = defer && surface == VK_NULL_HANDLE && !v->abandoned_device;
    presented spare = {0};
    presented *g = unused_swap ? &spare : defer ? let_presentation_go(v, &spare, allow_inline) : &spare;
    g->swapchain = swapchain;
    g->surface = surface;
    g->parent_surface = surface != VK_NULL_HANDLE ? surface : t->surface;
    g->needs_idle = !v->present_fences;
    for (uint32_t i = 0; i < t->swap_count; i++) {
        if (t->swap_framebuffers[i] != VK_NULL_HANDLE) {
            g->framebuffers[g->framebuffer_count++] = t->swap_framebuffers[i];
        }
        if (t->swap_views[i] != VK_NULL_HANDLE) {
            g->views[g->view_count++] = t->swap_views[i];
        }
        if (t->rendered[i] != VK_NULL_HANDLE) {
            g->semaphores[g->semaphore_count++] = t->rendered[i];
        }
        if (t->presented[i] != VK_NULL_HANDLE) {
            g->fences[g->fence_count++] = t->presented[i];
        }
        t->swap_framebuffers[i] = VK_NULL_HANDLE;
        t->swap_views[i] = VK_NULL_HANDLE;
        t->rendered[i] = VK_NULL_HANDLE;
        t->presented[i] = VK_NULL_HANDLE;
    }
    t->swap_count = 0;
    t->swap_direct = false;
    t->swap_used = false;
    if (unused_swap) {
        drop_presentation(v, g);
    } else if (g == &spare) {
        let_presentation_now(v, g);
    }
}

static void reclaim_presentation_bounded(vk *v, bool device_idled, bool queue_idled, bool wait_fences) {
    if (v->abandoned_device) {
        return;
    }
    uint64_t start_ns = wait_fences ? now_ns() : 0;
    for (uint32_t i = 0; i < v->presented_count;) {
        presented *g = &v->presented[i];
        bool ready_for_fences =
            device_idled || (!g->needs_idle && (queue_idled || v->lanes[FRONT].completed >= g->serial));
        bool wf_failed = false;
        if (wait_fences && ready_for_fences && !v->device_lost && g->fence_count > 0) {
            uint64_t rem = remaining_budget(TEARDOWN_FENCE_TIMEOUT_NS, start_ns);
            VkResult wf = rem > 0 ? vkWaitForFences(v->device, g->fence_count, g->fences, VK_TRUE, rem) : VK_TIMEOUT;
            if (wf == VK_ERROR_DEVICE_LOST) {
                mark_device_lost(v);
            } else if (wf == VK_TIMEOUT) {
                wf_failed = true;
            } else if (wf != VK_SUCCESS) {
                check(v, wf, "a present's vkWaitForFences");
                wf_failed = true;
            }
        }
        bool done = v->device_lost || (!wf_failed && ready_for_fences && !v->abandoned_device);
        for (uint32_t f = 0; f < g->fence_count && done && !v->device_lost; f++) {
            done = signalled(v, g->fences[f]);
        }
        if (!done) {
            i++;
            continue;
        }
        transfer_surface_if_referenced(v, g);
        drop_presentation(v, g);
        v->presented[i] = v->presented[--v->presented_count];
    }
}

static void reclaim_presentation(vk *v, bool idle) {
    reclaim_presentation_bounded(v, idle, idle, idle);
}

static bool idle_front_queue_for_presentation(vk *v, uint64_t start_ns) {
    if (v->abandoned_device) {
        return false;
    }
    if (v->device_lost) {
        return true;
    }
    if (wait_all_present_fences_bounded(v, TEARDOWN_FENCE_TIMEOUT_NS, start_ns) != SETTLE_OK) {
        return false;
    }
    if (v->device_lost) {
        return true;
    }
    VkResult qidle = vkQueueWaitIdle(v->lanes[FRONT].queue);
    if (qidle == VK_ERROR_DEVICE_LOST) {
        mark_device_lost(v);
        return true;
    }
    return qidle == VK_SUCCESS;
}

static VkFence present_fence(vk *v, target *t, uint32_t swap) {
    if (v->abandoned_device) {
        return VK_NULL_HANDLE;
    }
    VkFence *f = &t->presented[swap];
    if (*f != VK_NULL_HANDLE && vkGetFenceStatus(v->device, *f) == VK_SUCCESS) {
        if (vkResetFences(v->device, 1, f) == VK_SUCCESS) {
            return *f;
        }
        vkDestroyFence(v->device, *f, NULL);
        *f = VK_NULL_HANDLE;
    }
    if (*f != VK_NULL_HANDLE) {
        presented spare = {0};
        presented *g = let_presentation_go(v, &spare, false);
        g->fences[g->fence_count++] = *f;
        *f = VK_NULL_HANDLE;
        if (g == &spare) {
            let_presentation_now(v, g);
        }
        if (v->abandoned_device) {
            return VK_NULL_HANDLE;
        }
    }
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!check(v, vkCreateFence(v->device, &fi, NULL, f), "the present's fence: vkCreateFence")) {
        *f = VK_NULL_HANDLE;
    }
    return *f;
}

static void abandon_present(vk *v, target *t, uint32_t swap) {
    if (!v->abandoned_device && t->presented[swap] != VK_NULL_HANDLE) {
        vkDestroyFence(v->device, t->presented[swap], NULL);
    }
    t->presented[swap] = VK_NULL_HANDLE;
    t->stale = true;
}

/* driver: Vulkan enqueues the present's synchronization operations even for some WSI errors. */
static bool present_wait_enqueued(VkResult result) {
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR || result == VK_ERROR_OUT_OF_DATE_KHR ||
           result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT;
}

static bool make_target_image(vk *v, target *t, int w, int h) {
    if (v->abandoned_device || !render_target_fits(v, w, h)) {
        return false;
    }
    retire(v, &t->image);
    retire(v, &t->scratch);
    if (v->abandoned_device) {
        return false;
    }
    if (!make_image(v, &t->image, w, h, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return false;
    }
    t->w = w;
    t->h = h;
    return true;
}

static bool fit_target_scratch(vk *v, target *t) {
    if (t->scratch.image != VK_NULL_HANDLE && t->scratch.w == t->w && t->scratch.h == t->h) {
        return true;
    }
    if (v->abandoned_device || !render_target_fits(v, t->w, t->h)) {
        return false;
    }
    retire(v, &t->scratch);
    if (v->abandoned_device) {
        return false;
    }
    return make_image(v, &t->scratch, t->w, t->h, VK_FORMAT_R8G8B8A8_UNORM,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
}

static bool enumerate_surface_formats(VkPhysicalDevice physical, VkSurfaceKHR surface, VkSurfaceFormatKHR **out,
                                      uint32_t *count_out, VkResult *query_result_out, char *why, size_t why_size) {
    *out = NULL;
    *count_out = 0;
    *query_result_out = VK_SUCCESS;
    VkSurfaceFormatKHR *formats = NULL;
    for (int attempt = 0; attempt < 8; attempt++) {
        uint32_t n = 0;
        VkResult listed = vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &n, NULL);
        if (listed != VK_SUCCESS) {
            free(formats);
            *query_result_out = listed;
            snprintf(why, why_size, "vkGetPhysicalDeviceSurfaceFormatsKHR: VkResult %d%s", listed,
                     result_meaning(listed));
            return false;
        }
        if (n == 0) {
            free(formats);
            snprintf(why, why_size, "the surface offers no format");
            return false;
        }
        free(formats);
        formats = calloc(n, sizeof *formats);
        if (formats == NULL) {
            *query_result_out = VK_ERROR_OUT_OF_HOST_MEMORY;
            snprintf(why, why_size, "surface formats: no memory");
            return false;
        }
        uint32_t got = n;
        listed = vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &got, formats);
        if (listed == VK_INCOMPLETE) {
            if (attempt == 7 && got > 0) {
                *out = formats;
                *count_out = got;
                return true;
            }
            continue;
        }
        if (listed != VK_SUCCESS) {
            free(formats);
            *query_result_out = listed;
            snprintf(why, why_size, "vkGetPhysicalDeviceSurfaceFormatsKHR: VkResult %d%s", listed,
                     result_meaning(listed));
            return false;
        }
        if (got == 0) {
            free(formats);
            snprintf(why, why_size, "the surface offers no format");
            return false;
        }
        *out = formats;
        *count_out = got;
        return true;
    }
    free(formats);
    snprintf(why, why_size, "the surface offers no format");
    return false;
}

static bool pick_surface_format(VkPhysicalDevice physical, const target *t, const VkSurfaceCapabilitiesKHR *caps,
                                VkSurfaceFormatKHR *chosen_out, bool *direct_out, char *offered, size_t offered_size,
                                VkResult *query_result_out, char *why, size_t why_size) {
    VkSurfaceFormatKHR *formats = NULL;
    uint32_t n = 0;
    if (!enumerate_surface_formats(physical, t->surface, &formats, &n, query_result_out, why, why_size)) {
        return false;
    }
    VkSurfaceFormatKHR chosen = formats[0];
    const VkFormat wanted[3] = {t->wanted_format, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM};
    for (int w = 2; w >= (t->wanted_format != VK_FORMAT_UNDEFINED ? 0 : 1); w--) {
        for (uint32_t i = 0; i < n; i++) {
            if (formats[i].format == wanted[w] && formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                chosen = formats[i];
            }
        }
    }
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(physical, chosen.format, &fp);
    if (!(caps->supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        free(formats);
        snprintf(why, why_size, "the swapchain's images (format %d) cannot be blitted to", chosen.format);
        return false;
    }
    if (chosen_out != NULL) {
        *chosen_out = chosen;
    }
    if (direct_out != NULL) {
        *direct_out = chosen.format == VK_FORMAT_R8G8B8A8_UNORM &&
                      (caps->supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0 &&
                      (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0 &&
                      (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
    }
    if (offered != NULL && offered_size > 0) {
        offered[0] = '\0';
        for (uint32_t i = 0; i < n; i++) {
            size_t used = strlen(offered);
            snprintf(offered + used, offered_size - used, "%s%d", i ? "," : "", formats[i].format);
        }
    }
    free(formats);
    return true;
}

static bool choose_surface_format(vk *v, target *t, const VkSurfaceCapabilitiesKHR *caps, VkSurfaceFormatKHR *chosen,
                                  bool *direct_out, char *offered, size_t offered_size) {
    VkResult query_result = VK_SUCCESS;
    char why[sizeof v->error] = "";
    if (pick_surface_format(v->physical, t, caps, chosen, direct_out, offered, offered_size, &query_result, why,
                            sizeof why)) {
        return true;
    }
    if (query_result != VK_SUCCESS) {
        return surface_check(v, t, query_result, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    }
    snprintf(v->error, sizeof v->error, "%s", why);
    return false;
}

static bool choose_present_mode(vk *v, target *t, VkPresentModeKHR *mode) {
    VkPresentModeKHR modes[16];
    uint32_t mn = 16;
    VkResult listed = vkGetPhysicalDeviceSurfacePresentModesKHR(v->physical, t->surface, &mn, modes);
    if (listed != VK_INCOMPLETE && !surface_check(v, t, listed, "vkGetPhysicalDeviceSurfacePresentModesKHR")) {
        return false;
    }
    *mode = VK_PRESENT_MODE_FIFO_KHR;
    if (!t->vsync) {
        const VkPresentModeKHR wanted_modes[2] = {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
        for (int w = 1; w >= 0; w--) {
            for (uint32_t i = 0; i < mn; i++) {
                if (modes[i] == wanted_modes[w]) {
                    *mode = wanted_modes[w];
                }
            }
        }
    }
    return true;
}

static VkCompositeAlphaFlagBitsKHR choose_composite_alpha(target *t, const VkSurfaceCapabilitiesKHR *caps) {
    t->alpha_offered = (caps->supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) != 0;
    if (t->transparent && t->alpha_offered) {
        return VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    }
    if (!(caps->supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        return VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    }
    return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
}

static bool make_swap_resources(vk *v, target *t, VkFormat format, VkExtent2D extent, bool direct) {
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < t->swap_count; i++) {
        if (!check(v, vkCreateSemaphore(v->device, &si, NULL, &t->rendered[i]), "vkCreateSemaphore")) {
            t->rendered[i] = VK_NULL_HANDLE;
            return false;
        }
        if (!direct) {
            continue;
        }
        VkImageViewCreateInfo view = {
            VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = t->swap_images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        if (!check(v, vkCreateImageView(v->device, &view, NULL, &t->swap_views[i]), "swapchain vkCreateImageView")) {
            t->swap_views[i] = VK_NULL_HANDLE;
            return false;
        }
        if (!v->begin_rendering) {
            VkFramebufferCreateInfo fb = {
                VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                .renderPass = v->clear_pass,
                .attachmentCount = 1,
                .pAttachments = &t->swap_views[i],
                .width = extent.width,
                .height = extent.height,
                .layers = 1,
            };
            if (!check(v, vkCreateFramebuffer(v->device, &fb, NULL, &t->swap_framebuffers[i]),
                       "swapchain vkCreateFramebuffer")) {
                t->swap_framebuffers[i] = VK_NULL_HANDLE;
                return false;
            }
        }
    }
    t->swap_direct = direct;
    return true;
}

static VkExtent2D swapchain_extent(const target *t, const VkSurfaceCapabilitiesKHR *caps) {
    uint32_t fallback_w = t->w > 0 ? (uint32_t)t->w : 1u;
    uint32_t fallback_h = t->h > 0 ? (uint32_t)t->h : 1u;
    VkExtent2D extent = caps->currentExtent.width != UINT32_MAX && caps->currentExtent.height != UINT32_MAX
                            ? caps->currentExtent
                            : (VkExtent2D){fallback_w, fallback_h};
    if (extent.width < caps->minImageExtent.width) {
        extent.width = caps->minImageExtent.width;
    }
    if (extent.height < caps->minImageExtent.height) {
        extent.height = caps->minImageExtent.height;
    }
    if (extent.width > caps->maxImageExtent.width) {
        extent.width = caps->maxImageExtent.width;
    }
    if (extent.height > caps->maxImageExtent.height) {
        extent.height = caps->maxImageExtent.height;
    }
    return extent;
}

static const char *present_wait_name(enum present_wait_mode mode) {
    return mode == PRESENT_WAIT_V2 ? "wait2" : mode == PRESENT_WAIT_V1 ? "wait1" : "off";
}

static void reset_present_wait_state(target *t) {
    t->present_wait_mode = PRESENT_WAIT_OFF;
    t->present_id_next = 1;
    t->last_present_id = 0;
}

static enum present_wait_mode surface_present_wait_mode(vk *v, target *t, VkSwapchainCreateFlagsKHR *flags) {
    if (v->present_wait_v2 && v->get_surface_capabilities2 != NULL && v->wait_for_present2 != NULL) {
        VkSurfaceCapabilitiesPresentWait2KHR wait2 = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR};
        VkSurfaceCapabilitiesPresentId2KHR id2 = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR,
                                                  .pNext = &wait2};
        VkSurfaceCapabilities2KHR caps2 = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, .pNext = &id2};
        VkPhysicalDeviceSurfaceInfo2KHR info2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR,
                                                 .surface = t->surface};
        if (v->get_surface_capabilities2(v->physical, &info2, &caps2) == VK_SUCCESS && id2.presentId2Supported &&
            wait2.presentWait2Supported) {
            *flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR | VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
            return PRESENT_WAIT_V2;
        }
    }
    if (v->present_wait_v1 && v->wait_for_present != NULL) {
        return PRESENT_WAIT_V1;
    }
    return PRESENT_WAIT_OFF;
}

static void describe_target_swapchain(target *t, const char *offered, VkPresentModeKHR mode,
                                      VkCompositeAlphaFlagBitsKHR alpha, VkExtent2D extent, VkFormat format) {
    snprintf(t->described, sizeof t->described,
             "offered=%s present=%s alpha=%s swapchain=%ux%u format=%d images=%u made=%u present_wait=%s", offered,
             mode == VK_PRESENT_MODE_FIFO_KHR      ? "fifo"
             : mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox"
                                                   : "immediate",
             alpha == VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR ? "premultiplied"
             : alpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR       ? "opaque"
                                                                : "inherit",
             extent.width, extent.height, format, t->swap_count, t->made, present_wait_name(t->present_wait_mode));
}

static bool target_is_stale(const target *t, const umber_plan *plan) {
    return plan != NULL && !plan->replay && t->base.stale_check != NULL && t->base.stale_check(t->base.stale_ctx);
}

/* Rebuilds T's swapchain; returns true with *EMPTY set when the surface has no area, and sets *STALE when
   the frame went stale during swapchain creation (deferring retirement so a stale drop never idles the device). */
static bool make_swapchain(vk *v, target *t, const umber_plan *plan, bool *empty, bool *stale) {
    *empty = false;
    if (stale != NULL) {
        *stale = false;
    }
    if (v->abandoned_device || v->unrecoverable) {
        return false;
    }
    VkSurfaceCapabilitiesKHR caps;
    if (!surface_check(v, t, vkGetPhysicalDeviceSurfaceCapabilitiesKHR(v->physical, t->surface, &caps),
                       "surface capabilities")) {
        return false;
    }
    VkExtent2D extent = swapchain_extent(t, &caps);
    if (extent.width == 0 || extent.height == 0) {
        *empty = true;
        return true;
    }
    if (!render_extent_fits(v, extent.width, extent.height)) {
        return false;
    }
    if ((t->image.image == VK_NULL_HANDLE || (int)extent.width != t->w || (int)extent.height != t->h) &&
        !make_target_image(v, t, (int)extent.width, (int)extent.height)) {
        return false;
    }
    VkSurfaceFormatKHR chosen;
    bool can_direct = false;
    char offered[256];
    VkPresentModeKHR mode;
    if (!choose_surface_format(v, t, &caps, &chosen, &can_direct, offered, sizeof offered) ||
        !choose_present_mode(v, t, &mode)) {
        return false;
    }
    VkCompositeAlphaFlagBitsKHR alpha = choose_composite_alpha(t, &caps);
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && count > caps.maxImageCount) {
        count = caps.maxImageCount;
    }
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
#ifdef __ANDROID__
    /* platform: let SurfaceFlinger rotate the presented image rather than pre-rotating draw commands. */
    if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) {
        transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    }
#endif
    VkSwapchainCreateFlagsKHR swap_flags = 0;
    enum present_wait_mode swap_wait_mode = surface_present_wait_mode(v, t, &swap_flags);
    VkSwapchainKHR old = t->swapchain;
    VkSwapchainCreateInfoKHR info = {
        VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .flags = swap_flags,
        .surface = t->surface,
        .minImageCount = count,
        .imageFormat = chosen.format,
        .imageColorSpace = chosen.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) |
                      (can_direct ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0),
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = transform,
        .compositeAlpha = alpha,
        .presentMode = mode,
        .clipped = VK_TRUE,
        .oldSwapchain = old,
    };
    VkResult made = vkCreateSwapchainKHR(v->device, &info, NULL, &t->swapchain);
    bool became_stale = stale != NULL && target_is_stale(t, plan);
    if (old != VK_NULL_HANDLE || t->swap_count > 0) {
        retire_presentation_surface(v, t, old, VK_NULL_HANDLE, true);
    }
    reset_present_wait_state(t);
    if (v->abandoned_device || v->unrecoverable) {
        return false;
    }
    if (made != VK_SUCCESS) {
        t->swapchain = VK_NULL_HANDLE;
        return surface_check(v, t, made, "vkCreateSwapchainKHR");
    }
    uint32_t swap_count = MAX_SWAP;
    if (!check(v, vkGetSwapchainImagesKHR(v->device, t->swapchain, &swap_count, t->swap_images), "swapchain images")) {
        return false;
    }
    t->swap_count = swap_count;
    t->swap_format = chosen.format;
    t->swap_readable = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (!make_swap_resources(v, t, chosen.format, extent, can_direct)) {
        return false;
    }
    t->present_wait_mode = swap_wait_mode;
    t->stale = false;
    t->made++;
    describe_target_swapchain(t, offered, mode, alpha, extent, chosen.format);
    if (stale != NULL) {
        *stale = became_stale;
    }
    return true;
}

static const umber_backend_ops OPS;
static char *cache_name(const char *dir, const VkPhysicalDeviceProperties *props, const char *suffix);
static void load_cache(vk *v, const VkPhysicalDeviceProperties *props);
static int make_on_thread(void *data);
static bool pipelines_ready(vk *v);
static bool frame_pipelines(vk *v, const umber_plan *plan);
static bool surviving_pipelines(vk *v, const umber_plan *plan, bool allow_undersized_materials,
                                bool *saw_undersized_materials);

static uint32_t offered(vk *v, VkPhysicalDevice physical, const char *const *names, uint32_t count) {
    uint32_t n = 0;
    VkResult r = physical != VK_NULL_HANDLE ? vkEnumerateDeviceExtensionProperties(physical, NULL, &n, NULL)
                                            : vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
    const char *what = physical != VK_NULL_HANDLE ? "the device's extensions" : "the instance's extensions";
    if (!check(v, r, what)) {
        return 0;
    }
    VkExtensionProperties *all = calloc(n ? n : 1, sizeof *all);
    if (all == NULL) {
        starve(v, what);
        return 0;
    }
    r = physical != VK_NULL_HANDLE ? vkEnumerateDeviceExtensionProperties(physical, NULL, &n, all)
                                   : vkEnumerateInstanceExtensionProperties(NULL, &n, all);
    uint32_t mask = 0;
    if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
        for (uint32_t i = 0; i < n; i++) {
            for (uint32_t j = 0; j < count; j++) {
                if (strcmp(all[i].extensionName, names[j]) == 0) {
                    mask |= 1u << j;
                }
            }
        }
    } else {
        check(v, r, what);
    }
    free(all);
    return mask;
}

enum pick_mode { PICK_ANY, PICK_GPU_ONLY, PICK_CPU_ONLY };

static uint32_t preference_props(const VkPhysicalDeviceProperties *props, enum pick_mode mode) {
    bool is_cpu = props->deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    if ((mode == PICK_CPU_ONLY && !is_cpu) || (mode == PICK_GPU_ONLY && is_cpu)) {
        return 0;
    }
    uint32_t kind;
    switch (props->deviceType) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        kind = 5;
        break;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        kind = 4;
        break;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        kind = 3;
        break;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        kind = 2;
        break;
    default:
        kind = 1;
        break;
    }
    return props->apiVersion >= VK_API_VERSION_1_3   ? kind + 10
           : props->apiVersion >= VK_API_VERSION_1_1 ? kind + 5
                                                     : kind;
}

static void device_render_limits(const VkPhysicalDeviceLimits *lim, uint32_t *max_w, uint32_t *max_h) {
    uint32_t w = min_u32(lim->maxImageDimension2D, min_u32(lim->maxViewportDimensions[0], lim->maxFramebufferWidth));
    uint32_t h = min_u32(lim->maxImageDimension2D, min_u32(lim->maxViewportDimensions[1], lim->maxFramebufferHeight));
    *max_w = min_u32(w, 1u << 24);
    *max_h = min_u32(h, 1u << 24);
}

typedef struct device_candidate {
    VkPhysicalDevice physical;
    uint32_t rank;
    uint32_t family;
    uint32_t timestamp_bits;
    uint32_t queue_count;
} device_candidate;

static bool family_presents_windows(const vk *v, VkPhysicalDevice dev, uint32_t family, bool *oom_out) {
    for (const target *t = v->targets; t != NULL; t = t->next) {
        if (t->surface == VK_NULL_HANDLE || t->surface_lost) {
            continue;
        }
        VkBool32 present = VK_FALSE;
        VkResult sup = vkGetPhysicalDeviceSurfaceSupportKHR(dev, family, t->surface, &present);
        if (sup == VK_ERROR_SURFACE_LOST_KHR) {
            continue;
        }
        if (out_of_memory(sup)) {
            if (oom_out != NULL) {
                *oom_out = true;
            }
            return false;
        }
        if (sup != VK_SUCCESS || !present) {
            return false;
        }
    }
    return true;
}

static uint32_t find_graphics_queue_family(const vk *v, VkPhysicalDevice physical, bool require_present,
                                           uint32_t *timestamp_bits_out, uint32_t *queue_count_out,
                                           bool *saw_graphics_out, bool *oom_out) {
    if (saw_graphics_out != NULL) {
        *saw_graphics_out = false;
    }
    if (oom_out != NULL) {
        *oom_out = false;
    }
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &qn, NULL);
    if (qn == 0) {
        return UINT32_MAX;
    }
    VkQueueFamilyProperties *families = calloc(qn, sizeof *families);
    if (families == NULL) {
        if (oom_out != NULL) {
            *oom_out = true;
        }
        return UINT32_MAX;
    }
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &qn, families);
    bool saw_graphics = false;
    bool saw_oom = false;
    uint32_t found = UINT32_MAX;
    for (uint32_t i = 0; i < qn; i++) {
        if (!(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) || families[i].timestampValidBits == 0 ||
            families[i].queueCount == 0) {
            continue;
        }
        saw_graphics = true;
        if (require_present && !family_presents_windows(v, physical, i, &saw_oom)) {
            continue;
        }
        if (timestamp_bits_out != NULL) {
            *timestamp_bits_out = families[i].timestampValidBits > 64 ? 64 : families[i].timestampValidBits;
        }
        if (queue_count_out != NULL) {
            *queue_count_out = families[i].queueCount;
        }
        found = i;
        break;
    }
    free(families);
    if (saw_graphics_out != NULL) {
        *saw_graphics_out = saw_graphics;
    }
    if (oom_out != NULL && found == UINT32_MAX) {
        *oom_out = saw_oom;
    }
    return found;
}

static bool device_offers_swapchain(VkPhysicalDevice physical, bool *oom_out, char *why, size_t why_size) {
    *oom_out = false;
    uint32_t n = 0;
    VkResult r = vkEnumerateDeviceExtensionProperties(physical, NULL, &n, NULL);
    if (r != VK_SUCCESS) {
        if (out_of_memory(r)) {
            *oom_out = true;
            snprintf(why, why_size, "the device's extensions: VkResult %d%s", r, result_meaning(r));
        }
        return false;
    }
    if (n == 0) {
        return false;
    }
    VkExtensionProperties *all = calloc(n, sizeof *all);
    if (all == NULL) {
        *oom_out = true;
        snprintf(why, why_size, "the device's extensions: no memory");
        return false;
    }
    r = vkEnumerateDeviceExtensionProperties(physical, NULL, &n, all);
    bool found = false;
    if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
        for (uint32_t i = 0; i < n && !found; i++) {
            found = strcmp(all[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
        }
    } else if (out_of_memory(r)) {
        *oom_out = true;
        snprintf(why, why_size, "the device's extensions: VkResult %d%s", r, result_meaning(r));
    }
    free(all);
    return found;
}

static void live_offscreen_extents(const vk *v, uint32_t *need_w, uint32_t *need_h) {
    uint32_t w = 0, h = 0;
    for (const target *t = v->targets; t != NULL; t = t->next) {
        if (t->surface != VK_NULL_HANDLE || t->base.dynamic_extent) {
            continue;
        }
        if (t->w > 0 && (uint32_t)t->w > w) {
            w = (uint32_t)t->w;
        }
        if (t->h > 0 && (uint32_t)t->h > h) {
            h = (uint32_t)t->h;
        }
    }
    *need_w = w;
    *need_h = h;
}

static bool candidate_fits_windows(const vk *v, VkPhysicalDevice dev, uint32_t max_w, uint32_t max_h,
                                   device_candidate *cand, bool *oom_out, char *why, size_t why_size) {
    *oom_out = false;
    bool any_window = false;
    for (const target *t = v->targets; t != NULL; t = t->next) {
        if (t->surface != VK_NULL_HANDLE && !t->surface_lost) {
            any_window = true;
            break;
        }
    }
    if (!any_window) {
        cand->family =
            find_graphics_queue_family(v, dev, false, &cand->timestamp_bits, &cand->queue_count, NULL, oom_out);
        if (cand->family == UINT32_MAX) {
            snprintf(why, why_size, "%s", *oom_out ? "queue families: no memory" : "no queue draws and keeps time");
            return false;
        }
        return true;
    }
    if (!v->surfaces) {
        snprintf(why, why_size,
                 "the backend was opened without a surface's instance extensions, or its device cannot present");
        return false;
    }
    if (!device_offers_swapchain(dev, oom_out, why, why_size)) {
        if (!*oom_out) {
            snprintf(why, why_size,
                     "the backend was opened without a surface's instance extensions, or its device cannot present");
        }
        return false;
    }
    bool saw_graphics = false;
    cand->family =
        find_graphics_queue_family(v, dev, true, &cand->timestamp_bits, &cand->queue_count, &saw_graphics, oom_out);
    if (cand->family == UINT32_MAX) {
        snprintf(why, why_size, "%s",
                 *oom_out       ? "queue families: no memory"
                 : saw_graphics ? "the device's drawing queue cannot present to the surface"
                                : "no queue draws and keeps time");
        return false;
    }
    for (const target *t = v->targets; t != NULL; t = t->next) {
        if (t->surface == VK_NULL_HANDLE || t->surface_lost) {
            continue;
        }
        VkSurfaceCapabilitiesKHR caps;
        VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(dev, t->surface, &caps);
        if (r == VK_ERROR_SURFACE_LOST_KHR) {
            continue;
        }
        if (r != VK_SUCCESS) {
            *oom_out = out_of_memory(r);
            snprintf(why, why_size, "surface capabilities: VkResult %d%s", r, result_meaning(r));
            return false;
        }
        VkExtent2D extent = swapchain_extent(t, &caps);
        if (extent.width == 0 || extent.height == 0) {
            continue;
        }
        if (extent.width > max_w || extent.height > max_h) {
            snprintf(why, why_size, "%ux%u exceeds render extent limits (%ux%u)", extent.width, extent.height, max_w,
                     max_h);
            return false;
        }
        VkResult fmt_r = VK_SUCCESS;
        if (!pick_surface_format(dev, t, &caps, NULL, NULL, NULL, 0, &fmt_r, why, why_size)) {
            if (fmt_r == VK_ERROR_SURFACE_LOST_KHR) {
                why[0] = '\0';
                continue;
            }
            *oom_out = out_of_memory(fmt_r);
            return false;
        }
    }
    return true;
}

static bool candidate_fits_targets(const vk *v, VkPhysicalDevice dev, const VkPhysicalDeviceProperties *p,
                                   uint32_t need_w, uint32_t need_h, device_candidate *cand, bool *oom_out, char *why,
                                   size_t why_size) {
    *oom_out = false;
    if (p->apiVersion < VK_API_VERSION_1_1) {
        snprintf(why, why_size, "%s offers Vulkan below 1.1", p->deviceName);
        return false;
    }
    uint32_t max_w = 0, max_h = 0;
    device_render_limits(&p->limits, &max_w, &max_h);
    if (v->targets != NULL && (need_w > 0 || need_h > 0) && (need_w > max_w || need_h > max_h)) {
        snprintf(why, why_size, "%ux%u exceeds render extent limits (%ux%u)", need_w, need_h, max_w, max_h);
        return false;
    }
    return candidate_fits_windows(v, dev, max_w, max_h, cand, oom_out, why, why_size);
}

static bool enumerate_physical_devices(vk *v, VkPhysicalDevice **out, uint32_t *count_out) {
    *out = NULL;
    *count_out = 0;
    VkPhysicalDevice *devices = NULL;
    for (int attempt = 0; attempt < 8; attempt++) {
        uint32_t count = 0;
        VkResult listed = vkEnumeratePhysicalDevices(v->instance, &count, NULL);
        if (!check(v, listed, "vkEnumeratePhysicalDevices")) {
            free(devices);
            fail_error(v, "devices");
            return false;
        }
        if (count == 0) {
            free(devices);
            return true;
        }
        free(devices);
        devices = calloc(count, sizeof *devices);
        if (devices == NULL) {
            return starve(v, "physical devices");
        }
        uint32_t got = count;
        listed = vkEnumeratePhysicalDevices(v->instance, &got, devices);
        if (listed == VK_INCOMPLETE) {
            if (attempt == 7 && got > 0) {
                *out = devices;
                *count_out = got;
                return true;
            }
            continue;
        }
        if (!check(v, listed, "vkEnumeratePhysicalDevices")) {
            free(devices);
            fail_error(v, "devices");
            return false;
        }
        *out = devices;
        *count_out = got;
        return true;
    }
    free(devices);
    return fail_error(v, "devices");
}

static uint32_t collect_candidates(vk *v, enum pick_mode mode, device_candidate **out) {
    *out = NULL;
    v->starved = false;
    VkPhysicalDevice *devices = NULL;
    uint32_t n = 0;
    if (!enumerate_physical_devices(v, &devices, &n)) {
        return 0;
    }
    device_candidate *cands = n > 0 ? calloc(n, sizeof *cands) : NULL;
    if (n > 0 && cands == NULL) {
        free(devices);
        starve(v, "device candidates");
        return 0;
    }
    uint32_t need_w = 0, need_h = 0;
    live_offscreen_extents(v, &need_w, &need_h);
    VkPhysicalDevice best_any = VK_NULL_HANDLE;
    uint32_t most_any = 0;
    char best_any_why[sizeof v->error] = "";
    uint32_t most_oom = 0;
    char oom_why[sizeof v->error] = "";
    uint32_t count = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p = {0};
        vkGetPhysicalDeviceProperties(devices[i], &p);
        uint32_t wanted = preference_props(&p, mode);
        if (wanted == 0) {
            continue;
        }
        char why[sizeof v->error] = "";
        bool oom = false;
        device_candidate cand = {.physical = devices[i], .rank = wanted, .family = UINT32_MAX};
        bool fits = candidate_fits_targets(v, devices[i], &p, need_w, need_h, &cand, &oom, why, sizeof why);
        if (wanted > most_any) {
            best_any = devices[i];
            most_any = wanted;
            snprintf(best_any_why, sizeof best_any_why, "%s", why);
        }
        if (oom && wanted > most_oom) {
            most_oom = wanted;
            snprintf(oom_why, sizeof oom_why, "%s", why);
        }
        if (fits) {
            cands[count++] = cand;
        }
    }
    free(devices);
    if (best_any == VK_NULL_HANDLE) {
        free(cands);
        fail_error(v, "%s",
                   mode == PICK_CPU_ONLY   ? "no Vulkan device runs on the CPU"
                   : mode == PICK_GPU_ONLY ? "no Vulkan GPU device"
                                           : "no Vulkan device");
        return 0;
    }
    if (count == 0) {
        free(cands);
        if (most_oom > 0) {
            v->starved = true;
            fail_error(v, "%s", oom_why[0] != '\0' ? oom_why : "no memory");
        } else {
            fail_error(v, "%s", best_any_why[0] != '\0' ? best_any_why : "no compatible Vulkan device");
        }
        return 0;
    }
    for (uint32_t i = 1; i < count; i++) {
        device_candidate key = cands[i];
        uint32_t j = i;
        while (j > 0 && cands[j - 1].rank < key.rank) {
            cands[j] = cands[j - 1];
            j--;
        }
        cands[j] = key;
    }
    *out = cands;
    return count;
}

static bool select_physical_device(vk *v, const device_candidate *cand, VkPhysicalDeviceProperties *props,
                                   uint32_t *queue_count) {
    v->physical = cand->physical;
    vkGetPhysicalDeviceProperties(v->physical, props);
    v->device_type = props->deviceType;
    v->device_is_cpu = props->deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    v->api = props->apiVersion < v->instance_api ? props->apiVersion : v->instance_api;
    if (v->api < VK_API_VERSION_1_1) {
        return fail_error(v, "%s offers Vulkan below 1.1", props->deviceName);
    }
    const VkPhysicalDeviceLimits *lim = &props->limits;
    v->max_image_side = lim->maxImageDimension2D;
    v->max_storage_range = lim->maxStorageBufferRange;
    v->min_ubo_align = lim->minUniformBufferOffsetAlignment;
    device_render_limits(lim, &v->max_render_w, &v->max_render_h);
    v->base.no_lenses = (v->device_is_cpu && !v->cpu_lenses) || v->max_render_w == 0 || v->max_render_h == 0;
    v->base.max_render_width = v->max_render_w;
    v->base.max_render_height = v->max_render_h;
    v->period = lim->timestampPeriod;
    vkGetPhysicalDeviceMemoryProperties(v->physical, &v->memory_types);
    v->family = cand->family;
    v->timestamp_bits = cand->timestamp_bits;
    *queue_count = cand->queue_count;
    return true;
}

enum device_extension {
    SWAPCHAIN,
    MAINTENANCE_KHR,
    MAINTENANCE_EXT,
    MAINTENANCE4,
    PUSH,
    TIMELINE,
    HOST_RESET,
    INDEXING,
    DYNAMIC,
    SYNC2,
    RENDERPASS2,
    DEPTH_RESOLVE,
    PRESENT_ID,
    PRESENT_WAIT,
    PRESENT_ID2,
    PRESENT_WAIT2,
#ifdef VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME
    DRM_PROPS,
#endif
#ifdef VK_EXT_PCI_BUS_INFO_EXTENSION_NAME
    PCI_BUS_INFO,
#endif
    DEVICE_EXTENSIONS
};

static const char *const extension_names[DEVICE_EXTENSIONS] = {
    [SWAPCHAIN] = VK_KHR_SWAPCHAIN_EXTENSION_NAME,
    [MAINTENANCE_KHR] = VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME,
    [MAINTENANCE_EXT] = VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME,
    [MAINTENANCE4] = VK_KHR_MAINTENANCE_4_EXTENSION_NAME,
    [PUSH] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
    [TIMELINE] = VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
    [HOST_RESET] = VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME,
    [INDEXING] = VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
    [DYNAMIC] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
    [SYNC2] = VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
    [RENDERPASS2] = VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
    [DEPTH_RESOLVE] = VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME,
    [PRESENT_ID] = VK_KHR_PRESENT_ID_EXTENSION_NAME,
    [PRESENT_WAIT] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
    [PRESENT_ID2] = VK_KHR_PRESENT_ID_2_EXTENSION_NAME,
    [PRESENT_WAIT2] = VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME,
#ifdef VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME
    [DRM_PROPS] = VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
#endif
#ifdef VK_EXT_PCI_BUS_INFO_EXTENSION_NAME
    [PCI_BUS_INFO] = VK_EXT_PCI_BUS_INFO_EXTENSION_NAME,
#endif
};

typedef struct device_features {
    VkPhysicalDeviceShaderDrawParametersFeatures draw;
    VkPhysicalDeviceTimelineSemaphoreFeaturesKHR timeline;
    VkPhysicalDeviceHostQueryResetFeaturesEXT reset;
    VkPhysicalDeviceDescriptorIndexingFeatures indexing;
    VkPhysicalDeviceDynamicRenderingFeatures dynamic;
    VkPhysicalDeviceSynchronization2Features sync;
    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR maintenance;
    VkPhysicalDevicePresentIdFeaturesKHR present_id;
    VkPhysicalDevicePresentWaitFeaturesKHR present_wait;
    VkPhysicalDevicePresentId2FeaturesKHR present_id2;
    VkPhysicalDevicePresentWait2FeaturesKHR present_wait2;
    uint32_t extensions;
} device_features;

static void chain(void **head, void *feature, bool include) {
    if (include) {
        VkBaseOutStructure *node = feature;
        node->pNext = *head;
        *head = node;
    }
}

static bool bindless_limits(vk *v) {
    VkPhysicalDeviceDescriptorIndexingProperties limits = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES};
    VkPhysicalDeviceProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &limits};
    vkGetPhysicalDeviceProperties2(v->physical, &props);
    uint32_t count = v->base.no_lenses ? LENS_SLOTS : TEXTURES;
    return limits.maxPerStageDescriptorUpdateAfterBindSamplers >= count &&
           limits.maxDescriptorSetUpdateAfterBindSamplers >= count &&
           limits.maxPerStageDescriptorUpdateAfterBindSampledImages >= count &&
           limits.maxDescriptorSetUpdateAfterBindSampledImages >= count &&
           limits.maxPerStageUpdateAfterBindResources > count &&
           limits.maxUpdateAfterBindDescriptorsInAllPools >= SLOTS * (count + 1);
}

static void query_buffer_limit(vk *v, uint32_t mask) {
    v->max_buffer_size = 0;
    if (v->api >= VK_API_VERSION_1_3 || (mask & (1u << MAINTENANCE4))) {
        VkPhysicalDeviceMaintenance4Properties maint4 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
        VkPhysicalDeviceProperties2 props2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &maint4};
        vkGetPhysicalDeviceProperties2(v->physical, &props2);
        v->max_buffer_size = maint4.maxBufferSize;
    }
}

static void probe_present_wait_features(const vk *v, device_features *f, uint32_t mask, void **features) {
    f->present_id2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
    f->present_wait2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR;
    f->present_id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
    f->present_wait.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
    bool offer_w2 = v->presents && v->get_surface_capabilities2 != NULL && (mask & (1u << PRESENT_ID2)) &&
                    (mask & (1u << PRESENT_WAIT2));
    bool offer_w1 = v->presents && (mask & (1u << PRESENT_ID)) && (mask & (1u << PRESENT_WAIT));
    chain(features, &f->present_id2, offer_w2);
    chain(features, &f->present_wait2, offer_w2);
    chain(features, &f->present_id, offer_w1);
    chain(features, &f->present_wait, offer_w1);
}

static void finish_present_wait_features(vk *v, device_features *f, uint32_t mask, void **features,
                                         bool enable[DEVICE_EXTENSIONS]) {
    bool can_w2 = v->presents && v->get_surface_capabilities2 != NULL && (mask & (1u << PRESENT_ID2)) &&
                  (mask & (1u << PRESENT_WAIT2)) && f->present_id2.presentId2 && f->present_wait2.presentWait2;
    bool can_w1 = v->presents && (mask & (1u << PRESENT_ID)) && (mask & (1u << PRESENT_WAIT)) &&
                  f->present_id.presentId && f->present_wait.presentWait;
    v->present_wait_v2 = can_w2;
    v->present_wait_v1 = can_w1;
    v->present_wait_mode = can_w2 ? PRESENT_WAIT_V2 : can_w1 ? PRESENT_WAIT_V1 : PRESENT_WAIT_OFF;
    chain(features, &f->present_id2, can_w2);
    chain(features, &f->present_wait2, can_w2);
    chain(features, &f->present_id, can_w1);
    chain(features, &f->present_wait, can_w1);
    enable[PRESENT_ID2] = can_w2;
    enable[PRESENT_WAIT2] = can_w2;
    enable[PRESENT_ID] = can_w1;
    enable[PRESENT_WAIT] = can_w1;
}

static umber_device_kind device_kind_of(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return UMBER_DEVICE_DISCRETE_GPU;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return UMBER_DEVICE_INTEGRATED_GPU;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        return UMBER_DEVICE_VIRTUAL_GPU;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        return UMBER_DEVICE_CPU;
    default:
        return UMBER_DEVICE_OTHER;
    }
}

static void query_device_identity(vk *v, uint32_t mask) {
    umber_device_identity id = {.kind = device_kind_of(v->device_type)};
    void *next = NULL;
#ifdef VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME
    VkPhysicalDeviceDrmPropertiesEXT drm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    bool has_drm = (mask & (1u << DRM_PROPS)) != 0;
    chain(&next, &drm, has_drm);
#endif
#ifdef VK_EXT_PCI_BUS_INFO_EXTENSION_NAME
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
    bool has_pci = (mask & (1u << PCI_BUS_INFO)) != 0;
    chain(&next, &pci, has_pci);
#endif
    if (next != NULL) {
        VkPhysicalDeviceProperties2 props2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = next};
        vkGetPhysicalDeviceProperties2(v->physical, &props2);
#ifdef VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME
        if (has_drm) {
            if (drm.hasPrimary && drm.primaryMajor >= 0 && drm.primaryMinor >= 0) {
                id.flags |= UMBER_DEVICE_ID_DRM_PRIMARY;
                id.drm_primary_major = drm.primaryMajor;
                id.drm_primary_minor = drm.primaryMinor;
            }
            if (drm.hasRender && drm.renderMajor >= 0 && drm.renderMinor >= 0) {
                id.flags |= UMBER_DEVICE_ID_DRM_RENDER;
                id.drm_render_major = drm.renderMajor;
                id.drm_render_minor = drm.renderMinor;
            }
        }
#endif
#ifdef VK_EXT_PCI_BUS_INFO_EXTENSION_NAME
        if (has_pci && pci.pciBus <= 0xffu && pci.pciDevice <= 0x1fu && pci.pciFunction <= 0x7u) {
            id.flags |= UMBER_DEVICE_ID_PCI_BDF;
            id.pci_domain = pci.pciDomain;
            id.pci_bus = pci.pciBus;
            id.pci_device = pci.pciDevice;
            id.pci_function = pci.pciFunction;
        }
#endif
    }
    v->pending_identity = id;
}

static void publish_device_identity(vk *v) {
    v->device_identity = v->pending_identity;
    v->device_identity.generation = ++v->device_generation_seq;
}

static void clear_device_identity(vk *v) {
    memset(&v->pending_identity, 0, sizeof v->pending_identity);
    memset(&v->device_identity, 0, sizeof v->device_identity);
}

static bool query_features(vk *v, device_features *f, void **features) {
    uint32_t mask = offered(v, v->physical, extension_names, DEVICE_EXTENSIONS);
    if (v->error[0]) {
        return false;
    }
    query_buffer_limit(v, mask);
    query_device_identity(v, mask);
    bool core12 = v->api >= VK_API_VERSION_1_2, core13 = v->api >= VK_API_VERSION_1_3;
    bool dynamic_ext =
        (mask & (1u << DYNAMIC)) && (core12 || ((mask & (1u << RENDERPASS2)) && (mask & (1u << DEPTH_RESOLVE))));
    uint32_t maintenance_mask = v->surface_maintenance & mask;
    enum device_extension maintenance = maintenance_mask & (1u << MAINTENANCE_KHR) ? MAINTENANCE_KHR : MAINTENANCE_EXT;
    v->presents = v->surfaces && (mask & (1u << SWAPCHAIN));
    f->draw.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES;
    f->timeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    f->reset.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES;
    f->indexing.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
    f->dynamic.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
    f->sync.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
    f->maintenance.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR;
    chain(features, &f->draw, true);
    chain(features, &f->timeline, core12 || (mask & (1u << TIMELINE)));
    chain(features, &f->reset, core12 || (mask & (1u << HOST_RESET)));
    chain(features, &f->indexing, core12 || (mask & (1u << INDEXING)));
    chain(features, &f->dynamic, core13 || dynamic_ext);
    chain(features, &f->sync, core13 || (mask & (1u << SYNC2)));
    chain(features, &f->maintenance, v->presents && maintenance_mask);
    probe_present_wait_features(v, f, mask, features);
    VkPhysicalDeviceFeatures2 available = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = *features};
    vkGetPhysicalDeviceFeatures2(v->physical, &available);
    v->dual_src_blend = available.features.dualSrcBlend == VK_TRUE;
    if (!f->timeline.timelineSemaphore) {
        return fail_error(v, "the device lacks timelineSemaphore (VK_KHR_timeline_semaphore on Vulkan 1.1)");
    }
    if (!f->draw.shaderDrawParameters) {
        return fail_error(v, "the device lacks shaderDrawParameters");
    }
    if (v->compat_flags & UMBER_VULKAN_COMPAT_RENDERPASS) {
        f->dynamic.dynamicRendering = VK_FALSE;
    }
    if (v->compat_flags & UMBER_VULKAN_COMPAT_LEGACY_SYNC) {
        f->sync.synchronization2 = VK_FALSE;
    }
    VkPhysicalDeviceDescriptorIndexingFeatures *i = &f->indexing;
    v->bindless = !(v->compat_flags & UMBER_VULKAN_COMPAT_PAGED_TEXTURES) && i->runtimeDescriptorArray &&
                  i->shaderSampledImageArrayNonUniformIndexing && i->descriptorBindingPartiallyBound &&
                  i->descriptorBindingSampledImageUpdateAfterBind && i->descriptorBindingUpdateUnusedWhilePending &&
                  bindless_limits(v);
    v->base.split_pipelines = !v->bindless;
    v->base.compact_batch = v->bindless;
    *i = (VkPhysicalDeviceDescriptorIndexingFeatures){.sType = i->sType,
                                                      .runtimeDescriptorArray = v->bindless,
                                                      .shaderSampledImageArrayNonUniformIndexing = v->bindless,
                                                      .descriptorBindingPartiallyBound = v->bindless,
                                                      .descriptorBindingSampledImageUpdateAfterBind = v->bindless,
                                                      .descriptorBindingUpdateUnusedWhilePending = v->bindless};
    *features = NULL;
    chain(features, &f->draw, true);
    chain(features, &f->timeline, true);
    chain(features, &f->reset, f->reset.hostQueryReset);
    chain(features, i, v->bindless);
    chain(features, &f->dynamic, f->dynamic.dynamicRendering);
    chain(features, &f->sync, f->sync.synchronization2);
    chain(features, &f->maintenance, f->maintenance.swapchainMaintenance1);
    v->present_fences = f->maintenance.swapchainMaintenance1;
    bool enable[DEVICE_EXTENSIONS] = {
        [SWAPCHAIN] = v->presents,
        [PUSH] = !v->base.no_lenses && !(v->compat_flags & UMBER_VULKAN_COMPAT_LENS_SETS),
        [TIMELINE] = !core12,
        [HOST_RESET] = !core12 && f->reset.hostQueryReset,
        [INDEXING] = !core12 && v->bindless,
        [DYNAMIC] = !core13 && f->dynamic.dynamicRendering,
        [SYNC2] = !core13 && f->sync.synchronization2,
        [RENDERPASS2] = !core12 && f->dynamic.dynamicRendering,
        [DEPTH_RESOLVE] = !core12 && f->dynamic.dynamicRendering,
    };
    enable[maintenance] = v->present_fences;
    finish_present_wait_features(v, f, mask, features, enable);
    for (int n = 0; n < DEVICE_EXTENSIONS; n++) {
        if (enable[n]) {
            f->extensions |= mask & (1u << n);
        }
    }
    return true;
}

static PFN_vkVoidFunction device_entry(vk *v, const char *name) {
    PFN_vkVoidFunction fn = vkGetDeviceProcAddr(v->device, name);
    void *own = dlsym(RTLD_DEFAULT, name);
    if (fn && loader.library && own && own != dlsym(loader.library, name)) {
        return (PFN_vkVoidFunction)own;
    }
    return fn;
}

static bool device_dispatch(vk *v, const device_features *f) {
    bool core13 = v->api >= VK_API_VERSION_1_3;
    if (f->dynamic.dynamicRendering) {
        v->begin_rendering =
            (PFN_vkCmdBeginRendering)device_entry(v, core13 ? "vkCmdBeginRendering" : "vkCmdBeginRenderingKHR");
        v->end_rendering =
            (PFN_vkCmdEndRendering)device_entry(v, core13 ? "vkCmdEndRendering" : "vkCmdEndRenderingKHR");
        if (!v->begin_rendering || !v->end_rendering) {
            return fail_error(v, "missing dynamic rendering device commands");
        }
    }
    if (f->sync.synchronization2) {
        v->barrier2 =
            (PFN_vkCmdPipelineBarrier2)device_entry(v, core13 ? "vkCmdPipelineBarrier2" : "vkCmdPipelineBarrier2KHR");
        v->timestamp2 =
            (PFN_vkCmdWriteTimestamp2)device_entry(v, core13 ? "vkCmdWriteTimestamp2" : "vkCmdWriteTimestamp2KHR");
        v->submit2 = (PFN_vkQueueSubmit2)device_entry(v, core13 ? "vkQueueSubmit2" : "vkQueueSubmit2KHR");
        if (!v->barrier2 || !v->timestamp2 || !v->submit2) {
            return fail_error(v, "missing synchronization2 device commands");
        }
    }
    bool core12 = v->api >= VK_API_VERSION_1_2;
    if (!device_entry(v, core12 ? "vkWaitSemaphores" : "vkWaitSemaphoresKHR") ||
        !device_entry(v, core12 ? "vkGetSemaphoreCounterValue" : "vkGetSemaphoreCounterValueKHR")) {
        return fail_error(v, "missing timeline semaphore device commands");
    }
    if (!core12 && f->reset.hostQueryReset) {
        v->reset_queries = (PFN_vkResetQueryPool)device_entry(v, "vkResetQueryPoolEXT");
    }
    if (f->extensions & (1u << PUSH)) {
        v->push_descriptor = (PFN_vkCmdPushDescriptorSetKHR)device_entry(v, "vkCmdPushDescriptorSetKHR");
    }
    if (v->present_fences) {
        v->release_images = (PFN_vkReleaseSwapchainImagesKHR)device_entry(
            v, f->extensions & (1u << MAINTENANCE_KHR) ? "vkReleaseSwapchainImagesKHR" : "vkReleaseSwapchainImagesEXT");
    }
    if (v->present_wait_v2) {
        v->wait_for_present2 = (PFN_vkWaitForPresent2KHR)device_entry(v, "vkWaitForPresent2KHR");
        if (v->wait_for_present2 == NULL) {
            v->present_wait_v2 = false;
        }
    }
    if (v->present_wait_v1) {
        v->wait_for_present = (PFN_vkWaitForPresentKHR)device_entry(v, "vkWaitForPresentKHR");
        if (v->wait_for_present == NULL) {
            v->present_wait_v1 = false;
        }
    }
    v->present_wait_mode = v->present_wait_v2   ? PRESENT_WAIT_V2
                           : v->present_wait_v1 ? PRESENT_WAIT_V1
                                                : PRESENT_WAIT_OFF;
    return true;
}

static bool create_logical_device(vk *v, uint32_t queue_count) {
    device_features f = {0};
    void *features = NULL;
    if (!query_features(v, &f, &features)) {
        return false;
    }
    const char *extensions[DEVICE_EXTENSIONS];
    uint32_t count = 0;
    for (int i = 0; i < DEVICE_EXTENSIONS; i++) {
        if (f.extensions & (1u << i)) {
            extensions[count++] = extension_names[i];
        }
    }
    v->own_queue = queue_count > 1;
    float priorities[2] = {1.0f, 0.0f};
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = v->family,
                                  .queueCount = v->own_queue ? 2 : 1, .pQueuePriorities = priorities};
    VkPhysicalDeviceFeatures enabled_features = {.dualSrcBlend = v->dual_src_blend ? VK_TRUE : VK_FALSE};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                             .pNext = features,
                             .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qi,
                             .enabledExtensionCount = count,
                             .ppEnabledExtensionNames = extensions,
                             .pEnabledFeatures = &enabled_features};
    if (!check(v, vkCreateDevice(v->physical, &di, NULL, &v->device), "vkCreateDevice") || !device_dispatch(v, &f)) {
        return false;
    }
    vkGetDeviceQueue(v->device, v->family, 0, &v->lanes[FRONT].queue);
    vkGetDeviceQueue(v->device, v->family, v->own_queue ? 1 : 0, &v->lanes[BACKGROUND].queue);
    for (int l = 0; l < 2; l++) {
        VkSemaphoreTypeCreateInfo timeline = {
            VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        };
        VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &timeline};
        if (!check(v, vkCreateSemaphore(v->device, &sci, NULL, &v->lanes[l].timeline), "vkCreateSemaphore")) {
            return fail_error(v, "timeline");
        }
    }
    return true;
}

static bool make_render_pass(vk *v, VkFormat format, VkAttachmentLoadOp load, VkRenderPass *pass) {
    VkAttachmentDescription attachment = {.format = format,
                                          .samples = VK_SAMPLE_COUNT_1_BIT,
                                          .loadOp = load,
                                          .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                          .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                          .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference colour = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &colour};
    VkRenderPassCreateInfo info = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
                                   .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass};
    return check(v, vkCreateRenderPass(v->device, &info, NULL, pass), "vkCreateRenderPass");
}

static bool create_render_passes(vk *v) {
    return v->begin_rendering ||
           (make_render_pass(v, VK_FORMAT_R8G8B8A8_UNORM, VK_ATTACHMENT_LOAD_OP_CLEAR, &v->clear_pass) &&
            make_render_pass(v, VK_FORMAT_R8G8B8A8_UNORM, VK_ATTACHMENT_LOAD_OP_LOAD, &v->load_pass) &&
            (v->base.no_lenses ||
             make_render_pass(v, VK_FORMAT_R16G16B16A16_SFLOAT, VK_ATTACHMENT_LOAD_OP_DONT_CARE, &v->lens_pass)));
}

static bool create_lens_layout(vk *v) {
    VkDescriptorSetLayoutBinding lens_binding = {
        0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL,
    };
    VkDescriptorSetLayoutCreateInfo lli = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = v->push_descriptor ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
        .bindingCount = 1,
        .pBindings = &lens_binding,
    };
    if (!check(v, vkCreateDescriptorSetLayout(v->device, &lli, NULL, &v->lens_layout), "lens layout")) {
        return fail_error(v, "lens layout");
    }
    VkPushConstantRange lens_push = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo lpli = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &v->lens_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &lens_push,
    };
    if (!check(v, vkCreatePipelineLayout(v->device, &lpli, NULL, &v->lens_pipeline_layout), "lens layout")) {
        return fail_error(v, "lens layout");
    }
    return true;
}

static bool create_paged_layouts(vk *v) {
    VkDescriptorSetLayoutBinding images[TEXTURE_PAGE];
    for (uint32_t i = 0; i < TEXTURE_PAGE; i++) {
        images[i] =
            (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    }
    VkDescriptorSetLayoutCreateInfo page_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                 .bindingCount = TEXTURE_PAGE, .pBindings = images};
    VkDescriptorSetLayoutCreateInfo lens_im_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                    .bindingCount = 2, .pBindings = images};
    return check(v, vkCreateDescriptorSetLayout(v->device, &page_info, NULL, &v->page_layout), "texture page layout") &&
           check(v, vkCreateDescriptorSetLayout(v->device, &lens_im_info, NULL, &v->lens_image_layout),
                 "lens image layout");
}

/* driver: Mali-G76 validates module-global DescriptorSet declarations against VkPipelineLayout at
 * pipeline creation, so every layout paired with a shared shape SPIR-V module declares the
 * material set too (sets 0..1 bindless, 0..2 paged) even when an entry point does not bind it. */
static bool create_material_layouts(vk *v, const VkPushConstantRange *shapes_push) {
    VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo mi = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = bindings,
    };
    if (!check(v, vkCreateDescriptorSetLayout(v->device, &mi, NULL, &v->material_layout), "material layout")) {
        return fail_error(v, "material layout");
    }
    if (v->bindless) {
        VkDescriptorSetLayout sets[2] = {v->set_layout, v->material_layout};
        VkPipelineLayoutCreateInfo pli = {
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 2,
            .pSetLayouts = sets,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = shapes_push,
        };
        if (!check(v, vkCreatePipelineLayout(v->device, &pli, NULL, &v->material_pipe_layout),
                   "material pipeline layout")) {
            return fail_error(v, "material pipeline layout");
        }
        return true;
    }
    VkDescriptorSetLayoutCreateInfo ei = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    if (!check(v, vkCreateDescriptorSetLayout(v->device, &ei, NULL, &v->empty_layout), "empty layout")) {
        return fail_error(v, "empty layout");
    }
    VkDescriptorSetLayout opq_sets[3] = {v->set_layout, v->empty_layout, v->material_layout};
    VkPipelineLayoutCreateInfo opli = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 3,
        .pSetLayouts = opq_sets,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = shapes_push,
    };
    VkDescriptorSetLayout gls_sets[3] = {v->set_layout, v->lens_image_layout, v->material_layout};
    VkPipelineLayoutCreateInfo gpli = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 3,
        .pSetLayouts = gls_sets,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = shapes_push,
    };
    if (!check(v, vkCreatePipelineLayout(v->device, &opli, NULL, &v->material_opaque_layout),
               "material opaque layout") ||
        !check(v, vkCreatePipelineLayout(v->device, &gpli, NULL, &v->material_glass_layout), "material glass layout") ||
        !check(v, vkCreatePipelineLayout(v->device, &gpli, NULL, &v->lens_shape_layout), "lens shape layout")) {
        return fail_error(v, "material layout");
    }
    return true;
}

static bool create_device_layouts(vk *v) {
    VkSamplerCreateInfo si = {
        VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = 0,
    };
    if (!check(v, vkCreateSampler(v->device, &si, NULL, &v->sampler), "vkCreateSampler")) {
        return fail_error(v, "sampler");
    }
    uint32_t texture_count = v->base.no_lenses ? LENS_SLOTS : TEXTURES;
    VkDescriptorSetLayoutBinding bindings[4] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, texture_count, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    if (!v->bindless) {
        bindings[1] =
            (VkDescriptorSetLayoutBinding){1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &v->sampler};
    }
    VkDescriptorBindingFlags binding_flags[4] = {
        0,
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
            VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT,
        0,
        0,
    };
    VkDescriptorSetLayoutBindingFlagsCreateInfo flags = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 4,
        .pBindingFlags = binding_flags,
    };
    VkDescriptorSetLayoutCreateInfo li = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = v->bindless ? &flags : NULL,
        .flags = v->bindless ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0,
        .bindingCount = 4,
        .pBindings = bindings,
    };
    if (!check(v, vkCreateDescriptorSetLayout(v->device, &li, NULL, &v->set_layout), "set layout")) {
        return fail_error(v, "set layout");
    }
    VkDescriptorPoolSize sizes[3] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * SLOTS},
        {bindings[1].descriptorType, SLOTS * bindings[1].descriptorCount},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * SLOTS},
    };
    VkDescriptorPoolCreateInfo pi = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = v->bindless ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0,
        .maxSets = 2 * SLOTS,
        .poolSizeCount = 3,
        .pPoolSizes = sizes,
    };
    if (!check(v, vkCreateDescriptorPool(v->device, &pi, NULL, &v->pool), "pool")) {
        return fail_error(v, "pool");
    }
    VkPushConstantRange shapes_push = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                       v->bindless ? SHAPE_PUSH_BASE : SHAPE_PUSH_PAGED};
    if (!v->bindless && !create_paged_layouts(v)) {
        return false;
    }
    if (!create_material_layouts(v, &shapes_push)) {
        return false;
    }
    VkDescriptorSetLayout layouts[] = {v->set_layout, v->bindless ? v->material_layout : v->page_layout,
                                       v->material_layout};
    VkPipelineLayoutCreateInfo pli = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = v->bindless ? 2 : 3,
        .pSetLayouts = layouts,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &shapes_push,
    };
    if (!check(v, vkCreatePipelineLayout(v->device, &pli, NULL, &v->shapes_layout), "layout")) {
        return fail_error(v, "layout");
    }
    return v->base.no_lenses || create_lens_layout(v);
}

/* Statically accessed page bindings need a readable image even in a draw with no textures. */
static bool initialize_dummy(vk *v) {
    if (!make_image(v, &v->dummy, 1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return false;
    }
    slot *r = &v->slots[0];
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (!check(v, vkBeginCommandBuffer(r->cmd, &begin), "begin dummy image")) {
        return false;
    }
    move(v, r->cmd, &v->dummy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
         VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkClearColorValue zero = {0};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(r->cmd, v->dummy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    move(v, r->cmd, &v->dummy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT,
         VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    lane *front = &v->lanes[FRONT];
    VkSemaphoreSubmitInfo signal = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = front->timeline, .value = 1,
                                    .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkCommandBufferSubmitInfo cmd = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = r->cmd};
    VkSubmitInfo2 submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cmd,
                            .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal};
    if (!check(v, vkEndCommandBuffer(r->cmd), "end dummy image") ||
        !check(v, queue_submit(v, front->queue, &submit, r->fence), "submit dummy image")) {
        return false;
    }
    front->submitted = signal.value;
    r->submitted = true;
    r->has_frame = false;
    r->serial = signal.value;
    return true;
}

enum { LENS_EXTENTS_COUNT = 2 * UMBER_MAX_LENSES };

static bool init_lens_extents(vk *v) {
    VkDeviceSize ext_bytes = (VkDeviceSize)LENS_EXTENTS_COUNT * 4u * sizeof(float);
    VkDeviceSize align = v->min_ubo_align > 0 ? v->min_ubo_align : 256u;
    v->lens_extents_stride = ((ext_bytes + align - 1u) / align) * align;
    if (!make_buffer(v, &v->lens_extents, v->lens_extents_stride * SLOTS, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) {
        return fail_error(v, "lens extents");
    }
    for (int s = 0; s < SLOTS; s++) {
        float *dst = (float *)((uint8_t *)v->lens_extents.mapped + (size_t)s * (size_t)v->lens_extents_stride);
        for (uint32_t i = 0; i < LENS_EXTENTS_COUNT; i++) {
            dst[i * 4u + 0u] = 0.0f;
            dst[i * 4u + 1u] = 0.0f;
            dst[i * 4u + 2u] = 1.0f;
            dst[i * 4u + 3u] = 1.0f;
        }
    }
    return true;
}

static bool create_frame_slots(vk *v) {
    if (!init_lens_extents(v)) {
        return false;
    }
    VkDeviceSize ext_bytes = (VkDeviceSize)LENS_EXTENTS_COUNT * 4u * sizeof(float);
    for (int s = 0; s < SLOTS; s++) {
        if (s >= v->frames && s < RING) {
            continue;
        }
        slot *r = &v->slots[s];
        r->lane = s < RING ? FRONT : BACKGROUND;
        VkCommandPoolCreateInfo ci = {
            VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = v->family,
        };
        if (!check(v, vkCreateCommandPool(v->device, &ci, NULL, &r->pool), "vkCreateCommandPool")) {
            return fail_error(v, "pool");
        }
        VkCommandBufferAllocateInfo ai = {
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = r->pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        if (!check(v, vkAllocateCommandBuffers(v->device, &ai, &r->cmd), "vkAllocateCommandBuffers")) {
            return fail_error(v, "commands");
        }
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (!check(v, vkCreateFence(v->device, &fi, NULL, &r->fence), "vkCreateFence") ||
            !check(v, vkCreateFence(v->device, &fi, NULL, &r->acquire_fence), "vkCreateFence")) {
            return fail_error(v, "fence");
        }
        VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (!check(v, vkCreateSemaphore(v->device, &sci, NULL, &r->acquired), "vkCreateSemaphore")) {
            return fail_error(v, "semaphore");
        }
        VkDescriptorSetAllocateInfo dai = {
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = v->pool,
            .descriptorSetCount = 1,
            .pSetLayouts = &v->set_layout,
        };
        if (!check(v, vkAllocateDescriptorSets(v->device, &dai, &r->set), "sets")) {
            return fail_error(v, "sets");
        }
        VkDescriptorBufferInfo ei = {v->lens_extents.buffer, (VkDeviceSize)s * v->lens_extents_stride, ext_bytes};
        VkWriteDescriptorSet ew = {
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = r->set,
            .dstBinding = 3,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .pBufferInfo = &ei,
        };
        vkUpdateDescriptorSets(v->device, 1, &ew, 0, NULL);
        dai.pSetLayouts = &v->material_layout;
        if (!check(v, vkAllocateDescriptorSets(v->device, &dai, &r->material_set), "material sets")) {
            return fail_error(v, "material sets");
        }
        VkQueryPoolCreateInfo qpi = {
            VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = QUERIES,
        };
        if (!check(v, vkCreateQueryPool(v->device, &qpi, NULL, &r->queries), "vkCreateQueryPool")) {
            return fail_error(v, "queries");
        }
    }
    if (!make_image(v, &v->textures[UMBER_ATLAS], UMBER_ATLAS_SIDE, UMBER_ATLAS_SIDE, VK_FORMAT_R8_UNORM,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return fail_error(v, "atlas");
    }
    write_texture(v, UMBER_ATLAS, &v->textures[UMBER_ATLAS], -1);
    return v->bindless || initialize_dummy(v);
}

static bool start_device_pipelines(vk *v, const VkPhysicalDeviceProperties *props, bool threaded) {
    if (v->cache_dir != NULL) {
        char *path = cache_name(v->cache_dir, props, "");
        if (path == NULL) {
            return fail_error(v, "no memory");
        }
        if (v->cache_path != NULL && strcmp(path, v->cache_path) == 0) {
            free(path);
        } else {
            char *glass = cache_name(v->cache_dir, props, "-glass");
            if (glass == NULL) {
                free(path);
                return fail_error(v, "no memory");
            }
            free(v->cache_path);
            free(v->cache_glass_path);
            free(v->cache_data);
            v->cache_path = path;
            v->cache_glass_path = glass;
            v->cache_data = NULL;
            v->cache_size = 0;
            v->cache_data_pipes = 0;
            v->cache_tier = CACHE_TIER_NONE;
            v->cache_base_pipes = 0;
            v->cache_seeded_pipes = 0;
            v->cache_made_pipes = 0;
            v->cache_disabled = false;
            v->cache_no_link = false;
            v->cache_dirty = false;
            v->cache_frame_flush = false;
            v->cache_excl_retries = 0;
            v->cache_unsynced_tier = CACHE_TIER_NONE;
            v->cache_unsynced_dev = 0;
            v->cache_unsynced_ino = 0;
            load_cache(v, props);
        }
    }
    if (threaded) {
        v->making_started = thrd_create(&v->making, make_on_thread, v) == thrd_success;
        if (v->making_started) {
            return true;
        }
    }
    make_on_thread(v);
    on_maker = false;
    v->making_joined = true;
    if (!v->pipelines_made) {
        return fail_error(v, "pipelines: %s", v->maker_error);
    }
    return true;
}

static bool open_candidate(vk *v, const device_candidate *cand, bool threaded) {
    VkPhysicalDeviceProperties props = {0};
    uint32_t queue_count = 0;
    return select_physical_device(v, cand, &props, &queue_count) && create_logical_device(v, queue_count) &&
           create_render_passes(v) && create_device_layouts(v) && start_device_pipelines(v, &props, threaded) &&
           create_frame_slots(v);
}

static bool open_device(vk *v, enum pick_mode mode, bool threaded) {
    device_candidate *cands = NULL;
    if (collect_candidates(v, mode, &cands) == 0) {
        return false;
    }
    bool opened = open_candidate(v, &cands[0], threaded);
    free(cands);
    return opened;
}

static void format_cache_id(vk *v, const VkPhysicalDeviceProperties *props) {
    char uuid[VK_UUID_SIZE * 2 + 1];
    for (unsigned i = 0; i < VK_UUID_SIZE; i++) {
        snprintf(uuid + 2 * i, 3, "%02x", props->pipelineCacheUUID[i]);
    }
    snprintf(v->cache_id, sizeof v->cache_id, "vk1:%04x:%04x:%08x:%s:%s:%s:%s:%s:%s:%s", props->vendorID,
             props->deviceID, props->driverVersion, uuid, v->device_is_cpu ? "cpu" : "gpu",
             v->base.no_lenses ? "nolens" : "lens", v->begin_rendering ? "dyn" : "rp", v->bindless ? "bl" : "pg",
             v->dual_src_blend ? "dual" : "pa", v->push_descriptor ? "push" : "sets");
}

static void describe(vk *v) {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(v->physical, &props);
    VkPhysicalDeviceDriverProperties driver = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 props2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
    if (v->api >= VK_API_VERSION_1_2) {
        vkGetPhysicalDeviceProperties2(v->physical, &props2);
    }
    char drv[160];
    if (driver.driverName[0] != '\0' && driver.driverInfo[0] != '\0') {
        snprintf(drv, sizeof drv, "%.70s %.70s (0x%08x)", driver.driverName, driver.driverInfo, props.driverVersion);
    } else if (driver.driverName[0] != '\0') {
        snprintf(drv, sizeof drv, "%.140s (0x%08x)", driver.driverName, props.driverVersion);
    } else if (driver.driverInfo[0] != '\0') {
        snprintf(drv, sizeof drv, "%.140s (0x%08x)", driver.driverInfo, props.driverVersion);
    } else {
        snprintf(drv, sizeof drv, "0x%08x", props.driverVersion);
    }
    snprintf(
        v->described, sizeof v->described,
        "device=%.160s driver=%s frames_in_flight=%d background=%s present_fences=%s present_wait=%s validation=%s "
        "pipeline_cache=%s rendering=%s sync=%s textures=%s lens_descriptors=%s glass_blend=%s",
        props.deviceName, drv, v->frames, v->own_queue ? "own" : "shared", v->present_fences ? "on" : "off",
        present_wait_name(v->present_wait_mode), v->validation ? "on" : "off", FOUND[v->cache_found],
        v->begin_rendering ? "dynamic" : "renderpass", v->submit2 ? "sync2" : "legacy",
        v->bindless ? "bindless" : "paged", v->push_descriptor ? "push" : "sets",
        v->dual_src_blend ? "dual" : "punch_add");
    format_cache_id(v, &props);
}

static bool device_teardown_idle(vk *v, VkResult *idle_out);
static void close_device(vk *v);

static bool reopen(vk *v, enum pick_mode mode) {
    if (v->abandoned_device) {
        v->unrecoverable = true;
        v->lost = true;
        return false;
    }
    close_device(v);
    if (v->abandoned_device) {
        v->unrecoverable = true;
        v->lost = true;
        return false;
    }
    v->error[0] = '\0';
    if (open_device(v, mode, false)) {
        return true;
    }
    char why[sizeof v->error];
    snprintf(why, sizeof why, "%s", v->error);
    close_device(v);
    snprintf(v->error, sizeof v->error, "%s", why);
    return false;
}

static void on_the_cpu(vk *v, const char *why) {
    v->cpu = true;
    snprintf(v->retried, sizeof v->retried, "%s", why);
    v->recovered[RECOVERED_CPU]++;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(v->physical, &props);
    fprintf(stderr, "umber: the GPU could not draw (%s), so umber draws on the CPU, on %s\n", why, props.deviceName);
}

static const char **instance_extension_list(vk *v, const umber_vulkan_options *o) {
    enum { EXTRA_EXTENSIONS = 5 };
    uint32_t count = o->instance_extension_count;
    if (count != 0 && o->instance_extensions == NULL) {
        fail_error(v, "instance extension names are required");
        return NULL;
    }
    uint32_t total_count = 0;
    size_t bytes = 0;
    if (!umber_base_add_u32(count, EXTRA_EXTENSIONS, &total_count) ||
        !umber_base_mul_size((size_t)total_count, sizeof(const char *), &bytes)) {
        starve(v, "instance extensions");
        return NULL;
    }
    const char **extensions = malloc(bytes);
    if (extensions == NULL) {
        starve(v, "instance extensions");
        return NULL;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (o->instance_extensions[i] == NULL) {
            free(extensions);
            fail_error(v, "instance_extensions[%u] is NULL", i);
            return NULL;
        }
        extensions[i] = o->instance_extensions[i];
    }
    return extensions;
}

static void append_unique_ext(const char **extensions, uint32_t *extension_count, const char *name) {
    uint32_t i = 0;
    while (i < *extension_count && strcmp(extensions[i], name) != 0) {
        i++;
    }
    if (i == *extension_count) {
        extensions[(*extension_count)++] = name;
    }
}

static bool create_vk_instance(vk *v, const umber_vulkan_options *o) {
    PFN_vkEnumerateInstanceVersion version = (PFN_vkEnumerateInstanceVersion)entry(NULL, "vkEnumerateInstanceVersion");
    uint32_t api = VK_API_VERSION_1_0;
    if (version != NULL && !check(v, version(&api), "vkEnumerateInstanceVersion")) {
        return false;
    }
    if (api < VK_API_VERSION_1_1) {
        return fail_error(v, "the Vulkan loader must offer Vulkan 1.1 or later");
    }
    v->instance_api = api < VK_API_VERSION_1_3 ? api : VK_API_VERSION_1_3;
    uint32_t extension_count = o->instance_extension_count;
    const char *const names[] = {
        VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME,
        VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME,
        VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
    };
    uint32_t mask = o->instance_extension_count > 0 ? offered(v, VK_NULL_HANDLE, names, 3) : 0;
    if (v->error[0] != '\0') {
        return fail_error(v, "instance extensions");
    }
    const char **extensions = instance_extension_list(v, o);
    if (extensions == NULL) {
        return false;
    }
    if (mask & 4) {
        append_unique_ext(extensions, &extension_count, names[2]);
        v->surface_caps2_ext = true;
        if (mask & 3) {
            if (mask & 1) {
                append_unique_ext(extensions, &extension_count, names[0]);
            }
            if (mask & 2) {
                append_unique_ext(extensions, &extension_count, names[1]);
            }
            v->surface_maintenance =
                ((mask & 1) ? 1u << MAINTENANCE_KHR : 0) | ((mask & 2) ? 1u << MAINTENANCE_EXT : 0);
        }
    }
    if (o->validation) {
        extensions[extension_count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        extensions[extension_count++] = VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME;
    }
    const char *layers[1] = {"VK_LAYER_KHRONOS_validation"};
    VkValidationFeatureEnableEXT enables[1] = {VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT};
    VkValidationFeaturesEXT features = {
        VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT,
        .enabledValidationFeatureCount = 1,
        .pEnabledValidationFeatures = enables,
    };
    VkDebugUtilsMessengerCreateInfoEXT messenger = {
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .pNext = &features,
        .messageSeverity =
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        .pfnUserCallback = on_message,
        .pUserData = v,
    };
    VkApplicationInfo app = {
        VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "umber",
        .apiVersion = v->instance_api,
    };
    VkInstanceCreateInfo ii = {
        VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = o->validation ? &messenger : NULL,
        .pApplicationInfo = &app,
        .enabledLayerCount = o->validation ? 1 : 0,
        .ppEnabledLayerNames = layers,
        .enabledExtensionCount = extension_count,
        .ppEnabledExtensionNames = extensions,
    };
    VkResult created = vkCreateInstance(&ii, NULL, &v->instance);
    free(extensions);
    if (!check(v, created, "vkCreateInstance")) {
        return fail_error(v, "instance");
    }
    if (!load_instance(v->instance, o->instance_extension_count > 0, v->error, sizeof v->error)) {
        return fail_error(v, "entry points");
    }
    if (v->surface_caps2_ext) {
        v->get_surface_capabilities2 = (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)entry(
            v->instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    }
    if (o->validation) {
        PFN_vkCreateDebugUtilsMessengerEXT make =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(v->instance, "vkCreateDebugUtilsMessengerEXT");
        if (make == NULL) {
            return fail_error(v, "the Vulkan loader has no vkCreateDebugUtilsMessengerEXT");
        }
        messenger.pNext = NULL;
        VkDebugUtilsMessengerEXT registered = VK_NULL_HANDLE;
        if (!check(v, make(v->instance, &messenger, NULL, &registered), "vkCreateDebugUtilsMessengerEXT")) {
            return false;
        }
        v->messenger = registered;
    }
    return true;
}

static bool open_initial_device(vk *v, const umber_vulkan_options *o) {
    char gpu[sizeof v->error] = "";
    enum pick_mode mode = o->cpu ? PICK_CPU_ONLY : PICK_ANY;
    bool opened = open_device(v, mode, true);
    if (!opened && v->starved) {
        opened = reopen(v, mode);
        if (opened) {
            v->recovered[RECOVERED_MEMORY]++;
        }
    }
    if (!opened && o->cpu_retry && !o->cpu) {
        snprintf(gpu, sizeof gpu, "%s", v->error);
        opened = reopen(v, PICK_CPU_ONLY);
        if (opened) {
            on_the_cpu(v, gpu);
        } else {
            char cpu[sizeof v->error];
            snprintf(cpu, sizeof cpu, "%s", v->error);
            snprintf(v->error, sizeof v->error, "%.240s; on the CPU in its place: %.240s", gpu, cpu);
        }
    }
    return opened ? true : fail_error(v, "device");
}

umber_backend *umber_vulkan_open(const umber_vulkan_options *o, char *why, size_t why_size) {
    if (!load_vulkan(o->get_instance_proc_addr, why, why_size)) {
        return NULL;
    }
    vk *v = calloc(1, sizeof *v);
    if (v == NULL) {
        snprintf(why, why_size, "no memory");
        return NULL;
    }
    v->base.ops = &OPS;
    v->frames = o->frames_in_flight < 1 ? 1 : o->frames_in_flight > RING ? RING : o->frames_in_flight;
    v->lanes[FRONT] = (lane){.first = 0, .count = v->frames};
    v->lanes[BACKGROUND] = (lane){.first = RING, .count = BACK};
    v->last = -1;
    v->drawing = -1;
    v->fitting = -1;
    v->cpu = o->cpu;
    v->cpu_retry = o->cpu_retry;
    v->cpu_lenses = o->cpu_lenses;
    v->compat_flags = o->compat_flags & UMBER_VULKAN_COMPAT_VK11;
    v->validation = o->validation;
    v->surfaces = o->instance_extension_count > 0;
    if (o->pipeline_cache_dir != NULL && o->pipeline_cache_dir[0] != '\0') {
        v->cache_dir = strdup(o->pipeline_cache_dir);
        if (v->cache_dir == NULL) {
            snprintf(why, why_size, "no memory");
            free(v);
            return NULL;
        }
    }
    if (!create_vk_instance(v, o) || !open_initial_device(v, o)) {
        snprintf(why, why_size, "%s", v->error[0] != '\0' ? v->error : "opening Vulkan failed");
        OPS.destroy(&v->base);
        return NULL;
    }
    v->device_generation = 1u;
    publish_device_identity(v);
    describe(v);
    return &v->base;
}

VkInstance umber_vulkan_instance(umber_backend *b) {
    return ((vk *)b)->instance;
}

static void forget_target(vk *v, target *t) {
    for (target **at = &v->targets; *at != NULL; at = &(*at)->next) {
        if (*at == t) {
            *at = t->next;
            break;
        }
    }
    free(t->kept.instances);
    free(t->kept.ops);
    free(t->kept.materials);
    free(t);
}

static target *alloc_target(vk *v) {
    target *t = calloc(1, sizeof *t);
    if (t == NULL) {
        return NULL;
    }
    t->base.backend = &v->base;
    t->v = v;
    t->last = -1;
    t->next = v->targets;
    v->targets = t;
    return t;
}

static target *new_target(vk *v, int w, int h) {
    target *t = alloc_target(v);
    if (t == NULL) {
        return NULL;
    }
    if (!make_target_image(v, t, w, h)) {
        forget_target(v, t);
        return NULL;
    }
    return t;
}

static bool broken(vk *v) {
    return v->lost || (v->making_joined && !v->pipelines_made);
}

static void entered(vk *v) {
    if (!broken(v)) {
        v->error[0] = '\0';
    }
}

static void release_target(vk *v, target *t) {
    free_image(v, &t->image);
    free_image(v, &t->scratch);
    free_buffer(v, &t->readback);
    for (uint32_t i = 0; i < t->swap_count; i++) {
        if (t->swap_framebuffers[i] != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(v->device, t->swap_framebuffers[i], NULL);
        }
        if (t->swap_views[i] != VK_NULL_HANDLE) {
            vkDestroyImageView(v->device, t->swap_views[i], NULL);
        }
        if (t->rendered[i] != VK_NULL_HANDLE) {
            vkDestroySemaphore(v->device, t->rendered[i], NULL);
        }
        if (t->presented[i] != VK_NULL_HANDLE) {
            vkDestroyFence(v->device, t->presented[i], NULL);
        }
        t->swap_framebuffers[i] = VK_NULL_HANDLE;
        t->swap_views[i] = VK_NULL_HANDLE;
        t->rendered[i] = VK_NULL_HANDLE;
        t->presented[i] = VK_NULL_HANDLE;
    }
    if (t->swapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(v->device, t->swapchain, NULL);
    }
    t->swapchain = VK_NULL_HANDLE;
    t->swap_count = 0;
    t->swap_direct = false;
    reset_present_wait_state(t);
    bool keepable = t->captured && t->kept.instances != NULL;
    t->captured = keepable;
    t->redraw = keepable;
}

static bool presentable(vk *v, VkSurfaceKHR surface) {
    VkBool32 present = VK_FALSE;
    if (!v->presents) {
        snprintf(v->error, sizeof v->error,
                 "the backend was opened without a surface's instance extensions, or its device cannot present");
    } else if (vkGetPhysicalDeviceSurfaceSupportKHR(v->physical, v->family, surface, &present) != VK_SUCCESS ||
               !present) {
        snprintf(v->error, sizeof v->error, "the device's drawing queue cannot present to the surface");
    }
    return present;
}

static bool takes_backdrops(const umber_op *ops, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (ops[i].kind == UMBER_OP_TAKE) {
            return true;
        }
    }
    return false;
}

static bool takes_blur(const umber_op *ops, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (ops[i].kind == UMBER_OP_TAKE && (!ops[i].take.copy_only || ops[i].take.has_rim)) {
            return true;
        }
    }
    return false;
}

static bool take_fits_lens(const vk *v, const umber_take *t) {
    if (t->factor <= 0 || t->region[2] < t->factor || t->region[3] < t->factor) {
        return false;
    }
    uint32_t w = (uint32_t)(t->region[2] / t->factor);
    uint32_t h = (uint32_t)(t->region[3] / t->factor);
    if (w > v->max_render_w || h > v->max_render_h) {
        return false;
    }
    if (!t->has_rim) {
        return true;
    }
    if (t->rim_factor <= 0 || t->rim_region[2] < t->rim_factor || t->rim_region[3] < t->rim_factor) {
        return false;
    }
    uint32_t rw = (uint32_t)(t->rim_region[2] / t->rim_factor);
    uint32_t rh = (uint32_t)(t->rim_region[3] / t->rim_factor);
    return rw <= v->max_render_w && rh <= v->max_render_h;
}

static bool takes_fit_lenses(const vk *v, const umber_op *ops, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (ops[i].kind == UMBER_OP_TAKE && !take_fits_lens(v, &ops[i].take)) {
            return false;
        }
    }
    return true;
}

static bool plan_needs_rebuild(const vk *v, const umber_plan *plan) {
    if (plan->replay) {
        return (v->base.no_lenses && takes_backdrops(plan->ops, plan->op_count)) ||
               (v->base.no_blur && takes_blur(plan->ops, plan->op_count)) ||
               !takes_fit_lenses(v, plan->ops, plan->op_count) || v->base.split_pipelines != plan->split_pipelines;
    }
    return v->base.no_lenses != plan->no_lenses || v->base.no_blur != plan->no_blur ||
           v->base.split_pipelines != plan->split_pipelines || !takes_fit_lenses(v, plan->ops, plan->op_count) ||
           v->base.image_loss_generation != plan->image_loss_generation ||
           (plan->max_render_width != 0 && v->base.max_render_width != plan->max_render_width) ||
           (plan->max_render_height != 0 && v->base.max_render_height != plan->max_render_height);
}

typedef struct recovery_plan {
    const umber_plan *orig;
    umber_record *rec;
    target *active;
    bool active_empty;
    umber_plan rebuilt;
    bool rebuilt_valid;
    bool dirty_core;
    bool replan_failed;
    bool cpu_fallback;
    bool allow_undersized_materials;
    bool saw_undersized_materials;
} recovery_plan;

static bool plan_images_fit(vk *v, const umber_plan *plan) {
    for (uint32_t i = 0; i < plan->instance_count && v->evicted_count > 0; i++) {
        const umber_instance *in = &plan->instances[i];
        uint32_t ref = in->meta[1];
        if (in->meta[0] == UMBER_I_IMAGE && ref >= 1 && ref <= UMBER_IMAGES && v->evicted[ref] &&
            !image_fits(v, v->kept[ref].w, v->kept[ref].h)) {
            return false;
        }
    }
    return true;
}

static bool plan_materials_fit(vk *v, const umber_plan *plan) {
    if (!plan->has_materials || v->max_storage_range == 0) {
        return true;
    }
    VkDeviceSize rows = plan->material_count > 0 ? (VkDeviceSize)plan->material_count : 1u;
    if (rows <= v->max_storage_range / sizeof(umber_gpu_material)) {
        return true;
    }
    snprintf(v->error, sizeof v->error, "the frame's materials (%llu bytes) exceed maxStorageBufferRange (%llu bytes)",
             (unsigned long long)(rows * sizeof(umber_gpu_material)), (unsigned long long)v->max_storage_range);
    return false;
}

static bool check_recovery_materials(vk *v, const umber_plan *plan, bool allow_undersized, bool *saw_undersized) {
    if (plan_materials_fit(v, plan)) {
        return true;
    }
    if (saw_undersized != NULL) {
        *saw_undersized = true;
    }
    if (allow_undersized) {
        v->error[0] = '\0';
        return true;
    }
    return false;
}

static bool warm_recovered_frame(vk *v, recovery_plan *rp) {
    if (rp == NULL || rp->orig == NULL) {
        return true;
    }
    rp->replan_failed = false;
    const umber_plan *plan = rp->orig;
    /* Once replan has touched core scratch buffers, rp->orig's op/instance pointers are stale. */
    if (!rp->dirty_core && !plan_needs_rebuild(v, plan)) {
        rp->rebuilt_valid = false;
        return plan_images_fit(v, plan) &&
               check_recovery_materials(v, plan, rp->allow_undersized_materials, &rp->saw_undersized_materials) &&
               frame_pipelines(v, plan);
    }
    if (!plan->replay && plan->replan != NULL) {
        rp->dirty_core = true;
        rp->rebuilt_valid = false;
        if (rp->rec != NULL) {
            rp->rec->recovered_devices = v->recovered[RECOVERED_DEVICES] + 1;
            rp->rec->recovered_memory = v->recovered[RECOVERED_MEMORY];
            rp->rec->recovered_surfaces = v->recovered[RECOVERED_SURFACES];
            rp->rec->recovered_cpu = v->recovered[RECOVERED_CPU] + (rp->cpu_fallback ? 1u : 0u);
        }
        if (!plan->replan(plan->replan_data, &rp->rebuilt)) {
            rp->replan_failed = true;
            return false;
        }
        if (!plan_images_fit(v, &rp->rebuilt) ||
            !check_recovery_materials(v, &rp->rebuilt, rp->allow_undersized_materials, &rp->saw_undersized_materials) ||
            !frame_pipelines(v, &rp->rebuilt)) {
            return false;
        }
        rp->rebuilt_valid = true;
        return true;
    }
    return surviving_pipelines(v, plan, rp->allow_undersized_materials, &rp->saw_undersized_materials);
}

static bool prepare_device_teardown(vk *v) {
    clear_device_identity(v);
    if (v->abandoned_device) {
        v->unrecoverable = true;
        v->lost = true;
        return false;
    }
    VkResult idle = VK_SUCCESS;
    if (v->device != VK_NULL_HANDLE && !device_teardown_idle(v, &idle)) {
        v->abandoned_device = true;
        v->unrecoverable = true;
        v->lost = true;
        return false;
    }
    for (target *t = v->targets; t != NULL; t = t->next) {
        release_target(v, t);
    }
    return true;
}

static bool resolve_window_extent(vk *v, target *t, VkExtent2D *extent_out, bool *surface_lost_out) {
    *extent_out = (VkExtent2D){0, 0};
    *surface_lost_out = false;
    if (t->surface == VK_NULL_HANDLE || t->surface_lost) {
        *surface_lost_out = true;
        return true;
    }
    if (!v->presents) {
        snprintf(v->error, sizeof v->error,
                 "the backend was opened without a surface's instance extensions, or its device cannot present");
        return false;
    }
    VkBool32 present = VK_FALSE;
    VkResult sup = vkGetPhysicalDeviceSurfaceSupportKHR(v->physical, v->family, t->surface, &present);
    if (sup == VK_ERROR_SURFACE_LOST_KHR) {
        *surface_lost_out = true;
        return true;
    }
    if (sup != VK_SUCCESS || !present) {
        snprintf(v->error, sizeof v->error, "the device's drawing queue cannot present to the surface");
        return false;
    }
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(v->physical, t->surface, &caps);
    if (r == VK_ERROR_SURFACE_LOST_KHR) {
        *surface_lost_out = true;
        return true;
    }
    if (!check(v, r, "surface capabilities")) {
        return false;
    }
    VkExtent2D extent = swapchain_extent(t, &caps);
    if (extent.width == 0 || extent.height == 0) {
        return true;
    }
    if (!render_extent_fits(v, extent.width, extent.height)) {
        return false;
    }
    VkResult fmt_r = VK_SUCCESS;
    char why[sizeof v->error] = "";
    if (!pick_surface_format(v->physical, t, &caps, NULL, NULL, NULL, 0, &fmt_r, why, sizeof why)) {
        if (fmt_r == VK_ERROR_SURFACE_LOST_KHR) {
            *surface_lost_out = true;
            return true;
        }
        if (fmt_r != VK_SUCCESS) {
            return check(v, fmt_r, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        }
        snprintf(v->error, sizeof v->error, "%s", why);
        return false;
    }
    *extent_out = extent;
    return true;
}

static bool check_targets_fit(vk *v) {
    for (target *t = v->targets; t != NULL; t = t->next) {
        t->restore_extent = (VkExtent2D){0, 0};
        t->restore_saved_w = t->w;
        t->restore_saved_h = t->h;
        t->restore_saved_stale = t->stale;
        t->restore_saved_surface_lost = t->surface_lost;
        t->restore_saved_swap_format = t->swap_format;
        t->restore_saved_swap_readable = t->swap_readable;
        t->restore_saved_alpha_offered = t->alpha_offered;
        t->restore_surface_lost = false;
        if (!t->base.dynamic_extent) {
            if (!render_target_fits(v, t->w, t->h)) {
                return false;
            }
            t->restore_extent = (VkExtent2D){(uint32_t)t->w, (uint32_t)t->h};
            continue;
        }
        if (!resolve_window_extent(v, t, &t->restore_extent, &t->restore_surface_lost)) {
            return false;
        }
    }
    return true;
}

static void rollback_targets(vk *v) {
    for (target *u = v->targets; u != NULL; u = u->next) {
        if (!v->abandoned_device) {
            release_target(v, u);
        }
        u->w = u->restore_saved_w;
        u->h = u->restore_saved_h;
        u->stale = u->restore_saved_stale;
        u->surface_lost = u->restore_saved_surface_lost;
        u->swap_format = u->restore_saved_swap_format;
        u->swap_readable = u->restore_saved_swap_readable;
        u->alpha_offered = u->restore_saved_alpha_offered;
    }
}

static bool allocate_targets(vk *v) {
    for (target *t = v->targets; t != NULL; t = t->next) {
        if (t->restore_extent.width == 0 || t->restore_extent.height == 0) {
            continue;
        }
        if (!make_target_image(v, t, (int)t->restore_extent.width, (int)t->restore_extent.height)) {
            rollback_targets(v);
            return false;
        }
    }
    for (target *t = v->targets; t != NULL; t = t->next) {
        if (t->base.dynamic_extent) {
            t->stale = true;
            if (t->restore_surface_lost) {
                t->surface_lost = true;
            }
        }
    }
    return true;
}

static bool stage_active_window(vk *v, recovery_plan *rp) {
    if (rp == NULL || rp->active == NULL) {
        return true;
    }
    target *t = rp->active;
    rp->active_empty = false;
    if (t->surface == VK_NULL_HANDLE || !t->base.dynamic_extent || t->surface_lost || t->restore_surface_lost) {
        return true;
    }
    bool empty = false;
    /* The staging query decides this draw. An empty preflight can already be
       outdated, and an empty staging result defers acquisition to the next draw. */
    if (make_swapchain(v, t, NULL, &empty, NULL)) {
        if (empty) {
            rp->active_empty = true;
            t->stale = true;
        }
        return true;
    }
    if (t->surface_lost && !v->abandoned_device && !v->unrecoverable && !v->lost) {
        t->stale = true;
        return true;
    }
    return false;
}

static bool recover_candidate(vk *v, const device_candidate *cand, recovery_plan *rp) {
    if (open_candidate(v, cand, false) && check_targets_fit(v)) {
        bool warmed = warm_recovered_frame(v, rp);
        if ((warmed || (rp != NULL && rp->replan_failed)) && allocate_targets(v)) {
            if (!warmed || stage_active_window(v, rp)) {
                return true;
            }
            rollback_targets(v);
        }
    }
    if (rp != NULL) {
        rp->rebuilt_valid = false;
        rp->replan_failed = false;
    }
    char why[sizeof v->error];
    snprintf(why, sizeof why, "%s", v->error);
    if (!v->abandoned_device) {
        close_device(v);
    } else {
        clear_device_identity(v);
    }
    snprintf(v->error, sizeof v->error, "%s", why);
    return false;
}

static bool recover_candidates(vk *v, enum pick_mode mode, recovery_plan *rp) {
    if (v->abandoned_device) {
        v->unrecoverable = true;
        v->lost = true;
        return false;
    }
    close_device(v);
    if (v->abandoned_device) {
        v->unrecoverable = true;
        v->lost = true;
        return false;
    }
    v->error[0] = '\0';
    device_candidate *cands = NULL;
    uint32_t count = collect_candidates(v, mode, &cands);
    bool opened = false;
    for (uint32_t i = 0; i < count; i++) {
        v->error[0] = '\0';
        if (recover_candidate(v, &cands[i], rp)) {
            opened = true;
            break;
        }
        if (v->abandoned_device) {
            break;
        }
    }
    free(cands);
    return opened;
}

static bool recover_pass(vk *v, enum pick_mode mode, bool was_cpu, const char *why, recovery_plan *rp) {
    if (rp != NULL) {
        rp->cpu_fallback = false;
    }
    bool opened = recover_candidates(v, mode, rp);
    if (!opened && !v->abandoned_device && v->cpu_retry && !v->cpu) {
        if (rp != NULL) {
            rp->cpu_fallback = !was_cpu;
        }
        opened = recover_candidates(v, PICK_CPU_ONLY, rp);
        if (opened && !was_cpu) {
            on_the_cpu(v, why);
        }
    }
    return opened;
}

static bool recover(vk *v, recovery_plan *rp) {
    if (v->unrecoverable || v->abandoned_device) {
        return false;
    }
    char why[sizeof v->error];
    pipelines_ready(v);
    snprintf(why, sizeof why, "%s", v->error[0] != '\0' ? v->error : "the device was lost");
    if (v->unproven) {
        snprintf(v->error, sizeof v->error, "%.400s, again on the device opened again before it drew a frame", why);
        v->unrecoverable = true;
        v->lost = true;
        return false;
    }
    if (!prepare_device_teardown(v)) {
        snprintf(v->error, sizeof v->error, "%.400s; active GPU work could not be confirmed idle", why);
        return false;
    }
    bool was_cpu = v->device_is_cpu;
    enum pick_mode mode = v->cpu ? PICK_CPU_ONLY : (was_cpu ? PICK_ANY : PICK_GPU_ONLY);
    if (rp != NULL) {
        rp->allow_undersized_materials = false;
        rp->saw_undersized_materials = false;
    }
    bool opened = recover_pass(v, mode, was_cpu, why, rp);
    if (!opened && !v->abandoned_device && rp != NULL && rp->saw_undersized_materials) {
        rp->allow_undersized_materials = true;
        opened = recover_pass(v, mode, was_cpu, why, rp);
    }
    if (!opened) {
        char again[sizeof v->error];
        snprintf(again, sizeof again, "%s", v->error);
        snprintf(v->error, sizeof v->error, "%.240s; no device opened again: %.240s", why, again);
        v->unrecoverable = true;
        v->lost = true;
        return false;
    }
    v->device_generation++;
    publish_device_identity(v);
    describe(v);
    v->error[0] = '\0';
    v->atlas_whole = true;
    v->unproven = true;
    v->recovered[RECOVERED_DEVICES]++;
    return true;
}

static bool remake_surface(vk *v, target *t) {
    if (t->make_surface == NULL || v->abandoned_device) {
        return false;
    }
    uint64_t start_ns = now_ns();
    if (v->present_fences) {
        int queue_end = v->own_queue ? RING : SLOTS;
        settle_outcome queue_out = settle_slots_bounded(v, 0, queue_end, TEARDOWN_FENCE_TIMEOUT_NS, start_ns);
        retire_presentation_surface(v, t, t->swapchain, t->surface, true);
        t->swapchain = VK_NULL_HANDLE;
        reset_present_wait_state(t);
        if (queue_out == SETTLE_OK && !v->abandoned_device && idle_front_queue_for_presentation(v, start_ns)) {
            reclaim_presentation_bounded(v, v->device_lost, true, false);
        }
    } else {
        settle_outcome all_out = settle_slots_bounded(v, 0, SLOTS, TEARDOWN_FENCE_TIMEOUT_NS, start_ns);
        bool idled = v->device_lost;
        if (all_out == SETTLE_OK && !v->abandoned_device && !v->device_lost) {
            VkResult idle = vkDeviceWaitIdle(v->device);
            if (idle == VK_ERROR_DEVICE_LOST) {
                mark_device_lost(v);
                idled = true;
            } else if (idle == VK_SUCCESS) {
                idled = true;
            }
        }
        if (idled && all_out == SETTLE_OK && !v->abandoned_device) {
            retire_presentation_surface(v, t, t->swapchain, t->surface, false);
            t->swapchain = VK_NULL_HANDLE;
            reset_present_wait_state(t);
            reclaim_presentation_bounded(v, true, true, true);
        } else {
            retire_presentation_surface(v, t, t->swapchain, t->surface, true);
            t->swapchain = VK_NULL_HANDLE;
            reset_present_wait_state(t);
        }
    }
    if (v->abandoned_device) {
        t->surface = VK_NULL_HANDLE;
        return false;
    }
    t->surface = t->make_surface(t->surface_context, v->instance);
    if (t->surface == VK_NULL_HANDLE) {
        snprintf(v->error, sizeof v->error, "the window's surface was lost, and no new one was made");
        return false;
    }
    if (!presentable(v, t->surface)) {
        return false;
    }
    t->surface_lost = false;
    t->stale = true;
    v->recovered[RECOVERED_SURFACES]++;
    return true;
}

static umber_target *op_offscreen(umber_backend *b, int w, int h, int background, char *why, size_t why_size) {
    vk *v = (vk *)b;
    v->error[0] = '\0';
    if (broken(v) && !recover(v, NULL)) {
        snprintf(why, why_size, "the target: %s", v->error);
        return NULL;
    }
    target *t = new_target(v, w, h);
    if (t == NULL) {
        snprintf(why, why_size, "the target: %s", v->error[0] ? v->error : "no memory");
        return NULL;
    }
    t->lane = background ? BACKGROUND : FRONT;
    t->base.background = background;
    return &t->base;
}

static void op_close_target(umber_target *base) {
    target *t = (target *)base;
    vk *v = t->v;
    if (v->device == VK_NULL_HANDLE) {
        if (t->surface != VK_NULL_HANDLE && !v->abandoned_device) {
            vkDestroySurfaceKHR(v->instance, t->surface, NULL);
        }
        forget_target(v, t);
        return;
    }
    if (t->surface == VK_NULL_HANDLE) {
        retire(v, &t->scratch);
        retire_both(v, &t->image, &t->readback);
        forget_target(v, t);
        return;
    }
    uint64_t start_ns = now_ns();
    if (v->abandoned_device) {
        retire_presentation_surface(v, t, t->swapchain, t->surface, true);
        t->swapchain = VK_NULL_HANDLE;
        t->surface = VK_NULL_HANDLE;
        reset_present_wait_state(t);
        retire(v, &t->scratch);
        retire_both(v, &t->image, &t->readback);
    } else if (v->present_fences) {
        int queue_end = v->own_queue ? RING : SLOTS;
        settle_outcome queue_out = settle_slots_bounded(v, 0, queue_end, TEARDOWN_FENCE_TIMEOUT_NS, start_ns);
        retire_presentation_surface(v, t, t->swapchain, t->surface, true);
        t->swapchain = VK_NULL_HANDLE;
        t->surface = VK_NULL_HANDLE;
        reset_present_wait_state(t);
        if (queue_out == SETTLE_OK && !v->abandoned_device && idle_front_queue_for_presentation(v, start_ns)) {
            reclaim_presentation_bounded(v, v->device_lost, true, false);
        }
        if (queue_out == SETTLE_OK && !v->abandoned_device) {
            free_buffer(v, &t->readback);
            free_image(v, &t->scratch);
            free_image(v, &t->image);
        } else {
            retire(v, &t->scratch);
            retire_both(v, &t->image, &t->readback);
        }
    } else {
        settle_outcome all_out = settle_slots_bounded(v, 0, SLOTS, TEARDOWN_FENCE_TIMEOUT_NS, start_ns);
        bool idled = v->device_lost;
        if (all_out == SETTLE_OK && !v->abandoned_device && !v->device_lost) {
            VkResult idle = vkDeviceWaitIdle(v->device);
            if (idle == VK_ERROR_DEVICE_LOST) {
                mark_device_lost(v);
                idled = true;
            } else if (idle == VK_SUCCESS) {
                idled = true;
            }
        }
        if (idled && all_out == SETTLE_OK && !v->abandoned_device) {
            retire_presentation_surface(v, t, t->swapchain, t->surface, false);
            t->swapchain = VK_NULL_HANDLE;
            t->surface = VK_NULL_HANDLE;
            reset_present_wait_state(t);
            reclaim_presentation_bounded(v, true, true, true);
            if (!v->abandoned_device) {
                free_buffer(v, &t->readback);
                free_image(v, &t->scratch);
                free_image(v, &t->image);
            } else {
                retire(v, &t->scratch);
                retire_both(v, &t->image, &t->readback);
            }
        } else {
            retire_presentation_surface(v, t, t->swapchain, t->surface, true);
            t->swapchain = VK_NULL_HANDLE;
            t->surface = VK_NULL_HANDLE;
            reset_present_wait_state(t);
            retire(v, &t->scratch);
            retire_both(v, &t->image, &t->readback);
        }
    }
    forget_target(v, t);
}

umber_target *umber_window_target(umber_backend *b, VkSurfaceKHR surface, const umber_window_options *o, char *why,
                                  size_t why_size) {
    vk *v = (vk *)b;
    v->error[0] = '\0';
    bool present = (!broken(v) || recover(v, NULL)) && presentable(v, surface);
    if (!present && !v->unrecoverable && !v->abandoned_device && v->cpu_retry && !v->cpu && !v->device_is_cpu) {
        char gpu[sizeof v->error];
        snprintf(gpu, sizeof gpu, "%s", v->error);
        pipelines_ready(v);
        if (prepare_device_teardown(v)) {
            present = recover_candidates(v, PICK_CPU_ONLY, NULL);
        } else {
            snprintf(v->error, sizeof v->error, "active GPU work could not be confirmed idle");
        }
        if (present) {
            v->device_generation++;
            publish_device_identity(v);
            describe(v);
            v->atlas_whole = true;
            on_the_cpu(v, gpu);
            present = presentable(v, surface);
        } else {
            v->unrecoverable = true;
            v->lost = true;
        }
        if (!present) {
            char cpu[sizeof v->error];
            snprintf(cpu, sizeof cpu, "%s", v->error);
            snprintf(v->error, sizeof v->error, "%.240s; on the CPU in its place: %.240s", gpu, cpu);
        }
    }
    if (!present) {
        snprintf(why, why_size, "%s", v->error);
        vkDestroySurfaceKHR(v->instance, surface, NULL);
        return NULL;
    }
    target *t = alloc_target(v);
    if (t == NULL) {
        snprintf(why, why_size, "the target: no memory");
        vkDestroySurfaceKHR(v->instance, surface, NULL);
        return NULL;
    }
    t->w = o->width > 0 ? o->width : 1;
    t->h = o->height > 0 ? o->height : 1;
    t->base.dynamic_extent = true;
    t->surface = surface;
    t->make_surface = o->make_surface;
    t->surface_context = o->surface_context;
    t->wanted_format = o->format;
    t->vsync = o->vsync;
    t->transparent = o->transparent;
    t->acquire_timeout_ns = o->acquire_timeout_ns != 0 ? o->acquire_timeout_ns : DEFAULT_ACQUIRE_TIMEOUT_NS;
    bool empty = false;
    if (!make_swapchain(v, t, NULL, &empty, NULL)) {
        snprintf(why, why_size, "the swapchain: %s", v->error);
        op_close_target(&t->base);
        return NULL;
    }
    t->stale = empty;
    return &t->base;
}

static int op_resize(umber_target *base, int w, int h) {
    target *t = (target *)base;
    vk *v = t->v;
    entered(v);
    if (w == t->w && h == t->h && !t->stale) {
        return 1;
    }
    if (broken(v) && !recover(v, NULL)) {
        return 0;
    }
    if (!make_target_image(v, t, w, h)) {
        return 0;
    }
    t->stale = t->surface != VK_NULL_HANDLE;
    return 1;
}

static void op_size(const umber_target *base, int *w, int *h) {
    const target *t = (const target *)base;
    *w = t->w;
    *h = t->h;
}

static void op_capture(umber_target *base) {
    ((target *)base)->capture = true;
}

static void stamp(vk *v, slot *r, const char *name, uint32_t element) {
    if (r->query_count + (name != NULL ? 1u : 0u) >= r->query_limit) {
        return;
    }
    if (v->timestamp2) {
        v->timestamp2(r->cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, r->queries, r->query_count);
    } else {
        vkCmdWriteTimestamp(r->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, r->queries, r->query_count);
    }
    if (name != NULL && r->pass_count < UMBER_MAX_PASSES) {
        snprintf(r->names[r->pass_count], sizeof r->names[0], "%s", name);
        r->elements[r->pass_count++] = element;
    }
    r->query_count++;
}

static void begin_colour(vk *v, slot *r, image *im, VkAttachmentLoadOp load, const float *colour,
                         const VkRect2D *render_area) {
    VkRect2D area = render_area != NULL ? *render_area : (VkRect2D){{0, 0}, {(uint32_t)im->w, (uint32_t)im->h}};
    VkRenderingAttachmentInfo attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = im->view,
                                            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = load,
                                            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    if (colour) {
        memcpy(attachment.clearValue.color.float32, colour, 4 * sizeof(float));
    }
    if (v->begin_rendering) {
        VkRenderingInfo info = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = area, .layerCount = 1,
                                .colorAttachmentCount = 1, .pColorAttachments = &attachment};
        v->begin_rendering(r->cmd, &info);
    } else {
        VkRenderPassBeginInfo info = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                      .renderPass = load == VK_ATTACHMENT_LOAD_OP_CLEAR  ? v->clear_pass
                                                    : load == VK_ATTACHMENT_LOAD_OP_LOAD ? v->load_pass
                                                                                         : v->lens_pass,
                                      .framebuffer = im->framebuffer,
                                      .renderArea = area,
                                      .clearValueCount = colour ? 1 : 0,
                                      .pClearValues = &attachment.clearValue};
        vkCmdBeginRenderPass(r->cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
    }
    VkViewport viewport = {0, 0, (float)im->w, (float)im->h, 0, 1};
    vkCmdSetViewport(r->cmd, 0, 1, &viewport);
    vkCmdSetScissor(r->cmd, 0, 1, &area);
}

static void end_colour(vk *v, slot *r) {
    if (v->end_rendering) {
        v->end_rendering(r->cmd);
    } else {
        vkCmdEndRenderPass(r->cmd);
    }
}

static VkDescriptorSet draw_set(vk *v, slot *r, VkDescriptorSetLayout layout) {
    VkDescriptorSetAllocateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = r->draw_pool,
                                        .descriptorSetCount = 1, .pSetLayouts = &layout};
    VkDescriptorSet set;
    return check(v, vkAllocateDescriptorSets(v->device, &info, &set), "frame descriptor set") ? set : VK_NULL_HANDLE;
}

/* Runs one lens pass from SOURCE into INTO (logical VP_W x VP_H) without layout barriers. */
static bool lens_pass_draw(vk *v, slot *r, VkPipeline p, const image *source, image *into, int vp_w, int vp_h,
                           const float constants[8]) {
    VkDescriptorImageInfo info = {v->sampler, source->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w = {
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &info,
    };
    if (!v->push_descriptor) {
        w.dstSet = draw_set(v, r, v->lens_layout);
        if (!w.dstSet) {
            return false;
        }
        vkUpdateDescriptorSets(v->device, 1, &w, 0, NULL);
    }
    VkRect2D area = {{0, 0}, {(uint32_t)vp_w, (uint32_t)vp_h}};
    begin_colour(v, r, into, VK_ATTACHMENT_LOAD_OP_DONT_CARE, NULL, &area);
    if (vp_w != into->w || vp_h != into->h) {
        VkViewport viewport = {0, 0, (float)vp_w, (float)vp_h, 0, 1};
        vkCmdSetViewport(r->cmd, 0, 1, &viewport);
    }
    vkCmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    if (v->push_descriptor) {
        v->push_descriptor(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->lens_pipeline_layout, 0, 1, &w);
    } else {
        vkCmdBindDescriptorSets(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->lens_pipeline_layout, 0, 1, &w.dstSet, 0,
                                NULL);
    }
    vkCmdPushConstants(r->cmd, v->lens_pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       32, constants);
    vkCmdDraw(r->cmd, 3, 1, 0, 0);
    end_colour(v, r);
    return true;
}

static bool factor_uses_separable(bool aliased, bool linear_light, int factor) {
    return !aliased && factor > 1 && (linear_light || factor >= 8);
}

static bool take_uses_separable(const umber_take *t) {
    return factor_uses_separable(t->aliased, t->linear_light, t->factor);
}

static bool rim_uses_separable(const umber_take *t) {
    return t->has_rim && factor_uses_separable(t->aliased, t->linear_light, t->rim_factor);
}

static uint32_t take_pass_steps(const umber_take *t) {
    uint32_t steps = t->copy_only ? 1u : (take_uses_separable(t) ? 4u : 3u);
    if (t->has_rim) {
        steps += rim_uses_separable(t) ? 4u : 3u;
    }
    return steps;
}

static void region_down_mid_span(const int32_t region[4], int factor, int target_h, int *py_lo_out, int *mid_h_out) {
    int64_t half_f = (int64_t)factor / 2;
    int64_t raw_lo = (int64_t)region[1] - half_f;
    int64_t raw_hi = (int64_t)region[1] + (int64_t)region[3] + half_f - 1;
    int64_t max_y = target_h > 0 ? (int64_t)target_h - 1 : 0;
    int64_t py_lo = raw_lo < 0 ? 0 : (raw_lo > max_y ? max_y : raw_lo);
    int64_t py_hi = raw_hi < 0 ? 0 : (raw_hi > max_y ? max_y : raw_hi);
    if (py_hi < py_lo) {
        py_hi = py_lo;
    }
    *py_lo_out = (int)py_lo;
    *mid_h_out = (int)(py_hi - py_lo + 1);
}

static int lens_bucket_side(int n, uint32_t limit) {
    int step = n <= 256 ? 64 : (n <= 1024 ? 128 : 256);
    int b = ((n + step - 1) / step) * step;
    if (b < 64) {
        b = 64;
    }
    if (limit != 0 && (uint32_t)b > limit) {
        b = (int)limit;
    }
    return b < n ? n : b;
}

static bool fit_down_mid(vk *v, int s, int w, int h) {
    slot *r = &v->slots[s];
    int want_w = lens_bucket_side(w, v->max_render_w);
    int want_h = lens_bucket_side(h, v->max_render_h);
    if (r->down_mid.image != VK_NULL_HANDLE && w <= r->down_mid.w && h <= r->down_mid.h &&
        r->down_mid.w <= 2 * want_w && r->down_mid.h <= 2 * want_h) {
        return true;
    }
    if (!render_target_fits(v, want_w, want_h)) {
        return false;
    }
    free_image(v, &r->down_mid);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    int outer = v->fitting;
    v->fitting = s;
    bool made = make_image(v, &r->down_mid, want_w, want_h, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
    v->fitting = outer;
    return made;
}

enum { DOWN_STRIP_MAX_W = 4096 };

static bool fit_frame_down_mid(vk *v, int s, const umber_plan *plan, int target_h) {
    int max_w = 0, max_h = 0;
    int strip_cap =
        (v->max_render_w > 0 && v->max_render_w < DOWN_STRIP_MAX_W) ? (int)v->max_render_w : DOWN_STRIP_MAX_W;
    uint32_t i = 0;
    while (i < plan->op_count) {
        if (plan->ops[i].kind != UMBER_OP_TAKE) {
            i++;
            continue;
        }
        int wave_sum_w = 0;
        while (i < plan->op_count && plan->ops[i].kind == UMBER_OP_TAKE) {
            const umber_take *t = &plan->ops[i].take;
            if (take_uses_separable(t)) {
                int lw = t->region[2] / t->factor;
                int py_lo = 0, mid_h = 0;
                region_down_mid_span(t->region, t->factor, target_h, &py_lo, &mid_h);
                max_w = lw > max_w ? lw : max_w;
                max_h = mid_h > max_h ? mid_h : max_h;
                int add = wave_sum_w > 0 ? lw + 1 : lw;
                wave_sum_w = wave_sum_w <= strip_cap - add ? wave_sum_w + add : strip_cap;
            }
            if (rim_uses_separable(t)) {
                int lw = t->rim_region[2] / t->rim_factor;
                int py_lo = 0, mid_h = 0;
                region_down_mid_span(t->rim_region, t->rim_factor, target_h, &py_lo, &mid_h);
                max_w = lw > max_w ? lw : max_w;
                max_h = mid_h > max_h ? mid_h : max_h;
                int add = wave_sum_w > 0 ? lw + 1 : lw;
                wave_sum_w = wave_sum_w <= strip_cap - add ? wave_sum_w + add : strip_cap;
            }
            i++;
        }
        if (wave_sum_w > max_w) {
            max_w = wave_sum_w;
        }
    }
    return max_w == 0 || fit_down_mid(v, s, max_w, max_h);
}

static uint32_t lens_base(int s) {
    return LENS_SLOTS + (uint32_t)(s < RING ? s : 0) * (2u * UMBER_MAX_LENSES);
}

/* Power-of-two buckets make UV scale/clamp exact across bucket sizes so slots never flicker by 1 LSB. */
static int lens_pair_bucket_side(int n, uint32_t limit) {
    int b = 64;
    while (b < n && b <= INT_MAX / 2) {
        b *= 2;
    }
    if (limit != 0 && (uint32_t)b > limit) {
        b = (int)limit;
    }
    return b < n ? n : b;
}

static void lens_uv_bounds(int active_w, int active_h, int alloc_w, int alloc_h, float out[4]) {
    float aw = (float)alloc_w;
    float ah = (float)alloc_h;
    float u_lo = 0.5f / aw;
    float v_lo = 0.5f / ah;
    float u_hi = ((float)active_w - 0.5f) / aw;
    float v_hi = ((float)active_h - 0.5f) / ah;
    if (active_w < alloc_w && (alloc_w & (alloc_w - 1)) != 0) {
        u_hi = nextafterf(u_hi, 0.0f);
    }
    if (active_h < alloc_h && (alloc_h & (alloc_h - 1)) != 0) {
        v_hi = nextafterf(v_hi, 0.0f);
    }
    if (u_lo > u_hi) {
        u_lo = u_hi;
    }
    if (v_lo > v_hi) {
        v_lo = v_hi;
    }
    out[0] = u_lo;
    out[1] = v_lo;
    out[2] = u_hi;
    out[3] = v_hi;
}

static void set_lens_extent(vk *v, int s, uint32_t idx, const image *im) {
    if (v->lens_extents.mapped == NULL || idx >= LENS_EXTENTS_COUNT) {
        return;
    }
    float bounds[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    if (im != NULL && im->image != VK_NULL_HANDLE && im->w > 0 && im->h > 0 && im->active_w > 0 && im->active_h > 0) {
        lens_uv_bounds(im->active_w, im->active_h, im->w, im->h, bounds);
    }
    float *dst = (float *)((uint8_t *)v->lens_extents.mapped + (size_t)s * (size_t)v->lens_extents_stride) + idx * 4u;
    if (memcmp(dst, bounds, sizeof bounds) != 0) {
        memcpy(dst, bounds, sizeof bounds);
    }
}

static bool is_bucket_side(int side, int max_side) {
    return side == max_side || (side >= 64 && (side & (side - 1)) == 0);
}

static bool lens_pair_can_reuse(const image *low, int w, int h, int want_w, int want_h, int max_w, int max_h,
                                bool bucketed, bool allow_hysteresis) {
    if (low->image == VK_NULL_HANDLE) {
        return false;
    }
    if (!bucketed) {
        return low->w == w && low->h == h;
    }
    if (!allow_hysteresis) {
        return low->w == want_w && low->h == want_h;
    }
    return want_w <= low->w && want_h <= low->h && low->w <= 2 * want_w && low->h <= 2 * want_h &&
           is_bucket_side(low->w, max_w) && is_bucket_side(low->h, max_h);
}

static bool fit_lens_pair(vk *v, int s, image *low, image *other, uint32_t tex_slot, int w, int h, bool copy_only,
                          bool bucketed, bool allow_hysteresis) {
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    int want_w = bucketed ? lens_pair_bucket_side(w, v->max_render_w) : w;
    int want_h = bucketed ? lens_pair_bucket_side(h, v->max_render_h) : h;
    bool can_reuse =
        lens_pair_can_reuse(low, w, h, want_w, want_h, v->max_render_w, v->max_render_h, bucketed, allow_hysteresis);
    if (can_reuse) {
        low->active_w = w;
        low->active_h = h;
        if (copy_only) {
            free_image(v, other);
            return true;
        }
        if (other->image != VK_NULL_HANDLE && other->w == low->w && other->h == low->h) {
            other->active_w = w;
            other->active_h = h;
            return true;
        }
        free_image(v, other);
        int outer = v->fitting;
        v->fitting = s;
        bool made = make_image(v, other, low->w, low->h, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
        v->fitting = outer;
        if (made) {
            other->active_w = w;
            other->active_h = h;
        }
        return made;
    }
    if (!render_target_fits(v, want_w, want_h)) {
        return false;
    }
    if (low->image != VK_NULL_HANDLE) {
        write_texture(v, tex_slot, &v->textures[UMBER_ATLAS], s);
        free_image(v, low);
    }
    free_image(v, other);
    int outer = v->fitting;
    v->fitting = s;
    bool made = make_image(v, low, want_w, want_h, VK_FORMAT_R16G16B16A16_SFLOAT, usage) &&
                (copy_only || make_image(v, other, want_w, want_h, VK_FORMAT_R16G16B16A16_SFLOAT, usage));
    v->fitting = outer;
    if (!made) {
        free_image(v, low);
        return false;
    }
    low->active_w = w;
    low->active_h = h;
    if (!copy_only) {
        other->active_w = w;
        other->active_h = h;
    }
    write_texture(v, tex_slot, low, s);
    return true;
}

static bool fit_lens(vk *v, int s, const umber_take *t, bool bucketed, bool allow_hysteresis) {
    slot *r = &v->slots[s];
    uint32_t l = t->lens;
    VkImage old_low = r->low[l].image;
    int old_low_w = r->low[l].active_w;
    int old_low_h = r->low[l].active_h;
    VkImage old_rim = r->rim_low[l].image;
    int old_rim_w = r->rim_low[l].active_w;
    int old_rim_h = r->rim_low[l].active_h;
    if (!fit_lens_pair(v, s, &r->low[l], &r->other[l], lens_base(s) + l, t->region[2] / t->factor,
                       t->region[3] / t->factor, t->copy_only, bucketed, allow_hysteresis)) {
        r->lens_cache[l].valid = false;
        set_lens_extent(v, s, l, NULL);
        return false;
    }
    set_lens_extent(v, s, l, &r->low[l]);
    uint32_t rim_slot = lens_base(s) + UMBER_MAX_LENSES + l;
    bool ok = true;
    if (!t->has_rim) {
        if (r->rim_low[l].image != VK_NULL_HANDLE) {
            write_texture(v, rim_slot, &v->textures[UMBER_ATLAS], s);
            free_image(v, &r->rim_low[l]);
        }
        free_image(v, &r->rim_other[l]);
        set_lens_extent(v, s, UMBER_MAX_LENSES + l, NULL);
    } else {
        ok = fit_lens_pair(v, s, &r->rim_low[l], &r->rim_other[l], rim_slot, t->rim_region[2] / t->rim_factor,
                           t->rim_region[3] / t->rim_factor, false, bucketed, allow_hysteresis);
        set_lens_extent(v, s, UMBER_MAX_LENSES + l, ok ? &r->rim_low[l] : NULL);
    }
    if (!ok || r->low[l].image != old_low || r->low[l].active_w != old_low_w || r->low[l].active_h != old_low_h ||
        r->rim_low[l].image != old_rim || r->rim_low[l].active_w != old_rim_w || r->rim_low[l].active_h != old_rim_h) {
        r->lens_cache[l].valid = false;
    }
    return ok;
}

enum { LENS_BUCKET_BUDGET = 128 << 20 };

static uint64_t lens_pair_bytes(int w, int h, bool copy_only) {
    if (w <= 0 || h <= 0) {
        return 0;
    }
    return (uint64_t)(uint32_t)w * (uint64_t)(uint32_t)h * (copy_only ? UINT64_C(8) : UINT64_C(16));
}

static uint64_t lens_image_bytes(const image *im) {
    if (im->image == VK_NULL_HANDLE || im->w <= 0 || im->h <= 0) {
        return 0;
    }
    return (uint64_t)(uint32_t)im->w * (uint64_t)(uint32_t)im->h * UINT64_C(8);
}

static uint64_t saturating_add_u64(uint64_t a, uint64_t b) {
    return b > UINT64_MAX - a ? UINT64_MAX : a + b;
}

static uint64_t plan_bucketed_lens_bytes(const vk *v, int s, const umber_plan *plan, bool allow_hysteresis,
                                         bool used[UMBER_MAX_LENSES]) {
    const slot *r = &v->slots[s];
    if (used != NULL) {
        memset(used, 0, sizeof(bool) * UMBER_MAX_LENSES);
    }
    uint64_t total = 0;
    for (const umber_op *o = plan->ops; o < plan->ops + plan->op_count; o++) {
        if (o->kind != UMBER_OP_TAKE) {
            continue;
        }
        const umber_take *t = &o->take;
        uint32_t l = t->lens;
        if (used != NULL && l < UMBER_MAX_LENSES) {
            used[l] = true;
        }
        int w = t->region[2] / t->factor;
        int h = t->region[3] / t->factor;
        int want_w = lens_pair_bucket_side(w, v->max_render_w);
        int want_h = lens_pair_bucket_side(h, v->max_render_h);
        int eff_w = want_w;
        int eff_h = want_h;
        if (l < UMBER_MAX_LENSES && lens_pair_can_reuse(&r->low[l], w, h, want_w, want_h, v->max_render_w,
                                                        v->max_render_h, true, allow_hysteresis)) {
            eff_w = r->low[l].w;
            eff_h = r->low[l].h;
        }
        total = saturating_add_u64(total, lens_pair_bytes(eff_w, eff_h, t->copy_only));
        if (t->has_rim) {
            int rw = t->rim_region[2] / t->rim_factor;
            int rh = t->rim_region[3] / t->rim_factor;
            int rwant_w = lens_pair_bucket_side(rw, v->max_render_w);
            int rwant_h = lens_pair_bucket_side(rh, v->max_render_h);
            int reff_w = rwant_w;
            int reff_h = rwant_h;
            if (l < UMBER_MAX_LENSES && lens_pair_can_reuse(&r->rim_low[l], rw, rh, rwant_w, rwant_h, v->max_render_w,
                                                            v->max_render_h, true, allow_hysteresis)) {
                reff_w = r->rim_low[l].w;
                reff_h = r->rim_low[l].h;
            }
            total = saturating_add_u64(total, lens_pair_bytes(reff_w, reff_h, false));
        }
    }
    return total;
}

static uint64_t slot_unused_lens_bytes(const vk *v, int s, const bool used[UMBER_MAX_LENSES]) {
    const slot *r = &v->slots[s];
    uint64_t total = 0;
    for (uint32_t l = 0; l < UMBER_MAX_LENSES; l++) {
        if (used[l]) {
            continue;
        }
        total = saturating_add_u64(total, lens_image_bytes(&r->low[l]));
        total = saturating_add_u64(total, lens_image_bytes(&r->other[l]));
        total = saturating_add_u64(total, lens_image_bytes(&r->rim_low[l]));
        total = saturating_add_u64(total, lens_image_bytes(&r->rim_other[l]));
    }
    return total;
}

static void clear_slot_lens_at(vk *v, int s, uint32_t l) {
    slot *r = &v->slots[s];
    uint32_t base = lens_base(s);
    if (r->low[l].image != VK_NULL_HANDLE) {
        write_texture(v, base + l, &v->textures[UMBER_ATLAS], s);
        free_image(v, &r->low[l]);
    }
    free_image(v, &r->other[l]);
    if (r->rim_low[l].image != VK_NULL_HANDLE) {
        write_texture(v, base + UMBER_MAX_LENSES + l, &v->textures[UMBER_ATLAS], s);
        free_image(v, &r->rim_low[l]);
    }
    free_image(v, &r->rim_other[l]);
    r->lens_cache[l].valid = false;
    set_lens_extent(v, s, l, NULL);
    set_lens_extent(v, s, UMBER_MAX_LENSES + l, NULL);
}

static void clear_slot_lens_pairs(vk *v, int s) {
    for (uint32_t l = 0; l < UMBER_MAX_LENSES; l++) {
        clear_slot_lens_at(v, s, l);
    }
}

static void free_unused_slot_lens_pairs(vk *v, int s, const bool used[UMBER_MAX_LENSES]) {
    for (uint32_t l = 0; l < UMBER_MAX_LENSES; l++) {
        if (!used[l]) {
            clear_slot_lens_at(v, s, l);
        }
    }
}

static void free_mismatched_slot_lens_pairs(vk *v, int s, const umber_plan *plan, bool bucketed) {
    slot *r = &v->slots[s];
    uint32_t base = lens_base(s);
    for (const umber_op *o = plan->ops; o < plan->ops + plan->op_count; o++) {
        if (o->kind != UMBER_OP_TAKE) {
            continue;
        }
        const umber_take *t = &o->take;
        uint32_t l = t->lens;
        if (l >= UMBER_MAX_LENSES) {
            continue;
        }
        int w = t->region[2] / t->factor;
        int h = t->region[3] / t->factor;
        int want_w = bucketed ? lens_pair_bucket_side(w, v->max_render_w) : w;
        int want_h = bucketed ? lens_pair_bucket_side(h, v->max_render_h) : h;
        if (r->low[l].image != VK_NULL_HANDLE &&
            !lens_pair_can_reuse(&r->low[l], w, h, want_w, want_h, v->max_render_w, v->max_render_h, bucketed, false)) {
            write_texture(v, base + l, &v->textures[UMBER_ATLAS], s);
            free_image(v, &r->low[l]);
            free_image(v, &r->other[l]);
            r->lens_cache[l].valid = false;
            set_lens_extent(v, s, l, NULL);
        } else if (t->copy_only) {
            free_image(v, &r->other[l]);
        }
        if (!t->has_rim) {
            if (r->rim_low[l].image != VK_NULL_HANDLE) {
                write_texture(v, base + UMBER_MAX_LENSES + l, &v->textures[UMBER_ATLAS], s);
                free_image(v, &r->rim_low[l]);
            }
            free_image(v, &r->rim_other[l]);
            set_lens_extent(v, s, UMBER_MAX_LENSES + l, NULL);
        } else {
            int rw = t->rim_region[2] / t->rim_factor;
            int rh = t->rim_region[3] / t->rim_factor;
            int rwant_w = bucketed ? lens_pair_bucket_side(rw, v->max_render_w) : rw;
            int rwant_h = bucketed ? lens_pair_bucket_side(rh, v->max_render_h) : rh;
            if (r->rim_low[l].image != VK_NULL_HANDLE &&
                !lens_pair_can_reuse(&r->rim_low[l], rw, rh, rwant_w, rwant_h, v->max_render_w, v->max_render_h,
                                     bucketed, false)) {
                write_texture(v, base + UMBER_MAX_LENSES + l, &v->textures[UMBER_ATLAS], s);
                free_image(v, &r->rim_low[l]);
                free_image(v, &r->rim_other[l]);
                r->lens_cache[l].valid = false;
                set_lens_extent(v, s, UMBER_MAX_LENSES + l, NULL);
            }
        }
    }
}

static bool slot_has_lens_pairs(const vk *v, int s) {
    const slot *r = &v->slots[s];
    for (uint32_t l = 0; l < UMBER_MAX_LENSES; l++) {
        if (r->low[l].image != VK_NULL_HANDLE || r->other[l].image != VK_NULL_HANDLE ||
            r->rim_low[l].image != VK_NULL_HANDLE || r->rim_other[l].image != VK_NULL_HANDLE) {
            return true;
        }
    }
    return false;
}

static bool fit_plan_lenses_pass(vk *v, int s, const umber_plan *plan, bool bucketed, bool allow_hysteresis) {
    for (const umber_op *o = plan->ops; o < plan->ops + plan->op_count; o++) {
        if (o->kind == UMBER_OP_TAKE && !fit_lens(v, s, &o->take, bucketed, allow_hysteresis)) {
            return false;
        }
    }
    return true;
}

static bool fit_plan_lenses(vk *v, int s, const umber_plan *plan) {
    bool used[UMBER_MAX_LENSES] = {0};
    uint64_t retained_used = plan_bucketed_lens_bytes(v, s, plan, true, used);
    uint64_t unused_live = slot_unused_lens_bytes(v, s, used);
    if (retained_used > (uint64_t)LENS_BUCKET_BUDGET || unused_live > (uint64_t)LENS_BUCKET_BUDGET - retained_used) {
        free_unused_slot_lens_pairs(v, s, used);
    }
    bool try_bucketed = true;
    bool allow_hysteresis = true;
    if (retained_used > (uint64_t)LENS_BUCKET_BUDGET) {
        uint64_t fresh_used = plan_bucketed_lens_bytes(v, s, plan, false, NULL);
        allow_hysteresis = false;
        try_bucketed = fresh_used <= (uint64_t)LENS_BUCKET_BUDGET;
    }
    bool had_pairs = slot_has_lens_pairs(v, s);
    if (!allow_hysteresis) {
        free_mismatched_slot_lens_pairs(v, s, plan, try_bucketed);
    }
    if (fit_plan_lenses_pass(v, s, plan, try_bucketed, allow_hysteresis)) {
        return true;
    }
    if ((!try_bucketed && !had_pairs) || !v->starved || v->lost || v->device_lost || v->abandoned_device ||
        v->unrecoverable) {
        return false;
    }
    v->starved = false;
    v->error[0] = '\0';
    clear_slot_lens_pairs(v, s);
    if (!fit_plan_lenses_pass(v, s, plan, false, false)) {
        return false;
    }
    v->recovered[RECOVERED_MEMORY]++;
    return true;
}

typedef struct down_slice {
    const int32_t *region;
    image *low;
    uint32_t element;
    int factor;
    int py_lo;
    int mid_h;
    int x_off;
    bool linear_light;
    bool stamp_here;
} down_slice;

static bool take_down_direct(vk *v, const image *src, int src_w, int src_h, slot *r, const int32_t region[4], int f,
                             bool linear_light, bool aliased, image *low) {
    float W = (float)src_w;
    float H = (float)src_h;
    float down[8] = {
        (float)region[0] / W,
        (float)region[1] / H,
        (float)(region[0] + region[2]) / W,
        (float)(region[1] + region[3]) / H,
        1.0f / W,
        1.0f / H,
        aliased ? 1.0f : (float)f,
        linear_light ? 1.0f : 0.0f,
    };
    return lens_pass_draw(v, r, v->down, src, low, low->active_w, low->active_h, down);
}

static bool run_down_h_strip(vk *v, const image *src, int src_w, int src_h, slot *r, const down_slice *slices,
                             uint32_t s0, uint32_t s1, int strip_w, int strip_h) {
    image *mid = &r->down_mid;
    VkDescriptorImageInfo info = {v->sampler, src->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w = {
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &info,
    };
    if (!v->push_descriptor) {
        w.dstSet = draw_set(v, r, v->lens_layout);
        if (!w.dstSet) {
            return false;
        }
        vkUpdateDescriptorSets(v->device, 1, &w, 0, NULL);
    }
    move(v, r->cmd, mid, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
         VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRect2D render_area = {{0, 0}, {(uint32_t)strip_w, (uint32_t)strip_h}};
    begin_colour(v, r, mid, VK_ATTACHMENT_LOAD_OP_DONT_CARE, NULL, &render_area);
    vkCmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->down);
    if (v->push_descriptor) {
        v->push_descriptor(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->lens_pipeline_layout, 0, 1, &w);
    } else {
        vkCmdBindDescriptorSets(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->lens_pipeline_layout, 0, 1, &w.dstSet, 0,
                                NULL);
    }
    float W = (float)src_w;
    float H = (float)src_h;
    for (uint32_t k = s0; k < s1; k++) {
        const down_slice *sl = &slices[k];
        VkViewport vp = {(float)sl->x_off, 0.0f, (float)sl->low->active_w, (float)sl->mid_h, 0.0f, 1.0f};
        VkRect2D sc = {{sl->x_off, 0}, {(uint32_t)sl->low->active_w, (uint32_t)sl->mid_h}};
        vkCmdSetViewport(r->cmd, 0, 1, &vp);
        vkCmdSetScissor(r->cmd, 0, 1, &sc);
        float down_h[8] = {
            (float)sl->region[0] / W,
            (float)sl->py_lo / H,
            (float)(sl->region[0] + sl->region[2]) / W,
            (float)(sl->py_lo + sl->mid_h) / H,
            1.0f / W,
            0.0f,
            (float)sl->factor,
            sl->linear_light ? 1.0f : 0.0f,
        };
        vkCmdPushConstants(r->cmd, v->lens_pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, 32, down_h);
        vkCmdDraw(r->cmd, 3, 1, 0, 0);
    }
    end_colour(v, r);
    move(v, r->cmd, mid, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
         VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    return true;
}

static bool run_down_v_strip(vk *v, slot *r, const down_slice *slices, uint32_t s0, uint32_t s1, bool passes) {
    image *mid = &r->down_mid;
    float mw = (float)mid->w;
    float mh = (float)mid->h;
    for (uint32_t k = s0; k < s1; k++) {
        const down_slice *sl = &slices[k];
        if (passes && sl->stamp_here) {
            stamp(v, r, "lens-down", sl->element);
        }
        float down_v[8] = {
            (float)sl->x_off / mw,
            (float)((int64_t)sl->region[1] - (int64_t)sl->py_lo) / mh,
            (float)(sl->x_off + sl->low->active_w) / mw,
            (float)((int64_t)sl->region[1] + (int64_t)sl->region[3] - (int64_t)sl->py_lo) / mh,
            0.0f,
            1.0f / mh,
            (float)sl->factor,
            (float)sl->mid_h,
        };
        if (!lens_pass_draw(v, r, v->down, mid, sl->low, sl->low->active_w, sl->low->active_h, down_v)) {
            return false;
        }
    }
    return true;
}

static bool run_sep_down_slices(vk *v, const image *src, int src_w, int src_h, slot *r, down_slice *slices, uint32_t sc,
                                bool passes, uint32_t *saved_binds_out) {
    uint32_t saved = 0;
    uint32_t pos = 0;
    while (pos < sc) {
        int x_off = 0;
        int strip_h = 0;
        uint32_t end = pos;
        while (end < sc) {
            int need_x = end > pos ? x_off + 1 : x_off;
            int lw = slices[end].low->active_w;
            if (end > pos && need_x + lw > r->down_mid.w) {
                break;
            }
            slices[end].x_off = need_x;
            x_off = need_x + lw;
            if (slices[end].mid_h > strip_h) {
                strip_h = slices[end].mid_h;
            }
            end++;
        }
        if (passes && slices[pos].stamp_here) {
            stamp(v, r, "lens-down", slices[pos].element);
            slices[pos].stamp_here = false;
        }
        if (!run_down_h_strip(v, src, src_w, src_h, r, slices, pos, end, x_off, strip_h) ||
            !run_down_v_strip(v, r, slices, pos, end, passes)) {
            return false;
        }
        saved += (end - pos) - 1u;
        pos = end;
    }
    *saved_binds_out = saved;
    return true;
}

static bool take_wave_down(vk *v, const image *src, int src_w, int src_h, slot *r, const umber_plan *plan,
                           uint32_t first, uint32_t last, uint64_t cached_mask, bool passes, bool *any_blur,
                           uint32_t *saved_binds_out) {
    VkImageMemoryBarrier2 barriers[2 * UMBER_MAX_LENSES];
    uint32_t bc = 0;
    *any_blur = false;
    *saved_binds_out = 0;
    for (uint32_t i = first; i <= last; i++) {
        const umber_take *t = &plan->ops[i].take;
        if ((cached_mask & (UINT64_C(1) << t->lens)) != 0) {
            continue;
        }
        add_image_barrier(barriers, &bc, &r->low[t->lens], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        if (t->has_rim) {
            add_image_barrier(barriers, &bc, &r->rim_low[t->lens], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        *any_blur |= !t->copy_only || t->has_rim;
    }
    submit_image_barriers(v, r->cmd, barriers, bc);
    down_slice slices[2 * UMBER_MAX_LENSES];
    uint32_t sc = 0;
    for (uint32_t i = first; i <= last; i++) {
        const umber_take *t = &plan->ops[i].take;
        if ((cached_mask & (UINT64_C(1) << t->lens)) != 0) {
            continue;
        }
        bool main_sep = take_uses_separable(t), rim_sep = rim_uses_separable(t), stamped = false;
        if (!main_sep) {
            if (passes && !rim_sep) {
                stamp(v, r, "lens-down", t->element);
                stamped = true;
            }
            if (!take_down_direct(v, src, src_w, src_h, r, t->region, t->factor, t->linear_light, t->aliased,
                                  &r->low[t->lens])) {
                return false;
            }
        } else {
            int py_lo = 0, mid_h = 0;
            region_down_mid_span(t->region, t->factor, src_h, &py_lo, &mid_h);
            slices[sc++] = (down_slice){t->region, &r->low[t->lens], t->element, t->factor, py_lo, mid_h,
                                        0,         t->linear_light,  true};
            stamped = true;
        }
        if (t->has_rim && !rim_sep) {
            if (!take_down_direct(v, src, src_w, src_h, r, t->rim_region, t->rim_factor, t->linear_light, t->aliased,
                                  &r->rim_low[t->lens])) {
                return false;
            }
        } else if (rim_sep) {
            int py_lo = 0, mid_h = 0;
            region_down_mid_span(t->rim_region, t->rim_factor, src_h, &py_lo, &mid_h);
            slices[sc++] = (down_slice){
                t->rim_region, &r->rim_low[t->lens], t->element, t->rim_factor, py_lo, mid_h, 0, t->linear_light,
                !stamped};
        }
    }
    if (sc > 0 && !run_sep_down_slices(v, src, src_w, src_h, r, slices, sc, passes, saved_binds_out)) {
        return false;
    }
    bc = 0;
    for (uint32_t i = first; i <= last; i++) {
        const umber_take *t = &plan->ops[i].take;
        if ((cached_mask & (UINT64_C(1) << t->lens)) != 0) {
            continue;
        }
        add_image_barrier(barriers, &bc, &r->low[t->lens], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        if (t->has_rim) {
            add_image_barrier(barriers, &bc, &r->rim_low[t->lens], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
    }
    submit_image_barriers(v, r->cmd, barriers, bc);
    return true;
}

static bool take_wave_blur_axis(vk *v, slot *r, const umber_plan *plan, uint32_t first, uint32_t last,
                                uint64_t cached_mask, bool vertical, bool passes) {
    const char *label = vertical ? "lens-blur-y" : "lens-blur-x";
    for (uint32_t i = first; i <= last; i++) {
        const umber_take *t = &plan->ops[i].take;
        if ((cached_mask & (UINT64_C(1) << t->lens)) != 0 || (t->copy_only && !t->has_rim)) {
            continue;
        }
        if (passes) {
            stamp(v, r, label, t->element);
        }
        if (!t->copy_only) {
            image *src = vertical ? &r->other[t->lens] : &r->low[t->lens];
            image *dst = vertical ? &r->low[t->lens] : &r->other[t->lens];
            float c[8] = {0.0f,
                          0.0f,
                          (float)dst->active_w / (float)dst->w,
                          (float)dst->active_h / (float)dst->h,
                          vertical ? 0.0f : 1.0f / (float)src->w,
                          vertical ? 1.0f / (float)src->h : 0.0f,
                          t->sigma,
                          t->radius};
            if (!lens_pass_draw(v, r, v->blur, src, dst, dst->active_w, dst->active_h, c)) {
                return false;
            }
        }
        if (t->has_rim) {
            image *src = vertical ? &r->rim_other[t->lens] : &r->rim_low[t->lens];
            image *dst = vertical ? &r->rim_low[t->lens] : &r->rim_other[t->lens];
            float c[8] = {0.0f,
                          0.0f,
                          (float)dst->active_w / (float)dst->w,
                          (float)dst->active_h / (float)dst->h,
                          vertical ? 0.0f : 1.0f / (float)src->w,
                          vertical ? 1.0f / (float)src->h : 0.0f,
                          t->rim_sigma,
                          t->rim_radius};
            if (!lens_pass_draw(v, r, v->blur, src, dst, dst->active_w, dst->active_h, c)) {
                return false;
            }
        }
    }
    return true;
}

static bool take_wave_blur(vk *v, slot *r, const umber_plan *plan, uint32_t first, uint32_t last, uint64_t cached_mask,
                           bool passes) {
    VkImageMemoryBarrier2 barriers[4 * UMBER_MAX_LENSES];
    uint32_t bc = 0;
    for (uint32_t i = first; i <= last; i++) {
        const umber_take *t = &plan->ops[i].take;
        if ((cached_mask & (UINT64_C(1) << t->lens)) != 0) {
            continue;
        }
        if (!t->copy_only) {
            add_image_barrier(barriers, &bc, &r->other[t->lens], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        if (t->has_rim) {
            add_image_barrier(barriers, &bc, &r->rim_other[t->lens], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
    }
    submit_image_barriers(v, r->cmd, barriers, bc);
    if (!take_wave_blur_axis(v, r, plan, first, last, cached_mask, false, passes)) {
        return false;
    }
    bc = 0;
    for (uint32_t i = first; i <= last; i++) {
        const umber_take *t = &plan->ops[i].take;
        if ((cached_mask & (UINT64_C(1) << t->lens)) != 0) {
            continue;
        }
        if (!t->copy_only) {
            add_image_barrier(barriers, &bc, &r->other[t->lens], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            add_image_barrier(barriers, &bc, &r->low[t->lens], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        if (t->has_rim) {
            add_image_barrier(barriers, &bc, &r->rim_other[t->lens], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            add_image_barrier(barriers, &bc, &r->rim_low[t->lens], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
    }
    submit_image_barriers(v, r->cmd, barriers, bc);
    if (!take_wave_blur_axis(v, r, plan, first, last, cached_mask, true, passes)) {
        return false;
    }
    bc = 0;
    for (uint32_t i = first; i <= last; i++) {
        const umber_take *t = &plan->ops[i].take;
        if ((cached_mask & (UINT64_C(1) << t->lens)) != 0) {
            continue;
        }
        if (!t->copy_only) {
            add_image_barrier(barriers, &bc, &r->low[t->lens], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        if (t->has_rim) {
            add_image_barrier(barriers, &bc, &r->rim_low[t->lens], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
    }
    submit_image_barriers(v, r->cmd, barriers, bc);
    return true;
}

static bool take_backdrop_burst(vk *v, const image *src, int src_w, int src_h, slot *r, const umber_plan *plan,
                                uint32_t first, uint32_t last, uint64_t cached_mask, bool passes, umber_record *rec) {
    for (uint32_t i = first; i <= last; i++) {
        uint32_t l = plan->ops[i].take.lens;
        if (l < UMBER_MAX_LENSES && (cached_mask & (UINT64_C(1) << l)) == 0) {
            r->lens_cache[l].valid = false;
        }
    }
    bool any_blur = false;
    uint32_t saved_binds = 0;
    if (!take_wave_down(v, src, src_w, src_h, r, plan, first, last, cached_mask, passes, &any_blur, &saved_binds)) {
        return false;
    }
    if (any_blur && !take_wave_blur(v, r, plan, first, last, cached_mask, passes)) {
        return false;
    }
    uint32_t total_steps = 0;
    for (uint32_t i = first; i <= last; i++) {
        uint32_t l = plan->ops[i].take.lens;
        if (l < UMBER_MAX_LENSES && (cached_mask & (UINT64_C(1) << l)) != 0) {
            continue;
        }
        total_steps += take_pass_steps(&plan->ops[i].take);
    }
    rec->draws += total_steps;
    rec->pipeline_binds += total_steps - saved_binds;
    rec->descriptor_binds += total_steps - saved_binds;
    return true;
}

static const char CACHE_MAGIC[16] = {'u', 'm', 'b', 'e', 'r', ' ', 'p', 'i', 'p', 'e', 'l', 'i', 'n', 'e', 's', '\n'};
enum { CACHE_MOST = 64 << 20, VULKAN_HEADER = 16 + VK_UUID_SIZE, CACHE_EXCL_FRAME_RETRIES = 4 };

typedef struct cache_header {
    char magic[16];
    uint32_t vendor;
    uint32_t device;
    uint32_t driver;
    uint8_t uuid[VK_UUID_SIZE];
    uint32_t pipelines;
    uint64_t size;
    uint64_t sum;
} cache_header;

static uint64_t fnv_step(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 0x100000001b3ull;
    }
    return h;
}

static uint64_t cache_checksum(uint32_t pipelines, const uint8_t *data, size_t size) {
    uint64_t h = 0xcbf29ce484222325ull;
    if (pipelines != 0) {
        uint8_t meta[4] = {
            (uint8_t)(pipelines & 0xffu),
            (uint8_t)((pipelines >> 8) & 0xffu),
            (uint8_t)((pipelines >> 16) & 0xffu),
            (uint8_t)((pipelines >> 24) & 0xffu),
        };
        h = fnv_step(h, meta, sizeof meta);
    }
    return fnv_step(h, data, size);
}

static char *cache_name(const char *dir, const VkPhysicalDeviceProperties *props, const char *suffix) {
    char name[112];
    int at = snprintf(name, sizeof name, "umber-pipelines-%04x-%04x-", props->vendorID, props->deviceID);
    for (unsigned i = 0; i < VK_UUID_SIZE; i++) {
        at += snprintf(name + at, sizeof name - (size_t)at, "%02x", props->pipelineCacheUUID[i]);
    }
    snprintf(name + at, sizeof name - (size_t)at, "%s", suffix);
    size_t length = strlen(dir) + 1 + strlen(name) + 1;
    char *path = malloc(length);
    if (path != NULL) {
        snprintf(path, length, "%s/%s", dir, name);
    }
    return path;
}

static bool cache_read_transient(int err) {
    return err == ENOMEM || err == EMFILE || err == ENFILE || err == EIO;
}

static size_t read_exact(int fd, void *buf, size_t size, int *err_out) {
    uint8_t *p = buf;
    size_t got = 0;
    *err_out = 0;
    while (got < size) {
        ssize_t n = read(fd, p + got, size - got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            *err_out = errno;
            return got;
        }
        if (n == 0) {
            return got;
        }
        got += (size_t)n;
    }
    return got;
}

static bool cache_payload_valid(const uint8_t *data, const VkPhysicalDeviceProperties *props) {
    uint32_t words[4];
    memcpy(words, data, sizeof words);
    return words[0] == VULKAN_HEADER && words[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           words[2] == props->vendorID && words[3] == props->deviceID &&
           memcmp(data + 16, props->pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

typedef struct cache_owned {
    dev_t dev;
    ino_t ino;
} cache_owned;

static bool sync_fd(int fd) {
    while (fsync(fd) != 0) {
        if (errno != EINTR) {
            return false;
        }
    }
    return true;
}

static bool cache_stat_is_owned(const struct stat *st, const cache_owned *owned) {
    return S_ISREG(st->st_mode) && st->st_dev == owned->dev && st->st_ino == owned->ino;
}

static bool sync_owned_cache_fd(int fd, const char *path, const struct stat *fd_st, const cache_owned *owned) {
    if (owned == NULL || !cache_stat_is_owned(fd_st, owned)) {
        return true;
    }
    struct stat path_st;
    if (lstat(path, &path_st) != 0 || !cache_stat_is_owned(&path_st, owned)) {
        return true;
    }
    return sync_fd(fd);
}

static int read_cache_body(int fd, const struct stat *st, const VkPhysicalDeviceProperties *props, void **data_out,
                           size_t *size_out, uint32_t *pipes_out, bool *retry_out, bool *incomplete_out) {
    int status = CACHE_FOREIGN;
    bool incomplete = false;
    cache_header h;
    uint8_t *data = NULL;
    uint8_t extra = 0;
    int hdr_err = 0;
    size_t got = read_exact(fd, &h, sizeof h, &hdr_err);
    if (cache_read_transient(hdr_err)) {
        *retry_out = true;
        status = CACHE_ABSENT;
    } else if (got < sizeof h.magic || memcmp(h.magic, CACHE_MAGIC, sizeof h.magic) != 0) {
        status = CACHE_FOREIGN;
        incomplete = got < sizeof h.magic && (got == 0 || memcmp(h.magic, CACHE_MAGIC, got) == 0);
    } else if (got != sizeof h) {
        status = CACHE_CORRUPT;
        incomplete = true;
    } else if (h.vendor != props->vendorID || h.device != props->deviceID || h.driver != props->driverVersion ||
               memcmp(h.uuid, props->pipelineCacheUUID, VK_UUID_SIZE) != 0) {
        status = CACHE_STALE;
    } else if (h.pipelines != 0 &&
               ((h.pipelines & ~CACHE_PIPE_KNOWN_MASK) != 0 || (h.pipelines & CACHE_PIPE_ALL) == 0)) {
        status = CACHE_CORRUPT;
    } else if (h.size < VULKAN_HEADER || h.size > CACHE_MOST || st->st_size < 0 ||
               (uint64_t)st->st_size != sizeof h + h.size) {
        status = CACHE_CORRUPT;
        incomplete = h.size >= VULKAN_HEADER && h.size <= CACHE_MOST && st->st_size >= 0 &&
                     (uint64_t)st->st_size < sizeof h + h.size;
    } else if ((data = malloc((size_t)h.size)) == NULL) {
        *retry_out = true;
        status = CACHE_ABSENT;
    } else {
        int data_err = 0, extra_err = 0;
        size_t got_data = read_exact(fd, data, (size_t)h.size, &data_err);
        size_t got_extra = got_data == (size_t)h.size ? read_exact(fd, &extra, 1, &extra_err) : 0;
        if (cache_read_transient(data_err) || cache_read_transient(extra_err)) {
            *retry_out = true;
            status = CACHE_ABSENT;
        } else if (got_data != (size_t)h.size || got_extra != 0 ||
                   cache_checksum(h.pipelines, data, (size_t)h.size) != h.sum) {
            status = CACHE_CORRUPT;
            incomplete = got_data < (size_t)h.size;
        } else {
            status = cache_payload_valid(data, props) ? CACHE_LOADED : CACHE_CORRUPT;
        }
    }
    if (incomplete_out != NULL) {
        *incomplete_out = incomplete;
    }
    if (status == CACHE_LOADED) {
        *data_out = data;
        *size_out = (size_t)h.size;
        *pipes_out = h.pipelines;
    } else {
        free(data);
    }
    return status;
}

static int read_cache_file(const char *path, const VkPhysicalDeviceProperties *props, const cache_owned *owned,
                           void **data_out, size_t *size_out, uint32_t *pipes_out, bool *retry_out,
                           bool *incomplete_out) {
    *retry_out = false;
    if (incomplete_out != NULL) {
        *incomplete_out = false;
    }
    int fd;
    do {
        fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        if (errno == ENOENT) {
            return CACHE_ABSENT;
        }
        if (cache_read_transient(errno)) {
            *retry_out = true;
            return CACHE_ABSENT;
        }
        return CACHE_FOREIGN;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        if (cache_read_transient(err)) {
            *retry_out = true;
            return CACHE_ABSENT;
        }
        return CACHE_FOREIGN;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return CACHE_FOREIGN;
    }
    int status = read_cache_body(fd, &st, props, data_out, size_out, pipes_out, retry_out, incomplete_out);
    if (status == CACHE_LOADED && !sync_owned_cache_fd(fd, path, &st, owned)) {
        free(*data_out);
        *data_out = NULL;
        *size_out = 0;
        *pipes_out = 0;
        *retry_out = true;
        status = CACHE_ABSENT;
    }
    close(fd);
    return status;
}

enum cache_lock {
    CACHE_LOCK_HELD,
    CACHE_LOCK_BUSY,
    CACHE_LOCK_UNSUPPORTED,
    CACHE_LOCK_TRANSIENT,
};

static bool cache_lock_busy(int err) {
    return err == EWOULDBLOCK
#if defined(EAGAIN) && EAGAIN != EWOULDBLOCK
           || err == EAGAIN
#endif
        ;
}

static bool cache_lock_unsupported(int err) {
    return err == EOPNOTSUPP
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
           || err == ENOTSUP
#endif
           || err == ENOSYS || err == EINVAL;
}

/* platform: advisory non-blocking directory flock serializes O_CREAT|O_EXCL writers without stalling or deadlocking. */
static enum cache_lock lock_cache_dir(const char *where, int op, int *fd_out) {
    *fd_out = -1;
    int fd;
    do {
        fd = open(where, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return CACHE_LOCK_TRANSIENT;
    }
    while (flock(fd, op | LOCK_NB) != 0) {
        int err = errno;
        if (err == EINTR) {
            continue;
        }
        close(fd);
        if (cache_lock_busy(err)) {
            return CACHE_LOCK_BUSY;
        }
        if (cache_lock_unsupported(err)) {
            return CACHE_LOCK_UNSUPPORTED;
        }
        return CACHE_LOCK_TRANSIENT;
    }
    *fd_out = fd;
    return CACHE_LOCK_HELD;
}

static void warn_cache_file(const char *path, int status) {
    fprintf(stderr,
            "umber: the pipeline cache %s is %s, so umber neither reads nor replaces it; a person may remove it\n",
            path,
            status == CACHE_STALE     ? "another driver's"
            : status == CACHE_CORRUPT ? "damaged"
                                      : "not umber's, or cannot be read");
}

static void load_cache_base_fallback(vk *v, const VkPhysicalDeviceProperties *props) {
    void *base_data = NULL;
    size_t base_size = 0;
    uint32_t base_pipes = 0;
    bool base_retry = false;
    int base_status =
        read_cache_file(v->cache_path, props, NULL, &base_data, &base_size, &base_pipes, &base_retry, NULL);
    if (!base_retry && base_status == CACHE_LOADED) {
        v->cache_data = base_data;
        v->cache_size = base_size;
        v->cache_data_pipes = base_pipes;
        v->cache_base_pipes = base_pipes;
    } else {
        free(base_data);
    }
}

static void load_cache_locked(vk *v, const VkPhysicalDeviceProperties *props, bool unlocked) {
    void *data = NULL;
    size_t size = 0;
    uint32_t pipes = 0;
    bool retry = false;
    bool glass_incomplete = false;
    int glass = read_cache_file(v->cache_glass_path, props, NULL, &data, &size, &pipes, &retry, &glass_incomplete);
    if (retry) {
        v->cache_found = CACHE_ABSENT;
        return;
    }
    if (glass == CACHE_LOADED) {
        if (!cache_cfg_matches(v, pipes)) {
            void *base_data = NULL;
            size_t base_size = 0;
            uint32_t base_pipes = 0;
            bool base_retry = false;
            int base_status =
                read_cache_file(v->cache_path, props, NULL, &base_data, &base_size, &base_pipes, &base_retry, NULL);
            if (!base_retry && base_status == CACHE_LOADED && cache_cfg_matches(v, base_pipes)) {
                free(data);
                data = base_data;
                size = base_size;
                pipes = base_pipes;
                v->cache_base_pipes = base_pipes;
            } else {
                free(base_data);
            }
        }
        v->cache_found = CACHE_LOADED;
        v->cache_data = data;
        v->cache_size = size;
        v->cache_data_pipes = pipes;
        v->cache_tier = CACHE_TIER_GLASS;
        return;
    }
    if (glass != CACHE_ABSENT && !(unlocked && glass_incomplete)) {
        v->cache_found = glass;
        v->cache_disabled = true;
        v->cache_tier = CACHE_TIER_GLASS;
        warn_cache_file(v->cache_glass_path, glass);
        if (glass == CACHE_CORRUPT && glass_incomplete) {
            load_cache_base_fallback(v, props);
        }
        return;
    }
    bool base_incomplete = false;
    int base = read_cache_file(v->cache_path, props, NULL, &data, &size, &pipes, &retry, &base_incomplete);
    if (retry || (unlocked && base != CACHE_ABSENT && base_incomplete)) {
        v->cache_found = CACHE_ABSENT;
        return;
    }
    v->cache_found = base;
    if (base == CACHE_LOADED) {
        v->cache_data = data;
        v->cache_size = size;
        v->cache_data_pipes = pipes;
        v->cache_tier = CACHE_TIER_BASE;
        v->cache_base_pipes = pipes;
    } else if (base != CACHE_ABSENT) {
        v->cache_disabled = true;
        warn_cache_file(v->cache_path, base);
    }
}

static void load_cache(vk *v, const VkPhysicalDeviceProperties *props) {
    int lock_fd = -1;
    enum cache_lock lock = lock_cache_dir(v->cache_dir, LOCK_SH, &lock_fd);
    if (lock == CACHE_LOCK_BUSY || lock == CACHE_LOCK_TRANSIENT) {
        v->cache_found = CACHE_ABSENT;
        return;
    }
    load_cache_locked(v, props, lock == CACHE_LOCK_UNSUPPORTED);
    if (lock_fd >= 0) {
        close(lock_fd);
    }
}

static bool write_all(int fd, const void *buf, size_t size) {
    const uint8_t *p = buf;
    while (size > 0) {
        ssize_t n = write(fd, p, size);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        p += (size_t)n;
        size -= (size_t)n;
    }
    return true;
}

static bool cache_dir_permanent(int err) {
    switch (err) {
    case EOPNOTSUPP:
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP:
#endif
    case EISDIR:
    case EROFS:
    case EACCES:
    case EPERM:
    case ENOENT:
    case ENOTDIR:
    case ELOOP:
    case ENAMETOOLONG:
    case EINVAL:
        return true;
    default:
        return false;
    }
}

static bool cache_link_needs_procfs(int err) {
    switch (err) {
    case ENOENT:
    case EPERM:
    case EACCES:
    case EOPNOTSUPP:
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP:
#endif
    case ENOSYS:
    case EINVAL:
        return true;
    default:
        return false;
    }
}

static bool cache_tmpfile_fallback(int err) {
    switch (err) {
    case EOPNOTSUPP:
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP:
#endif
    case ENOSYS:
    case EISDIR:
    case EINVAL:
    case EACCES:
    case EPERM:
        return true;
    default:
        return false;
    }
}

static bool cache_link_fallback(int err) {
    switch (err) {
    case EACCES:
    case EPERM:
    case EOPNOTSUPP:
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP:
#endif
    case ENOSYS:
    case EINVAL:
    case EXDEV:
        return true;
    default:
        return false;
    }
}

enum cache_publish {
    CACHE_PUBLISH_FAILED,
    CACHE_PUBLISH_BUSY,
    CACHE_PUBLISH_CREATED,
    CACHE_PUBLISH_EXISTS,
};

static void disable_cache_dir(vk *v, const char *fmt, const char *path, int err) {
    v->cache_disabled = true;
    v->cache_dirty = false;
    v->cache_frame_flush = false;
    fprintf(stderr, fmt, path, strerror(err));
}

static enum cache_publish link_cache_fd(int fd, int place, const char *where, const char *name, int *err_out,
                                        bool *permanent_out) {
    *err_out = 0;
    *permanent_out = false;
    if (linkat(fd, "", place, name, AT_EMPTY_PATH) == 0) {
        return CACHE_PUBLISH_CREATED;
    }
    int err = errno;
    if (err == EEXIST) {
        return CACHE_PUBLISH_EXISTS;
    }
    if (cache_link_needs_procfs(err)) {
        /* platform: AT_EMPTY_PATH requires CAP_DAC_READ_SEARCH on Linux; /proc/self/fd does not */
        char self[64];
        snprintf(self, sizeof self, "/proc/self/fd/%d", fd);
        if (linkat(AT_FDCWD, self, place, name, AT_SYMLINK_FOLLOW) == 0) {
            return CACHE_PUBLISH_CREATED;
        }
        int proc_err = errno;
        if (proc_err == EEXIST) {
            return CACHE_PUBLISH_EXISTS;
        }
        *err_out = proc_err;
        if (proc_err == ENOENT) {
            struct stat st;
            *permanent_out = stat(where, &st) != 0 ? cache_dir_permanent(errno) : !S_ISDIR(st.st_mode);
        } else {
            *permanent_out = cache_dir_permanent(proc_err);
        }
        return CACHE_PUBLISH_FAILED;
    }
    *err_out = err;
    *permanent_out = cache_dir_permanent(err);
    return CACHE_PUBLISH_FAILED;
}

/* platform: non-destructive fallback when O_TMPFILE or linkat is denied (e.g. Android SELinux). */
static enum cache_publish publish_cache_excl(vk *v, int tier, const char *where, const char *name,
                                             const char *target_path, int place, const cache_header *h,
                                             const uint8_t *data, size_t size) {
    bool own_place = place < 0;
    if (own_place) {
        do {
            place = open(where, O_PATH | O_DIRECTORY | O_CLOEXEC);
        } while (place < 0 && errno == EINTR);
        if (place < 0) {
            int err = errno;
            if (cache_dir_permanent(err)) {
                disable_cache_dir(
                    v, "umber: the pipeline cache's directory %s cannot be opened (%s), so no cache is kept\n", where,
                    err);
            }
            return CACHE_PUBLISH_FAILED;
        }
    }
    size_t total = 0;
    if (!umber_base_add_size(sizeof *h, size, &total)) {
        if (own_place) {
            close(place);
        }
        return CACHE_PUBLISH_FAILED;
    }
    uint8_t *buf = malloc(total);
    if (buf == NULL) {
        if (own_place) {
            close(place);
        }
        return CACHE_PUBLISH_FAILED;
    }
    memcpy(buf, h, sizeof *h);
    memcpy(buf + sizeof *h, data, size);
    int lock_fd = -1;
    enum cache_lock lock = lock_cache_dir(where, LOCK_EX, &lock_fd);
    if (lock == CACHE_LOCK_BUSY || lock == CACHE_LOCK_TRANSIENT) {
        if (lock == CACHE_LOCK_BUSY) {
            v->cache_no_link = true;
        }
        free(buf);
        if (own_place) {
            close(place);
        }
        return lock == CACHE_LOCK_BUSY ? CACHE_PUBLISH_BUSY : CACHE_PUBLISH_FAILED;
    }
    int out;
    do {
        out = openat(place, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    } while (out < 0 && errno == EINTR);
    enum cache_publish pub = CACHE_PUBLISH_FAILED;
    if (out < 0) {
        int err = errno;
        if (err == EEXIST) {
            v->cache_no_link = true;
            pub = CACHE_PUBLISH_EXISTS;
        } else if (cache_dir_permanent(err)) {
            disable_cache_dir(v, "umber: the pipeline cache %s cannot be created (%s), so no cache is kept\n",
                              target_path, err);
        }
    } else {
        v->cache_no_link = true;
        if (v->cache_unsynced_tier == tier) {
            v->cache_unsynced_tier = CACHE_TIER_NONE;
        }
        if (write_all(out, buf, total)) {
            if (sync_fd(out)) {
                pub = CACHE_PUBLISH_CREATED;
            } else {
                struct stat st;
                if (fstat(out, &st) == 0 && S_ISREG(st.st_mode)) {
                    v->cache_unsynced_tier = tier;
                    v->cache_unsynced_dev = st.st_dev;
                    v->cache_unsynced_ino = st.st_ino;
                }
            }
        }
        close(out);
    }
    if (lock_fd >= 0) {
        close(lock_fd);
    }
    free(buf);
    if (own_place) {
        close(place);
    }
    return pub;
}

/* platform: writes pipeline cache via O_TMPFILE + linkat, falling back to O_CREAT|O_EXCL when denied. */
static enum cache_publish publish_cache_file(vk *v, int tier, const char *target_path, const cache_header *h,
                                             const uint8_t *data, size_t size) {
    char *dir = strdup(target_path);
    char *slash = dir != NULL ? strrchr(dir, '/') : NULL;
    if (slash == NULL) {
        free(dir);
        return CACHE_PUBLISH_FAILED;
    }
    *slash = '\0';
    const char *where = dir[0] != '\0' ? dir : "/";
    const char *name = slash + 1;
    if (v->cache_no_link) {
        enum cache_publish pub = publish_cache_excl(v, tier, where, name, target_path, -1, h, data, size);
        free(dir);
        return pub;
    }
    enum cache_publish pub = CACHE_PUBLISH_FAILED;
    int fd;
    do {
        fd = open(where, O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        int err = errno;
        if (cache_tmpfile_fallback(err)) {
            pub = publish_cache_excl(v, tier, where, name, target_path, -1, h, data, size);
        } else if (cache_dir_permanent(err)) {
            disable_cache_dir(
                v, "umber: the pipeline cache's directory %s cannot hold an unnamed file (%s), so no cache is kept\n",
                where, err);
        }
        free(dir);
        return pub;
    }
    int place;
    do {
        place = open(where, O_PATH | O_DIRECTORY | O_CLOEXEC);
    } while (place < 0 && errno == EINTR);
    if (place < 0) {
        int err = errno;
        if (cache_dir_permanent(err)) {
            disable_cache_dir(
                v, "umber: the pipeline cache's directory %s cannot be opened (%s), so no cache is kept\n", where, err);
        }
        close(fd);
        free(dir);
        return CACHE_PUBLISH_FAILED;
    }
    bool fallback = false;
    if (write_all(fd, h, sizeof *h) && write_all(fd, data, size) && sync_fd(fd)) {
        int link_err = 0;
        bool permanent = false;
        pub = link_cache_fd(fd, place, where, name, &link_err, &permanent);
        if (pub == CACHE_PUBLISH_FAILED) {
            if (cache_link_fallback(link_err)) {
                fallback = true;
            } else if (permanent) {
                disable_cache_dir(v, "umber: the pipeline cache %s cannot be linked (%s), so no cache is kept\n",
                                  target_path, link_err);
            }
        }
    }
    close(fd);
    if (fallback) {
        pub = publish_cache_excl(v, tier, where, name, target_path, place, h, data, size);
    }
    close(place);
    free(dir);
    return pub;
}

static void cache_adopt_data(vk *v, void *data, size_t size, uint32_t pipes) {
    free(v->cache_data);
    v->cache_data = data;
    v->cache_size = size;
    v->cache_data_pipes = pipes;
}

static void cache_refuse_occupied(vk *v, const char *path, int status, bool keep_seed) {
    if (!keep_seed) {
        cache_adopt_data(v, NULL, 0, 0);
    }
    v->cache_found = status;
    v->cache_disabled = true;
    v->cache_dirty = false;
    v->cache_frame_flush = false;
    warn_cache_file(path, status);
}

static void cache_defer_excl_retry(vk *v, bool teardown) {
    if (!teardown && v->cache_excl_retries < CACHE_EXCL_FRAME_RETRIES) {
        v->cache_excl_retries++;
        v->cache_frame_flush = true;
    }
}

static int read_cache_existing(const vk *v, const char *path, const VkPhysicalDeviceProperties *props,
                               const cache_owned *owned, void **data_out, size_t *size_out, uint32_t *pipes_out,
                               bool *busy_out, bool *retry_out, bool *incomplete_out) {
    *busy_out = false;
    *retry_out = false;
    *incomplete_out = false;
    int lock_fd = -1;
    enum cache_lock lock = lock_cache_dir(v->cache_dir, LOCK_SH, &lock_fd);
    if (lock == CACHE_LOCK_BUSY) {
        *busy_out = true;
        return CACHE_ABSENT;
    }
    if (lock == CACHE_LOCK_TRANSIENT) {
        *retry_out = true;
        return CACHE_ABSENT;
    }
    int status = read_cache_file(path, props, owned, data_out, size_out, pipes_out, retry_out, incomplete_out);
    if (lock_fd >= 0) {
        close(lock_fd);
    }
    return status;
}

static void publish_glass_cache(vk *v, const VkPhysicalDeviceProperties *props, const cache_header *h, uint8_t **data,
                                size_t size, bool teardown) {
    enum cache_publish pub = publish_cache_file(v, CACHE_TIER_GLASS, v->cache_glass_path, h, *data, size);
    if (pub == CACHE_PUBLISH_CREATED) {
        v->cache_tier = CACHE_TIER_GLASS;
        v->cache_dirty = false;
        v->cache_found = CACHE_LOADED;
        v->cache_excl_retries = 0;
        cache_adopt_data(v, *data, size, h->pipelines);
        *data = NULL;
        return;
    }
    if (pub == CACHE_PUBLISH_BUSY) {
        cache_defer_excl_retry(v, teardown);
        return;
    }
    if (pub != CACHE_PUBLISH_EXISTS) {
        return;
    }
    cache_owned owned = {v->cache_unsynced_dev, v->cache_unsynced_ino};
    const cache_owned *owned_ptr = v->cache_unsynced_tier == CACHE_TIER_GLASS ? &owned : NULL;
    void *disk_data = NULL;
    size_t disk_size = 0;
    uint32_t disk_pipes = 0;
    bool busy = false;
    bool retry = false;
    bool incomplete = false;
    int disk = read_cache_existing(v, v->cache_glass_path, props, owned_ptr, &disk_data, &disk_size, &disk_pipes, &busy,
                                   &retry, &incomplete);
    if (busy) {
        cache_defer_excl_retry(v, teardown);
        return;
    }
    if (retry || disk == CACHE_ABSENT) {
        return;
    }
    if (disk == CACHE_LOADED) {
        if (v->cache_unsynced_tier == CACHE_TIER_GLASS) {
            v->cache_unsynced_tier = CACHE_TIER_NONE;
        }
        v->cache_tier = CACHE_TIER_GLASS;
        v->cache_dirty = false;
        v->cache_found = CACHE_LOADED;
        v->cache_excl_retries = 0;
        if (cache_cfg_matches(v, disk_pipes) || v->cache_data == NULL || !cache_cfg_matches(v, v->cache_data_pipes)) {
            cache_adopt_data(v, disk_data, disk_size, disk_pipes);
        } else {
            free(disk_data);
        }
    } else if (!teardown && incomplete) {
        cache_defer_excl_retry(v, false);
    } else {
        if (v->cache_unsynced_tier == CACHE_TIER_GLASS) {
            v->cache_unsynced_tier = CACHE_TIER_NONE;
        }
        v->cache_tier = CACHE_TIER_GLASS;
        cache_refuse_occupied(v, v->cache_glass_path, disk, true);
    }
}

static void publish_base_cache(vk *v, const VkPhysicalDeviceProperties *props, const cache_header *h, uint8_t **data,
                               size_t size, bool teardown) {
    enum cache_publish pub = publish_cache_file(v, CACHE_TIER_BASE, v->cache_path, h, *data, size);
    if (pub == CACHE_PUBLISH_CREATED) {
        v->cache_tier = CACHE_TIER_BASE;
        v->cache_base_pipes = h->pipelines;
        v->cache_seeded_pipes = h->pipelines;
        v->cache_dirty = false;
        v->cache_found = CACHE_LOADED;
        v->cache_excl_retries = 0;
        cache_adopt_data(v, *data, size, h->pipelines);
        *data = NULL;
        return;
    }
    if (pub == CACHE_PUBLISH_BUSY) {
        cache_defer_excl_retry(v, teardown);
        return;
    }
    if (pub != CACHE_PUBLISH_EXISTS) {
        return;
    }
    cache_owned owned = {v->cache_unsynced_dev, v->cache_unsynced_ino};
    const cache_owned *owned_ptr = v->cache_unsynced_tier == CACHE_TIER_BASE ? &owned : NULL;
    void *disk_data = NULL;
    size_t disk_size = 0;
    uint32_t disk_pipes = 0;
    bool busy = false;
    bool retry = false;
    bool incomplete = false;
    int disk = read_cache_existing(v, v->cache_path, props, owned_ptr, &disk_data, &disk_size, &disk_pipes, &busy,
                                   &retry, &incomplete);
    if (busy) {
        cache_defer_excl_retry(v, teardown);
        return;
    }
    if (retry || disk == CACHE_ABSENT) {
        return;
    }
    if (disk == CACHE_LOADED) {
        if (v->cache_unsynced_tier == CACHE_TIER_BASE) {
            v->cache_unsynced_tier = CACHE_TIER_NONE;
        }
        v->cache_tier = CACHE_TIER_BASE;
        v->cache_base_pipes = disk_pipes;
        v->cache_found = CACHE_LOADED;
        v->cache_excl_retries = 0;
        cache_adopt_data(v, disk_data, disk_size, disk_pipes);
        if (cache_glass_ready(v) && !cache_covers_glass(v, disk_pipes)) {
            publish_glass_cache(v, props, h, data, size, teardown);
        } else {
            v->cache_dirty = false;
        }
    } else if (!teardown && incomplete) {
        cache_defer_excl_retry(v, false);
    } else {
        if (v->cache_unsynced_tier == CACHE_TIER_BASE) {
            v->cache_unsynced_tier = CACHE_TIER_NONE;
        }
        cache_refuse_occupied(v, v->cache_path, disk, false);
    }
}

static void keep_cache(vk *v, bool teardown) {
    if (!v->cache_dirty || (!teardown && !v->cache_frame_flush)) {
        return;
    }
    v->cache_frame_flush = false;
    if (v->lost || v->abandoned_device || !v->pipelines_made || v->cache == VK_NULL_HANDLE || v->cache_path == NULL ||
        v->cache_glass_path == NULL || v->cache_disabled || v->cache_tier >= CACHE_TIER_GLASS ||
        (v->cache_found != CACHE_ABSENT && v->cache_found != CACHE_LOADED)) {
        return;
    }
    if (v->cache_tier == CACHE_TIER_BASE && (!cache_glass_ready(v) || cache_covers_glass(v, v->cache_base_pipes))) {
        v->cache_dirty = false;
        return;
    }
    size_t size = 0;
    if (vkGetPipelineCacheData(v->device, v->cache, &size, NULL) != VK_SUCCESS || size < VULKAN_HEADER ||
        size > CACHE_MOST) {
        return;
    }
    uint8_t *data = malloc(size);
    if (data == NULL || vkGetPipelineCacheData(v->device, v->cache, &size, data) != VK_SUCCESS ||
        size < VULKAN_HEADER || size > CACHE_MOST) {
        free(data);
        return;
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(v->physical, &props);
    uint32_t cfg = cache_config_bits(v);
    uint32_t seeded = cache_cfg_matches(v, v->cache_seeded_pipes) ? (v->cache_seeded_pipes & CACHE_PIPE_ALL) : 0;
    uint32_t pipes = cfg | seeded | (v->cache_made_pipes & CACHE_PIPE_ALL);
    cache_header h = {
        .vendor = props.vendorID,
        .device = props.deviceID,
        .driver = props.driverVersion,
        .pipelines = pipes,
        .size = size,
        .sum = cache_checksum(pipes, data, size),
    };
    memcpy(h.magic, CACHE_MAGIC, sizeof h.magic);
    memcpy(h.uuid, props.pipelineCacheUUID, VK_UUID_SIZE);
    if (v->cache_tier == CACHE_TIER_NONE) {
        publish_base_cache(v, &props, &h, &data, size, teardown);
    } else {
        publish_glass_cache(v, &props, &h, &data, size, teardown);
    }
    free(data);
}

static VkShaderModule shapes_module(vk *v) {
    if (!v->bindless) {
        return module(v, umber_shapes_paged_spv, sizeof umber_shapes_paged_spv);
    }
    if (v->api < VK_API_VERSION_1_2) {
        return module(v, umber_shapes_bindless11_spv, sizeof umber_shapes_bindless11_spv);
    }
    return module(v, umber_shapes_spv, sizeof umber_shapes_spv);
}

static VkPipelineLayout pipe_layout_for(const vk *v, umber_pipeline p) {
    if (p == UMBER_PIPE_MATERIAL_OPAQUE || p == UMBER_PIPE_MATERIAL_GLOW) {
        return v->bindless ? v->material_pipe_layout : v->material_opaque_layout;
    }
    if (p == UMBER_PIPE_MATERIAL_GLASS) {
        return v->bindless ? v->material_pipe_layout : v->material_glass_layout;
    }
    return !v->bindless && p == UMBER_PIPE_LENS ? v->lens_shape_layout : v->shapes_layout;
}

static bool make_pipelines(vk *v) {
    VkPipelineCacheCreateInfo ci = {
        VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = v->cache_size,
        .pInitialData = v->cache_data,
    };
    if (!check(v, vkCreatePipelineCache(v->device, &ci, NULL, &v->cache), "vkCreatePipelineCache")) {
        return false;
    }
    v->cache_seeded_pipes = v->cache_data_pipes;
    VkShaderModule shapes = shapes_module(v);
    if (shapes != VK_NULL_HANDLE) {
        if (v->bindless) {
            v->pipes[UMBER_PIPE_FLAT] = pipeline(v, v->shapes_layout, shapes, "vertex_main", "fragment_main",
                                                 VK_FORMAT_R8G8B8A8_UNORM, OVER, CACHE_PIPE_BINDLESS);
            v->pipes[UMBER_PIPE_SOLID] = v->pipes[UMBER_PIPE_FLAT];
            v->pipes[UMBER_PIPE_TEXTURED] = v->pipes[UMBER_PIPE_FLAT];
            v->pipes[UMBER_PIPE_LENS] = v->pipes[UMBER_PIPE_FLAT];
        } else {
            v->pipes[UMBER_PIPE_FLAT] = pipeline(v, pipe_layout_for(v, UMBER_PIPE_FLAT), shapes, "vertex_main",
                                                 "flat_main", VK_FORMAT_R8G8B8A8_UNORM, OVER, CACHE_PIPE_FLAT);
            v->pipes[UMBER_PIPE_LIT_BORDER] = v->pipes[UMBER_PIPE_FLAT];
            if (v->pipes[UMBER_PIPE_FLAT] != VK_NULL_HANDLE) {
                v->pipes[UMBER_PIPE_SOLID] = pipeline(v, pipe_layout_for(v, UMBER_PIPE_SOLID), shapes, "vertex_main",
                                                      "solid_main", VK_FORMAT_R8G8B8A8_UNORM, OVER, CACHE_PIPE_SOLID);
            }
            if (v->pipes[UMBER_PIPE_SOLID] != VK_NULL_HANDLE) {
                v->pipes[UMBER_PIPE_TEXTURED] =
                    pipeline(v, pipe_layout_for(v, UMBER_PIPE_TEXTURED), shapes, "vertex_main", "textured_main",
                             VK_FORMAT_R8G8B8A8_UNORM, OVER, CACHE_PIPE_TEXTURED);
            }
        }
        if (v->pipes[UMBER_PIPE_TEXTURED] != VK_NULL_HANDLE) {
            v->compact_rect_opaque = pipeline(v, v->shapes_layout, shapes, "compact_rect_vert", "compact_rect_frag",
                                              VK_FORMAT_R8G8B8A8_UNORM, REPLACE, CACHE_PIPE_COMPACT_RECT_OPAQUE);
        }
        if (v->compact_rect_opaque != VK_NULL_HANDLE) {
            const char *fv = v->bindless ? "compact_fast_vert" : "compact_rect_vert";
            const char *ff = v->bindless ? "compact_fast_frag" : "compact_rect_frag";
            v->compact_fast =
                pipeline(v, v->shapes_layout, shapes, fv, ff, VK_FORMAT_R8G8B8A8_UNORM, OVER, CACHE_PIPE_COMPACT_FAST);
        }
        if (v->compact_fast != VK_NULL_HANDLE) {
            v->compact_glyph = pipeline(v, v->shapes_layout, shapes, "compact_glyph_vert", "compact_glyph_frag",
                                        VK_FORMAT_R8G8B8A8_UNORM, OVER, CACHE_PIPE_COMPACT_GLYPH);
        }
        vkDestroyShaderModule(v->device, shapes, NULL);
    }
    return v->compact_glyph != VK_NULL_HANDLE;
}

static bool make_punch(vk *v) {
    VkShaderModule shapes = shapes_module(v);
    if (shapes == VK_NULL_HANDLE) {
        return false;
    }
    v->pipes[UMBER_PIPE_PUNCH] = pipeline(v, pipe_layout_for(v, UMBER_PIPE_PUNCH), shapes, "vertex_main", "flat_main",
                                          VK_FORMAT_R8G8B8A8_UNORM, PUNCH, CACHE_PIPE_PUNCH);
    vkDestroyShaderModule(v->device, shapes, NULL);
    return v->pipes[UMBER_PIPE_PUNCH] != VK_NULL_HANDLE;
}

static bool make_lit_border(vk *v) {
    VkShaderModule shapes = shapes_module(v);
    if (shapes == VK_NULL_HANDLE) {
        return false;
    }
    v->pipes[UMBER_PIPE_LIT_BORDER] = pipeline(v, pipe_layout_for(v, UMBER_PIPE_LIT_BORDER), shapes, "vertex_main",
                                               "flat_main", VK_FORMAT_R8G8B8A8_UNORM, OVER, CACHE_PIPE_LIT_BORDER);
    vkDestroyShaderModule(v->device, shapes, NULL);
    return v->pipes[UMBER_PIPE_LIT_BORDER] != VK_NULL_HANDLE;
}

static bool make_lens_shape(vk *v) {
    VkShaderModule shapes = shapes_module(v);
    if (shapes == VK_NULL_HANDLE) {
        return false;
    }
    v->pipes[UMBER_PIPE_LENS] = pipeline(v, pipe_layout_for(v, UMBER_PIPE_LENS), shapes, "vertex_main", "lens_main",
                                         VK_FORMAT_R8G8B8A8_UNORM, OVER, CACHE_PIPE_LENS_SHAPE);
    vkDestroyShaderModule(v->device, shapes, NULL);
    return v->pipes[UMBER_PIPE_LENS] != VK_NULL_HANDLE;
}

static bool make_material_opaque(vk *v) {
    VkShaderModule shapes = shapes_module(v);
    if (shapes == VK_NULL_HANDLE) {
        return false;
    }
    v->pipes[UMBER_PIPE_MATERIAL_OPAQUE] =
        pipeline(v, pipe_layout_for(v, UMBER_PIPE_MATERIAL_OPAQUE), shapes, "vertex_main", "material_opaque_main",
                 VK_FORMAT_R8G8B8A8_UNORM, OVER, CACHE_PIPE_MATERIAL_OPAQUE);
    vkDestroyShaderModule(v->device, shapes, NULL);
    return v->pipes[UMBER_PIPE_MATERIAL_OPAQUE] != VK_NULL_HANDLE;
}

static bool make_material_glow(vk *v) {
    VkShaderModule shapes = shapes_module(v);
    if (shapes == VK_NULL_HANDLE) {
        return false;
    }
    v->pipes[UMBER_PIPE_MATERIAL_GLOW] =
        pipeline(v, pipe_layout_for(v, UMBER_PIPE_MATERIAL_GLOW), shapes, "vertex_main", "material_glow_main",
                 VK_FORMAT_R8G8B8A8_UNORM, ADD, CACHE_PIPE_MATERIAL_GLOW);
    vkDestroyShaderModule(v->device, shapes, NULL);
    return v->pipes[UMBER_PIPE_MATERIAL_GLOW] != VK_NULL_HANDLE;
}

static bool make_material_glass(vk *v) {
    VkShaderModule shapes = shapes_module(v);
    if (shapes == VK_NULL_HANDLE) {
        return false;
    }
    VkPipelineLayout layout = pipe_layout_for(v, UMBER_PIPE_MATERIAL_GLASS);
    if (v->dual_src_blend) {
        v->pipes[UMBER_PIPE_MATERIAL_GLASS] =
            pipeline(v, layout, shapes, "vertex_main", "material_glass_dual_main", VK_FORMAT_R8G8B8A8_UNORM,
                     DUAL_REPLACE, CACHE_PIPE_MATERIAL_GLASS);
        vkDestroyShaderModule(v->device, shapes, NULL);
        return v->pipes[UMBER_PIPE_MATERIAL_GLASS] != VK_NULL_HANDLE;
    }
    if (v->material_glass_punch == VK_NULL_HANDLE) {
        v->material_glass_punch = pipeline(v, layout, shapes, "vertex_main", "material_glass_punch_main",
                                           VK_FORMAT_R8G8B8A8_UNORM, PUNCH, CACHE_PIPE_MATERIAL_GLASS_PUNCH);
    }
    if (v->material_glass_punch != VK_NULL_HANDLE && v->pipes[UMBER_PIPE_MATERIAL_GLASS] == VK_NULL_HANDLE) {
        v->pipes[UMBER_PIPE_MATERIAL_GLASS] = pipeline(v, layout, shapes, "vertex_main", "material_glass_main",
                                                       VK_FORMAT_R8G8B8A8_UNORM, ADD, CACHE_PIPE_MATERIAL_GLASS);
    }
    vkDestroyShaderModule(v->device, shapes, NULL);
    return v->material_glass_punch != VK_NULL_HANDLE && v->pipes[UMBER_PIPE_MATERIAL_GLASS] != VK_NULL_HANDLE;
}

static bool make_lens_down(vk *v) {
    if (v->down != VK_NULL_HANDLE) {
        return true;
    }
    VkShaderModule lens = module(v, umber_lens_spv, sizeof umber_lens_spv);
    if (lens == VK_NULL_HANDLE) {
        return false;
    }
    v->down = pipeline(v, v->lens_pipeline_layout, lens, "cover_main", "down_main", VK_FORMAT_R16G16B16A16_SFLOAT,
                       REPLACE, CACHE_PIPE_LENS_DOWN);
    vkDestroyShaderModule(v->device, lens, NULL);
    return v->down != VK_NULL_HANDLE;
}

static bool make_lens_blur(vk *v) {
    if (v->blur != VK_NULL_HANDLE) {
        return true;
    }
    VkShaderModule lens = module(v, umber_lens_spv, sizeof umber_lens_spv);
    if (lens == VK_NULL_HANDLE) {
        return false;
    }
    v->blur = pipeline(v, v->lens_pipeline_layout, lens, "cover_main", "blur_main", VK_FORMAT_R16G16B16A16_SFLOAT,
                       REPLACE, CACHE_PIPE_LENS_BLUR);
    vkDestroyShaderModule(v->device, lens, NULL);
    return v->blur != VK_NULL_HANDLE;
}

static bool make_optional_pipeline(vk *v, bool (*make)(vk *)) {
    if (make(v)) {
        return true;
    }
    if (!v->lost && v->starved && reclaim(v)) {
        v->error[0] = '\0';
        if (make(v)) {
            v->recovered[RECOVERED_MEMORY]++;
            return true;
        }
    }
    v->pipelines_made = false;
    return false;
}

static bool frame_pipelines(vk *v, const umber_plan *plan) {
    if (v->down == VK_NULL_HANDLE && takes_backdrops(plan->ops, plan->op_count) &&
        !make_optional_pipeline(v, make_lens_down)) {
        return false;
    }
    if (v->blur == VK_NULL_HANDLE && takes_blur(plan->ops, plan->op_count) &&
        !make_optional_pipeline(v, make_lens_blur)) {
        return false;
    }
    for (uint32_t i = 0; i < plan->op_count; i++) {
        const umber_op *o = &plan->ops[i];
        if (o->kind == UMBER_OP_DRAW && o->pipe == UMBER_PIPE_PUNCH && v->pipes[UMBER_PIPE_PUNCH] == VK_NULL_HANDLE &&
            !make_optional_pipeline(v, make_punch)) {
            return false;
        }
        if (o->kind == UMBER_OP_DRAW && o->pipe == UMBER_PIPE_LENS && v->pipes[UMBER_PIPE_LENS] == VK_NULL_HANDLE &&
            !make_optional_pipeline(v, make_lens_shape)) {
            return false;
        }
        if (o->kind == UMBER_OP_DRAW && o->pipe == UMBER_PIPE_LIT_BORDER &&
            v->pipes[UMBER_PIPE_LIT_BORDER] == VK_NULL_HANDLE && !make_optional_pipeline(v, make_lit_border)) {
            return false;
        }
        if (o->kind == UMBER_OP_DRAW && o->pipe == UMBER_PIPE_MATERIAL_OPAQUE &&
            v->pipes[UMBER_PIPE_MATERIAL_OPAQUE] == VK_NULL_HANDLE &&
            !make_optional_pipeline(v, make_material_opaque)) {
            return false;
        }
        if (o->kind == UMBER_OP_DRAW && o->pipe == UMBER_PIPE_MATERIAL_GLOW &&
            v->pipes[UMBER_PIPE_MATERIAL_GLOW] == VK_NULL_HANDLE && !make_optional_pipeline(v, make_material_glow)) {
            return false;
        }
        if (o->kind == UMBER_OP_DRAW && o->pipe == UMBER_PIPE_MATERIAL_GLASS &&
            v->pipes[UMBER_PIPE_MATERIAL_GLASS] == VK_NULL_HANDLE && !make_optional_pipeline(v, make_material_glass)) {
            return false;
        }
    }
    return true;
}

static bool plan_has_lit_border_instance(const umber_plan *plan) {
    for (uint32_t i = 0; i < plan->instance_count; i++) {
        const umber_instance *in = &plan->instances[i];
        if (in->meta[0] == UMBER_I_BORDER && in->p0[3] > 0.0f) {
            return true;
        }
    }
    return false;
}

static bool plan_has_surviving_lens_instance(const umber_plan *plan, uint64_t fit_lenses, bool material_glass) {
    for (uint32_t i = 0; i < plan->instance_count; i++) {
        const umber_instance *in = &plan->instances[i];
        bool match = material_glass ? (in->meta[0] == UMBER_I_MATERIAL && (in->meta[3] & UMBER_INST_GLASS) != 0)
                                    : (in->meta[0] == UMBER_I_LENS);
        if (match && in->meta[1] < UMBER_MAX_LENSES && (fit_lenses & (UINT64_C(1) << in->meta[1])) != 0) {
            return true;
        }
    }
    return false;
}

static bool surviving_pipelines(vk *v, const umber_plan *plan, bool allow_undersized_materials,
                                bool *saw_undersized_materials) {
    if (!check_recovery_materials(v, plan, allow_undersized_materials, saw_undersized_materials)) {
        return false;
    }
    if (plan->replay && ((v->base.no_lenses && takes_backdrops(plan->ops, plan->op_count)) ||
                         (v->base.no_blur && takes_blur(plan->ops, plan->op_count)) ||
                         !takes_fit_lenses(v, plan->ops, plan->op_count))) {
        return true;
    }
    if (!plan_images_fit(v, plan)) {
        return false;
    }
    bool need_down = false, need_blur = false, need_punch = false, need_lit_border = false;
    bool has_lens_op = false, need_mat_opaque = false, need_mat_glow = false, has_mat_glass_op = false;
    uint64_t fit_lenses = 0;
    for (uint32_t i = 0; i < plan->op_count; i++) {
        const umber_op *o = &plan->ops[i];
        if (o->kind == UMBER_OP_TAKE) {
            if (!v->base.no_lenses && !(v->base.no_blur && (!o->take.copy_only || o->take.has_rim)) &&
                take_fits_lens(v, &o->take)) {
                need_down = true;
                if (!o->take.copy_only || o->take.has_rim) {
                    need_blur = true;
                }
                if (o->take.lens < UMBER_MAX_LENSES) {
                    fit_lenses |= UINT64_C(1) << o->take.lens;
                }
            }
        } else if (o->kind == UMBER_OP_COMPOSE) {
            continue;
        } else if (o->pipe == UMBER_PIPE_PUNCH) {
            need_punch = true;
        } else if (o->pipe == UMBER_PIPE_LIT_BORDER) {
            need_lit_border = true;
        } else if (o->pipe == UMBER_PIPE_LENS) {
            has_lens_op = true;
        } else if (o->pipe == UMBER_PIPE_MATERIAL_OPAQUE) {
            need_mat_opaque = true;
        } else if (o->pipe == UMBER_PIPE_MATERIAL_GLOW) {
            need_mat_glow = true;
        } else if (o->pipe == UMBER_PIPE_MATERIAL_GLASS) {
            has_mat_glass_op = true;
        }
    }
    if (!need_lit_border && v->pipes[UMBER_PIPE_LIT_BORDER] == VK_NULL_HANDLE && plan->split_pipelines) {
        need_lit_border = plan_has_lit_border_instance(plan);
    }
    bool need_lens_shape =
        need_down && v->pipes[UMBER_PIPE_LENS] == VK_NULL_HANDLE &&
        (plan->instance_count == 0 ? has_lens_op : plan_has_surviving_lens_instance(plan, fit_lenses, false));
    bool need_mat_glass =
        need_down && v->pipes[UMBER_PIPE_MATERIAL_GLASS] == VK_NULL_HANDLE &&
        (plan->instance_count == 0 ? has_mat_glass_op : plan_has_surviving_lens_instance(plan, fit_lenses, true));
    if (need_down && v->down == VK_NULL_HANDLE && !make_optional_pipeline(v, make_lens_down)) {
        return false;
    }
    if (need_blur && v->blur == VK_NULL_HANDLE && !make_optional_pipeline(v, make_lens_blur)) {
        return false;
    }
    if (need_punch && v->pipes[UMBER_PIPE_PUNCH] == VK_NULL_HANDLE && !make_optional_pipeline(v, make_punch)) {
        return false;
    }
    if (need_lens_shape && v->pipes[UMBER_PIPE_LENS] == VK_NULL_HANDLE && !make_optional_pipeline(v, make_lens_shape)) {
        return false;
    }
    if (need_lit_border && v->pipes[UMBER_PIPE_LIT_BORDER] == VK_NULL_HANDLE &&
        !make_optional_pipeline(v, make_lit_border)) {
        return false;
    }
    if (need_mat_opaque && v->pipes[UMBER_PIPE_MATERIAL_OPAQUE] == VK_NULL_HANDLE &&
        !make_optional_pipeline(v, make_material_opaque)) {
        return false;
    }
    if (need_mat_glow && v->pipes[UMBER_PIPE_MATERIAL_GLOW] == VK_NULL_HANDLE &&
        !make_optional_pipeline(v, make_material_glow)) {
        return false;
    }
    if (need_mat_glass && v->pipes[UMBER_PIPE_MATERIAL_GLASS] == VK_NULL_HANDLE &&
        !make_optional_pipeline(v, make_material_glass)) {
        return false;
    }
    return true;
}

static int make_on_thread(void *data) {
    vk *v = data;
    on_maker = true;
    v->pipelines_made = make_pipelines(v);
    return 0;
}

static bool pipelines_ready(vk *v) {
    if (v->making_started && !v->making_joined) {
        thrd_join(v->making, NULL);
        v->making_joined = true;
        if (!v->pipelines_made) {
            snprintf(v->error, sizeof v->error, "pipelines: %s", v->maker_error[0] ? v->maker_error : "not made");
        }
        if (v->maker_lost) {
            mark_device_lost(v);
        }
    }
    return v->pipelines_made;
}

static void refresh_slot(vk *v, int s) {
    uint8_t bit = (uint8_t)(1u << s);
    if ((v->stale_slots & bit) == 0u) {
        return;
    }
    for (uint32_t i = 1; i <= UMBER_IMAGES; i++) {
        if ((v->stale[i] & bit) == 0u) {
            continue;
        }
        write_texture(v, i, v->textures[i].image != VK_NULL_HANDLE ? &v->textures[i] : &v->textures[UMBER_ATLAS], s);
        v->stale[i] &= (uint8_t)~bit;
    }
    v->stale_slots &= (uint8_t)~bit;
}

static bool lose_capture(vk *v, target *t, const char *why) {
    snprintf(v->error, sizeof v->error, "the captured frame was lost with its device, and %s", why);
    t->captured = false;
    t->redraw = false;
    return false;
}

static bool replay_target_matches(const target *t, const umber_plan *plan) {
    if (t->w != plan->replay_w || t->h != plan->replay_h) {
        return false;
    }
    if (plan->replay_presented && (!t->swap_readable || t->swap_format != (VkFormat)plan->replay_swap_format)) {
        return false;
    }
    return true;
}

static int acquire(vk *v, target *t, slot *r, const umber_plan *plan, uint64_t budget_ns, uint64_t start_ns,
                   uint32_t *swap, bool *skip, bool *busy, bool *stale, bool *mismatch) {
    *skip = false;
    *busy = false;
    *stale = false;
    *mismatch = false;
    if (v->abandoned_device || v->unrecoverable) {
        return 0;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        if (target_is_stale(t, plan)) {
            *skip = true;
            *stale = true;
            return 1;
        }
        if (t->stale || t->swapchain == VK_NULL_HANDLE ||
            (t->present_wait_mode != PRESENT_WAIT_OFF && t->present_id_next == 0)) {
            bool empty = false;
            bool became_stale = false;
            if (!make_swapchain(v, t, plan, &empty, &became_stale)) {
                return 0;
            }
            if (empty) {
                t->stale = true;
                *skip = true;
                return 1;
            }
            if (became_stale || target_is_stale(t, plan)) {
                *skip = true;
                *stale = true;
                return 1;
            }
        }
        if (plan->replay && !replay_target_matches(t, plan)) {
            *mismatch = true;
            return 1;
        }
        if (!plan->replay && t->capture_presented &&
            (!t->swap_readable || t->swap_format != t->capture_presented_format)) {
            t->capture_presented = false;
            return lose_capture(v, t, "the swapchain's format or readability changed");
        }
        if (!v->present_fences && has_deferred_idle_presentation(v)) {
            settle_outcome idle_out = reclaim_idle_presentation(v, budget_ns, start_ns);
            if (idle_out == SETTLE_ERROR || v->abandoned_device || v->unrecoverable) {
                return 0;
            }
            if (idle_out == SETTLE_TIMEOUT) {
                *skip = true;
                *busy = true;
                return 1;
            }
            if (target_is_stale(t, plan)) {
                *skip = true;
                *stale = true;
                return 1;
            }
        }
        uint64_t timeout_ns = remaining_budget(budget_ns, start_ns);
        VkResult a = vkAcquireNextImageKHR(v->device, t->swapchain, timeout_ns, r->acquired, r->acquire_fence, swap);
        if (a == VK_SUCCESS) {
            r->acquire_pending = true;
            t->swap_used = true;
            return 1;
        }
        if (a == VK_SUBOPTIMAL_KHR) {
            r->acquire_pending = true;
            t->swap_used = true;
#ifndef __ANDROID__
            /* platform: Android returns VK_SUBOPTIMAL_KHR on every rotated frame under identity preTransform. */
            t->stale = true;
#endif
            return 1;
        }
        if (a == VK_TIMEOUT || a == VK_NOT_READY) {
            *skip = true;
            *busy = true;
            return 1;
        }
        if (a != VK_ERROR_OUT_OF_DATE_KHR) {
            return surface_check(v, t, a, "vkAcquireNextImageKHR");
        }
        t->stale = true;
    }
    return check(v, VK_ERROR_OUT_OF_DATE_KHR, "vkAcquireNextImageKHR");
}

typedef struct unsubmitted {
    VkImageLayout atlas;
    VkImageLayout low[UMBER_MAX_LENSES];
    VkImageLayout other[UMBER_MAX_LENSES];
    VkImageLayout rim_low[UMBER_MAX_LENSES];
    VkImageLayout rim_other[UMBER_MAX_LENSES];
    VkImageLayout down_mid;
    uint64_t taken_back_latest;
    bool has_lenses;
} unsubmitted;

static unsubmitted before_recording(vk *v, const slot *r, bool has_lenses) {
    unsubmitted u = {.atlas = v->textures[UMBER_ATLAS].layout,
                     .down_mid = r->down_mid.layout,
                     .taken_back_latest = v->taken_back_latest,
                     .has_lenses = has_lenses};
    if (has_lenses) {
        for (int k = 0; k < UMBER_MAX_LENSES; k++) {
            u.low[k] = r->low[k].layout;
            u.other[k] = r->other[k].layout;
            u.rim_low[k] = r->rim_low[k].layout;
            u.rim_other[k] = r->rim_other[k].layout;
        }
    }
    return u;
}

static void unsubmit_window(vk *v, lane *l, target *t, slot *r, uint32_t swap) {
    VkSemaphoreSubmitInfo wait = {
        VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = r->acquired,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkSemaphoreSubmitInfo signal = {
        VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = l->timeline,
        .value = l->submitted + 1,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkSubmitInfo2 waited = {
        VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = 1,      .pWaitSemaphoreInfos = &wait,
        .signalSemaphoreInfoCount = 1,   .pSignalSemaphoreInfos = &signal,
    };
    if (queue_submit(v, l->queue, &waited, r->fence) == VK_SUCCESS) {
        r->submitted = true;
        r->has_frame = false;
        r->serial = ++l->submitted;
        r->frame = UINT64_MAX;
        VkResult idle = vkDeviceWaitIdle(v->device);
        if (idle == VK_ERROR_DEVICE_LOST) {
            mark_device_lost(v);
        }
        bool idled = idle == VK_SUCCESS;
        if (idled) {
            r->submitted = false;
            r->fence_signaled = true;
            if (r->serial > l->completed) {
                l->completed = r->serial;
            }
            reset_or_replace_fence(v, &r->fence, &r->fence_signaled);
        }
        if (idled && r->acquire_pending) {
            VkResult acq = check_fence_done_timeout(v, r->acquire_fence, TEARDOWN_FENCE_TIMEOUT_NS);
            if (acq == VK_SUCCESS) {
                r->acquire_pending = false;
                r->acquire_fence_signaled = true;
                reset_or_replace_fence(v, &r->acquire_fence, &r->acquire_fence_signaled);
            } else if (acq == VK_ERROR_DEVICE_LOST) {
                r->acquire_pending = false;
            }
        }
        VkReleaseSwapchainImagesInfoKHR given = {
            VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_KHR,
            .swapchain = t->swapchain,
            .imageIndexCount = 1,
            .pImageIndices = &swap,
        };
        if (!idled || r->acquire_pending || v->release_images == NULL ||
            v->release_images(v->device, &given) != VK_SUCCESS) {
            t->stale = true;
        }
        return;
    }
    /* No queue waited on r->acquired; establish acquire_fence completion before replacing it. */
    t->stale = true;
    r->acquired_unwaited = true;
    if (r->acquire_pending) {
        VkResult acq = check_fence_done_timeout(v, r->acquire_fence, TEARDOWN_FENCE_TIMEOUT_NS);
        if (acq == VK_SUCCESS) {
            r->acquire_pending = false;
            r->acquire_fence_signaled = true;
            reset_or_replace_fence(v, &r->acquire_fence, &r->acquire_fence_signaled);
        } else if (acq == VK_ERROR_DEVICE_LOST) {
            r->acquire_pending = false;
            return;
        } else {
            return;
        }
    }
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore fresh = VK_NULL_HANDLE;
    if (vkCreateSemaphore(v->device, &sci, NULL, &fresh) == VK_SUCCESS) {
        vkDestroySemaphore(v->device, r->acquired, NULL);
        r->acquired = fresh;
        r->acquired_unwaited = false;
    }
}

static int unsubmit(vk *v, lane *l, target *t, slot *r, const unsubmitted *u, bool window, uint32_t swap) {
    char why[sizeof v->error];
    snprintf(why, sizeof why, "%s", v->error);
    v->textures[UMBER_ATLAS].layout = u->atlas;
    if (u->has_lenses) {
        for (int k = 0; k < UMBER_MAX_LENSES; k++) {
            r->low[k].layout = u->low[k];
            r->other[k].layout = u->other[k];
            r->rim_low[k].layout = u->rim_low[k];
            r->rim_other[k].layout = u->rim_other[k];
        }
    }
    r->down_mid.layout = u->down_mid;
    r->instances_plan_gen = 0;
    r->materials_plan_gen = 0;
    memset(r->lens_cache, 0, sizeof r->lens_cache);
    v->lens_fp_valid = false;
    v->taken_back_latest = u->taken_back_latest;
    for (uint32_t i = r->done_count; i-- > 0;) {
        v->textures[r->done[i].slot].layout = r->done[i].prev_layout;
        v->taken_back[r->done[i].slot] = 0;
    }
    if (r->done_count > 0) {
        if (v->pending_count == 0 && t->lane == FRONT) {
            free(v->pending);
            v->pending = r->done;
            v->pending_count = r->done_count;
            v->pending_capacity = r->done_count;
        } else {
            memcpy(v->pending + v->pending_count, r->done, r->done_count * sizeof *r->done);
            v->pending_count += r->done_count;
            free(r->done);
        }
        r->done = NULL;
        r->done_count = 0;
    }
    t->captured = false;
    t->base.folded_clear = false;
    if (window) {
        unsubmit_window(v, l, t, r, swap);
    }
    snprintf(v->error, sizeof v->error, "%s", why);
    return 0;
}

static int take(vk *v, lane *l) {
    int s = l->first + (int)l->next;
    if (finished(v, s)) {
        return s;
    }
    for (int k = l->first; k < l->first + l->count; k++) {
        if (finished(v, k)) {
            return k;
        }
        if (v->slots[k].serial < v->slots[s].serial) {
            s = k;
        }
    }
    return s;
}

enum { IMAGE_REF_WORDS = (UMBER_IMAGES + 64) / 64 };

typedef struct image_ref_set {
    uint64_t bits[IMAGE_REF_WORDS];
    bool built;
} image_ref_set;

static void build_image_refs(const umber_plan *plan, image_ref_set *set) {
    if (set->built) {
        return;
    }
    memset(set->bits, 0, sizeof set->bits);
    const uint8_t *kinds = plan->inst_kinds;
    for (uint32_t i = 0; i < plan->instance_count; i++) {
        if (kinds != NULL && kinds[i] != UMBER_STAT_IMAGE) {
            continue;
        }
        const umber_instance *in = &plan->instances[i];
        uint32_t ref = in->meta[1];
        if (in->meta[0] == UMBER_I_IMAGE && ref <= UMBER_IMAGES) {
            set->bits[ref >> 6] |= UINT64_C(1) << (ref & 63u);
        }
    }
    set->built = true;
}

static bool image_ref_has(const image_ref_set *set, uint32_t ref) {
    return ref <= UMBER_IMAGES && (set->bits[ref >> 6] & (UINT64_C(1) << (ref & 63u))) != 0;
}

/* Takes pending uploads for LANE into *TAKEN and *COUNT; returns false on host OOM. */
static bool carry(vk *v, int lane_number, const umber_plan *plan, image_ref_set *refs, pending **taken,
                  uint32_t *count) {
    *taken = NULL;
    *count = 0;
    if (lane_number == FRONT) {
        *count = v->pending_count;
        *taken = v->pending;
        v->pending = NULL;
        v->pending_count = 0;
        v->pending_capacity = 0;
        return true;
    }
    if (v->pending_count == 0) {
        return true;
    }
    build_image_refs(plan, refs);
    uint32_t n = 0;
    for (uint32_t i = 0; i < v->pending_count; i++) {
        n += image_ref_has(refs, v->pending[i].slot);
    }
    if (n == 0) {
        return true;
    }
    *taken = malloc(n * sizeof **taken);
    if (*taken == NULL) {
        snprintf(v->error, sizeof v->error, "the frame's uploads: no memory");
        return false;
    }
    uint32_t keep = 0;
    for (uint32_t i = 0; i < v->pending_count; i++) {
        if (image_ref_has(refs, v->pending[i].slot)) {
            (*taken)[(*count)++] = v->pending[i];
        } else {
            v->pending[keep++] = v->pending[i];
        }
    }
    v->pending_count = keep;
    return true;
}

static uint64_t waits_for_back(vk *v, const umber_plan *plan, image_ref_set *refs) {
    uint64_t after = 0;
    uint64_t done = v->lanes[BACKGROUND].completed;
    if (v->taken_back_latest <= done) {
        return 0;
    }
    build_image_refs(plan, refs);
    for (uint32_t w = 0; w < IMAGE_REF_WORDS; w++) {
        uint64_t word = refs->bits[w];
        while (word != 0) {
            uint32_t bit = umber_base_ctz64(word);
            uint32_t ref = (w << 6) | bit;
            word &= word - 1u;
            if (ref <= UMBER_IMAGES) {
                uint64_t taken = v->taken_back[ref];
                if (taken > done && taken > after) {
                    after = taken;
                }
            }
        }
    }
    return after;
}

static bool restore(vk *v, const umber_plan *plan);

static void keep_frame(target *t, const umber_plan *plan, bool capture_presented) {
    kept_frame *k = &t->kept;
    if (k->instances != NULL && plan->instances == k->instances) {
        return;
    }
    size_t inst_slots = 0;
    size_t inst_bytes = 0;
    umber_instance *instances = umber_base_add_size((size_t)plan->instance_count, 1u, &inst_slots) &&
                                        umber_base_mul_size(inst_slots, sizeof *instances, &inst_bytes)
                                    ? realloc(k->instances, inst_bytes)
                                    : NULL;
    if (instances != NULL) {
        k->instances = instances;
    }
    size_t op_slots = 0;
    size_t op_bytes = 0;
    umber_op *ops = umber_base_add_size((size_t)plan->op_count, 1u, &op_slots) &&
                            umber_base_mul_size(op_slots, sizeof *ops, &op_bytes)
                        ? realloc(k->ops, op_bytes)
                        : NULL;
    if (ops != NULL) {
        k->ops = ops;
    }
    umber_gpu_material *materials = NULL;
    if (plan->has_materials && plan->material_count != 0) {
        size_t mat_bytes = 0;
        if (umber_base_mul_size((size_t)plan->material_count, sizeof *materials, &mat_bytes)) {
            materials = realloc(k->materials, mat_bytes);
        }
        if (materials != NULL) {
            k->materials = materials;
        }
    } else {
        free(k->materials);
        k->materials = NULL;
    }
    if (instances == NULL || ops == NULL || (plan->has_materials && plan->material_count != 0 && materials == NULL)) {
        free(k->instances);
        free(k->ops);
        free(k->materials);
        *k = (kept_frame){0};
        return;
    }
    if (plan->instance_count != 0) {
        memcpy(k->instances, plan->instances, plan->instance_count * sizeof *instances);
    }
    if (plan->op_count != 0) {
        memcpy(k->ops, plan->ops, plan->op_count * sizeof *ops);
    }
    if (plan->has_materials && plan->material_count != 0) {
        memcpy(k->materials, plan->materials, (size_t)plan->material_count * sizeof *materials);
    }
    k->instance_count = plan->instance_count;
    k->op_count = plan->op_count;
    k->main_op = plan->main_op;
    k->material_count = plan->has_materials ? plan->material_count : 0;
    k->studio = plan->studio;
    k->has_materials = plan->has_materials;
    k->w = t->w;
    k->h = t->h;
    memcpy(k->clear, plan->clear, sizeof k->clear);
    memcpy(k->folded_clear, plan->folded_clear, sizeof k->folded_clear);
    memcpy(k->scratch_clear, plan->scratch_clear, sizeof k->scratch_clear);
    memcpy(k->fold_cover, plan->fold_cover, sizeof k->fold_cover);
    k->frame = plan->frame;
    k->presented = capture_presented;
    k->swap_format = capture_presented ? t->swap_format : VK_FORMAT_UNDEFINED;
    k->split_pipelines = plan->split_pipelines;
    k->fold_first_fill = plan->fold_first_fill;
    k->images_given = t->v->images_given;
    k->draws_glyphs = false;
    for (uint32_t i = 0; i < k->instance_count && !k->draws_glyphs; i++) {
        k->draws_glyphs = k->instances[i].meta[0] == UMBER_I_GLYPH;
    }
    k->atlas_generation = k->draws_glyphs ? umber_atlas_generation(&t->v->base) : 0;
    k->text_inv_gamma = plan->text_inv_gamma;
    k->text_contrast = plan->text_contrast;
}

static bool fit_readback(vk *v, target *t, bool capture_presented) {
    if (!t->capture && !capture_presented) {
        return true;
    }
    if (!render_target_fits(v, t->w, t->h)) {
        return false;
    }
    size_t pixels = 0;
    size_t total = 0;
    if (t->w < 1 || t->h < 1 || !umber_base_mul_size((size_t)t->w, (size_t)t->h, &pixels) ||
        !umber_base_mul_size(pixels, 4u, &total)) {
        return starve(v, "the capture buffer");
    }
    VkDeviceSize read_bytes = (VkDeviceSize)total;
    if (t->readback.size >= read_bytes) {
        return true;
    }
    retire_both(v, NULL, &t->readback);
    return !v->abandoned_device && fit_buffer(v, &t->readback, read_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
}

static uint64_t mix64(uint64_t x) {
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static buf_fp fingerprint_bytes(const void *data, size_t bytes) {
    const uint8_t *p = data;
    uint64_t a = UINT64_C(0x243f6a8885a308d3) ^ (uint64_t)bytes;
    uint64_t b = UINT64_C(0x13198a2e03707344) ^ ((uint64_t)bytes * UINT64_C(0x9e3779b97f4a7c15));
    uint64_t c = UINT64_C(0xa4093822299f31d0) ^ ((uint64_t)bytes * UINT64_C(0xbf58476d1ce4e5b9));
    uint64_t d = UINT64_C(0x082efa98ec4e6c89) ^ ((uint64_t)bytes * UINT64_C(0x94d049bb133111eb));
    size_t i = 0;
    for (; i + 32 <= bytes; i += 32) {
        uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        memcpy(&w0, p + i, 8);
        memcpy(&w1, p + i + 8, 8);
        memcpy(&w2, p + i + 16, 8);
        memcpy(&w3, p + i + 24, 8);
        a = (a ^ w0) * UINT64_C(0x9e3779b97f4a7c15);
        a = (a << 27) | (a >> 37);
        b = (b ^ w1) * UINT64_C(0xbf58476d1ce4e5b9);
        b = (b << 31) | (b >> 33);
        c = (c ^ w2) * UINT64_C(0x94d049bb133111eb);
        c = (c << 29) | (c >> 35);
        d = (d ^ w3) * UINT64_C(0xa0761d6478bd642f);
        d = (d << 33) | (d >> 31);
    }
    a ^= c;
    b ^= d;
    if (i + 16 <= bytes) {
        uint64_t w0 = 0, w1 = 0;
        memcpy(&w0, p + i, 8);
        memcpy(&w1, p + i + 8, 8);
        a = (a ^ w0) * UINT64_C(0x9e3779b97f4a7c15);
        a = (a << 27) | (a >> 37);
        b = (b ^ w1) * UINT64_C(0xbf58476d1ce4e5b9);
        b = (b << 31) | (b >> 33);
        i += 16;
    }
    if (i < bytes) {
        uint8_t tail[16] = {0};
        size_t rem = bytes - i;
        memcpy(tail, p + i, rem);
        uint64_t t0 = 0, t1 = 0;
        memcpy(&t0, tail, 8);
        memcpy(&t1, tail + 8, 8);
        a = (a ^ t0) * UINT64_C(0x9e3779b97f4a7c15);
        b = (b ^ t1) * UINT64_C(0xbf58476d1ce4e5b9);
    }
    uint64_t h0 = mix64(a ^ (b >> 17) ^ (c << 13));
    uint64_t h1 = mix64(b ^ (a >> 23) ^ (d << 11) ^ UINT64_C(0xa0761d6478bd642f));
    return (buf_fp){h0, h1};
}

static bool stamp_matches(const buffer_stamp *st, VkBuffer buf, VkDeviceSize bytes, buf_fp fp) {
    return st->valid && buf != VK_NULL_HANDLE && st->buffer == buf && st->bytes == bytes && st->h0 == fp.h0 &&
           st->h1 == fp.h1;
}

static void stamp_set(buffer_stamp *st, VkBuffer buf, VkDeviceSize bytes, buf_fp fp) {
    *st = (buffer_stamp){.h0 = fp.h0, .h1 = fp.h1, .bytes = bytes, .buffer = buf, .valid = buf != VK_NULL_HANDLE};
}

static bool prepare_material_uploads(vk *v, slot *r, const umber_plan *plan, VkDeviceSize *mbytes_out) {
    if (!plan->has_materials) {
        *mbytes_out = 0;
        return true;
    }
    if (plan->plan_generation != 0 && r->materials_plan_gen == plan->plan_generation &&
        r->materials_bound != VK_NULL_HANDLE && r->studio_bound != VK_NULL_HANDLE) {
        *mbytes_out = 0;
        return true;
    }
    r->materials_plan_gen = 0;
    VkDeviceSize mbytes = (VkDeviceSize)plan->material_count * sizeof(umber_gpu_material);
    VkDeviceSize alloc_m = mbytes > 0 ? mbytes : sizeof(umber_gpu_material);
    VkDeviceSize sbytes = sizeof(umber_gpu_studio);
    if (v->max_storage_range > 0 && alloc_m > v->max_storage_range) {
        return fail_error(v, "material table (%llu bytes) exceeds device maxStorageBufferRange (%llu bytes)",
                          (unsigned long long)alloc_m, (unsigned long long)v->max_storage_range);
    }
    if (r->materials.size < alloc_m) {
        r->materials_bound = VK_NULL_HANDLE;
        r->materials_bound_range = 0;
        r->materials_stamp.valid = false;
    }
    if (r->studio.size < sbytes) {
        r->studio_bound = VK_NULL_HANDLE;
        r->studio_stamp.valid = false;
    }
    if (!fit_buffer(v, &r->materials, alloc_m, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
        !fit_buffer(v, &r->studio, sbytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) {
        return false;
    }
    buf_fp mat_fp = mbytes > 0 ? fingerprint_bytes(plan->materials, (size_t)mbytes) : (buf_fp){0, 0};
    buf_fp studio_fp = fingerprint_bytes(&plan->studio, (size_t)sbytes);
    bool mat_same = mbytes == 0 || stamp_matches(&r->materials_stamp, r->materials.buffer, mbytes, mat_fp);
    bool studio_same = stamp_matches(&r->studio_stamp, r->studio.buffer, sbytes, studio_fp);
    VkDeviceSize uploaded = 0;
    if (!mat_same) {
        memcpy(r->materials.mapped, plan->materials, mbytes);
        stamp_set(&r->materials_stamp, r->materials.buffer, mbytes, mat_fp);
        uploaded += mbytes;
        memcpy(r->studio.mapped, &plan->studio, sbytes);
        stamp_set(&r->studio_stamp, r->studio.buffer, sbytes, studio_fp);
        uploaded += sbytes;
    } else if (!studio_same) {
        memcpy(r->studio.mapped, &plan->studio, sbytes);
        stamp_set(&r->studio_stamp, r->studio.buffer, sbytes, studio_fp);
        uploaded += sbytes;
    }
    VkDeviceSize bound_range =
        v->max_storage_range > 0 && r->materials.size > v->max_storage_range ? v->max_storage_range : r->materials.size;
    if (r->materials_bound != r->materials.buffer || r->materials_bound_range != bound_range ||
        r->studio_bound != r->studio.buffer) {
        VkDescriptorBufferInfo mi = {r->materials.buffer, 0, bound_range};
        VkDescriptorBufferInfo si = {r->studio.buffer, 0, sbytes};
        VkWriteDescriptorSet writes[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = r->material_set, .dstBinding = 0, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &mi},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = r->material_set, .dstBinding = 1, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &si},
        };
        vkUpdateDescriptorSets(v->device, 2, writes, 0, NULL);
        r->materials_bound = r->materials.buffer;
        r->materials_bound_range = bound_range;
        r->studio_bound = r->studio.buffer;
    }
    r->materials_plan_gen = plan->plan_generation;
    *mbytes_out = uploaded;
    return true;
}

typedef struct atlas_upload {
    int32_t rects[UMBER_ATLAS_DIRTY_MAX][4];
    VkDeviceSize offsets[UMBER_ATLAS_DIRTY_MAX];
    uint32_t count;
    bool whole;
} atlas_upload;

static bool collect_atlas_dirty(vk *v, const umber_plan *plan, bool back, atlas_upload *out, VkDeviceSize *abytes_out,
                                VkDeviceSize *staging_out) {
    memset(out, 0, sizeof *out);
    *abytes_out = 0;
    *staging_out = 0;
    if (!back && v->atlas_whole && plan->atlas != NULL) {
        out->whole = true;
        out->count = 1;
        out->rects[0][2] = UMBER_ATLAS_SIDE;
        out->rects[0][3] = UMBER_ATLAS_SIDE;
        out->offsets[0] = 0;
        VkDeviceSize full = (VkDeviceSize)UMBER_ATLAS_SIDE * (VkDeviceSize)UMBER_ATLAS_SIDE;
        *abytes_out = full;
        *staging_out = full;
        return true;
    }
    uint32_t src_count = plan->atlas_dirty_count;
    const int32_t (*src_rects)[4] = plan->atlas_dirty_rects;
    if (src_count == 0 && (plan->atlas_dirty[2] != 0 || plan->atlas_dirty[3] != 0)) {
        src_count = 1;
        src_rects = &plan->atlas_dirty;
    }
    if (src_count > UMBER_ATLAS_DIRTY_MAX) {
        src_count = UMBER_ATLAS_DIRTY_MAX;
    }
    VkDeviceSize abytes = 0;
    VkDeviceSize staging = 0;
    for (uint32_t i = 0; i < src_count; i++) {
        int32_t x = src_rects[i][0], y = src_rects[i][1];
        int32_t w = src_rects[i][2], h = src_rects[i][3];
        if (w < 0 || h < 0) {
            return starve(v, "a device buffer");
        }
        if (w == 0 || h == 0) {
            continue;
        }
        uint64_t rbytes = 0, aligned = 0, next_staging = 0, next_abytes = 0;
        if (!umber_base_mul_u64((uint64_t)w, (uint64_t)h, &rbytes) ||
            !umber_base_add_u64((uint64_t)staging, 3u, &aligned)) {
            return starve(v, "a device buffer");
        }
        aligned &= ~UINT64_C(3);
        if (!umber_base_add_u64(aligned, rbytes, &next_staging) ||
            !umber_base_add_u64((uint64_t)abytes, rbytes, &next_abytes)) {
            return starve(v, "a device buffer");
        }
        uint32_t dst = out->count++;
        out->rects[dst][0] = x;
        out->rects[dst][1] = y;
        out->rects[dst][2] = w;
        out->rects[dst][3] = h;
        out->offsets[dst] = (VkDeviceSize)aligned;
        abytes = (VkDeviceSize)next_abytes;
        staging = (VkDeviceSize)next_staging;
    }
    *abytes_out = abytes;
    *staging_out = staging;
    return true;
}

static bool grow_host_buf(void **ptr, uint32_t *cap, uint32_t need, uint32_t min_cap, size_t elem) {
    if (need <= *cap) {
        return true;
    }
    uint32_t next = 0;
    size_t bytes = 0;
    if (!umber_base_grow_cap_u32(*cap, need, min_cap, UINT32_MAX, &next) ||
        !umber_base_mul_size((size_t)next, elem, &bytes)) {
        return false;
    }
    void *grown = realloc(*ptr, bytes);
    if (grown == NULL) {
        return false;
    }
    *ptr = grown;
    *cap = next;
    return true;
}

typedef struct rgba_cache {
    float c[4];
    uint32_t rgba;
    bool valid;
} rgba_cache;

static float u8_div_255(uint32_t b) {
    static const float INV255 = 1.0f / 255.0f;
    return (float)b * INV255;
}

static bool pack_rgba8_slow(const float c[4], rgba_cache *cache, uint32_t *out) {
    float r = c[0], g = c[1], b = c[2], a = c[3];
    if (!(r >= 0.0f && r <= 1.0f && g >= 0.0f && g <= 1.0f && b >= 0.0f && b <= 1.0f && a >= 0.0f && a <= 1.0f)) {
        return false;
    }
    int32_t rb = (int32_t)(r * 255.0f + 0.5f);
    int32_t gb = (int32_t)(g * 255.0f + 0.5f);
    int32_t bb = (int32_t)(b * 255.0f + 0.5f);
    int32_t ab = (int32_t)(a * 255.0f + 0.5f);
    if ((u8_div_255((uint32_t)rb) != r && (float)rb / 255.0f != r) ||
        (u8_div_255((uint32_t)gb) != g && (float)gb / 255.0f != g) ||
        (u8_div_255((uint32_t)bb) != b && (float)bb / 255.0f != b) ||
        (u8_div_255((uint32_t)ab) != a && (float)ab / 255.0f != a)) {
        return false;
    }
    uint32_t packed = (uint32_t)rb | ((uint32_t)gb << 8) | ((uint32_t)bb << 16) | ((uint32_t)ab << 24);
    cache->c[0] = r;
    cache->c[1] = g;
    cache->c[2] = b;
    cache->c[3] = a;
    cache->rgba = packed;
    cache->valid = true;
    *out = packed;
    return true;
}

static inline bool pack_rgba8_cached(const float c[4], rgba_cache *cache, uint32_t *out) {
    if (cache->valid && c[0] == cache->c[0] && c[1] == cache->c[1] && c[2] == cache->c[2] && c[3] == cache->c[3]) {
        *out = cache->rgba;
        return true;
    }
    return pack_rgba8_slow(c, cache, out);
}

static inline bool exact_int_in(float x, float lo, float hi) {
    return x >= lo && x <= hi && (float)(int)x == x;
}

static inline bool try_pack_compact_rect(const umber_instance *in, compact_instance *out, rgba_cache *cache,
                                         vk_run_kind *kind_out, float *area_out) {
    if ((in->meta[3] & UMBER_TURNED) != 0 || in->radii[0] != 0.0f || in->radii[1] != 0.0f || in->radii[2] != 0.0f ||
        in->radii[3] != 0.0f) {
        return false;
    }
    float bx = in->box[0], by = in->box[1], bw = in->box[2], bh = in->box[3];
    if (!exact_int_in(bx, -16384.0f, 16384.0f) || !exact_int_in(by, -16384.0f, 16384.0f) ||
        !exact_int_in(bw, 1.0f, 16384.0f) || !exact_int_in(bh, 1.0f, 16384.0f)) {
        return false;
    }
    float qx0 = in->quad[0], qy0 = in->quad[1], qx1 = in->quad[2], qy1 = in->quad[3];
    if (!(qx1 > qx0 && qy1 > qy0) || !isfinite(qx0) || !isfinite(qy0) || !isfinite(qx1) || !isfinite(qy1)) {
        return false;
    }
    float rx0 = qx0 > bx ? qx0 : bx;
    float ry0 = qy0 > by ? qy0 : by;
    float bx1 = bx + bw, by1 = by + bh;
    float rx1 = qx1 < bx1 ? qx1 : bx1;
    float ry1 = qy1 < by1 ? qy1 : by1;
    if (!(rx0 < rx1 && ry0 < ry1) || !exact_int_in(rx0, -16384.0f, 32768.0f) ||
        !exact_int_in(ry0, -16384.0f, 32768.0f) || !exact_int_in(rx1, -16384.0f, 32768.0f) ||
        !exact_int_in(ry1, -16384.0f, 32768.0f)) {
        return false;
    }
    uint32_t rgba = 0;
    if (!pack_rgba8_cached(in->c0, cache, &rgba)) {
        return false;
    }
    out->quad[0] = rx0;
    out->quad[1] = ry0;
    out->quad[2] = rx1;
    out->quad[3] = ry1;
    out->data[0] = 0u;
    out->data[1] = 0u;
    out->data[2] = rgba;
    out->data[3] = COMPACT_IS_RECT;
    *kind_out = (rgba >> 24) == 255u ? VK_RUN_COMPACT_RECT_OPAQUE : VK_RUN_COMPACT_FAST;
    *area_out = (rx1 - rx0) * (ry1 - ry0);
    return true;
}

static inline bool try_pack_compact_glyph(const umber_instance *in, compact_instance *out, rgba_cache *cache) {
    if (in->meta[1] != UMBER_ATLAS || (in->meta[3] & (UMBER_COLOUR_GLYPH | UMBER_TURNED)) != 0 ||
        !isfinite(in->p0[0])) {
        return false;
    }
    float qx0 = in->quad[0], qy0 = in->quad[1], qx1 = in->quad[2], qy1 = in->quad[3];
    float qw = qx1 - qx0, qh = qy1 - qy0;
    if (!(qw > 0.0f && qh > 0.0f) || !isfinite(qw) || !isfinite(qh)) {
        return false;
    }
    float fu0 = in->p1[0] * 2048.0f, fv0 = in->p1[1] * 2048.0f;
    float fu1 = in->p1[2] * 2048.0f, fv1 = in->p1[3] * 2048.0f;
    if (!(fu0 >= 0.0f && fu1 <= 2048.0f && fu0 < fu1 && fv0 >= 0.0f && fv1 <= 2048.0f && fv0 < fv1)) {
        return false;
    }
    int32_t u0 = (int32_t)fu0, v0 = (int32_t)fv0, u1 = (int32_t)fu1, v1 = (int32_t)fv1;
    if (((float)u0 != fu0) | ((float)v0 != fv0) | ((float)u1 != fu1) | ((float)v1 != fv1)) {
        return false;
    }
    uint32_t rgba = 0;
    if (!pack_rgba8_cached(in->c0, cache, &rgba)) {
        return false;
    }
    bool mini = in->p0[0] > 0.0f;
    uint32_t flags = mini ? COMPACT_GLYPH_MINI : 0u;
    float bx = in->box[0], by = in->box[1], bw = in->box[2], bh = in->box[3];
    bool unclipped = (qx0 == bx && qy0 == by && qw == bw && qh == bh) || bw <= 0.0f;
    if (unclipped) {
        if (!mini && qw == (float)(u1 - u0) && qh == (float)(v1 - v0) && qx0 >= -16384.0f && qx0 <= 16384.0f &&
            qy0 >= -16384.0f && qy0 <= 16384.0f && (float)(int)qx0 == qx0 && (float)(int)qy0 == qy0) {
            flags = COMPACT_GLYPH_EXACT;
        }
    } else {
        if (mini || bw != (float)(u1 - u0) || bh != (float)(v1 - v0) || !exact_int_in(bx, -16384.0f, 16384.0f) ||
            !exact_int_in(by, -16384.0f, 16384.0f) || !exact_int_in(qx0, -16384.0f, 32768.0f) ||
            !exact_int_in(qy0, -16384.0f, 32768.0f) || !exact_int_in(qx1, -16384.0f, 32768.0f) ||
            !exact_int_in(qy1, -16384.0f, 32768.0f)) {
            return false;
        }
        float dx0 = qx0 - bx, dy0 = qy0 - by;
        float dx1 = (bx + bw) - qx1, dy1 = (by + bh) - qy1;
        if (dx0 < 0.0f || dy0 < 0.0f || dx1 < 0.0f || dy1 < 0.0f) {
            return false;
        }
        int32_t nu0 = u0 + (int32_t)dx0, nv0 = v0 + (int32_t)dy0;
        int32_t nu1 = u1 - (int32_t)dx1, nv1 = v1 - (int32_t)dy1;
        if (nu0 >= nu1 || nv0 >= nv1) {
            return false;
        }
        u0 = nu0;
        v0 = nv0;
        u1 = nu1;
        v1 = nv1;
        flags = COMPACT_GLYPH_EXACT;
    }
    out->quad[0] = qx0;
    out->quad[1] = qy0;
    out->quad[2] = qx1;
    out->quad[3] = qy1;
    out->data[0] = (uint32_t)u0 | ((uint32_t)v0 << 16);
    out->data[1] = (uint32_t)u1 | ((uint32_t)v1 << 16);
    out->data[2] = rgba;
    out->data[3] = flags;
    return true;
}

static bool scan_op_raw_runs(vk *v, const umber_plan *plan, const umber_op *o, bool allow_rect, bool allow_glyph,
                             uint32_t *raw_count_out) {
    uint32_t need_compact = 0;
    if (!umber_base_add_u32(v->compact_count, o->count, &need_compact) ||
        !grow_host_buf((void **)&v->compact_scratch, &v->compact_capacity, need_compact, 1024u,
                       sizeof *v->compact_scratch)) {
        return false;
    }
    uint32_t raw_count = 0;
    uint32_t tmp_pos = v->compact_count;
    rgba_cache cache = {0};
    compact_instance *cdst = v->compact_scratch;
    const umber_instance *insts = plan->instances;
    uint32_t end = o->first + o->count;
    bool has_cur = false;
    vk_raw_run cur = {0};
    for (uint32_t i = o->first; i < end; i++) {
        const umber_instance *in = &insts[i];
        uint32_t ik = in->meta[0];
        vk_run_kind kind = VK_RUN_FULL;
        float area = 0.0f;
        uint32_t tmp_at = tmp_pos;
        if (ik == UMBER_I_GLYPH) {
            if (allow_glyph && try_pack_compact_glyph(in, &cdst[tmp_pos], &cache)) {
                kind = VK_RUN_COMPACT_GLYPH;
                tmp_pos++;
            }
        } else if (ik == UMBER_I_FILL) {
            if (allow_rect && try_pack_compact_rect(in, &cdst[tmp_pos], &cache, &kind, &area)) {
                tmp_pos++;
            }
        }
        if (has_cur && cur.kind == kind) {
            cur.count++;
            cur.area += area;
            continue;
        }
        if (has_cur) {
            if (raw_count == v->raw_run_capacity &&
                !grow_host_buf((void **)&v->raw_runs, &v->raw_run_capacity, raw_count + 1u, 64u, sizeof *v->raw_runs)) {
                return false;
            }
            v->raw_runs[raw_count++] = cur;
        }
        cur = (vk_raw_run){
            .src_first = i,
            .tmp_first = tmp_at,
            .count = 1u,
            .kind = kind,
            .area = area,
            .promoted = false,
        };
        has_cur = true;
    }
    if (has_cur) {
        if (raw_count == v->raw_run_capacity &&
            !grow_host_buf((void **)&v->raw_runs, &v->raw_run_capacity, raw_count + 1u, 64u, sizeof *v->raw_runs)) {
            return false;
        }
        v->raw_runs[raw_count++] = cur;
    }
    *raw_count_out = raw_count;
    return true;
}

static void promote_compact_span(vk_raw_run *raw, uint32_t s, uint32_t e) {
    if (e - s == 1u) {
        raw[s].promoted = true;
        return;
    }
    for (uint32_t k = s; k < e; k++) {
        if (raw[k].kind == VK_RUN_COMPACT_RECT_OPAQUE &&
            (raw[k].count >= COMPACT_OPAQUE_SPLIT_MIN || raw[k].area >= COMPACT_OPAQUE_AREA_MIN)) {
            raw[k].promoted = true;
        }
    }
    uint32_t k = s;
    while (k < e) {
        if (raw[k].promoted) {
            k++;
            continue;
        }
        uint32_t a = k;
        while (k < e && !raw[k].promoted) {
            k++;
        }
        if (k - a == 1u) {
            raw[a].promoted = true;
        } else {
            for (uint32_t j = a; j < k; j++) {
                raw[j].kind = VK_RUN_COMPACT_FAST;
                raw[j].promoted = true;
            }
        }
    }
}

static void promote_raw_runs(vk_raw_run *raw, uint32_t raw_count) {
    uint32_t k = 0;
    while (k < raw_count) {
        if (raw[k].kind == VK_RUN_FULL) {
            k++;
            continue;
        }
        uint32_t s = k;
        uint32_t span_insts = 0;
        float span_area = 0.0f;
        while (k < raw_count && raw[k].kind != VK_RUN_FULL) {
            span_insts += raw[k].count;
            span_area += raw[k].area;
            k++;
        }
        if ((s == 0u && k == raw_count) || span_insts >= COMPACT_RUN_MIN || span_area >= COMPACT_AREA_MIN) {
            promote_compact_span(raw, s, k);
        }
    }
}

static bool push_draw_run(vk *v, uint32_t op_index, uint32_t src_first, uint32_t dst_first, uint32_t count,
                          vk_run_kind kind) {
    if (v->run_count > 0) {
        vk_draw_run *prev = &v->runs[v->run_count - 1u];
        if (prev->op_index == op_index && prev->kind == kind && prev->src_first + prev->count == src_first &&
            prev->dst_first + prev->count == dst_first) {
            prev->count += count;
            return true;
        }
    }
    if (!grow_host_buf((void **)&v->runs, &v->run_capacity, v->run_count + 1u, 64u, sizeof *v->runs)) {
        return false;
    }
    v->runs[v->run_count++] = (vk_draw_run){
        .op_index = op_index,
        .src_first = src_first,
        .dst_first = dst_first,
        .count = count,
        .kind = kind,
    };
    return true;
}

static bool emit_op_runs(vk *v, uint32_t op_index, uint32_t raw_count) {
    for (uint32_t k = 0; k < raw_count; k++) {
        const vk_raw_run *rn = &v->raw_runs[k];
        vk_run_kind kind = rn->promoted ? rn->kind : VK_RUN_FULL;
        uint32_t dst_first;
        if (kind == VK_RUN_FULL) {
            dst_first = v->full_count;
            v->full_contiguous &= dst_first == rn->src_first;
            v->full_count += rn->count;
        } else {
            dst_first = v->compact_count;
            if (rn->tmp_first != dst_first) {
                memmove(v->compact_scratch + dst_first, v->compact_scratch + rn->tmp_first,
                        (size_t)rn->count * sizeof *v->compact_scratch);
            }
            v->compact_count += rn->count;
        }
        if (!push_draw_run(v, op_index, rn->src_first, dst_first, rn->count, kind)) {
            return false;
        }
    }
    return true;
}

static void plan_frame_runs(vk *v, const umber_plan *plan) {
    if (plan->plan_generation != 0 && v->cached_plan_valid && v->cached_plan_gen == plan->plan_generation &&
        v->cached_plan_bindless == v->bindless) {
        return;
    }
    v->cached_plan_valid = false;
    v->compact_active = false;
    v->full_contiguous = true;
    v->run_count = 0;
    v->compact_count = 0;
    v->full_count = 0;
    if (plan->instance_count == 0 || plan->op_count == 0) {
        v->cached_plan_valid = plan->plan_generation != 0;
        v->cached_plan_gen = plan->plan_generation;
        v->cached_plan_bindless = v->bindless;
        return;
    }
    for (uint32_t i = 0; i < plan->op_count; i++) {
        const umber_op *o = &plan->ops[i];
        if (o->kind != UMBER_OP_DRAW || o->count == 0) {
            continue;
        }
        bool allow_rect = o->pipe == UMBER_PIPE_FLAT;
        bool allow_glyph = v->bindless ? (o->pipe == UMBER_PIPE_FLAT || o->pipe == UMBER_PIPE_TEXTURED)
                                       : (o->pipe == UMBER_PIPE_TEXTURED);
        if (!allow_rect && !allow_glyph) {
            uint32_t dst = v->full_count;
            v->full_contiguous &= dst == o->first;
            v->full_count += o->count;
            if (!push_draw_run(v, i, o->first, dst, o->count, VK_RUN_FULL)) {
                return;
            }
            continue;
        }
        uint32_t raw_count = 0;
        if (!scan_op_raw_runs(v, plan, o, allow_rect, allow_glyph, &raw_count)) {
            return;
        }
        promote_raw_runs(v->raw_runs, raw_count);
        if (!emit_op_runs(v, i, raw_count)) {
            return;
        }
    }
    if (v->compact_count == 0) {
        v->cached_plan_valid = plan->plan_generation != 0;
        v->cached_plan_gen = plan->plan_generation;
        v->cached_plan_bindless = v->bindless;
        return;
    }
    if (v->full_count > 0 && !v->full_contiguous) {
        if (!grow_host_buf((void **)&v->full_scratch, &v->full_capacity, v->full_count, 256u,
                           sizeof *v->full_scratch)) {
            return;
        }
        for (uint32_t k = 0; k < v->run_count; k++) {
            const vk_draw_run *rn = &v->runs[k];
            if (rn->kind == VK_RUN_FULL) {
                memcpy(v->full_scratch + rn->dst_first, plan->instances + rn->src_first,
                       (size_t)rn->count * sizeof *v->full_scratch);
            }
        }
    }
    v->compact_active = true;
    v->cached_plan_valid = plan->plan_generation != 0;
    v->cached_plan_gen = plan->plan_generation;
    v->cached_plan_bindless = v->bindless;
}

static bool upload_slot_instances(vk *v, slot *r, const umber_plan *plan, VkDeviceSize *uploaded_out) {
    if (plan->plan_generation != 0 && r->instances_plan_gen == plan->plan_generation &&
        r->instances_bound != VK_NULL_HANDLE && r->compact_bound != VK_NULL_HANDLE) {
        *uploaded_out = 0;
        return true;
    }
    r->instances_plan_gen = 0;
    uint32_t full_n = v->compact_active ? v->full_count : plan->instance_count;
    uint32_t compact_n = v->compact_active ? v->compact_count : 0u;
    VkDeviceSize full_bytes = (VkDeviceSize)full_n * sizeof(umber_instance);
    VkDeviceSize compact_bytes = (VkDeviceSize)compact_n * sizeof(compact_instance);
    VkDeviceSize uploaded = 0;
    if (full_bytes > 0 || compact_bytes == 0) {
        if (r->instances.size < full_bytes + 1) {
            r->instances_bound = VK_NULL_HANDLE;
            r->instances_stamp.valid = false;
        }
        if (!fit_buffer(v, &r->instances, full_bytes + 1, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) {
            return false;
        }
        if (full_bytes != 0) {
            const umber_instance *src = (!v->compact_active || v->full_contiguous) ? plan->instances : v->full_scratch;
            buf_fp fp = fingerprint_bytes(src, (size_t)full_bytes);
            if (!stamp_matches(&r->instances_stamp, r->instances.buffer, full_bytes, fp)) {
                memcpy(r->instances.mapped, src, full_bytes);
                stamp_set(&r->instances_stamp, r->instances.buffer, full_bytes, fp);
                uploaded += full_bytes;
            }
        }
    }
    if (compact_bytes > 0) {
        if (r->compact.size < compact_bytes) {
            r->compact_bound = VK_NULL_HANDLE;
            r->compact_stamp.valid = false;
        }
        if (!fit_buffer(v, &r->compact, compact_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) {
            return false;
        }
        buf_fp cfp = fingerprint_bytes(v->compact_scratch, (size_t)compact_bytes);
        if (!stamp_matches(&r->compact_stamp, r->compact.buffer, compact_bytes, cfp)) {
            memcpy(r->compact.mapped, v->compact_scratch, compact_bytes);
            stamp_set(&r->compact_stamp, r->compact.buffer, compact_bytes, cfp);
            uploaded += compact_bytes;
        }
    }
    VkBuffer want_full = r->instances.buffer != VK_NULL_HANDLE ? r->instances.buffer : r->compact.buffer;
    VkBuffer want_compact = r->compact.buffer != VK_NULL_HANDLE ? r->compact.buffer : r->instances.buffer;
    VkDescriptorBufferInfo bi[2];
    VkWriteDescriptorSet bw[2];
    uint32_t nw = 0;
    if (r->instances_bound != want_full) {
        bi[nw] = (VkDescriptorBufferInfo){want_full, 0, VK_WHOLE_SIZE};
        bw[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                        .dstSet = r->set,
                                        .dstBinding = 0,
                                        .descriptorCount = 1,
                                        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                        .pBufferInfo = &bi[nw]};
        nw++;
        r->instances_bound = want_full;
    }
    if (r->compact_bound != want_compact) {
        bi[nw] = (VkDescriptorBufferInfo){want_compact, 0, VK_WHOLE_SIZE};
        bw[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                        .dstSet = r->set,
                                        .dstBinding = 2,
                                        .descriptorCount = 1,
                                        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                        .pBufferInfo = &bi[nw]};
        nw++;
        r->compact_bound = want_compact;
    }
    if (nw > 0) {
        vkUpdateDescriptorSets(v->device, nw, bw, 0, NULL);
    }
    r->instances_plan_gen = plan->plan_generation;
    *uploaded_out = uploaded;
    return true;
}

static bool prepare_frame_uploads(vk *v, slot *r, int s, const umber_plan *plan, bool back, atlas_upload *atlas_up,
                                  VkDeviceSize *ibytes_out, VkDeviceSize *abytes_out, VkDeviceSize *mbytes_out) {
    VkDeviceSize inst_uploaded = 0;
    if (!upload_slot_instances(v, r, plan, &inst_uploaded)) {
        return false;
    }
    if (!prepare_material_uploads(v, r, plan, mbytes_out)) {
        return false;
    }
    VkDeviceSize abytes = 0;
    VkDeviceSize staging_bytes = 0;
    if (!collect_atlas_dirty(v, plan, back, atlas_up, &abytes, &staging_bytes)) {
        return false;
    }
    if (abytes > 0) {
        v->atlas_version++;
    }
    if (staging_bytes > 0) {
        if (!fit_buffer(v, &r->staging, staging_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
            return false;
        }
        if (plan->atlas != NULL) {
            for (uint32_t k = 0; k < atlas_up->count; k++) {
                const int32_t *d = atlas_up->rects[k];
                uint8_t *dst = (uint8_t *)r->staging.mapped + atlas_up->offsets[k];
                for (int y = 0; y < d[3]; y++) {
                    memcpy(dst + (size_t)y * (size_t)d[2],
                           plan->atlas + (size_t)(d[1] + y) * UMBER_ATLAS_SIDE + (size_t)d[0], (size_t)d[2]);
                }
            }
        }
    }
    if (!fit_plan_lenses(v, s, plan)) {
        return false;
    }
    *ibytes_out = inst_uploaded;
    *abytes_out = abytes;
    return true;
}

static uint32_t query_budget(const umber_plan *plan, bool passes, bool tail_pass) {
    if (!passes) {
        return 2;
    }
    uint32_t n = 3 + (tail_pass ? 1u : 0u);
    for (uint32_t i = 0; i < plan->op_count; i++) {
        if (plan->ops[i].kind == UMBER_OP_COMPOSE) {
            n += 1u;
            continue;
        }
        if (plan->ops[i].kind != UMBER_OP_TAKE) {
            continue;
        }
        n += (!plan->ops[i].take.copy_only || plan->ops[i].take.has_rim) ? 3u : 1u;
        if (i >= plan->main_op && (i + 1 == plan->op_count || plan->ops[i + 1].kind != UMBER_OP_TAKE)) {
            n += 1;
        }
    }
    return n < QUERIES ? n : QUERIES;
}

static void record_frame_uploads(vk *v, lane *l, slot *r, bool back, bool passes, uint32_t queries, pending *carried,
                                 uint32_t carried_count, const atlas_upload *atlas_up, VkDeviceSize abytes) {
    r->query_limit = queries;
    if (v->reset_queries) {
        v->reset_queries(v->device, r->queries, 0, queries);
    } else {
        vkCmdResetQueryPool(r->cmd, r->queries, 0, queries);
    }
    r->query_count = 0;
    r->pass_count = 0;
    stamp(v, r, passes ? "upload" : NULL, 0);
    for (uint32_t i = 0; i < carried_count; i++) {
        image *im = &v->textures[carried[i].slot];
        carried[i].prev_layout = im->layout;
        bool first = im->layout == VK_IMAGE_LAYOUT_UNDEFINED;
        move(v, r->cmd, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             first ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
             first ? 0 : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
             VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy c = {
            .bufferOffset = carried[i].offset,
            .bufferRowLength = (uint32_t)carried[i].w,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {carried[i].x, carried[i].y, 0},
            .imageExtent = {(uint32_t)carried[i].w, (uint32_t)carried[i].h, 1},
        };
        vkCmdCopyBufferToImage(r->cmd, v->pages[carried[i].page].buf.buffer, im->image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        move(v, r->cmd, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
             VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
             VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    r->done = carried;
    r->done_count = carried_count;
    for (uint32_t i = 0; i < carried_count; i++) {
        v->taken_back[carried[i].slot] = back ? l->submitted + 1 : 0;
    }
    if (back && carried_count > 0) {
        v->taken_back_latest = l->submitted + 1;
    }
    image *atlas = &v->textures[UMBER_ATLAS];
    if (abytes > 0) {
        bool first = atlas->layout == VK_IMAGE_LAYOUT_UNDEFINED;
        if (first) {
            move(v, r->cmd, atlas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                 VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkClearColorValue zero = {{0, 0, 0, 0}};
            VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(r->cmd, atlas->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
        }
        move(v, r->cmd, atlas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             first ? VK_PIPELINE_STAGE_2_CLEAR_BIT
                   : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
             first ? VK_ACCESS_2_TRANSFER_WRITE_BIT
                   : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
             VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy copies[UMBER_ATLAS_DIRTY_MAX];
        for (uint32_t k = 0; k < atlas_up->count; k++) {
            const int32_t *d = atlas_up->rects[k];
            copies[k] = (VkBufferImageCopy){
                .bufferOffset = atlas_up->offsets[k],
                .bufferRowLength = (uint32_t)d[2],
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .imageOffset = {d[0], d[1], 0},
                .imageExtent = {(uint32_t)d[2], (uint32_t)d[3], 1},
            };
        }
        vkCmdCopyBufferToImage(r->cmd, r->staging.buffer, atlas->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               atlas_up->count, copies);
        VkPipelineStageFlags2 written = VK_PIPELINE_STAGE_2_COPY_BIT | (first ? VK_PIPELINE_STAGE_2_CLEAR_BIT : 0);
        move(v, r->cmd, atlas, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, written, VK_ACCESS_2_TRANSFER_WRITE_BIT,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
}

typedef struct shape_constants {
    float viewport[2];
    uint32_t first;
    uint32_t lens_base;
    float text_inv_gamma;
    float text_contrast;
    uint32_t pad[2];
    uint32_t pages[TEXTURE_PAGE];
} shape_constants;
_Static_assert(offsetof(shape_constants, pad) == SHAPE_PUSH_BASE && offsetof(shape_constants, pages) == 32 &&
                   sizeof(shape_constants) == SHAPE_PUSH_PAGED,
               "shape push constant layout");

typedef struct draw_state {
    VkPipeline bound;
    VkPipelineLayout mat_bound_layout;
    bool set0_bound;
    bool page_bound;
    uint32_t page_used;
    shape_constants constants;
} draw_state;

static bool page_covers(const draw_state *st, const umber_instance *instances, uint32_t first, uint32_t end) {
    if (!st->page_bound) {
        return false;
    }
    for (uint32_t i = first; i < end; i++) {
        const uint32_t *meta = instances[i].meta;
        if (meta[0] == UMBER_I_GLYPH) {
            if (st->page_used == 0 || st->constants.pages[0] != UMBER_ATLAS) {
                return false;
            }
            continue;
        }
        if (meta[0] != UMBER_I_IMAGE) {
            continue;
        }
        uint32_t k = 0;
        while (k < st->page_used && st->constants.pages[k] != meta[1]) {
            k++;
        }
        if (k == st->page_used) {
            return false;
        }
    }
    return true;
}

static bool add_page_slot(shape_constants *c, uint32_t *used, uint32_t texture) {
    for (uint32_t k = 0; k < *used; k++) {
        if (c->pages[k] == texture) {
            return true;
        }
    }
    if (*used == TEXTURE_PAGE) {
        return false;
    }
    c->pages[(*used)++] = texture;
    return true;
}

static uint32_t stretch_texture_page(draw_state *st, const umber_plan *plan, const umber_op *o, uint32_t src_from,
                                     uint32_t src_end) {
    shape_constants *c = &st->constants;
    memset(c->pages, 0xff, sizeof c->pages);
    uint32_t used = 0;
    uint32_t i = src_from;
    for (; i < src_end; i++) {
        const uint32_t *meta = plan->instances[i].meta;
        if ((meta[0] == UMBER_I_IMAGE || meta[0] == UMBER_I_GLYPH) && !add_page_slot(c, &used, meta[1])) {
            break;
        }
    }
    bool full = i < src_end || used == TEXTURE_PAGE;
    uint32_t op_end = o->first + o->count;
    for (uint32_t j = src_end; !full && j < op_end; j++) {
        const uint32_t *meta = plan->instances[j].meta;
        if ((meta[0] == UMBER_I_IMAGE || meta[0] == UMBER_I_GLYPH) && !add_page_slot(c, &used, meta[1])) {
            full = true;
            break;
        }
    }
    for (const umber_op *p = o + 1; !full && p < plan->ops + plan->op_count && p->kind == UMBER_OP_DRAW; p++) {
        if (p->pipe == UMBER_PIPE_LENS || p->pipe == UMBER_PIPE_MATERIAL_GLASS ||
            p->pipe == UMBER_PIPE_MATERIAL_OPAQUE || p->pipe == UMBER_PIPE_MATERIAL_GLOW) {
            break;
        }
        if (p->pipe != UMBER_PIPE_TEXTURED) {
            continue;
        }
        uint32_t pe = p->first + p->count;
        for (uint32_t j = p->first; j < pe; j++) {
            const uint32_t *meta = plan->instances[j].meta;
            if ((meta[0] == UMBER_I_IMAGE || meta[0] == UMBER_I_GLYPH) && !add_page_slot(c, &used, meta[1])) {
                full = true;
                break;
            }
        }
    }
    for (uint32_t k = 1; k < used; k++) {
        if (c->pages[k] == UMBER_ATLAS) {
            c->pages[k] = c->pages[0];
            c->pages[0] = UMBER_ATLAS;
            break;
        }
    }
    st->page_used = used;
    return i;
}

static uint32_t lens_run_end(const umber_instance *instances, uint32_t first, uint32_t end) {
    uint32_t lens_slot = instances[first].meta[1];
    uint32_t i = first + 1;
    while (i < end && instances[i].meta[1] == lens_slot) {
        i++;
    }
    return i;
}

static void pool_count_textured_run(draw_state *st, const umber_plan *plan, const umber_op *op, uint32_t src_first,
                                    uint32_t count, vk_run_kind kind, uint32_t *pages) {
    uint32_t end = src_first + count;
    if (kind == VK_RUN_COMPACT_GLYPH) {
        if (!st->page_bound || st->page_used == 0 || st->constants.pages[0] != UMBER_ATLAS) {
            stretch_texture_page(st, plan, op, src_first, end);
            (*pages)++;
            st->page_bound = true;
        }
        return;
    }
    if (!page_covers(st, plan->instances, src_first, end)) {
        uint32_t at = src_first;
        while (at < end) {
            at = stretch_texture_page(st, plan, op, at, end);
            (*pages)++;
            st->page_bound = true;
        }
    }
}

static bool prepare_draw_pool(vk *v, slot *r, int s, const umber_plan *plan) {
    uint32_t pages = 0, lens_images = 0, lenses = 0, run_idx = 0;
    draw_state st = {.constants = {.lens_base = lens_base(s)}};
    for (uint32_t i = 0; i < plan->op_count; i++) {
        const umber_op *op = &plan->ops[i];
        if (op->kind == UMBER_OP_TAKE) {
            if (!v->push_descriptor) {
                lenses += take_pass_steps(&op->take);
            }
            st.page_bound = false;
            st.page_used = 0;
        } else if (op->kind == UMBER_OP_COMPOSE) {
            st.page_bound = false;
            st.page_used = 0;
        } else if (!v->bindless && op->pipe == UMBER_PIPE_TEXTURED) {
            if (v->compact_active) {
                while (run_idx < v->run_count && v->runs[run_idx].op_index == i) {
                    const vk_draw_run *rn = &v->runs[run_idx++];
                    pool_count_textured_run(&st, plan, op, rn->src_first, rn->count, rn->kind, &pages);
                }
            } else {
                pool_count_textured_run(&st, plan, op, op->first, op->count, VK_RUN_FULL, &pages);
            }
        } else {
            if (v->compact_active) {
                while (run_idx < v->run_count && v->runs[run_idx].op_index == i) {
                    run_idx++;
                }
            }
            if (!v->bindless && (op->pipe == UMBER_PIPE_LENS || op->pipe == UMBER_PIPE_MATERIAL_GLASS)) {
                st.page_bound = false;
                st.page_used = 0;
                uint32_t end = op->first + op->count;
                for (uint32_t at = op->first; at < end; lens_images++) {
                    at = lens_run_end(plan->instances, at, end);
                }
            } else if (!v->bindless &&
                       (op->pipe == UMBER_PIPE_MATERIAL_OPAQUE || op->pipe == UMBER_PIPE_MATERIAL_GLOW)) {
                st.page_bound = false;
                st.page_used = 0;
            }
        }
    }
    if (!pages && !lens_images && !lenses) {
        return true;
    }
    if (pages <= r->page_capacity && lens_images <= r->lens_image_capacity && lenses <= r->lens_capacity) {
        return check(v, vkResetDescriptorPool(v->device, r->draw_pool, 0), "reset frame descriptor pool");
    }
    pages = pages > r->page_capacity ? pages : r->page_capacity;
    lens_images = lens_images > r->lens_image_capacity ? lens_images : r->lens_image_capacity;
    lenses = lenses > r->lens_capacity ? lenses : r->lens_capacity;
    uint32_t page_imgs = 0;
    uint32_t lens_imgs = 0;
    uint32_t sampled_count = 0;
    uint32_t base_sets = 0;
    uint32_t max_sets = 0;
    if (!umber_base_mul_u32(pages, TEXTURE_PAGE, &page_imgs) || !umber_base_mul_u32(lens_images, 2u, &lens_imgs) ||
        !umber_base_add_u32(page_imgs, lens_imgs, &sampled_count) ||
        !umber_base_add_u32(pages, lens_images, &base_sets) || !umber_base_add_u32(base_sets, lenses, &max_sets)) {
        return fail_error(v, "too many frame descriptors");
    }
    VkDescriptorPoolSize sizes[2];
    uint32_t n = 0;
    if (pages || lens_images) {
        sizes[n++] = (VkDescriptorPoolSize){VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sampled_count};
    }
    if (lenses) {
        sizes[n++] = (VkDescriptorPoolSize){VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, lenses};
    }
    VkDescriptorPoolCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = max_sets,
                                       .poolSizeCount = n, .pPoolSizes = sizes};
    VkDescriptorPool pool;
    if (!check(v, vkCreateDescriptorPool(v->device, &info, NULL, &pool), "frame descriptor pool")) {
        return false;
    }
    vkDestroyDescriptorPool(v->device, r->draw_pool, NULL);
    r->draw_pool = pool;
    r->page_capacity = pages;
    r->lens_image_capacity = lens_images;
    r->lens_capacity = lenses;
    return true;
}

static bool bind_page(vk *v, slot *r, const shape_constants *c) {
    VkDescriptorSet set = draw_set(v, r, v->page_layout);
    if (!set) {
        return false;
    }
    VkDescriptorImageInfo images[TEXTURE_PAGE];
    for (uint32_t i = 0; i < TEXTURE_PAGE; i++) {
        uint32_t index = c->pages[i];
        const image *im = &v->dummy;
        if (index <= UMBER_IMAGES && v->textures[index].view) {
            im = &v->textures[index];
        } else if (index >= c->lens_base && index - c->lens_base < UMBER_MAX_LENSES &&
                   r->low[index - c->lens_base].view) {
            im = &r->low[index - c->lens_base];
        } else if (index >= c->lens_base + UMBER_MAX_LENSES &&
                   index - c->lens_base - UMBER_MAX_LENSES < UMBER_MAX_LENSES &&
                   r->rim_low[index - c->lens_base - UMBER_MAX_LENSES].view) {
            im = &r->rim_low[index - c->lens_base - UMBER_MAX_LENSES];
        }
        images[i] =
            (VkDescriptorImageInfo){.imageView = im->view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    /* Consecutive sampled-image bindings have identical stage flags and descriptor types. */
    VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                  .descriptorCount = TEXTURE_PAGE, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                  .pImageInfo = images};
    vkUpdateDescriptorSets(v->device, 1, &write, 0, NULL);
    vkCmdBindDescriptorSets(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->shapes_layout, 1, 1, &set, 0, NULL);
    return true;
}

static bool bind_lens_image(vk *v, slot *r, VkPipelineLayout layout, uint32_t lens_slot) {
    VkDescriptorSet set = draw_set(v, r, v->lens_image_layout);
    if (!set) {
        return false;
    }
    const image *im = (lens_slot < UMBER_MAX_LENSES && r->low[lens_slot].view) ? &r->low[lens_slot] : &v->dummy;
    const image *rim =
        (lens_slot < UMBER_MAX_LENSES && r->rim_low[lens_slot].view) ? &r->rim_low[lens_slot] : &v->dummy;
    VkDescriptorImageInfo infos[2] = {
        {.imageView = im->view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {.imageView = rim->view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 2,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = infos};
    vkUpdateDescriptorSets(v->device, 1, &write, 0, NULL);
    vkCmdBindDescriptorSets(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &set, 0, NULL);
    return true;
}

static bool stretch_bounds(const umber_plan *plan, const umber_op *from, int w, int h, VkRect2D *area) {
    int min_x = w, min_y = h, max_x = 0, max_y = 0;
    for (const umber_op *p = from; p < plan->ops + plan->op_count && p->kind == UMBER_OP_DRAW; p++) {
        uint32_t end = p->first + p->count;
        for (uint32_t i = p->first; i < end; i++) {
            const float *q = plan->instances[i].quad;
            if (!isfinite(q[0]) || !isfinite(q[1]) || !isfinite(q[2]) || !isfinite(q[3])) {
                continue;
            }
            int x0 = (int)fmaxf(0.0f, fminf((float)w, floorf(q[0])));
            int y0 = (int)fmaxf(0.0f, fminf((float)h, floorf(q[1])));
            int x1 = (int)fmaxf(0.0f, fminf((float)w, ceilf(q[2])));
            int y1 = (int)fmaxf(0.0f, fminf((float)h, ceilf(q[3])));
            if (x1 <= x0 || y1 <= y0) {
                continue;
            }
            if (x0 < min_x) {
                min_x = x0;
            }
            if (y0 < min_y) {
                min_y = y0;
            }
            if (x1 > max_x) {
                max_x = x1;
            }
            if (y1 > max_y) {
                max_y = y1;
            }
        }
    }
    if (max_x <= min_x || max_y <= min_y) {
        return false;
    }
    min_x &= ~31;
    min_y &= ~31;
    max_x = (max_x + 31) & ~31;
    max_y = (max_y + 31) & ~31;
    if (max_x > w) {
        max_x = w;
    }
    if (max_y > h) {
        max_y = h;
    }
    *area = (VkRect2D){{min_x, min_y}, {(uint32_t)(max_x - min_x), (uint32_t)(max_y - min_y)}};
    return true;
}

static void record_glass_run(vk *v, slot *r, VkPipelineLayout layout, uint32_t push_base, uint32_t first,
                             uint32_t count, draw_state *st, umber_record *rec) {
    if (v->dual_src_blend) {
        st->constants.first = first;
        vkCmdPushConstants(r->cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_base,
                           &st->constants);
        vkCmdDraw(r->cmd, 6, count, 0, 0);
        rec->draws++;
        return;
    }
    for (uint32_t k = 0; k < count; k++) {
        st->constants.first = first + k;
        vkCmdPushConstants(r->cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_base,
                           &st->constants);
        if (st->bound != v->material_glass_punch) {
            vkCmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->material_glass_punch);
            rec->pipeline_binds++;
            st->bound = v->material_glass_punch;
        }
        vkCmdDraw(r->cmd, 6, 1, 0, 0);
        vkCmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->pipes[UMBER_PIPE_MATERIAL_GLASS]);
        rec->pipeline_binds++;
        st->bound = v->pipes[UMBER_PIPE_MATERIAL_GLASS];
        vkCmdDraw(r->cmd, 6, 1, 0, 0);
        rec->draws += 2;
    }
}

static VkPipeline pipeline_for_run(const vk *v, umber_pipeline pipe, vk_run_kind kind) {
    if (kind == VK_RUN_COMPACT_RECT_OPAQUE) {
        return v->compact_rect_opaque;
    }
    if (kind == VK_RUN_COMPACT_FAST) {
        return v->compact_fast;
    }
    if (kind == VK_RUN_COMPACT_GLYPH) {
        return v->compact_glyph;
    }
    return (pipe == UMBER_PIPE_MATERIAL_GLASS && !v->dual_src_blend) ? v->material_glass_punch : v->pipes[pipe];
}

static bool record_compact_glyph_run(vk *v, slot *r, const umber_plan *plan, const umber_op *o, VkPipelineLayout layout,
                                     uint32_t push_base, uint32_t src_first, uint32_t dst_first, uint32_t count,
                                     draw_state *st, umber_record *rec) {
    if (!v->bindless && (!st->page_bound || st->page_used == 0 || st->constants.pages[0] != UMBER_ATLAS)) {
        stretch_texture_page(st, plan, o, src_first, src_first + count);
        if (!bind_page(v, r, &st->constants)) {
            return false;
        }
        st->mat_bound_layout = VK_NULL_HANDLE;
        st->constants.first = dst_first;
        vkCmdPushConstants(r->cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof st->constants, &st->constants);
        rec->descriptor_binds++;
        st->page_bound = true;
    } else {
        st->constants.first = dst_first;
        vkCmdPushConstants(r->cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_base,
                           &st->constants);
    }
    vkCmdDraw(r->cmd, 6, count, 0, 0);
    rec->draws++;
    return true;
}

static bool record_paged_textured_run(vk *v, slot *r, const umber_plan *plan, const umber_op *o,
                                      VkPipelineLayout layout, uint32_t push_base, uint32_t src_first,
                                      uint32_t dst_first, uint32_t count, draw_state *st, umber_record *rec) {
    uint32_t end = src_first + count;
    if (page_covers(st, plan->instances, src_first, end)) {
        st->constants.first = dst_first;
        vkCmdPushConstants(r->cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_base,
                           &st->constants);
        vkCmdDraw(r->cmd, 6, count, 0, 0);
        rec->draws++;
        return true;
    }
    uint32_t at = src_first;
    while (at < end) {
        uint32_t next = stretch_texture_page(st, plan, o, at, end);
        if (!bind_page(v, r, &st->constants)) {
            return false;
        }
        st->mat_bound_layout = VK_NULL_HANDLE;
        st->constants.first = dst_first + (at - src_first);
        vkCmdPushConstants(r->cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof st->constants, &st->constants);
        vkCmdDraw(r->cmd, 6, next - at, 0, 0);
        rec->descriptor_binds++;
        rec->draws++;
        st->page_bound = true;
        at = next;
    }
    return true;
}

static bool record_draw_run(vk *v, slot *r, const umber_plan *plan, const umber_op *o, uint32_t src_first,
                            uint32_t dst_first, uint32_t count, vk_run_kind kind, draw_state *st, umber_record *rec) {
    VkPipeline wanted = pipeline_for_run(v, o->pipe, kind);
    VkPipelineLayout layout = kind != VK_RUN_FULL ? v->shapes_layout : pipe_layout_for(v, o->pipe);
    if (st->bound != wanted) {
        vkCmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, wanted);
        rec->pipeline_binds++;
        if (!st->set0_bound) {
            vkCmdBindDescriptorSets(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &r->set, 0, NULL);
            rec->descriptor_binds++;
            st->set0_bound = true;
        }
        st->bound = wanted;
    }
    uint32_t push_base = (uint32_t)offsetof(shape_constants, pad);
    if (kind == VK_RUN_COMPACT_RECT_OPAQUE || kind == VK_RUN_COMPACT_FAST) {
        st->constants.first = dst_first;
        vkCmdPushConstants(r->cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_base,
                           &st->constants);
        vkCmdDraw(r->cmd, 6, count, 0, 0);
        rec->draws++;
        return true;
    }
    if (kind == VK_RUN_COMPACT_GLYPH) {
        return record_compact_glyph_run(v, r, plan, o, layout, push_base, src_first, dst_first, count, st, rec);
    }
    if ((o->pipe == UMBER_PIPE_MATERIAL_OPAQUE || o->pipe == UMBER_PIPE_MATERIAL_GLASS ||
         o->pipe == UMBER_PIPE_MATERIAL_GLOW) &&
        st->mat_bound_layout != layout) {
        uint32_t set_idx = v->bindless ? 1u : 2u;
        vkCmdBindDescriptorSets(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, set_idx, 1, &r->material_set, 0, NULL);
        rec->descriptor_binds++;
        st->mat_bound_layout = layout;
        if (!v->bindless) {
            st->page_bound = false;
        }
    }
    if (v->bindless && o->pipe == UMBER_PIPE_MATERIAL_GLASS) {
        record_glass_run(v, r, layout, push_base, dst_first, count, st, rec);
        return true;
    }
    if (v->bindless || o->pipe == UMBER_PIPE_FLAT || o->pipe == UMBER_PIPE_SOLID || o->pipe == UMBER_PIPE_PUNCH ||
        o->pipe == UMBER_PIPE_LIT_BORDER || o->pipe == UMBER_PIPE_MATERIAL_OPAQUE ||
        o->pipe == UMBER_PIPE_MATERIAL_GLOW) {
        st->constants.first = dst_first;
        vkCmdPushConstants(r->cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_base,
                           &st->constants);
        vkCmdDraw(r->cmd, 6, count, 0, 0);
        rec->draws++;
        return true;
    }
    if (o->pipe == UMBER_PIPE_LENS || o->pipe == UMBER_PIPE_MATERIAL_GLASS) {
        st->page_bound = false;
        if (o->pipe == UMBER_PIPE_LENS) {
            st->mat_bound_layout = VK_NULL_HANDLE;
        }
        uint32_t at = src_first;
        uint32_t end = src_first + count;
        while (at < end) {
            uint32_t next = lens_run_end(plan->instances, at, end);
            if (!bind_lens_image(v, r, layout, plan->instances[at].meta[1])) {
                return false;
            }
            rec->descriptor_binds++;
            uint32_t run_dst = dst_first + (at - src_first);
            if (o->pipe == UMBER_PIPE_MATERIAL_GLASS) {
                record_glass_run(v, r, layout, push_base, run_dst, next - at, st, rec);
            } else {
                st->constants.first = run_dst;
                vkCmdPushConstants(r->cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                   push_base, &st->constants);
                vkCmdDraw(r->cmd, 6, next - at, 0, 0);
                rec->draws++;
            }
            at = next;
        }
        return true;
    }
    return record_paged_textured_run(v, r, plan, o, layout, push_base, src_first, dst_first, count, st, rec);
}

static bool record_op_runs(vk *v, slot *r, const umber_plan *plan, uint32_t op_index, bool *fold, uint32_t *run_idx,
                           draw_state *st, umber_record *rec) {
    const umber_op *o = &plan->ops[op_index];
    if (!v->compact_active) {
        uint32_t first = o->first, count = o->count;
        if (*fold && op_index == plan->main_op) {
            first++;
            count--;
            *fold = false;
            if (count == 0) {
                return true;
            }
        }
        return record_draw_run(v, r, plan, o, first, first, count, VK_RUN_FULL, st, rec);
    }
    while (*run_idx < v->run_count && v->runs[*run_idx].op_index == op_index) {
        const vk_draw_run *rn = &v->runs[(*run_idx)++];
        uint32_t src_first = rn->src_first, dst_first = rn->dst_first, count = rn->count;
        if (*fold && op_index == plan->main_op) {
            src_first++;
            dst_first++;
            count--;
            *fold = false;
            if (count == 0) {
                continue;
            }
        }
        if (!record_draw_run(v, r, plan, o, src_first, dst_first, count, rn->kind, st, rec)) {
            return false;
        }
    }
    return true;
}

static VkRect2D clamp_compose_area(const int32_t raw[4], int w, int h) {
    int32_t ax = raw[0] < 0 ? 0 : raw[0];
    int32_t ay = raw[1] < 0 ? 0 : raw[1];
    int32_t aw = raw[2];
    int32_t ah = raw[3];
    if (ax >= w || ay >= h || aw <= 0 || ah <= 0) {
        return (VkRect2D){{0, 0}, {1u, 1u}};
    }
    if (ax + aw > w) {
        aw = w - ax;
    }
    if (ay + ah > h) {
        ah = h - ay;
    }
    return (VkRect2D){{ax, ay}, {(uint32_t)aw, (uint32_t)ah}};
}

typedef struct lens_fp_ctx {
    buf_fp fp[UMBER_MAX_LENSES];
    uint64_t mask;
    bool reuse_plan_fp;
    bool allow_cache;
} lens_fp_ctx;

typedef struct lfp_acc {
    uint64_t a;
    uint64_t b;
} lfp_acc;

static inline void lfp_mix2(lfp_acc *s, uint64_t w0, uint64_t w1) {
    uint64_t a = (s->a ^ w0) * UINT64_C(0x9e3779b97f4a7c15);
    uint64_t b = (s->b ^ w1) * UINT64_C(0xbf58476d1ce4e5b9);
    s->a = (a << 27) | (a >> 37);
    s->b = (b << 31) | (b >> 33);
}

static inline buf_fp lfp_finish(const lfp_acc *s) {
    return (buf_fp){mix64(s->a ^ (s->b >> 17)), mix64(s->b ^ (s->a >> 23) ^ UINT64_C(0xa0761d6478bd642f))};
}

static void take_capture_bbox(const umber_take *tk, int tw, int th, float box[4]) {
    int64_t x0 = (int64_t)tk->region[0] - (int64_t)tk->factor;
    int64_t y0 = (int64_t)tk->region[1] - (int64_t)tk->factor;
    int64_t x1 = (int64_t)tk->region[0] + (int64_t)tk->region[2] + (int64_t)tk->factor;
    int64_t y1 = (int64_t)tk->region[1] + (int64_t)tk->region[3] + (int64_t)tk->factor;
    if (tk->has_rim) {
        int64_t rx0 = (int64_t)tk->rim_region[0] - (int64_t)tk->rim_factor;
        int64_t ry0 = (int64_t)tk->rim_region[1] - (int64_t)tk->rim_factor;
        int64_t rx1 = (int64_t)tk->rim_region[0] + (int64_t)tk->rim_region[2] + (int64_t)tk->rim_factor;
        int64_t ry1 = (int64_t)tk->rim_region[1] + (int64_t)tk->rim_region[3] + (int64_t)tk->rim_factor;
        x0 = rx0 < x0 ? rx0 : x0;
        y0 = ry0 < y0 ? ry0 : y0;
        x1 = rx1 > x1 ? rx1 : x1;
        y1 = ry1 > y1 ? ry1 : y1;
    }
    x0 = x0 < 0 ? 0 : (x0 > tw ? tw : x0);
    y0 = y0 < 0 ? 0 : (y0 > th ? th : y0);
    x1 = x1 < 0 ? 0 : (x1 > tw ? tw : x1);
    y1 = y1 < 0 ? 0 : (y1 > th ? th : y1);
    box[0] = (float)x0;
    box[1] = (float)y0;
    box[2] = (float)x1;
    box[3] = (float)y1;
}

static VkRect2D tighten_compose_area(const umber_plan *plan, uint32_t take_start, uint32_t take_end,
                                     uint64_t cached_mask, const VkRect2D *base_area, int w, int h) {
    if (cached_mask == 0) {
        return *base_area;
    }
    int64_t bx0 = base_area->offset.x, by0 = base_area->offset.y;
    int64_t bx1 = bx0 + base_area->extent.width, by1 = by0 + base_area->extent.height;
    int64_t ux0 = w, uy0 = h, ux1 = 0, uy1 = 0;
    for (uint32_t i = take_start; i <= take_end; i++) {
        const umber_take *tk = &plan->ops[i].take;
        if (tk->lens < UMBER_MAX_LENSES && (cached_mask & (UINT64_C(1) << tk->lens)) != 0) {
            continue;
        }
        float b[4];
        take_capture_bbox(tk, w, h, b);
        int64_t x0 = (int64_t)b[0], y0 = (int64_t)b[1], x1 = (int64_t)b[2], y1 = (int64_t)b[3];
        ux0 = x0 < ux0 ? x0 : ux0;
        uy0 = y0 < uy0 ? y0 : uy0;
        ux1 = x1 > ux1 ? x1 : ux1;
        uy1 = y1 > uy1 ? y1 : uy1;
    }
    ux0 = ux0 < bx0 ? bx0 : ux0;
    uy0 = uy0 < by0 ? by0 : uy0;
    ux1 = ux1 > bx1 ? bx1 : ux1;
    uy1 = uy1 > by1 ? by1 : uy1;
    if (ux1 <= ux0 || uy1 <= uy0) {
        return (VkRect2D){{0, 0}, {1u, 1u}};
    }
    return (VkRect2D){{(int32_t)ux0, (int32_t)uy0}, {(uint32_t)(ux1 - ux0), (uint32_t)(uy1 - uy0)}};
}

static lfp_acc seed_take_header(const umber_take *tk, int tw, int th, VkFormat fmt, const float clear[4]) {
    uint32_t hdr[22] = {0};
    hdr[0] = (uint32_t)tw;
    hdr[1] = (uint32_t)th;
    hdr[2] = (uint32_t)fmt;
    memcpy(&hdr[3], clear, 4u * sizeof(float));
    memcpy(&hdr[7], tk->region, 4u * sizeof(int32_t));
    hdr[11] = (uint32_t)tk->factor;
    memcpy(&hdr[12], &tk->sigma, sizeof(float));
    memcpy(&hdr[13], &tk->radius, sizeof(float));
    hdr[14] =
        (tk->aliased ? 1u : 0u) | (tk->copy_only ? 2u : 0u) | (tk->linear_light ? 4u : 0u) | (tk->has_rim ? 8u : 0u);
    if (tk->has_rim) {
        memcpy(&hdr[15], tk->rim_region, 4u * sizeof(int32_t));
        hdr[19] = (uint32_t)tk->rim_factor;
        memcpy(&hdr[20], &tk->rim_sigma, sizeof(float));
        memcpy(&hdr[21], &tk->rim_radius, sizeof(float));
    }
    buf_fp h = fingerprint_bytes(hdr, sizeof hdr);
    return (lfp_acc){h.h0, h.h1};
}

static buf_fp hash_backdrop_instance(const vk *v, const umber_plan *plan, umber_pipeline pipe, const umber_instance *in,
                                     const buf_fp frame_fp[UMBER_MAX_LENSES], uint64_t frame_fp_mask,
                                     bool *studio_ready, buf_fp *studio_fp, bool *ok_out) {
    buf_fp fp = fingerprint_bytes(in, sizeof *in);
    lfp_acc s = {fp.h0, fp.h1};
    lfp_mix2(&s, (uint64_t)pipe, in->meta[0]);
    uint32_t kind = in->meta[0];
    if (kind == UMBER_I_GLYPH) {
        float inv_g = isfinite(plan->text_inv_gamma) && plan->text_inv_gamma > 0.0f ? plan->text_inv_gamma : 1.0f;
        float ctr = isfinite(plan->text_contrast) && plan->text_contrast > 0.0f ? plan->text_contrast : 0.0f;
        uint32_t ig = 0;
        uint32_t ct = 0;
        memcpy(&ig, &inv_g, sizeof ig);
        memcpy(&ct, &ctr, sizeof ct);
        lfp_mix2(&s, v->atlas_version, ((uint64_t)ig << 32) | ct);
    } else if (kind == UMBER_I_IMAGE) {
        uint32_t ref = in->meta[1];
        lfp_mix2(&s, ref <= UMBER_IMAGES ? v->given_at[ref] : 0u, ref);
    } else if (kind == UMBER_I_MATERIAL) {
        uint32_t midx = in->meta[3] >> 8;
        if (plan->has_materials && midx < plan->material_count) {
            buf_fp mf = fingerprint_bytes(&plan->materials[midx], sizeof *plan->materials);
            if (!*studio_ready) {
                *studio_fp = fingerprint_bytes(&plan->studio, sizeof plan->studio);
                *studio_ready = true;
            }
            lfp_mix2(&s, mf.h0 ^ studio_fp->h0, mf.h1 ^ studio_fp->h1);
        }
        if ((in->meta[3] & UMBER_INST_GLASS) != 0) {
            uint32_t dep = in->meta[1];
            if (dep >= UMBER_MAX_LENSES || (frame_fp_mask & (UINT64_C(1) << dep)) == 0) {
                *ok_out = false;
            } else {
                lfp_mix2(&s, frame_fp[dep].h0, frame_fp[dep].h1);
            }
        }
    } else if (kind == UMBER_I_LENS) {
        uint32_t dep = in->meta[1];
        if (dep >= UMBER_MAX_LENSES || (frame_fp_mask & (UINT64_C(1) << dep)) == 0) {
            *ok_out = false;
        } else {
            lfp_mix2(&s, frame_fp[dep].h0, frame_fp[dep].h1);
        }
    }
    return lfp_finish(&s);
}

static void compute_burst_lens_fps(const vk *v, const umber_plan *plan, int tw, int th, VkFormat src_fmt,
                                   const float clear[4], uint32_t draw_start, uint32_t draw_end, bool skip_first_inst,
                                   uint32_t take_start, uint32_t take_end, buf_fp frame_fp[UMBER_MAX_LENSES],
                                   uint64_t *frame_fp_mask) {
    uint32_t n = take_end - take_start + 1u;
    if (n == 0 || n > UMBER_MAX_LENSES) {
        return;
    }
    lfp_acc acc[UMBER_MAX_LENSES];
    float boxes[UMBER_MAX_LENSES][4];
    uint32_t lid[UMBER_MAX_LENSES];
    bool ok[UMBER_MAX_LENSES];
    uint64_t seen = 0;
    float ubox[4] = {(float)tw, (float)th, 0.0f, 0.0f};
    for (uint32_t k = 0; k < n; k++) {
        const umber_take *tk = &plan->ops[take_start + k].take;
        lid[k] = tk->lens;
        ok[k] = tk->lens < UMBER_MAX_LENSES && (seen & (UINT64_C(1) << tk->lens)) == 0;
        if (tk->lens < UMBER_MAX_LENSES) {
            seen |= UINT64_C(1) << tk->lens;
        }
        take_capture_bbox(tk, tw, th, boxes[k]);
        ubox[0] = boxes[k][0] < ubox[0] ? boxes[k][0] : ubox[0];
        ubox[1] = boxes[k][1] < ubox[1] ? boxes[k][1] : ubox[1];
        ubox[2] = boxes[k][2] > ubox[2] ? boxes[k][2] : ubox[2];
        ubox[3] = boxes[k][3] > ubox[3] ? boxes[k][3] : ubox[3];
        acc[k] = seed_take_header(tk, tw, th, src_fmt, clear);
    }
    bool studio_ready = false;
    buf_fp studio_fp = {0, 0};
    for (uint32_t oi = draw_start; oi < draw_end; oi++) {
        const umber_op *o = &plan->ops[oi];
        if (o->kind != UMBER_OP_DRAW || o->count == 0) {
            continue;
        }
        uint32_t ii = o->first, iend = o->first + o->count;
        if (skip_first_inst && oi == draw_start && ii == 0 && iend > 0) {
            ii = 1u;
        }
        for (; ii < iend; ii++) {
            const umber_instance *in = &plan->instances[ii];
            const float *q = in->quad;
            if (q[0] >= ubox[2] || ubox[0] >= q[2] || q[1] >= ubox[3] || ubox[1] >= q[3]) {
                continue;
            }
            uint64_t hits = 0;
            for (uint32_t k = 0; k < n; k++) {
                if (!(q[0] >= boxes[k][2] || boxes[k][0] >= q[2] || q[1] >= boxes[k][3] || boxes[k][1] >= q[3])) {
                    hits |= UINT64_C(1) << k;
                }
            }
            if (hits == 0) {
                continue;
            }
            bool inst_ok = true;
            buf_fp ifp = hash_backdrop_instance(v, plan, o->pipe, in, frame_fp, *frame_fp_mask, &studio_ready,
                                                &studio_fp, &inst_ok);
            while (hits != 0) {
                uint32_t k = umber_base_ctz64(hits);
                hits &= hits - 1u;
                if (!inst_ok) {
                    ok[k] = false;
                } else {
                    lfp_mix2(&acc[k], ifp.h0, ifp.h1);
                }
            }
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        if (lid[k] >= UMBER_MAX_LENSES) {
            continue;
        }
        if (ok[k]) {
            frame_fp[lid[k]] = lfp_finish(&acc[k]);
            *frame_fp_mask |= UINT64_C(1) << lid[k];
        } else {
            *frame_fp_mask &= ~(UINT64_C(1) << lid[k]);
        }
    }
}

static void eval_burst_cache(const slot *r, const umber_plan *plan, uint32_t take_start, uint32_t take_end,
                             const lens_fp_ctx *lctx, uint64_t *cached_mask_out, bool *any_miss_out) {
    uint64_t mask = 0;
    bool miss = false;
    for (uint32_t i = take_start; i <= take_end; i++) {
        const umber_take *tk = &plan->ops[i].take;
        uint32_t l = tk->lens;
        bool hit = lctx->allow_cache && l < UMBER_MAX_LENSES && (lctx->mask & (UINT64_C(1) << l)) != 0 &&
                   r->lens_cache[l].valid && r->lens_cache[l].fp.h0 == lctx->fp[l].h0 &&
                   r->lens_cache[l].fp.h1 == lctx->fp[l].h1 && r->low[l].image != VK_NULL_HANDLE &&
                   r->low[l].layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                   (!tk->has_rim || (r->rim_low[l].image != VK_NULL_HANDLE &&
                                     r->rim_low[l].layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
        if (hit) {
            mask |= UINT64_C(1) << l;
        } else {
            miss = true;
        }
    }
    *cached_mask_out = mask;
    *any_miss_out = miss;
}

static void commit_burst_cache(slot *r, const umber_plan *plan, uint32_t take_start, uint32_t take_end,
                               const lens_fp_ctx *lctx, uint64_t cached_mask) {
    for (uint32_t i = take_start; i <= take_end; i++) {
        uint32_t l = plan->ops[i].take.lens;
        if (l >= UMBER_MAX_LENSES || (cached_mask & (UINT64_C(1) << l)) != 0) {
            continue;
        }
        bool ok = lctx->allow_cache && (lctx->mask & (UINT64_C(1) << l)) != 0;
        r->lens_cache[l] = (lens_cache_entry){.valid = ok, .fp = ok ? lctx->fp[l] : (buf_fp){0, 0}};
    }
}

static bool record_compose_prelude(vk *v, target *t, slot *r, const umber_plan *plan, umber_record *rec, bool passes,
                                   uint32_t *run_idx, draw_state *st, lens_fp_ctx *lctx) {
    uint32_t op_i = 0;
    while (op_i < plan->main_op) {
        const umber_op *co = &plan->ops[op_i];
        if (co->kind != UMBER_OP_COMPOSE) {
            op_i++;
            continue;
        }
        uint32_t draw_start = op_i + 1u;
        uint32_t draw_end = draw_start;
        while (draw_end < plan->main_op && plan->ops[draw_end].kind == UMBER_OP_DRAW) {
            draw_end++;
        }
        uint32_t take_start = draw_end;
        uint32_t take_end = take_start;
        while (take_end < plan->main_op && plan->ops[take_end].kind == UMBER_OP_TAKE) {
            take_end++;
        }
        uint64_t cached_mask = 0;
        bool any_miss = true;
        if (take_end > take_start) {
            if (!lctx->reuse_plan_fp && lctx->allow_cache) {
                compute_burst_lens_fps(v, plan, t->w, t->h, t->scratch.format, plan->scratch_clear, draw_start,
                                       draw_end, false, take_start, take_end - 1u, lctx->fp, &lctx->mask);
            }
            eval_burst_cache(r, plan, take_start, take_end - 1u, lctx, &cached_mask, &any_miss);
        }
        if (take_end > take_start && !any_miss) {
            while (v->compact_active && *run_idx < v->run_count && v->runs[*run_idx].op_index < draw_end) {
                (*run_idx)++;
            }
            op_i = take_end;
            continue;
        }
        VkRect2D area = clamp_compose_area(co->area, t->scratch.w, t->scratch.h);
        if (take_end > take_start && cached_mask != 0) {
            area =
                tighten_compose_area(plan, take_start, take_end - 1u, cached_mask, &area, t->scratch.w, t->scratch.h);
        }
        t->scratch.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        move(v, r->cmd, &t->scratch, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
        if (passes) {
            stamp(v, r, "backdrop", 0);
        }
        begin_colour(v, r, &t->scratch, VK_ATTACHMENT_LOAD_OP_CLEAR, plan->scratch_clear, &area);
        st->bound = VK_NULL_HANDLE;
        st->mat_bound_layout = VK_NULL_HANDLE;
        st->set0_bound = false;
        st->page_bound = false;
        st->page_used = 0;
        bool no_fold = false;
        for (uint32_t d = draw_start; d < draw_end; d++) {
            if (!record_op_runs(v, r, plan, d, &no_fold, run_idx, st, rec)) {
                end_colour(v, r);
                return false;
            }
        }
        end_colour(v, r);
        move(v, r->cmd, &t->scratch, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        if (take_end > take_start) {
            if (!take_backdrop_burst(v, &t->scratch, t->w, t->h, r, plan, take_start, take_end - 1u, cached_mask,
                                     passes, rec)) {
                return false;
            }
            commit_burst_cache(r, plan, take_start, take_end - 1u, lctx, cached_mask);
        }
        op_i = take_end;
    }
    return true;
}

static bool record_main_take_burst(vk *v, target *t, slot *r, const umber_plan *plan, umber_record *rec, bool passes,
                                   const float *main_clear, bool main_folded, uint32_t first, uint32_t last,
                                   bool *in_pass, draw_state *st, lens_fp_ctx *lctx) {
    uint64_t cached_mask = 0;
    bool any_miss = true;
    if (!lctx->reuse_plan_fp && lctx->allow_cache) {
        compute_burst_lens_fps(v, plan, t->w, t->h, t->image.format, main_clear, plan->main_op, first, main_folded,
                               first, last, lctx->fp, &lctx->mask);
    }
    eval_burst_cache(r, plan, first, last, lctx, &cached_mask, &any_miss);
    if (!any_miss) {
        return true;
    }
    if (*in_pass) {
        end_colour(v, r);
        *in_pass = false;
        rec->pass_breaks++;
        move(v, r->cmd, &t->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    if (!take_backdrop_burst(v, &t->image, t->w, t->h, r, plan, first, last, cached_mask, passes, rec)) {
        return false;
    }
    commit_burst_cache(r, plan, first, last, lctx, cached_mask);
    VkRect2D area;
    if (stretch_bounds(plan, &plan->ops[last] + 1, t->w, t->h, &area)) {
        move(v, r->cmd, &t->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
        if (passes) {
            stamp(v, r, "main", 0);
        }
        begin_colour(v, r, &t->image, VK_ATTACHMENT_LOAD_OP_LOAD, NULL, &area);
        *in_pass = true;
        st->bound = VK_NULL_HANDLE;
        st->mat_bound_layout = VK_NULL_HANDLE;
        st->set0_bound = false;
        st->page_bound = false;
        st->page_used = 0;
    }
    return true;
}

static draw_state init_draw_state(int w, int h, int s, const umber_plan *plan) {
    float inv_g = isfinite(plan->text_inv_gamma) && plan->text_inv_gamma > 0.0f ? plan->text_inv_gamma : 1.0f;
    float ctr = isfinite(plan->text_contrast) && plan->text_contrast > 0.0f ? plan->text_contrast : 0.0f;
    return (draw_state){
        .constants =
            {
                .viewport = {(float)w, (float)h},
                .lens_base = lens_base(s),
                .text_inv_gamma = inv_g,
                .text_contrast = ctr,
            },
    };
}

static bool record_frame_passes(vk *v, target *t, slot *r, int s, const umber_plan *plan, umber_record *rec,
                                bool passes, bool direct, uint32_t swap) {
    bool fold = plan->fold_first_fill && plan->main_op < plan->op_count &&
                plan->ops[plan->main_op].kind == UMBER_OP_DRAW && plan->ops[plan->main_op].first == 0 &&
                plan->ops[plan->main_op].count > 0 && (float)t->w <= plan->fold_cover[0] &&
                (float)t->h <= plan->fold_cover[1];
    bool main_folded = fold;
    const float *main_clear = fold ? plan->folded_clear : plan->clear;
    bool allow_cache = !plan->replay && (plan->recording & (UMBER_RECORD_ELEMENTS | UMBER_RECORD_LENSES)) == 0;
    bool reuse_fp = allow_cache && plan->plan_generation != 0 && v->lens_fp_valid &&
                    v->lens_fp_plan_gen == plan->plan_generation && v->lens_fp_w == t->w && v->lens_fp_h == t->h &&
                    v->lens_fp_scratch_fmt == t->scratch.format && v->lens_fp_img_fmt == t->image.format &&
                    v->lens_fp_atlas_ver == v->atlas_version && v->lens_fp_images_given == v->images_given &&
                    v->lens_fp_main_folded == main_folded;
    lens_fp_ctx lctx = {.mask = reuse_fp ? v->lens_fp_mask : 0u, .reuse_plan_fp = reuse_fp, .allow_cache = allow_cache};
    if (reuse_fp) {
        memcpy(lctx.fp, v->lens_fp, sizeof lctx.fp);
    }
    uint32_t run_idx = 0;
    draw_state st = init_draw_state(t->w, t->h, s, plan);
    if (plan->main_op > 0 && !record_compose_prelude(v, t, r, plan, rec, passes, &run_idx, &st, &lctx)) {
        return false;
    }
    image sw_target = {.image = direct ? t->swap_images[swap] : VK_NULL_HANDLE,
                       .view = direct ? t->swap_views[swap] : VK_NULL_HANDLE,
                       .framebuffer = direct ? t->swap_framebuffers[swap] : VK_NULL_HANDLE,
                       .layout = VK_IMAGE_LAYOUT_UNDEFINED,
                       .w = t->w,
                       .h = t->h,
                       .format = t->swap_format};
    image *dest = direct ? &sw_target : &t->image;
    if (direct) {
        move(v, r->cmd, dest, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
    } else {
        t->image.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        move(v, r->cmd, &t->image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
             VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
    }
    if (passes) {
        stamp(v, r, "main", 0);
    }
    t->base.folded_clear = fold;
    begin_colour(v, r, dest, VK_ATTACHMENT_LOAD_OP_CLEAR, main_clear, NULL);
    bool in_pass = true;
    st.bound = VK_NULL_HANDLE;
    st.mat_bound_layout = VK_NULL_HANDLE;
    st.set0_bound = false;
    st.page_bound = false;
    st.page_used = 0;
    for (uint32_t op_i = plan->main_op; op_i < plan->op_count; op_i++) {
        const umber_op *o = &plan->ops[op_i];
        if (o->kind == UMBER_OP_DRAW) {
            if (!in_pass) {
                while (v->compact_active && run_idx < v->run_count && v->runs[run_idx].op_index == op_i) {
                    run_idx++;
                }
                continue;
            }
            if (!record_op_runs(v, r, plan, op_i, &fold, &run_idx, &st, rec)) {
                end_colour(v, r);
                return false;
            }
            continue;
        }
        uint32_t first = op_i;
        while (op_i + 1 < plan->op_count && plan->ops[op_i + 1].kind == UMBER_OP_TAKE) {
            op_i++;
        }
        if (!record_main_take_burst(v, t, r, plan, rec, passes, main_clear, main_folded, first, op_i, &in_pass, &st,
                                    &lctx)) {
            return false;
        }
    }
    if (in_pass) {
        end_colour(v, r);
    }
    if (allow_cache && plan->plan_generation != 0 && !reuse_fp) {
        v->lens_fp_valid = true;
        v->lens_fp_plan_gen = plan->plan_generation;
        v->lens_fp_w = t->w;
        v->lens_fp_h = t->h;
        v->lens_fp_scratch_fmt = t->scratch.format;
        v->lens_fp_img_fmt = t->image.format;
        v->lens_fp_atlas_ver = v->atlas_version;
        v->lens_fp_images_given = v->images_given;
        v->lens_fp_main_folded = main_folded;
        v->lens_fp_mask = lctx.mask;
        memcpy(v->lens_fp, lctx.fp, sizeof lctx.fp);
    } else if (!allow_cache || plan->plan_generation == 0) {
        v->lens_fp_valid = false;
    }
    return true;
}

static void memory_barrier(vk *v, VkCommandBuffer cmd, const VkMemoryBarrier2 *b) {
    if (v->barrier2) {
        VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = b};
        v->barrier2(cmd, &dep);
    } else {
        VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = legacy_access(b->srcAccessMask),
                                   .dstAccessMask = legacy_access(b->dstAccessMask)};
        vkCmdPipelineBarrier(cmd, legacy_stage(b->srcStageMask, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT),
                             legacy_stage(b->dstStageMask, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT), 0, 1, &barrier, 0,
                             NULL, 0, NULL);
    }
}

static bool record_frame_present_and_capture(vk *v, target *t, slot *r, const umber_plan *plan, bool passes,
                                             bool window, bool direct, uint32_t swap, bool capture_presented,
                                             bool *captured_out) {
    *captured_out = false;
    if (direct) {
        t->captured = false;
        image sw = {.image = t->swap_images[swap], .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        move(v, r->cmd, &sw, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
        stamp(v, r, NULL, 0);
        return check(v, vkEndCommandBuffer(r->cmd), "vkEndCommandBuffer");
    }
    if (window || t->capture || capture_presented) {
        if (passes) {
            stamp(v, r, window ? "present" : "readback", 0);
        }
        bool from_sampled = t->image.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        move(v, r->cmd, &t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             from_sampled ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
             from_sampled ? 0 : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
             VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    }
    if (t->capture || capture_presented) {
        VkMemoryBarrier2 mb = {
            VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        };
        memory_barrier(v, r->cmd, &mb);
    }
    if (window) {
        image sw = {.image = t->swap_images[swap], .layout = VK_IMAGE_LAYOUT_UNDEFINED};
        move(v, r->cmd, &sw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, 0,
             VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageBlit blit = {
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            {{0, 0, 0}, {t->w, t->h, 1}},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            {{0, 0, 0}, {t->w, t->h, 1}},
        };
        vkCmdBlitImage(r->cmd, t->image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sw.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        if (capture_presented) {
            move(v, r->cmd, &sw, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy c = {
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .imageExtent = {(uint32_t)t->w, (uint32_t)t->h, 1},
            };
            vkCmdCopyImageToBuffer(r->cmd, sw.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->readback.buffer, 1, &c);
            move(v, r->cmd, &sw, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_COPY_BIT,
                 VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
        } else {
            move(v, r->cmd, &sw, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_BLIT_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
        }
    }
    t->captured = t->capture || capture_presented;
    *captured_out = t->captured;
    if (t->captured) {
        keep_frame(t, plan, capture_presented);
        t->redraw = false;
        t->captured_w = t->w;
        t->captured_h = t->h;
        VkBufferImageCopy c = {
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageExtent = {(uint32_t)t->w, (uint32_t)t->h, 1},
        };
        if (!capture_presented) {
            vkCmdCopyImageToBuffer(r->cmd, t->image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->readback.buffer, 1,
                                   &c);
        }
        VkMemoryBarrier2 mb = {
            VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
            .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
        };
        memory_barrier(v, r->cmd, &mb);
        t->capture = false;
        t->capture_presented = false;
    }
    stamp(v, r, NULL, 0);
    return check(v, vkEndCommandBuffer(r->cmd), "vkEndCommandBuffer");
}

static bool has_in_place_upload(const slot *r) {
    for (uint32_t i = 0; i < r->done_count; i++) {
        if (r->done[i].in_place) {
            return true;
        }
    }
    return false;
}

static bool submit_frame(vk *v, lane *l, target *t, slot *r, int s, const umber_plan *plan, image_ref_set *refs,
                         bool back, bool window, bool direct, uint32_t swap, bool atlas_whole, bool did_capture) {
    VkCommandBufferSubmitInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = r->cmd};
    VkSemaphoreSubmitInfo waits[2];
    VkSemaphoreSubmitInfo signals[2];
    uint32_t wait_count = 0;
    uint32_t signal_count = 0;
    if (window) {
        waits[wait_count++] = (VkSemaphoreSubmitInfo){
            VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = r->acquired,
            .stageMask = direct ? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_2_BLIT_BIT,
        };
    }
    uint64_t after = back ? v->lanes[FRONT].submitted : waits_for_back(v, plan, refs);
    if (!back && has_in_place_upload(r) && v->lanes[BACKGROUND].submitted > v->lanes[BACKGROUND].completed &&
        v->lanes[BACKGROUND].submitted > after) {
        after = v->lanes[BACKGROUND].submitted;
    }
    if (after > 0) {
        waits[wait_count++] = (VkSemaphoreSubmitInfo){
            VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = v->lanes[back ? FRONT : BACKGROUND].timeline,
            .value = after,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
    }
    signals[signal_count++] = (VkSemaphoreSubmitInfo){
        VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = l->timeline,
        .value = l->submitted + 1,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    if (window) {
        signals[signal_count++] = (VkSemaphoreSubmitInfo){
            VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = t->rendered[swap],
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
    }
    VkSubmitInfo2 submit = {
        VK_STRUCTURE_TYPE_SUBMIT_INFO_2,  .waitSemaphoreInfoCount = wait_count,
        .pWaitSemaphoreInfos = waits,     .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &cbi,      .signalSemaphoreInfoCount = signal_count,
        .pSignalSemaphoreInfos = signals,
    };
    VkResult submitted = queue_submit(v, l->queue, &submit, r->fence);
    if (freed_for(v, submitted)) {
        submitted = tried_again(v, queue_submit(v, l->queue, &submit, r->fence));
    }
    if (!check(v, submitted, v->submit2 ? "vkQueueSubmit2" : "vkQueueSubmit")) {
        return false;
    }
    if (atlas_whole) {
        v->atlas_whole = false;
    }
    v->unproven = false;
    r->submitted = true;
    r->has_frame = !plan->replay;
    r->serial = ++l->submitted;
    r->frame = plan->frame;
    if (did_capture) {
        t->captured_serial = r->serial;
    }
    v->last = s;
    t->last = s;
    return true;
}

static int present_frame(vk *v, lane *l, target *t, uint32_t swap) {
    VkFence fence = v->present_fences ? present_fence(v, t, swap) : VK_NULL_HANDLE;
    if (v->abandoned_device || (v->present_fences && fence == VK_NULL_HANDLE)) {
        abandon_present(v, t, swap);
        return 0;
    }
    VkSwapchainPresentFenceInfoKHR fenced = {
        VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR,
        .swapchainCount = 1,
        .pFences = &fence,
    };
    const void *pnext = v->present_fences ? (const void *)&fenced : NULL;
    uint64_t present_id = 0;
    VkPresentId2KHR pid2 = {
        VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR,
        .pNext = pnext,
        .swapchainCount = 1,
        .pPresentIds = &present_id,
    };
    VkPresentIdKHR pid1 = {
        VK_STRUCTURE_TYPE_PRESENT_ID_KHR,
        .pNext = pnext,
        .swapchainCount = 1,
        .pPresentIds = &present_id,
    };
    if ((t->present_wait_mode == PRESENT_WAIT_V2 || t->present_wait_mode == PRESENT_WAIT_V1) &&
        t->present_id_next != 0) {
        present_id = t->present_id_next;
        t->present_id_next = present_id == UINT64_MAX ? 0 : present_id + 1;
        pnext = t->present_wait_mode == PRESENT_WAIT_V2 ? (const void *)&pid2 : (const void *)&pid1;
    }
    VkPresentInfoKHR pi = {
        VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .pNext = pnext,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &t->rendered[swap],
        .swapchainCount = 1,
        .pSwapchains = &t->swapchain,
        .pImageIndices = &swap,
    };
    VkResult p = vkQueuePresentKHR(l->queue, &pi);
    if (!present_wait_enqueued(p)) {
        abandon_present(v, t, swap);
    }
    if (p == VK_ERROR_OUT_OF_DATE_KHR) {
        t->stale = true;
        return UMBER_FRAME_PRESENT_OUT_OF_DATE;
    }
    if (p == VK_SUBOPTIMAL_KHR) {
        if (present_id != 0) {
            t->last_present_id = present_id;
            if (t->present_id_next == 0) {
                t->stale = true;
            }
        }
#ifndef __ANDROID__
        /* platform: Android returns VK_SUBOPTIMAL_KHR on every rotated frame under identity preTransform. */
        t->stale = true;
#endif
        return UMBER_FRAME_DRAWN;
    }
    if (p == VK_SUCCESS) {
        if (present_id != 0) {
            t->last_present_id = present_id;
            if (t->present_id_next == 0) {
                t->stale = true;
            }
        }
        return UMBER_FRAME_DRAWN;
    }
    surface_check(v, t, p, "vkQueuePresentKHR");
    return 0;
}

static bool begin_frame_cmd(vk *v, slot *r) {
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    return check(v, vkResetCommandPool(v->device, r->pool, 0), "vkResetCommandPool") &&
           check(v, vkBeginCommandBuffer(r->cmd, &begin), "vkBeginCommandBuffer");
}

static uint64_t carried_image_bytes(const vk *v, const pending *carried, uint32_t count) {
    (void)v;
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < count; i++) {
        bytes += (uint64_t)carried[i].w * (uint64_t)carried[i].h * 4u;
    }
    return bytes;
}

static bool prepare_frame_slot(vk *v, target *t, lane *l, const umber_plan *plan, bool back, uint64_t wait_timeout_ns,
                               int *out_slot, uint64_t *out_slot_wait_ns, bool *out_busy) {
    *out_busy = false;
    if (v->lost || v->abandoned_device || !pipelines_ready(v)) {
        return false;
    }
    v->plan = plan;
    if (!frame_pipelines(v, plan)) {
        return false;
    }
    if (!back) {
        for (int k = RING; k < SLOTS; k++) {
            bool bg_timed_out = false;
            if (!settle_slot_timeout(v, k, 0, &bg_timed_out) && (!bg_timed_out || v->lost)) {
                return false;
            }
        }
        reclaim_presentation(v, false);
    }
    t->base.folded_clear = false;
    t->base.submitted_width = t->base.submitted_height = 0;
    int s = take(v, l);
    slot *r = &v->slots[s];
    uint64_t tw0 = now_ns();
    bool slot_timed_out = false;
    bool settled =
        wait_timeout_ns == UINT64_MAX ? settle(v, s) : settle_slot_timeout(v, s, wait_timeout_ns, &slot_timed_out);
    *out_slot_wait_ns = now_ns() - tw0;
    if (!settled || v->lost) {
        *out_busy = slot_timed_out && !v->lost;
        return false;
    }
    if (!back && v->presented_count > 0) {
        reclaim_presentation(v, false);
    }
    v->drawing = s;
    if (!restore(v, plan)) {
        return false;
    }
    plan_frame_runs(v, plan);
    if ((!v->bindless || (!v->push_descriptor && !v->base.no_lenses)) && !prepare_draw_pool(v, r, s, plan)) {
        return false;
    }
    *out_slot = s;
    return true;
}

static void record_frame_cpu_spans(vk *v, umber_record *rec, uint64_t t0, uint64_t t1, uint64_t t2, uint64_t t3,
                                   uint64_t t4, uint64_t acquire_ns, uint64_t slot_wait_ns, bool window) {
    uint64_t present_ns = acquire_ns + (window ? (now_ns() - t4) : 0);
    uint64_t prep_total = t1 - t0;
    uint64_t prep_ns = prep_total > slot_wait_ns ? prep_total - slot_wait_ns : 0;
    uint64_t upload_body = t2 - t1;
    rec->cpu_ns[UMBER_SPAN_UPLOAD] = prep_ns + (upload_body > acquire_ns ? upload_body - acquire_ns : 0);
    rec->cpu_ns[UMBER_SPAN_RECORD] = t3 - t2;
    rec->cpu_ns[UMBER_SPAN_SUBMIT] = t4 - t3;
    rec->cpu_ns[UMBER_SPAN_PRESENT] = present_ns;
    rec->cpu_ns[UMBER_SPAN_WAIT] += slot_wait_ns;
    v->base.last_slot_wait_ns = slot_wait_ns;
}

static int frame_once(vk *v, target *t, const umber_plan *plan, umber_record *rec) {
    lane *l = &v->lanes[t->lane];
    bool back = t->lane == BACKGROUND, passes = (plan->recording & UMBER_RECORD_PASSES) != 0;
    bool window = t->surface != VK_NULL_HANDLE, skip = false, busy = false, stale = false;
    uint64_t budget_ns = window ? t->acquire_timeout_ns : UINT64_MAX;
    uint64_t wait_start_ns = budget_ns != UINT64_MAX ? now_ns() : 0;
    uint64_t t0 = now_ns();
    int s = 0;
    uint64_t slot_wait_ns = 0;
    if (!prepare_frame_slot(v, t, l, plan, back, budget_ns, &s, &slot_wait_ns, &busy)) {
        if (busy) {
            rec->cpu_ns[UMBER_SPAN_WAIT] += slot_wait_ns;
            v->base.last_slot_wait_ns = slot_wait_ns;
            return UMBER_FRAME_BUSY;
        }
        return 0;
    }
    if (target_is_stale(t, plan)) {
        rec->cpu_ns[UMBER_SPAN_WAIT] += slot_wait_ns;
        v->base.last_slot_wait_ns = slot_wait_ns;
        return UMBER_FRAME_STALE;
    }
    slot *r = &v->slots[s];
    uint64_t t1 = now_ns();
    bool capture_presented = t->capture_presented && window;
    atlas_upload atlas_up = {0};
    VkDeviceSize ibytes = 0, abytes = 0, mbytes = 0;
    if (!prepare_frame_uploads(v, r, s, plan, back, &atlas_up, &ibytes, &abytes, &mbytes) || !begin_frame_cmd(v, r)) {
        return 0;
    }
    uint32_t swap = 0;
    bool mismatch = false;
    uint64_t ta0 = 0, ta1 = 0;
    if (window) {
        ta0 = now_ns();
        if (!acquire(v, t, r, plan, budget_ns, wait_start_ns, &swap, &skip, &busy, &stale, &mismatch)) {
            return 0;
        }
        ta1 = now_ns();
    }
    uint64_t acquire_ns = ta1 - ta0;
    if (skip) {
        rec->cpu_ns[UMBER_SPAN_PRESENT] = acquire_ns;
        rec->cpu_ns[UMBER_SPAN_WAIT] += slot_wait_ns;
        v->base.last_slot_wait_ns = slot_wait_ns;
        return busy ? UMBER_FRAME_BUSY : stale ? UMBER_FRAME_STALE : UMBER_FRAME_SKIPPED;
    }
    if (mismatch || (plan->replay && !replay_target_matches(t, plan))) {
        return UMBER_FRAME_REPLAN;
    }
    bool has_takes = takes_backdrops(plan->ops, plan->op_count);
    const unsubmitted undo = before_recording(v, r, has_takes);
    l->next = (uint32_t)(s - l->first + 1) % (uint32_t)l->count;
    if ((plan->main_op > 0 && !fit_target_scratch(v, t)) || !fit_readback(v, t, capture_presented) ||
        (has_takes && !fit_frame_down_mid(v, s, plan, t->h))) {
        return v->abandoned_device ? 0 : unsubmit(v, l, t, r, &undo, window, swap);
    }
    if (v->bindless) {
        refresh_slot(v, s);
    }
    image_ref_set refs = {0};
    pending *carried = NULL;
    uint32_t carried_count = 0;
    if (!carry(v, t->lane, plan, &refs, &carried, &carried_count)) {
        return unsubmit(v, l, t, r, &undo, window, swap);
    }
    rec->instance_bytes = ibytes;
    rec->glyph_bytes = abytes;
    rec->material_bytes = mbytes;
    rec->bytes_uploaded = ibytes + abytes + mbytes + carried_image_bytes(v, carried, carried_count);
    uint64_t t2 = now_ns();
    bool direct = window && t->swap_direct && !t->capture && !capture_presented && !has_takes, did_capture = false;
    record_frame_uploads(v, l, r, back, passes,
                         query_budget(plan, passes, (!direct && window) || t->capture || capture_presented), carried,
                         carried_count, &atlas_up, abytes);
    if (!record_frame_passes(v, t, r, s, plan, rec, passes, direct, swap) ||
        !record_frame_present_and_capture(v, t, r, plan, passes, window, direct, swap, capture_presented,
                                          &did_capture)) {
        return v->abandoned_device ? 0 : unsubmit(v, l, t, r, &undo, window, swap);
    }
    uint64_t t3 = now_ns();
    if (!submit_frame(v, l, t, r, s, plan, &refs, back, window, direct, swap, atlas_up.whole, did_capture)) {
        return v->lost ? 0 : unsubmit(v, l, t, r, &undo, window, swap);
    }
    t->base.submitted_width = t->w;
    t->base.submitted_height = t->h;
    uint64_t t4 = now_ns();
    int drawn = window ? present_frame(v, l, t, swap) : UMBER_FRAME_DRAWN;
    if (drawn == 0) {
        return 0;
    }
    record_frame_cpu_spans(v, rec, t0, t1, t2, t3, t4, acquire_ns, slot_wait_ns, window);
    return drawn;
}

static int op_frame(umber_backend *b, umber_target *base, const umber_plan *plan, umber_record *rec) {
    vk *v = (vk *)b;
    target *t = (target *)base;
    entered(v);
    t->base.last_busy = false;
    unsigned char before[offsetof(umber_record, passes)];
    memcpy(before, rec, sizeof before);
    const umber_plan *active_plan = plan;
    recovery_plan rp = {.orig = plan, .rec = rec, .active = t};
    bool capture = t->capture;
    bool capture_presented = t->capture_presented;
    int drawn = 0;
    for (int attempt = 0; attempt < 2 && drawn == 0; attempt++) {
        if (attempt > 0) {
            memcpy(rec, before, sizeof before);
        }
        t->capture = capture;
        t->capture_presented = capture_presented;
        if (broken(v)) {
            if (!recover(v, &rp) || rp.replan_failed) {
                break;
            }
            if (rp.active_empty) {
                drawn = UMBER_FRAME_SKIPPED;
                break;
            }
            if (rp.rebuilt_valid) {
                active_plan = &rp.rebuilt;
                memcpy(before, rec, sizeof before);
            }
        }
        if (t->surface_lost && t->make_surface == NULL) {
            if (v->error[0] == '\0') {
                snprintf(v->error, sizeof v->error,
                         "the window's surface was lost, and its target has to be made anew");
            }
            break;
        }
        if (t->surface_lost && !remake_surface(v, t)) {
            char why[sizeof v->error];
            snprintf(why, sizeof why, "%s", v->error);
            snprintf(v->error, sizeof v->error, "the window's surface was lost, and no new one draws: %.400s", why);
            break;
        }
        if (plan_needs_rebuild(v, active_plan)) {
            drawn = UMBER_FRAME_REPLAN;
            break;
        }
        v->error[0] = '\0';
        drawn = frame_once(v, t, active_plan, rec);
        v->drawing = -1;
        v->plan = NULL;
        if (drawn == 0 && !broken(v) && !t->surface_lost) {
            break;
        }
    }
    if (drawn == 0 && broken(v) && v->unproven) {
        recover(v, NULL);
    }
    if (umber_frame_submitted(drawn) && v->cache_frame_flush) {
        keep_cache(v, false);
    }
    rec->recovered_devices = v->recovered[RECOVERED_DEVICES];
    rec->recovered_memory = v->recovered[RECOVERED_MEMORY];
    rec->recovered_surfaces = v->recovered[RECOVERED_SURFACES];
    rec->recovered_cpu = v->recovered[RECOVERED_CPU];
    t->base.last_busy = drawn == UMBER_FRAME_BUSY;
    return drawn;
}

static uint32_t replaced_since_kept(const vk *v, const target *t) {
    for (uint32_t i = 0; i < t->kept.instance_count; i++) {
        const umber_instance *in = &t->kept.instances[i];
        uint32_t ref = in->meta[1];
        if (in->meta[0] == UMBER_I_IMAGE && ref <= UMBER_IMAGES && v->given_at[ref] > t->kept.images_given) {
            return ref;
        }
    }
    return 0;
}

static umber_pipeline pipe_for_replay(bool split, const umber_instance *in) {
    if (in->meta[0] == UMBER_I_MATERIAL) {
        if ((in->meta[3] & UMBER_INST_GLOW) != 0) {
            return UMBER_PIPE_MATERIAL_GLOW;
        }
        return (in->meta[3] & UMBER_INST_GLASS) != 0 ? UMBER_PIPE_MATERIAL_GLASS : UMBER_PIPE_MATERIAL_OPAQUE;
    }
    if (!split) {
        return in->meta[0] == UMBER_I_BORDER && in->p0[3] > 0.0f ? UMBER_PIPE_LIT_BORDER : UMBER_PIPE_FLAT;
    }
    switch (in->meta[0]) {
    case UMBER_I_ARC:
    case UMBER_I_SHADOW:
        return UMBER_PIPE_SOLID;
    case UMBER_I_IMAGE:
    case UMBER_I_GLYPH:
        return UMBER_PIPE_TEXTURED;
    case UMBER_I_LENS:
        return UMBER_PIPE_LENS;
    default:
        return UMBER_PIPE_FLAT;
    }
}

static bool rebuild_kept_ops(vk *v, kept_frame *k) {
    bool split = v->base.split_pipelines;
    if (k->split_pipelines == split || k->op_count == 0) {
        k->split_pipelines = split;
        return true;
    }
    uint32_t cap = k->op_count + k->instance_count;
    umber_op *rebuilt = malloc((size_t)(cap + 1) * sizeof *rebuilt);
    if (rebuilt == NULL) {
        return starve(v, "the kept frame's ops");
    }
    uint32_t out = 0;
    uint32_t new_main_op = 0;
    bool open = false;
    umber_op run = {0};
    for (uint32_t i = 0; i < k->op_count; i++) {
        if (i == k->main_op) {
            if (open) {
                rebuilt[out++] = run;
                open = false;
            }
            new_main_op = out;
        }
        const umber_op *o = &k->ops[i];
        if (o->kind == UMBER_OP_TAKE || o->kind == UMBER_OP_COMPOSE) {
            if (open) {
                rebuilt[out++] = run;
                open = false;
            }
            rebuilt[out++] = *o;
            continue;
        }
        if (o->pipe == UMBER_PIPE_PUNCH) {
            if (open && run.pipe == UMBER_PIPE_PUNCH && run.first + run.count == o->first) {
                run.count += o->count;
            } else {
                if (open) {
                    rebuilt[out++] = run;
                }
                run = (umber_op){.kind = UMBER_OP_DRAW, .first = o->first, .count = o->count, .pipe = UMBER_PIPE_PUNCH};
                open = true;
            }
            continue;
        }
        for (uint32_t j = o->first; j < o->first + o->count; j++) {
            umber_pipeline p = pipe_for_replay(split, &k->instances[j]);
            if (open && run.pipe == p && run.first + run.count == j) {
                run.count++;
            } else {
                if (open) {
                    rebuilt[out++] = run;
                }
                run = (umber_op){.kind = UMBER_OP_DRAW, .first = j, .count = 1, .pipe = p};
                open = true;
            }
        }
    }
    if (open) {
        rebuilt[out++] = run;
    }
    if (k->main_op >= k->op_count) {
        new_main_op = out;
    }
    free(k->ops);
    k->ops = rebuilt;
    k->op_count = out;
    k->main_op = new_main_op;
    k->split_pipelines = split;
    return true;
}

static umber_plan kept_plan_of(const target *t) {
    umber_plan plan = {
        .frame = t->kept.frame,
        .split_pipelines = t->kept.split_pipelines,
        .replay = true,
        .replay_presented = t->kept.presented,
        .fold_first_fill = t->kept.fold_first_fill,
        .replay_w = t->kept.w,
        .replay_h = t->kept.h,
        .replay_swap_format = (uint32_t)t->kept.swap_format,
        .instances = t->kept.instances,
        .instance_count = t->kept.instance_count,
        .ops = t->kept.ops,
        .op_count = t->kept.op_count,
        .main_op = t->kept.main_op,
        .materials = t->kept.materials,
        .material_count = t->kept.material_count,
        .studio = t->kept.studio,
        .has_materials = t->kept.has_materials,
        .text_inv_gamma = t->kept.text_inv_gamma,
        .text_contrast = t->kept.text_contrast,
    };
    memcpy(plan.clear, t->kept.clear, sizeof plan.clear);
    memcpy(plan.folded_clear, t->kept.folded_clear, sizeof plan.folded_clear);
    memcpy(plan.scratch_clear, t->kept.scratch_clear, sizeof plan.scratch_clear);
    memcpy(plan.fold_cover, t->kept.fold_cover, sizeof plan.fold_cover);
    return plan;
}

static bool kept_can_replay(vk *v, target *t) {
    return t->captured && t->kept.instances != NULL && replaced_since_kept(v, t) == 0 &&
           (!t->kept.draws_glyphs || t->kept.atlas_generation == umber_atlas_generation(&v->base)) &&
           (t->surface != VK_NULL_HANDLE || (t->w == t->kept.w && t->h == t->kept.h));
}

static bool redraw(vk *v, target *t) {
    uint32_t replaced = replaced_since_kept(v, t);
    if (replaced != 0) {
        char why[72];
        snprintf(why, sizeof why, "image %u it drew has changed", replaced);
        return lose_capture(v, t, why);
    }
    if (t->kept.draws_glyphs && t->kept.atlas_generation != umber_atlas_generation(&v->base)) {
        return lose_capture(v, t, "its glyph atlas has changed");
    }
    if (t->surface == VK_NULL_HANDLE && (t->w != t->kept.w || t->h != t->kept.h)) {
        return lose_capture(v, t, "the target's size changed");
    }
    umber_plan check_plan = kept_plan_of(t);
    if (!plan_materials_fit(v, &check_plan)) {
        return lose_capture(v, t, "its material table exceeds the recovered device's maxStorageBufferRange");
    }
    umber_record *rec = calloc(1, sizeof *rec);
    if (rec == NULL) {
        return starve(v, "the kept frame's record");
    }
    int drawn = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!rebuild_kept_ops(v, &t->kept)) {
            free(rec);
            return false;
        }
        umber_plan plan = kept_plan_of(t);
        if (t->kept.draws_glyphs) {
            plan.atlas =
                umber_atlas_pixels(&v->base, plan.atlas_dirty, plan.atlas_dirty_rects, &plan.atlas_dirty_count);
        }
        bool capture = t->capture;
        bool capture_presented = t->capture_presented;
        t->capture = !t->kept.presented;
        t->capture_presented = t->kept.presented;
        drawn = op_frame(&v->base, &t->base, &plan, rec);
        t->capture = capture;
        t->capture_presented = capture_presented;
        if (drawn != UMBER_FRAME_REPLAN || v->base.split_pipelines == t->kept.split_pipelines ||
            (v->base.no_lenses && takes_backdrops(t->kept.ops, t->kept.op_count)) ||
            (v->base.no_blur && takes_blur(t->kept.ops, t->kept.op_count)) ||
            !takes_fit_lenses(v, t->kept.ops, t->kept.op_count) || !replay_target_matches(t, &plan)) {
            break;
        }
    }
    free(rec);
    if (drawn == UMBER_FRAME_REPLAN) {
        const char *reason = (t->w != t->kept.w || t->h != t->kept.h) ? "the target's size changed"
                             : (t->kept.presented && (!t->swap_readable || t->swap_format != t->kept.swap_format))
                                 ? "the swapchain's format or readability changed"
                             : v->base.no_lenses || (v->base.no_blur && takes_blur(t->kept.ops, t->kept.op_count)) ||
                                     !takes_fit_lenses(v, t->kept.ops, t->kept.op_count)
                                 ? "its lens backdrops are unavailable"
                                 : "the recovered device requires a new frame plan";
        return lose_capture(v, t, reason);
    }
    if (drawn == UMBER_FRAME_BUSY && v->error[0] == '\0') {
        snprintf(v->error, sizeof v->error, "capture readback: window presentation timed out");
    }
    if (drawn == 0 && !broken(v)) {
        umber_plan after_plan = kept_plan_of(t);
        if (!plan_materials_fit(v, &after_plan)) {
            return lose_capture(v, t, "its material table exceeds the recovered device's maxStorageBufferRange");
        }
    }
    return umber_frame_submitted(drawn);
}

static bool kept_ready(vk *v, target *t, bool wait) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (broken(v)) {
            umber_plan kept_plan;
            recovery_plan rp = {0};
            recovery_plan *use = NULL;
            if (kept_can_replay(v, t)) {
                kept_plan = kept_plan_of(t);
                rp.orig = &kept_plan;
                use = &rp;
            }
            if (!recover(v, use)) {
                return false;
            }
        }
        if (t->redraw && !redraw(v, t)) {
            return false;
        }
        bool done =
            t->captured_serial <= v->lanes[t->lane].completed ||
            (v->slots[t->last].serial == t->captured_serial && (wait ? settle(v, t->last) : finished(v, t->last)));
        if (!broken(v)) {
            return done;
        }
    }
    return false;
}

static uint64_t stamp_ns(uint64_t a, uint64_t b, uint32_t bits, float period) {
    uint64_t mask = bits == 0 || bits >= 64 ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    uint64_t ticks = (b - a) & mask;
    return (uint64_t)((double)ticks * (double)period);
}

static bool times(vk *v, int s, umber_record *rec) {
    slot *r = &v->slots[s];
    if (v->period <= 0.0f || r->query_count <= 1) {
        return true;
    }
    uint64_t stamps[QUERIES];
    VkResult res = vkGetQueryPoolResults(v->device, r->queries, 0, r->query_count, sizeof stamps, stamps,
                                         sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (res == VK_NOT_READY) {
        return true;
    }
    if (!check(v, res, "vkGetQueryPoolResults")) {
        return false;
    }
    rec->flags |= UMBER_RECORD_GPU_TIMED;
    rec->gpu_ns = stamp_ns(stamps[0], stamps[r->query_count - 1], v->timestamp_bits, v->period);
    rec->pass_count = r->pass_count;
    for (uint32_t p = 0; p < r->pass_count && p + 1 < r->query_count; p++) {
        snprintf(rec->passes[p].name, sizeof rec->passes[p].name, "%s", r->names[p]);
        rec->passes[p].element = r->elements[p];
        rec->passes[p].gpu_ns = stamp_ns(stamps[p], stamps[p + 1], v->timestamp_bits, v->period);
    }
    return true;
}

static int op_finish(umber_backend *b, umber_record *rec) {
    vk *v = (vk *)b;
    entered(v);
    int s = -1;
    for (int k = 0; k < SLOTS; k++) {
        if (v->slots[k].has_frame && v->slots[k].serial != 0 && v->slots[k].frame == rec->frame) {
            s = k;
        }
    }
    if (s < 0) {
        return 1;
    }
    uint64_t t0 = now_ns();
    if (!settle(v, s)) {
        return 0;
    }
    rec->cpu_ns[UMBER_SPAN_WAIT] += now_ns() - t0;
    return times(v, s, rec) ? 1 : 0;
}

static int op_finished(umber_backend *b, umber_record *rec) {
    vk *v = (vk *)b;
    if (v->abandoned_device || v->unrecoverable || v->lost) {
        return -2;
    }
    if (v->device == VK_NULL_HANDLE) {
        return -1;
    }
    for (int k = 0; k < SLOTS; k++) {
        if (!v->slots[k].has_frame || v->slots[k].serial == 0 || v->slots[k].frame != rec->frame) {
            continue;
        }
        bool timed_out = false;
        if (!settle_slot_timeout(v, k, 0, &timed_out)) {
            return timed_out && !v->lost ? 0 : -2;
        }
        if (v->lost || v->device_lost) {
            return -2;
        }
        return times(v, k, rec) ? 1 : -2;
    }
    return -1;
}

static void op_info(const umber_backend *b, umber_backend_info *out) {
    const vk *v = (const vk *)b;
    out->max_render_width = v->base.max_render_width;
    out->max_render_height = v->base.max_render_height;
    out->no_lenses = v->base.no_lenses;
    out->no_blur = v->base.no_blur;
    out->background_apart = v->own_queue;
    out->lost = v->unrecoverable;
    out->device_generation = v->device_generation;
    out->recovered_devices = v->recovered[RECOVERED_DEVICES];
    out->recovered_memory = v->recovered[RECOVERED_MEMORY];
    out->recovered_surfaces = v->recovered[RECOVERED_SURFACES];
    out->recovered_cpu = v->recovered[RECOVERED_CPU];
    snprintf(out->cache_id, sizeof out->cache_id, "%s", v->cache_id);
}

static int op_apart(umber_backend *b) {
    return ((vk *)b)->own_queue;
}
static int op_lost(umber_backend *b) {
    return ((vk *)b)->unrecoverable;
}

static int op_ready(umber_target *base) {
    target *t = (target *)base;
    vk *v = t->v;
    const lane *l = &v->lanes[t->lane];
    for (int k = l->first; k < l->first + l->count; k++) {
        if (finished(v, k)) {
            return 1;
        }
    }
    return 0;
}

static int op_wait_presents(umber_target *base, uint32_t max_in_flight, uint64_t timeout_ns) {
    target *t = (target *)base;
    vk *v = t->v;
    entered(v);
    if (v->unrecoverable || v->abandoned_device || v->device_lost || t->surface_lost) {
        return -1;
    }
    if (t->surface == VK_NULL_HANDLE) {
        return 1;
    }
    if (t->swapchain == VK_NULL_HANDLE || t->present_wait_mode == PRESENT_WAIT_OFF ||
        t->last_present_id <= (uint64_t)max_in_flight) {
        return 1;
    }
    uint64_t target_id = t->last_present_id - (uint64_t)max_in_flight;
    VkResult r = VK_SUCCESS;
    const char *what = NULL;
    if (t->present_wait_mode == PRESENT_WAIT_V2 && v->wait_for_present2 != NULL) {
        VkPresentWait2InfoKHR info = {
            VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR,
            .presentId = target_id,
            .timeout = timeout_ns,
        };
        what = "vkWaitForPresent2KHR";
        r = v->wait_for_present2(v->device, t->swapchain, &info);
    } else if (t->present_wait_mode == PRESENT_WAIT_V1 && v->wait_for_present != NULL) {
        what = "vkWaitForPresentKHR";
        r = v->wait_for_present(v->device, t->swapchain, target_id, timeout_ns);
    } else {
        return 1;
    }
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
        return 1;
    }
    if (r == VK_TIMEOUT) {
        return 0;
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        t->stale = true;
        return 1;
    }
    surface_check(v, t, r, what);
    return -1;
}

static int op_done(umber_target *base) {
    const target *t = (const target *)base;
    if (t == NULL || t->last < 0 || !t->captured || t->redraw) {
        return 0;
    }
    const vk *v = t->v;
    if (v == NULL || v->device == VK_NULL_HANDLE || v->abandoned_device || v->unrecoverable || v->lost ||
        v->device_lost || v->maker_lost) {
        return 0;
    }
    if (t->captured_serial <= v->lanes[t->lane].completed) {
        return 1;
    }
    const slot *r = &v->slots[t->last];
    if (r->serial != t->captured_serial) {
        return 0;
    }
    if (!r->submitted) {
        return 1;
    }
    return vkGetFenceStatus(v->device, r->fence) == VK_SUCCESS ? 1 : 0;
}

static int op_captured(const umber_target *base, int *w, int *h) {
    const target *t = (const target *)base;
    bool kept = t->last >= 0 && t->captured;
    *w = kept ? t->captured_w : 0;
    *h = kept ? t->captured_h : 0;
    return kept;
}

static int op_read(umber_target *base, uint8_t *rgba, size_t capacity) {
    target *t = (target *)base;
    vk *v = t->v;
    entered(v);
    int w = 0;
    int h = 0;
    if (!op_captured(base, &w, &h)) {
        snprintf(v->error, sizeof v->error, "no frame drawn into the target was captured");
        return 0;
    }
    size_t bytes = (size_t)w * (size_t)h * 4;
    if (capacity < bytes) {
        snprintf(v->error, sizeof v->error, "the captured frame, %dx%d, takes %zu bytes; %zu were given", w, h, bytes,
                 capacity);
        return 0;
    }
    if (!kept_ready(v, t, true)) {
        return 0;
    }
    int rw = 0;
    int rh = 0;
    if (!op_captured(base, &rw, &rh) || rw != w || rh != h) {
        snprintf(v->error, sizeof v->error, "the captured frame was lost with its device and could not be drawn again");
        return 0;
    }
    memcpy(rgba, t->readback.mapped, bytes);
    return 1;
}

int umber_vulkan_surface_lost(const umber_target *base) {
    return ((const target *)base)->surface_lost;
}
int umber_vulkan_window_alpha(const umber_target *base) {
    return ((const target *)base)->alpha_offered;
}

int umber_vulkan_window_presented(const umber_target *base) {
    return ((const target *)base)->surface != VK_NULL_HANDLE && base->last_drawn;
}

int umber_vulkan_window_busy(const umber_target *base) {
    const target *t = (const target *)base;
    return t->surface != VK_NULL_HANDLE && base->last_busy;
}

int umber_vulkan_capture_presented(umber_target *base) {
    target *t = (target *)base;
    if (t->surface == VK_NULL_HANDLE || !t->swap_readable) {
        return 0;
    }
    switch (t->swap_format) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        break;
    default:
        snprintf(t->v->error, sizeof t->v->error,
                 "presented capture: swapchain format %d is not four-byte RGBA or BGRA", (int)t->swap_format);
        return 0;
    }
    t->capture_presented = true;
    t->capture_presented_format = t->swap_format;
    return (int)t->swap_format;
}

void umber_vulkan_validation(umber_backend *b, uint32_t *errors, uint32_t *warnings) {
    vk *v = (vk *)b;
    *errors = v->errors;
    *warnings = v->warnings;
}

const char *umber_vulkan_describe(umber_backend *b) {
    return ((vk *)b)->described;
}
const char *umber_vulkan_describe_target(umber_target *t) {
    return ((target *)t)->described;
}

static void release_rgba(uint8_t *rgba, void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx) {
    if (rgba == NULL) {
        return;
    }
    if (free_fn != NULL) {
        free_fn(free_ctx, rgba);
    } else {
        free(rgba);
    }
}

static void forget_pending(vk *v, uint32_t slot_number) {
    uint32_t keep = 0;
    for (uint32_t i = 0; i < v->pending_count; i++) {
        if (v->pending[i].slot == slot_number) {
            let_staging_go(v, &v->pending[i]);
        } else {
            v->pending[keep++] = v->pending[i];
        }
    }
    v->pending_count = keep;
}

static void evict(vk *v, uint32_t slot_number) {
    if (!v->evicted[slot_number]) {
        v->evicted[slot_number] = true;
        v->evicted_count++;
    }
    v->stale[slot_number] = (uint8_t)((1u << SLOTS) - 1);
    v->stale_slots = (uint8_t)((1u << SLOTS) - 1);
    v->taken_back[slot_number] = 0;
}

static void lose_volatile(vk *v, uint32_t slot_number) {
    v->given_at[slot_number] = ++v->images_given;
    v->volatile_image[slot_number] = false;
    v->image_lost[slot_number] = true;
    v->base.image_loss_generation++;
    v->stale[slot_number] = (uint8_t)((1u << SLOTS) - 1);
    v->stale_slots = (uint8_t)((1u << SLOTS) - 1);
    v->taken_back[slot_number] = 0;
    if (v->evicted[slot_number]) {
        v->evicted[slot_number] = false;
        v->evicted_count--;
    }
}

static bool push_pending(vk *v, pending staged) {
    if (v->pending_count == v->pending_capacity) {
        uint32_t needed = 0;
        uint32_t capacity = 0;
        size_t bytes = 0;
        bool ok = umber_base_add_u32(v->pending_count, 1u, &needed) &&
                  umber_base_grow_cap_u32(v->pending_capacity, needed, 64u, UINT32_MAX, &capacity) &&
                  umber_base_mul_size((size_t)capacity, sizeof *v->pending, &bytes);
        pending *grown = ok ? realloc(v->pending, bytes) : NULL;
        if (grown == NULL) {
            return starve(v, "the image's upload");
        }
        v->pending = grown;
        v->pending_capacity = capacity;
    }
    v->pending[v->pending_count++] = staged;
    return true;
}

static bool made_upload_pixels(vk *v, uint32_t slot_number, int w, int h, const uint8_t *rgba, bool reuse) {
    image *im = &v->textures[slot_number];
    if (!reuse) {
        if (!image_fits(v, w, h) ||
            !make_image_with_memory(v, im, w, h, VK_FORMAT_R8G8B8A8_UNORM,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, true)) {
            return false;
        }
    }
    pending staged = {.slot = slot_number, .x = 0, .y = 0, .w = w, .h = h, .in_place = reuse};
    VkDeviceSize bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4u;
    if (!take_staging(v, &staged, bytes)) {
        if (!reuse) {
            free_image(v, im);
        }
        return false;
    }
    if (!push_pending(v, staged)) {
        let_staging_go(v, &staged);
        if (!reuse) {
            free_image(v, im);
        }
        return false;
    }
    memcpy((uint8_t *)v->pages[staged.page].buf.mapped + staged.offset, rgba, (size_t)bytes);
    if (v->evicted[slot_number]) {
        v->evicted[slot_number] = false;
        v->evicted_count--;
    }
    if (!reuse) {
        v->stale[slot_number] = (uint8_t)((1u << SLOTS) - 1);
        v->stale_slots = (uint8_t)((1u << SLOTS) - 1);
        v->taken_back[slot_number] = 0;
    }
    return true;
}

static bool upload_pixels(vk *v, uint32_t slot_number, int w, int h, const uint8_t *rgba, bool reuse) {
    uint32_t outer = v->uploading;
    v->uploading = slot_number;
    bool made = made_upload_pixels(v, slot_number, w, h, rgba, reuse);
    v->uploading = outer;
    return made;
}

static bool upload(vk *v, uint32_t slot_number) {
    return upload_pixels(v, slot_number, v->kept[slot_number].w, v->kept[slot_number].h, v->kept[slot_number].rgba,
                         false);
}

static bool restore(vk *v, const umber_plan *plan) {
    if (v->evicted_count == 0) {
        return true;
    }
    const uint8_t *kinds = plan->inst_kinds;
    for (uint32_t i = 0; i < plan->instance_count && v->evicted_count > 0; i++) {
        if (kinds != NULL && kinds[i] != UMBER_STAT_IMAGE) {
            continue;
        }
        const umber_instance *in = &plan->instances[i];
        uint32_t ref = in->meta[1];
        if (in->meta[0] == UMBER_I_IMAGE && ref >= 1 && ref <= UMBER_IMAGES && v->evicted[ref] && !upload(v, ref)) {
            return false;
        }
    }
    return true;
}

static void forget_kept(vk *v, uint32_t slot_number) {
    release_rgba(v->kept[slot_number].rgba, v->kept[slot_number].free_fn, v->kept[slot_number].free_ctx);
    v->kept[slot_number].rgba = NULL;
    v->kept[slot_number].free_fn = NULL;
    v->kept[slot_number].free_ctx = NULL;
    v->kept[slot_number].w = 0;
    v->kept[slot_number].h = 0;
    if (v->evicted[slot_number]) {
        v->evicted[slot_number] = false;
        v->evicted_count--;
    }
}

static void drop_texture_slot(vk *v, uint32_t slot_number) {
    retire(v, &v->textures[slot_number]);
    v->stale[slot_number] = (uint8_t)((1u << SLOTS) - 1);
    v->stale_slots = (uint8_t)((1u << SLOTS) - 1);
    v->taken_back[slot_number] = 0;
}

static int upload_volatile_image(vk *v, uint32_t slot_number, int w, int h, const uint8_t *rgba, bool take,
                                 uint8_t *owned, void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx,
                                 bool reuse) {
    forget_kept(v, slot_number);
    v->volatile_image[slot_number] = false;
    if (broken(v) && (!recover(v, NULL) || !image_fits(v, w, h))) {
        if (reuse) {
            drop_texture_slot(v, slot_number);
        }
        if (take) {
            release_rgba(owned, free_fn, free_ctx);
        }
        return 0;
    }
    bool ok = upload_pixels(v, slot_number, w, h, rgba, reuse);
    if (take) {
        release_rgba(owned, free_fn, free_ctx);
    }
    if (ok) {
        v->volatile_image[slot_number] = true;
        return 1;
    }
    if (reuse) {
        drop_texture_slot(v, slot_number);
    }
    return 0;
}

static int upload_kept_image(vk *v, uint32_t slot_number, int w, int h, const uint8_t *rgba, bool take, uint8_t *owned,
                             void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx, bool reuse) {
    v->volatile_image[slot_number] = false;
    if (take) {
        forget_kept(v, slot_number);
        v->kept[slot_number].rgba = owned;
        v->kept[slot_number].free_fn = free_fn;
        v->kept[slot_number].free_ctx = free_ctx;
        v->kept[slot_number].w = w;
        v->kept[slot_number].h = h;
    } else {
        size_t pixels = (size_t)w * (size_t)h;
        size_t bytes = pixels * 4u;
        size_t prev_pixels = (size_t)v->kept[slot_number].w * (size_t)v->kept[slot_number].h;
        uint8_t *kept =
            prev_pixels == pixels && v->kept[slot_number].free_fn == NULL ? v->kept[slot_number].rgba : NULL;
        if (kept == NULL) {
            forget_kept(v, slot_number);
            kept = malloc(bytes);
            if (kept == NULL) {
                if (reuse) {
                    drop_texture_slot(v, slot_number);
                }
                return starve(v, "the image's pixels");
            }
        }
        memcpy(kept, rgba, bytes);
        v->kept[slot_number].rgba = kept;
        v->kept[slot_number].free_fn = NULL;
        v->kept[slot_number].free_ctx = NULL;
        v->kept[slot_number].w = w;
        v->kept[slot_number].h = h;
    }
    if (!broken(v) && upload_pixels(v, slot_number, w, h, v->kept[slot_number].rgba, reuse)) {
        return 1;
    }
    if (broken(v)) {
        if (reuse) {
            drop_texture_slot(v, slot_number);
        }
        evict(v, slot_number);
        return 1;
    }
    if (reuse) {
        drop_texture_slot(v, slot_number);
    }
    forget_kept(v, slot_number);
    return 0;
}

static int op_image_impl(vk *v, uint32_t slot_number, int w, int h, const uint8_t *rgba, bool take, uint8_t *owned,
                         void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx, uint32_t flags) {
    entered(v);
    v->given_at[slot_number] = ++v->images_given;
    v->image_lost[slot_number] = false;
    image *im = &v->textures[slot_number];
    forget_pending(v, slot_number);
    if (v->abandoned_device || !image_fits(v, w, h)) {
        drop_texture_slot(v, slot_number);
        v->volatile_image[slot_number] = false;
        forget_kept(v, slot_number);
        if (take) {
            release_rgba(owned, free_fn, free_ctx);
        }
        return 0;
    }
    bool reuse = !broken(v) && im->image != VK_NULL_HANDLE && im->w == w && im->h == h;
    if (!reuse) {
        drop_texture_slot(v, slot_number);
    }
    if ((flags & UMBER_IMAGE_VOLATILE) != 0u) {
        return upload_volatile_image(v, slot_number, w, h, rgba, take, owned, free_fn, free_ctx, reuse);
    }
    return upload_kept_image(v, slot_number, w, h, rgba, take, owned, free_fn, free_ctx, reuse);
}

static int op_image_ex(umber_backend *b, uint32_t slot_number, int w, int h, const uint8_t *rgba, uint32_t flags) {
    return op_image_impl((vk *)b, slot_number, w, h, rgba, false, NULL, NULL, NULL, flags);
}

static int op_image(umber_backend *b, uint32_t slot_number, int w, int h, const uint8_t *rgba) {
    return op_image_ex(b, slot_number, w, h, rgba, 0u);
}

static int op_image_take(umber_backend *b, uint32_t slot_number, int w, int h, uint8_t *rgba,
                         void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx, uint32_t flags) {
    return op_image_impl((vk *)b, slot_number, w, h, rgba, true, rgba, free_fn, free_ctx, flags);
}

static void patch_kept_subrect(vk *v, uint32_t slot_number, int x, int y, int w, int h, const uint8_t *rgba) {
    uint8_t *dst_base = v->kept[slot_number].rgba;
    if (dst_base == NULL) {
        return;
    }
    int full_w = v->kept[slot_number].w;
    size_t row_bytes = (size_t)w * 4u;
    for (int row = 0; row < h; row++) {
        uint8_t *dst = dst_base + ((size_t)(y + row) * (size_t)full_w + (size_t)x) * 4u;
        memcpy(dst, rgba + (size_t)row * row_bytes, row_bytes);
    }
}

static bool stage_subrect(vk *v, uint32_t slot_number, int x, int y, int w, int h, const uint8_t *rgba) {
    uint32_t outer = v->uploading;
    v->uploading = slot_number;
    pending staged = {.slot = slot_number, .x = x, .y = y, .w = w, .h = h, .in_place = true};
    VkDeviceSize bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4u;
    bool ok = take_staging(v, &staged, bytes);
    if (ok && !push_pending(v, staged)) {
        let_staging_go(v, &staged);
        ok = false;
    }
    v->uploading = outer;
    if (ok) {
        memcpy((uint8_t *)v->pages[staged.page].buf.mapped + staged.offset, rgba, (size_t)bytes);
    }
    return ok;
}

static int op_image_subrect(umber_backend *b, uint32_t slot_number, int x, int y, int w, int h, const uint8_t *rgba,
                            uint32_t flags) {
    (void)flags;
    vk *v = (vk *)b;
    entered(v);
    if (v->abandoned_device) {
        snprintf(v->error, sizeof v->error, "device was abandoned");
        return 0;
    }
    if (v->image_lost[slot_number]) {
        snprintf(v->error, sizeof v->error, "volatile image was lost");
        return 0;
    }
    image *im = &v->textures[slot_number];
    bool has_kept = v->kept[slot_number].rgba != NULL;
    if (has_kept && (v->evicted[slot_number] || im->image == VK_NULL_HANDLE || broken(v))) {
        if (x < 0 || y < 0 || w < 1 || h < 1 || x + w > v->kept[slot_number].w || y + h > v->kept[slot_number].h) {
            snprintf(v->error, sizeof v->error, "subrect out of bounds");
            return 0;
        }
        patch_kept_subrect(v, slot_number, x, y, w, h, rgba);
        v->given_at[slot_number] = ++v->images_given;
        if (im->image != VK_NULL_HANDLE && broken(v)) {
            drop_texture_slot(v, slot_number);
            evict(v, slot_number);
        }
        return 1;
    }
    if (broken(v) || im->image == VK_NULL_HANDLE) {
        snprintf(v->error, sizeof v->error, "image slot is not resident");
        return 0;
    }
    if (x < 0 || y < 0 || w < 1 || h < 1 || x + w > im->w || y + h > im->h) {
        snprintf(v->error, sizeof v->error, "subrect out of bounds");
        return 0;
    }
    if (!stage_subrect(v, slot_number, x, y, w, h, rgba)) {
        if (has_kept && broken(v)) {
            patch_kept_subrect(v, slot_number, x, y, w, h, rgba);
            v->given_at[slot_number] = ++v->images_given;
            drop_texture_slot(v, slot_number);
            evict(v, slot_number);
            return 1;
        }
        return 0;
    }
    patch_kept_subrect(v, slot_number, x, y, w, h, rgba);
    v->given_at[slot_number] = ++v->images_given;
    return 1;
}

static int op_image_lost(const umber_backend *b, uint32_t slot_number) {
    const vk *v = (const vk *)b;
    return slot_number >= 1u && slot_number <= UMBER_IMAGES && v->image_lost[slot_number];
}

static void op_drop_image(umber_backend *b, uint32_t slot_number) {
    vk *v = (vk *)b;
    v->given_at[slot_number] = ++v->images_given;
    v->volatile_image[slot_number] = false;
    v->image_lost[slot_number] = false;
    forget_pending(v, slot_number);
    forget_kept(v, slot_number);
    drop_texture_slot(v, slot_number);
}

static void free_slot_lenses(vk *v, slot *r) {
    for (int l = 0; l < UMBER_MAX_LENSES; l++) {
        free_image(v, &r->low[l]);
        free_image(v, &r->other[l]);
        free_image(v, &r->rim_low[l]);
        free_image(v, &r->rim_other[l]);
    }
    free_image(v, &r->down_mid);
}

static bool reclaim(vk *v) {
    if (v->reclaiming || v->device == VK_NULL_HANDLE) {
        return false;
    }
    v->reclaiming = true;
    uint64_t held = v->memory;
    uint32_t retired_before = v->retired_count;
    uint32_t evicted = v->evicted_count;
    bool freed_volatile = false;
    VkResult idle = vkDeviceWaitIdle(v->device);
    if (idle == VK_ERROR_DEVICE_LOST) {
        check(v, idle, "vkDeviceWaitIdle");
    }
    if (idle == VK_SUCCESS && !v->lost) {
        memset(v->reclaim_kept, 0, sizeof v->reclaim_kept);
        if (v->plan != NULL) {
            for (uint32_t i = 0; i < v->plan->instance_count; i++) {
                const umber_instance *in = &v->plan->instances[i];
                if (in->meta[0] == UMBER_I_IMAGE && in->meta[1] <= UMBER_IMAGES) {
                    v->reclaim_kept[in->meta[1]] = true;
                }
            }
        }
        if (v->drawing >= 0) {
            const slot *r = &v->slots[v->drawing];
            for (uint32_t i = 0; i < r->done_count; i++) {
                v->reclaim_kept[r->done[i].slot] = true;
            }
        }
        for (int s = 0; s < SLOTS; s++) {
            if (s != v->drawing) {
                settle(v, s);
            }
        }
        reclaim_presentation(v, true);
        for (uint32_t i = 1; i <= UMBER_IMAGES; i++) {
            bool reclaimable = v->kept[i].rgba != NULL || v->volatile_image[i];
            if (!reclaimable || v->textures[i].image == VK_NULL_HANDLE || v->reclaim_kept[i] || i == v->uploading) {
                continue;
            }
            forget_pending(v, i);
            free_image(v, &v->textures[i]);
            if (v->volatile_image[i]) {
                lose_volatile(v, i);
                freed_volatile = true;
            } else {
                evict(v, i);
            }
        }
        for (uint32_t i = 0; i < v->page_count; i++) {
            if (v->pages[i].holders == 0 && &v->pages[i].buf != v->making_buffer) {
                free_buffer(v, &v->pages[i].buf);
            }
        }
        for (int s = 0; s < SLOTS; s++) {
            if (s != v->drawing && s != v->fitting) {
                free_slot_lenses(v, &v->slots[s]);
            }
        }
    }
    v->reclaiming = false;
    return !v->lost &&
           (v->memory < held || v->retired_count < retired_before || v->evicted_count > evicted || freed_volatile);
}

const char *umber_vulkan_retried(umber_backend *b) {
    vk *v = (vk *)b;
    return v->retried[0] != '\0' ? v->retried : NULL;
}

static int op_prepare(umber_backend *b, const umber_plan *plan) {
    vk *v = (vk *)b;
    entered(v);
    if (broken(v) && !recover(v, NULL)) {
        return 0;
    }
    bool prep_lenses = !b->no_lenses && !(b->no_blur && takes_blur(plan->ops, plan->op_count)) &&
                       takes_fit_lenses(v, plan->ops, plan->op_count);
    if (!prep_lenses && !plan->has_materials) {
        return 1;
    }
    for (int s = 0; s < v->frames; s++) {
        bool ready = finished(v, s);
        if (broken(v)) {
            return recover(v, NULL);
        }
        if (!ready) {
            continue;
        }
        if (plan->has_materials) {
            VkDeviceSize mbytes = 0;
            if (!prepare_material_uploads(v, &v->slots[s], plan, &mbytes)) {
                return 0;
            }
        }
        int mid_w = 0, mid_h = 0;
        if (prep_lenses) {
            if (!fit_plan_lenses(v, s, plan)) {
                return 0;
            }
            for (const umber_op *o = plan->ops; o < plan->ops + plan->op_count; o++) {
                if (o->kind == UMBER_OP_TAKE && (take_uses_separable(&o->take) || rim_uses_separable(&o->take)) &&
                    v->slots[0].down_mid.image != VK_NULL_HANDLE) {
                    mid_w = v->slots[0].down_mid.w;
                    mid_h = v->slots[0].down_mid.h;
                }
            }
        }
        if (mid_w > 0 && !fit_down_mid(v, s, mid_w, mid_h)) {
            return 0;
        }
    }
    return 1;
}

static uint64_t op_memory(umber_backend *b) {
    return ((vk *)b)->memory;
}
static const char *op_error(umber_backend *b) {
    return ((vk *)b)->error;
}

static bool device_teardown_idle(vk *v, VkResult *idle_out) {
    bool was_abandoned = v->abandoned_device;
    bool all_slots_idle = true;
    uint64_t wait_start = now_ns();
    for (int s = 0; s < SLOTS; s++) {
        slot *r = &v->slots[s];
        if (r->submitted) {
            uint64_t rem = remaining_budget(TEARDOWN_FENCE_TIMEOUT_NS, wait_start);
            VkResult done = check_fence_done_timeout(v, r->fence, rem);
            if (done == VK_SUCCESS || done == VK_ERROR_DEVICE_LOST) {
                r->submitted = false;
                if (r->serial > v->lanes[r->lane].completed) {
                    v->lanes[r->lane].completed = r->serial;
                }
            } else {
                all_slots_idle = false;
            }
        }
        if (r->acquire_pending) {
            uint64_t rem = remaining_budget(TEARDOWN_FENCE_TIMEOUT_NS, wait_start);
            VkResult done = check_fence_done_timeout(v, r->acquire_fence, rem);
            if (done == VK_SUCCESS || done == VK_ERROR_DEVICE_LOST) {
                r->acquire_pending = false;
            } else {
                all_slots_idle = false;
            }
        }
    }
    if (!all_slots_idle) {
        *idle_out = v->device_lost ? VK_ERROR_DEVICE_LOST : VK_TIMEOUT;
        return !was_abandoned && v->device_lost;
    }
    settle_outcome pres_st = wait_all_present_fences_bounded(v, TEARDOWN_FENCE_TIMEOUT_NS, wait_start);
    if (pres_st != SETTLE_OK) {
        *idle_out = v->device_lost ? VK_ERROR_DEVICE_LOST
                                   : (pres_st == SETTLE_TIMEOUT ? VK_TIMEOUT : VK_ERROR_OUT_OF_HOST_MEMORY);
        return !was_abandoned && v->device_lost;
    }
    VkResult idle = vkDeviceWaitIdle(v->device);
    *idle_out = idle;
    if (idle == VK_ERROR_DEVICE_LOST) {
        mark_device_lost(v);
    }
    if (was_abandoned) {
        return false;
    }
    if (v->device_lost) {
        return true;
    }
    bool queue_idle = idle == VK_SUCCESS;
    if (!queue_idle && (v->lanes[FRONT].submitted > v->lanes[FRONT].completed ||
                        v->lanes[BACKGROUND].submitted > v->lanes[BACKGROUND].completed)) {
        return false;
    }
    for (uint32_t i = 0; i < v->presented_count; i++) {
        if (v->presented[i].needs_idle && !queue_idle) {
            return false;
        }
    }
    for (target *t = v->targets; t != NULL; t = t->next) {
        if (t->swapchain != VK_NULL_HANDLE && !v->present_fences && !queue_idle) {
            return false;
        }
    }
    return true;
}

static void destroy_device_objects(vk *v) {
    if (v->device == VK_NULL_HANDLE) {
        return;
    }
    VkResult idle = VK_SUCCESS;
    if (!device_teardown_idle(v, &idle)) {
        for (int s = 0; s < SLOTS; s++) {
            free(v->slots[s].done);
            v->slots[s].done = NULL;
            v->slots[s].done_count = 0;
        }
        v->abandoned_device = true;
        return;
    }
    for (int s = 0; s < SLOTS; s++) {
        slot *r = &v->slots[s];
        free(r->done);
        free_slot_lenses(v, r);
        free_buffer(v, &r->instances);
        free_buffer(v, &r->compact);
        free_buffer(v, &r->materials);
        free_buffer(v, &r->studio);
        free_buffer(v, &r->staging);
        vkDestroyDescriptorPool(v->device, r->draw_pool, NULL);
        if (r->queries != VK_NULL_HANDLE) {
            vkDestroyQueryPool(v->device, r->queries, NULL);
        }
        if (r->fence != VK_NULL_HANDLE) {
            vkDestroyFence(v->device, r->fence, NULL);
        }
        if (r->acquire_fence != VK_NULL_HANDLE) {
            vkDestroyFence(v->device, r->acquire_fence, NULL);
        }
        if (r->acquired != VK_NULL_HANDLE) {
            vkDestroySemaphore(v->device, r->acquired, NULL);
        }
        if (r->pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(v->device, r->pool, NULL);
        }
    }
    for (uint32_t i = 0; i < v->page_count; i++) {
        free_buffer(v, &v->pages[i].buf);
    }
    for (uint32_t i = 0; i < v->retired_count; i++) {
        free_image(v, &v->retired[i].im);
        free_buffer(v, &v->retired[i].buf);
    }
    free_image(v, &v->dummy);
    free_buffer(v, &v->lens_extents);
    drop_all_presentation(v);
    for (int i = 0; i <= UMBER_IMAGES; i++) {
        free_image(v, &v->textures[i]);
    }
    for (int l = 0; l < 2; l++) {
        if (v->lanes[l].timeline != VK_NULL_HANDLE) {
            vkDestroySemaphore(v->device, v->lanes[l].timeline, NULL);
        }
    }
    if (idle == VK_SUCCESS && v->cache_dirty) {
        keep_cache(v, true);
    }
    for (int p = 0; p < UMBER_PIPE_COUNT; p++) {
        bool dup = false;
        for (int q = 0; q < p; q++) {
            dup |= v->pipes[q] == v->pipes[p];
        }
        if (!dup) {
            vkDestroyPipeline(v->device, v->pipes[p], NULL);
        }
    }
    vkDestroyPipeline(v->device, v->compact_rect_opaque, NULL);
    vkDestroyPipeline(v->device, v->compact_fast, NULL);
    vkDestroyPipeline(v->device, v->compact_glyph, NULL);
    vkDestroyPipeline(v->device, v->material_glass_punch, NULL);
    vkDestroyPipeline(v->device, v->down, NULL);
    vkDestroyPipeline(v->device, v->blur, NULL);
    vkDestroyPipelineCache(v->device, v->cache, NULL);
    vkDestroyPipelineLayout(v->device, v->shapes_layout, NULL);
    vkDestroyPipelineLayout(v->device, v->lens_shape_layout, NULL);
    vkDestroyPipelineLayout(v->device, v->lens_pipeline_layout, NULL);
    vkDestroyPipelineLayout(v->device, v->material_pipe_layout, NULL);
    vkDestroyPipelineLayout(v->device, v->material_opaque_layout, NULL);
    vkDestroyPipelineLayout(v->device, v->material_glass_layout, NULL);
    vkDestroyDescriptorPool(v->device, v->pool, NULL);
    vkDestroyDescriptorSetLayout(v->device, v->set_layout, NULL);
    vkDestroyDescriptorSetLayout(v->device, v->lens_layout, NULL);
    vkDestroyDescriptorSetLayout(v->device, v->page_layout, NULL);
    vkDestroyDescriptorSetLayout(v->device, v->lens_image_layout, NULL);
    vkDestroyDescriptorSetLayout(v->device, v->material_layout, NULL);
    vkDestroyDescriptorSetLayout(v->device, v->empty_layout, NULL);
    vkDestroyRenderPass(v->device, v->clear_pass, NULL);
    vkDestroyRenderPass(v->device, v->load_pass, NULL);
    vkDestroyRenderPass(v->device, v->lens_pass, NULL);
    vkDestroySampler(v->device, v->sampler, NULL);
    vkDestroyDevice(v->device, NULL);
}

static void reset_pipeline_handles(vk *v) {
    v->set_layout = VK_NULL_HANDLE;
    v->lens_layout = VK_NULL_HANDLE;
    v->pool = VK_NULL_HANDLE;
    v->shapes_layout = VK_NULL_HANDLE;
    v->lens_shape_layout = VK_NULL_HANDLE;
    v->lens_pipeline_layout = VK_NULL_HANDLE;
    v->material_pipe_layout = VK_NULL_HANDLE;
    v->material_opaque_layout = VK_NULL_HANDLE;
    v->material_glass_layout = VK_NULL_HANDLE;
    memset(v->pipes, 0, sizeof v->pipes);
    v->compact_rect_opaque = VK_NULL_HANDLE;
    v->compact_fast = VK_NULL_HANDLE;
    v->compact_glyph = VK_NULL_HANDLE;
    v->material_glass_punch = VK_NULL_HANDLE;
    v->down = VK_NULL_HANDLE;
    v->blur = VK_NULL_HANDLE;
    v->cache = VK_NULL_HANDLE;
    v->clear_pass = v->load_pass = v->lens_pass = VK_NULL_HANDLE;
    v->page_layout = VK_NULL_HANDLE;
    v->lens_image_layout = VK_NULL_HANDLE;
    v->material_layout = VK_NULL_HANDLE;
    v->empty_layout = VK_NULL_HANDLE;
}

static void reset_device_images(vk *v) {
    for (uint32_t i = 1; i <= UMBER_IMAGES; i++) {
        v->stale[i] = (uint8_t)((1u << SLOTS) - 1);
        if (v->kept[i].rgba != NULL && !v->evicted[i]) {
            v->evicted[i] = true;
            v->evicted_count++;
        } else if (v->volatile_image[i]) {
            v->given_at[i] = ++v->images_given;
            v->volatile_image[i] = false;
            v->image_lost[i] = true;
            v->base.image_loss_generation++;
        }
    }
    v->stale_slots = (uint8_t)((1u << SLOTS) - 1);
}

static void reset_device_state(vk *v) {
    free(v->pages);
    free(v->pending);
    free(v->retired);
    if (v->presented != v->presented_inline) {
        free(v->presented);
    }
    v->pages = NULL;
    v->page_count = 0;
    v->pending = NULL;
    v->pending_count = 0;
    v->pending_capacity = 0;
    v->retired = NULL;
    v->retired_count = 0;
    v->retired_capacity = 0;
    v->presented = NULL;
    v->presented_count = 0;
    v->presented_capacity = 0;
    memset(v->slots, 0, sizeof v->slots);
    memset(v->textures, 0, sizeof v->textures);
    memset(v->taken_back, 0, sizeof v->taken_back);
    v->taken_back_latest = 0;
    for (int l = 0; l < 2; l++) {
        lane *ln = &v->lanes[l];
        *ln = (lane){.first = ln->first, .count = ln->count};
    }
    v->physical = VK_NULL_HANDLE;
    v->device = VK_NULL_HANDLE;
    v->device_is_cpu = false;
    v->device_type = VK_PHYSICAL_DEVICE_TYPE_OTHER;
    clear_device_identity(v);
    v->sampler = VK_NULL_HANDLE;
    reset_pipeline_handles(v);
    v->compact_active = false;
    v->full_contiguous = false;
    v->run_count = 0;
    v->compact_count = 0;
    v->full_count = 0;
    v->cached_plan_valid = false;
    v->cached_plan_gen = 0;
    v->lens_fp_valid = false;
    v->lens_fp_plan_gen = 0;
    v->atlas_version++;
    v->cache_seeded_pipes = 0;
    v->cache_made_pipes = 0;
    v->cache_dirty = false;
    v->cache_frame_flush = false;
    v->cache_excl_retries = 0;
    v->making_started = false;
    v->making_joined = false;
    v->pipelines_made = false;
    v->maker_lost = false;
    v->maker_error[0] = '\0';
    v->begin_rendering = NULL;
    v->end_rendering = NULL;
    v->submit2 = NULL;
    v->timestamp2 = NULL;
    v->barrier2 = NULL;
    v->reset_queries = NULL;
    v->release_images = NULL;
    v->wait_for_present = NULL;
    v->wait_for_present2 = NULL;
    v->push_descriptor = NULL;
    v->api = 0;
    v->bindless = false;
    v->dual_src_blend = false;
    v->base.split_pipelines = false;
    v->base.max_render_width = 0;
    v->base.max_render_height = 0;
    v->max_image_side = 0;
    v->max_render_w = 0;
    v->max_render_h = 0;
    v->max_buffer_size = 0;
    v->max_storage_range = 0;
    v->min_ubo_align = 0;
    v->lens_extents = (buffer){0};
    v->lens_extents_stride = 0;
    v->own_queue = false;
    v->presents = false;
    v->present_fences = false;
    v->present_wait_v1 = false;
    v->present_wait_v2 = false;
    v->present_wait_mode = PRESENT_WAIT_OFF;
    v->memory = 0;
    v->last = -1;
    v->lost = false;
    v->device_lost = false;
    reset_device_images(v);
}

static void close_device(vk *v) {
    pipelines_ready(v);
    destroy_device_objects(v);
    reset_device_state(v);
}

static void op_destroy(umber_backend *b) {
    vk *v = (vk *)b;
    close_device(v);
    for (uint32_t i = 1; i <= UMBER_IMAGES; i++) {
        forget_kept(v, i);
    }
    if (v->instance != VK_NULL_HANDLE && vkDestroyInstance != NULL && !v->abandoned_device) {
        if (v->messenger != VK_NULL_HANDLE) {
            PFN_vkDestroyDebugUtilsMessengerEXT drop = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(
                v->instance, "vkDestroyDebugUtilsMessengerEXT");
            if (drop != NULL) {
                drop(v->instance, v->messenger, NULL);
            }
        }
        vkDestroyInstance(v->instance, NULL);
    }
    free(v->raw_runs);
    free(v->runs);
    free(v->compact_scratch);
    free(v->full_scratch);
    free(v->cache_dir);
    free(v->cache_path);
    free(v->cache_glass_path);
    free(v->cache_data);
    free(v);
}

static int op_device_identity(umber_backend *b, umber_device_identity *out) {
    vk *v = (vk *)b;
    if (v->device == VK_NULL_HANDLE || v->physical == VK_NULL_HANDLE || broken(v) || v->device_lost ||
        v->unrecoverable || v->abandoned_device || v->device_identity.generation == 0) {
        memset(out, 0, sizeof *out);
        return 0;
    }
    *out = v->device_identity;
    return 1;
}

static const umber_backend_ops OPS = {
    .image = op_image,
    .image_ex = op_image_ex,
    .image_take = op_image_take,
    .image_subrect = op_image_subrect,
    .image_lost = op_image_lost,
    .drop_image = op_drop_image,
    .offscreen = op_offscreen,
    .resize = op_resize,
    .size = op_size,
    .capture = op_capture,
    .captured = op_captured,
    .read = op_read,
    .done = op_done,
    .close_target = op_close_target,
    .frame = op_frame,
    .apart = op_apart,
    .lost = op_lost,
    .ready = op_ready,
    .wait_presents = op_wait_presents,
    .finish = op_finish,
    .finished = op_finished,
    .info = op_info,
    .prepare = op_prepare,
    .memory = op_memory,
    .device_identity = op_device_identity,
    .error = op_error,
    .destroy = op_destroy,
};
