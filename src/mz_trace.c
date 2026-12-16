/*
 * mz_trace.c - observe-only backend for the D3D8 presentation abstraction.
 *
 * Every command is dumped (subject to caps) and then handed to the CPU
 * fallback via mz_render_cpu_draw(), so the picture is byte-for-byte the same
 * as without this backend.  This is a verification tool, not a renderer.
 */
#include "mz_trace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    FILE    *out;
    int      owned;          /* 1 when we fopen()ed the path */
    uint32_t frame;          /* current frame number */
    uint32_t frame_draws;    /* draws seen in current frame */
    uint32_t max_frames;     /* stop dumping after this many frames */
    uint32_t max_draws;      /* global dump cap */
    uint32_t dumped;         /* draws actually printed */
    int      full;           /* dump every vertex + full state */
    int      hash_on;        /* print canonical digest per frame */
    uint64_t h;              /* running FNV-1a for current frame */
    int      have_hash;      /* current frame saw at least one draw */
} trace_t;

static trace_t g_t;

#define FNV_OFF 1469598103934665603ULL
#define FNV_PRIME 1099511628211ULL

static void hash_bytes(uint64_t *h, const void *p, size_t n) {
    const unsigned char *b = (const unsigned char *)p;
    for (size_t i = 0; i < n; i++) {
        *h ^= b[i];
        *h *= FNV_PRIME;
    }
}
static void hash_u32(uint64_t *h, uint32_t v) { hash_bytes(h, &v, 4); }
static void hash_f32(uint64_t *h, float v)    { hash_bytes(h, &v, 4); }

/* Canonical over the fields a GPU backend must reproduce.  `device` is
 * deliberately excluded (it is a host pointer, unstable and irrelevant). */
static uint64_t cmd_digest(const mz_draw_cmd_t *c) {
    uint64_t h = FNV_OFF;
    hash_u32(&h, c->prim_type);
    for (int i = 0; i < 16; i++) hash_f32(&h, c->mvp[i]);
    hash_u32(&h, (uint32_t)c->vp_x);
    hash_u32(&h, (uint32_t)c->vp_y);
    hash_u32(&h, c->vp_w);
    hash_u32(&h, c->vp_h);
    hash_f32(&h, c->vp_minz);
    hash_f32(&h, c->vp_maxz);
    for (int i = 0; i < 3; i++) {
        hash_f32(&h, c->v[i].x); hash_f32(&h, c->v[i].y);
        hash_f32(&h, c->v[i].z); hash_f32(&h, c->v[i].rhw);
        hash_u32(&h, c->v[i].diffuse);
        hash_f32(&h, c->v[i].u); hash_f32(&h, c->v[i].v);
        hash_f32(&h, c->v[i].iw);
    }
    const mz_draw_state_t *s = &c->st;
    hash_u32(&h, s->texture); hash_u32(&h, s->fvf);
    for (int i = 0; i < 2; i++) {
        hash_u32(&h, s->texop[i]);   hash_u32(&h, s->texarg1[i]); hash_u32(&h, s->texarg2[i]);
        hash_u32(&h, s->alphaop[i]); hash_u32(&h, s->alphaarg1[i]); hash_u32(&h, s->alphaarg2[i]);
        hash_u32(&h, s->texlin[i]);
        hash_u32(&h, s->texaddu[i]); hash_u32(&h, s->texaddrv[i]);
    }
    hash_u32(&h, s->srcblend); hash_u32(&h, s->dstblend); hash_u32(&h, s->alphablend);
    hash_u32(&h, s->alphatest); hash_u32(&h, s->alpharef); hash_u32(&h, s->alphafunc);
    hash_u32(&h, s->zenable); hash_u32(&h, s->zwrite); hash_u32(&h, s->zfunc);
    hash_u32(&h, s->cull); hash_u32(&h, s->texfactor);
    return h;
}

static uint32_t env_u32(const char *name, uint32_t dflt) {
    const char *v = getenv(name);
    if (!v || !*v) return dflt;
    long n = strtol(v, NULL, 10);
    return n > 0 ? (uint32_t)n : dflt;
}
static int env_flag(const char *name) {
    const char *v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}

static void print_frame_digest(void) {
    if (!g_t.hash_on || !g_t.have_hash) return;
    fprintf(g_t.out, "[trace] frame=%u draws=%u digest=%016llx\n",
            g_t.frame, g_t.frame_draws, (unsigned long long)g_t.h);
    fflush(g_t.out);
}

static void tr_frame(void *ctx, uint32_t frame_no) {
    (void)ctx;
    if (g_t.have_hash) print_frame_digest();
    g_t.frame = frame_no;
    g_t.frame_draws = 0;
    g_t.h = FNV_OFF;
    g_t.have_hash = 0;
}

static void trace_one(const mz_draw_cmd_t *c) {
    uint64_t d = cmd_digest(c);
    hash_bytes(&g_t.h, &d, 8); /* fold this draw into the frame digest, in order */
    g_t.have_hash = 1;
    g_t.frame_draws++;

    int dumping = g_t.frame < g_t.max_frames && g_t.dumped < g_t.max_draws;
    if (dumping) {
        g_t.dumped++;
        FILE *o = g_t.out;
        fprintf(o, "[trace] f=%u d=%u prim=%u fvf=0x%08x tex=0x%08x "
                   "vp=(%d,%d %ux%u z=%.3f..%.3f)",
                g_t.frame, g_t.frame_draws, c->prim_type, c->st.fvf, c->st.texture,
                c->vp_x, c->vp_y, c->vp_w, c->vp_h, c->vp_minz, c->vp_maxz);
        if (g_t.full) {
            for (int i = 0; i < 3; i++)
                fprintf(o, " v%d=(%.4f,%.4f,%.4f,%.4f d=0x%08x uv=%.4f,%.4f iw=%.4f)",
                        i, c->v[i].x, c->v[i].y, c->v[i].z, c->v[i].rhw,
                        c->v[i].diffuse, c->v[i].u, c->v[i].v, c->v[i].iw);
            const mz_draw_state_t *s = &c->st;
            fprintf(o, " st=(texop=%u/%u alphaop=%u/%u blend=%u/%u/%u "
                       "at=%u/%u z=%u/%u/%u cull=%u tf=0x%08x "
                       "lin=%u/%u addu=%u/%u addr=%u/%u)",
                    s->texop[0], s->texop[1], s->alphaop[0], s->alphaop[1],
                    s->srcblend, s->dstblend, s->alphablend,
                    s->alphatest, s->alpharef, s->zenable, s->zwrite, s->zfunc,
                    s->cull, s->texfactor,
                    s->texlin[0], s->texlin[1], s->texaddu[0], s->texaddu[1],
                    s->texaddrv[0], s->texaddrv[1]);
        }
        fprintf(o, " digest=%016llx\n", (unsigned long long)d);
        fflush(o);
    }

    /* Observe, do not take over: keep the original picture. */
    mz_render_cpu_draw(c);
}

static void tr_draw(void *ctx, const mz_draw_cmd_t *cmd) {
    (void)ctx;
    trace_one(cmd);
}

static int tr_present(void *ctx) {
    (void)ctx;
    return 0;   /* shim keeps the guest framebuffer -> SDL blit */
}

static const mz_render_backend_t g_trace_be = {
    "trace (observe-only)", NULL, tr_draw, tr_frame, tr_present
};

static void trace_fini(void) {
    if (!g_t.out) return;
    print_frame_digest();
    fprintf(g_t.out, "[trace] done: frames>=%u total_draws=%u dumped=%u\n",
            g_t.frame + 1, g_t.frame_draws, g_t.dumped);
    fflush(g_t.out);
    if (g_t.owned) fclose(g_t.out);
    g_t.out = NULL;
}

void mz_trace_init(void) {
    const char *be = getenv("MONTEZUMA_RENDER_BACKEND");
    if (!be || strcmp(be, "trace") != 0) return;

    memset(&g_t, 0, sizeof g_t);
    g_t.out = stderr;
    const char *path = getenv("MONTEZUMA_TRACE_OUT");
    if (path && *path) {
        FILE *f = fopen(path, "w");
        if (f) { g_t.out = f; g_t.owned = 1; }
        else fprintf(stderr, "[trace] cannot open %s, using stderr\n", path);
    }
    g_t.max_frames = env_u32("MONTEZUMA_TRACE_FRAMES", 3);
    g_t.max_draws  = env_u32("MONTEZUMA_TRACE_DRAWS", 2000);
    g_t.full       = env_flag("MONTEZUMA_TRACE_FULL");
    g_t.hash_on    = env_flag("MONTEZUMA_TRACE_HASH");
    g_t.h          = FNV_OFF;

    atexit(trace_fini);
    mz_render_register(&g_trace_be);
    fprintf(g_t.out, "[trace] observe-only backend installed "
                     "(frames<=%u draws<=%u full=%d hash=%d)\n",
            g_t.max_frames, g_t.max_draws, g_t.full, g_t.hash_on);
    fflush(g_t.out);
}
