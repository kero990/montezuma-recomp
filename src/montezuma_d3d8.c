/*
 * montezuma_d3d8.c - Direct3D 8 shim for the Montezuma recompilation.
 *
 * The game (MSVC6, 2006) loads d3d8.dll at runtime via
 *   LoadLibraryA("D3D8.DLL") -> GetProcAddress("Direct3DCreate8") -> cdecl(0xDC)
 * and drives IDirect3D8 / IDirect3DDevice8 via thiscall COM vtable calls.
 * win32hle's stock d3d.c only covers DirectX 6 (IDirect3D3), so this is a fresh
 * D3D8 object model on the same hle_com_* machinery -- no Wine, no 32-bit host.
 *
 * Rendering: a CPU rasteriser draws transformed (XYZRHW) textured/coloured
 * triangles into a guest-memory RGBA8888 backbuffer, published through
 * hle_gdi_window_surface() so screen.c shows it with SDL_RenderCopy (which is
 * GPU/OpenGL-accelerated on Linux). A GL backend can later replace rasterise()
 * without touching the COM layer.
 *
 * Guest pointers are uint32_t VAs; all host objects live in guest memory via
 * hle_alloc / hle_com_new (based-mode requirement). stdcall args via A32(n):
 * A32(0)=this. RET(v, argc) sets eax and unwinds argc args.
 *
 * HLE_D3D8TRACE=1 logs every method actually called -- use it to focus effort.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <time.h>

#include "win32hle.h"
#include "recomp_types.h"
#include "d3d8_render.h"
#include "mz_trace.h"
#include "mz_perf.h"
#include "mz_tex_handle.h"
#include "mz_vk_backend.h"

/* ---- D3D8 constants (Wine d3d8types.h) ---- */
#define D3D_OK                  0
#define S_OK                    0
#define D3DERR_INVALIDCALL      0x88760096u
#define D3DERR_NOTAVAILABLE     0x8876009Au
#define E_NOINTERFACE           0x80004002u

#define D3DFMT_UNKNOWN      0
#define D3DFMT_A8R8G8B8     21
#define D3DFMT_X8R8G8B8     22
#define D3DFMT_R5G6B5       23
#define D3DFMT_X1R5G5B5     24
#define D3DFMT_A1R5G5B5     25
#define D3DFMT_A4R4G4B4     26
#define D3DFMT_R8G8B8       20
#define D3DFMT_L8           50
#define D3DFMT_A8           28
#define D3DFMT_A8L8         51
#define D3DFMT_D16          80

#define D3DDEVTYPE_HAL      1
#define D3DDEVTYPE_REF      2

#define D3DCLEAR_TARGET     1
#define D3DCLEAR_ZBUFFER    2
#define D3DCLEAR_STENCIL    4

#define D3DPT_POINTLIST     1
#define D3DPT_LINELIST      2
#define D3DPT_LINESTRIP     3
#define D3DPT_TRIANGLELIST  4
#define D3DPT_TRIANGLESTRIP 5
#define D3DPT_TRIANGLEFAN   6

#define D3DFVF_XYZ          0x0002
#define D3DFVF_XYZRHW       0x0004
#define D3DFVF_NORMAL       0x0010
#define D3DFVF_DIFFUSE      0x0040
#define D3DFVF_SPECULAR     0x0080
#define D3DFVF_TEX1         0x0100
#define D3DFVF_TEX2         0x0200
#define D3DFVF_TEX3         0x0300
#define D3DFVF_TEX4         0x0400
#define D3DFVF_TEXCOUNT_MASK 0x0F00
#define D3DFVF_TEXCOUNT_SHIFT 8

/* D3DRENDERSTATETYPE values as declared in d3d8types.h. These used to be
 * invented (ALPHATESTENABLE 0x0D, ALPHAREF 0x0E) and the error was invisible
 * for a long time: 0x0D is ZWRITEENABLE and 0x0E is unused, so the game's
 * "alpha test on, ref 128" pair landed in fields nothing ever read and every
 * cut-out sprite was drawn as an opaque rectangle. */
#define D3DRS_ZENABLE       7
#define D3DRS_ZWRITEENABLE  14
#define D3DRS_ALPHATESTENABLE 15
#define D3DRS_SRCBLEND      19
#define D3DRS_DESTBLEND     20
#define D3DRS_CULLMODE      22
#define D3DRS_ZFUNC         23
#define D3DRS_ALPHAREF      24
#define D3DRS_ALPHAFUNC     25
#define D3DRS_DITHERENABLE  26
#define D3DRS_ALPHABLENDENABLE 27
#define D3DRS_LIGHTING      137
#define D3DRS_TEXTUREFACTOR 156

/* D3DCMPFUNC */
#define D3DCMP_NEVER        1
#define D3DCMP_LESS         2
#define D3DCMP_EQUAL        3
#define D3DCMP_LESSEQUAL    4
#define D3DCMP_GREATER      5
#define D3DCMP_NOTEQUAL     6
#define D3DCMP_GREATEREQUAL 7
#define D3DCMP_ALWAYS       8

#define D3DTSS_COLOROP      1
#define D3DTSS_COLORARG1    2
#define D3DTSS_COLORARG2    3
#define D3DTSS_ALPHAOP      4
#define D3DTSS_ALPHAARG1    5
#define D3DTSS_ALPHAARG2    6
#define D3DTOP_SELECTARG1   1
#define D3DTOP_SELECTARG2   2
#define D3DTOP_MODULATE     4
#define D3DTOP_DISABLE      17
#define D3DTA_DIFFUSE       0
#define D3DTA_TEXTURE       1
#define D3DTA_TFACTOR       3

/* GUID d1 values (first DWORD of IID, little-endian in memory) */
#define IID_D3D8_D1       0x1DD9E8DAu
#define IID_DEVICE8_D1    0x7385E5DFu
#define IID_SURFACE8_D1   0xB96EEBCAu
#define IID_TEXTURE8_D1   0xE4CDD575u
#define IID_VB8_D1        0x8AEEEAC7u
#define IID_SWAPCHAIN8_D1 0x928C088Bu
#define IID_BASTEX8_D1    0xB4211CFAu

/* The singleton IDirect3D8 object VA, filled by hle_d3d8_init(). */
uint32_t hle_d3d8_obj;

/* ---- tracing ---- */
static int g_trace = -1;
extern uint32_t g_rt_frame;
static uint32_t g_trace_from, g_trace_to = 0xFFFFFFFFu;
/* HLE_D3D8TRACE logs every call, which is far too much for a whole session;
 * MONTEZUMA_TRACE_FROM/TO restrict that to a frame window so a single frame's
 * ordered call list can be read end to end. */
static int trace(void) {
    if (g_trace < 0) {
        g_trace = getenv("HLE_D3D8TRACE") != NULL;
        const char *f = getenv("MONTEZUMA_TRACE_FROM");
        const char *t = getenv("MONTEZUMA_TRACE_TO");
        if (f) g_trace_from = (uint32_t)atoi(f);
        if (t) g_trace_to   = (uint32_t)atoi(t);
    }
    if (!g_trace) return 0;
    return g_rt_frame >= g_trace_from && g_rt_frame <= g_trace_to;
}
#define T(...) do { if (trace()) fprintf(stderr, "[d3d8] " __VA_ARGS__); } while (0)
#define W(...) fprintf(stderr, "[d3d8] " __VA_ARGS__)

/* ---- object state (host state block referenced by MEM32(obj+8)) ----
 * Every object is an hle_com_new: [vtable][refcount][stateVA]. The state block
 * is a hle_alloc in guest memory whose first word is the kind. */
enum { K_D3D8=1, K_DEVICE8, K_TEXTURE8, K_SURFACE8, K_VB8, K_SWAPCHAIN8, K_IB8 };
/* vtable pointers are built in hle_d3d8_init() (after gen.h is included) and
 * cached here, because COM objects are created in methods defined before the
 * generated vtable arrays appear in this file. */
static uint32_t g_vt_D3D8, g_vt_Device8, g_vt_Texture8;
static uint32_t g_vt_Surface8, g_vt_VB8, g_vt_SwapChain8;
static uint32_t state_of(uint32_t o) { return MEM32(o + 8); }
static uint32_t new_obj8(uint32_t vt, uint32_t kind, uint32_t sz) {
    uint32_t o = hle_com_new(vt, 12);
    uint32_t st = hle_va(hle_alloc(sz ? sz : 32));
    MEM32(st) = kind; MEM32(st + 4) = o;
    MEM32(o + 8) = st;
    return o;
}
#define STKIND(o) MEM32(state_of(o))

/* A surface's pixels live in a guest alloc; a texture owns one or more surfaces.
 * Surface state layout (offsets from state VA):
 *   +0 kind  +4 self  +8 pixelsVA  +12 w  +16 h  +20 pitch  +24 format
 *   +28 bytesPerPixel  +32 isRenderTarget */
#define SURF_PX(st)   MEM32((st)+8)
#define SURF_W(st)    MEM32((st)+12)
#define SURF_H(st)    MEM32((st)+16)
#define SURF_PITCH(st)MEM32((st)+20)
#define SURF_FMT(st)  MEM32((st)+24)
#define SURF_BPP(st)  MEM32((st)+28)

static int bpp_of(uint32_t fmt) {
    switch (fmt) {
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: return 4;
    case D3DFMT_R5G6B5: case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5:
    case D3DFMT_A4R4G4B4: return 2;
    case D3DFMT_R8G8B8: return 3;
    case D3DFMT_L8: case D3DFMT_A8: return 1;
    /* D3DFMT_A8L8 (51) is 16-bit luminance+alpha, not the 8-bit D3DFMT_A8 (28):
     * misreading it as one byte per pixel gave the lock chain its striped
     * mask (see the lock-chain note in docs/NOTES.md). */
    case D3DFMT_A8L8: return 2;
    default: return 4;
    }
}
static uint32_t make_surface(uint32_t vt, uint32_t w, uint32_t h, uint32_t fmt, uint32_t pitch) {
    uint32_t o = new_obj8(vt, K_SURFACE8, 40);
    uint32_t st = state_of(o);
    if (!pitch) pitch = w * bpp_of(fmt);
    uint32_t px = hle_va(hle_alloc(pitch * h));
    SURF_PX(st) = px; SURF_W(st) = w; SURF_H(st) = h;
    {   /* MONTEZUMA_SURFTRACE: which formats the game allocates decides whether
         * CopyRects has to convert (palettized / luminance) or may memcpy. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_SURFTRACE") != NULL) : on;
        if (on) fprintf(stderr, "[surf] obj=%08X %ux%u fmt=%u bpp=%u\n", o, w, h, fmt, bpp_of(fmt));
    }
    SURF_PITCH(st) = pitch; SURF_FMT(st) = fmt; SURF_BPP(st) = bpp_of(fmt);
    return o;
}

/* ---- texture-handle table hooks (bridge asset; dormant by default) ----
 * Feed the guest-VA -> resource-id table from the shim's real texture
 * lifecycle.  Pure bookkeeping: no guest memory read/written, no pixel
 * changes, so the CPU raster and trace digest are unaffected.  Every
 * hook is gated by MONTEZUMA_TEXTRACK (cached once) so the default run
 * stays byte-for-byte identical to r12. */
static int textrack_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *be = getenv("MONTEZUMA_RENDER_BACKEND");
        on = (getenv("MONTEZUMA_TEXTRACK") != NULL) ||
             (be && (!strcmp(be, "vk") || !strcmp(be, "vkprobe")));
    }
    return on;
}
/* A fresh texture: register tex (texture object VA) with the metadata
 * of its level-0 surface. */
static void textrack_create(uint32_t tex, uint32_t surf) {
    if (!textrack_on()) return;
    uint32_t ss = state_of(surf);
    mz_tex_register(tex, SURF_PX(ss), SURF_W(ss), SURF_H(ss),
                    SURF_PITCH(ss), SURF_BPP(ss), SURF_FMT(ss));
}
/* Pixel bytes were (re)written in place: signal a GPU re-upload. */
static void textrack_touch(uint32_t tex) {
    if (!textrack_on() || !tex) return;
    mz_tex_touch(tex);
}
/* COM object Release: drop the entry only when the refcount hits zero
 * and the object actually was a texture (d3res_Release is shared by
 * Surface/VB/SwapChain/Texture). Releasing 3->2 must NOT invalidate. */
static void textrack_release(uint32_t obj, uint32_t refs) {
    if (!textrack_on() || !obj || refs) return;
    if (STKIND(obj) == K_TEXTURE8) mz_tex_invalidate(obj);
}

/* ---- device state ---- */
typedef struct {
    uint32_t self;
    uint32_t w, h;                 /* backbuffer dimensions */
    uint32_t fb_va;                /* guest RGBA8888 backbuffer */
    uint32_t fb_pitch;
    uint32_t cur_tex;              /* texture object VA bound to stage 0 */
    uint32_t stage_tex[8];         /* per-stage texture: D3D binds colour AND mask */
    uint32_t fvf;                  /* current vertex shader (FVF) */
    uint32_t stream_vb;            /* stream 0 vertex buffer VA */
    uint32_t stream_stride;
    uint32_t ib;                   /* index buffer VA (SetIndices) */
    int32_t  base_vertex;          /* SetIndices' BaseVertexIndex */
    uint32_t texop[8], texarg1[8], texarg2[8];
    uint32_t alphaop[8], alphaarg1[8], alphaarg2[8];
    /* D3DTADDRESS_* per stage; WRAP(1) is the D3D default and this game leans
     * on it -- glyph/icon quads hand us UVs around 2.3, and clamping those
     * samples a single edge texel, which is why whole sprites came out solid. */
    uint32_t texaddu[8], texaddrv[8];
    /* 1 when the stage asked for D3DTEXF_LINEAR on min or mag. D3D8 defaults
     * to POINT, and the game leaves most stages at the default; only the 2D
     * art that is meant to be magnified (newspaper, cutscenes) opts in. */
    uint32_t texlin[8];
    uint32_t srcblend, dstblend, alphablend, alphatest, alpharef, alphafunc;
    uint32_t zwrite, zfunc, dither, texfactor;   /* texfactor defaults to white */
    uint32_t lighton, zenable, cull;
    uint32_t prim_count;
    /* Fixed-function T&L. D3D8 matrices are row-major and vertices are row
     * vectors, so a vertex is clip = (x,y,z,1) * W * V * P. mvp is the product
     * kept ready because DrawIndexedPrimitive runs 586k times in 25 s. */
    float mw[16], mv[16], mp[16], mvp[16];
    int   mvp_dirty;
    int32_t  vp_x, vp_y;           /* D3DVIEWPORT8 */
    uint32_t vp_w, vp_h;
    float    vp_minz, vp_maxz;
} d3d_dev_t;
static d3d_dev_t *DEV(void) { return (d3d_dev_t *)hle_ptr(MEM32(A32(0) + 8) + 8); }

/* device state block: +0 kind +4 self +8.. d3d_dev_t (d3d_dev_t.self at +8) */
#define DEVOFF 8
static d3d_dev_t *devstate(uint32_t o) { return (d3d_dev_t *)hle_ptr(state_of(o) + DEVOFF); }

/* ---- the backbuffer / presentation ---- */
static uint32_t g_fb_va;
/* Debug counters: a triangle can be culled, degenerate, off-screen or drawn
 * over by a later Clear, and all four look the same in a dumped frame. These
 * say which. */
static unsigned long long g_tris_in, g_tris_drawn, g_px_drawn;
static int g_flat;   /* MONTEZUMA_FLAT=1: ignore textures, draw solid white */
/* Per-texture pixel accounting. A blank final frame with 100% coverage means
 * the pixels are being painted black, and only this tells which texture did it. */
static struct { uint32_t tex; unsigned long long px, nb; } g_texstat[24];
static int g_ntexstat;
/* last pixel actually written: the thing painting over everything is the last
 * draw, not the first, so remember it */
static uint32_t g_last_tex, g_last_col, g_last_blend;
uint32_t g_rt_frame;   /* frames presented so far; drives the frame-scoped trace */
/* Ring of the last texture binds, printed whenever a triangle arrives with no
 * texture at all: tells us whether the bind was lost just before the draw or
 * never happened in the first place. */
typedef struct { uint32_t frame, stage, tex; } bindrec_t;
static bindrec_t g_bindring[8];
static int g_bindring_n, g_bindring_pos;
static const char *g_drawfn = "?";
static uint32_t g_cur_prim = 0;    /* D3DPT_* of the draw in flight, for render cmds */

static void bind_push(uint32_t stage, uint32_t tex) {
    extern uint32_t g_rt_frame;
    g_bindring[g_bindring_pos].frame = g_rt_frame;
    g_bindring[g_bindring_pos].stage = stage;
    g_bindring[g_bindring_pos].tex   = tex;
    g_bindring_pos = (g_bindring_pos + 1) % 8;
    if (g_bindring_n < 8) g_bindring_n++;
}
static void bind_dump(const char *why, uint32_t tex) {
    fprintf(stderr, "[ring] %s draw=%s tex=%08X\n", why, g_drawfn, tex);
    for (int i = 0; i < g_bindring_n; i++) {
        int k = (g_bindring_pos - 1 - i + 16) % 8;
        fprintf(stderr, "[ring]   -%d f=%u stage=%u tex=%08X\n",
                i, g_bindring[k].frame, g_bindring[k].stage, g_bindring[k].tex);
    }
}
static float g_last_sa;
static void texstat(uint32_t tex, uint32_t col) {
    int i;
    for (i = 0; i < g_ntexstat; i++) if (g_texstat[i].tex == tex) break;
    if (i == g_ntexstat) { if (i == 24) return; g_texstat[i].tex = tex; g_ntexstat++; }
    g_texstat[i].px++;
    if (col & 0x00FFFFFFu) g_texstat[i].nb++;
}
/* The one device the game creates. Resources answer GetDevice() with it, and
 * GetCreationParameters() echoes what CreateDevice was told. Both are stubs
 * that *look* implemented (they return D3D_OK) but leave the out param alone,
 * which the caller dereferences two instructions later -> read of guest VA 0. */
static uint32_t g_dev_obj, g_dev_hwnd, g_dev_flags;
static int g_fb_w, g_fb_h, g_fb_pitch;
static uint8_t *g_stage;            /* host staging for SDL (host malloc, not guest) */
static int g_stage_w, g_stage_h;

/* ---- the device's own cursor ----
 * This game has no cursor sprite in its draw list and sets no Win32 cursor
 * shape: it hands the device a bitmap with SetCursorProperties, and D3D makes
 * that bitmap the pointer (the runtime composites it outside the back buffer,
 * follows the mouse with it and hides the system arrow). The corresponding
 * implementation is the window system's pointer: the bitmap goes to screen.c,
 * which builds an SDL cursor from it, so the pointer the user sees *is* the
 * game's, drawn by the same machinery that draws any pointer. With these three
 * as stubs the game had no pointer at all. */
static uint32_t g_cur_surf;          /* surface VA holding the bitmap, 0: none */
static int g_cur_hot_x, g_cur_hot_y, g_cur_x, g_cur_y, g_cur_vis;

static void dv_SetCursorProperties(void) {   /* (this, hotX, hotY, pSurface) */
    int hx = (int)A32(1), hy = (int)A32(2);
    uint32_t surf = A32(3);
    /* Written once per change, not per frame: which bitmap the pointer gets, and
     * when it gets another, is the answer to "why is the pointer this shape". */
    if (surf != g_cur_surf || hx != g_cur_hot_x || hy != g_cur_hot_y) {
        uint32_t cst = surf ? state_of(surf) : 0;
        W("SetCursorProperties hot=(%d,%d) surf=%08X %ux%u bpp=%u\n", hx, hy, surf,
          cst ? SURF_W(cst) : 0, cst ? SURF_H(cst) : 0, cst ? SURF_BPP(cst) : 0);
    }
    g_cur_hot_x = hx;
    g_cur_hot_y = hy;
    g_cur_surf = surf;
    /* D3D's cursor is visible as soon as a bitmap is set; ShowCursor only
     * toggles it afterwards. This game never calls ShowCursor at all -- it
     * relies on that default, and on the cursor following the mouse. */
    g_cur_vis = 1;
    RET(D3D_OK, 4);
}
static void dv_SetCursorPosition(void) {     /* (this, x, y) */
    /* D3D8 moves the drawn cursor here until the next mouse move. The pointer
     * now belongs to the window system, so there is nothing to forward: warping
     * the desktop's pointer from inside the game would fight the user's hand.
     * The position is still recorded, so a game that does call this is visible
     * in the trace. */
    g_cur_x = (int)A32(1);
    g_cur_y = (int)A32(2);
    T("SetCursorPosition(%d,%d)\n", g_cur_x, g_cur_y);
    RET(D3D_OK, 3);
}
static void dv_ShowCursor(void) {            /* (this, bShow) -> previous */
    int was = g_cur_vis;
    g_cur_vis = A32(1) != 0;
    T("ShowCursor(%d) -> %d\n", g_cur_vis, was);
    RET((uint32_t)was, 2);
}

/* Write one surface's pixels as a P6 PPM. Used to tell whether a texture that
 * renders wrong is wrong in memory already (decoder/copy) or only at sampling. */
static void dump_surface_ppm(const char *path, uint32_t sst) {
    uint32_t w = SURF_W(sst), h = SURF_H(sst), pitch = SURF_PITCH(sst);
    const uint8_t *px = (const uint8_t *)hle_ptr(SURF_PX(sst));
    static uint8_t row[3 * 4096];
    if (!px || !w || !h || w > 4096 || pitch > 16384) return;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    uint32_t bpp = SURF_BPP(sst);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = px + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; x++) {
            if (bpp >= 4) { row[3*x]=s[4*x+2]; row[3*x+1]=s[4*x+1]; row[3*x+2]=s[4*x]; }
            else { row[3*x]=row[3*x+1]=row[3*x+2]=s[x*bpp]; }
        }
        fwrite(row, 1, 3u * w, f);
    }
    fclose(f);
    if (bpp >= 4) {
        char ap[600];
        FILE *fa;
        snprintf(ap, sizeof ap, "%s.alpha.ppm", path);
        fa = fopen(ap, "wb");
        if (fa) {
            fprintf(fa, "P5\n%u %u\n255\n", w, h);
            for (uint32_t y = 0; y < h; y++) {
                const uint8_t *s = px + (size_t)y * pitch;
                for (uint32_t x = 0; x < w; x++) row[x] = s[4*x+3];
                fwrite(row, 1, w, fa);
            }
            fclose(fa);
        }
    }
    fprintf(stderr, "[texdump] %s: %ux%u bpp=%u\n", path, w, h, bpp);
}

/* MONTEZUMA_DUMP=<path>: write that many frames' worth of proof to <path> as a
 * binary PPM (P6) and print what is in it. Without a display (SDL_VIDEODRIVER=
 * dummy, a headless box, CI) the window is the only place a frame would ever be
 * seen, so this is how a run is checked for "did it draw anything". The count of
 * distinct colours and of pixels that differ from the clear colour are the two
 * numbers that distinguish a real scene from a blank buffer. */
static void dump_ppm(const char *path) {
    uint32_t w = g_fb_w, h = g_fb_h, pitch = g_fb_pitch;
    const uint8_t *fb = (const uint8_t *)hle_ptr(g_fb_va);
    /* Static, not on the stack: this runs inside lifted code, whose host stack
     * frames are already deep, and a 16 KB histogram here tipped it over. */
    static uint8_t seen[4096], row[3 * 2048];
    if (!fb || !w || !h) { fprintf(stderr, "[dump] no framebuffer\n"); return; }
    if (w > 2048) { fprintf(stderr, "[dump] %u wide, refusing\n", w); return; }
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "[dump] %s: %s\n", path, strerror(errno)); return; }
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    memset(seen, 0, sizeof seen);
    uint32_t nonzero = 0, colours = 0;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src = fb + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = src + 4u * x;      /* B,G,R,A in memory */
            row[3 * x] = p[2]; row[3 * x + 1] = p[1]; row[3 * x + 2] = p[0];
            /* 4 bits per channel = 12-bit key, so 4096 buckets. Five bits each
             * is 15 bits and wrote 28 KB past the end of the array. */
            seen[((uint32_t)p[0] >> 4 << 8) | ((uint32_t)p[1] >> 4 << 4) | (p[2] >> 4)] = 1;
            if (p[0] | p[1] | p[2]) nonzero++;
        }
        fwrite(row, 1, 3u * w, f);
    }
    fclose(f);
    for (int i = 0; i < 4096; i++) colours += seen[i];
    fprintf(stderr, "[dump] %s: %ux%u, %u non-black px (%.1f%%), %u colours"
                    " | tris in=%llu drawn=%llu px=%llu\n",
            path, w, h, nonzero, 100.0 * nonzero / (double)(w * h), colours,
            g_tris_in, g_tris_drawn, g_px_drawn);
    fprintf(stderr, "[last] tex=%08X col=%08X sa=%.2f blend=%03X\n",
            g_last_tex, g_last_col, g_last_sa, g_last_blend);
    for (int i = 0; i < g_ntexstat; i++)
        fprintf(stderr, "[texstat] %08X px=%llu nonblack=%llu (%.1f%%)\n",
                g_texstat[i].tex, g_texstat[i].px, g_texstat[i].nb,
                g_texstat[i].px ? 100.0 * g_texstat[i].nb / g_texstat[i].px : 0.0);
}

/* ---- scripted input -------------------------------------------------------
 * The game's first screen asks for the player name and spins waiting for
 * input, which a headless run can never supply. Actions run through the same
 * host input path the window uses (hle_input_key / hle_input_mouse), so the
 * guest's window procedure and GetCursorPos see what a real user produces.
 *
 *   MONTEZUMA_ACT="700:click:320,318;760:key:13"    frame:kind:arg;...
 *   MONTEZUMA_TYPE=<text> / MONTEZUMA_TYPE_AT=<n>    shorthand: type, then Enter
 *   MONTEZUMA_CLICK=<x,y> / MONTEZUMA_CLICK_AT=<n>  shorthand: one click
 */
typedef struct { uint32_t frame; int kind; int a, b; } act_t;   /* kind: 0 click, 1 key */
static act_t g_acts[64];
static int g_nacts, g_acts_ready, g_act_i;
static int g_up_pending;
static uint32_t g_up_frame;
static int g_up_x, g_up_y;

static void acts_init(void) {
    g_acts_ready = 1;
    const char *list = getenv("MONTEZUMA_ACT");
    if (list) {
        const char *p = list;
        while (*p && g_nacts < 64) {
            uint32_t frame = (uint32_t)strtoul(p, (char **)&p, 10);
            if (*p != ':') break;
            p++;
            if (!strncmp(p, "click:", 6)) {
                p += 6;
                int x = (int)strtol(p, (char **)&p, 10), y = 0;
                if (*p == ',') y = (int)strtol(p + 1, (char **)&p, 10);
                g_acts[g_nacts].frame = frame; g_acts[g_nacts].kind = 0;
                g_acts[g_nacts].a = x; g_acts[g_nacts].b = y; g_nacts++;
            } else if (!strncmp(p, "key:", 4)) {
                p += 4;
                int vk = (int)strtol(p, (char **)&p, 10);
                g_acts[g_nacts].frame = frame; g_acts[g_nacts].kind = 1;
                g_acts[g_nacts].a = vk; g_acts[g_nacts].b = 0; g_nacts++;
            } else break;
            if (*p == ';') p++;
        }
    }
    /* shorthands build on the same list */
    const char *type = getenv("MONTEZUMA_TYPE");
    const char *click = getenv("MONTEZUMA_CLICK");
    const char *ea = getenv("MONTEZUMA_TYPE_AT");
    uint32_t type_at = ea ? (uint32_t)atoi(ea) : 400u;
    if (type && *type) {
        int i;
        for (i = 0; type[i] && g_nacts < 62; i++) {
            int ch = (unsigned char)type[i];
            uint32_t vk = (ch >= 'a' && ch <= 'z') ? (uint32_t)(ch - 'a' + 'A') : (uint32_t)ch;
            g_acts[g_nacts].frame = type_at + (uint32_t)i;
            g_acts[g_nacts].kind = 1; g_acts[g_nacts].a = (int)vk; g_acts[g_nacts].b = 0;
            g_nacts++;
        }
        if (g_nacts < 64) {   /* confirm with Enter */
            g_acts[g_nacts].frame = type_at + (uint32_t)i + 30u;
            g_acts[g_nacts].kind = 1; g_acts[g_nacts].a = 13; g_acts[g_nacts].b = 0;
            g_nacts++;
        }
    }
    if (click && *click) {
        const char *c = getenv("MONTEZUMA_CLICK_AT");
        uint32_t at = c ? (uint32_t)atoi(c) : (type_at + (type ? (uint32_t)strlen(type) : 0) + 60u);
        if (g_nacts < 64) {
            g_acts[g_nacts].frame = at; g_acts[g_nacts].kind = 0;
            g_acts[g_nacts].a = atoi(click);
            const char *cm = strchr(click, ',');
            g_acts[g_nacts].b = cm ? atoi(cm + 1) : 0;
            g_nacts++;
        }
    }
}

static void scripted_input(uint32_t frame) {
    if (!g_acts_ready) acts_init();
    if (g_up_pending && frame >= g_up_frame) {
        g_up_pending = 0;
        hle_input_mouse(0x0202u, g_up_x, g_up_y);          /* WM_LBUTTONUP */
    }
    /* actions are sorted by frame as written; fire in order */
    { static int on = -1; if (on < 0) on = getenv("MONTEZUMA_ACTPROBE") != NULL;
      if (on && g_act_i == 0 && frame == g_acts[0].frame)
          fprintf(stderr, "[act] nacts=%d first=%u,%d,%d\n", g_nacts,
                  g_acts[0].frame, g_acts[0].a, g_acts[0].b); }
    while (g_act_i < g_nacts && g_acts[g_act_i].frame <= frame) {
        act_t *a = &g_acts[g_act_i++];
        { static int on2 = -1; if (on2 < 0) on2 = getenv("MONTEZUMA_ACTPROBE") != NULL;
          if (on2) fprintf(stderr, "[act] fire frame=%u kind=%d a=%d b=%d\n", frame, a->kind, a->a, a->b); }
        if (a->kind == 0) {
            hle_input_mouse(0x0200u, a->a, a->b);          /* WM_MOUSEMOVE */
            hle_input_mouse(0x0201u, a->a, a->b);          /* WM_LBUTTONDOWN */
            g_up_pending = 1; g_up_frame = a->frame + 3u; g_up_x = a->a; g_up_y = a->b;
        } else {
            uint32_t vk = (uint32_t)a->a;
            hle_input_key(1, vk, vk >= 'A' && vk <= 'Z' ? (vk - 'A' + 0x1E) : 0);
            hle_input_key(0, vk, vk >= 'A' && vk <= 'Z' ? (vk - 'A' + 0x1E) : 0);
        }
    }
}

/* MONTEZUMA_DRAWSTAT=1 + MONTEZUMA_DSTAT_AT=<frame> or DSTAT_EVERY=<N>:
 * how many triangles/calls each texture receives in one frame. A 2D screen
 * should submit a few hundred quads per texture; thousands means something is
 * being re-drawn. DSTAT_EVERY is the periodic form for catching a slow build-up. */
#define DSTAT_MAX 256   /* textrack shows ~108 live textures; 24 silently dropped most draws */
static struct { uint32_t tex, tris, calls; } g_dstat[DSTAT_MAX];
static int g_dstat_n;
static void dstat_add(uint32_t tex, uint32_t tris) {
    for (int i = 0; i < g_dstat_n; i++)
        if (g_dstat[i].tex == tex) { g_dstat[i].tris += tris; g_dstat[i].calls++; return; }
    if (g_dstat_n < DSTAT_MAX) {
        g_dstat[g_dstat_n].tex = tex; g_dstat[g_dstat_n].tris = tris;
        g_dstat[g_dstat_n].calls = 1; g_dstat_n++;
    }
}

static void publish_frame(void) {
    static uint32_t nframe;
    nframe++;
    mz_perf_frame(nframe);
    mz_render_frame(nframe);
    {   /* MONTEZUMA_RENDER_STATS=1 dumps abstraction counters each frame. */
        static int stats_on = -1;
        if (stats_on < 0) stats_on = getenv("MONTEZUMA_RENDER_STATS") != NULL;
        if (stats_on) {
            uint64_t sub, cpu, be;
            mz_render_stats(&sub, &cpu, &be);
            fprintf(stderr, "[render] frame=%u submit=%llu cpu=%llu backend=%llu\n",
                    nframe, (unsigned long long)sub, (unsigned long long)cpu,
                    (unsigned long long)be);
        }
    }
    {   /* MONTEZUMA_TEXTRACK: prove the table is fed from real lifecycle
         * events on the ARM64 target (once at frame 2, then every 600). */
        if (textrack_on() && (nframe == 2 || (nframe % 600) == 0)) {
            uint32_t ne=0, mx=0, co=0;
            mz_tex_stats(&ne, &mx, &co);
            fprintf(stderr, "[textrack] frame=%u entries=%u max_id=%u collisions=%u\n",
                    nframe, ne, mx, co);
        }
    }
    if (!g_fb_va) return;
    {
        /* MONTEZUMA_DRAWSTAT=1 + DSTAT_AT=<frame> dumps one frame; + DSTAT_EVERY=N
         * dumps every N frames.  The periodic form is what lets a single run
         * show how draw calls grow from the menu into a level (no need to hit
         * an exact frame number, which shifts with load timing). */
        static int on = -1; static uint32_t at, every;
        if (on < 0) {
            on = getenv("MONTEZUMA_DRAWSTAT") != NULL;
            const char *e = getenv("MONTEZUMA_DSTAT_AT");
            at = e ? (uint32_t)atoi(e) : 0;
            e = getenv("MONTEZUMA_DSTAT_EVERY");
            every = e ? (uint32_t)atoi(e) : 0;
        }
        int dump = on && ((at && nframe == at) ||
                          (every && (nframe % every) == 0));
        if (dump) {
            uint32_t total_calls = 0, total_tris = 0;
            for (int i = 0; i < g_dstat_n; i++) {
                total_calls += g_dstat[i].calls;
                total_tris  += g_dstat[i].tris;
            }
            fprintf(stderr, "[drawstat] frame %u: %d textures calls=%u tris=%u\n",
                    nframe, g_dstat_n, total_calls, total_tris);
            /* Show the top 16 textures by triangle load so the log stays
             * readable with a full-size table.  Selection sort on a small
             * struct; never writes past g_dstat_n. */
            int emitted = 0;
            while (emitted < 16) {
                int best = -1;
                for (int i = 0; i < g_dstat_n; i++)
                    if (g_dstat[i].tris && (best < 0 || g_dstat[i].tris > g_dstat[best].tris))
                        best = i;
                if (best < 0) break;
                fprintf(stderr, "[drawstat]   tex=%08X tris=%u calls=%u\n",
                        g_dstat[best].tex, g_dstat[best].tris, g_dstat[best].calls);
                g_dstat[best].tris = 0;   /* mark consumed; totals already summed */
                emitted++;
            }
        }
        g_dstat_n = 0;   /* per-frame counters: reset after every publish */
    }
    scripted_input(nframe);
    /* MONTEZUMA_FPS=1 prints a throughput line every 300 frames. The software
     * rasteriser's cost is the main thing that decides whether a change is
     * affordable, and eyeballing "it feels slower" is not good enough. */
    {
        static int on = -1;
        if (on < 0) on = getenv("MONTEZUMA_FPS") != NULL;
        if (on) {
            static clock_t t0; static uint32_t f0;
            if (!t0) { t0 = clock(); f0 = nframe; }
            else if (nframe - f0 >= 300) {
                double dt = (double)(clock() - t0) / (double)CLOCKS_PER_SEC;
                fprintf(stderr, "[fps] frame %u  %.1f fps  %.3f s/300f\n",
                        nframe, dt > 0 ? 300.0 / dt : 0.0, dt);
                t0 = clock(); f0 = nframe;
            }
        }
    }
    const char *dump = getenv("MONTEZUMA_DUMP");
    if (dump) {
        uint32_t at = (uint32_t)atoi(getenv("MONTEZUMA_DUMP_AT") ? getenv("MONTEZUMA_DUMP_AT") : "200");
        /* Four consecutive dumps: publish_frame is reached from EndScene and
         * from Present, so a single frame cannot show whether the pixels were
         * cleared before or after they were drawn. */
        if (nframe >= at && nframe < at + 4) {
            char p[512];
            snprintf(p, sizeof p, "%s.%u", dump, nframe - at);
            dump_ppm(p);
        }
    }
    /* screen.c presents the window surface via SDL_RenderCopy -> GPU/OpenGL.
     * hle_gdi_window_surface takes guest-memory pixels directly. */
    if (mz_perf_enabled) {
        uint64_t t0 = mz_perf_now();
        if (!mz_render_present())
            hle_gdi_window_surface((uint8_t *)hle_ptr(g_fb_va), g_fb_w, g_fb_h, g_fb_pitch, 32);
        mz_perf_add(MZ_PERF_PRESENT, mz_perf_now() - t0);
    } else {
        if (!mz_render_present())
            hle_gdi_window_surface((uint8_t *)hle_ptr(g_fb_va), g_fb_w, g_fb_h, g_fb_pitch, 32);
    }
    /* The device's cursor is not part of the back buffer: it *is* the pointer.
     * screen.c turns this bitmap into an SDL cursor, the window system draws it,
     * and the mouse carries it -- D3D8's own arrangement, so no position is
     * passed: a D3D cursor follows the mouse too, and this game never calls
     * SetCursorPosition. Handing over NULL clears it, as SetCursorProperties
     * with no surface does. */
    if (g_cur_surf) {
        uint32_t cst = state_of(g_cur_surf);
        const uint8_t *cpx = cst && SURF_BPP(cst) == 4 ? (const uint8_t *)hle_ptr(SURF_PX(cst)) : NULL;
        hle_screen_hw_cursor(cpx, cpx ? (int)SURF_W(cst) : 0, cpx ? (int)SURF_H(cst) : 0,
                             cpx ? (int)SURF_PITCH(cst) : 0,
                             g_cur_hot_x, g_cur_hot_y, g_cur_vis);
    } else {
        hle_screen_hw_cursor(NULL, 0, 0, 0, 0, 0, 0);
    }
    /* screen.c's window hook is driven by this notification; without it the
     * SDL window exists but never blits the framebuffer (black window). */
    hle_gdi_window_touched();
}

/* ---- colour helpers ---- */
typedef struct { float x, y, z, rhw; } vpos_t;

static uint32_t sample_tex(uint32_t tex_obj, float u, float v, uint32_t diffuse, int linear) {
    { static int once; if (!once) { once = 1; fprintf(stderr, "[SAMPLE] first tex=%08X st=%08X\n", tex_obj, state_of(tex_obj)); } }
    if (!tex_obj || STKIND(tex_obj) != K_TEXTURE8) return diffuse;
    uint32_t st = state_of(tex_obj);
    /* texture state: +0 kind +4 self +8 surface VA */
    uint32_t surf = MEM32(st + 8);
    if (!surf) return diffuse;
    uint32_t sst = state_of(surf);
    uint32_t w = SURF_W(sst), h = SURF_H(sst), pitch = SURF_PITCH(sst);
    uint8_t *px = (uint8_t *)hle_ptr(SURF_PX(sst));
    if (!px || !w || !h) return diffuse;
    /* Texture bookkeeping for the dump tooling. This sits in a per-pixel hot
     * path (a frame samples ~370K texels), so the flags are resolved once: an
     * unconditional getenv() plus a scan of every texture seen so far costs
     * more than the sample itself. */
    static int log_on = -1, log_all;
    if (log_on < 0) {
        log_on = getenv("MONTEZUMA_TEXDUMP") != NULL || getenv("MONTEZUMA_TEXLIST") != NULL;
        log_all = getenv("MONTEZUMA_TEXDUMP_ALL") != NULL;
    }
    if (log_on) {
        static uint32_t seen[512]; static int nseen;
        int known = 0;
        for (int i = 0; i < nseen; i++) if (seen[i] == tex_obj) known = 1;
        int cap = log_all ? 512 : 24;
        if (!known && nseen < cap) {
            seen[nseen++] = tex_obj;
            if (!log_all || getenv("MONTEZUMA_TEXLIST"))
                fprintf(stderr, "[tex] %08X %ux%u pitch=%u bpp=%u px=%08X"
                                " first=%08X %08X %08X mid=%08X\n",
                        tex_obj, w, h, pitch, SURF_BPP(sst), SURF_PX(sst),
                        ((uint32_t *)px)[0], ((uint32_t *)px)[1], ((uint32_t *)px)[2],
                        ((uint32_t *)px)[(h/2) * (pitch/4) + w/2]);
            const char *td = getenv("MONTEZUMA_TEXDUMP");
            if (td) {
                char path[260];
                /* Naming: index only by default (short, easy to compare across
                 * runs); with TEXDUMP_ALL the object id is included so a dump
                 * from a different run can be matched against a log line. */
                if (log_all) snprintf(path, sizeof path, "%s.%08X", td, tex_obj);
                else     snprintf(path, sizeof path, "%s.%d", td, nseen - 1);
                dump_surface_ppm(path, sst);
            }
        }
    }
    if (SURF_BPP(sst) == 4) {
        const uint32_t *p32 = (const uint32_t *)px;
        int stride = (int)(pitch / 4);
        /* Bilinear: D3D samples at the centre of the addressed texel, so the
         * tap grid sits at (u*w - 0.5). Nearest-neighbour is only the D3D8
         * default; the game asks for LINEAR for its magnified 2D art, and
         * ignoring that request is what made the newspaper print blocky. */
        if (linear) {
            float fx = u * (float)w - 0.5f, fy = v * (float)h - 0.5f;
            int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
            float tx = fx - (float)x0, ty = fy - (float)y0;
            int x1 = x0 + 1, y1 = y0 + 1;
            if (x0 < 0) x0 = 0; if (x0 > (int)w - 1) x0 = (int)w - 1;
            if (x1 < 0) x1 = 0; if (x1 > (int)w - 1) x1 = (int)w - 1;
            if (y0 < 0) y0 = 0; if (y0 > (int)h - 1) y0 = (int)h - 1;
            if (y1 < 0) y1 = 0; if (y1 > (int)h - 1) y1 = (int)h - 1;
            uint32_t t00 = p32[y0*stride+x0], t10 = p32[y0*stride+x1];
            uint32_t t01 = p32[y1*stride+x0], t11 = p32[y1*stride+x1];
            float out[4];
            for (int k = 0; k < 4; k++) {
                int sh = k * 8;
                float a0 = (float)((t00 >> sh) & 0xFF), a1 = (float)((t10 >> sh) & 0xFF);
                float b0 = (float)((t01 >> sh) & 0xFF), b1 = (float)((t11 >> sh) & 0xFF);
                float top = a0 + (a1 - a0) * tx, bot = b0 + (b1 - b0) * tx;
                out[k] = top + (bot - top) * ty;
            }
            return ((uint32_t)(out[3] + 0.5f) << 24) | ((uint32_t)(out[2] + 0.5f) << 16)
                 | ((uint32_t)(out[1] + 0.5f) << 8)  |  (uint32_t)(out[0] + 0.5f);
        }
        int xi = (int)(u * w), yi = (int)(v * h);
        if (xi < 0) xi = 0; if (xi >= (int)w) xi = (int)w - 1;
        if (yi < 0) yi = 0; if (yi >= (int)h) yi = (int)h - 1;
        return p32[yi * stride + xi];
    }
    int xi = (int)(u * w), yi = (int)(v * h);
    if (xi < 0) xi = 0; if (xi >= (int)w) xi = (int)w - 1;
    if (yi < 0) yi = 0; if (yi >= (int)h) yi = (int)h - 1;
    if (SURF_BPP(sst) == 2 && SURF_FMT(sst) == D3DFMT_A8L8) {
        /* A8L8: little-endian 16-bit, low byte luminance, high byte alpha.
         * Colour is the grey level, opacity the alpha byte. */
        const uint8_t *s = px + (size_t)yi * pitch + (size_t)xi * 2;
        return ((uint32_t)s[1] << 24) | ((uint32_t)s[0] * 0x010101u);
    }
    uint32_t c;
    switch (SURF_BPP(sst)) {
    case 2: c = ((uint16_t *)px)[yi * (pitch/2) + xi]; break; /* RGB565 below */
    case 1: c = px[yi * pitch + xi]; break;
    default: c = diffuse;
    }
    if (SURF_BPP(sst) == 2) {
        uint16_t s = (uint16_t)c;
        c = 0xFF000000u | ((s & 0xF800) << 8) | ((s & 0x07E0) << 5) | ((s & 0x001F) << 3);
    } else if (SURF_BPP(sst) == 1) {
        c = 0xFF000000u | (c * 0x010101u);
    }
    return c;
}

/* D3DTADDRESS_* (D3D8): WRAP 1, MIRROR 2, CLAMP 3, BORDER 4, MIRRORONCE 5.
 * The hover glow explicitly sets CLAMP(3) on stage 1 so one radial spot
 * stays inside the quad; mapping 3 to MIRROR repeated it as a grid of
 * bright cells with dark seams. */
static float addr_coord(float t, uint32_t mode) {
    switch (mode) {
    case 2: {                                         /* MIRROR */
        float f = floorf(t * 0.5f);
        t -= 2.0f * f;
        return t > 1.0f ? 2.0f - t : t;
    }
    case 3: case 4: case 5:                           /* CLAMP / BORDER / MIRRORONCE */
        return t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    default:                                          /* WRAP */
        t -= floorf(t);
        return t >= 1.0f ? 0.0f : t;
    }
}

/* Does this texture carry a real alpha channel?
 *
 * Some surfaces here are JPEG-decoded, and the decoder leaves every A byte at
 * zero -- honouring that alpha makes the whole image invisible. Others are TGA
 * atlases (fonts, cursors, sprites) whose cut-outs live entirely in alpha.
 * The two are told apart by content: a surface where not a single pixel has
 * A != 0 has no alpha channel to respect. Scanned once per texture and cached;
 * an atlas is ~128K pixels, and it is only ever scanned on first use. */
static struct { uint32_t tex; int valid, has_alpha; uint32_t nz_alpha; } g_talpha[32];
static int g_ntalpha;
static int tex_alpha_valid(uint32_t tex_obj, uint32_t sst) {
    for (int i = 0; i < g_ntalpha; i++)
        if (g_talpha[i].tex == tex_obj) return g_talpha[i].has_alpha;
    uint32_t w = SURF_W(sst), h = SURF_H(sst), pitch = SURF_PITCH(sst);
    int bpp = (int)SURF_BPP(sst);
    const uint8_t *px = (const uint8_t *)hle_ptr(SURF_PX(sst));
    uint32_t nz = 0;
    if (bpp == 4 && px) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = px + (size_t)y * pitch;
            for (uint32_t x = 0; x < w; x++) if (row[x*4+3]) nz++;
        }
    } else if (bpp == 2 && SURF_FMT(sst) == D3DFMT_A8L8 && px) {
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *row = px + (size_t)y * pitch;
            for (uint32_t x = 0; x < w; x++) if (row[x*2+1]) nz++;
        }
    }
    if (g_ntalpha < 32) {
        g_talpha[g_ntalpha].tex = tex_obj;
        g_talpha[g_ntalpha].has_alpha = (nz != 0);
        g_talpha[g_ntalpha].nz_alpha = nz;
        g_ntalpha++;
        if (getenv("MONTEZUMA_ALPHAPROBE"))
            fprintf(stderr, "[talpha] %08X %ux%u bpp=%d alpha_px=%u/%u -> %s\n",
                    tex_obj, w, h, bpp, nz, w*h, nz ? "honour alpha" : "opaque");
    }
    return nz != 0;
}

/* A vertex in the game's common FVF: XYZRHW | DIFFUSE | TEX1. Also handle
 * XYZRHW|TEX1 (no diffuse) and plain XYZRHW|DIFFUSE.
 * iw = 1/w after the perspective divide, kept so the rasteriser can interpolate
 * u,v and colour perspective-correctly; 1.0 for pre-transformed XYZRHW input. */
typedef struct { float x,y,z,rhw; uint32_t diffuse; float u,v; float u1,v1; float iw; float zs; } vtx_t;
static vtx_t read_vertex(uint32_t base, int i, uint32_t stride, uint32_t fvf) {
    vtx_t o = {0}; o.diffuse = 0xFFFFFFFFu; o.iw = 1.0f; o.zs = 1.0f;
    uint8_t *p = (uint8_t *)hle_ptr(base + (uint32_t)i * stride);
    int off = 0;
    if (fvf & D3DFVF_XYZRHW) {
        memcpy(&o.x,p+off,4); memcpy(&o.y,p+off+4,4);
        memcpy(&o.z,p+off+8,4); memcpy(&o.rhw,p+off+12,4); off += 16;
        o.zs = o.z;   /* already in viewport depth space [0..1] */
    } else if (fvf & D3DFVF_XYZ) {
        memcpy(&o.x,p+off,4); memcpy(&o.y,p+off+4,4); memcpy(&o.z,p+off+8,4);
        o.rhw = 1.0f; off += 12;
    }
    if (fvf & D3DFVF_NORMAL) off += 12;
    if (fvf & D3DFVF_DIFFUSE) { memcpy(&o.diffuse,p+off,4); off += 4; }
    if (fvf & D3DFVF_SPECULAR) off += 4;
    int ntex = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    if (ntex >= 1) { memcpy(&o.u,p+off,4); memcpy(&o.v,p+off+4,4); }
    if (ntex >= 2) { memcpy(&o.u1,p+off+8,4); memcpy(&o.v1,p+off+12,4); }
    {   /* MONTEZUMA_VTXDUMP: raw bytes of every vertex that arrives with a
         * transparent diffuse, to check whether the colour really sits at the
         * offset D3D would put it at. */
        static int on = -1;
        if (on < 0) on = getenv("MONTEZUMA_VTXDUMP") != NULL;
        static int shown;
        if (on && shown < 12 && (fvf & D3DFVF_DIFFUSE) && !(o.diffuse >> 24)) {
            shown++;
            fprintf(stderr, "[vtx] fvf=%08X stride=%u pos=(%.1f,%.1f) uv=(%.3f,%.3f) dif=%08X raw=",
                    fvf, stride, o.x, o.y, o.u, o.v, o.diffuse);
            for (int b = 0; b < 32; b++) fprintf(stderr, "%02X", p[b]);
            fprintf(stderr, "\n");
        }
    }
    return o;
}
static int fvf_stride(uint32_t fvf) {
    int s = 0;
    if (fvf & D3DFVF_XYZRHW) s += 16; else if (fvf & D3DFVF_XYZ) s += 12;
    if (fvf & D3DFVF_NORMAL) s += 12;
    if (fvf & D3DFVF_DIFFUSE) s += 4;
    if (fvf & D3DFVF_SPECULAR) s += 4;
    int ntex = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    s += ntex * 8;
    return s;
}

/* ---- fixed-function transform (world / view / projection) ---- */
/* Row-major 4x4, row-vector convention: out = a * b. Uses a temporary because
 * the caller may pass out == a or out == b. */
static void mat_mul(const float *a, const float *b, float *out) {
    float t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) s += a[4*r+k] * b[4*k+c];
            t[4*r+c] = s;
        }
    memcpy(out, t, sizeof t);
}
static void mat_identity(float *m) {
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}
static void dev_update_mvp(d3d_dev_t *d) {
    float t[16];
    mat_mul(d->mw, d->mv, t);
    mat_mul(t, d->mp, d->mvp);
    d->mvp_dirty = 0;
}
/* World-space vertex -> screen pixel, plus 1/w for perspective-correct
 * interpolation. Returns 0 for a vertex on or behind the eye plane: D3D would
 * clip the triangle against the frustum, dropping it is the cheap honest
 * approximation, and it keeps the divide finite. */
static int xform_vertex(d3d_dev_t *d, vtx_t *v) {
    if (d->mvp_dirty) dev_update_mvp(d);
    const float *m = d->mvp;
    float x = v->x, y = v->y, z = v->z;
    float cx = x*m[0] + y*m[4] + z*m[8]  + m[12];
    float cy = x*m[1] + y*m[5] + z*m[9]  + m[13];
    float cz = x*m[2] + y*m[6] + z*m[10] + m[14];
    float cw = x*m[3] + y*m[7] + z*m[11] + m[15];
    if (!(cw > 1e-6f)) {
        static int nrej;
        if (nrej < 4) {
            fprintf(stderr, "[rej] world=(%.1f,%.1f,%.1f) clip=(%.1f,%.1f) w=%.4f fvf=%08X\n",
                    x, y, z, cx, cy, cw, d->fvf);
            nrej++;
        }
        return 0;
    }
    float iw = 1.0f / cw;
    float nx = cx * iw, ny = cy * iw;
    v->x = (nx + 1.0f) * 0.5f * (float)d->vp_w + (float)d->vp_x;
    v->y = (1.0f - ny) * 0.5f * (float)d->vp_h + (float)d->vp_y;  /* D3D y grows down */
    /* D3D NDC z in [-1,1] maps linearly into [MinZ, MaxZ] (normally 0..1). */
    float ndc_z = cz * iw;
    v->zs = d->vp_minz + (ndc_z * 0.5f + 0.5f) * (d->vp_maxz - d->vp_minz);
    v->iw = iw;
    return 1;
}

/* perspective triangle rasteriser with texture + vertex colour. XYZ input is
 * transformed by the fixed-function pipeline first; XYZRHW input already is. */
/* D3DBLEND factor per channel; s/d are source/destination RGBA in 0..1.
 * Values are D3DBLEND (D3D8): 1 ZERO, 2 ONE, 3 SRCCOLOR, 4 INVSRCCOLOR,
 * 5 SRCALPHA, 6 INVSRCALPHA, 7 DESTALPHA, 8 INVDESTALPHA, 9 DESTCOLOR,
 * 10 INVDESTCOLOR, 11 SRCALPHASAT. */
static void blend_factors(uint32_t b, const float s[4], const float d[4], float f[4]) {
    int c;
    switch (b) {
    case 1: f[0] = f[1] = f[2] = f[3] = 0.0f; break;                 /* ZERO */
    case 3: for (c = 0; c < 4; c++) f[c] = s[c]; break;              /* SRCCOLOR */
    case 4: for (c = 0; c < 4; c++) f[c] = 1.0f - s[c]; break;       /* INVSRCCOLOR */
    case 5: f[0] = f[1] = f[2] = f[3] = s[3]; break;                 /* SRCALPHA */
    case 6: f[0] = f[1] = f[2] = f[3] = 1.0f - s[3]; break;          /* INVSRCALPHA */
    case 7: f[0] = f[1] = f[2] = f[3] = d[3]; break;                 /* DESTALPHA */
    case 8: f[0] = f[1] = f[2] = f[3] = 1.0f - d[3]; break;          /* INVDESTALPHA */
    case 9: for (c = 0; c < 4; c++) f[c] = d[c]; break;              /* DESTCOLOR */
    case 10: for (c = 0; c < 4; c++) f[c] = 1.0f - d[c]; break;      /* INVDESTCOLOR */
    case 11: {                                                       /* SRCALPHASAT */
        float m = s[3] < 1.0f - d[3] ? s[3] : 1.0f - d[3];
        f[0] = f[1] = f[2] = m; f[3] = 1.0f;
        break;
    }
    default: f[0] = f[1] = f[2] = f[3] = 1.0f; break;                /* ONE */
    }
}
/* D3D's alpha test: compare the pixel's alpha against ALPHAREF with ALPHAFUNC
 * and drop the pixel when the comparison fails. Only "< ref" was implemented
 * before, and it never ran because the state ids were wrong, so every cut-out
 * (statue shadows, foliage, light shafts) painted its transparent border. */
/* ---- depth buffer (D3D8 ZENABLE / ZWRITEENABLE / ZFUNC) ----------------
 * The game switches ZFUNC between LESSEQUAL(4) and ALWAYS(8) every frame and
 * toggles ZWRITEENABLE around individual quads: VSF elements carry their
 * layer in vertex Z, so depth testing is what keeps a modal panel in front of
 * the board HUD. Without a depth buffer, later background quads punched
 * through the golden-star / shop dialog. */
static float *g_zbuf;
static int g_zbuf_cap;
static float *zbuf_ensure(int w, int h) {
    int n = w * h;
    if (n <= 0) return NULL;
    if (n > g_zbuf_cap) {
        float *p = (float *)realloc(g_zbuf, (size_t)n * sizeof(float));
        if (!p) return NULL;
        g_zbuf = p; g_zbuf_cap = n;
    }
    return g_zbuf;
}
static int zfunc_pass(uint32_t func, float z, float old) {
    switch (func) {
    case D3DCMP_NEVER:        return 0;
    case D3DCMP_LESS:         return z <  old;
    case D3DCMP_EQUAL:        return z == old;
    case D3DCMP_LESSEQUAL:    return z <= old;
    case D3DCMP_GREATER:      return z >  old;
    case D3DCMP_NOTEQUAL:     return z != old;
    case D3DCMP_GREATEREQUAL: return z >= old;
    default:                  return 1;          /* D3DCMP_ALWAYS */
    }
}

static int alpha_test_pass(uint32_t func, float a, uint32_t ref) {
    {   /* A/B switch while the alpha-test semantics are being validated. */
        static int off = -1;
        if (off < 0) off = getenv("MONTEZUMA_NOALPHATEST") != NULL;
        if (off) return 1;
    }
    int ai = (int)(a * 255.0f + 0.5f), ri = (int)ref;
    switch (func) {
    case D3DCMP_NEVER:        return 0;
    case D3DCMP_LESS:         return ai <  ri;
    case D3DCMP_EQUAL:        return ai == ri;
    case D3DCMP_LESSEQUAL:    return ai <= ri;
    case D3DCMP_GREATER:      return ai >  ri;
    case D3DCMP_NOTEQUAL:     return ai != ri;
    case D3DCMP_GREATEREQUAL: return ai >= ri;
    default:                  return 1;          /* D3DCMP_ALWAYS */
    }
}
/* MONTEZUMA_DUMPTEX=<texid> writes that texture's level 0 to a PPM the first
 * time it is drawn, so a "the art is missing" report can be checked against the
 * pixels the renderer actually sampled. MONTEZUMA_DUMPDIR says where (default:
 * the working directory, which is the game's own directory). */
static const char *dump_dir(void) {
    static const char *d;
    if (!d) {
        d = getenv("MONTEZUMA_DUMPDIR");
        if (!d || !*d) d = ".";
    }
    return d;
}
static void dump_tex_ppm(uint32_t tex) {
    uint32_t surf = state_of(MEM32(state_of(tex) + 8));
    uint32_t px = SURF_PX(surf), w = SURF_W(surf), h = SURF_H(surf), pitch = SURF_PITCH(surf);
    uint8_t *src = (uint8_t *)hle_ptr(px);
    if (!src || !w || !h) return;
    char name[512];
    snprintf(name, sizeof name, "%s/tex_%08X.ppm", dump_dir(), tex);
    FILE *f = fopen(name, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *p = src + (size_t)y * pitch + (size_t)x * 4;
            fputc(p[2], f); fputc(p[1], f); fputc(p[0], f);   /* BGR -> RGB */
        }
    fclose(f);
    fprintf(stderr, "[dumptex] %08X %ux%u pitch=%u -> %s\n", tex, w, h, pitch, name);
}

/* ---- D3D8 texture-stage evaluation (CPU raster) ----
 * The game's hover highlight is a two-stage draw: stage 0 is the gem mask
 * (D3DTOP_SELECTARG1, D3DTA_TEXTURE) and stage 1 multiplies a radial glow
 * texture over it (D3DTOP_MODULATE, D3DTA_TEXTURE, D3DTA_CURRENT) while the
 * alpha is left at stage 0's value. Sampling only stage 0 added the full
 * mask at every cell covered by the glow quad -- the whole row lit up --
 * instead of the single faint glow the original shows. These helpers
 * evaluate the stage ops the guest actually asked for. */
static void ta_fetch(uint32_t arg, const float cur[4], const float tex[4],
                     const float dif[4], const float tf[4], float out[4]) {
    const float *src;
    switch (arg & 15u) {
    case 0:  src = dif; break;   /* D3DTA_DIFFUSE */
    case 1:  src = cur; break;   /* D3DTA_CURRENT */
    case 2:  src = tex; break;   /* D3DTA_TEXTURE */
    case 3:  src = tf;  break;   /* D3DTA_TFACTOR */
    case 4:  src = dif; break;   /* D3DTA_SPECULAR: no separate input here */
    case 5:  src = cur; break;   /* D3DTA_TEMP */
    default: src = cur; break;
    }
    out[0] = src[0]; out[1] = src[1]; out[2] = src[2]; out[3] = src[3];
    if (arg & 0x10u) { out[0] = 1.0f - out[0]; out[1] = 1.0f - out[1]; out[2] = 1.0f - out[2]; }
    if (arg & 0x20u) out[3] = out[0];   /* D3DTA_ALPHAREPLICATE */
}

/* One channel of a D3DTOP_* operation; a/b are the already-selected args and
 * ba is the alpha the BLEND* ops mix with. */
static float ta_op(uint32_t op, float a, float b, float ba) {
    switch (op) {
    case 2: return a;                              /* SELECTARG1 */
    case 3: return b;                              /* SELECTARG2 */
    case 5: return a * b * 2.0f;                   /* MODULATE2X */
    case 6: return a * b * 4.0f;                   /* MODULATE4X */
    case 7: return a + b;                          /* ADD */
    case 8: return a + b - 0.5f;                   /* ADDSIGNED */
    case 9: return (a + b - 0.5f) * 2.0f;          /* ADDSIGNED2X */
    case 10: return a - b;                         /* SUBTRACT */
    case 11: return a + b - a * b;                 /* ADDSMOOTH */
    case 12: case 13: case 14: case 16:            /* BLEND*ALPHA */
        return a * ba + b * (1.0f - ba);
    case 15: return a + b * (1.0f - ba);           /* BLENDTEXTUREALPHAPM */
    case 17: return a;                             /* PREMODULATE */
    default: return a * b;                         /* 4 MODULATE / unknown */
    }
}

static float ta_clamp(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

/* Evaluate stage `s` over cur (D3D's CURRENT), in place. */
static void stage_eval(const d3d_dev_t *d, int s, float cur[4],
                       const float tex[4], const float dif[4], const float tf[4]) {
    uint32_t cop = d->texop[s] ? d->texop[s] : (s == 0 ? 4u : 1u);
    uint32_t aop = d->alphaop[s] ? d->alphaop[s] : (s == 0 ? 4u : 1u);
    if (cop != 1u) {
        float a1[4], a2[4];
        ta_fetch(d->texarg1[s], cur, tex, dif, tf, a1);
        ta_fetch(d->texarg2[s], cur, tex, dif, tf, a2);
        float ba = cop == 12 ? dif[3] : cop == 13 ? tex[3] : cop == 14 ? tf[3] : cur[3];
        cur[0] = ta_clamp(ta_op(cop, a1[0], a2[0], ba));
        cur[1] = ta_clamp(ta_op(cop, a1[1], a2[1], ba));
        cur[2] = ta_clamp(ta_op(cop, a1[2], a2[2], ba));
    }
    if (aop != 1u) {
        float a1[4], a2[4];
        ta_fetch(d->alphaarg1[s], cur, tex, dif, tf, a1);
        ta_fetch(d->alphaarg2[s], cur, tex, dif, tf, a2);
        float ba = aop == 12 ? dif[3] : aop == 13 ? tex[3] : aop == 14 ? tf[3] : cur[3];
        cur[3] = ta_clamp(ta_op(aop, a1[3], a2[3], ba));
    }
}

static void draw_tri_cpu(d3d_dev_t *d, vtx_t a, vtx_t b, vtx_t c, uint32_t tex) {
    if (!g_fb_va) return;
    g_tris_in++;
    {   /* MONTEZUMA_ZTRACE: raw vertex z / rhw range, to see whether the game
         * actually carries layer Z in the vertices. */
        static int on = -1;
        if (on < 0) on = getenv("MONTEZUMA_ZTRACE") != NULL;
        if (on) {
            static uint64_t n, rhw1;
            static float zmin, zmax;
            static int primed;
            if (!primed) { primed = 1; zmin = 1e9f; zmax = -1e9f; }
            float zs[3] = {a.z, b.z, c.z};
            for (int k = 0; k < 3; ++k) {
                if (zs[k] < zmin) zmin = zs[k];
                if (zs[k] > zmax) zmax = zs[k];
            }
            if (a.rhw == 1.0f) ++rhw1;
            if (++n >= 20000) {
                fprintf(stderr, "[zval] f=%u n=%llu z=[%.4f,%.4f] rhw1=%llu fvf=%08X zen=%u zw=%u zf=%u\n",
                        g_rt_frame, (unsigned long long)n, zmin, zmax,
                        (unsigned long long)rhw1, d->fvf, d->zenable, d->zwrite, d->zfunc);
                n = 0; rhw1 = 0; zmin = 1e9f; zmax = -1e9f;
            }
        }
    }
    if (!(d->fvf & D3DFVF_XYZRHW) && (d->fvf & D3DFVF_XYZ)) {
        if (!xform_vertex(d, &a)) return;
        if (!xform_vertex(d, &b)) return;
        if (!xform_vertex(d, &c)) return;
    }
    float minx = fminf(a.x, fminf(b.x, c.x)), maxx = fmaxf(a.x, fmaxf(b.x, c.x));
    float miny = fminf(a.y, fminf(b.y, c.y)), maxy = fmaxf(a.y, fmaxf(b.y, c.y));
    int x0 = (int)floorf(minx), x1 = (int)ceilf(maxx);
    int y0 = (int)floorf(miny), y1 = (int)ceilf(maxy);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > g_fb_w) x1 = g_fb_w; if (y1 > g_fb_h) y1 = g_fb_h;
    float area = (b.x-a.x)*(c.y-a.y) - (c.x-a.x)*(b.y-a.y);
    if (fabsf(area) < 1e-6f) {
        /* A culled triangle and a degenerate one look identical in a dumped
         * frame, and 11k of them here were all degenerate. Print the first few
         * with their post-transform coordinates so the vertex layout, not the
         * rasteriser, gets blamed correctly. */
        static int nz;
        if (nz < 3) {
            fprintf(stderr, "[zero] fvf=%08X tex=%08X a=(%.2f,%.2f) b=(%.2f,%.2f) c=(%.2f,%.2f)\n",
                    d->fvf, tex, a.x, a.y, b.x, b.y, c.x, c.y);
            nz++;
        }
        return;
    }
    g_tris_drawn++;
    {   /* one-shot texture dump, see dump_tex_ppm */
        static int on = -1; static uint32_t want;
        if (on < 0) {
            const char *e = getenv("MONTEZUMA_DUMPTEX");
            on = e != NULL;
            if (e) want = (uint32_t)strtoul(e, NULL, 16);
        }
        if (on && tex == want) { static int done; if (!done) { done = 1; dump_tex_ppm(tex); } }
    }
    {   /* MONTEZUMA_RECTTRACE="x0,y0,x1,y1": list every triangle whose screen
         * bbox intersects that rect, so a visual artefact can be traced back to
         * the exact binds (texture / blend / alpha test) that produced it.
         * MONTEZUMA_RECTTRACE_FRAME=N restricts output to frames >= N, which
         * turns the log into one frame's ordered draw list instead of a mix. */
        static int rt_on = -1; static int rx0, ry0, rx1, ry1; static int rt_n;
        static uint32_t rt_from; static int rt_dedup = 1;
        if (rt_on < 0) {
            rt_on = 0;
            const char *e = getenv("MONTEZUMA_RECTTRACE");
            if (e && sscanf(e, "%d,%d,%d,%d", &rx0, &ry0, &rx1, &ry1) == 4) rt_on = 1;
            const char *f = getenv("MONTEZUMA_RECTTRACE_FRAME");
            if (f) { rt_from = (uint32_t)atoi(f); rt_dedup = 0; }
        }
        if (rt_on && g_rt_frame >= rt_from && rt_n < 40000 &&
            x1 > rx0 && x0 < rx1 && y1 > ry0 && y0 < ry1) {
            /* dedupe by (tex, bbox): a scrolling panel redraws the same quad
             * hundreds of times and would drown the interesting binds. The
             * duplicate is only skipped for *logging* -- never for drawing. */
            static uint32_t seen_sig[512]; static int nseen_sig; int dup = 0;
            uint32_t sig = tex ^ ((uint32_t)x0 << 16) ^ ((uint32_t)y0 << 4)
                         ^ ((uint32_t)x1 << 8) ^ (uint32_t)y1;
            if (rt_dedup) {
                for (int i = 0; i < nseen_sig; i++) if (seen_sig[i] == sig) { dup = 1; break; }
            }
            if (!dup) {
                if (nseen_sig < 512) seen_sig[nseen_sig++] = sig;
                rt_n++;
                fprintf(stderr, "[rect] f=%u n=%d tex=%08X fvf=%08X bb=(%d,%d)-(%d,%d) uv=(%.3f,%.3f)-(%.3f,%.3f)"
                                " ab=%u s/d=%u/%u at=%u ref=%u dif=%08X,%08X,%08X"
                                " v=(%.1f,%.1f)(%.1f,%.1f)(%.1f,%.1f) st1=%08X op1=%u a1=%08X a2=%08X"
                                " op0=%u a1_0=%08X a2_0=%08X aop0=%u aa1_0=%08X tf=%08X af=%u\n",
                        g_rt_frame, rt_n, tex, d->fvf, x0, y0, x1, y1,
                        fminf(a.u, fminf(b.u, c.u)), fminf(a.v, fminf(b.v, c.v)),
                        fmaxf(a.u, fmaxf(b.u, c.u)), fmaxf(a.v, fmaxf(b.v, c.v)),
                        d->alphablend, d->srcblend, d->dstblend, d->alphatest, d->alpharef,
                        a.diffuse, b.diffuse, c.diffuse,
                        a.x, a.y, b.x, b.y, c.x, c.y,
                        d->stage_tex[1], d->texop[1], d->texarg1[1], d->texarg2[1],
                        d->texop[0], d->texarg1[0], d->texarg2[0],
                        d->alphaop[0], d->alphaarg1[0], d->texfactor, d->alphafunc);
                if (!tex) bind_dump("untextured", tex);
                if (!rt_dedup && rt_n > 300) rt_on = 0;   /* one frame is enough */
            }
        }
    }
    {   /* read the switch once; leaving g_flat at -1 made `if (g_flat)` always
         * true, which silently forced every pixel to solid white and made the
         * entire scene a flat colour */
        static int flat_init;
        if (!flat_init) { flat_init = 1; g_flat = getenv("MONTEZUMA_FLAT") != NULL; }
    }
    uint32_t *fb = (uint32_t *)hle_ptr(g_fb_va);
    int hastex = (d->fvf & D3DFVF_TEXCOUNT_MASK) && tex;
    /* Hoisted out of the pixel loop: the scan is cached, but the state lookups
     * are not free and this runs for every covered pixel. */
    int tsa_on = hastex ? tex_alpha_valid(tex, state_of(MEM32(state_of(tex) + 8))) : 0;
    /* MONTEZUMA_TEXFILTER=point|linear overrides the stage state, so the two
     * filtering modes can be compared on identical frames. */
    static int force_filt = -2;                 /* -2 uninit, -1 unset, 0 point, 1 linear */
    if (force_filt == -2) {
        const char *e = getenv("MONTEZUMA_TEXFILTER");
        force_filt = e ? (strcmp(e, "linear") == 0 ? 1 : (strcmp(e, "point") == 0 ? 0 : -1)) : -1;
    }
    int use_linear = force_filt >= 0 ? force_filt : (int)d->texlin[0];
    /* MONTEZUMA_PROBE_PX="x,y": report which texture/uv/blend produced that
     * exact pixel. Answers "what is that blob on screen?" without guessing. */
    static int ppx = -2, ppy;
    if (ppx == -2) {
        ppx = -1;
        const char *e = getenv("MONTEZUMA_PROBE_PX");
        if (e) { ppx = atoi(e); const char *cm = strchr(e, ','); ppy = cm ? atoi(cm+1) : 0; }
    }
    /* MONTEZUMA_PROBE_AFTER=<texid>: stay quiet until that texture is drawn.
     * Probing during the loading sequence drowns stderr and the game never
     * reaches the scene we wanted to look at. */
    static uint32_t arm_tex; static int armed = -1;
    if (armed < 0) {
        armed = 1;
        const char *e = getenv("MONTEZUMA_PROBE_AFTER");
        if (e) { arm_tex = (uint32_t)strtoul(e, NULL, 16); armed = 0; }
    }
    if (!armed && tex == arm_tex) armed = 1;
    {   /* MONTEZUMA_MARK="<texid>:<path>": touch <path> the first time that
         * texture is drawn. Scripts use it to tell "the board is really up"
         * instead of guessing with sleeps, which kept racing the loader. */
        static int mk_on = -1; static uint32_t mk_tex; static const char *mk_path;
        if (mk_on < 0) {
            mk_on = 0;
            const char *e = getenv("MONTEZUMA_MARK");
            if (e) {
                static char buf[256];
                snprintf(buf, sizeof buf, "%s", e);
                char *c = strchr(buf, ':');
                if (c) { *c = 0; mk_tex = (uint32_t)strtoul(buf, NULL, 16); mk_path = c + 1; mk_on = 1; }
            }
        }
        if (mk_on && tex == mk_tex) {
            static int done; if (!done) { done = 1; FILE *f = fopen(mk_path, "w"); if (f) { fputs("1", f); fclose(f); } }
        }
    }
    {   /* MONTEZUMA_PROBE_FRAME=N: arm once the game reaches scene frame N. */
        static int64_t pframe = -2;
        if (pframe == -2) {
            const char *e = getenv("MONTEZUMA_PROBE_FRAME");
            pframe = e ? atoll(e) : -1;
        }
        if (pframe > 0 && (int64_t)g_rt_frame >= pframe) armed = 1;
    }
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) {
        float px = x + 0.5f, py = y + 0.5f;
        float w0 = ((b.x-px)*(c.y-py) - (c.x-px)*(b.y-py)) / area;
        float w1 = ((c.x-px)*(a.y-py) - (a.x-px)*(c.y-py)) / area;
        float w2 = 1.0f - w0 - w1;
        if (w0 < 0 || w1 < 0 || w2 < 0) continue;
        /* perspective-correct: interpolate u/w and 1/w, divide once. For
         * XYZRHW input every iw is 1, so this degrades to plain affine. */
        float iw = w0*a.iw + w1*b.iw + w2*c.iw;
        if (iw <= 1e-9f) continue;
        /* Early Z test: the game uses vertex Z to order VSF layers (Shop vs
         * Quest), switching ZFUNC between LESSEQUAL and ALWAYS per quad. */
        float zs = (w0*a.zs*a.iw + w1*b.zs*b.iw + w2*c.zs*c.iw) / iw;
        static int noz = -1;
        if (noz < 0) noz = getenv("MONTEZUMA_NOZTEST") != NULL;
        if (!noz && d->zenable && g_zbuf &&
            !zfunc_pass(d->zfunc, zs, g_zbuf[y * g_fb_w + x])) continue;
        float u = (w0*a.u*a.iw + w1*b.u*b.iw + w2*c.u*c.iw) / iw;
        float v = (w0*a.v*a.iw + w1*b.v*b.iw + w2*c.v*c.iw) / iw;
        float u1 = (w0*a.u1*a.iw + w1*b.u1*b.iw + w2*c.u1*c.iw) / iw;
        float v1 = (w0*a.v1*a.iw + w1*b.v1*b.iw + w2*c.v1*c.iw) / iw;
        /* Interpolated vertex colour (D3DTA_DIFFUSE) and texture factor. */
        float dif4[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        if (d->fvf & D3DFVF_DIFFUSE) {
            dif4[0] = (w0*((a.diffuse>>16)&0xFF) + w1*((b.diffuse>>16)&0xFF) + w2*((c.diffuse>>16)&0xFF)) / 255.0f;
            dif4[1] = (w0*((a.diffuse>>8)&0xFF)  + w1*((b.diffuse>>8)&0xFF)  + w2*((c.diffuse>>8)&0xFF)) / 255.0f;
            dif4[2] = (w0*(a.diffuse&0xFF)       + w1*(b.diffuse&0xFF)       + w2*(c.diffuse&0xFF)) / 255.0f;
            dif4[3] = (w0*((a.diffuse>>24)&0xFF) + w1*((b.diffuse>>24)&0xFF) + w2*((c.diffuse>>24)&0xFF)) / 255.0f;
        }
        float tf4[4] = { ((d->texfactor>>16)&0xFF)/255.0f, ((d->texfactor>>8)&0xFF)/255.0f,
                         (d->texfactor&0xFF)/255.0f, ((d->texfactor>>24)&0xFF)/255.0f };
        /* D3D's CURRENT at stage 0 is the vertex colour. */
        float cur[4] = { dif4[0], dif4[1], dif4[2], dif4[3] };
        float tsa = 1.0f;   /* stage-0 texture alpha (for MONTEZUMA_ALPHAFROMTEX) */
        uint32_t dbg_tex1 = 0; float dbg_g1 = -1.0f;
        {
            float tex0[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            if (hastex) {
                uint32_t c0 = sample_tex(tex, addr_coord(u, d->texaddu[0]), addr_coord(v, d->texaddrv[0]), 0, use_linear);
                tex0[0] = ((c0 >> 16) & 0xFF) / 255.0f;
                tex0[1] = ((c0 >> 8) & 0xFF) / 255.0f;
                tex0[2] = (c0 & 0xFF) / 255.0f;
                if (tsa_on) tsa = ((c0 >> 24) & 0xFF) / 255.0f;
                tex0[3] = tsa;
            }
            stage_eval(d, 0, cur, tex0, dif4, tf4);
            /* Stage 1: the hover highlight multiplies its radial glow texture
             * over the stage-0 gem mask here (MODULATE(TEXTURE, CURRENT)).
             * Sampling only stage 0 added the full mask at every cell covered
             * by the glow quad, which washed out the whole row instead of the
             * single soft glow the original shows. */
            uint32_t tex1 = d->stage_tex[1];
            int op1 = (int)(d->texop[1] ? d->texop[1] : 1u);
            int aop1 = (int)(d->alphaop[1] ? d->alphaop[1] : 1u);
            if (tex1 && (op1 != 1 || aop1 != 1) &&
                ((d->fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT) >= 2) {
                float texv[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                uint32_t s1 = state_of(MEM32(state_of(tex1) + 8));
                uint32_t c1 = sample_tex(tex1, addr_coord(u1, d->texaddu[1]), addr_coord(v1, d->texaddrv[1]), 0, d->texlin[1]);
                texv[0] = ((c1 >> 16) & 0xFF) / 255.0f;
                texv[1] = ((c1 >> 8) & 0xFF) / 255.0f;
                texv[2] = (c1 & 0xFF) / 255.0f;
                texv[3] = tex_alpha_valid(tex1, s1) ? ((c1 >> 24) & 0xFF) / 255.0f : 1.0f;
                dbg_tex1 = tex1; dbg_g1 = texv[0];
                stage_eval(d, 1, cur, texv, dif4, tf4);
            }
        }
        uint32_t col = ((uint32_t)(cur[0] * 255.0f + 0.5f) << 16)
                     | ((uint32_t)(cur[1] * 255.0f + 0.5f) << 8)
                     |  (uint32_t)(cur[2] * 255.0f + 0.5f);
        if (g_flat) col = 0xFFFFFFFFu;
        /* Source alpha comes out of the same stage chain (the default stage 0
         * is MODULATE(TEXTURE, DIFFUSE), i.e. vertex alpha * texture alpha, so
         * TGA cut-outs still punch through). */
        float sa = cur[3];
        {   /* A/B: the totem sprites arrive with a black vertex alpha (0x00FFFF48)
             * yet have to be visible, which only works if the stage takes its
             * alpha from the texture alone. Switch the source to test that. */
            static int afl = -1;
            if (afl < 0) afl = getenv("MONTEZUMA_ALPHAFROMTEX") != NULL;
            if (afl && hastex) sa = tsa;
        }
        if (sa <= 0.0f) continue;
        if (d->alphatest && !alpha_test_pass(d->alphafunc, sa, d->alpharef)) continue;

        float sr = (col>>16)&0xFF, sg = (col>>8)&0xFF, sb = col&0xFF;
        uint32_t *dstp = &fb[y * (g_fb_pitch/4) + x];
        if (d->alphablend) {
            /* D3DBLEND (D3D8): ZERO 1, ONE 2, SRCCOLOR 3, INVSRCCOLOR 4,
             * SRCALPHA 5, INVSRCALPHA 6, DESTALPHA 7, INVDESTALPHA 8,
             * DESTCOLOR 9, INVDESTCOLOR 10, SRCALPHASAT 11. D3D blends each
             * channel on its own: SRCCOLOR/DESTCOLOR are not a grey average,
             * and SRCALPHASAT uses min(src.a, 1 - dst.a) on RGB with alpha 1.
             * (The old grey average + missing 9/10/11 turned the gem glow on
             * a hovered button cyan and left other highlights unblended.) */
            uint32_t d32 = *dstp;   /* AARRGGBB in memory order */
            float s4[4] = { sr / 255.0f, sg / 255.0f, sb / 255.0f, sa };
            float d4[4] = { (float)((d32 >> 16) & 0xFF) / 255.0f, (float)((d32 >> 8) & 0xFF) / 255.0f,
                            (float)(d32 & 0xFF) / 255.0f, (float)((d32 >> 24) & 0xFF) / 255.0f };
            float fs[4], fd[4];
            blend_factors(d->srcblend, s4, d4, fs);
            blend_factors(d->dstblend, s4, d4, fd);
            float orr = (s4[0] * fs[0] + d4[0] * fd[0]) * 255.0f;
            float og  = (s4[1] * fs[1] + d4[1] * fd[1]) * 255.0f;
            float ob  = (s4[2] * fs[2] + d4[2] * fd[2]) * 255.0f;
            if (orr > 255) orr = 255; if (og > 255) og = 255; if (ob > 255) ob = 255;
            col = ((uint32_t)orr<<16) | ((uint32_t)og<<8) | (uint32_t)ob;
        }
        texstat(tex, col);
        if (armed && x == ppx && y == ppy) {
            fprintf(stderr, "[px] f=%u tex=%08X uv=(%.4f,%.4f) col=%08X sa=%.3f tsa_on=%d"
                            " blend=%u/%u ab=%u at=%u af=%u ref=%u fvf=%08X"
                            " dif=%08X/%08X/%08X dev=%08X/%08X cur=%08X"
                            " uv1=(%.4f,%.4f) tex1=%08X g1=%.3f\n",
                    g_rt_frame, tex, u, v, col, sa, tsa_on, d->srcblend, d->dstblend,
                    d->alphablend, d->alphatest, d->alphafunc, d->alpharef, d->fvf,
                    a.diffuse, b.diffuse, c.diffuse, d->self, g_dev_obj, g_cur_func,
                    u1, v1, dbg_tex1, dbg_g1);
            fprintf(stderr, "[pxstage] f=%u st0=%08X op=%u arg1=%08X arg2=%08X"
                            " aop=%u aarg1=%08X aarg2=%08X"
                            " st1=%08X op1=%u a1=%08X a2=%08X aop1=%u\n",
                    g_rt_frame, d->stage_tex[0], d->texop[0], d->texarg1[0], d->texarg2[0],
                    d->alphaop[0], d->alphaarg1[0], d->alphaarg2[0],
                    d->stage_tex[1], d->texop[1], d->texarg1[1], d->texarg2[1],
                    d->alphaop[1]);
        }
        if (armed && x == ppx && y == ppy && hastex) {
            /* Dump the bound surface descriptor and raw texels so a "why is
             * this black" question is answered by data, not by a guess. */
            uint32_t sst2 = state_of(MEM32(state_of(tex) + 8));
            {   /* Dump the surface the sampler is actually reading: an all-zero
                 * buffer here means the pixels never arrived, not that the
                 * texture stage is misconfigured. */
                static uint32_t dumped[16]; static int nd;
                uint32_t dumps[2] = { tex, d->stage_tex[1] };
                for (int di = 0; di < 2; di++) {
                    uint32_t dt = dumps[di];
                    if (!dt || (di == 1 && dt == tex)) continue;
                    int seen = 0;
                    for (int i = 0; i < nd; i++) if (dumped[i] == dt) seen = 1;
                    if (!seen && nd < 16) {
                        char pp[512];
                        uint32_t ss = state_of(MEM32(state_of(dt) + 8));
                        dumped[nd++] = dt;
                        snprintf(pp, sizeof pp, "%s/probe_%08X.ppm", dump_dir(), dt);
                        dump_surface_ppm(pp, ss);
                    }
                }
            }
            const uint32_t *tp = (const uint32_t *)hle_ptr(SURF_PX(sst2));
            uint32_t stw = SURF_W(sst2), sth = SURF_H(sst2), stp = SURF_PITCH(sst2);
            fprintf(stderr, "[pxtex] f=%u tex=%08X surf=%08X fmt=%u bpp=%u %ux%u pitch=%u"
                            " raw=%08X corner=%08X mid=%08X\n",
                    g_rt_frame, tex, MEM32(state_of(tex) + 8), SURF_FMT(sst2), SURF_BPP(sst2), stw, sth, stp,
                    tp ? tp[0] : 0, tp ? tp[(sth/2) * (stp/4) + stw/2] : 0,
                    tp ? tp[(stp/4) + 1] : 0);
        }
        g_last_tex = tex; g_last_col = col; g_last_sa = sa;
        g_last_blend = (d->alphablend ? 0x100u : 0) | (d->srcblend << 4) | (d->dstblend & 0xF);
        /* The backbuffer keeps D3D's own channel order, which is also what the
         * blend path above and SDL's RGB888 texture expect: a DWORD of
         * 0xAARRGGBB, i.e. bytes B,G,R,A in memory. `col` is already packed
         * that way, so it is stored as-is. It used to be passed through
         * bgra_to_rgba() first, which swapped R and B: opaque sprites then
         * reached the window with red and blue exchanged (the explorer's gold
         * coat came out blue), while alpha-blended art was swapped twice and
         * only looked right by accident -- and blended highlights mixed a
         * swapped destination into the source, which is what turned the gem
         * glow cyan on a red token. */
        fb[y * (g_fb_pitch/4) + x] = col;
        if (!noz && d->zenable && d->zwrite && g_zbuf)
            g_zbuf[y * g_fb_w + x] = zs;
        g_px_drawn++;
    }
}


/* ---- presentation abstraction: CPU fallback + command emitter ---------- */
/* The CPU adapter unpacks a command back into the original raster call. It
 * is the only place that knows guest device pointers; GPU backends never see
 * them. Fields are copied by value so the caller can build the cmd on stack. */
static void cpu_draw_adapter(void *ctx, const mz_draw_cmd_t *cmd) {
    (void)ctx;
    if (!cmd || !cmd->device) return;
    vtx_t a, b, c;
    memcpy(&a, &cmd->v[0], sizeof a);
    memcpy(&b, &cmd->v[1], sizeof b);
    memcpy(&c, &cmd->v[2], sizeof c);
    draw_tri_cpu((d3d_dev_t *)cmd->device, a, b, c, cmd->st.texture);
}

/* Emit one triangle command. Vertices are the raw FVF-derived values (before
 * the fixed-function transform); a GPU backend applies mvp itself, while the
 * CPU adapter lets draw_tri_cpu do the transform exactly as before. */
static void draw_tri(d3d_dev_t *d, vtx_t a, vtx_t b, vtx_t c, uint32_t tex) {
    static int cpu_registered;
    if (!cpu_registered) {
        cpu_registered = 1;
        mz_render_set_cpu_draw(cpu_draw_adapter, NULL);
    }
    if (d->mvp_dirty) dev_update_mvp(d);
    mz_draw_cmd_t cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.device    = d;
    cmd.prim_type = g_cur_prim;
    memcpy(cmd.mvp, d->mvp, sizeof cmd.mvp);
    cmd.vp_x = d->vp_x;  cmd.vp_y = d->vp_y;
    cmd.vp_w = d->vp_w;  cmd.vp_h = d->vp_h;
    cmd.vp_minz = d->vp_minz;  cmd.vp_maxz = d->vp_maxz;
    memcpy(&cmd.v[0], &a, sizeof a);
    memcpy(&cmd.v[1], &b, sizeof b);
    memcpy(&cmd.v[2], &c, sizeof c);
    cmd.st.texture   = tex;
    cmd.st.texture1  = d->stage_tex[1];
    cmd.st.fvf       = d->fvf;
    for (int i = 0; i < 2; i++) {
        cmd.st.texop[i]    = d->texop[i];
        cmd.st.texarg1[i]  = d->texarg1[i];
        cmd.st.texarg2[i]  = d->texarg2[i];
        cmd.st.alphaop[i]  = d->alphaop[i];
        cmd.st.alphaarg1[i]= d->alphaarg1[i];
        cmd.st.alphaarg2[i]= d->alphaarg2[i];
        cmd.st.texlin[i]   = d->texlin[i];
        cmd.st.texaddu[i]  = d->texaddu[i];
        cmd.st.texaddrv[i] = d->texaddrv[i];
    }
    cmd.st.srcblend   = d->srcblend;
    cmd.st.dstblend   = d->dstblend;
    cmd.st.alphablend = d->alphablend;
    cmd.st.alphatest  = d->alphatest;
    cmd.st.alpharef   = d->alpharef;
    cmd.st.alphafunc  = d->alphafunc;
    cmd.st.zenable    = d->zenable;
    cmd.st.zwrite     = d->zwrite;
    cmd.st.zfunc      = d->zfunc;
    cmd.st.cull       = d->cull;
    cmd.st.texfactor  = d->texfactor;
    mz_render_submit(&cmd);
}

static void draw_vertices(uint32_t obj, uint32_t type, uint32_t start, uint32_t count,
                          uint32_t base, uint32_t stride, uint32_t numv) {
    d3d_dev_t *d = devstate(obj);
    if (!stride) stride = fvf_stride(d->fvf);
    if (count == 0) { return; }
    {   /* MONTEZUMA_STAGE1DUMP: raw vertex bytes of a two-stage draw. */
        static int on = -1;
        if (on < 0) on = getenv("MONTEZUMA_STAGE1DUMP") != NULL;
        static int shown;
        if (on && shown < 6 && d->texop[1] == 4 && d->stage_tex[1]) {
            shown++;
            fprintf(stderr, "[st1] fvf=%08X stride=%u base=%08X start=%u count=%u tex0=%08X tex1=%08X\n",
                    d->fvf, stride, base, start, count, d->cur_tex, d->stage_tex[1]);
            for (uint32_t vi = 0; vi < 4 && vi < count; vi++) {
                const uint8_t *p = (const uint8_t *)hle_ptr(base + (start + vi) * stride);
                fprintf(stderr, "   v%u:", vi);
                for (uint32_t b = 0; b < stride && b < 48; b++) fprintf(stderr, " %02X", p[b]);
                fprintf(stderr, "\n");
            }
        }
    }
    uint32_t tex = d->cur_tex;
    g_cur_prim = type;
    int step = (type==D3DPT_TRIANGLELIST)?3:(type==D3DPT_TRIANGLESTRIP||type==D3DPT_TRIANGLEFAN)?1:0;
    if (!step) { T("unsupported prim type %u\n", type); return; }
    if (type == D3DPT_TRIANGLESTRIP || type == D3DPT_TRIANGLEFAN) {
        for (uint32_t i = start + 2; i < start + count; i++) {
            vtx_t a = read_vertex(base, i-2, stride, d->fvf);
            vtx_t b = read_vertex(base, i-1, stride, d->fvf);
            vtx_t c = read_vertex(base, i, stride, d->fvf);
            if (type==D3DPT_TRIANGLEFAN && ((i-start)&1)) { vtx_t t=b; b=c; c=t; }
            draw_tri(d, a, b, c, tex);
        }
    } else {
        for (uint32_t i = start; i + 2 < start + count; i += 3) {
            draw_tri(d, read_vertex(base,i,stride,d->fvf),
                        read_vertex(base,i+1,stride,d->fvf),
                        read_vertex(base,i+2,stride,d->fvf), tex);
        }
    }
    d->prim_count += count;
}

/* =================== IDirect3D8 =================== */
static void d3_QI(void) {
    uint32_t d1 = MEM32(A32(1)), out = A32(2), self = A32(0), ans = 0;
    if (d1==IID_D3D8_D1 || d1==0) ans = self;
    if (out) MEM32(out) = ans;
    if (ans) MEM32(self+4)++;
    T("D3D8::QI d1=%08X -> %08X\n", d1, ans);
    RET(ans?S_OK:E_NOINTERFACE, 3);
}
static void d3_Release(void) { uint32_t s=A32(0), n=MEM32(s+4)?MEM32(s+4)-1:0; MEM32(s+4)=n; RET(n,1); }
static void d3_GetAdapterCount(void) { RET(1,1); }
static void d3_GetAdapterIdentifier(void) { uint32_t p=A32(3); if(p) memset(hle_ptr(p),0,552); T("GetAdapterIdentifier\n"); RET(D3D_OK,4); }
static void d3_GetAdapterModeCount(void) { RET(1,2); }

/* The resolution the game believes it is running at.
 *
 * The game's forms are authored for 1024x768 -- every Data/Forms/*.vsf starts
 * with "ScreenWidth 1024" and "Size 1024 768" (Newspaper.vsf), and the layout
 * code (sub_00472410) scales a form down by (screen - form) >> 3.
 *
 * This shim used to report 640x480 everywhere, so the game scaled a 1024x768
 * newspaper page into a 640x480 back buffer: the page came out shrunk with the
 * scene bleeding around its edges, its columns printed on top of each other,
 * and the "click anywhere" strip repeated. Report the mode the game was
 * authored for instead.
 *
 * MONTEZUMA_RES=WxH overrides it, so the effect can be A/B tested without a
 * rebuild (MONTEZUMA_RES=640x480 reproduces the old behaviour). */
static void d3d_display_size(uint32_t *w, uint32_t *h) {
    static int init; static uint32_t W = 1024, H = 768;
    if (!init) {
        init = 1;
        const char *e = getenv("MONTEZUMA_RES");
        if (e) {
            unsigned a = 0, b = 0;
            if (sscanf(e, "%ux%u", &a, &b) == 2 && a >= 320 && b >= 240 && a <= 4096 && b <= 4096) {
                W = a; H = b;
            }
        }
    }
    *w = W; *h = H;
}

static void d3_EnumAdapterModes(void) {
    uint32_t w, h; d3d_display_size(&w, &h);
    uint32_t p=A32(3); if(p){ MEM32(p)=w; MEM32(p+4)=h; MEM32(p+8)=0; MEM32(p+12)=D3DFMT_A8R8G8B8; }
    RET(D3D_OK,4);
}
static void d3_GetAdapterDisplayMode(void) {
    uint32_t w, h; d3d_display_size(&w, &h);
    uint32_t p=A32(2); if(p){ MEM32(p)=w; MEM32(p+4)=h; MEM32(p+8)=0; MEM32(p+12)=D3DFMT_X8R8G8B8; }
    T("GetAdapterDisplayMode\n"); RET(D3D_OK,3);
}
/* IDirect3D8::GetDeviceCaps(this, Adapter, DeviceType, pCaps) -> D3DCAPS8.
 *
 * D3DCAPS8 has NO size field: +0 is D3DDEVTYPE DeviceType, +4 AdapterOrdinal.
 * This was written DX9-style (treat p[0] as a caller-supplied byte count, echo
 * 424 into it, put "caps valid" at +4). The game read DeviceType back as 424
 * (0x1A8) and dereferenced it - SIGSEGV at guest VA 0x1A8, three frames into
 * the renderer chain (sub_00568A43). Same field layout as
 * Device8::GetDeviceCaps below, which was already right. */
static void d3_GetDeviceCaps(void) {
    uint32_t p=A32(3); T("GetDeviceCaps p=%08X\n",p);
    if (p) {
        memset(hle_ptr(p), 0, 208);     /* sizeof(D3DCAPS8) */
        MEM32(p+0)=D3DDEVTYPE_HAL;      /* DeviceType     */
        MEM32(p+4)=0;                   /* AdapterOrdinal */
        MEM32(p+88)=2048;               /* MaxTextureWidth  */
        MEM32(p+92)=2048;               /* MaxTextureHeight */
        MEM32(p+96)=256;                /* MaxVolumeExtent  */
        MEM32(p+100)=2048;              /* MaxTextureRepeat */
        MEM32(p+108)=2;                 /* MaxAnisotropy    */
        MEM32(p+148)=8;                 /* MaxTextureBlendStages   */
        MEM32(p+152)=8;                 /* MaxSimultaneousTextures */
        MEM32(p+160)=8;                 /* MaxActiveLights          */
        MEM32(p+180)=0xFFFF;            /* MaxPrimitiveCount        */
        MEM32(p+184)=0xFFFF;            /* MaxVertexIndex           */
        MEM32(p+188)=16;                /* MaxStreams               */
        MEM32(p+192)=508;               /* MaxStreamStride          */
    }
    RET(D3D_OK,4);
}

/* forward decls for device methods used from CreateDevice */
static void dv_BeginScene(void), dv_EndScene(void), dv_Clear(void);

static void dev_CreateDevice(void) {
    /* (this, Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentParams, ppDevice) */
    uint32_t pp = A32(6), d = new_obj8(g_vt_Device8, K_DEVICE8, DEVOFF + sizeof(d3d_dev_t));
    uint32_t st = state_of(d);
    d3d_dev_t *dv = (d3d_dev_t *)hle_ptr(st + DEVOFF);
    memset(dv, 0, sizeof(*dv));
    {   /* D3D defaults that are NOT zero. TEXTUREFACTOR is white in D3D, and a
         * stage that selects it while we keep 0 draws solid black. These were
         * set before the memset above and so were lost. */
        dv->texfactor = 0xFFFFFFFFu;
        dv->alphafunc = D3DCMP_ALWAYS;
        dv->zenable = 1;    /* D3D8 default: D3DZB_TRUE */
        dv->zwrite  = 1;    /* D3D8 default: TRUE */
        dv->zfunc = D3DCMP_LESSEQUAL;
        dv->srcblend = 2;   /* D3DBLEND_ONE */
        dv->dstblend = 1;   /* D3DBLEND_ZERO */
    }
    dv->self = d; dv->fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
    mat_identity(dv->mw); mat_identity(dv->mv); mat_identity(dv->mp);
    dv->mvp_dirty = 1;
    dv->vp_x = 0; dv->vp_y = 0; dv->vp_minz = 0.0f; dv->vp_maxz = 1.0f;
    for (int i = 0; i < 8; i++) { dv->texaddu[i] = 1; dv->texaddrv[i] = 1; }  /* WRAP */
    /* D3D8 defaults: stage 0 modulates texture with the current colour, every
     * later stage is disabled. */
    dv->texop[0] = D3DTOP_MODULATE; dv->alphaop[0] = D3DTOP_MODULATE;
    dv->texarg1[0] = D3DTA_TEXTURE; dv->texarg2[0] = D3DTA_DIFFUSE;
    dv->alphaarg1[0] = D3DTA_TEXTURE; dv->alphaarg2[0] = D3DTA_DIFFUSE;
    uint32_t p = A32(5);
    uint32_t w, h; d3d_display_size(&w, &h);
    if (p) { w = MEM32(p); h = MEM32(p+4); }
    if (w == 0 || h == 0) { d3d_display_size(&w, &h); }
    dv->w = w; dv->h = h;
    dv->vp_w = w; dv->vp_h = h;
    g_dev_obj = d; g_dev_hwnd = A32(3); g_dev_flags = A32(4);
    int pitch = (int)w * 4;
    uint32_t fb = hle_va(hle_alloc((uint32_t)pitch * h));
    dv->fb_va = fb; dv->fb_pitch = (uint32_t)pitch;
    g_fb_va = fb; g_fb_w = (int)w; g_fb_h = (int)h; g_fb_pitch = pitch;
    memset(hle_ptr(fb), 0, (size_t)pitch * h);
    {   float *zb = zbuf_ensure(g_fb_w, g_fb_h);
        if (zb) for (int i = 0; i < g_fb_w * g_fb_h; ++i) zb[i] = 1.0f;
    }
    publish_frame();
    if (pp) MEM32(pp) = d;
    W("CreateDevice %ux%u -> obj 0x%08X fb 0x%08X\n", w, h, d, fb);
    RET(D3D_OK, 7);
}

/* =================== IDirect3DDevice8 =================== */
static void d3dev_Release(void) {
    uint32_t s=A32(0), n=MEM32(s+4)?MEM32(s+4)-1:0; MEM32(s+4)=n; RET(n,1);
}
/* sizeof(D3DCAPS8) is 208 (52 DWORD/float fields, d3d8caps.h). 424 is the
 * D3DCAPS9 size and used to overwrite 216 bytes past the caller's struct --
 * on this game that smashed its own saved ebx/ebp/esi/edi and the NULL-pointer
 * crash landed three frames away. Field offsets matter too: DeviceType is at
 * +0 (a D3DDEVTYPE), MaxTextureWidth/Height at +88/+92. */
static void dv_GetDeviceCaps(void) {
    uint32_t p=A32(1);
    if(p){
        memset(hle_ptr(p),0,208);
        MEM32(p+0)=1;            /* D3DDEVTYPE_HAL */
        MEM32(p+88)=2048;        /* MaxTextureWidth  */
        MEM32(p+92)=2048;        /* MaxTextureHeight */
        MEM32(p+96)=256;         /* MaxVolumeExtent  */
        MEM32(p+100)=2048;       /* MaxTextureRepeat */
        MEM32(p+108)=2;          /* MaxAnisotropy    */
        MEM32(p+148)=8;          /* MaxTextureBlendStages     */
        MEM32(p+152)=8;          /* MaxSimultaneousTextures   */
        MEM32(p+160)=8;          /* MaxActiveLights           */
        MEM32(p+180)=0xFFFF;     /* MaxPrimitiveCount        */
        MEM32(p+184)=0xFFFF;     /* MaxVertexIndex           */
        MEM32(p+188)=16;         /* MaxStreams               */
        MEM32(p+192)=508;        /* MaxStreamStride          */
    }
    RET(D3D_OK,2);
}
/* GetDirect3D(this, IDirect3D8 **ppD3D). D3D8 AddRefs before handing the
 * interface back. Leaving the out param unwritten is not a harmless stub: the
 * game stores it and dereferences it to reach IDirect3D8::CheckDeviceFormat
 * a few instructions later (0x00566B41 read guest VA 0 and died). */
static void dv_GetDirect3D(void) {
    uint32_t pp=A32(1);
    if(pp) MEM32(pp)=hle_d3d8_obj;
    if(hle_d3d8_obj) MEM32(hle_d3d8_obj+4)++;
    T("Device8::GetDirect3D -> 0x%08X\n", hle_d3d8_obj);
    RET(D3D_OK,2);
}
static void dv_GetDisplayMode(void) {    d3d_dev_t *d=devstate(A32(0)); uint32_t p=A32(1);
    if(p){ MEM32(p)=d->w; MEM32(p+4)=d->h; MEM32(p+8)=0; MEM32(p+12)=D3DFMT_X8R8G8B8; }
    RET(D3D_OK,2);
}/* =================== resources =================== */
/* Texture8/Surface8/VertexBuffer8::GetDevice(this, IDirect3DDevice8 **ppDevice).
 * D3D8 AddRefs the device and hands it back; a resource always has one. */
static void res_GetDevice(void) {
    uint32_t pp=A32(1);
    if(pp) MEM32(pp)=g_dev_obj;
    if(g_dev_obj) MEM32(g_dev_obj+4)++;
    T("GetDevice -> 0x%08X\n", g_dev_obj);
    RET(D3D_OK,2);
}
/* Device8::GetCreationParameters(this, D3DDEVICE_CREATION_PARAMETERS *p):
 * +0 AdapterOrdinal, +4 DeviceType (D3DDEVTYPE_HAL=1), +8 hFocusWindow,
 * +12 BehaviorFlags. 16 bytes. */
static void dv_GetCreationParameters(void) {
    uint32_t p=A32(1);
    if(p){ memset(hle_ptr(p),0,16); MEM32(p)=0; MEM32(p+4)=1; MEM32(p+8)=g_dev_hwnd; MEM32(p+12)=g_dev_flags; }
    T("Device8::GetCreationParameters hwnd=%08X flags=%08X\n", g_dev_hwnd, g_dev_flags);
    RET(D3D_OK,2);
}
/* Device8::GetDepthStencilSurface(this, ppSurface). This shim never creates a
 * depth-stencil surface, so the honest answer is "none" - but the out param
 * must still be written, or the caller dereferences whatever was on its stack. */
static void dv_GetDepthStencilSurface(void) {
    uint32_t pp=A32(1); if(pp) MEM32(pp)=0;
    T("Device8::GetDepthStencilSurface -> none\n");
    RET(D3D_OK,2);
}
/* Device8::CreateTexture(this,w,h,levels,usage,format,pool,ppTex) */
static void dv_CreateTexture(void) {
    /* (this,w,h,levels,usage,format,pool,ppTex) */
    uint32_t w=A32(1), h=A32(2), fmt=A32(5), pp=A32(7);
    if(!w) w=1; if(!h) h=1;
    uint32_t t = new_obj8(g_vt_Texture8, K_TEXTURE8, 16);  /* tex state: kind,self,surface */
    uint32_t ts = state_of(t);
    uint32_t surf = make_surface(g_vt_Surface8, w, h, fmt, 0);
    MEM32(ts+8) = surf;                            /* mip level 0 */
    textrack_create(t, surf);
    if (pp) MEM32(pp) = t;
    {   /* MONTEZUMA_TEXCREATE: which object ids are level-specific textures.
         * Objects created but never locked are the ones that draw black. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_TEXCREATE") != NULL) : on;
        if (on) fprintf(stderr, "[ctex] tex=%08X surf=%08X %ux%u lv=%u usage=%u fmt=%u pool=%u\n",
                        t, surf, w, h, A32(3), A32(4), fmt, A32(6));
    }
    T("CreateTexture %ux%u fmt=%u -> 0x%08X (surf 0x%08X)\n", w,h,fmt,t,surf);
    RET(D3D_OK,8);
}
static void dv_CreateImageSurface(void) {
    uint32_t w=A32(1),h=A32(2),fmt=A32(3),pp=A32(4);
    uint32_t s = make_surface(g_vt_Surface8, w, h, fmt, 0);
    if (pp) MEM32(pp) = s;
    T("CreateImageSurface %ux%u fmt=%u -> 0x%08X\n",w,h,fmt,s);
    RET(D3D_OK,5);
}
static void dv_CreateVertexBuffer(void) {
    /* (this, Size, Usage, FVF, Pool, ppVB) */
    uint32_t sz=A32(1), fvf=A32(3), pp=A32(5);
    uint32_t v = new_obj8(g_vt_VB8, K_VB8, 16);  /* vb state: kind,self,dataVA,size,fvf */
    uint32_t vs = state_of(v);
    uint32_t data = hle_va(hle_alloc(sz ? sz : 4));
    MEM32(vs+8)=data; MEM32(vs+12)=sz; MEM32(vs+16)=fvf;
    if(pp) MEM32(pp)=v;
    T("CreateVertexBuffer size=%u fvf=%08X -> 0x%08X (pp=%08X)\n",sz,fvf,v,pp);
    RET(D3D_OK,6);
}
/* Device8::CreateIndexBuffer(this, Length, Usage, Format, Pool, ppIB).
 * Same object shape as a vertex buffer (slot 11 Lock, 12 Unlock, 13 GetDesc),
 * so it shares vt_VertexBuffer8 and is told apart by its state kind. The game
 * builds a dynamic 65536-entry D3DFMT_INDEX16 pool on this; a stub that
 * returns D3D_OK without writing ppIB leaves the pool's buffer NULL, and its
 * first Alloc throws VisualShapeD3DException(3). */
static void dv_CreateIndexBuffer(void) {
    uint32_t sz=A32(1), fmt=A32(3), pp=A32(5);
    uint32_t v = new_obj8(g_vt_VB8, K_IB8, 16);
    uint32_t st = state_of(v);
    uint32_t data = hle_va(hle_alloc(sz ? sz : 4));
    MEM32(st+8)=data; MEM32(st+12)=sz; MEM32(st+16)=fmt;
    if(pp) MEM32(pp)=v;
    T("CreateIndexBuffer size=%u fmt=%u -> 0x%08X (pp=%08X)\n",sz,fmt,v,pp);
    RET(D3D_OK,6);
}
static void dv_GetBackBuffer(void) {
    /* (this, SwapChain, BackBuffer, Type, ppSurface) */
    uint32_t pp=A32(4);
    d3d_dev_t *d=devstate(A32(0));
    /* wrap the framebuffer as a surface object, cached per device */
    uint32_t st = state_of(A32(0));
    uint32_t surf = MEM32(st + 64);
    if (!surf) {
        surf = new_obj8(g_vt_Surface8, K_SURFACE8, 40);
        uint32_t ss = state_of(surf);
        SURF_PX(ss)=d->fb_va; SURF_W(ss)=d->w; SURF_H(ss)=d->h;
        SURF_PITCH(ss)=d->fb_pitch; SURF_FMT(ss)=D3DFMT_A8R8G8B8; SURF_BPP(ss)=4;
        MEM32(st+64)=surf;
    }
    if(pp) MEM32(pp)=surf;
    T("GetBackBuffer -> 0x%08X\n",surf);
    RET(D3D_OK,4);
}
static void dv_SetRenderTarget(void) {
    {   /* A render-target pass we ignore paints its work straight onto the
         * scene, which is how a post-process quad ends up as a hard overlay. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_RTTRACE") != NULL) : on;
        if (on) { static int n; if (n < 40) { n++; fprintf(stderr, "[rt] SetRenderTarget surf=%08X (#%d)\n", A32(1), n); } }
    }
    T("SetRenderTarget surf=%08X\n",A32(1)); RET(D3D_OK,3);
}
static void dv_GetRenderTarget(void) { uint32_t pp=A32(1); d3d_dev_t*d=devstate(A32(0)); if(pp){ /* reuse backbuffer surface */ uint32_t s=MEM32(state_of(A32(0))+64); if(!s) dv_GetBackBuffer(); MEM32(pp)=MEM32(state_of(A32(0))+64);} RET(D3D_OK,2); }
static void dv_BeginScene(void) { T("BeginScene\n"); RET(D3D_OK,1); }
static void dv_EndScene(void) { extern uint32_t g_rt_frame; g_rt_frame++; publish_frame(); T("EndScene\n"); RET(D3D_OK,1); }
static void dv_Clear(void) {
    /* (this, Count, pRects, Flags, Color, Z, Stencil) */
    d3d_dev_t *d=devstate(A32(0)); uint32_t flags=A32(3), color=A32(4), zbits=A32(5);
    if (!g_fb_va) RET(D3D_OK,7);
    {   /* MONTEZUMA_ZTRACE */
        static int on = -1;
        if (on < 0) on = getenv("MONTEZUMA_ZTRACE") != NULL;
        if (on) {
            static uint32_t seen[16]; static int nseen;
            int i, dup = 0;
            for (i = 0; i < nseen; ++i) if (seen[i] == flags) dup = 1;
            if (!dup && nseen < 16) {
                float zf; memcpy(&zf, &zbits, 4);
                seen[nseen++] = flags;
                fprintf(stderr, "[zclear] f=%u flags=%u z=%.3f\n", g_rt_frame, flags, zf);
            }
        }
    }
    if (flags & D3DCLEAR_TARGET) {
        mz_render_clear(color);
        /* MONTEZUMA_NOCLEAR=1 skips the colour fill: the cheapest way to tell
         * "nothing is being drawn" from "something draws and then something
         * else clears over it". */
        static int noclear = -1;
        if (noclear < 0) noclear = getenv("MONTEZUMA_NOCLEAR") != NULL;
        if (!noclear) {
            /* Same layout as the draw path: D3DCOLOR is 0xAARRGGBB and is
             * stored verbatim (bytes B,G,R,A). The old bgra_to_rgba() here
             * swapped R and B, so the clear colour never matched the sprites
             * drawn over it. */
            uint32_t c = color;
            uint32_t *fb=(uint32_t*)hle_ptr(g_fb_va);
            int n = g_fb_w*g_fb_h;
            for(int i=0;i<n;i++) fb[i]=c;
        } else {
            static int once;
            if (!once) { once = 1; W("[clear] skipped, colour would be %08X\n", color); }
        }
    }
    if (flags & D3DCLEAR_ZBUFFER) {
        float z;
        memcpy(&z, &zbits, 4);
        float *zb = zbuf_ensure(g_fb_w, g_fb_h);
        if (zb) {
            int n = g_fb_w * g_fb_h;
            for (int i = 0; i < n; ++i) zb[i] = z;
        }
    }
    T("Clear flags=%u color=%08X\n",flags,color);
    RET(D3D_OK,7);
}
/* ---- fixed-function transform state ----
 * D3DTRANSFORMSTATETYPE: VIEW 2, PROJECTION 3, TEXTURE0..7 16..23, WORLD 256,
 * WORLD1..3 257..259. Only W/V/P feed the vertex path; texture transforms and
 * the extra world matrices are accepted and folded into world. */
static float *xform_slot(d3d_dev_t *d, uint32_t state) {
    switch (state) {
    case 2:   return d->mv;
    case 3:   return d->mp;
    case 256: case 257: case 258: case 259: return d->mw;
    default:  return NULL;
    }
}
/* Device8::SetTransform(this, State, const D3DMATRIX *pMatrix). 16 floats. */
static void dv_SetTransform(void) {
    d3d_dev_t *d = devstate(A32(0));
    uint32_t state = A32(1), src = A32(2);
    float *dst = xform_slot(d, state);
    if (!dst || !src) { T("SetTransform state=%u ignored\n", state); RET(D3D_OK,3); }
    memcpy(dst, hle_ptr(src), 16 * sizeof(float));
    d->mvp_dirty = 1;
    T("SetTransform state=%u [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f]\n", state,
      dst[0], dst[1], dst[2], dst[3], dst[12], dst[13], dst[14], dst[15]);
    { static int shown[3];
      int k = (state == 2) ? 0 : (state == 3) ? 1 : (state == 256) ? 2 : -1;
      if (k >= 0 && shown[k] < 2) {
          shown[k]++;
          fprintf(stderr, "[xform] state=%u\n", state);
          for (int r = 0; r < 4; r++)
              fprintf(stderr, "[xform]   %8.4f %8.4f %8.4f %8.4f\n",
                      dst[4*r], dst[4*r+1], dst[4*r+2], dst[4*r+3]);
      } }
    RET(D3D_OK,3);
}
static void dv_GetTransform(void) {
    d3d_dev_t *d = devstate(A32(0));
    uint32_t state = A32(1), out = A32(2);
    float *src = xform_slot(d, state);
    if (out && src) memcpy(hle_ptr(out), src, 16 * sizeof(float));
    RET(D3D_OK,3);
}
/* Device8::MultiplyTransform(this, State, pMatrix): the current transform is
 * replaced by current * pMatrix, matching the row-vector convention above. */
static void dv_MultiplyTransform(void) {
    d3d_dev_t *d = devstate(A32(0));
    uint32_t state = A32(1), src = A32(2);
    float *dst = xform_slot(d, state);
    if (!dst || !src) { RET(D3D_OK,3); }
    mat_mul(dst, (const float *)hle_ptr(src), dst);
    d->mvp_dirty = 1;
    T("MultiplyTransform state=%u\n", state);
    RET(D3D_OK,3);
}
/* Device8::SetViewport(this, const D3DVIEWPORT8 *pViewport):
 * {DWORD X, Y, Width, Height; float MinZ, MaxZ} = 24 bytes. */
static void dv_SetViewport(void) {
    d3d_dev_t *d = devstate(A32(0));
    uint32_t p = A32(1);
    if (p) {
        d->vp_x = (int32_t)MEM32(p); d->vp_y = (int32_t)MEM32(p + 4);
        d->vp_w = MEM32(p + 8);      d->vp_h = MEM32(p + 12);
        memcpy(&d->vp_minz, hle_ptr(p + 16), 4);
        memcpy(&d->vp_maxz, hle_ptr(p + 20), 4);
        if (!d->vp_w || !d->vp_h || d->vp_w > 4096 || d->vp_h > 4096) {
            d->vp_x = 0; d->vp_y = 0; d->vp_w = d->w; d->vp_h = d->h;
        }
    }
    {   /* do the various passes narrow the viewport? if so, a full-screen
         * effect must be clipped to it instead of painting over the HUD. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_VPTRACE") != NULL) : on;
        static int32_t lx = -9999, ly; static uint32_t lw, lh;
        if (on && (lx != d->vp_x || ly != d->vp_y || lw != d->vp_w || lh != d->vp_h)) {
            lx = d->vp_x; ly = d->vp_y; lw = d->vp_w; lh = d->vp_h;
            fprintf(stderr, "[vp] %d,%d %ux%u\n", (int)d->vp_x, (int)d->vp_y, d->vp_w, d->vp_h);
        }
    }
    T("SetViewport %d,%d %ux%u z=%.2f..%.2f\n", (int)d->vp_x, (int)d->vp_y,
      d->vp_w, d->vp_h, d->vp_minz, d->vp_maxz);
    RET(D3D_OK,2);
}
static void dv_GetViewport(void) {
    uint32_t p=A32(1); d3d_dev_t*d=devstate(A32(0));
    if(p){ memset(hle_ptr(p),0,24);
        MEM32(p)= (uint32_t)d->vp_x; MEM32(p+4)=(uint32_t)d->vp_y;
        MEM32(p+8)=d->vp_w; MEM32(p+12)=d->vp_h;
        memcpy(hle_ptr(p+16),&d->vp_minz,4); memcpy(hle_ptr(p+20),&d->vp_maxz,4); }
    RET(D3D_OK,2);
}
static void dv_SetRenderState(void) {
    d3d_dev_t *d=devstate(A32(0)); uint32_t s=A32(1), v=A32(2);
    switch(s){
    case D3DRS_ALPHABLENDENABLE: d->alphablend=v; break;
    case D3DRS_SRCBLEND: d->srcblend=v; break;
    case D3DRS_DESTBLEND: d->dstblend=v; break;
    case D3DRS_ZENABLE: d->zenable=v; break;
    case D3DRS_LIGHTING: d->lighton=v; break;
    case D3DRS_CULLMODE: d->cull=v; break;
    case D3DRS_ALPHATESTENABLE: d->alphatest=v; break;
    case D3DRS_ALPHAREF: d->alpharef=v; break;
    case D3DRS_ALPHAFUNC: d->alphafunc=v; break;
    case D3DRS_ZWRITEENABLE: d->zwrite=v; break;
    case D3DRS_ZFUNC: d->zfunc=v; break;
    case D3DRS_DITHERENABLE: d->dither=v; break;
    case D3DRS_TEXTUREFACTOR: d->texfactor=v; break;
    }
    {   /* MONTEZUMA_ZTRACE: every change of the three Z states. D3D8 defaults
         * are ZENABLE=1, ZWRITEENABLE=1, ZFUNC=LESSEQUAL(4), so even a game
         * that never sets ZENABLE relies on depth testing unless it forces
         * ZFUNC=ALWAYS(8). */
        static int on = -1;
        if (on < 0) on = getenv("MONTEZUMA_ZTRACE") != NULL;
        if (on && (s == D3DRS_ZENABLE || s == D3DRS_ZWRITEENABLE || s == D3DRS_ZFUNC)) {
            static uint32_t last[3] = {1, 1, 4};
            int idx = s == D3DRS_ZENABLE ? 0 : s == D3DRS_ZWRITEENABLE ? 1 : 2;
            if (last[idx] != v) {
                fprintf(stderr, "[zstate] f=%u s=%u %u->%u\n", g_rt_frame, s, last[idx], v);
                last[idx] = v;
            }
        }
    }
    {   /* MONTEZUMA_STAGETRACE also lists every render-state id the game
         * touches: an id we never store silently keeps its zero default, which
         * is exactly how a "select texture factor" stage ends up drawing black. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_STAGETRACE") != NULL) : on;
        if (on) {
            static uint32_t seen[256]; static int n;
            int dup = 0;
            for (int i = 0; i < n; i++) if (seen[i] == s) dup = 1;
            if (!dup && n < 256) { seen[n++] = s; fprintf(stderr, "[rs] id=%u first=%u\n", s, v); }
        }
    }
    if ((s == 19 || s == 20) && getenv("MONTEZUMA_PROBE_PX"))
        fprintf(stderr, "[rsblend] f=%u s=%u v=%u guest=%08X\n", g_rt_frame, s, v, g_cur_func);
    T("SetRenderState %u=%u\n",s,v); RET(D3D_OK,3);
}
static void dv_GetRenderState(void) {
    d3d_dev_t *d=devstate(A32(0)); uint32_t s=A32(1), p=A32(2); uint32_t v=0;
    switch(s){
    case D3DRS_ALPHABLENDENABLE: v=d->alphablend; break;
    case D3DRS_SRCBLEND: v=d->srcblend; break;
    case D3DRS_DESTBLEND: v=d->dstblend; break;
    case D3DRS_ZENABLE: v=d->zenable; break;
    case D3DRS_LIGHTING: v=d->lighton; break;
    case D3DRS_ALPHATESTENABLE: v=d->alphatest; break;
    case D3DRS_ALPHAREF: v=d->alpharef; break;
    case D3DRS_ALPHAFUNC: v=d->alphafunc; break;
    case D3DRS_ZWRITEENABLE: v=d->zwrite; break;
    case D3DRS_ZFUNC: v=d->zfunc; break;
    case D3DRS_TEXTUREFACTOR: v=d->texfactor; break;
    }
    T("GetRenderState %u -> %u (p=%08X)\n",s,v,p);
    if(p) MEM32(p)=v; RET(D3D_OK,3);
}
static void dv_SetTexture(void) {
    d3d_dev_t *d = devstate(A32(0)); uint32_t s = A32(1), t = A32(2);
    if (s < 8) d->stage_tex[s] = t;
    {   /* MONTEZUMA_BINDTRACE: texture binds in draw order. A pass that draws a
         * full-UV quad with nothing bound is the giveaway that the bind was
         * lost, not that the art is solid. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_BINDTRACE") != NULL) : on;
        static int n;
        if (on && g_rt_frame >= 100 && n < 200) { n++; fprintf(stderr, "[bind] f=%u stage=%u tex=%08X\n", g_rt_frame, s, t); }
    }
    bind_push(s, t);
    {   /* A stage-0 bind of NULL is suspicious: the game is then drawing with
         * no texture at all. Print the guest return address so the call site can
         * be read out of the recompiled listing and its intent checked. */
        static int on = -1;
        if (on < 0) on = getenv("MONTEZUMA_NULLTEX") != NULL;
        if (on && t == 0) fprintf(stderr, "[nulltex] f=%u stage=%u caller=%08X\n",
                                  g_rt_frame, s, MEM32(g_esp));
    }
    if (s == 0) d->cur_tex = t;
    {   /* Which stages get bound at all tells us whether the art uses a
         * second texture as its alpha source. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_STAGETRACE") != NULL) : on;
        static uint32_t seen[16]; static int n;
        if (on) {
            int dup = 0;
            for (int i = 0; i < n; i++) if (seen[i] == s) dup = 1;
            if (!dup && n < 16) { seen[n++] = s; fprintf(stderr, "[stagebind] stage=%u first_tex=%08X\n", s, t); }
        }
    }
    T("SetTexture stage=%u tex=%08X\n",s,t); RET(D3D_OK,3);
}
static void dv_GetTexture(void) { d3d_dev_t*d=devstate(A32(0)); uint32_t s=A32(1),p=A32(2); if(p) MEM32(p)=(s==0)?d->cur_tex:0; RET(D3D_OK,3); }
static void dv_SetTextureStageState(void) {
    d3d_dev_t*d=devstate(A32(0)); uint32_t s=A32(1),t=A32(2),v=A32(3);
    if(s<8){
        if(t==D3DTSS_COLOROP)d->texop[s]=v;
        else if(t==D3DTSS_COLORARG1)d->texarg1[s]=v;
        else if(t==D3DTSS_COLORARG2)d->texarg2[s]=v;
        else if(t==D3DTSS_ALPHAOP)d->alphaop[s]=v;
        else if(t==D3DTSS_ALPHAARG1)d->alphaarg1[s]=v;
        else if(t==D3DTSS_ALPHAARG2)d->alphaarg2[s]=v;
        else if(t==13/*ADDRESSU*/ || t==1/*legacy ADDRESS*/)d->texaddu[s]=v;
        else if(t==14/*ADDRESSV*/)d->texaddrv[s]=v;
        /* D3DTSS_MIN/MAG/MIPFILTER = 16/17/18; D3DTEXF_POINT 1, LINEAR 2. We
         * have no mip chain, so any LINEAR request on min or mag is served by
         * bilinear on level 0 rather than silently dropping to point. */
        else if(t==16/*MINFILTER*/ || t==17/*MAGFILTER*/) {
            if (v == 2) d->texlin[s] = 1;
        }
    }
    {   /* MONTEZUMA_STAGETRACE: the game may compose colour+mask with two
         * texture stages; without this list there is no way to know which
         * stage ops it actually asks for. Deduped, so the output stays small. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_STAGETRACE") != NULL) : on;
        if (on) {
            static uint32_t seen[256][3]; static int n;
            int dup = 0;
            for (int i = 0; i < n; i++)
                if (seen[i][0] == s && seen[i][1] == t && seen[i][2] == v) { dup = 1; break; }
            if (!dup && n < 256) {
                seen[n][0] = s; seen[n][1] = t; seen[n][2] = v; n++;
                fprintf(stderr, "[stage] stage=%u type=%u val=%u\n", s, t, v);
            }
        }
    }
    T("SetTextureStageState stage=%u type=%u val=%u\n",s,t,v); RET(D3D_OK,4);
}
static void dv_GetTextureStageState(void) {
    d3d_dev_t*d=devstate(A32(0)); uint32_t s=A32(1),t=A32(2),p=A32(3); uint32_t v=0;
    if(s<8){
        if(t==D3DTSS_COLOROP)v=d->texop[s];
        else if(t==D3DTSS_ALPHAOP)v=d->alphaop[s];
        else if(t==D3DTSS_ALPHAARG1)v=d->alphaarg1[s];
        else if(t==D3DTSS_ALPHAARG2)v=d->alphaarg2[s];
        else if(t==D3DTSS_COLORARG1)v=d->texarg1[s];
        else if(t==D3DTSS_COLORARG2)v=d->texarg2[s];
        else if(t==13 || t==1)v=d->texaddu[s];
        else if(t==14)v=d->texaddrv[s];
    }
    if(p) MEM32(p)=v; RET(D3D_OK,4);
}
static void dv_DrawPrimitive(void) {
    g_drawfn = "DP";
    /* (this, Type, StartVertex, PrimitiveCount) -- from stream 0 VB */
    d3d_dev_t*d=devstate(A32(0)); uint32_t type=A32(1),start=A32(2),cnt=A32(3);
    uint32_t vb=d->stream_vb;
    if(vb && STKIND(vb)==K_VB8){ uint32_t vs=state_of(vb); draw_vertices(A32(0),type,start,cnt*3,MEM32(vs+8),d->stream_stride?d->stream_stride:fvf_stride(d->fvf),MEM32(vs+12)/4); }
    T("DrawPrimitive type=%u start=%u cnt=%u vb=%08X fvf=%08X\n",type,start,cnt,vb,d->fvf);
    RET(D3D_OK,4);
}
/* Device8::DrawIndexedPrimitive(this, Type, MinIndex, NumVertices, StartIndex,
 * PrimitiveCount). This is the only drawing call the game makes -- 586k of them
 * in 25 s of menu -- so it is where the picture comes from. The indices are
 * 16-bit into stream 0 (CreateIndexBuffer 131072 bytes, D3DFMT_INDEX16), and
 * SetIndices' BaseVertexIndex is added to each one, as D3D8 specifies.
 *
 * Index order is what makes the winding (and so the backface test) come out
 * right, so a strip's odd triangles are swapped exactly as draw_vertices does
 * for the non-indexed call. */
static void dv_DrawIndexedPrimitive(void) {
    g_drawfn = "DIP";
    d3d_dev_t *d=devstate(A32(0));
    uint32_t type=A32(1), start=A32(4), prims=A32(5);
    uint32_t ib=d->ib, vb=d->stream_vb;
    if(!prims || !ib || !vb) RET(D3D_OK,6);
    uint32_t ist=state_of(ib), vs=state_of(vb);
    uint32_t idata=MEM32(ist+8), isz=MEM32(ist+12), ifmt=MEM32(ist+16);
    uint32_t vdata=MEM32(vs+8);
    if(!idata || !vdata) { T("DrawIndexedPrimitive: empty ib/vb\n"); RET(D3D_OK,6); }
    int is32 = (ifmt==102u);                 /* D3DFMT_INDEX32; 101 = INDEX16 */
    uint32_t step = is32?4u:2u, have = isz/step;
    uint32_t nidx = (type==D3DPT_TRIANGLELIST)? prims*3u : prims+2u;
    if(start >= have) { T("DrawIndexedPrimitive: start %u past %u\n", start, have); RET(D3D_OK,6); }
    if(start + nidx > have) nidx = have - start;   /* tolerate a short tail */
    uint32_t stride = d->stream_stride ? d->stream_stride : fvf_stride(d->fvf);
    uint8_t *ip=(uint8_t*)hle_ptr(idata);
    {   /* one-shot detail: the index stream and what each index resolves to */
        static int shown;
        if (shown < 4) {
            shown++;
            fprintf(stderr, "[draw] type=%u start=%u prims=%u nidx=%u base=%d stride=%u vb=%08X ib=%08X\n",
                    type, start, prims, nidx, (int)d->base_vertex, stride, vdata, idata);
            for (uint32_t k = 0; k < 8 && k < nidx; k++) {
                uint32_t ix = (is32 ? ((const uint32_t*)ip)[start+k]
                                    : (uint32_t)((const uint16_t*)ip)[start+k]);
                vtx_t t = read_vertex(vdata, (int)ix + d->base_vertex, stride, d->fvf);
                fprintf(stderr, "[draw]   #%u idx=%u -> (%.1f,%.1f) uv=(%.2f,%.2f)\n",
                        k, ix, t.x, t.y, t.u, t.v);
            }
        }
    }
    uint32_t tex=d->cur_tex;
    g_cur_prim = type;
    {   /* per-frame triangle accounting, see dstat_add */
        static int on = -1;
        if (on < 0) on = getenv("MONTEZUMA_DRAWSTAT") != NULL;
        if (on) dstat_add(tex, (type==D3DPT_TRIANGLELIST) ? nidx/3u : (nidx>=2 ? nidx-2 : 0));
    }
    /* One-shot probe of the vertex space: FVF 0x242 is D3DFVF_XYZ, i.e. the
     * vertices still need the world/view/projection transform, and this
     * rasteriser has none -- it treats them as screen pixels. Printing the
     * first one tells which of the two it is without a debugger. */
    static int probed;
    if(!probed && (start+nidx) > start) {
        probed = 1;
        uint32_t base2 = MEM32(ist+8);
        fprintf(stderr, "[probe] fvf=%08X stride=%u fb=%ux%u prims=%u\n",
                d->fvf, stride, g_fb_w, g_fb_h, prims);
        for (uint32_t k = 0; k < 6 && start + k < start + nidx; k++) {
            uint32_t i0 = is32 ? ((const uint32_t*)hle_ptr(base2))[start+k]
                               : (uint32_t)((const uint16_t*)hle_ptr(base2))[start+k];
            vtx_t t = read_vertex(vdata, (int)i0 + d->base_vertex, stride, d->fvf);
            vtx_t s = t;
            int ok = xform_vertex(d, &s);
            fprintf(stderr, "[probe]   idx[%u]=%u v=(%.2f, %.2f, %.2f) uv=(%.3f, %.3f) dif=%08X -> screen=(%.1f, %.1f) iw=%.4f %s\n",
                    k, i0, t.x, t.y, t.z, t.u, t.v, t.diffuse, s.x, s.y, s.iw,
                    ok ? "" : "BEHIND");
        }
    }
    {   /* MONTEZUMA_STAGE1DUMP: raw vertex bytes of a two-stage draw. */
        static int on = -1;
        if (on < 0) on = getenv("MONTEZUMA_STAGE1DUMP") != NULL;
        static int shown, shown2;
        if (on && shown2 < 3 && d->cur_tex == 0x16DE45E0u && d->texop[1] == 4 && d->stage_tex[1]) {
            shown2++;
            fprintf(stderr, "[st1full] fvf=%08X stride=%u start=%u nidx=%u tex1=%08X\n",
                    d->fvf, stride, start, nidx, d->stage_tex[1]);
            for (uint32_t k = 0; k < nidx && k < 60; k++) {
                uint32_t ix = is32 ? ((const uint32_t*)ip)[start + k]
                                   : (uint32_t)((const uint16_t*)ip)[start + k];
                const uint8_t *p = (const uint8_t *)hle_ptr(vdata + (ix + d->base_vertex) * stride);
                fprintf(stderr, "   i%u idx=%u raw=", k, ix);
                for (uint32_t b = 0; b < stride && b < 36; b++) fprintf(stderr, "%02X", p[b]);
                float f[8]; memcpy(f, p, 32);
                fprintf(stderr, "  f=(%.2f,%.2f,%.2f,%.3f | %.4f,%.4f,%.4f,%.4f)\n",
                        f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
            }
        }
        if (on && shown < 4000 && d->texop[1] == 4 && d->stage_tex[1]) {
            shown++;
            fprintf(stderr, "[st1] fvf=%08X stride=%u vb=%08X start=%u nidx=%u tex0=%08X tex1=%08X\n",
                    d->fvf, stride, vdata, start, nidx, d->cur_tex, d->stage_tex[1]);
            for (uint32_t k = 0; k < 4 && k < nidx; k++) {
                uint32_t ix = is32 ? ((const uint32_t*)ip)[start + k]
                                   : (uint32_t)((const uint16_t*)ip)[start + k];
                const uint8_t *p = (const uint8_t *)hle_ptr(vdata + (ix + d->base_vertex) * stride);
                float f[8]; memcpy(f, p, sizeof f);
                fprintf(stderr, "   idx%u=%u pos=(%.1f,%.1f,%.1f,%.3f) dif=%08X uv=(%.4f,%.4f) tail=(%.4f,%.4f)\n",
                        k, ix, f[0], f[1], f[2], f[3], *(const uint32_t*)(p + 16), f[5], f[6], f[7],
                        stride >= 36 ? *(const float*)(p + 32) : 0.0f);
            }
        }
    }
    #define IDXAT(k) (is32 ? ((const uint32_t*)ip)[(k)] : (uint32_t)((const uint16_t*)ip)[(k)])
    /* vertex index -> already biased by BaseVertexIndex, clamped in range */
    #define VERT(k)  read_vertex(vdata,(int)IDXAT(k)+d->base_vertex,stride,d->fvf)
    if(type==D3DPT_TRIANGLELIST) {
        for(uint32_t i=0;i+2<nidx;i+=3)
            draw_tri(d,VERT(start+i),VERT(start+i+1),VERT(start+i+2),tex);
    } else if(type==D3DPT_TRIANGLESTRIP) {
        for(uint32_t i=0;i+2<nidx;i++) {
            if(i&1) draw_tri(d,VERT(start+i),VERT(start+i+2),VERT(start+i+1),tex);
            else    draw_tri(d,VERT(start+i),VERT(start+i+1),VERT(start+i+2),tex);
        }
    } else if(type==D3DPT_TRIANGLEFAN) {
        for(uint32_t i=1;i+1<nidx;i++)
            draw_tri(d,VERT(start),VERT(start+i),VERT(start+i+1),tex);
    } else {
        T("unsupported prim type %u\n", type);
    }
    #undef VERT
    #undef IDXAT
    d->prim_count += prims;
    RET(D3D_OK,6);
}
/* Device8::CopyRects(this, pSourceSurface, pSourceRectsArray, cRects,
 * pDestinationSurface, pDestPointsArray).
 *
 * This is how every texture in the game gets its pixels: the JPEG is decoded
 * into a plain image surface, then blitted into the mip-0 surface of an
 * IDirect3DTexture8. Leaving it a stub kept the transfer targets allocated but
 * empty, so all 149 textures sampled as 0x00000000 and the whole scene
 * rasterised to black. */
/* Device8::UpdateTexture(this, pSourceTexture, pDestinationTexture).
 *
 * This is how the game uploads most of its level art, and it used to be a stub
 * that did nothing. The loader builds the pixels in a D3DPOOL_MANAGED texture
 * (which it can LockRect) and then hands them to the D3DPOOL_DEFAULT texture
 * that the renderer actually draws. Real D3D uploads managed -> default on its
 * own; here nothing did, so every such texture sampled an untouched buffer and
 * came out pure black -- the black slabs over the totem/left panel were exactly
 * these un-uploaded textures, not a blend or sampler fault.
 *
 * Row-wise copy of level 0, with the format conversions this game needs:
 * 32bpp passthrough (incl. X8 -> A8, alpha bytes simply carry over) and an
 * 8bpp luminance/alpha expand for the mask textures. */
static void dv_UpdateTexture(void) {
    uint32_t srcT = A32(1), dstT = A32(2);
    if (!srcT || !dstT) RET(D3D_OK, 3);
    uint32_t ss = state_of(MEM32(state_of(srcT) + 8));
    uint32_t ds = state_of(MEM32(state_of(dstT) + 8));
    uint32_t sw = SURF_W(ss), sh = SURF_H(ss), sp = SURF_PITCH(ss), sb = SURF_BPP(ss);
    uint32_t dw = SURF_W(ds), dh = SURF_H(ds), dp = SURF_PITCH(ds), db = SURF_BPP(ds);
    uint8_t *src = (uint8_t *)hle_ptr(SURF_PX(ss));
    uint8_t *dst = (uint8_t *)hle_ptr(SURF_PX(ds));
    if (!src || !dst || !sw || !sh || !dw || !dh) RET(D3D_OK, 3);
    uint32_t w = sw < dw ? sw : dw, h = sh < dh ? sh : dh;
    if (sb == db && sb) {
        for (uint32_t y = 0; y < h; y++)
            memcpy(dst + (size_t)y * dp, src + (size_t)y * sp, (size_t)w * sb);
    } else if (sb == 1 && db == 4) {
        /* L8/A8 mask -> A8R8G8B8: the eight-bit value is the shape, so it
         * becomes opacity and the colour is left to the vertex/material. */
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *srow = src + (size_t)y * sp;
            uint32_t *drow = (uint32_t *)(dst + (size_t)y * dp);
            for (uint32_t x = 0; x < w; x++)
                drow[x] = ((uint32_t)srow[x] << 24) | 0x00FFFFFFu;
        }
    }
    {   /* MONTEZUMA_COPYTRACE: confirm the upload happened and how big it was. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_COPYTRACE") != NULL) : on;
        if (on) fprintf(stderr, "[update] %08X -> %08X %ux%u bpp=%u->%u\n",
                        srcT, dstT, w, h, sb, db);
    }
    textrack_touch(dstT);   /* dst texture pixels were rewritten */
    RET(D3D_OK, 3);
}
static void dv_CopyRects(void) {
    uint32_t src=A32(1), rects=A32(2), n=A32(3), dst=A32(4), pts=A32(5);
    if (!src || !dst) RET(D3D_OK,6);
    uint32_t ss=state_of(src), ds=state_of(dst);
    uint32_t spx=SURF_PX(ss), dpx=SURF_PX(ds);
    uint32_t sp=SURF_PITCH(ss), dp=SURF_PITCH(ds);
    uint32_t sb=SURF_BPP(ss), db=SURF_BPP(ds);
    static int shown, ncopy;
    if (!shown) { shown = 1;
        W("CopyRects src %ux%u pitch=%u bpp=%u -> dst %ux%u pitch=%u bpp=%u rects=%u\n",
          SURF_W(ss),SURF_H(ss),sp,sb, SURF_W(ds),SURF_H(ds),dp,db, n);
    }
    /* Diagnose "texture uploaded but still black": is the source surface
     * actually carrying pixels before we copy them? */
    if (ncopy < 40) {
        ncopy++;
        unsigned long long nz = 0, tot = 0;
        const uint8_t *q = (const uint8_t *)hle_ptr(spx);
        if (q) for (uint32_t y = 0; y < SURF_H(ss); y++)
            for (uint32_t x = 0; x < SURF_W(ss) * sb; x++, tot++)
                if (q[(size_t)y*sp + x]) nz++;
        W("[copy] #%d src %ux%u bpp=%u nonzero=%llu/%llu (%.1f%%) -> dst %ux%u\n",
          ncopy, SURF_W(ss), SURF_H(ss), sb, nz, tot,
          tot ? 100.0 * nz / tot : 0.0, SURF_W(ds), SURF_H(ds));
    }
    {   /* MONTEZUMA_COPYTRACE: every distinct (dst,formats) pair. A depth
         * mismatch here means the upload is silently dropped, which is how a
         * texture ends up sampling pure black. */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_COPYTRACE") != NULL) : on;
        if (on) {
            static uint32_t key[256]; static int kn;
            uint32_t k = dst ^ (src << 1) ^ (SURF_FMT(ds) << 20) ^ (SURF_FMT(ss) << 24);
            int dup = 0;
            for (int i = 0; i < kn; i++) if (key[i] == k) dup = 1;
            if (!dup && kn < 256) {
                key[kn++] = k;
                fprintf(stderr, "[copy] dst=%08X %ux%u fmt=%u | src=%08X %ux%u fmt=%u | rects=%u\n",
                        dst, SURF_W(ds), SURF_H(ds), SURF_FMT(ds),
                        src, SURF_W(ss), SURF_H(ss), SURF_FMT(ss), n);
            }
        }
    }
    if (!spx || !dpx || sb != db || !sb) { T("CopyRects: unsupported\n"); RET(D3D_OK,6); }
    if (!n) n = 1;
    uint8_t *s = (uint8_t *)hle_ptr(spx), *d = (uint8_t *)hle_ptr(dpx);
    for (uint32_t i = 0; i < n; i++) {
        int32_t rx0=0, ry0=0, rx1=(int32_t)SURF_W(ss), ry1=(int32_t)SURF_H(ss);
        int32_t px=0, py=0;
        if (rects) {
            rx0=(int32_t)MEM32(rects+16*i);   ry0=(int32_t)MEM32(rects+16*i+4);
            rx1=(int32_t)MEM32(rects+16*i+8); ry1=(int32_t)MEM32(rects+16*i+12);
        }
        if (pts) { px=(int32_t)MEM32(pts+8*i); py=(int32_t)MEM32(pts+8*i+4); }
        if (rx0<0) rx0=0; if (ry0<0) ry0=0;
        if (rx1>(int32_t)SURF_W(ss)) rx1=SURF_W(ss);
        if (ry1>(int32_t)SURF_H(ss)) ry1=SURF_H(ss);
        if (rx1<=rx0 || ry1<=ry0) continue;
        int32_t cw = rx1-rx0, ch = ry1-ry0;
        if (px+cw > (int32_t)SURF_W(ds)) cw = (int32_t)SURF_W(ds)-px;
        if (py+ch > (int32_t)SURF_H(ds)) ch = (int32_t)SURF_H(ds)-py;
        if (cw<=0 || ch<=0) continue;
        size_t row = (size_t)cw * sb;
        for (int32_t y = 0; y < ch; y++)
            memcpy(d + (size_t)(py+y)*dp + (size_t)px*sb,
                   s + (size_t)(ry0+y)*sp + (size_t)rx0*sb, row);
    }
    RET(D3D_OK,6);
}
static void dv_SetVertexShader(void) { d3d_dev_t*d=devstate(A32(0)); d->fvf=A32(1); T("SetVertexShader fvf=%08X\n",d->fvf); RET(D3D_OK,2); }
static void dv_GetVertexShader(void) { d3d_dev_t*d=devstate(A32(0)); if(A32(1)) MEM32(A32(1))=d->fvf; RET(D3D_OK,2); }
/* Device8::ProcessVertices - the game does its own T&L, so this is never used
 * for real; it must still exist so the vtable slot is not the shared stub. */
static void dv_ProcessVertices(void) { T("ProcessVertices\n"); RET(D3D_OK,6); }
static void dv_SetStreamSource(void) {
    /* (this, StreamNumber, pStreamData, Stride) */
    d3d_dev_t*d=devstate(A32(0)); if(A32(1)==0){ d->stream_vb=A32(2); d->stream_stride=A32(3); }
    T("SetStreamSource stream=%u vb=%08X stride=%u\n",A32(1),A32(2),A32(3)); RET(D3D_OK,4);
}
static void dv_SetIndices(void) {
    /* (this, pIndexData, BaseVertexIndex) */
    d3d_dev_t *d=devstate(A32(0));
    d->ib = A32(1); d->base_vertex = (int32_t)A32(2);
    T("SetIndices ib=%08X base=%d\n", d->ib, (int)d->base_vertex);
    RET(D3D_OK,3);
}
static void dv_Present(void) {
    /* (this, pSrcRect, pDstRect, hDestWindowOverride, pDirtyRegion) = 5 args */
    publish_frame(); T("Present\n"); RET(D3D_OK,5);
}

/* =================== textures / surfaces / VB =================== */
/* D3DSURFACE_DESC (d3d8types.h) is 32 bytes, and *not* {width,height,format}:
 *   +0  D3DFORMAT            Format
 *   +4  D3DRESOURCETYPE      Type              (1 = D3DRTYPE_SURFACE)
 *   +8  DWORD                Usage
 *   +12 D3DPOOL              Pool
 *   +16 UINT                 Size
 *   +20 D3DMULTISAMPLE_TYPE  MultiSampleType
 *   +24 UINT                 Width
 *   +28 UINT                 Height
 * Writing width/height/format at +0/+4/+8 and clearing only 20 bytes left
 * Width/Height reading whatever was already on the caller's stack, so the
 * game asked for a 508x0 image surface for its 1024x1024 Loading.jpg and
 * reported "Unable to load Loading.jpg Texture". */
#define D3DRTYPE_SURFACE8 1u
static void write_surface_desc(uint32_t p, uint32_t ss, uint32_t type) {
    if (!p) return;
    memset(hle_ptr(p), 0, 32);
    MEM32(p+0)  = SURF_FMT(ss);
    MEM32(p+4)  = type;
    MEM32(p+16) = 0;                    /* Size (D3DX8 render-target only) */
    MEM32(p+20) = 0;                    /* D3DMULTISAMPLE_NONE */
    MEM32(p+24) = SURF_W(ss);
    MEM32(p+28) = SURF_H(ss);
}
static void d3res_Release(void) {
    uint32_t s=A32(0), n=MEM32(s+4)?MEM32(s+4)-1:0; MEM32(s+4)=n;
    textrack_release(s, n);
    RET(n,1);
}
/* Surface8::UnlockRect(this) and VertexBuffer8::Unlock(this): COM methods are
 * stdcall here, so `this` is the only stack dword -> argc 1, pop 8.
 *
 * This used to be RET(D3D_OK, A32(0)?2:1) - `this` is always non-NULL, so it
 * always popped 12 and every Unlock lifted the caller's esp by 4. The first
 * victim was sub_004DCC30 (the device-state setup called from the mesh
 * renderer): two VB Unlocks inside it (via sub_0054E1A0 and sub_0054DF70)
 * left esp 8 bytes high, and 0x4DD43E's `mov ecx,[esp+0x4C]` then read the
 * caller's argument slot (the char* 0x005D660E) instead of arg1, handing a
 * string to sub_0040F470 as an object pointer -> SIGSEGV. */
static void d3res_UnlockRect(void) { RET(D3D_OK, 1); }
/* IDirect3DTexture8::UnlockRect(Level) takes one argument more than the other
 * two, so it needs its own handler: sharing d3res_UnlockRect popped 4 bytes too
 * few per call, and the caller's esp crept up. sub_0054F380 (the texture
 * uploader) does three of these per image, so by the time it returned to
 * sub_0054EC90's `mov ecx,[esp+0x1C]` the slot held 0x15 (a D3DFORMAT) instead
 * of a string pointer, and 0x0054F11E's `mov al,[ecx-1]` read guest 0x14. */
static void tx_UnlockRect(void) {
    textrack_touch(A32(0));   /* this = texture object VA; pixels written */
    RET(D3D_OK, 2);
}
static void d3res_AddDirtyRect(void) { RET(D3D_OK,2); }
static void tx_GetLevelDesc(void) {
    uint32_t p=A32(2);
    uint32_t st=state_of(A32(0)), surf=MEM32(st+8), ss=state_of(surf);
    if(p){ write_surface_desc(p, ss, D3DRTYPE_SURFACE8); }
    RET(D3D_OK,3);
}
static void tx_GetSurfaceLevel(void) {
    uint32_t lvl=A32(1), pp=A32(2); uint32_t st=state_of(A32(0));
    uint32_t surf=MEM32(st+8);
    if(pp) MEM32(pp)=surf;
    RET(D3D_OK,3);
}
static void tx_LockRect(void) {
    /* (this, Level, pLockedRect, Pitch, Flags) */
    uint32_t lr=A32(2); uint32_t st=state_of(A32(0)), surf=MEM32(st+8), ss=state_of(surf);
    /* D3DLOCKED_RECT is { INT Pitch; void *pBits; } - Pitch FIRST. Written the
     * other way round, the game read the pitch (4096) as its pixel pointer and
     * its row loop wrote to 0x1000, 0x2000, ... */
    if(lr){ MEM32(lr)=SURF_PITCH(ss); MEM32(lr+4)=SURF_PX(ss); }
    T("Texture::LockRect -> px=%08X pitch=%u\n",SURF_PX(ss),SURF_PITCH(ss));
    RET(D3D_OK,5);
}
static void surf_QI(void) {
    uint32_t d1=MEM32(A32(1)),out=A32(2),self=A32(0),ans=0;
    if(d1==IID_SURFACE8_D1||d1==IID_TEXTURE8_D1||d1==0) ans=self;
    if(out) MEM32(out)=ans; if(ans) MEM32(self+4)++;
    RET(ans?S_OK:E_NOINTERFACE,3);
}
static void surf_GetContainer(void) { uint32_t pp=A32(2); if(pp) MEM32(pp)=0; RET(D3D_OK,3); }
static void surf_GetDesc(void) {
    uint32_t p=A32(1), st=state_of(A32(0));
    write_surface_desc(p, st, D3DRTYPE_SURFACE8);
    RET(D3D_OK,2);
}
static void surf_LockRect(void) {
    uint32_t lr=A32(1), st=state_of(A32(0));
    if(lr){ MEM32(lr)=SURF_PITCH(st); MEM32(lr+4)=SURF_PX(st); }   /* see tx_LockRect */
    {   /* MONTEZUMA_LOCKTRACE: surfaces that are never locked are never
         * filled -- which is the difference between "sampler bug" and "the
         * game never uploaded the pixels". */
        static int on = -1; on = (on < 0) ? (getenv("MONTEZUMA_LOCKTRACE") != NULL) : on;
        if (on) {
            static uint32_t seen[512]; static int n;
            int dup = 0;
            for (int i = 0; i < n; i++) if (seen[i] == A32(0)) dup = 1;
            if (!dup && n < 512) {
                seen[n++] = A32(0);
                fprintf(stderr, "[lock] surf=%08X %ux%u pitch=%u px=%08X\n",
                        A32(0), SURF_W(st), SURF_H(st), SURF_PITCH(st), SURF_PX(st));
            }
        }
    }
    T("Surface::LockRect -> px=%08X pitch=%u\n",SURF_PX(st),SURF_PITCH(st));
    RET(D3D_OK,4);
}
static void vb_Lock(void) {
    /* (this, OffsetToLock, SizeToLock, ppbData, Flags)
     *
     * OffsetToLock is not decoration: the game fills its dynamic buffers in
     * pieces, one Lock per chunk. Ignoring it handed every chunk offset 0, so
     * each upload overwrote the first N bytes and the index buffer was zero
     * everywhere past the first 12 entries -- 11k indexed draws resolved every
     * triangle to vertex 0 and the screen stayed empty. */
    uint32_t off=A32(1), out=A32(3), st=state_of(A32(0));
    if(out) MEM32(out)=MEM32(st+8)+off;
    T("VB::Lock this=%08X off=%u -> %08X\n",A32(0),off,MEM32(st+8)+off); RET(D3D_OK,5);
}
/* VertexBuffer8/IndexBuffer8::GetType -> D3DRTYPE_VERTEXBUFFER(2) /
 * D3DRTYPE_INDEXBUFFER(4). */
static void dv_res_GetType(void) {
    uint32_t st=state_of(A32(0));
    RET(MEM32(st)==K_IB8 ? 4u : 2u, 1);
}
/* D3DVERTEXBUFFER_DESC is 24 bytes (Format,Type,Usage,Pool,Size,FVF);
 * D3DINDEXBUFFER_DESC is 20 (Format,Type,Usage,Pool,Size) - no FVF. */
static void vb_GetDesc(void) {
    uint32_t p=A32(1), st=state_of(A32(0));
    if(p){
        if (MEM32(st)==K_IB8) {
            memset(hle_ptr(p),0,20);
            MEM32(p+0)=MEM32(st+16);   /* Format  */
            MEM32(p+4)=4;              /* D3DRTYPE_INDEXBUFFER */
            MEM32(p+16)=MEM32(st+12);  /* Size    */
        } else {
            memset(hle_ptr(p),0,24);
            MEM32(p+0)=0;              /* Format (unused for a VB) */
            MEM32(p+4)=2;              /* D3DRTYPE_VERTEXBUFFER */
            MEM32(p+16)=MEM32(st+12);  /* Size */
            MEM32(p+20)=MEM32(st+16);  /* FVF  */
        }
    }
    RET(D3D_OK,2);
}

/* ---- generated stubs + vtables (exact D3D8 order) ---- */
#include "montezuma_d3d8_gen.h"

/* ---- Direct3DCreate8 (WINAPI/stdcall, called through GetProcAddress) ---- */
static void Direct3DCreate8(void) {
    uint32_t ver = A32(0);   /* SDKVersion; A32(0) is the first real arg */
    T("Direct3DCreate8(0x%X)\n", ver);
    /* Direct3DCreate8 is WINAPI (stdcall): the callee pops its 1 argument.
     * The game's call site (0x4b16dd: push 0xdc; call eax; mov [..],eax) has
     * no add esp,4 afterwards -- confirming callee-cleans. RET pops ret+1 arg. */
    RET(hle_d3d8_obj, 1);
}

/* ---- init ---- */
static const win32hle_shim d3d8_exports[] = {
    { "Direct3DCreate8", Direct3DCreate8 },
    { 0, 0 }
};

/* Back buffer access for backends without their own surface (see the
 * mz_render_fb_fn contract).  The GPU backend composites into these pixels;
 * the shim's existing hle_gdi_window_surface() call presents them. */
static int shim_fb(uint8_t **px, uint32_t *w, uint32_t *h, uint32_t *pitch) {
    if (!g_fb_va) return -1;
    *px = (uint8_t *)hle_ptr(g_fb_va);
    *w = (uint32_t)g_fb_w;
    *h = (uint32_t)g_fb_h;
    *pitch = (uint32_t)g_fb_pitch;
    return 0;
}

void hle_d3d8_init(void) {
    win32hle_register(d3d8_exports);
    mz_render_set_fb(shim_fb);
    mz_trace_init();
    mz_vk_backend_init();
    /* Register d3d8.dll as a pseudo-module so LoadLibraryA("D3D8.DLL") returns
     * a handle and GetProcAddress("Direct3DCreate8") resolves via the registry.
     * module.c's g_system[] lacks d3d8; add it there (patched in vendor). */
    g_vt_D3D8      = hle_com_vtable(vt_D3D8);
    g_vt_Device8   = hle_com_vtable(vt_Device8);
    g_vt_Texture8  = hle_com_vtable(vt_Texture8);
    g_vt_Surface8  = hle_com_vtable(vt_Surface8);
    g_vt_VB8       = hle_com_vtable(vt_VertexBuffer8);
    g_vt_SwapChain8= hle_com_vtable(vt_SwapChain8);
    hle_d3d8_obj = new_obj8(g_vt_D3D8, K_D3D8, 32);
    /* keep a healthy refcount; d3_Release decrements but never frees a
     * singleton created here (we never call hle_com_free on it). */
    W("D3D8 shim ready: object 0x%08X, trace=%d\n", hle_d3d8_obj, trace());
}
