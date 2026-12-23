/*
 * mz_vk.c - Vulkan 1.0 offscreen draw backend (bridge-layer asset).
 *
 * See mz_vk.h for the contract.  The loader is resolved dynamically (no link
 * dependency), so the same file builds on Linux/macOS (dlopen) and Windows
 * (LoadLibrary) and can run against a real GPU or Mesa lavapipe.
 *
 * r17: one persistent device, content-keyed caches, one fence per draw.
 *
 *   ctx_init      once   instance, device, queue, command pool, render pass,
 *                        descriptor set layout, pipeline layout, sampler,
 *                        uniform buffer (mapped), fence, descriptor set
 *   shader cache  by FNV-1a of the SPIR-V bytes, so identical programs share
 *                        one VkShaderModule (evictable: modules are only
 *                        needed at pipeline-creation time)
 *   pipe cache    by (VS hash, PS hash, vertex-layout signature, blend state),
 *                        so the draw call never re-compiles a pipeline
 *   target cache  by (width, height), 4 slots LRU -- viewport/scissor are
 *                        dynamic state, so a pipeline is size independent
 *   dyn buffers   ubo / vbo / texture staging / readback grow in place and
 *                        stay mapped across frames
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "mz_vk.h"
#include "mz_perf.h"

#if defined(MZ_VK_LINKED)
/* VK_NO_PROTOTYPES hides every entry point declaration.  In the linked mode
 * (MoltenVK on iOS) vkGetInstanceProcAddr is the one symbol we take directly
 * from the implementation instead of dlopen()ing it. */
extern VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance,
                                                                     const char *pName);
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

/* ------------------------------------------------------------------ */
/* Loader                                                              */
/* ------------------------------------------------------------------ */

#define MZ_VK_FUNCS(X) \
    X(vkCreateInstance) \
    X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkEnumerateDeviceExtensionProperties) \
    X(vkCreateDevice) \
    X(vkDestroyDevice) \
    X(vkDeviceWaitIdle) \
    X(vkGetDeviceQueue) \
    X(vkDestroyInstance) \
    X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) \
    X(vkResetCommandBuffer) \
    X(vkAllocateCommandBuffers) \
    X(vkFreeCommandBuffers) \
    X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) \
    X(vkQueueSubmit) \
    X(vkQueueWaitIdle) \
    X(vkCreateFence) \
    X(vkResetFences) \
    X(vkWaitForFences) \
    X(vkDestroyFence) \
    X(vkCreateImage) \
    X(vkDestroyImage) \
    X(vkGetImageMemoryRequirements) \
    X(vkBindImageMemory) \
    X(vkCreateImageView) \
    X(vkDestroyImageView) \
    X(vkCreateBuffer) \
    X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) \
    X(vkBindBufferMemory) \
    X(vkAllocateMemory) \
    X(vkFreeMemory) \
    X(vkMapMemory) \
    X(vkUnmapMemory) \
    X(vkCreateRenderPass) \
    X(vkDestroyRenderPass) \
    X(vkCreateFramebuffer) \
    X(vkDestroyFramebuffer) \
    X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) \
    X(vkDestroyPipeline) \
    X(vkCreateDescriptorPool) \
    X(vkDestroyDescriptorPool) \
    X(vkResetDescriptorPool) \
    X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) \
    X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) \
    X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdBindVertexBuffers) \
    X(vkCmdSetViewport) \
    X(vkCmdSetScissor) \
    X(vkCmdDraw) \
    X(vkCmdPipelineBarrier) \
    X(vkCmdCopyImageToBuffer) \
    X(vkCmdCopyBufferToImage) \
    X(vkCmdBlitImage) \
    X(vkCmdClearColorImage) \
    X(vkCreateSampler) \
    X(vkDestroySampler) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
    X(vkDestroySurfaceKHR) \
    X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) \
    X(vkQueuePresentKHR)

typedef struct {
#define MZ_VK_DECL(n) PFN_##n n;
    MZ_VK_FUNCS(MZ_VK_DECL)
#undef MZ_VK_DECL
} mz_vk_api_t;

static void *g_lib;
static PFN_vkGetInstanceProcAddr g_gipa;

static int mz_vk_lib_open(void) {
#if defined(MZ_VK_LINKED)
    /* Vulkan implementation linked into the binary (MoltenVK on iOS, where
     * there is no loader library to dlopen): the symbol is already ours. */
    if (!g_gipa) g_gipa = &vkGetInstanceProcAddr;
    return g_gipa != NULL;
#else
    if (g_lib) return 1;
#ifdef _WIN32
    g_lib = (void *)LoadLibraryA("vulkan-1.dll");
#elif defined(__APPLE__)
    g_lib = dlopen("libvulkan.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!g_lib) g_lib = dlopen("libvulkan.1.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!g_lib) g_lib = dlopen("MoltenVK.framework/MoltenVK", RTLD_NOW | RTLD_LOCAL);
#else
    g_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g_lib) g_lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
#endif
    if (!g_lib) return 0;
#ifdef _WIN32
    g_gipa = (PFN_vkGetInstanceProcAddr)(void (*)(void))GetProcAddress((HMODULE)g_lib,
                                                                       "vkGetInstanceProcAddr");
#else
    g_gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vkGetInstanceProcAddr");
#endif
    return g_gipa != NULL;
#endif
}

/* ------------------------------------------------------------------ */
/* Cache sizes                                                         */
/* ------------------------------------------------------------------ */

#define MZ_VK_MAX_SHADERS  64
#define MZ_VK_MAX_PIPES    64
#define MZ_VK_MAX_TARGETS   4
#define MZ_VK_MAX_SAMPLERS 16
#define MZ_VK_MAX_TEX      64   /* cached textures (content-keyed) */
#define MZ_VK_MAX_FRAME_SETS 1024 /* descriptor sets cached per pool */
#define MZ_VK_MAX_DS_CACHE 512  /* (sampler, view) -> descriptor set */
#define MZ_VK_UBO_STRIDE   1536 /* per-draw uniform block (0/256/1024/1280) */
#define MZ_VK_MAX_FRAME_DRAWS 4096 /* UBO arena reserved per frame */
#define MZ_VK_MAX_RETIRED  32   /* buffers kept alive while a frame is in flight */

typedef struct {
    uint64_t key;
    uint32_t len;               /* extra collision guard for shaders */
    VkShaderModule m;
} mz_vk_shader_ent_t;

typedef struct {
    uint64_t key;
    VkPipeline p;
    uint64_t used;
} mz_vk_pipe_ent_t;

typedef struct {
    uint32_t w, h;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkImage depth_img;
    VkDeviceMemory depth_mem;
    VkImageView depth_view;
    VkFramebuffer fb;
    uint64_t used;
} mz_vk_target_t;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *map;
    VkDeviceSize cap;
} mz_vk_dynbuf_t;

typedef struct {
    uint32_t key;               /* filter | addr_u<<8 | addr_v<<16 */
    VkSampler s;
} mz_vk_sampler_ent_t;

/* One cached texture.  Textures are content-keyed (the adapter hands us a key
 * that changes whenever the pixels change), so an entry stays valid across
 * frames and only a key miss records a staging upload. */
typedef struct {
    uint64_t key;
    uint32_t w, h;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    uint64_t used;              /* LRU tick */
    uint64_t used_frame;        /* frame serial that last referenced it */
    int upload;                 /* current frame: needs a stage upload */
    int upload_recorded;        /* current frame: the copy is in the CB */
    VkDeviceSize stage_off;
} mz_vk_tex_t;

/* A buffer replaced while a command buffer that references the old one is
 * still being recorded.  Freed once that submission has completed. */
typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *map;
} mz_vk_retired_t;

/* A descriptor set only depends on (sampler, texture view) pairs once the
 * uniform buffer bindings are dynamic, so one set is kept per combination
 * and reused for every draw that samples those textures with those samplers. */
typedef struct {
    VkSampler s;
    VkImageView v;
    VkSampler s1;
    VkImageView v1;
    VkBuffer ubo;               /* UBO the descriptor set points at */
    VkDescriptorSet ds;
} mz_vk_ds_cache_t;

/* ------------------------------------------------------------------ */
/* Context                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    mz_vk_api_t a;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkPhysicalDeviceMemoryProperties mp;
    VkPhysicalDeviceProperties pdprops;
    int has_m1;                /* VK_KHR_maintenance1 -> negative viewport height */
    int has_sc;                /* VK_KHR_swapchain enabled on the device */
    char devname[256];

    /* per-draw scaffolding: created once */
    VkCommandPool cp;
    VkCommandBuffer cb;
    VkFence fence;
    VkRenderPass rp;            /* CLEAR load op: self-contained draws */
    VkRenderPass rp_load;       /* LOAD load op: batched frame draws */
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkDescriptorPool dp;        /* one set per (sampler, view), kept across frames */
    mz_vk_ds_cache_t ds_cache[MZ_VK_MAX_DS_CACHE];
    uint32_t ds_cache_count;
    int ds_dirty;               /* cached sets must be rebuilt (texture evicted) */
    VkBuffer ds_ubo_buf;        /* UBO handle the cached sets point at */
    VkSampler sampler;
    int rp_open;                /* a render pass is currently recording */
    VkPipeline last_pipe;       /* currently bound graphics pipeline */

    /* growable, permanently mapped host-visible buffers */
    mz_vk_dynbuf_t ubo;
    mz_vk_dynbuf_t vbo;
    mz_vk_dynbuf_t stage;
    mz_vk_dynbuf_t rbuf;
    VkDeviceSize ubo_used, vbo_used, stage_used;
    mz_vk_retired_t retired[MZ_VK_MAX_RETIRED];
    uint32_t retired_count;

    /* texture cache: one image per distinct content key */
    mz_vk_tex_t tex[MZ_VK_MAX_TEX];
    uint32_t tex_count;

    mz_vk_shader_ent_t shaders[MZ_VK_MAX_SHADERS];
    uint32_t shader_rr;
    mz_vk_pipe_ent_t pipes[MZ_VK_MAX_PIPES];
    uint32_t pipe_count;
    mz_vk_target_t targets[MZ_VK_MAX_TARGETS];
    uint32_t target_count;
    mz_vk_sampler_ent_t samplers[MZ_VK_MAX_SAMPLERS];
    uint32_t sampler_count;
    uint64_t tick;

    /* current batched frame (frame_begin .. frame_end) */
    int frame_active;
    int frame_cb_open;          /* command buffer begun, not yet submitted */
    int cb_recording;           /* a command buffer is recording (buffers retire) */
    mz_vk_target_t *frame_tgt;
    uint32_t frame_w, frame_h;
    uint64_t frame_id;          /* serial; guards texture eviction */
    uint32_t frame_sets;        /* descriptor sets allocated this frame */

    /* optional window presentation (VK_KHR_surface + VK_KHR_swapchain).
     * When `sc` is non-NULL the finished frame is blitted into the acquired
     * swapchain image and presented instead of being read back to the CPU. */
    VkSurfaceKHR surf;         /* owned by the context once set */
    VkSwapchainKHR sc;
    VkFormat sc_fmt;
    VkExtent2D sc_ext;
    uint32_t sc_count;
    VkImage *sc_imgs;
    VkFence sc_fence;          /* acquire fence; the queue is idle between ops */
    int sc_readback;           /* swapchain has TRANSFER_SRC (dump requested) */
    int sc_dumped;
} mz_vk_ctx_t;

static mz_vk_ctx_t g_ctx;
/* Counters live outside the context so they survive teardown/rebuild. */
static mz_vk_stats_t g_st;
static int g_state;                  /* 0 = never tried, 1 = ready, -1 = failed */
static char g_fail[256];
static char g_last_dev[256] = "?";
static int g_last_flipped;

int mz_vk_ready(void) { return g_state == 1; }
const char *mz_vk_last_device(void) { return g_last_dev; }
int mz_vk_last_flipped(void) { return g_last_flipped; }

void mz_vk_get_stats(mz_vk_stats_t *out) {
    if (out) *out = g_st;
}

void mz_vk_reset_stats(void) { memset(&g_st, 0, sizeof g_st); }

static uint32_t pick_mem(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits,
                         VkMemoryPropertyFlags want) {
    uint32_t i;
    for (i = 0; i < mp->memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

/* Non-zero 64-bit mix (never returns 0, which is our "empty slot" marker). */
static uint64_t key_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h *= 1099511628211ULL;
    return h ? h : 1;
}

static uint64_t layout_sig(const mz_sg_layout_t *L) {
    uint64_t h = 1469598103934665603ULL;
    uint32_t i;
    h = key_mix(h, L->attr_count);
    h = key_mix(h, (uint64_t)L->stride[0]);
    h = key_mix(h, (uint64_t)L->transformed);
    for (i = 0; i < L->attr_count; ++i) {
        h = key_mix(h, L->attr[i].reg);
        h = key_mix(h, L->attr[i].type);
        h = key_mix(h, L->attr[i].offset);
        h = key_mix(h, L->attr[i].stream);
    }
    return h;
}

/* ------------------------------------------------------------------ */
/* Buffers                                                             */
/* ------------------------------------------------------------------ */

static void dynbuf_destroy(mz_vk_ctx_t *c, mz_vk_dynbuf_t *b) {
    mz_vk_api_t *a = &c->a;
    if (b->map) { a->vkUnmapMemory(c->dev, b->mem); b->map = NULL; }
    if (b->buf) a->vkDestroyBuffer(c->dev, b->buf, NULL);
    if (b->mem) a->vkFreeMemory(c->dev, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

/* Free buffers that were replaced while a command buffer still referenced
 * them.  Only safe once that submission has completed (the queue is idle). */
static void retired_free_all(mz_vk_ctx_t *c) {
    mz_vk_api_t *a = &c->a;
    uint32_t i;
    for (i = 0; i < c->retired_count; ++i) {
        mz_vk_retired_t *r = &c->retired[i];
        if (r->map) a->vkUnmapMemory(c->dev, r->mem);
        if (r->buf) a->vkDestroyBuffer(c->dev, r->buf, NULL);
        if (r->mem) a->vkFreeMemory(c->dev, r->mem, NULL);
    }
    c->retired_count = 0;
}

/* Detach the old backing store of *b.  While a command buffer is being
 * recorded its already-recorded commands name the old VkBuffer, so the
 * buffer/memory must stay alive until that submission has finished. */
static int dynbuf_retire(mz_vk_ctx_t *c, mz_vk_dynbuf_t *b) {
    if (!b->buf) return 0;
    if (!c->cb_recording) { dynbuf_destroy(c, b); return 0; }
    if (c->retired_count >= MZ_VK_MAX_RETIRED) return -1;
    c->retired[c->retired_count].buf = b->buf;
    c->retired[c->retired_count].mem = b->mem;
    c->retired[c->retired_count].map = b->map;
    ++c->retired_count;
    memset(b, 0, sizeof *b);
    return 0;
}

/* Grow (never shrink) a host-visible, permanently mapped buffer.  Returns 0
 * when *b can hold `need` bytes and b->map points at the mapping. */
static int dynbuf_ensure(mz_vk_ctx_t *c, mz_vk_dynbuf_t *b, VkDeviceSize need,
                         VkBufferUsageFlags usage, char *err, size_t errlen) {
    mz_vk_api_t *a = &c->a;
    VkBufferCreateInfo bi;
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai;
    VkDeviceSize size;
    uint32_t t;
    void *p = NULL;

    if (b->buf && b->cap >= need) return 0;
    if (need < 256) need = 256;
    /* While a command buffer is recording, a grow retires the old buffer
     * instead of destroying it; grow geometrically so that does not happen
     * repeatedly within one frame. */
    size = c->cb_recording ? need * 2 : need + need / 4;
    if (dynbuf_retire(c, b) != 0) {
        snprintf(err, errlen, "too many buffer replacements in one frame");
        return -1;
    }

    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (a->vkCreateBuffer(c->dev, &bi, NULL, &b->buf) != VK_SUCCESS) {
        snprintf(err, errlen, "vkCreateBuffer failed (%llu bytes)",
                 (unsigned long long)size);
        return -1;
    }
    a->vkGetBufferMemoryRequirements(c->dev, b->buf, &mr);
    t = pick_mem(&c->mp, mr.memoryTypeBits,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t == UINT32_MAX) {
        snprintf(err, errlen, "no host-visible coherent memory for buffer");
        dynbuf_destroy(c, b);
        return -1;
    }
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = t;
    if (a->vkAllocateMemory(c->dev, &ai, NULL, &b->mem) != VK_SUCCESS) {
        snprintf(err, errlen, "vkAllocateMemory failed");
        dynbuf_destroy(c, b);
        return -1;
    }
    if (a->vkBindBufferMemory(c->dev, b->buf, b->mem, 0) != VK_SUCCESS) {
        snprintf(err, errlen, "vkBindBufferMemory failed");
        dynbuf_destroy(c, b);
        return -1;
    }
    if (a->vkMapMemory(c->dev, b->mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) {
        snprintf(err, errlen, "vkMapMemory failed");
        dynbuf_destroy(c, b);
        return -1;
    }
    b->map = (uint8_t *)p;
    b->cap = size;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Init / teardown                                                     */
/* ------------------------------------------------------------------ */

static void ctx_destroy(mz_vk_ctx_t *c);

static int ctx_init(mz_vk_ctx_t *c, char *err, size_t errlen) {
    VkApplicationInfo app;
    VkInstanceCreateInfo ici;
    VkResult r;
    uint32_t ndev = 0, i;

    memset(c, 0, sizeof *c);
    if (!mz_vk_lib_open()) {
        snprintf(err, errlen, "cannot load Vulkan loader (vulkan-1.dll / libvulkan.so.1)");
        return -1;
    }
    c->a.vkCreateInstance = (PFN_vkCreateInstance)g_gipa(NULL, "vkCreateInstance");
    if (!c->a.vkCreateInstance) {
        snprintf(err, errlen, "vkGetInstanceProcAddr has no vkCreateInstance");
        return -1;
    }

    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "montezuma-vk";
    app.apiVersion = VK_API_VERSION_1_0;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    /* Presentation is optional, but the surface extensions must be enabled at
     * instance creation if a surface is ever attached.  Enable whichever of
     * the Vulkan 1.0 surface extensions the loader offers (harmless extras:
     * headless is only present on software stacks and used for tests). */
    uint32_t nu = 0;
    {
        PFN_vkEnumerateInstanceExtensionProperties pEnum =
            (PFN_vkEnumerateInstanceExtensionProperties)g_gipa(NULL, "vkEnumerateInstanceExtensionProperties");
        static const char *const cand[] = {
            "VK_KHR_surface", "VK_KHR_xlib_surface", "VK_KHR_xcb_surface",
            "VK_KHR_wayland_surface", "VK_KHR_win32_surface",
            "VK_KHR_android_surface", "VK_EXT_metal_surface",
            "VK_EXT_headless_surface"
        };
        const char *use[9];
        uint32_t j;
        if (pEnum) {
            uint32_t ne = 0;
            VkExtensionProperties *ep;
            pEnum(NULL, &ne, NULL);
            ep = (VkExtensionProperties *)calloc(ne ? ne : 1, sizeof *ep);
            if (ep) {
                pEnum(NULL, &ne, ep);
                for (j = 0; j < (uint32_t)(sizeof cand / sizeof cand[0]) && nu < 6; ++j) {
                    uint32_t k;
                    for (k = 0; k < ne; ++k)
                        if (strcmp(ep[k].extensionName, cand[j]) == 0) { use[nu++] = cand[j]; break; }
                }
                free(ep);
            }
        }
        ici.enabledExtensionCount = nu;
        ici.ppEnabledExtensionNames = nu ? use : NULL;
    }
    r = c->a.vkCreateInstance(&ici, NULL, &c->inst);
    if (r != VK_SUCCESS && nu) {
        /* Some loaders advertise surface extensions that the installed ICD
         * does not implement (observed on arm64 Linux: SDL reports
         * "Installed Vulkan doesn't implement the VK_KHR_surface extension"
         * and vkCreateInstance returns -9).  Offscreen rendering needs no
         * surface at all, so retry with a core-only instance before giving
         * up and dropping to the CPU rasteriser. */
        ici.enabledExtensionCount = 0;
        ici.ppEnabledExtensionNames = NULL;
        r = c->a.vkCreateInstance(&ici, NULL, &c->inst);
    }
    if (r != VK_SUCCESS) {
        snprintf(err, errlen, "vkCreateInstance failed (%d)", (int)r);
        return -1;
    }

    {
        mz_vk_api_t *a = &c->a;
        VkInstance inst = c->inst;
#define MZ_VK_LOAD(n) a->n = (PFN_##n)g_gipa(inst, #n);
        MZ_VK_FUNCS(MZ_VK_LOAD)
#undef MZ_VK_LOAD
    }
    if (!c->a.vkEnumeratePhysicalDevices || !c->a.vkCreateDevice ||
        !c->a.vkGetDeviceQueue || !c->a.vkCmdDraw || !c->a.vkCmdSetViewport) {
        snprintf(err, errlen, "Vulkan loader returned incomplete core entry points");
        return -1;
    }

    r = c->a.vkEnumeratePhysicalDevices(c->inst, &ndev, NULL);
    if (r != VK_SUCCESS || ndev == 0) {
        snprintf(err, errlen, "no Vulkan physical devices (%d)", (int)r);
        return -1;
    }
    {
        VkPhysicalDevice *devs = (VkPhysicalDevice *)calloc(ndev, sizeof *devs);
        const char *env = getenv("MZ_VK_DEVICE");
        uint32_t want = UINT32_MAX;
        if (env && *env) {
            int v = atoi(env);
            if (v >= 0 && (uint32_t)v < ndev) want = (uint32_t)v;
        }
        if (!devs) {
            snprintf(err, errlen, "out of memory enumerating devices");
            return -1;
        }
        c->a.vkEnumeratePhysicalDevices(c->inst, &ndev, devs);
        for (i = 0; i < ndev; ++i) {
            uint32_t nqf = 0, q;
            VkQueueFamilyProperties *qf;
            int found = 0;
            if (want != UINT32_MAX && i != want) continue;
            c->a.vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nqf, NULL);
            qf = (VkQueueFamilyProperties *)calloc(nqf ? nqf : 1, sizeof *qf);
            if (!qf) continue;
            c->a.vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nqf, qf);
            for (q = 0; q < nqf; ++q) {
                if (qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                    c->pd = devs[i];
                    c->qfam = q;
                    found = 1;
                    break;
                }
            }
            free(qf);
            if (found) break;
        }
        free(devs);
        if (!c->pd) {
            snprintf(err, errlen, "no Vulkan device with a graphics queue");
            return -1;
        }
    }

    c->a.vkGetPhysicalDeviceProperties(c->pd, &c->pdprops);
    c->a.vkGetPhysicalDeviceMemoryProperties(c->pd, &c->mp);
    snprintf(c->devname, sizeof c->devname, "%s", c->pdprops.deviceName);
    /* Print the physical device once: deviceType=CPU means a software
     * rasteriser (llvmpipe/lavapipe/SwiftShader), which is the single most
     * common cause of very low frame rates on arm64 boards. */
    {
        static const char *dt[] = {"OTHER", "INTEGRATED_GPU", "DISCRETE_GPU",
                                   "VIRTUAL_GPU", "CPU"};
        uint32_t t = c->pdprops.deviceType;
        fprintf(stderr, "[vk] device: %s | type=%s | api=%u.%u.%u\n",
                c->devname, t < sizeof dt / sizeof dt[0] ? dt[t] : "?",
                (unsigned)VK_VERSION_MAJOR(c->pdprops.apiVersion),
                (unsigned)VK_VERSION_MINOR(c->pdprops.apiVersion),
                (unsigned)VK_VERSION_PATCH(c->pdprops.apiVersion));
    }

    {
        uint32_t ne = 0, k;
        VkExtensionProperties *ex;
        c->a.vkEnumerateDeviceExtensionProperties(c->pd, NULL, &ne, NULL);
        ex = (VkExtensionProperties *)calloc(ne ? ne : 1, sizeof *ex);
        if (ex) {
            c->a.vkEnumerateDeviceExtensionProperties(c->pd, NULL, &ne, ex);
            for (k = 0; k < ne; ++k) {
                if (strcmp(ex[k].extensionName, "VK_KHR_maintenance1") == 0) c->has_m1 = 1;
                else if (strcmp(ex[k].extensionName, "VK_KHR_swapchain") == 0) c->has_sc = 1;
            }
            free(ex);
        }
        /* MZ_VK_NO_M1=1 forces the positive-viewport path so the readback row
         * flip can be tested on devices that do support negative height. */
        {
            const char *nm1 = getenv("MZ_VK_NO_M1");
            if (nm1 && *nm1 && *nm1 != '0') c->has_m1 = 0;
        }
    }

    {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci;
        VkDeviceCreateInfo dci;
        const char *exts[2];
        uint32_t next = 0;
        memset(&qci, 0, sizeof qci);
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = c->qfam;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        if (c->has_m1) exts[next++] = "VK_KHR_maintenance1";
        if (c->has_sc) exts[next++] = "VK_KHR_swapchain";
        memset(&dci, 0, sizeof dci);
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = next;
        dci.ppEnabledExtensionNames = next ? exts : NULL;
        r = c->a.vkCreateDevice(c->pd, &dci, NULL, &c->dev);
        if (r != VK_SUCCESS) {
            snprintf(err, errlen, "vkCreateDevice failed (%d)", (int)r);
            return -1;
        }
    }
    c->a.vkGetDeviceQueue(c->dev, c->qfam, 0, &c->queue);

#define VKFAIL(msg) do { snprintf(err, errlen, "%s", msg); return -1; } while (0)

    /* ---- command pool (resettable buffer) + fence ---- */
    {
        VkCommandPoolCreateInfo pci;
        VkCommandBufferAllocateInfo ai;
        VkFenceCreateInfo fi;
        memset(&pci, 0, sizeof pci);
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.queueFamilyIndex = c->qfam;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (c->a.vkCreateCommandPool(c->dev, &pci, NULL, &c->cp) != VK_SUCCESS)
            VKFAIL("vkCreateCommandPool failed");
        memset(&ai, 0, sizeof ai);
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = c->cp;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (c->a.vkAllocateCommandBuffers(c->dev, &ai, &c->cb) != VK_SUCCESS)
            VKFAIL("vkAllocateCommandBuffers failed");
        memset(&fi, 0, sizeof fi);
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (c->a.vkCreateFence(c->dev, &fi, NULL, &c->fence) != VK_SUCCESS)
            VKFAIL("vkCreateFence failed");
    }

    /* ---- render pass: clear colour + depth, store, hand over as TRANSFER_SRC ----
     * D3D8's ZENABLE / ZWRITEENABLE / ZFUNC order VSF layers (Shop over Quest,
     * dialogs over the board HUD), so every render target carries a D16 depth
     * attachment alongside its RGBA8 colour attachment. */
    {
        VkAttachmentDescription att[2];
        VkAttachmentReference ref[2];
        VkSubpassDescription sp;
        VkSubpassDependency dep;
        VkRenderPassCreateInfo rpci;

        memset(att, 0, sizeof att);
        att[0].format = VK_FORMAT_R8G8B8A8_UNORM;
        att[0].samples = VK_SAMPLE_COUNT_1_BIT;
        att[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        att[1].format = VK_FORMAT_D16_UNORM;
        att[1].samples = VK_SAMPLE_COUNT_1_BIT;
        att[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        ref[0].attachment = 0;
        ref[0].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ref[1].attachment = 1;
        ref[1].layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        memset(&sp, 0, sizeof sp);
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sp.colorAttachmentCount = 1;
        sp.pColorAttachments = &ref[0];
        sp.pDepthStencilAttachment = &ref[1];

        memset(&dep, 0, sizeof dep);
        dep.srcSubpass = 0;
        dep.dstSubpass = VK_SUBPASS_EXTERNAL;
        dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
        dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

        memset(&rpci, 0, sizeof rpci);
        rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpci.attachmentCount = 2;
        rpci.pAttachments = att;
        rpci.subpassCount = 1;
        rpci.pSubpasses = &sp;
        rpci.dependencyCount = 1;
        rpci.pDependencies = &dep;
        if (c->a.vkCreateRenderPass(c->dev, &rpci, NULL, &c->rp) != VK_SUCCESS)
            VKFAIL("vkCreateRenderPass failed");

        /* Same attachment/subpass shape (pipelines stay compatible), but LOAD
         * instead of CLEAR: the target already holds this frame's triangles. */
        att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[0].initialLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        att[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        rpci.pAttachments = att;
        if (c->a.vkCreateRenderPass(c->dev, &rpci, NULL, &c->rp_load) != VK_SUCCESS)
            VKFAIL("vkCreateRenderPass (load) failed");
    }

    /* ---- descriptor set layout: 0..3 UBO, 4..5 sampler (stage 0, stage 1) ---- */
    {
        VkDescriptorSetLayoutBinding b[6];
        VkDescriptorSetLayoutCreateInfo lci;
        memset(b, 0, sizeof b);
        for (i = 0; i < 6; ++i) {
            b[i].binding = i;
            b[i].descriptorCount = 1;
            if (i < 4) {
                b[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                b[i].stageFlags = i < 2 ? VK_SHADER_STAGE_VERTEX_BIT
                                        : VK_SHADER_STAGE_FRAGMENT_BIT;
            } else {
                b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            }
        }
        memset(&lci, 0, sizeof lci);
        lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        lci.bindingCount = 6;
        lci.pBindings = b;
        if (c->a.vkCreateDescriptorSetLayout(c->dev, &lci, NULL, &c->dsl) != VK_SUCCESS)
            VKFAIL("vkCreateDescriptorSetLayout failed");
    }
    {
        VkPipelineLayoutCreateInfo pli;
        memset(&pli, 0, sizeof pli);
        pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &c->dsl;
        if (c->a.vkCreatePipelineLayout(c->dev, &pli, NULL, &c->pl) != VK_SUCCESS)
            VKFAIL("vkCreatePipelineLayout failed");
    }

    /* ---- sampler (NEAREST + clamp; tss-driven filtering is later work) ---- */
    {
        VkSamplerCreateInfo si;
        memset(&si, 0, sizeof si);
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = VK_FILTER_NEAREST;
        si.minFilter = VK_FILTER_NEAREST;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = 0.0f;
        if (c->a.vkCreateSampler(c->dev, &si, NULL, &c->sampler) != VK_SUCCESS)
            VKFAIL("vkCreateSampler failed");
    }

    /* ---- descriptor pool: one set per draw, reset every frame ---- */
    {
        VkDescriptorPoolSize sizes[2];
        VkDescriptorPoolCreateInfo dpi;
        sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        sizes[0].descriptorCount = 4 * MZ_VK_MAX_FRAME_SETS;
        sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        sizes[1].descriptorCount = 2 * MZ_VK_MAX_FRAME_SETS;
        memset(&dpi, 0, sizeof dpi);
        dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpi.maxSets = MZ_VK_MAX_FRAME_SETS;
        dpi.poolSizeCount = 2;
        dpi.pPoolSizes = sizes;
        if (c->a.vkCreateDescriptorPool(c->dev, &dpi, NULL, &c->dp) != VK_SUCCESS)
            VKFAIL("vkCreateDescriptorPool failed");
        if (!c->a.vkResetDescriptorPool)
            VKFAIL("vkResetDescriptorPool missing from loader");
    }

    /* ---- uniform buffer: four blocks per draw at 0 / 256 / 1024 / 1280 ---- */
    if (dynbuf_ensure(c, &c->ubo, (VkDeviceSize)MZ_VK_UBO_STRIDE * 64,
                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err, errlen) != 0)
        return -1;

    snprintf(g_last_dev, sizeof g_last_dev, "%s", c->devname);
    ++g_st.ctx_inits;
    return 0;
#undef VKFAIL
}

static void ctx_destroy(mz_vk_ctx_t *c) {
    mz_vk_api_t *a = &c->a;
    uint32_t i;
    if (!c->dev) {
        if (c->inst && a->vkDestroyInstance) a->vkDestroyInstance(c->inst, NULL);
        memset(c, 0, sizeof *c);
        return;
    }
    a->vkDeviceWaitIdle(c->dev);
    for (i = 0; i < MZ_VK_MAX_SHADERS; ++i)
        if (c->shaders[i].m) a->vkDestroyShaderModule(c->dev, c->shaders[i].m, NULL);
    for (i = 0; i < c->sampler_count; ++i)
        if (c->samplers[i].s) a->vkDestroySampler(c->dev, c->samplers[i].s, NULL);
    for (i = 0; i < c->pipe_count; ++i)
        if (c->pipes[i].p) a->vkDestroyPipeline(c->dev, c->pipes[i].p, NULL);
    for (i = 0; i < c->target_count; ++i) {
        if (c->targets[i].fb) a->vkDestroyFramebuffer(c->dev, c->targets[i].fb, NULL);
        if (c->targets[i].view) a->vkDestroyImageView(c->dev, c->targets[i].view, NULL);
        if (c->targets[i].img) a->vkDestroyImage(c->dev, c->targets[i].img, NULL);
        if (c->targets[i].mem) a->vkFreeMemory(c->dev, c->targets[i].mem, NULL);
        if (c->targets[i].depth_view) a->vkDestroyImageView(c->dev, c->targets[i].depth_view, NULL);
        if (c->targets[i].depth_img) a->vkDestroyImage(c->dev, c->targets[i].depth_img, NULL);
        if (c->targets[i].depth_mem) a->vkFreeMemory(c->dev, c->targets[i].depth_mem, NULL);
    }
    retired_free_all(c);
    for (i = 0; i < MZ_VK_MAX_TEX; ++i) {
        mz_vk_tex_t *t = &c->tex[i];
        if (t->view) a->vkDestroyImageView(c->dev, t->view, NULL);
        if (t->img) a->vkDestroyImage(c->dev, t->img, NULL);
        if (t->mem) a->vkFreeMemory(c->dev, t->mem, NULL);
    }
    dynbuf_destroy(c, &c->rbuf);
    dynbuf_destroy(c, &c->stage);
    dynbuf_destroy(c, &c->vbo);
    dynbuf_destroy(c, &c->ubo);
    if (c->sampler) a->vkDestroySampler(c->dev, c->sampler, NULL);
    if (c->dp) a->vkDestroyDescriptorPool(c->dev, c->dp, NULL);
    if (c->pl) a->vkDestroyPipelineLayout(c->dev, c->pl, NULL);
    if (c->dsl) a->vkDestroyDescriptorSetLayout(c->dev, c->dsl, NULL);
    if (c->rp_load) a->vkDestroyRenderPass(c->dev, c->rp_load, NULL);
    if (c->rp) a->vkDestroyRenderPass(c->dev, c->rp, NULL);
    if (c->cp) a->vkDestroyCommandPool(c->dev, c->cp, NULL);
    if (c->fence) a->vkDestroyFence(c->dev, c->fence, NULL);
    if (c->sc_fence) a->vkDestroyFence(c->dev, c->sc_fence, NULL);
    if (c->sc && a->vkDestroySwapchainKHR) a->vkDestroySwapchainKHR(c->dev, c->sc, NULL);
    free(c->sc_imgs);
    if (c->surf && a->vkDestroySurfaceKHR) a->vkDestroySurfaceKHR(c->inst, c->surf, NULL);
    a->vkDestroyDevice(c->dev, NULL);
    if (c->inst) a->vkDestroyInstance(c->inst, NULL);
    memset(c, 0, sizeof *c);
}

int mz_vk_init(char *err, size_t errlen) {
    char local[256];
    char *e = err ? err : local;
    size_t n = err ? errlen : sizeof local;
    if (g_state == 1) return 0;
    if (ctx_init(&g_ctx, e, n) != 0) {
        /* release whatever was created before the failure (instance, device,
         * half-built caches); ctx_destroy handles every partial state */
        ctx_destroy(&g_ctx);
        snprintf(g_fail, sizeof g_fail, "%s", e);
        g_state = -1;
        return -1;
    }
    g_state = 1;
    return 0;
}

void mz_vk_shutdown(void) {
    ctx_destroy(&g_ctx);
    g_state = 0;
    g_fail[0] = 0;
    snprintf(g_last_dev, sizeof g_last_dev, "?");
    g_last_flipped = 0;
}

/* ------------------------------------------------------------------ */
/* Cached objects                                                      */
/* ------------------------------------------------------------------ */

/* Sampler state is descriptor state, not pipeline state, so it does not enter
 * the pipeline key.  Key 0 is the context's default NEAREST/clamp sampler;
 * other combinations are created once and kept for the device lifetime. */
static VkSampler sampler_get(mz_vk_ctx_t *c, uint8_t filter, uint8_t addr_u,
                             uint8_t addr_v, const char **err) {
    uint32_t key = (uint32_t)filter |
                   ((uint32_t)addr_u << 8) |
                   ((uint32_t)addr_v << 16);
    VkSamplerCreateInfo si;
    VkSampler s;
    uint32_t i;

    if (key == 0) return c->sampler;
    for (i = 0; i < c->sampler_count; ++i)
        if (c->samplers[i].key == key) return c->samplers[i].s;
    if (c->sampler_count >= MZ_VK_MAX_SAMPLERS) {
        *err = "sampler cache full";
        return VK_NULL_HANDLE;
    }

    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = addr_u == 1 ? VK_SAMPLER_ADDRESS_MODE_REPEAT
                    : addr_u == 2 ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
                                  : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeV = addr_v == 1 ? VK_SAMPLER_ADDRESS_MODE_REPEAT
                    : addr_v == 2 ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
                                  : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    if (c->a.vkCreateSampler(c->dev, &si, NULL, &s) != VK_SUCCESS) {
        *err = "vkCreateSampler failed";
        return VK_NULL_HANDLE;
    }
    c->samplers[c->sampler_count].key = key;
    c->samplers[c->sampler_count].s = s;
    ++c->sampler_count;
    return s;
}

static VkShaderModule shader_get(mz_vk_ctx_t *c, const uint8_t *spv, size_t len,
                                 const char **err) {
    uint64_t key = mz_sg_code_key(spv, (uint32_t)len);
    VkShaderModuleCreateInfo smi;
    uint32_t i, slot;
    VkShaderModule m;

    for (i = 0; i < MZ_VK_MAX_SHADERS; ++i) {
        if (c->shaders[i].m && c->shaders[i].key == key && c->shaders[i].len == (uint32_t)len) {
            ++g_st.shader_hits;
            return c->shaders[i].m;
        }
    }
    memset(&smi, 0, sizeof smi);
    smi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smi.codeSize = len;
    smi.pCode = (const uint32_t *)spv;
    if (c->a.vkCreateShaderModule(c->dev, &smi, NULL, &m) != VK_SUCCESS) {
        *err = "vkCreateShaderModule failed";
        return VK_NULL_HANDLE;
    }
    ++g_st.shaders_created;

    /* modules are only needed while a pipeline is created, so a full table
     * can drop the oldest slot without invalidating anything already built */
    slot = UINT32_MAX;
    for (i = 0; i < MZ_VK_MAX_SHADERS; ++i)
        if (!c->shaders[i].m) { slot = i; break; }
    if (slot == UINT32_MAX) {
        slot = c->shader_rr;
        c->shader_rr = (c->shader_rr + 1) % MZ_VK_MAX_SHADERS;
        c->a.vkDestroyShaderModule(c->dev, c->shaders[slot].m, NULL);
    }
    c->shaders[slot].key = key;
    c->shaders[slot].len = (uint32_t)len;
    c->shaders[slot].m = m;
    return m;
}

static mz_vk_target_t *target_get(mz_vk_ctx_t *c, uint32_t w, uint32_t h,
                                 const char **err) {
    mz_vk_api_t *a = &c->a;
    mz_vk_target_t *t = NULL;
    uint32_t i, victim = 0;
    VkImageCreateInfo ii;
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai;
    VkImageViewCreateInfo iv;
    VkFramebufferCreateInfo fbi;
    uint32_t mt;

    for (i = 0; i < c->target_count; ++i) {
        if (c->targets[i].w == w && c->targets[i].h == h) {
            t = &c->targets[i];
            t->used = ++c->tick;
            ++g_st.target_hits;
            return t;
        }
    }

    if (c->target_count < MZ_VK_MAX_TARGETS) {
        t = &c->targets[c->target_count++];
    } else {
        for (i = 1; i < c->target_count; ++i)
            if (c->targets[i].used < c->targets[victim].used) victim = i;
        t = &c->targets[victim];
        if (t->fb) a->vkDestroyFramebuffer(c->dev, t->fb, NULL);
        if (t->view) a->vkDestroyImageView(c->dev, t->view, NULL);
        if (t->img) a->vkDestroyImage(c->dev, t->img, NULL);
        if (t->mem) a->vkFreeMemory(c->dev, t->mem, NULL);
        if (t->depth_view) a->vkDestroyImageView(c->dev, t->depth_view, NULL);
        if (t->depth_img) a->vkDestroyImage(c->dev, t->depth_img, NULL);
        if (t->depth_mem) a->vkFreeMemory(c->dev, t->depth_mem, NULL);
        memset(t, 0, sizeof *t);
    }

    memset(&ii, 0, sizeof ii);
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent.width = w;
    ii.extent.height = h;
    ii.extent.depth = 1;
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (a->vkCreateImage(c->dev, &ii, NULL, &t->img) != VK_SUCCESS) {
        *err = "vkCreateImage (render target) failed";
        memset(t, 0, sizeof *t);
        return NULL;
    }
    a->vkGetImageMemoryRequirements(c->dev, t->img, &mr);
    mt = pick_mem(&c->mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        *err = "no DEVICE_LOCAL memory for render target";
        return NULL;
    }
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mt;
    if (a->vkAllocateMemory(c->dev, &ai, NULL, &t->mem) != VK_SUCCESS) {
        *err = "vkAllocateMemory (render target) failed";
        return NULL;
    }
    if (a->vkBindImageMemory(c->dev, t->img, t->mem, 0) != VK_SUCCESS) {
        *err = "vkBindImageMemory (render target) failed";
        return NULL;
    }
    memset(&iv, 0, sizeof iv);
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = t->img;
    iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv.format = VK_FORMAT_R8G8B8A8_UNORM;
    iv.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    iv.subresourceRange.levelCount = 1;
    iv.subresourceRange.layerCount = 1;
    if (a->vkCreateImageView(c->dev, &iv, NULL, &t->view) != VK_SUCCESS) {
        *err = "vkCreateImageView (render target) failed";
        return NULL;
    }
    /* Matching D16 depth attachment for D3D8 ZENABLE / ZFUNC layer ordering. */
    ii.format = VK_FORMAT_D16_UNORM;
    ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (a->vkCreateImage(c->dev, &ii, NULL, &t->depth_img) != VK_SUCCESS) {
        *err = "vkCreateImage (depth target) failed";
        return NULL;
    }
    a->vkGetImageMemoryRequirements(c->dev, t->depth_img, &mr);
    mt = pick_mem(&c->mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        *err = "no DEVICE_LOCAL memory for depth target";
        return NULL;
    }
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mt;
    if (a->vkAllocateMemory(c->dev, &ai, NULL, &t->depth_mem) != VK_SUCCESS) {
        *err = "vkAllocateMemory (depth target) failed";
        return NULL;
    }
    if (a->vkBindImageMemory(c->dev, t->depth_img, t->depth_mem, 0) != VK_SUCCESS) {
        *err = "vkBindImageMemory (depth target) failed";
        return NULL;
    }
    iv.image = t->depth_img;
    iv.format = VK_FORMAT_D16_UNORM;
    iv.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (a->vkCreateImageView(c->dev, &iv, NULL, &t->depth_view) != VK_SUCCESS) {
        *err = "vkCreateImageView (depth target) failed";
        return NULL;
    }
    {
        VkImageView atts[2] = { t->view, t->depth_view };
        memset(&fbi, 0, sizeof fbi);
        fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbi.renderPass = c->rp;
        fbi.attachmentCount = 2;
        fbi.pAttachments = atts;
        fbi.width = w;
        fbi.height = h;
        fbi.layers = 1;
        if (a->vkCreateFramebuffer(c->dev, &fbi, NULL, &t->fb) != VK_SUCCESS) {
            *err = "vkCreateFramebuffer failed";
            return NULL;
        }
    }
    t->w = w;
    t->h = h;
    t->used = ++c->tick;
    ++g_st.targets_created;
    return t;
}

static VkPipeline pipe_get(mz_vk_ctx_t *c, const mz_vk_draw_t *d, uint64_t key,
                           const char **err) {
    mz_vk_api_t *a = &c->a;
    VkPipelineShaderStageCreateInfo stages[2];
    VkVertexInputBindingDescription vbind;
    VkVertexInputAttributeDescription vattr[16];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vps;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkPipelineDepthStencilStateCreateInfo dss;
    VkPipelineDynamicStateCreateInfo dyn;
    VkGraphicsPipelineCreateInfo gpci;
    VkDynamicState dynstates[2];
    VkShaderModule vsm, psm;
    uint32_t i;
    mz_vk_pipe_ent_t *e = NULL;

    for (i = 0; i < c->pipe_count; ++i) {
        if (c->pipes[i].key == key) {
            c->pipes[i].used = ++c->tick;
            ++g_st.pipeline_hits;
            return c->pipes[i].p;
        }
    }

    vsm = shader_get(c, d->vs_spv, d->vs_spv_len, err);
    if (!vsm) return VK_NULL_HANDLE;
    psm = shader_get(c, d->ps_spv, d->ps_spv_len, err);
    if (!psm) return VK_NULL_HANDLE;

    memset(stages, 0, sizeof stages);
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vsm;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = psm;
    stages[1].pName = "main";

    memset(&vbind, 0, sizeof vbind);
    vbind.binding = 0;
    vbind.stride = d->vert_stride;
    vbind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    memset(vattr, 0, sizeof vattr);
    for (i = 0; i < d->layout->attr_count; ++i) {
        VkFormat f;
        switch (d->layout->attr[i].type) {
        case 0: f = VK_FORMAT_R32_SFLOAT; break;              /* FLOAT1 */
        case 1: f = VK_FORMAT_R32G32_SFLOAT; break;           /* FLOAT2 */
        case 2: f = VK_FORMAT_R32G32B32_SFLOAT; break;        /* FLOAT3 */
        case 3: f = VK_FORMAT_R32G32B32A32_SFLOAT; break;     /* FLOAT4 */
        case 4: f = VK_FORMAT_R8G8B8A8_UNORM; break;          /* D3DCOLOR */
        default: f = VK_FORMAT_UNDEFINED; break;
        }
        if (f == VK_FORMAT_UNDEFINED) {
            *err = "unsupported D3D decl type";
            return VK_NULL_HANDLE;
        }
        vattr[i].location = d->layout->attr[i].reg;
        vattr[i].binding = 0;
        vattr[i].format = f;
        vattr[i].offset = d->layout->attr[i].offset;
    }

    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vbind;
    vi.vertexAttributeDescriptionCount = d->layout->attr_count;
    vi.pVertexAttributeDescriptions = vattr;

    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    /* viewport + scissor are dynamic: one pipeline serves every target size,
     * and the Y flip stays a per-draw decision (see mz_vk_offscreen). */
    memset(&vps, 0, sizeof vps);
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1;
    vps.scissorCount = 1;

    dynstates[0] = VK_DYNAMIC_STATE_VIEWPORT;
    dynstates[1] = VK_DYNAMIC_STATE_SCISSOR;
    memset(&dyn, 0, sizeof dyn);
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dynstates;

    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    memset(&cba, 0, sizeof cba);
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    cba.blendEnable = VK_FALSE;
    if (d->pipe && d->pipe->blend_enable) {
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = (VkBlendFactor)d->pipe->src_blend;
        cba.dstColorBlendFactor = (VkBlendFactor)d->pipe->dst_blend;
        cba.colorBlendOp = VK_BLEND_OP_ADD;
        cba.srcAlphaBlendFactor = (VkBlendFactor)d->pipe->src_blend;
        cba.dstAlphaBlendFactor = (VkBlendFactor)d->pipe->dst_blend;
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
    }

    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    memset(&dss, 0, sizeof dss);
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    if (d->pipe) {
        dss.depthTestEnable = d->pipe->depth_test ? VK_TRUE : VK_FALSE;
        dss.depthWriteEnable = d->pipe->depth_write ? VK_TRUE : VK_FALSE;
        dss.depthCompareOp = (VkCompareOp)d->pipe->depth_compare;
    } else {
        dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    }
    dss.depthBoundsTestEnable = VK_FALSE;
    dss.stencilTestEnable = VK_FALSE;
    dss.minDepthBounds = 0.0f;
    dss.maxDepthBounds = 1.0f;

    memset(&gpci, 0, sizeof gpci);
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vps;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &dss;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dyn;
    gpci.layout = c->pl;
    gpci.renderPass = c->rp;
    gpci.subpass = 0;

    {
        VkPipeline p = VK_NULL_HANDLE;
        if (a->vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &gpci, NULL, &p) != VK_SUCCESS) {
            *err = "vkCreateGraphicsPipelines failed";
            return VK_NULL_HANDLE;
        }
        ++g_st.pipelines_created;

        if (c->pipe_count < MZ_VK_MAX_PIPES) {
            e = &c->pipes[c->pipe_count++];
        } else {
            uint32_t victim = 0;
            for (i = 1; i < c->pipe_count; ++i)
                if (c->pipes[i].used < c->pipes[victim].used) victim = i;
            e = &c->pipes[victim];
            a->vkDestroyPipeline(c->dev, e->p, NULL);
        }
        e->key = key;
        e->p = p;
        e->used = ++c->tick;
        return p;
    }
}

static void tex_entry_destroy(mz_vk_ctx_t *c, mz_vk_tex_t *t) {
    mz_vk_api_t *a = &c->a;
    if (t->view) a->vkDestroyImageView(c->dev, t->view, NULL);
    if (t->img) a->vkDestroyImage(c->dev, t->img, NULL);
    if (t->mem) a->vkFreeMemory(c->dev, t->mem, NULL);
    memset(t, 0, sizeof *t);
}

static int tex_create_image(mz_vk_ctx_t *c, mz_vk_tex_t *t, uint32_t w, uint32_t h,
                            const char **err) {
    mz_vk_api_t *a = &c->a;
    VkImageCreateInfo ii;
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai;
    VkImageViewCreateInfo iv;
    uint32_t mt;

    memset(t, 0, sizeof *t);
    memset(&ii, 0, sizeof ii);
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent.width = w;
    ii.extent.height = h;
    ii.extent.depth = 1;
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (a->vkCreateImage(c->dev, &ii, NULL, &t->img) != VK_SUCCESS) {
        *err = "vkCreateImage (texture) failed";
        t->img = VK_NULL_HANDLE;
        return -1;
    }
    a->vkGetImageMemoryRequirements(c->dev, t->img, &mr);
    mt = pick_mem(&c->mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) { *err = "no DEVICE_LOCAL memory for texture"; goto fail; }
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mt;
    if (a->vkAllocateMemory(c->dev, &ai, NULL, &t->mem) != VK_SUCCESS) {
        *err = "vkAllocateMemory (texture) failed";
        goto fail;
    }
    if (a->vkBindImageMemory(c->dev, t->img, t->mem, 0) != VK_SUCCESS) {
        *err = "vkBindImageMemory (texture) failed";
        goto fail;
    }
    memset(&iv, 0, sizeof iv);
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = t->img;
    iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv.format = VK_FORMAT_R8G8B8A8_UNORM;
    iv.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    iv.subresourceRange.levelCount = 1;
    iv.subresourceRange.layerCount = 1;
    if (a->vkCreateImageView(c->dev, &iv, NULL, &t->view) != VK_SUCCESS) {
        *err = "vkCreateImageView (texture) failed";
        goto fail;
    }
    t->w = w;
    t->h = h;
    return 0;
fail:
    tex_entry_destroy(c, t);
    return -1;
}

/* Look up (or create) the cached texture image for (key,w,h).  key == 0
 * means "content unknown, upload every time" and never matches an existing
 * entry, so two such draws in one frame cannot alias the same image. */
static mz_vk_tex_t *tex_get(mz_vk_ctx_t *c, uint64_t key, uint32_t w, uint32_t h,
                            const char **err) {
    uint32_t i;
    int slot = -1, victim = -1;
    uint64_t oldest = 0;
    mz_vk_tex_t *t;

    if (key != 0) {
        for (i = 0; i < c->tex_count; ++i) {
            t = &c->tex[i];
            if (t->img && t->key == key && t->w == w && t->h == h) {
                if (t->used_frame != c->frame_id) {
                    t->upload = 0;
                    t->upload_recorded = 0;
                }
                t->used = ++c->tick;
                t->used_frame = c->frame_id;
                return t;
            }
        }
    }
    for (i = 0; i < c->tex_count; ++i)
        if (!c->tex[i].img) { slot = (int)i; break; }
    if (slot < 0 && c->tex_count < MZ_VK_MAX_TEX) slot = (int)c->tex_count++;
    if (slot < 0) {
        /* evict the least recently used entry not referenced by the frame
         * currently being recorded (the GPU is idle between frames) */
        for (i = 0; i < c->tex_count; ++i) {
            t = &c->tex[i];
            if (t->used_frame == c->frame_id) continue;
            if (victim < 0 || t->used < oldest) { victim = (int)i; oldest = t->used; }
        }
        if (victim < 0) {
            *err = "texture cache exhausted in one frame";
            return NULL;
        }
        /* A cached descriptor set still points at the image view of the
         * evicted texture.  Destroying the view frees the driver object; the
         * VkImageView handle of the *new* texture can land on the same address
         * and then match that stale cache entry, leaving the set referencing a
         * freed image (lavapipe JIT reads garbage and crashes).  Drop every
         * cached set for this view before destroying it. */
        {
            uint32_t j, k = 0;
            for (j = 0; j < c->ds_cache_count; ++j) {
                if (c->ds_cache[j].v == c->tex[victim].view ||
                    c->ds_cache[j].v1 == c->tex[victim].view) continue;
                c->ds_cache[k++] = c->ds_cache[j];
            }
            c->ds_cache_count = k;
        }
        tex_entry_destroy(c, &c->tex[victim]);
        c->ds_dirty = 1;        /* cached sets may reference the dead view */
        slot = victim;
    }
    t = &c->tex[slot];
    if (tex_create_image(c, t, w, h, err) != 0) return NULL;
    t->key = key;
    t->upload = 1;
    t->used = ++c->tick;
    t->used_frame = c->frame_id;
    return t;
}

/* ------------------------------------------------------------------ */
/* Offscreen render                                                    */
/* ------------------------------------------------------------------ */

static int draw_validate(const mz_vk_draw_t *d, int need_size,
                         char *err, size_t errlen) {
    if (!d) {
        snprintf(err, errlen, "null argument");
        return -1;
    }
    if (need_size && (!d->width || !d->height)) {
        snprintf(err, errlen, "incomplete draw description");
        return -1;
    }
    if (!d->verts || d->vert_count < 3 || !d->vert_stride || !d->layout) {
        snprintf(err, errlen, "incomplete draw description");
        return -1;
    }
    if (!d->vs_spv || !d->ps_spv || d->vs_spv_len < 4 || d->ps_spv_len < 4 ||
        (d->vs_spv_len & 3) || (d->ps_spv_len & 3)) {
        snprintf(err, errlen, "missing or misaligned SPIR-V");
        return -1;
    }
    if (!d->vs_const || !d->vs_param || !d->ps_const || !d->ps_param) {
        snprintf(err, errlen, "missing shader constants");
        return -1;
    }
    if (d->layout->attr_count == 0 || d->layout->attr_count > 16) {
        snprintf(err, errlen, "bad vertex layout");
        return -1;
    }
    {
        const mz_vk_pipe_t *ps = d->pipe;
        if (ps && ps->blend_enable && (ps->src_blend > 18 || ps->dst_blend > 18)) {
            snprintf(err, errlen, "blend factor out of range");
            return -1;
        }
    }
    return 0;
}

static int ctx_ensure(char *err, size_t errlen) {
    if (g_state == 1) return 0;
    if (g_state == -1) {
        snprintf(err, errlen, "%s", g_fail);
        return -1;
    }
    return mz_vk_init(err, errlen);
}

/* Everything a recorded draw needs to reference. */
typedef struct {
    VkPipeline pipe;
    VkDescriptorSet ds;
    uint32_t dyn[4];            /* dynamic UBO offsets for bindings 0..3 */
    VkDeviceSize vbo_off;
    uint32_t tw[2], th[2];      /* texture stage 0 and 1 (1x1 white if absent) */
    mz_vk_tex_t *tex[2];
    int upload[2];              /* stage i's pixels must be staged in this frame */
    VkDeviceSize stage_off[2];
} mz_vk_prep_t;

static VkDeviceSize align_up(VkDeviceSize v, VkDeviceSize a) {
    return (v + a - 1) & ~(a - 1);
}

/* Resolve the cached pipeline, append this draw's constants/vertices (and, on
 * a texture cache miss, its pixels) to the frame arenas, allocate a descriptor
 * set from the per-frame pool and point it at those regions.  Nothing here
 * submits work: the recorded commands are executed by the single submission
 * at frame_end / frame_present. */
static int draw_prepare(mz_vk_ctx_t *c, const mz_vk_draw_t *d,
                        uint32_t w, uint32_t h, mz_vk_prep_t *out,
                        char *err, size_t errlen) {
    const char *why = "?";
    mz_vk_pipe_t opaque;
    const mz_vk_pipe_t *ps;
    const uint8_t *tex[2];
    uint32_t tw[2], th[2], i;
    uint64_t pkey, tkey[2];
    VkDeviceSize vsize, tsize, uoff, voff, soff;
    VkSampler sampler[2];
    mz_vk_tex_t *te[2];
    VkDescriptorSet ds;
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    /* Fixed non-zero key for the 1x1 white fallback: 0 means "never matches",
     * which would allocate a fresh cache entry for every untextured draw. */
    static const uint64_t white_key = 0x7748495445573130ULL;
    static const VkDeviceSize off[4] = { 0, 256, 1024, 1280 };
    static const VkDeviceSize sz[4] = { MZ_VK_VSC_SIZE, MZ_VK_VSP_SIZE,
                                       MZ_VK_PSC_SIZE, MZ_VK_PSP_SIZE };

    memset(out, 0, sizeof *out);
    memset(&opaque, 0, sizeof opaque);
    ps = d->pipe ? d->pipe : &opaque;

    pkey = d->vs_key ? d->vs_key : mz_sg_code_key(d->vs_spv, (uint32_t)d->vs_spv_len);
    pkey = key_mix(pkey, d->ps_key ? d->ps_key : mz_sg_code_key(d->ps_spv, (uint32_t)d->ps_spv_len));
    pkey = key_mix(pkey, layout_sig(d->layout));
    pkey = key_mix(pkey, d->vert_stride);
    pkey = key_mix(pkey, ps->blend_enable);
    pkey = key_mix(pkey, ps->src_blend);
    pkey = key_mix(pkey, ps->dst_blend);
    pkey = key_mix(pkey, ps->depth_test);
    pkey = key_mix(pkey, ps->depth_write);
    pkey = key_mix(pkey, ps->depth_compare);
    out->pipe = pipe_get(c, d, pkey, &why);
    if (!out->pipe) { snprintf(err, errlen, "%s", why); return -1; }

    tex[0] = d->tex_rgba;   tkey[0] = d->tex_key;
    tw[0] = d->tex_rgba ? d->tex_w : 1;   th[0] = d->tex_rgba ? d->tex_h : 1;
    tex[1] = d->tex1_rgba;  tkey[1] = d->tex1_key;
    tw[1] = d->tex1_rgba ? d->tex1_w : 1; th[1] = d->tex1_rgba ? d->tex1_h : 1;
    for (i = 0; i < 2; ++i) {
        if (tex[i] && (!tw[i] || !th[i])) {
            snprintf(err, errlen, "bad texture size");
            return -1;
        }
        if (!tex[i]) {
            tex[i] = white;
            tw[i] = th[i] = 1;
            tkey[i] = white_key;
        }
    }
    sampler[0] = sampler_get(c, d->sampler_filter, d->sampler_addr_u,
                             d->sampler_addr_v, &why);
    if (!sampler[0]) { snprintf(err, errlen, "%s", why); return -1; }
    sampler[1] = sampler_get(c, d->sampler1_filter, d->sampler1_addr_u,
                             d->sampler1_addr_v, &why);
    if (!sampler[1]) { snprintf(err, errlen, "%s", why); return -1; }

    te[0] = tex_get(c, tkey[0], tw[0], th[0], &why);
    if (!te[0]) { snprintf(err, errlen, "%s", why); return -1; }
    te[1] = tex_get(c, tkey[1], tw[1], th[1], &why);
    if (!te[1]) { snprintf(err, errlen, "%s", why); return -1; }

    /* ---- uniform block for this draw ---- */
    uoff = align_up(c->ubo_used, 256);
    {
        VkBuffer old_ubo = c->ubo.buf;
        if (dynbuf_ensure(c, &c->ubo, uoff + MZ_VK_UBO_STRIDE,
                          VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err, errlen) != 0)
            return -1;
        if (c->ubo.buf != old_ubo) c->ds_dirty = 1;
    }
    c->ubo_used = uoff + MZ_VK_UBO_STRIDE;
    memcpy(c->ubo.map + uoff + 0, d->vs_const, MZ_VK_VSC_SIZE);
    memcpy(c->ubo.map + uoff + 256, d->vs_param, MZ_VK_VSP_SIZE);
    memcpy(c->ubo.map + uoff + 1024, d->ps_const, MZ_VK_PSC_SIZE);
    memcpy(c->ubo.map + uoff + 1280, d->ps_param, MZ_VK_PSP_SIZE);

    /* ---- vertices appended to the frame vertex buffer ---- */
    vsize = (VkDeviceSize)d->vert_count * d->vert_stride;
    voff = align_up(c->vbo_used, 16);
    if (dynbuf_ensure(c, &c->vbo, voff + vsize,
                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, err, errlen) != 0)
        return -1;
    c->vbo_used = voff + vsize;
    memcpy(c->vbo.map + voff, d->verts, (size_t)vsize);
    out->vbo_off = voff;

    /* ---- texture pixels, only when a cached image is stale ---- */
    for (i = 0; i < 2; ++i) {
        tsize = (VkDeviceSize)tw[i] * th[i] * 4;
        out->tex[i] = te[i];
        out->tw[i] = tw[i];
        out->th[i] = th[i];
        out->stage_off[i] = te[i]->stage_off;
        if (te[i]->upload && !te[i]->upload_recorded) {
            soff = align_up(c->stage_used, 16);
            if (dynbuf_ensure(c, &c->stage, soff + tsize,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT, err, errlen) != 0)
                return -1;
            c->stage_used = soff + tsize;
            memcpy(c->stage.map + soff, tex[i], (size_t)tsize);
            te[i]->stage_off = soff;
            te[i]->upload_recorded = 1;
            out->upload[i] = 1;
            out->stage_off[i] = soff;
            ++g_st.tex_uploads;
        }
    }

    /* ---- descriptor set: one per (samplers, texture views, UBO), cached ---- */
    ds = VK_NULL_HANDLE;
    for (i = 0; i < c->ds_cache_count; ++i) {
        if (c->ds_cache[i].s == sampler[0] && c->ds_cache[i].v == te[0]->view &&
            c->ds_cache[i].s1 == sampler[1] && c->ds_cache[i].v1 == te[1]->view &&
            c->ds_cache[i].ubo == c->ubo.buf) {
            ds = c->ds_cache[i].ds;
            break;
        }
    }
    if (!ds) {
        VkDescriptorBufferInfo bi[4];
        VkDescriptorImageInfo ii[2];
        VkWriteDescriptorSet wr[6];
        if (c->frame_sets >= MZ_VK_MAX_FRAME_SETS) {
            snprintf(err, errlen, "descriptor pool exhausted");
            return -1;
        }
        {
            VkDescriptorSetAllocateInfo ai;
            memset(&ai, 0, sizeof ai);
            ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            ai.descriptorPool = c->dp;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &c->dsl;
            if (c->a.vkAllocateDescriptorSets(c->dev, &ai, &ds) != VK_SUCCESS) {
                snprintf(err, errlen, "vkAllocateDescriptorSets failed (pool exhausted)");
                return -1;
            }
            ++c->frame_sets;
        }
        memset(bi, 0, sizeof bi);
        for (i = 0; i < 4; ++i) {
            bi[i].buffer = c->ubo.buf;
            bi[i].offset = 0;           /* offset comes from the dynamic offset */
            bi[i].range = sz[i];
        }
        memset(ii, 0, sizeof ii);
        for (i = 0; i < 2; ++i) {
            ii[i].sampler = sampler[i];
            ii[i].imageView = te[i]->view;
            ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        memset(wr, 0, sizeof wr);
        for (i = 0; i < 4; ++i) {
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstSet = ds;
            wr[i].dstBinding = i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            wr[i].pBufferInfo = &bi[i];
        }
        for (i = 0; i < 2; ++i) {
            wr[4 + i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[4 + i].dstSet = ds;
            wr[4 + i].dstBinding = 4 + i;
            wr[4 + i].descriptorCount = 1;
            wr[4 + i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr[4 + i].pImageInfo = &ii[i];
        }
        c->a.vkUpdateDescriptorSets(c->dev, 6, wr, 0, NULL);
        if (c->ds_cache_count >= MZ_VK_MAX_DS_CACHE) {
            snprintf(err, errlen, "descriptor set cache full");
            return -1;
        }
        c->ds_cache[c->ds_cache_count].s = sampler[0];
        c->ds_cache[c->ds_cache_count].v = te[0]->view;
        c->ds_cache[c->ds_cache_count].s1 = sampler[1];
        c->ds_cache[c->ds_cache_count].v1 = te[1]->view;
        c->ds_cache[c->ds_cache_count].ubo = c->ubo.buf;
        c->ds_cache[c->ds_cache_count].ds = ds;
        ++c->ds_cache_count;
    }
    out->ds = ds;
    out->dyn[0] = (uint32_t)(uoff + off[0]);
    out->dyn[1] = (uint32_t)(uoff + off[1]);
    out->dyn[2] = (uint32_t)(uoff + off[2]);
    out->dyn[3] = (uint32_t)(uoff + off[3]);
    (void)w; (void)h;
    return 0;
}

/* Begin a render pass on the frame target and set the dynamic state shared by
 * every draw in it (viewport/scissor are identical for the whole frame).  The
 * pass stays open across consecutive draws; draw_record closes it only when a
 * texture upload needs transfer commands or the frame ends.  One pass per
 * frame instead of one per triangle matters a lot on tile-based mobile GPUs,
 * where every pass with LOAD/STORE flushes the whole framebuffer. */
static void rp_begin(mz_vk_ctx_t *c, int load, mz_vk_target_t *tgt,
                     uint32_t w, uint32_t h, uint32_t clear_rgba) {
    VkClearValue cv[2];
    VkRenderPassBeginInfo rbi;
    VkViewport vp;
    VkRect2D sc;
    float fw = (float)w, fh = (float)h;
    int neg = c->has_m1;

    memset(cv, 0, sizeof cv);
    cv[0].color.float32[0] = ((clear_rgba >> 24) & 255) / 255.0f;
    cv[0].color.float32[1] = ((clear_rgba >> 16) & 255) / 255.0f;
    cv[0].color.float32[2] = ((clear_rgba >> 8) & 255) / 255.0f;
    cv[0].color.float32[3] = (clear_rgba & 255) / 255.0f;
    cv[1].depthStencil.depth = 1.0f;   /* D3DClear Z default */
    memset(&rbi, 0, sizeof rbi);
    rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rbi.renderPass = load ? c->rp_load : c->rp;
    rbi.framebuffer = tgt->fb;
    rbi.renderArea.offset.x = 0;
    rbi.renderArea.offset.y = 0;
    rbi.renderArea.extent.width = w;
    rbi.renderArea.extent.height = h;
    rbi.clearValueCount = load ? 0 : 2;
    rbi.pClearValues = load ? NULL : cv;
    c->a.vkCmdBeginRenderPass(c->cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);

    vp.x = 0.0f;
    vp.y = neg ? fh : 0.0f;
    vp.width = fw;
    vp.height = neg ? -fh : fh;
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    sc.offset.x = 0;
    sc.offset.y = 0;
    sc.extent.width = w;
    sc.extent.height = h;
    c->a.vkCmdSetViewport(c->cb, 0, 1, &vp);
    c->a.vkCmdSetScissor(c->cb, 0, 1, &sc);
    c->rp_open = 1;
    c->last_pipe = VK_NULL_HANDLE;
}

static void rp_end(mz_vk_ctx_t *c) {
    if (c->rp_open) {
        c->a.vkCmdEndRenderPass(c->cb);
        c->rp_open = 0;
        c->last_pipe = VK_NULL_HANDLE;
    }
}

/* Record one draw into the command buffer that is already recording and,
 * normally, into the render pass that is already open.  The texture upload
 * (if the cache entry was stale) needs transfer commands, so it closes the
 * pass, copies, and reopens it with LOAD.  `load` selects the LOAD render
 * pass for a batched frame draw versus the CLEAR one for a self-contained
 * offscreen draw; `copy_out` closes the pass and appends image -> readback. */
static int draw_record(mz_vk_ctx_t *c, const mz_vk_draw_t *d, uint32_t w, uint32_t h,
                       mz_vk_target_t *tgt, const mz_vk_prep_t *prep,
                       int load, int copy_out, char *err, size_t errlen) {
    mz_vk_api_t *a = &c->a;
    VkImageMemoryBarrier b;
    VkBufferImageCopy reg;
    VkDeviceSize voff = prep->vbo_off;
    int neg = c->has_m1;

    memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    if ((prep->upload[0] && prep->tex[0]) || (prep->upload[1] && prep->tex[1])) {
        uint32_t st;
        rp_end(c);
        for (st = 0; st < 2; ++st) {
            if (!prep->upload[st] || !prep->tex[st]) continue;
            b.image = prep->tex[st]->img;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            a->vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);

            memset(&reg, 0, sizeof reg);
            reg.bufferOffset = prep->stage_off[st];
            reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            reg.imageSubresource.layerCount = 1;
            reg.imageExtent.width = prep->tw[st];
            reg.imageExtent.height = prep->th[st];
            reg.imageExtent.depth = 1;
            a->vkCmdCopyBufferToImage(c->cb, c->stage.buf, prep->tex[st]->img,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            a->vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        }
    }

    if (!c->rp_open) rp_begin(c, load, tgt, w, h, d->clear);
    if (c->last_pipe != prep->pipe) {
        a->vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, prep->pipe);
        c->last_pipe = prep->pipe;
    }
    a->vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pl, 0, 1,
                               &prep->ds, 4, prep->dyn);
    a->vkCmdBindVertexBuffers(c->cb, 0, 1, &c->vbo.buf, &voff);
    a->vkCmdDraw(c->cb, d->vert_count, 1, 0, 0);

    if (copy_out) {
        rp_end(c);
        b.image = tgt->img;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        a->vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);

        memset(&reg, 0, sizeof reg);
        reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.layerCount = 1;
        reg.imageExtent.width = w;
        reg.imageExtent.height = h;
        reg.imageExtent.depth = 1;
        a->vkCmdCopyImageToBuffer(c->cb, tgt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  c->rbuf.buf, 1, &reg);
    }

    (void)err; (void)errlen;
    g_last_flipped = neg;
    return 0;
}

static int submit_wait(mz_vk_ctx_t *c, char *err, size_t errlen) {
    VkSubmitInfo si;
    VkResult vr;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &c->cb;
    c->a.vkResetFences(c->dev, 1, &c->fence);
    vr = c->a.vkQueueSubmit(c->queue, 1, &si, c->fence);
    if (vr != VK_SUCCESS) {
        snprintf(err, errlen, "vkQueueSubmit failed (%d)", (int)vr);
        return -1;
    }
    /* Retry on VK_TIMEOUT: giving up while the submission is still in flight
     * would let the caller reset this command buffer / release the frame's
     * transient objects underneath the driver (corrupts llvmpipe's descriptor
     * state and crashes).  Slow software renderers (qemu-emulated arm64,
     * heavily loaded CPU fallbacks) can easily exceed the 1 s slice.  A dead
     * GPU reports VK_ERROR_DEVICE_LOST rather than timing out forever. */
    do {
        vr = c->a.vkWaitForFences(c->dev, 1, &c->fence, VK_TRUE, 1000000000ULL);
    } while (vr == VK_TIMEOUT);
    if (vr != VK_SUCCESS) {
        snprintf(err, errlen, "vkWaitForFences failed (%d)", (int)vr);
        return -1;
    }
    /* One CPU<->GPU round trip per frame (was per draw); count it so a
     * change stays measurable. */
    if (mz_perf_enabled) mz_perf_count(MZ_PERF_SUBMITS, 1);
    retired_free_all(c);
    return 0;
}

static int cb_begin(mz_vk_ctx_t *c, char *err, size_t errlen) {
    VkCommandBufferBeginInfo cbi;
    if (c->a.vkResetCommandBuffer(c->cb, 0) != VK_SUCCESS) {
        snprintf(err, errlen, "vkResetCommandBuffer failed");
        return -1;
    }
    memset(&cbi, 0, sizeof cbi);
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (c->a.vkBeginCommandBuffer(c->cb, &cbi) != VK_SUCCESS) {
        snprintf(err, errlen, "vkBeginCommandBuffer failed");
        return -1;
    }
    c->cb_recording = 1;
    c->rp_open = 0;
    c->last_pipe = VK_NULL_HANDLE;
    return 0;
}

static void rp_end(mz_vk_ctx_t *c);

static int cb_end(mz_vk_ctx_t *c, char *err, size_t errlen) {
    rp_end(c);
    c->cb_recording = 0;
    if (c->a.vkEndCommandBuffer(c->cb) != VK_SUCCESS) {
        snprintf(err, errlen, "vkEndCommandBuffer failed");
        return -1;
    }
    return 0;
}

/* Drop a recording command buffer on an error path (the frame is abandoned;
 * the next operation resets it). */
static void cb_abort(mz_vk_ctx_t *c) {
    if (c->cb_recording) {
        rp_end(c);
        c->a.vkEndCommandBuffer(c->cb);
        c->cb_recording = 0;
    }
}

static void copy_out_rgba(mz_vk_ctx_t *c, uint8_t *out, uint32_t w, uint32_t h) {
    if (g_last_flipped) {
        memcpy(out, c->rbuf.map, (size_t)w * h * 4);
    } else {
        uint32_t y, row = w * 4;
        for (y = 0; y < h; ++y)
            memcpy(out + (size_t)y * row,
                   c->rbuf.map + (size_t)(h - 1 - y) * row, (size_t)row);
    }
}

/* ------------------------------------------------------------------ */
/* Optional window presentation                                        */
/* ------------------------------------------------------------------ */

void *mz_vk_instance(void) { return (void *)g_ctx.inst; }
int mz_vk_present_active(void) { return g_ctx.sc != VK_NULL_HANDLE; }

int mz_vk_present_size(uint32_t *w, uint32_t *h) {
    if (g_ctx.sc == VK_NULL_HANDLE) return -1;
    if (w) *w = g_ctx.sc_ext.width;
    if (h) *h = g_ctx.sc_ext.height;
    return 0;
}

/* Where the frame is shown inside the swapchain: fit frame_w x frame_h into
 * the swapchain keeping its aspect ratio, centered (pillarbox/letterbox).
 * Stretching a 4:3 game to a 20:9 phone or a portrait display distorts it
 * badly; the bars stay black and the backend reports this rectangle as the
 * picture so mouse/touch coordinates map exactly onto it. */
static void sc_picture_rect(const mz_vk_ctx_t *c, int *dx, int *dy, int *dw, int *dh) {
    uint32_t sw = c->sc_ext.width, sh = c->sc_ext.height, fw = c->frame_w, fh = c->frame_h;
    uint32_t w = sw, h = sh;
    if (fw && fh) {
        if ((uint64_t)sw * fh <= (uint64_t)sh * fw) {
            w = sw;
            h = (uint32_t)((uint64_t)sw * fh / fw);
        } else {
            h = sh;
            w = (uint32_t)((uint64_t)sh * fw / fh);
        }
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > sw) w = sw;
    if (h > sh) h = sh;
    *dx = (int)((sw - w) / 2);
    *dy = (int)((sh - h) / 2);
    *dw = (int)w;
    *dh = (int)h;
}

int mz_vk_present_picture(int *x, int *y, int *w, int *h,
                          uint32_t *surf_w, uint32_t *surf_h) {
    int dx, dy, dw, dh;
    if (g_ctx.sc == VK_NULL_HANDLE) return -1;
    sc_picture_rect(&g_ctx, &dx, &dy, &dw, &dh);
    if (x) *x = dx;
    if (y) *y = dy;
    if (w) *w = dw;
    if (h) *h = dh;
    if (surf_w) *surf_w = g_ctx.sc_ext.width;
    if (surf_h) *surf_h = g_ctx.sc_ext.height;
    return 0;
}

/* (Re)create the swapchain for the current surface.  Format is chosen from
 * the surface's list preferring R8G8B8A8_UNORM (matches the frame target),
 * then B8G8R8A8_UNORM.  Present mode is FIFO (always supported in 1.0).
 * EXTENT: currentExtent when the surface defines it, otherwise the requested
 * frame size clamped to the allowed range (headless surfaces leave it to us). */
static int sc_create(mz_vk_ctx_t *c, uint32_t req_w, uint32_t req_h,
                     char *err, size_t errlen) {
    mz_vk_api_t *a = &c->a;
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR *fm = NULL, sel;
    uint32_t nf = 0, i, nimg = 0;
    VkExtent2D ext;
    VkSwapchainCreateInfoKHR sci;
    VkSwapchainKHR nsc = VK_NULL_HANDLE;
    VkImage *imgs = NULL;
    VkResult r;

    if (!c->surf || !c->has_sc || !a->vkCreateSwapchainKHR ||
        !a->vkGetPhysicalDeviceSurfaceCapabilitiesKHR ||
        !a->vkGetPhysicalDeviceSurfaceFormatsKHR || !a->vkGetSwapchainImagesKHR) {
        snprintf(err, errlen, "surface/swapchain not supported by this build/device");
        return -1;
    }
    r = a->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c->pd, c->surf, &caps);
    if (r != VK_SUCCESS) {
        snprintf(err, errlen, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed (%d)", (int)r);
        return -1;
    }
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        snprintf(err, errlen, "surface has no TRANSFER_DST swapchain usage");
        return -1;
    }
    if (caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.height != 0xFFFFFFFFu) {
        ext = caps.currentExtent;
    } else {
        uint32_t w = req_w ? req_w : 1024u, h = req_h ? req_h : 768u;
        if (w < caps.minImageExtent.width) w = caps.minImageExtent.width;
        if (h < caps.minImageExtent.height) h = caps.minImageExtent.height;
        if (w > caps.maxImageExtent.width) w = caps.maxImageExtent.width;
        if (h > caps.maxImageExtent.height) h = caps.maxImageExtent.height;
        ext.width = w;
        ext.height = h;
    }
    if (!ext.width || !ext.height) {
        snprintf(err, errlen, "swapchain extent is zero");
        return -1;
    }

    a->vkGetPhysicalDeviceSurfaceFormatsKHR(c->pd, c->surf, &nf, NULL);
    if (nf == 0) { snprintf(err, errlen, "surface has no formats"); return -1; }
    fm = (VkSurfaceFormatKHR *)calloc(nf, sizeof *fm);
    if (!fm) { snprintf(err, errlen, "out of memory"); return -1; }
    a->vkGetPhysicalDeviceSurfaceFormatsKHR(c->pd, c->surf, &nf, fm);
    sel = fm[0];
    if (nf == 1 && fm[0].format == VK_FORMAT_UNDEFINED) {
        sel.format = VK_FORMAT_R8G8B8A8_UNORM;
        sel.colorSpace = fm[0].colorSpace;
    } else {
        int got = 0;
        for (i = 0; i < nf && !got; ++i)
            if (fm[i].format == VK_FORMAT_R8G8B8A8_UNORM) { sel = fm[i]; got = 1; }
        for (i = 0; i < nf && !got; ++i)
            if (fm[i].format == VK_FORMAT_B8G8R8A8_UNORM) { sel = fm[i]; got = 1; }
    }
    free(fm);

    nimg = caps.minImageCount + 1;
    if (caps.maxImageCount && nimg > caps.maxImageCount) nimg = caps.maxImageCount;

    memset(&sci, 0, sizeof sci);
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = c->surf;
    sci.minImageCount = nimg;
    sci.imageFormat = sel.format;
    sci.imageColorSpace = sel.colorSpace;
    sci.imageExtent = ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    {
        const char *dump = getenv("MZ_VK_PRESENT_DUMP");
        if (dump && *dump && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
            sci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    /* We do not pre-rotate: the frame is rendered upright in the surface's
     * current-orientation space (currentExtent), so the presentation engine
     * must apply currentTransform itself.  On Android a landscape-only app on
     * a portrait-natural phone reports currentTransform = ROTATE_90/270; if
     * we echoed that back as preTransform the compositor would assume the
     * content is already rotated and show the image sideways (and its
     * geometry is then interpreted in the rotated space).  IDENTITY is the
     * "no pre-rotation" contract and is supported on every backend (Android
     * docs: leave preTransform mismatching currentTransform so the compositor
     * rotates). */
    sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    else if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
        sci.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    else
        sci.compositeAlpha = (VkCompositeAlphaFlagBitsKHR)(
            caps.supportedCompositeAlpha & (0u - caps.supportedCompositeAlpha));
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = c->sc;

    r = a->vkCreateSwapchainKHR(c->dev, &sci, NULL, &nsc);
    if (r != VK_SUCCESS) {
        snprintf(err, errlen, "vkCreateSwapchainKHR failed (%d)", (int)r);
        return -1;
    }
    r = a->vkGetSwapchainImagesKHR(c->dev, nsc, &nimg, NULL);
    if (r != VK_SUCCESS || nimg == 0) {
        a->vkDestroySwapchainKHR(c->dev, nsc, NULL);
        snprintf(err, errlen, "vkGetSwapchainImagesKHR count failed (%d)", (int)r);
        return -1;
    }
    imgs = (VkImage *)calloc(nimg, sizeof *imgs);
    if (!imgs) {
        a->vkDestroySwapchainKHR(c->dev, nsc, NULL);
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    r = a->vkGetSwapchainImagesKHR(c->dev, nsc, &nimg, imgs);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        free(imgs);
        a->vkDestroySwapchainKHR(c->dev, nsc, NULL);
        snprintf(err, errlen, "vkGetSwapchainImagesKHR failed (%d)", (int)r);
        return -1;
    }
    if (c->sc) a->vkDestroySwapchainKHR(c->dev, c->sc, NULL);
    free(c->sc_imgs);
    c->sc = nsc;
    c->sc_imgs = imgs;
    c->sc_count = nimg;
    c->sc_fmt = sel.format;
    c->sc_ext = ext;
    c->sc_readback = (sci.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (!c->sc_fence) {
        VkFenceCreateInfo fi;
        memset(&fi, 0, sizeof fi);
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (a->vkCreateFence(c->dev, &fi, NULL, &c->sc_fence) != VK_SUCCESS) {
            snprintf(err, errlen, "vkCreateFence (acquire) failed");
            return -1;
        }
    }
    return 0;
}

/* Hand a VkSurfaceKHR (from SDL_Vulkan_CreateSurface or the platform) to the
 * context.  The context takes ownership: it is destroyed by mz_vk_shutdown or
 * a later mz_vk_surface_set.  width/height are only used when the surface
 * does not define a currentExtent (headless surfaces). */
int mz_vk_surface_set(void *surface, uint32_t width, uint32_t height,
                      char *err, size_t errlen) {
    mz_vk_ctx_t *c = &g_ctx;
    if (err && errlen) err[0] = 0;
    if (!surface) { snprintf(err, errlen, "null surface"); return -1; }
    if (ctx_ensure(err, errlen) != 0) return -1;
    if (c->surf) {
        if (c->sc && c->a.vkDestroySwapchainKHR) {
            c->a.vkDeviceWaitIdle(c->dev);
            c->a.vkDestroySwapchainKHR(c->dev, c->sc, NULL);
            c->sc = VK_NULL_HANDLE;
        }
        if (c->a.vkDestroySurfaceKHR) c->a.vkDestroySurfaceKHR(c->inst, c->surf, NULL);
        c->surf = VK_NULL_HANDLE;
    }
    c->surf = (VkSurfaceKHR)surface;
    if (sc_create(c, width, height, err, errlen) != 0) {
        if (c->a.vkDestroySurfaceKHR) c->a.vkDestroySurfaceKHR(c->inst, c->surf, NULL);
        c->surf = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

/* Headless surface (VK_EXT_headless_surface).  Used to exercise the whole
 * swapchain/present path when there is no display (lavapipe in CI/WSL). */
int mz_vk_surface_headless(uint32_t width, uint32_t height,
                           char *err, size_t errlen) {
    mz_vk_ctx_t *c = &g_ctx;
    PFN_vkCreateHeadlessSurfaceEXT pCreate;
    VkHeadlessSurfaceCreateInfoEXT hci;
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    VkResult r;

    if (err && errlen) err[0] = 0;
    if (ctx_ensure(err, errlen) != 0) return -1;
    pCreate = (PFN_vkCreateHeadlessSurfaceEXT)g_gipa(c->inst, "vkCreateHeadlessSurfaceEXT");
    if (!pCreate) {
        snprintf(err, errlen, "VK_EXT_headless_surface not available");
        return -1;
    }
    memset(&hci, 0, sizeof hci);
    hci.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
    r = pCreate(c->inst, &hci, NULL, &surf);
    if (r != VK_SUCCESS) {
        snprintf(err, errlen, "vkCreateHeadlessSurfaceEXT failed (%d)", (int)r);
        return -1;
    }
    return mz_vk_surface_set((void *)(uintptr_t)surf, width, height, err, errlen);
}

/* Write the image just presented as a binary PPM (debug aid, MZ_VK_PRESENT_DUMP). */
static void dump_present_ppm(mz_vk_ctx_t *c, const char *path) {
    FILE *f = fopen(path, "wb");
    uint32_t x, y, w = c->sc_ext.width, h = c->sc_ext.height;
    int bgr = (c->sc_fmt == VK_FORMAT_B8G8R8A8_UNORM ||
               c->sc_fmt == VK_FORMAT_B8G8R8A8_SRGB);
    if (!f || !c->rbuf.map) { if (f) fclose(f); return; }
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (y = 0; y < h; ++y) {
        const uint8_t *row = (const uint8_t *)c->rbuf.map + (size_t)y * w * 4;
        for (x = 0; x < w; ++x) {
            uint8_t px[3];
            px[0] = bgr ? row[x * 4 + 2] : row[x * 4 + 0];
            px[1] = row[x * 4 + 1];
            px[2] = bgr ? row[x * 4 + 0] : row[x * 4 + 2];
            fwrite(px, 1, 3, f);
        }
    }
    fclose(f);
}

/* Present the finished frame: blit the frame target into the acquired swapchain
 * image (scaling to the swapchain extent) and hand it to the presentation
 * engine.  No CPU readback happens unless MZ_VK_PRESENT_DUMP asks for a single
 * debug PPM.  Synchronisation is fence-based: the queue is idle between every
 * operation, so one acquire fence plus the usual submit fence suffice. */
static int frame_present_inner(char *err, size_t errlen) {
    mz_vk_ctx_t *c = &g_ctx;
    mz_vk_api_t *a = &c->a;
    uint32_t idx = 0;
    VkResult r;
    VkImageMemoryBarrier b;
    VkImageBlit bl;
    VkPresentInfoKHR pi;
    const char *dump;
    int dump_this = 0;

    if (err && errlen) err[0] = 0;
    if (!c->frame_active || !c->frame_tgt) {
        snprintf(err, errlen, "no active frame");
        return -1;
    }
    if (c->sc == VK_NULL_HANDLE || !c->sc_count) {
        snprintf(err, errlen, "no swapchain");
        return -1;
    }
    if (!a->vkAcquireNextImageKHR || !a->vkQueuePresentKHR || !a->vkCmdBlitImage) {
        snprintf(err, errlen, "swapchain entry points missing");
        return -1;
    }

    a->vkResetFences(c->dev, 1, &c->sc_fence);
    r = a->vkAcquireNextImageKHR(c->dev, c->sc, 0xFFFFFFFFFFFFFFFFULL,
                                 VK_NULL_HANDLE, c->sc_fence, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        if (sc_create(c, c->frame_w, c->frame_h, err, errlen) != 0) return -1;
        a->vkResetFences(c->dev, 1, &c->sc_fence);
        r = a->vkAcquireNextImageKHR(c->dev, c->sc, 0xFFFFFFFFFFFFFFFFULL,
                                     VK_NULL_HANDLE, c->sc_fence, &idx);
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        snprintf(err, errlen, "vkAcquireNextImageKHR failed (%d)", (int)r);
        return -1;
    }
    if (idx >= c->sc_count) {
        snprintf(err, errlen, "swapchain index out of range");
        return -1;
    }
    {
        VkResult fr;
        do {
            fr = a->vkWaitForFences(c->dev, 1, &c->sc_fence, VK_TRUE, 1000000000ULL);
        } while (fr == VK_TIMEOUT);
        if (fr != VK_SUCCESS) {
            snprintf(err, errlen, "acquire fence failed (%d)", (int)fr);
            return -1;
        }
    }

    dump = getenv("MZ_VK_PRESENT_DUMP");
    if (dump && *dump && c->sc_readback && !c->sc_dumped) dump_this = 1;
    if (dump_this) {
        VkDeviceSize rsize = (VkDeviceSize)c->sc_ext.width * c->sc_ext.height * 4;
        if (dynbuf_ensure(c, &c->rbuf, rsize, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          err, errlen) != 0)
            return -1;
    }

    /* The frame's clear pass and every draw are already recorded in c->cb;
     * close the pass, append the blit and submit the whole frame once. */
    rp_end(c);
    memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    /* frame target: make the colour writes visible to the blit reader */
    b.image = c->frame_tgt->img;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    a->vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    /* acquired swapchain image: its previous contents are undefined for us */
    b.image = c->sc_imgs[idx];
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    a->vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);

    memset(&bl, 0, sizeof bl);
    bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bl.srcSubresource.layerCount = 1;
    bl.srcOffsets[1].x = (int32_t)c->frame_w;
    bl.srcOffsets[1].y = (int32_t)c->frame_h;
    bl.srcOffsets[1].z = 1;
    bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bl.dstSubresource.layerCount = 1;
    {
        int dx, dy, dw, dh;
        int bars;
        sc_picture_rect(c, &dx, &dy, &dw, &dh);
        bars = dx || dy || (uint32_t)dw != c->sc_ext.width || (uint32_t)dh != c->sc_ext.height;
        if (bars && a->vkCmdClearColorImage) {
            VkClearColorValue black;
            VkImageSubresourceRange cr;
            memset(&black, 0, sizeof black);
            memset(&cr, 0, sizeof cr);
            cr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            cr.levelCount = 1;
            cr.layerCount = 1;
            a->vkCmdClearColorImage(c->cb, c->sc_imgs[idx],
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &cr);
            /* clear -> blit: both are transfer writes, order them */
            b.image = c->sc_imgs[idx];
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            a->vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                    0, NULL, 0, NULL, 1, &b);
        }
        if (bars && a->vkCmdClearColorImage) {
            bl.dstOffsets[0].x = dx;
            bl.dstOffsets[0].y = dy;
            bl.dstOffsets[1].x = dx + dw;
            bl.dstOffsets[1].y = dy + dh;
        } else {
            bl.dstOffsets[0].x = 0;
            bl.dstOffsets[0].y = 0;
            bl.dstOffsets[1].x = (int32_t)c->sc_ext.width;
            bl.dstOffsets[1].y = (int32_t)c->sc_ext.height;
        }
    }
    bl.dstOffsets[1].z = 1;
    a->vkCmdBlitImage(c->cb, c->frame_tgt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      c->sc_imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      1, &bl, VK_FILTER_LINEAR);

    if (dump_this) {
        VkBufferImageCopy reg;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        a->vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        memset(&reg, 0, sizeof reg);
        reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.layerCount = 1;
        reg.imageExtent.width = c->sc_ext.width;
        reg.imageExtent.height = c->sc_ext.height;
        reg.imageExtent.depth = 1;
        a->vkCmdCopyImageToBuffer(c->cb, c->sc_imgs[idx],
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->rbuf.buf, 1, &reg);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.dstAccessMask = 0;
        a->vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    } else {
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        a->vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    }
    if (cb_end(c, err, errlen) != 0) return -1;
    if (submit_wait(c, err, errlen) != 0) return -1;
    if (dump_this) {
        char path[600];
        snprintf(path, sizeof path, "%s.ppm", dump);
        dump_present_ppm(c, path);
        c->sc_dumped = 1;
    }

    memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.swapchainCount = 1;
    pi.pSwapchains = &c->sc;
    pi.pImageIndices = &idx;
    r = a->vkQueuePresentKHR(c->queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
        if (sc_create(c, c->frame_w, c->frame_h, err, errlen) != 0) return -1;
    } else if (r != VK_SUCCESS) {
        snprintf(err, errlen, "vkQueuePresentKHR failed (%d)", (int)r);
        return -1;
    }
    c->frame_active = 0;
    c->frame_cb_open = 0;
    c->frame_tgt = NULL;
    return 0;
}

int mz_vk_frame_present(char *err, size_t errlen) {
    int rc = frame_present_inner(err, errlen);
    if (rc != 0) {
        /* drop the frame so the next frame_begin can start clean instead of
         * being stuck on "frame already active" after a failed present */
        cb_abort(&g_ctx);
        g_ctx.frame_active = 0;
        g_ctx.frame_cb_open = 0;
        g_ctx.frame_tgt = NULL;
    }
    return rc;
}

/* Reset the per-frame descriptor pool and buffer arenas.  Only called when
 * the queue is idle (every previous operation ended with submit_wait). */
static int frame_arena_reset(mz_vk_ctx_t *c, char *err, size_t errlen) {
    VkResult r;
    if (!c->dp || !c->a.vkResetDescriptorPool) {
        snprintf(err, errlen, "descriptor pool unavailable");
        return -1;
    }
    /* The uniform arena is reserved for a whole frame up front: a descriptor
     * set caches the UBO handle, so that buffer must not be replaced while
     * draws are being recorded against it. */
    if (dynbuf_ensure(c, &c->ubo, (VkDeviceSize)MZ_VK_UBO_STRIDE * MZ_VK_MAX_FRAME_DRAWS,
                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, err, errlen) != 0)
        return -1;
    if (dynbuf_ensure(c, &c->vbo, (VkDeviceSize)MZ_VK_MAX_FRAME_DRAWS * 128,
                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, err, errlen) != 0)
        return -1;
    if (dynbuf_ensure(c, &c->stage, 256 * 1024,
                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT, err, errlen) != 0)
        return -1;
    /* Descriptor sets are reused across frames; rebuild them only when a
     * texture was evicted or the UBO was reallocated. */
    if (c->ds_dirty || c->ds_ubo_buf != c->ubo.buf) {
        r = c->a.vkResetDescriptorPool(c->dev, c->dp, 0);
        if (r != VK_SUCCESS) {
            snprintf(err, errlen, "vkResetDescriptorPool failed (%d)", (int)r);
            return -1;
        }
        c->ds_cache_count = 0;
        c->ds_dirty = 0;
        c->ds_ubo_buf = c->ubo.buf;
    }
    c->frame_sets = 0;
    c->ubo_used = 0;
    c->vbo_used = 0;
    c->stage_used = 0;
    c->rp_open = 0;
    ++c->frame_id;
    return 0;
}

int mz_vk_offscreen(const mz_vk_draw_t *d, uint8_t *out, char *err, size_t errlen) {
    mz_vk_ctx_t *c = &g_ctx;
    const char *why = "?";
    mz_vk_target_t *tgt;
    mz_vk_prep_t prep;
    VkDeviceSize rsize;

    if (err && errlen) err[0] = 0;
    if (!out) { snprintf(err, errlen, "null argument"); return -1; }
    if (draw_validate(d, 1, err, errlen) != 0) return -1;
    if (ctx_ensure(err, errlen) != 0) return -1;
    if (frame_arena_reset(c, err, errlen) != 0) return -1;

    tgt = target_get(c, d->width, d->height, &why);
    if (!tgt) { snprintf(err, errlen, "%s", why); return -1; }
    rsize = (VkDeviceSize)d->width * d->height * 4;
    if (dynbuf_ensure(c, &c->rbuf, rsize, VK_BUFFER_USAGE_TRANSFER_DST_BIT, err, errlen) != 0)
        return -1;
    if (cb_begin(c, err, errlen) != 0) return -1;
    if (draw_prepare(c, d, d->width, d->height, &prep, err, errlen) != 0) {
        cb_abort(c);
        return -1;
    }
    if (draw_record(c, d, d->width, d->height, tgt, &prep, 0, 1, err, errlen) != 0) {
        cb_abort(c);
        return -1;
    }
    if (cb_end(c, err, errlen) != 0) return -1;
    if (submit_wait(c, err, errlen) != 0) return -1;
    copy_out_rgba(c, out, d->width, d->height);
    ++g_st.draws;
    return 0;
}

int mz_vk_frame_begin(uint32_t w, uint32_t h, uint32_t clear_rgba,
                      char *err, size_t errlen) {
    mz_vk_ctx_t *c = &g_ctx;
    const char *why = "?";

    if (err && errlen) err[0] = 0;
    if (!w || !h) { snprintf(err, errlen, "bad frame size"); return -1; }
    if (ctx_ensure(err, errlen) != 0) return -1;
    if (c->frame_active) { snprintf(err, errlen, "frame already active"); return -1; }
    if (frame_arena_reset(c, err, errlen) != 0) return -1;

    c->frame_tgt = target_get(c, w, h, &why);
    if (!c->frame_tgt) { snprintf(err, errlen, "%s", why); return -1; }

    /* Start the frame's one command buffer and open the CLEAR pass.  All
     * draws are appended to it (inside this same pass unless a texture upload
     * forces a split) and the whole frame is submitted once by frame_present
     * or frame_end, instead of one submit per triangle. */
    if (cb_begin(c, err, errlen) != 0) { c->frame_tgt = NULL; return -1; }
    rp_begin(c, 0, c->frame_tgt, w, h, clear_rgba);

    c->frame_w = w;
    c->frame_h = h;
    c->frame_active = 1;
    c->frame_cb_open = 1;
    return 0;
}

int mz_vk_frame_draw(const mz_vk_draw_t *d, char *err, size_t errlen) {
    mz_vk_ctx_t *c = &g_ctx;
    mz_vk_draw_t local;
    mz_vk_prep_t prep;

    if (err && errlen) err[0] = 0;
    if (!c->frame_active || !c->frame_cb_open) {
        snprintf(err, errlen, "no active frame");
        return -1;
    }
    if (draw_validate(d, 0, err, errlen) != 0) return -1;
    local = *d;
    local.width = c->frame_w;
    local.height = c->frame_h;
    if (draw_prepare(c, &local, c->frame_w, c->frame_h, &prep, err, errlen) != 0)
        return -1;
    if (draw_record(c, &local, c->frame_w, c->frame_h, c->frame_tgt, &prep,
                    1, 0, err, errlen) != 0)
        return -1;
    ++g_st.draws;
    return 0;
}

int mz_vk_frame_end(uint8_t *out, char *err, size_t errlen) {
    mz_vk_ctx_t *c = &g_ctx;
    VkImageMemoryBarrier b;
    VkBufferImageCopy reg;
    VkDeviceSize rsize;

    if (err && errlen) err[0] = 0;
    if (!c->frame_active || !c->frame_tgt || !c->frame_cb_open) {
        snprintf(err, errlen, "no active frame");
        return -1;
    }
    rp_end(c);                  /* end the frame pass before the transfer ops */
    rsize = (VkDeviceSize)c->frame_w * c->frame_h * 4;
    if (dynbuf_ensure(c, &c->rbuf, rsize, VK_BUFFER_USAGE_TRANSFER_DST_BIT, err, errlen) != 0)
        goto fail;

    memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = c->frame_tgt->img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    c->a.vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    memset(&reg, 0, sizeof reg);
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageExtent.width = c->frame_w;
    reg.imageExtent.height = c->frame_h;
    reg.imageExtent.depth = 1;
    c->a.vkCmdCopyImageToBuffer(c->cb, c->frame_tgt->img,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                c->rbuf.buf, 1, &reg);
    if (cb_end(c, err, errlen) != 0) goto fail;
    if (submit_wait(c, err, errlen) != 0) goto fail;
    if (out) copy_out_rgba(c, out, c->frame_w, c->frame_h);

    c->frame_active = 0;
    c->frame_cb_open = 0;
    c->frame_tgt = NULL;
    return 0;
fail:
    cb_abort(c);
    c->frame_active = 0;
    c->frame_cb_open = 0;
    c->frame_tgt = NULL;
    return -1;
}
