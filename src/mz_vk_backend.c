/*
 * mz_vk_backend.c - D3D8 shim adapter for the Vulkan 1.0 backend.
 *
 * See mz_vk_backend.h.  This file is always compiled (both modes use only the
 * existing host-side shader modules); the actual Vulkan calls are behind
 * MZ_WITH_VK, which CMake defines only for -DMONTEZUMA_VK=ON.
 *
 * Game-independent: every input arrives as mz_draw_cmd_t, and guest pixels are
 * reached only through mz_tex_handle / mz_render_fb, never as raw pointers
 * passed down from the lifted code.
 */
#include "mz_vk_backend.h"

#include "d3d8_render.h"
#include "d3d8_rs_map.h"
#include "mz_shadergen.h"
#include "mz_sm2dec.h"
#include "mz_sm2glsl.h"
#include "mz_tex_fmt.h"
#include "mz_tex_handle.h"
#include "mz_vk.h"          /* ABI sizes + draw description; no Vulkan headers */
#include "mz_perf.h"
#include "win32hle.h"

#ifdef MZ_WITH_VK
#include <SDL2/SDL.h>
#include <SDL_vulkan.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define MZ_MKDIR _mkdir
#else
#include <sys/stat.h>
#include <unistd.h>
#define MZ_MKDIR(d) mkdir((d), 0755)
#endif

#define MODE_OFF   0
#define MODE_PROBE 1
#define MODE_GPU   2

typedef struct {
    uint64_t key;
    const uint8_t *vs;
    uint32_t vs_len;
    const uint8_t *ps;
    uint32_t ps_len;
    uint64_t vs_key, ps_key;   /* mz_sg_code_key() of vs / ps, computed once */
} vk_cache_ent_t;

typedef struct {
    int mode;
    int stats_on;
    uint32_t dbg_frame;

    /* probe mode */
    char dir[512];
    uint64_t seen[8192];
    uint32_t nseen;

    /* gpu mode */
    uint8_t *blob;                 /* owns the cache bytes */
    vk_cache_ent_t *cache;
    uint32_t ncache;
    uint32_t *hash;                /* open-addressing index into cache */
    uint32_t hash_mask;
    uint8_t *rgba;
    size_t rgba_cap;
    uint8_t *texbuf;
    size_t texbuf_cap;
    /* Small content-validated cache of converted textures.  The game cycles
     * through many textures every frame; keeping only the last one converted
     * (and re-allocated its upload key) on every switch, which showed up as
     * ~80 us per triangle.  Each entry keeps the guest source bytes for a
     * memcmp validity check and the RGBA8 copy handed to the GPU. */
    struct vk_tex_cache_ent {
        uint32_t pixel_va, w, h, pitch, fmt;
        uint8_t *src;
        size_t src_len;
        uint8_t *rgba;
        size_t rgba_len;
        uint64_t key;
        uint64_t used;
        uint64_t used_frame;
    } tex_cache[32];
    uint32_t tex_cache_count;
    uint64_t tex_tick, tex_frame, texkey_next;
    /* Last generated shader programs: consecutive triangles nearly always
     * share the entire render state, so the SM2 generator can be skipped. */
    int sg_valid;
    mz_draw_state_t sg_st;
    float sg_mvp[16];
    uint32_t sg_w, sg_h;
    int32_t sg_vp_x, sg_vp_y;
    uint64_t sg_key;
    mz_sg_layout_t sg_L;
    mz_sg_programs_t sg_P;
    int frame_active;
    uint32_t frame_w, frame_h;
    uint64_t gpu_draws, cpu_fallback, cache_miss, probe_draws, gen_failures;
    /* r23 optimisation counters, printed with MONTEZUMA_VK_STATS=1 */
    uint64_t tex_hit, tex_conv, sg_hit, sg_gen;
    /* per-section CPU time (stats_on only): shaders, texture, prepare, record */
    uint64_t t_sh, t_tex, t_pack, t_draw, t_draws;
    /* swapchain presentation (optional) */
    int present_tried, present_ok;
    uint32_t pres_w, pres_h;
    uint64_t presents;
} vk_be_t;

static vk_be_t g;

#ifdef MZ_WITH_VK
/* Opt-in per-draw log (MZ_VK_DRAWLOG=1): state, texture size/key and program
 * key of every triangle handed to the Vulkan backend.  Diagnostics only; the
 * flag is latched once so the hot path pays one branch. */
static int drawlog_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("MZ_VK_DRAWLOG") != NULL;
    return on;
}
static int fblog_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("MZ_VK_FBLOG") != NULL;
    return on;
}
#endif

#ifdef MZ_WITH_VK
/* Built-in SPIR-V cache (src/mz_vk_embed.c, generated from vk_shaders.bin by
 * tools/embed_vk_cache.py).  Used when no external cache is readable so the
 * `vk` backend does not depend on glslang at run time. */
extern const uint8_t mz_vk_embed_blob[];
extern const unsigned mz_vk_embed_blob_len;

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
static void put_f32(uint8_t *p, float v) { memcpy(p, &v, 4); }
#endif

int mz_vk_backend_active(void) { return g.mode != MODE_OFF; }

/* ------------------------------------------------------------------ */
/* State snapshot -> generated SM2 programs                             */
/* ------------------------------------------------------------------ */

static int build_shaders(const mz_draw_cmd_t *cmd, uint32_t w, uint32_t h,
                         mz_sg_layout_t *L, mz_sg_programs_t *P,
                         uint64_t *key, const char **why) {
    uint32_t rs[MZ_RS_MAX], tss[MZ_TSS_STAGES][MZ_TSS_MAX];
    uint32_t samp[MZ_SAMP_STAGES][MZ_SAMP_MAX];
    uint8_t set[MZ_RS_MAX];
    mz_sg_state_t sg;

    /* State cache (r23): a frame typically emits hundreds of triangles with
     * an identical render-state snapshot and matrix.  Generating the SM2 pair
     * for every one of them was pure overhead -- the SPIR-V lookup below is
     * keyed by exactly these inputs plus the FVF/layout.  mz_draw_state_t has
     * no uninitialised padding here: draw_tri() memsets the whole command and
     * then assigns every field, so a memcmp is a valid equality test. */
    if (g.sg_valid &&
        g.sg_w == w && g.sg_h == h &&
        g.sg_vp_x == cmd->vp_x && g.sg_vp_y == cmd->vp_y &&
        memcmp(&g.sg_st, &cmd->st, sizeof cmd->st) == 0 &&
        memcmp(g.sg_mvp, cmd->mvp, sizeof cmd->mvp) == 0) {
        memcpy(L, &g.sg_L, sizeof *L);
        memcpy(P, &g.sg_P, sizeof *P);
        *key = g.sg_key;
        if (g.stats_on) ++g.sg_hit;
        return 0;
    }

    memset(rs, 0, sizeof rs);
    memset(set, 0, sizeof set);
    memset(tss, 0, sizeof tss);
    memset(samp, 0, sizeof samp);
    mz_rs_emit(&cmd->st, rs, set, tss, samp);

    memset(&sg, 0, sizeof sg);
    memcpy(sg.rs, rs, sizeof sg.rs);
    memcpy(sg.tss, tss, sizeof sg.tss);
    sg.sampler_tex[0] = cmd->st.texture ? 1u : 0u;
    /* Stage 1 samples the second bound texture (the hover highlight's radial
     * glow). Leaving this zero made the generator stop at stage 1, so the
     * mask went to the GPU unattenuated. */
    sg.sampler_tex[1] = cmd->st.texture1 ? 1u : 0u;
    sg.viewport[0] = (uint32_t)cmd->vp_x;
    sg.viewport[1] = (uint32_t)cmd->vp_y;
    sg.viewport[2] = w;
    sg.viewport[3] = h;
    sg.viewport_set = 1;
    /* The shim hands us world*view*projection already combined (row-major).
     * fixed_programs() multiplies world*view*projection for the non-RHW path;
     * keeping world and view at identity lets it use our matrix verbatim. */
    if (!(cmd->st.fvf & 0x4u)) {
        sg.transform[24][0] = sg.transform[24][5] =
        sg.transform[24][10] = sg.transform[24][15] = 1.0f;
        sg.transform[2][0] = sg.transform[2][5] =
        sg.transform[2][10] = sg.transform[2][15] = 1.0f;
        memcpy(sg.transform[3], cmd->mvp, sizeof cmd->mvp);
    }

    *why = NULL;
    if (!mz_sg_fvf_layout(cmd->st.fvf, L, why)) return -1;
    if (!mz_sg_fixed_programs(L, &sg, w, h, P, why)) return -1;
    *key = mz_sg_program_key(P->vs, P->vs_len, P->ps, P->ps_len);

    if (g.stats_on) ++g.sg_gen;
    g.sg_valid = 1;
    memcpy(&g.sg_st, &cmd->st, sizeof cmd->st);
    memcpy(g.sg_mvp, cmd->mvp, sizeof cmd->mvp);
    g.sg_w = w; g.sg_h = h;
    g.sg_vp_x = cmd->vp_x; g.sg_vp_y = cmd->vp_y;
    g.sg_key = *key;
    memcpy(&g.sg_L, L, sizeof *L);
    memcpy(&g.sg_P, P, sizeof *P);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Probe mode: dump GLSL + SM2 manifest, keep the picture on the CPU     */
/* ------------------------------------------------------------------ */

static int seen_before(uint64_t key, int add) {
    uint32_t i;
    for (i = 0; i < g.nseen; ++i) if (g.seen[i] == key) return 1;
    if (add && g.nseen < sizeof g.seen / sizeof g.seen[0]) g.seen[g.nseen++] = key;
    return 0;
}

static void dump_one(uint64_t key, const mz_sg_programs_t *P,
                     const mz_draw_cmd_t *cmd) {
    mz_sm2_program_t vp, pp;
    mz_sb_t vs, ps;
    char path[768], line[2300];
    FILE *f;
    const char *why = NULL;
    uint32_t i;
    size_t n = 0;
    static const char hexd[] = "0123456789abcdef";

    if (!mz_sm2_decode(P->vs, P->vs_len, &vp)) {
        fprintf(stderr, "[vk] probe: VS decode failed (key=%016llx)\n", (unsigned long long)key);
        return;
    }
    if (!mz_sm2_decode(P->ps, P->ps_len, &pp)) {
        fprintf(stderr, "[vk] probe: PS decode failed (key=%016llx)\n", (unsigned long long)key);
        return;
    }
    mz_sb_init(&vs);
    mz_sb_init(&ps);
    if (!mz_sm2_vertex_glsl(&vp, &vs, &why) ||
        !mz_sm2_pixel_glsl(&pp, NULL, &ps, &why)) {
        fprintf(stderr, "[vk] probe: GLSL failed (key=%016llx): %s\n",
                (unsigned long long)key, why ? why : "?");
        mz_sb_free(&vs); mz_sb_free(&ps);
        return;
    }

    snprintf(path, sizeof path, "%s/%016llx.vert", g.dir, (unsigned long long)key);
    f = fopen(path, "wb");
    if (f) { fwrite(vs.data, 1, vs.len, f); fclose(f); }
    else { static int warn; if (warn++ < 2) fprintf(stderr, "[vk] probe: cannot write %s\n", path); }
    snprintf(path, sizeof path, "%s/%016llx.frag", g.dir, (unsigned long long)key);
    f = fopen(path, "wb");
    if (f) { fwrite(ps.data, 1, ps.len, f); fclose(f); }
    else { static int warn; if (warn++ < 2) fprintf(stderr, "[vk] probe: cannot write %s\n", path); }

    /* key VS_SM2_HEX PS_SM2_HEX fvf=... */
    n += (size_t)snprintf(line + n, sizeof line - n, "%016llx ", (unsigned long long)key);
    for (i = 0; i < P->vs_len && n + 2 < sizeof line; ++i) {
        line[n++] = hexd[P->vs[i] >> 4];
        line[n++] = hexd[P->vs[i] & 15];
    }
    n += (size_t)snprintf(line + n, sizeof line - n, " ");
    for (i = 0; i < P->ps_len && n + 2 < sizeof line; ++i) {
        line[n++] = hexd[P->ps[i] >> 4];
        line[n++] = hexd[P->ps[i] & 15];
    }
    snprintf(line + n, sizeof line - n, " fvf=%08x\n", cmd->st.fvf);
    snprintf(path, sizeof path, "%s/manifest.txt", g.dir);
    f = fopen(path, "a");
    if (f) { fwrite(line, 1, strlen(line), f); fclose(f); }
    else { static int warn; if (warn++ < 2) fprintf(stderr, "[vk] probe: cannot write %s\n", path); }

    mz_sb_free(&vs);
    mz_sb_free(&ps);
}

/* ------------------------------------------------------------------ */
/* SPIR-V cache                                                        */
/* ------------------------------------------------------------------ */

#ifdef MZ_WITH_VK
/* SplitMix64 finaliser: cheap, good enough for an open-addressing index. */
static uint64_t mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

static void cache_index_build(void) {
    uint32_t cap = 1, i;
    if (g.hash) { free(g.hash); g.hash = NULL; }
    g.hash_mask = 0;
    if (!g.ncache) return;
    while (cap < g.ncache * 2u) cap <<= 1;
    g.hash = (uint32_t *)calloc(cap, sizeof *g.hash);
    if (!g.hash) return;    /* allocation failure: linear fallback below */
    g.hash_mask = cap - 1;
    for (i = 0; i < g.ncache; ++i) {
        uint32_t j = (uint32_t)mix64(g.cache[i].key) & g.hash_mask;
        while (g.hash[j]) j = (j + 1) & g.hash_mask;
        g.hash[j] = i + 1;  /* 0 means empty */
    }
}

/* Called once per triangle.  The linear scan over every cached shader pair
 * was O(cache size) on the hottest path; an open-addressed index makes it
 * O(1).  Keys are unique (one entry per generated program). */
static const vk_cache_ent_t *cache_find(uint64_t key) {
    uint32_t j;
    if (g.hash) {
        j = (uint32_t)mix64(key) & g.hash_mask;
        while (g.hash[j]) {
            uint32_t i = g.hash[j] - 1;
            if (g.cache[i].key == key) return &g.cache[i];
            j = (j + 1) & g.hash_mask;
        }
        return NULL;
    }
    for (j = 0; j < g.ncache; ++j)
        if (g.cache[j].key == key) return &g.cache[j];
    return NULL;
}

/* Parse an MZVKSHD1 blob into g.cache.  The entry pointers alias `b`, so the
 * blob must stay alive for the lifetime of the context; `owned` says whether
 * cache_load owns those bytes (external file) or they are static (embedded). */
static void cache_parse(const uint8_t *b, size_t n, int owned) {
    uint32_t i, count;
    const uint8_t *p;

    if (n < 12 || n > 128 * 1024 * 1024) return;
    if (memcmp(b, "MZVKSHD1", 8) != 0) return;
    count = rd32(b + 8);
    if (count > 65536) return;

    /* cache_parse may be retried (external file -> embedded table). */
    if (g.hash) { free(g.hash); g.hash = NULL; }
    g.hash_mask = 0;
    if (g.cache) { free(g.cache); g.cache = NULL; }
    if (g.blob) { free(g.blob); g.blob = NULL; }
    g.ncache = 0;
    g.cache = (vk_cache_ent_t *)calloc(count ? count : 1, sizeof *g.cache);
    if (!g.cache) return;
    p = b + 12;
    for (i = 0; i < count; ++i) {
        uint32_t vl, pl;
        if ((size_t)(p - b) + 16 > n) break;
        vl = rd32(p + 8);
        pl = rd32(p + 12);
        p += 16;
        if (vl < 4 || pl < 4 || (size_t)(p - b) + vl + pl > n) break;
        g.cache[g.ncache].key = rd64(p - 16);
        g.cache[g.ncache].vs = p;
        g.cache[g.ncache].vs_len = vl;
        g.cache[g.ncache].ps = p + vl;
        g.cache[g.ncache].ps_len = pl;
        g.cache[g.ncache].vs_key = mz_sg_code_key(p, vl);
        g.cache[g.ncache].ps_key = mz_sg_code_key(p + vl, pl);
        ++g.ncache;
        p += vl + pl;
    }
    g.blob = owned ? (uint8_t *)b : NULL;
    cache_index_build();
}

/* 1 when an external cache at `path` was loaded.  Returns 0 on any failure so
 * the caller can fall back to the embedded copy. */
static int cache_try_file(const char *path) {
    FILE *f = fopen(path, "rb");
    long n;
    uint8_t *b;

    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 12 || n > 128 * 1024 * 1024) { fclose(f); return 0; }
    b = (uint8_t *)malloc((size_t)n);
    if (!b) { fclose(f); return 0; }
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return 0; }
    fclose(f);
    cache_parse(b, (size_t)n, 1);
    if (!g.ncache) {
        if (g.hash) { free(g.hash); g.hash = NULL; }
        g.hash_mask = 0;
        free(b);
        if (g.cache) { free(g.cache); g.cache = NULL; }
        g.blob = NULL;
        return 0;
    }
    return 1;
}

static void cache_load(void) {
    const char *path = getenv("MONTEZUMA_VK_CACHE");

    if (!path || !*path) path = "vk_shaders.bin";
    if (cache_try_file(path)) {
        fprintf(stderr, "[vk] cache: %u shader pairs from %s\n", g.ncache, path);
        return;
    }
    cache_parse(mz_vk_embed_blob, (size_t)mz_vk_embed_blob_len, 0);
    if (g.ncache) {
        fprintf(stderr, "[vk] cache: %u shader pairs from built-in table\n",
                g.ncache);
        return;
    }
    fprintf(stderr, "[vk] no SPIR-V cache at %s and built-in table unusable; "
                    "all draws use the CPU raster\n", path);
}

/* ------------------------------------------------------------------ */
/* Texture and vertex conversion                                       */
/* ------------------------------------------------------------------ */

/* Content key for the upload dedup: two textures with identical RGBA8 bytes
 * share a key (so the GPU uploads them once); any change gets a fresh key.
 * Only called on conversion, so the linear scan over the small cache is fine. */
static uint64_t tex_key_for(const uint8_t *tex, uint32_t w, uint32_t h,
                            const struct vk_tex_cache_ent *self) {
    size_t n = (size_t)w * h * 4;
    uint32_t i;
    for (i = 0; i < g.tex_cache_count; ++i) {
        const struct vk_tex_cache_ent *t = &g.tex_cache[i];
        if (t == self || !t->rgba || t->w != w || t->h != h || t->rgba_len != n) continue;
        if (memcmp(t->rgba, tex, n) == 0) return t->key;
    }
    if (++g.texkey_next == 0) ++g.texkey_next;   /* 0 means "always upload" */
    return g.texkey_next;
}

/* Resolve the bound surface to top-down RGBA8 *and* its upload key.
 *
 * A small LRU cache (g.tex_cache) keeps the converted image and a copy of the
 * guest source bytes per surface.  A hit is one memcmp() of the source bytes;
 * only an actual pixel change re-converts, and only a new content gets a new
 * key, so unchanged textures upload to the GPU once and stay cached there. */
static const uint8_t *texture_rgba_id(uint32_t tex_id,
                                      uint32_t *w, uint32_t *h,
                                      uint64_t *out_key) {
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    const mz_tex_entry_t *e = tex_id ? mz_tex_find(tex_id) : NULL;
    struct vk_tex_cache_ent *te = NULL;
    uint32_t fmt, i;
    size_t need, srcn;
    const uint8_t *src;

    *out_key = 0;
    if (!e || !e->w || !e->h || !e->pixel_va) goto white_fallback;
    fmt = e->fmt;
    /* D3DFMT_UNKNOWN with a 32-bit surface: the shim's CPU path treats it as
     * A8R8G8B8 (raw DWORD passthrough).  Keep that fallback. */
    if (fmt == MZ_FMT_UNKNOWN && e->bpp == 4) fmt = MZ_FMT_A8R8G8B8;
    if (mz_tex_fmt_bpp(fmt) == 0) goto white_fallback;
    src = (const uint8_t *)hle_ptr(e->pixel_va);
    if (!src) goto white_fallback;
    srcn = (size_t)e->pitch * e->h;
    if (!e->pitch || !srcn || srcn > (size_t)64u * 1024u * 1024u) goto white_fallback;

    for (i = 0; i < g.tex_cache_count; ++i) {
        struct vk_tex_cache_ent *t = &g.tex_cache[i];
        if (!t->rgba || t->pixel_va != e->pixel_va || t->fmt != fmt ||
            t->w != e->w || t->h != e->h || t->pitch != e->pitch ||
            t->src_len != srcn)
            continue;
        te = t;
        /* Validate against guest memory once per frame per surface: the
         * source can be large, and re-memcmp()ing it for every triangle was
         * the single biggest CPU cost of the GPU path.  A surface modified
         * after its first draw this frame is picked up on the next frame. */
        if (t->used_frame == g.tex_frame || memcmp(t->src, src, srcn) == 0) {
            *w = t->w;
            *h = t->h;
            *out_key = t->key;
            t->used = ++g.tex_tick;
            t->used_frame = g.tex_frame;
            if (g.stats_on) ++g.tex_hit;
            return t->rgba;
        }
        break;                 /* same surface, changed pixels: reuse slot */
    }
    if (!te) {
        int slot = -1;
        for (i = 0; i < g.tex_cache_count; ++i)
            if (!g.tex_cache[i].rgba) { slot = (int)i; break; }
        if (slot < 0 && g.tex_cache_count < (uint32_t)(sizeof g.tex_cache / sizeof g.tex_cache[0]))
            slot = (int)g.tex_cache_count++;
        if (slot < 0) {
            uint64_t oldest = 0;
            int victim = -1;
            for (i = 0; i < g.tex_cache_count; ++i) {
                struct vk_tex_cache_ent *t = &g.tex_cache[i];
                if (t->used_frame == g.tex_frame) continue;
                if (victim < 0 || t->used < oldest) { victim = (int)i; oldest = t->used; }
            }
            if (victim < 0) victim = 0;   /* all used this frame: evict oldest */
            slot = victim;
        }
        te = &g.tex_cache[slot];
        need = (size_t)e->w * e->h * 4;
        if (need > te->rgba_len) {
            uint8_t *n = (uint8_t *)realloc(te->rgba, need);
            if (!n) { te->rgba = NULL; te->rgba_len = 0; goto white_fallback; }
            te->rgba = n;
            te->rgba_len = need;
        }
        if (srcn > te->src_len) {
            uint8_t *n = (uint8_t *)realloc(te->src, srcn);
            if (!n) { free(te->rgba); te->rgba = NULL; te->rgba_len = 0; te->src_len = 0; goto white_fallback; }
            te->src = n;
            te->src_len = srcn;
        }
        te->pixel_va = e->pixel_va;
        te->fmt = fmt;
        te->w = e->w;
        te->h = e->h;
        te->pitch = e->pitch;
        te->used = ++g.tex_tick;
    }
    {
        size_t rgba_len = (size_t)e->w * e->h * 4;
        if (rgba_len > te->rgba_len) {
            uint8_t *n = (uint8_t *)realloc(te->rgba, rgba_len);
            if (!n) goto white_fallback;
            te->rgba = n;
            te->rgba_len = rgba_len;
        }
        if (!mz_tex_fmt_surface(fmt, src, e->pitch, te->rgba, e->w, e->h))
            goto white_fallback;
        memcpy(te->src, src, srcn);
        te->src_len = srcn;
        te->used_frame = g.tex_frame;
        te->key = tex_key_for(te->rgba, e->w, e->h, te);
        {   /* MZ_VK_TEXTURE_DUMP=<dir>: one PPM per converted texture, named by
             * guest object id, so a GPU-side colour/art mismatch can be traced
             * to the exact surface.  Diagnostics only. */
            static int dump_on = -1; static uint32_t dumped[512]; static int nd;
            if (dump_on < 0) dump_on = getenv("MZ_VK_TEXTURE_DUMP") != NULL;
            if (dump_on && nd < 512) {
                int seen = 0;
                for (i = 0; i < (uint32_t)nd; i++) if (dumped[i] == tex_id) { seen = 1; break; }
                if (!seen) {
                    char p[600];
                    const char *dir = getenv("MZ_VK_TEXTURE_DUMP");
                    dumped[nd++] = tex_id;
                    snprintf(p, sizeof p, "%s/vktex_%08X_%llx.ppm", dir, tex_id,
                             (unsigned long long)te->key);
                    FILE *f = fopen(p, "wb");
                    if (f) {
                        fprintf(f, "P6\n%u %u\n255\n", te->w, te->h);
                        for (uint32_t yy = 0; yy < te->h; yy++)
                            for (uint32_t xx = 0; xx < te->w; xx++) {
                                const uint8_t *pp = te->rgba + ((size_t)yy * te->w + xx) * 4;
                                fputc(pp[0], f); fputc(pp[1], f); fputc(pp[2], f);
                            }
                        fclose(f);
                        snprintf(p, sizeof p, "%s/vktex_%08X_%llx.pga", dir, tex_id,
                                 (unsigned long long)te->key);
                        f = fopen(p, "wb");
                        if (f) {
                            fprintf(f, "P5\n%u %u\n255\n", te->w, te->h);
                            for (uint32_t yy = 0; yy < te->h; yy++)
                                for (uint32_t xx = 0; xx < te->w; xx++)
                                    fputc(te->rgba[((size_t)yy * te->w + xx) * 4 + 3], f);
                            fclose(f);
                        }
                    }
                }
            }
        }
        *w = e->w;
        *h = e->h;
        *out_key = te->key;
        if (g.stats_on) ++g.tex_conv;
        return te->rgba;
    }

white_fallback:
    *w = *h = 1;
    return white;
}

static const uint8_t *texture_rgba(const mz_draw_cmd_t *cmd,
                                   uint32_t *w, uint32_t *h,
                                   uint64_t *out_key) {
    return texture_rgba_id(cmd->st.texture, w, h, out_key);
}

/* Pack one triangle exactly as mz_sg_fvf_layout() describes it: the Vulkan
 * pipeline binds attributes at the layout's offsets/formats, so the bytes we
 * upload must follow the declaration rather than a hard-coded FVF.  Positions
 * stay in world space for the non-RHW path: the generated VS applies mvp. */
static uint32_t pack_vertices(const mz_draw_cmd_t *cmd, const mz_sg_layout_t *L,
                              uint8_t *out) {
    const uint32_t stride = L->stride[0];
    uint32_t i, a;
    memset(out, 0, (size_t)stride * 3);
    for (i = 0; i < 3; ++i) {
        const mz_draw_vertex_t *v = &cmd->v[i];
        uint8_t *dst = out + (size_t)i * stride;
        for (a = 0; a < L->attr_count; ++a) {
            const mz_sg_attribute_t *at = &L->attr[a];
            uint8_t *p = dst + at->offset;
            switch (at->usage) {
            case 0:  /* position */
                if (at->type == 2 || at->type == 3) {
                    memcpy(p, &v->x, 12);
                    if (at->type == 3) memcpy(p + 12, &v->rhw, 4);
                }
                break;
            case 10: /* colour */
                if (at->type == 4) memcpy(p, &v->diffuse, 4);
                break;
            case 5:  /* texcoord */
                if (at->usage_index == 0) {
                    if (at->type == 0) memcpy(p, &v->u, 4);
                    else if (at->type >= 1) memcpy(p, &v->u, 8);
                } else if (at->usage_index == 1) {
                    if (at->type == 0) memcpy(p, &v->u1, 4);
                    else if (at->type >= 1) memcpy(p, &v->u1, 8);
                }
                break;
            case 4:  /* point size */
                if (at->type == 0) { float one = 1.0f; memcpy(p, &one, 4); }
                break;
            default: break;   /* normal / unspecified: zero is a valid default */
            }
        }
    }
    return stride;
}

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

static void fill_constants(const mz_draw_cmd_t *cmd, const mz_sg_programs_t *P,
                           const mz_sg_layout_t *L, uint32_t w, uint32_t h,
                           uint8_t *vsc, uint8_t *vsp, uint8_t *psc, uint8_t *psp) {
    int k, v8, v0;
    memset(vsc, 0, MZ_VK_VSC_SIZE);
    memset(vsp, 0, MZ_VK_VSP_SIZE);
    memset(psc, 0, MZ_VK_PSC_SIZE);
    memset(psp, 0, MZ_VK_PSP_SIZE);
    for (k = 0; k < 6; ++k) {
        put_f32(vsc + k * 16 + 0, P->vertex_constants[k][0]);
        put_f32(vsc + k * 16 + 4, P->vertex_constants[k][1]);
        put_f32(vsc + k * 16 + 8, P->vertex_constants[k][2]);
        put_f32(vsc + k * 16 + 12, P->vertex_constants[k][3]);
    }
    put_f32(vsp + 0, (63.0f / 64.0f) / (float)w);
    put_f32(vsp + 4, -(63.0f / 64.0f) / (float)h);
    {
        uint32_t mask = 0, i;
        for (i = 0; i < L->attr_count; ++i)
            if (L->attr[i].type == 4 && L->attr[i].reg < 16)
                mask |= 1u << L->attr[i].reg;
        memcpy(vsp + 272, &mask, 4);     /* VSP.bgra.x */
    }
    for (k = 0; k < 16; ++k) {
        put_f32(vsp + 16 + k * 16 + 0, 1.0f);
        put_f32(vsp + 16 + k * 16 + 4, 1.0f);
        put_f32(vsp + 16 + k * 16 + 8, 1.0f);
        put_f32(vsp + 16 + k * 16 + 12, 1.0f);
    }
    for (k = 0; k < 2; ++k) {
        put_f32(psc + k * 16 + 0, P->pixel_constants[k][0]);
        put_f32(psc + k * 16 + 4, P->pixel_constants[k][1]);
        put_f32(psc + k * 16 + 8, P->pixel_constants[k][2]);
        put_f32(psc + k * 16 + 12, P->pixel_constants[k][3]);
    }
    put_f32(psp + 0, (float)cmd->st.alpharef / 255.0f);
    v8 = cmd->st.alphatest ? (int)cmd->st.alphafunc : 8;
    memcpy(psp + 4, &v8, 4);
    v0 = 0;
    memcpy(psp + 8, &v0, 4);            /* fog_mode */
    put_f32(psp + 16, 0.0f);
    put_f32(psp + 20, 0.0f);
    put_f32(psp + 24, 0.0f);
    put_f32(psp + 28, 1.0f);            /* fog_color.a */
}

static uint8_t blend_factor(uint32_t d3d) {
    switch (d3d) {
    case 1:  return 0;   /* ZERO                -> VK_BLEND_FACTOR_ZERO */
    case 2:  return 1;   /* ONE                 -> ONE */
    case 3:  return 2;   /* SRCCOLOR            -> SRC_COLOR */
    case 4:  return 3;   /* INVSRCCOLOR         -> ONE_MINUS_SRC_COLOR */
    case 5:  return 6;   /* SRCALPHA            -> SRC_ALPHA */
    case 6:  return 7;   /* INVSRCALPHA         -> ONE_MINUS_SRC_ALPHA */
    case 7:  return 8;   /* DESTALPHA           -> DST_ALPHA */
    case 8:  return 9;   /* INVDESTALPHA        -> ONE_MINUS_DST_ALPHA */
    case 9:  return 4;   /* DESTCOLOR           -> DST_COLOR */
    case 10: return 5;   /* INVDESTCOLOR        -> ONE_MINUS_DST_COLOR */
    case 11: return 14;  /* SRCALPHASAT         -> SRC_ALPHA_SATURATE */
    default: return 1;   /* unknown: treat as ONE */
    }
}

/* ------------------------------------------------------------------ */
/* Frame compositing                                                   */
/* ------------------------------------------------------------------ */

static void composite_frame(void) {
    uint8_t *fb, *src;
    uint32_t w, h, pitch, x, y;
    size_t need;
    if (!g.rgba || mz_render_fb(&fb, &w, &h, &pitch) != 0) return;
    need = (size_t)w * h * 4;
    if (need > g.rgba_cap) return;
    src = g.rgba;
    /* The GPU target is initialised with D3DCLEAR_TARGET's colour and alpha,
     * so blending already happened on the GPU.  Alpha in the readback is not
     * coverage: D3D's presentation ignores it.  Copy every pixel opaquely. */
    for (y = 0; y < h; ++y) {
        uint8_t *dst = fb + (size_t)y * pitch;
        const uint8_t *s = src + (size_t)y * w * 4;
        for (x = 0; x < w; ++x) {
            dst[x * 4 + 0] = s[x * 4 + 2];   /* guest DWORD is AARRGGBB */
            dst[x * 4 + 1] = s[x * 4 + 1];
            dst[x * 4 + 2] = s[x * 4 + 0];
            dst[x * 4 + 3] = 255;
        }
    }
}

/* The frame is aspect-fitted (letterboxed/pillarboxed) into the swapchain by
 * mz_vk.c; the picture is no longer the whole window.  Tell win32hle exactly
 * where it sits, in the swapchain's pixel space, so mouse/touch coordinates
 * map onto the picture (and ignore the black bars) even when the window is
 * smaller/larger than the swapchain or is in portrait. */
static void update_picture_mapping(void) {
    int x = 0, y = 0, w = 1, h = 1;
    uint32_t sw = 0, sh = 0;
    if (mz_vk_present_picture(&x, &y, &w, &h, &sw, &sh) != 0) return;
    if (sw == 0 || sh == 0) return;
    hle_screen_gl_picture_ex((int)g.frame_w, (int)g.frame_h,
                             x, y, w, h, (int)sw, (int)sh);
}

/* Create the surface + swapchain on the first GPU frame.  Two sources:
 *   MONTEZUMA_VK_SURFACE=headless -> VK_EXT_headless_surface (no window; lets
 *        the swapchain/present path run under lavapipe in tests).
 *   otherwise the win32hle SDL window, which must have been created with
 *        SDL_WINDOW_VULKAN (MONTEZUMA_GL=2 makes main.c do that); then
 *        SDL_Vulkan_CreateSurface builds the surface for our instance.
 * Any failure is logged once and the offscreen readback path stays in use. */
static void try_present(uint32_t w, uint32_t h) {
    const char *mode;
    char err[256] = "";
    uint32_t sw = 0, sh = 0;

    if (g.present_tried || g.mode != MODE_GPU) return;
    g.present_tried = 1;
    mode = getenv("MONTEZUMA_VK_SURFACE");
    if (mode && !strcmp(mode, "headless")) {
        if (mz_vk_surface_headless(w, h, err, sizeof err) == 0) {
            g.present_ok = 1;
            mz_vk_present_size(&sw, &sh);
            fprintf(stderr, "[vk] present: headless surface, swapchain %ux%u\n", sw, sh);
        } else {
            fprintf(stderr, "[vk] present: headless surface failed: %s (offscreen path)\n", err);
        }
        return;
    }
    /* A plain fallback window (hle_screen_open dropped SDL_WINDOW_VULKAN) has
     * an SDL renderer presenting the readback frame; do not also try to build
     * a Vulkan surface on it, or the two presenters fight over the window. */
    if (hle_screen_gl != 2) return;
    {
        SDL_Window *win = hle_screen_sdl_window();
        VkSurfaceKHR surf = NULL;
        void *inst = mz_vk_instance();
        if (!win || !inst) return;   /* no window: keep the offscreen path */
        if (SDL_Vulkan_CreateSurface(win, (VkInstance)inst, &surf) != SDL_TRUE) {
            fprintf(stderr, "[vk] present: SDL_Vulkan_CreateSurface: %s (offscreen path)\n",
                    SDL_GetError());
            return;
        }
        if (mz_vk_surface_set((void *)(uintptr_t)surf, w, h, err, sizeof err) != 0) {
            fprintf(stderr, "[vk] present: surface_set failed: %s (offscreen path)\n", err);
            return;
        }
        g.present_ok = 1;
        mz_vk_present_size(&sw, &sh);
        if (sw && sh) {
            g.pres_w = sw;
            g.pres_h = sh;
            update_picture_mapping();
        }
        fprintf(stderr, "[vk] present: window surface, swapchain %ux%u\n", sw, sh);
    }
}

/* Android resume: the activity's native window was destroyed while paused and
 * SDL attached a new ANativeWindow when the surface came back.  Our
 * VkSurfaceKHR (and every swapchain made from it) refers to the dead window:
 * acquire/present fail from then on and the screen stays black, so asking
 * SDL for a surface again and rebuilding the swapchain -- mz_vk_surface_set
 * waits for the device to go idle, drops the old swapchain/surface and makes
 * the new one -- is the only way back.  screen.c calls this on
 * SDL_WINDOWEVENT_RESTORED.  Desktop platforms never destroy the window
 * under a live surface, so the hook does not exist there. */
#ifdef __ANDROID__
static void present_surface_recreate(void) {
    SDL_Window *win = hle_screen_sdl_window();
    VkSurfaceKHR surf = NULL;
    void *inst = mz_vk_instance();
    char err[256] = "";
    uint32_t sw = 0, sh = 0;

    if (!g.present_ok || g.mode != MODE_GPU) return;
    if (!win || !inst) return;
    if (SDL_Vulkan_CreateSurface(win, (VkInstance)inst, &surf) != SDL_TRUE) {
        fprintf(stderr, "[vk] resume: SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        return;
    }
    if (mz_vk_surface_set((void *)(uintptr_t)surf, g.frame_w, g.frame_h,
                          err, sizeof err) != 0) {
        fprintf(stderr, "[vk] resume: surface_set failed: %s\n", err);
        return;
    }
    mz_vk_present_size(&sw, &sh);
    if (sw && sh) {
        g.pres_w = sw;
        g.pres_h = sh;
        update_picture_mapping();
    }
    fprintf(stderr, "[vk] resume: window surface rebuilt, swapchain %ux%u\n", sw, sh);
}
#endif /* __ANDROID__ */

#endif /* MZ_WITH_VK */

/* ------------------------------------------------------------------ */
/* Backend callbacks                                                   */
/* ------------------------------------------------------------------ */

static void vk_draw(void *ctx, const mz_draw_cmd_t *cmd) {
    mz_sg_layout_t L;
    mz_sg_programs_t P;
    const char *why = NULL;
    uint64_t key;
    uint32_t w, h;

    (void)ctx;
    if (!cmd) return;
    w = cmd->vp_w ? cmd->vp_w : 640;
    h = cmd->vp_h ? cmd->vp_h : 480;

    uint64_t t0 = g.stats_on ? mz_perf_now() : 0;
    if (build_shaders(cmd, w, h, &L, &P, &key, &why) != 0) {
        ++g.gen_failures;
        if (g.gen_failures <= 4)
            fprintf(stderr, "[vk] shader gen failed: %s (fvf=%08x"
                    " st0=%08x op=%u,%08x,%08x aop=%u,%08x,%08x"
                    " st1=%08x op=%u,%08x,%08x aop=%u,%08x,%08x)\n",
                    why ? why : "?", cmd->st.fvf,
                    cmd->st.texture, cmd->st.texop[0], cmd->st.texarg1[0], cmd->st.texarg2[0],
                    cmd->st.alphaop[0], cmd->st.alphaarg1[0], cmd->st.alphaarg2[0],
                    cmd->st.texture1, cmd->st.texop[1], cmd->st.texarg1[1], cmd->st.texarg2[1],
                    cmd->st.alphaop[1], cmd->st.alphaarg1[1], cmd->st.alphaarg2[1]);
        mz_render_cpu_draw(cmd);
        return;
    }

    if (g.mode == MODE_PROBE) {
        ++g.probe_draws;
        if (g.probe_draws == 1 || (g.probe_draws % 500) == 0)
            fprintf(stderr, "[vk] probe draw=%llu fvf=%08x seen=%u\n",
                    (unsigned long long)g.probe_draws, cmd->st.fvf, g.nseen);
        if (!seen_before(key, 0)) {
            seen_before(key, 1);
            dump_one(key, &P, cmd);
        }
        mz_render_cpu_draw(cmd);
        return;
    }

#ifdef MZ_WITH_VK
    {
        const vk_cache_ent_t *ent = cache_find(key);
        mz_vk_pipe_t pipe;
        uint8_t verts[512];   /* 3 * max FVF stride (16 attrs * 16 bytes) */
        uint32_t stride;
        const uint8_t *tex, *tex1;
        uint32_t tw, th, tw1, th1;
        uint64_t tkey, tkey1;
        uint8_t vsc[MZ_VK_VSC_SIZE], vsp[MZ_VK_VSP_SIZE];
        uint8_t psc[MZ_VK_PSC_SIZE], psp[MZ_VK_PSP_SIZE];
        mz_vk_draw_t d;
        char err[256] = "";
        uint8_t *fb;
        uint32_t fbw, fbh, pitch;
        int rc;

        if (g.stats_on) g.t_sh += mz_perf_now() - t0;
        if (!ent) {
            ++g.cache_miss;
            if (fblog_on()) {
                static unsigned long fb_n;
                if (fb_n++ < 200)
                    fprintf(stderr, "[vkfb] %lu f=%u cache-miss fvf=%08x tex=%08x tex1=%08x"
                                    " op0=%u/%08x/%08x aop0=%u op1=%u/%08x/%08x aop1=%u at=%u/%u\n",
                            fb_n, g.dbg_frame, (unsigned)cmd->st.fvf, cmd->st.texture,
                            cmd->st.texture1,
                            cmd->st.texop[0], cmd->st.texarg1[0], cmd->st.texarg2[0],
                            cmd->st.alphaop[0], cmd->st.texop[1], cmd->st.texarg1[1],
                            cmd->st.texarg2[1], cmd->st.alphaop[1],
                            cmd->st.alphatest, cmd->st.alpharef);
            }
            mz_render_cpu_draw(cmd);
            return;
        }
        if (!g.frame_active) {
            g.frame_w = g.frame_h = 0;
            if (mz_render_fb(&fb, &fbw, &fbh, &pitch) == 0 && fbw && fbh) {
                g.frame_w = fbw;
                g.frame_h = fbh;
            } else {
                g.frame_w = w;
                g.frame_h = h;
            }
            {
                uint32_t c = mz_render_clear_color();   /* AARRGGBB */
                uint32_t rgba = ((c >> 16) & 255u) << 24 | ((c >> 8) & 255u) << 16 |
                                (c & 255u) << 8 | ((c >> 24) & 255u);
                if (mz_vk_frame_begin(g.frame_w, g.frame_h, rgba,
                                      err, sizeof err) != 0) {
                    static int begin_shown;
                    if (begin_shown++ < 4)
                        fprintf(stderr, "[vk] frame_begin: %s\n", err);
                    mz_render_cpu_draw(cmd);
                    return;
                }
            }
            g.frame_active = 1;
        }
        {
            uint64_t tp = g.stats_on ? mz_perf_now() : 0;
            stride = pack_vertices(cmd, &L, verts);
            if (stride == 0 || stride > sizeof verts) {
                mz_render_cpu_draw(cmd);
                return;
            }
            tex = texture_rgba(cmd, &tw, &th, &tkey);
            tex1 = (cmd->st.texture1 &&
                    (cmd->st.texop[1] > 1 || cmd->st.alphaop[1] > 1))
                   ? texture_rgba_id(cmd->st.texture1, &tw1, &th1, &tkey1) : NULL;
            if (!tex1) { tw1 = th1 = 1; tkey1 = 0; }
            {   /* MZ_VK_TEXDRAW=<hex>: full render state of the first draws
                 * touching that guest texture (diagnostics). */
                static int td_on = -1; static uint32_t td_tex; static int td_n;
                if (td_on < 0) {
                    td_on = 0;
                    const char *e = getenv("MZ_VK_TEXDRAW");
                    if (e) { td_tex = (uint32_t)strtoul(e, NULL, 16); td_on = 1; }
                }
                if (td_on && (cmd->st.texture == td_tex || cmd->st.texture1 == td_tex) && td_n < 80) {
                    td_n++;
                    fprintf(stderr, "[vktexdraw] #%d f=%u tex=%08x tex1=%08x fvf=%08x"
                                    " cop=%u/%08x/%08x aop=%u/%08x/%08x"
                                    " b=%u/%u/%u at=%u/%u/%u"
                                    " cop1=%u/%08x/%08x aop1=%u/%08x/%08x tf=%08x"
                                    " dif=%08x uv0=(%.3f,%.3f) uv1=(%.3f,%.3f) lin=%u/%u\n",
                            td_n, g.dbg_frame, cmd->st.texture, cmd->st.texture1, cmd->st.fvf,
                            cmd->st.texop[0], cmd->st.texarg1[0], cmd->st.texarg2[0],
                            cmd->st.alphaop[0], cmd->st.alphaarg1[0], cmd->st.alphaarg2[0],
                            cmd->st.alphablend, cmd->st.srcblend, cmd->st.dstblend,
                            cmd->st.alphatest, cmd->st.alphafunc, cmd->st.alpharef,
                            cmd->st.texop[1], cmd->st.texarg1[1], cmd->st.texarg2[1],
                            cmd->st.alphaop[1], cmd->st.alphaarg1[1], cmd->st.alphaarg2[1],
                            cmd->st.texfactor, cmd->v[0].diffuse,
                            cmd->v[0].u, cmd->v[0].v, cmd->v[0].u1, cmd->v[0].v1,
                            cmd->st.texlin[0], cmd->st.texlin[1]);
                }
            }
            if (g.stats_on) g.t_tex += mz_perf_now() - tp;
            tp = g.stats_on ? mz_perf_now() : 0;
            fill_constants(cmd, &P, &L, g.frame_w, g.frame_h, vsc, vsp, psc, psp);
            if (g.stats_on) g.t_pack += mz_perf_now() - tp;
        }
        memset(&pipe, 0, sizeof pipe);
        if (cmd->st.alphablend) {
            pipe.blend_enable = 1;
            pipe.src_blend = blend_factor(cmd->st.srcblend);
            pipe.dst_blend = blend_factor(cmd->st.dstblend);
        }
        {   /* D3D8 Z state: ZENABLE defaults TRUE (1), ZFUNC 1..8 (D3DCMP_*)
             * maps directly to VkCompareOp 0..7.  This is what keeps VSF modal
             * panels in front of the board HUD that shares their screen area. */
            static int noz = -1;
            if (noz < 0) noz = getenv("MONTEZUMA_NOZTEST") != NULL;
            if (!noz) {
                uint32_t cmp = cmd->st.zfunc ? cmd->st.zfunc : 4;   /* LESSEQUAL */
                pipe.depth_test = cmd->st.zenable ? 1 : 0;
                pipe.depth_write = (cmd->st.zenable && cmd->st.zwrite) ? 1 : 0;
                pipe.depth_compare = (uint8_t)(cmp - 1);
            }
        }
        if (drawlog_on()) {
            static unsigned long dbg_n;
            fprintf(stderr, "[draw] %lu f=%u fvf=%08x stride=%u tex=%08x %ux%u tk=%016llx prog=%016llx blend=%d\n",
                    dbg_n++, g.dbg_frame, (unsigned)cmd->st.fvf, stride,
                    cmd->st.texture, tw, th, (unsigned long long)tkey, (unsigned long long)key,
                    cmd->st.alphablend ? 1 : 0);
        }
        {   /* MZ_VK_RECTTRACE="x0,y0,x1,y1": VK-side twin of MONTEZUMA_RECTTRACE
             * (which only exists in the CPU raster).  Logs unique binds whose
             * RHW screen bbox intersects the rect.  The first rectangle may be
             * followed by ":frame_min" to start after the loading screens. */
            static int vt_on = -1, vx0, vy0, vx1, vy1; static uint32_t vfrom;
            if (vt_on < 0) {
                vt_on = 0;
                const char *e = getenv("MZ_VK_RECTTRACE");
                if (e && sscanf(e, "%d,%d,%d,%d:%u", &vx0, &vy0, &vx1, &vy1, &vfrom) >= 4) vt_on = 1;
            }
            if (vt_on && g.dbg_frame >= vfrom) {
                float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
                float u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
                for (int k = 0; k < 3; k++) {
                    float x = cmd->v[k].x, y = cmd->v[k].y;
                    if (!(cmd->st.fvf & 0x4u)) {
                        const float *m = cmd->mvp;
                        float z = cmd->v[k].z;
                        float cx = x*m[0] + y*m[4] + z*m[8] + m[12];
                        float cy = x*m[1] + y*m[5] + z*m[9] + m[13];
                        float cw = x*m[3] + y*m[7] + z*m[11] + m[15];
                        if (!(cw > 1e-6f)) { x = -1e9f; y = -1e9f; }
                        else {
                            x = (cx / cw + 1.0f) * 0.5f * (float)cmd->vp_w + (float)cmd->vp_x;
                            y = (1.0f - cy / cw) * 0.5f * (float)cmd->vp_h + (float)cmd->vp_y;
                        }
                    }
                    if (x < bx0) bx0 = x; if (x > bx1) bx1 = x;
                    if (y < by0) by0 = y; if (y > by1) by1 = y;
                    if (cmd->v[k].u < u0) u0 = cmd->v[k].u; if (cmd->v[k].u > u1) u1 = cmd->v[k].u;
                    if (cmd->v[k].v < v0) v0 = cmd->v[k].v; if (cmd->v[k].v > v1) v1 = cmd->v[k].v;
                }
                if (bx1 > vx0 && bx0 < vx1 && by1 > vy0 && by0 < vy1 &&
                    bx1 - bx0 <= 420 && by1 - by0 <= 420) {
                    static uint64_t seen[4096]; static int nseen;
                    uint64_t sig = (uint64_t)cmd->st.texture * 0x9E3779B1u ^ (uint64_t)cmd->st.texture1 * 0x85EBCA77u
                                 ^ ((uint64_t)(int)bx0 << 20) ^ ((uint64_t)(int)by0 << 40)
                                 ^ ((uint64_t)(int)bx1 << 8) ^ (uint64_t)(int)by1;
                    int dup = 0;
                    for (int i = 0; i < nseen; i++) if (seen[i] == sig) { dup = 1; break; }
                    if (!dup && nseen < 4096) {
                        seen[nseen++] = sig;
                        fprintf(stderr, "[vkrect] f=%u tex=%08X(%ux%u) tex1=%08X(%ux%u) fvf=%08X bb=(%.0f,%.0f)-(%.0f,%.0f)"
                                        " uv=(%.3f,%.3f)-(%.3f,%.3f) tk=%016llx ab=%u s/d=%u/%u op0=%u a1_0=%08X aop0=%u"
                                        " op1=%u a1_1=%08X aop1=%u at=%u/%u\n",
                                g.dbg_frame, cmd->st.texture, tw, th, cmd->st.texture1, tw1, th1,
                                (unsigned)cmd->st.fvf, bx0, by0, bx1, by1, u0, v0, u1, v1,
                                (unsigned long long)tkey, cmd->st.alphablend,
                                cmd->st.srcblend, cmd->st.dstblend,
                                cmd->st.texop[0], cmd->st.texarg1[0], cmd->st.alphaop[0],
                                cmd->st.texop[1], cmd->st.texarg1[1], cmd->st.alphaop[1],
                                cmd->st.alphatest, cmd->st.alpharef);
                    }
                }
            }
        }
        memset(&d, 0, sizeof d);
        d.width = g.frame_w; d.height = g.frame_h;
        d.vs_spv = ent->vs; d.vs_spv_len = ent->vs_len;
        d.ps_spv = ent->ps; d.ps_spv_len = ent->ps_len;
        d.vs_key = ent->vs_key; d.ps_key = ent->ps_key;
        d.vs_const = vsc; d.vs_param = vsp;
        d.ps_const = psc; d.ps_param = psp;
        d.tex_rgba = tex; d.tex_w = tw; d.tex_h = th;
        d.tex_key = tkey;
        d.tex1_rgba = tex1; d.tex1_w = tw1; d.tex1_h = th1;
        d.tex1_key = tkey1;
        d.verts = verts; d.vert_count = 3; d.vert_stride = stride;
        d.layout = &L;
        d.clear = 0;
        d.pipe = &pipe;
        d.sampler_filter = (uint8_t)(cmd->st.texlin[0] ? 1 : 0);
        /* Normalise D3D8 D3DTEXTUREADDRESS (1=WRAP, 2=MIRROR, 3=CLAMP,
         * 4=BORDER, 5=MIRRORONCE) to mz_vk's 0=CLAMP, 1=REPEAT, 2=MIRROR. */
        d.sampler_addr_u = cmd->st.texaddu[0] == 2 ? 2
                         : cmd->st.texaddu[0] >= 3 ? 0 : 1;
        d.sampler_addr_v = cmd->st.texaddrv[0] == 2 ? 2
                         : cmd->st.texaddrv[0] >= 3 ? 0 : 1;
        d.sampler1_filter = (uint8_t)(cmd->st.texlin[1] ? 1 : 0);
        d.sampler1_addr_u = cmd->st.texaddu[1] == 2 ? 2
                          : cmd->st.texaddu[1] >= 3 ? 0 : 1;
        d.sampler1_addr_v = cmd->st.texaddrv[1] == 2 ? 2
                          : cmd->st.texaddrv[1] >= 3 ? 0 : 1;
        {
            uint64_t tp = g.stats_on ? mz_perf_now() : 0;
            rc = mz_vk_frame_draw(&d, err, sizeof err);
            if (g.stats_on) { g.t_draw += mz_perf_now() - tp; ++g.t_draws; }
        }
        if (rc != 0) {
            ++g.cpu_fallback;
            if (g.stats_on && g.cpu_fallback <= 6)
                fprintf(stderr, "[vk] frame_draw failed: %s\n", err);
            mz_render_cpu_draw(cmd);
            return;
        }
        ++g.gpu_draws;
        (void)pitch;
    }
#else
    mz_render_cpu_draw(cmd);
#endif
}

static void vk_frame(void *ctx, uint32_t frame_no) {
    (void)ctx;
    g.dbg_frame = frame_no;
    ++g.tex_frame;             /* textures used before this point are evictable */
#ifdef MZ_WITH_VK
    if (g.mode == MODE_GPU && g.frame_active)
        try_present(g.frame_w, g.frame_h);
    if (g.frame_active) {
        if (g.present_ok) {
            char err[256] = "";
            if (mz_vk_frame_present(err, sizeof err) == 0) {
                ++g.presents;
                /* the swapchain (and with it the picture rect) can change
                 * after a rotation/resize: keep the window-to-picture mouse
                 * mapping in step with every presented frame */
                {
                    uint32_t sw = 0, sh = 0;
                    if (mz_vk_present_size(&sw, &sh) == 0) {
                        g.pres_w = sw;
                        g.pres_h = sh;
                    }
                }
                update_picture_mapping();
            } else {
                static int shown;
                if (shown++ < 4)
                    fprintf(stderr, "[vk] frame_present: %s\n", err);
            }
        } else {
            size_t need;
            char err[256] = "";
            need = (size_t)g.frame_w * g.frame_h * 4;
            if (need > g.rgba_cap) {
                uint8_t *n = (uint8_t *)realloc(g.rgba, need);
                if (n) { g.rgba = n; g.rgba_cap = need; }
            }
            if (g.rgba && g.rgba_cap >= need) {
                if (mz_vk_frame_end(g.rgba, err, sizeof err) == 0) composite_frame();
                else fprintf(stderr, "[vk] frame_end: %s\n", err);
            }
        }
        g.frame_active = 0;
    }
#endif
    if (g.stats_on && (frame_no % 120u) == 0) {
#ifdef MZ_WITH_VK
        mz_vk_stats_t st;
        mz_vk_get_stats(&st);
        fprintf(stderr, "[vk] frame=%u gpu=%llu cpu=%llu miss=%llu genfail=%llu shaders=%u present=%llu "
                        "texup=%u texhit=%llu texconv=%llu sghit=%llu sggen=%llu\n",
                frame_no, (unsigned long long)g.gpu_draws,
                (unsigned long long)g.cpu_fallback,
                (unsigned long long)g.cache_miss,
                (unsigned long long)g.gen_failures, g.ncache,
                (unsigned long long)g.presents, st.tex_uploads,
                (unsigned long long)g.tex_hit, (unsigned long long)g.tex_conv,
                (unsigned long long)g.sg_hit, (unsigned long long)g.sg_gen);
        if (g.t_draws) {
            double d = (double)g.t_draws;
            fprintf(stderr, "[vk] per draw us: sh=%.1f tex=%.1f pack=%.1f vkdraw=%.1f (n=%llu)\n",
                    (double)g.t_sh / d / 1000.0, (double)g.t_tex / d / 1000.0,
                    (double)g.t_pack / d / 1000.0, (double)g.t_draw / d / 1000.0,
                    (unsigned long long)g.t_draws);
        }
        g.t_sh = g.t_tex = g.t_pack = g.t_draw = g.t_draws = 0;
#else
        fprintf(stderr, "[vk] frame=%u gpu=%llu cpu=%llu miss=%llu shaders=%u present=%llu\n",
                frame_no, (unsigned long long)g.gpu_draws,
                (unsigned long long)g.cpu_fallback,
                (unsigned long long)g.cache_miss, g.ncache,
                (unsigned long long)g.presents);
#endif
    }
}

static int vk_present(void *ctx) {
    (void)ctx;
    /* With a live swapchain the frame was presented straight to the window,
     * so the shim must not blit the guest back buffer as well. */
    return g.present_ok ? 1 : 0;
}

static const mz_render_backend_t g_be = {
    "vulkan 1.0 (offscreen or swapchain present)", NULL, vk_draw, vk_frame, vk_present
};

void mz_vk_backend_init(void) {
    const char *be = getenv("MONTEZUMA_RENDER_BACKEND");
    const char *dir;

    if (be && !strcmp(be, "vkprobe")) {
        g.mode = MODE_PROBE;
        dir = getenv("MONTEZUMA_VK_SHADERDIR");
        if (!dir || !*dir) dir = "vk_shaders";
        /* hle_d3d8_init() runs before the host chdir()s to the game EXE
         * directory.  A relative shader dir would be created in the launcher's
         * cwd while every later dump_one() write lands in the game directory
         * and silently fails.  Resolve it to an absolute path once, here. */
        if (dir[0] == '/') {
            snprintf(g.dir, sizeof g.dir, "%s", dir);
        } else {
            char cwd[768];
            if (getcwd(cwd, sizeof cwd))
                snprintf(g.dir, sizeof g.dir, "%s/%s", cwd, dir);
            else
                snprintf(g.dir, sizeof g.dir, "%s", dir);
        }
        MZ_MKDIR(g.dir);
        {
            char path[768];
            FILE *f;
            snprintf(path, sizeof path, "%s/manifest.txt", g.dir);
            f = fopen(path, "w");       /* truncate: one capture per run */
            if (f) fclose(f);
        }
        fprintf(stderr, "[vk] probe mode: writing shaders to %s (absolute path)\n", g.dir);
        mz_render_register(&g_be);
        return;
    }
    if (!be || strcmp(be, "vk") != 0) return;
#ifndef MZ_WITH_VK
    fprintf(stderr, "[vk] not compiled in (build with -DMONTEZUMA_VK=ON); "
                    "keeping the CPU raster\n");
    return;
#endif
    g.mode = MODE_GPU;
    g.stats_on = getenv("MONTEZUMA_VK_STATS") != NULL;
#ifdef MZ_WITH_VK
    cache_load();
#ifdef __ANDROID__
    /* the window's native surface is replaced across a background/foreground
     * cycle; screen.c reports it so present_surface_recreate can rebuild the
     * Vulkan surface and swapchain (otherwise resume is a permanent black
     * screen) */
    hle_screen_resumed_hook = present_surface_recreate;
#endif
#endif
    mz_render_register(&g_be);
}
