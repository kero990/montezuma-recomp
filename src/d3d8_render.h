/*
 * d3d8_render.h - game-independent D3D8 presentation abstraction.
 *
 * This is the seam for route B: the D3D8 shim records one mz_draw_cmd_t per
 * triangle and hands it to a registered backend.  The default backend is the
 * existing CPU rasteriser, so current Linux builds behave exactly as before.
 * A future Metal / Vulkan / WebGPU backend registers itself here and receives
 * vertices + a render-state snapshot + transforms + viewport + texture handle,
 * the same shape recomp-kit's host_d3d_draw uses.
 *
 * Nothing in this header may name a particular game or a particular GPU API.
 */
#ifndef D3D8_RENDER_H
#define D3D8_RENDER_H

#include <stdint.h>

/* One vertex exactly as D3D8's FVF layout is read by the shim.  Positions are
 * pre-transform (world space) when rhw != 1 is reached through MVP; XYZRHW
 * input is already in screen space.  `iw` is 1/w after the perspective divide,
 * 1.0 for pre-transformed input. */
typedef struct {
    float    x, y, z, rhw;
    uint32_t diffuse;
    float    u, v;      /* TEXCOORD0 (stage 0) */
    float    u1, v1;    /* TEXCOORD1 (stage 1); zero when the FVF has one UV set */
    float    iw;
} mz_draw_vertex_t;

/* Render-state snapshot.  A GPU backend needs all of it to reproduce fixed
 * function texturing and blending without reading guest memory itself. */
typedef struct {
    uint32_t texture;                 /* guest VA of the stage-0 texture, 0 = none */
    uint32_t texture1;                /* guest VA of the stage-1 texture, 0 = none */
    uint32_t fvf;                     /* D3DFVF_* bits (SetVertexShader carries FVF here) */
    uint32_t texop[2], texarg1[2], texarg2[2];
    uint32_t alphaop[2], alphaarg1[2], alphaarg2[2];
    uint32_t texlin[2];               /* D3DTEXF_LINEAR on min/mag for the stage */
    /* Texture address mode, raw D3DTADDRESS_* value from SetTextureStageState.
     * NOTE: the CPU raster's addr_coord interprets these as 2/4=CLAMP,
     * 3=MIRROR, everything else=WRAP -- which is the reverse of the standard
     * D3D8 enum (2=MIRROR, 3=CLAMP).  We record the raw guest value here and
     * let d3d8_rs_map convert it to the D3D9 sampler value that reproduces the
     * CPU raster's actual sampling.  See the comment there. */
    uint32_t texaddu[2], texaddrv[2];
    uint32_t srcblend, dstblend, alphablend;
    uint32_t alphatest, alpharef, alphafunc;
    uint32_t zenable, zwrite, zfunc;
    uint32_t cull;
    uint32_t texfactor;
} mz_draw_state_t;

/* One triangle command.  `device` is an opaque handle for the CPU backend only;
 * GPU backends must not use it and must work from mvp/viewport/state alone. */
typedef struct {
    void            *device;
    uint32_t         prim_type;       /* D3DPT_* that produced the triangle */
    float            mvp[16];         /* row-major world*view*projection */
    int32_t          vp_x, vp_y;
    uint32_t         vp_w, vp_h;
    float            vp_minz, vp_maxz;
    mz_draw_vertex_t v[3];
    mz_draw_state_t  st;
} mz_draw_cmd_t;

typedef void (*mz_render_draw_fn)(void *ctx, const mz_draw_cmd_t *cmd);
typedef void (*mz_render_frame_fn)(void *ctx, uint32_t frame_no);
/* Return 1 when the backend presented the frame itself; the shim then skips
 * the guest framebuffer -> SDL_RenderCopy blit.  Return 0 to keep it. */
typedef int  (*mz_render_present_fn)(void *ctx);

typedef struct {
    const char          *name;
    void                *ctx;
    mz_render_draw_fn    draw;
    mz_render_frame_fn   frame;      /* optional */
    mz_render_present_fn present;    /* optional */
} mz_render_backend_t;

/* Register a GPU-style backend.  Passing NULL restores the CPU raster path. */
void mz_render_register(const mz_render_backend_t *be);

/* Install the fallback used when no backend is registered.  The D3D8 shim
 * calls this once with its CPU raster adapter; it is not a public GPU hook. */
void mz_render_set_cpu_draw(mz_render_draw_fn fn, void *ctx);

/* Record D3DCLEAR_TARGET's colour (AARRGGBB) for GPU backends that render
 * offscreen and composite their target into the shim's back buffer. */
void mz_render_clear(uint32_t argb);
uint32_t mz_render_clear_color(void);

/* The shim also exposes its back buffer to a GPU backend that has no surface
 * of its own yet: a backend renders offscreen, reads back, and composites its
 * pixels into this buffer; the shim's normal SDL blit then presents it.  The
 * callback is installed by the shim, so guest memory stays behind this seam. */
typedef int (*mz_render_fb_fn)(uint8_t **px, uint32_t *w, uint32_t *h,
                               uint32_t *pitch);
void mz_render_set_fb(mz_render_fb_fn fn);
int  mz_render_fb(uint8_t **px, uint32_t *w, uint32_t *h, uint32_t *pitch);

const mz_render_backend_t *mz_render_active(void);

/* Called from the shim.  These never fail and are cheap when the CPU path is
 * active (one indirect call per triangle). */
void mz_render_submit(const mz_draw_cmd_t *cmd);
void mz_render_frame(uint32_t frame_no);
int  mz_render_present(void);

/* Counters for verifying that a backend actually consumed the draws. */
void mz_render_stats(uint64_t *submitted, uint64_t *cpu, uint64_t *backend);

/* Forward one command to the installed CPU fallback.  Observe-only
 * backends (e.g. trace) call this so the picture stays unchanged. */
void mz_render_cpu_draw(const mz_draw_cmd_t *cmd);

#endif /* D3D8_RENDER_H */
