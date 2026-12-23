/*
 * mz_vk.h - Vulkan 1.0 offscreen draw backend (bridge-layer asset).
 *
 * Renders one D3D8-style draw command (one FVF layout + one vertex buffer +
 * one texture + the shader constants the fixed-function generator emits) into
 * an offscreen RGBA8 image and reads the pixels back.
 *
 * r17 shape: the renderer now owns a *persistent* context.  Instance, device,
 * queue, command pool, render pass, descriptor set layout, pipeline layout and
 * the host-visible buffers are created once on first use and reused for every
 * draw; shader modules, pipelines and render targets are cached by content
 * key (SPIR-V hash, vertex-layout signature, blend state) and by size.  A
 * per-draw call therefore records one command buffer and waits one fence --
 * no re-initialisation.  `mz_vk_shutdown()` tears it all down deterministically.
 *
 * Deliberately Vulkan 1.0 only (no dynamic rendering, no sync2, no descriptor
 * indexing); negative viewport height is used when VK_KHR_maintenance1 is
 * present and falls back to row-flipping on readback otherwise, so the output
 * is always top-down like D3D.  Viewport and scissor are dynamic state, so one
 * pipeline serves every render-target size.
 *
 * Pure C11, loader resolved dynamically (no link-time dependency on
 * vulkan-1.dll / libvulkan), no guest pointers, no SDL.  Not thread-safe: call
 * from the render thread only.
 */
#ifndef MZ_VK_H
#define MZ_VK_H

#include <stdint.h>
#include <stddef.h>
#include "mz_shadergen.h"   /* mz_sg_layout_t */

#ifdef __cplusplus
extern "C" {
#endif

/* Descriptor set 0 layout emitted by mz_sm2glsl (same as recomp-kit):
 *   binding 0  VSC  uniform  vertex constants   (8 * vec4  = 128 B)
 *   binding 1  VSP  uniform  vertex params       (vec4 halfpix, vec4 ascale[16], ivec4 bgra = 288 B)
 *   binding 2  PSC  uniform  pixel constants     (2 * vec4  = 32 B)
 *   binding 3  PSP  uniform  pixel params        (48 B)
 *   binding 4  tx0  combined image sampler       (fragment stage)
 */
#define MZ_VK_VSC_SIZE 128u
#define MZ_VK_VSP_SIZE 288u
#define MZ_VK_PSC_SIZE  32u
#define MZ_VK_PSP_SIZE  48u

/* Pipeline-affecting state.  All-zero is the opaque, r16 behaviour, so an
 * existing caller that leaves the pointer NULL renders exactly as before.
 * Blend factors are VkBlendFactor values (0..18); the shim maps D3DBLEND. */
typedef struct {
    uint8_t blend_enable;   /* 0 = write straight through */
    uint8_t src_blend;      /* VkBlendFactor, used when blend_enable */
    uint8_t dst_blend;      /* VkBlendFactor */
    uint8_t pad;
    /* Depth state (D3D8 ZENABLE / ZWRITEENABLE / ZFUNC).  All-zero keeps the
     * original r16 behaviour: depth test off, no depth writes. */
    uint8_t depth_test;     /* 0 = off (ALWAYS), 1 = depth test enabled */
    uint8_t depth_write;    /* 0 = off, 1 = write passing fragments */
    uint8_t depth_compare;  /* VkCompareOp (0=NEVER .. 7=ALWAYS) */
    uint8_t pad2;
} mz_vk_pipe_t;

typedef struct {
    uint32_t width, height;         /* render target size in pixels */

    const uint8_t *vs_spv; size_t vs_spv_len;
    const uint8_t *ps_spv; size_t ps_spv_len;

    const uint8_t *vs_const;        /* MZ_VK_VSC_SIZE bytes */
    const uint8_t *vs_param;        /* MZ_VK_VSP_SIZE bytes */
    const uint8_t *ps_const;        /* MZ_VK_PSC_SIZE bytes */
    const uint8_t *ps_param;        /* MZ_VK_PSP_SIZE bytes */

    const uint8_t *tex_rgba;        /* tex_w*tex_h*4 RGBA8; NULL => 1x1 white */
    uint32_t tex_w, tex_h;

    const uint8_t *verts;           /* vertices laid out per `layout` */
    uint32_t vert_count, vert_stride;
    const mz_sg_layout_t *layout;   /* from mz_sg_fvf_layout() */

    /* Clear colour as RGBA bytes: r<<24 | g<<16 | b<<8 | a. */
    uint32_t clear;

    /* Pipeline state; NULL => opaque, no blend. */
    const mz_vk_pipe_t *pipe;

    /* Sampler selection (r18, for the shim): 0 = nearest/clamp, which keeps
     * the r16/r17 behaviour when left zeroed.  1 = linear min/mag.  Address:
     * 0 = clamp-to-edge, 1 = repeat/wrap, 2 = mirrored repeat. */
    uint8_t sampler_filter;
    uint8_t sampler_addr_u;
    uint8_t sampler_addr_v;
    uint8_t sampler_pad;

    /* Texture content identity (r22).  0 = always upload.  Non-zero: when the
     * same key and size were the last texture uploaded, the staging copy and
     * GPU upload are skipped.  The caller must supply a different key whenever
     * the pixels change (the shim hashes the converted RGBA8 bytes). */
    uint64_t tex_key;

    /* Second texture stage (stage 1, sampled with TEXCOORD1), e.g. the hover
     * highlight's radial glow multiplied over the stage-0 mask.  NULL => a
     * 1x1 white texture, which makes a stage-1 MODULATE a no-op.  The
     * sampler1_* fields mirror sampler_filter/sampler_addr_u/v for stage 1. */
    const uint8_t *tex1_rgba;
    uint32_t tex1_w, tex1_h;
    uint64_t tex1_key;
    uint8_t sampler1_filter;
    uint8_t sampler1_addr_u;
    uint8_t sampler1_addr_v;
    uint8_t sampler1_pad;

    /* Optional precomputed mz_sg_code_key() of vs_spv / ps_spv.  The pipeline
     * cache is keyed by these hashes; supplying them avoids hashing the
     * SPIR-V byte by byte on every triangle.  0 = compute from the bytes. */
    uint64_t vs_key, ps_key;
} mz_vk_draw_t;

/* Build the persistent context.  Idempotent; returns 0 when a device is
 * usable.  `mz_vk_offscreen` calls this implicitly, so an explicit call is
 * only needed to surface an error early or to retry after teardown. */
int  mz_vk_init(char *err, size_t errlen);

/* Destroy device, cached pipelines/targets and every buffer.  Safe to call
 * when nothing is initialised; a later draw re-creates the context. */
void mz_vk_shutdown(void);

/* 1 once the persistent context is live. */
int  mz_vk_ready(void);

typedef struct {
    uint32_t ctx_inits;          /* times instance+device were built */
    uint32_t draws;              /* mz_vk_offscreen calls that rendered */
    uint32_t pipelines_created;  /* vkCreateGraphicsPipelines calls */
    uint32_t pipeline_hits;      /* draws served from the pipeline cache */
    uint32_t shaders_created;    /* vkCreateShaderModule calls */
    uint32_t shader_hits;
    uint32_t targets_created;    /* image+view+framebuffer sets built */
    uint32_t target_hits;
    uint32_t tex_uploads;        /* whole-texture re-uploads */
} mz_vk_stats_t;

void mz_vk_get_stats(mz_vk_stats_t *out);
void mz_vk_reset_stats(void);

/* Render the draw into rgba_out (width*height*4 bytes, top-down rows, row 0 =
 * D3D top).  Returns 0 on success; -1 on failure with a message in err. */
int mz_vk_offscreen(const mz_vk_draw_t *d, uint8_t *rgba_out, char *err, size_t errlen);

/* Frame-batched variant, for callers that submit one primitive at a time:
 *
 *   mz_vk_frame_begin(w, h, clear_rgba, err, errlen);
 *   for each triangle: mz_vk_frame_draw(&d, err, errlen);
 *   mz_vk_frame_end(rgba_out, err, errlen);
 *
 * begin clears the cached target once; each draw appends a triangle to that
 * same target with a LOAD render pass; end copies the finished image back.
 * Nested/overlapping frames are not supported.  `d->width/height` are ignored
 * for draws (the frame's size wins); every other field is used as in
 * mz_vk_offscreen.  Returns 0 on success, -1 with a message in err. */
int mz_vk_frame_begin(uint32_t w, uint32_t h, uint32_t clear_rgba,
                      char *err, size_t errlen);
int mz_vk_frame_draw(const mz_vk_draw_t *d, char *err, size_t errlen);
int mz_vk_frame_end(uint8_t *rgba_out, char *err, size_t errlen);

/* Window presentation (Vulkan 1.0 + VK_KHR_surface + VK_KHR_swapchain).
 *
 * The offscreen path is unchanged.  When a surface is attached, a frame is
 * finished with mz_vk_frame_present() instead of mz_vk_frame_end(): the
 * finished image is blitted into the acquired swapchain image (scaled to the
 * swapchain extent) and presented; no CPU readback happens.
 *
 *   mz_vk_instance()          VkInstance as void*, NULL before init.  Create
 *                             a VkSurfaceKHR from your window with it (e.g.
 *                             SDL_Vulkan_CreateSurface).
 *   mz_vk_surface_set()       hand the surface over; the context takes
 *                             ownership and destroys it on teardown/replace.
 *                             width/height are used only when the surface
 *                             has no currentExtent (headless).
 *   mz_vk_surface_headless()  create a VK_EXT_headless_surface + swapchain; for
 *                             exercising the present path without a display.
 *   mz_vk_present_active()    1 once a swapchain exists.
 *   mz_vk_present_size()      current swapchain extent.
 *   mz_vk_present_picture()   where the aspect-fitted frame sits inside the
 *                             swapchain (x,y,w,h in extent pixels, plus the
 *                             extent itself), for mouse/touch mapping.
 *   mz_vk_frame_present()     present the active frame (replaces frame_end). */
void *mz_vk_instance(void);
int   mz_vk_surface_set(void *vk_surface, uint32_t width, uint32_t height,
                        char *err, size_t errlen);
int   mz_vk_surface_headless(uint32_t width, uint32_t height,
                             char *err, size_t errlen);
int   mz_vk_present_active(void);
int   mz_vk_present_size(uint32_t *w, uint32_t *h);
int   mz_vk_present_picture(int *x, int *y, int *w, int *h,
                            uint32_t *surf_w, uint32_t *surf_h);
int   mz_vk_frame_present(char *err, size_t errlen);

/* Name of the device used by the last successful call ("?" before any). */
const char *mz_vk_last_device(void);

/* 1 if the last call used VK_KHR_maintenance1 negative viewport height. */
int mz_vk_last_flipped(void);

#ifdef __cplusplus
}
#endif
#endif /* MZ_VK_H */
