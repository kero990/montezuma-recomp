/*
 * test_vk_offscreen.c - end-to-end GPU-path check on a real Vulkan device.
 *
 * Runs the full host-side chain for Montezuma's dominant vertex format
 * (FVF 0x144 = XYZRHW|DIFFUSE|TEX1):
 *
 *   fixed-function state -> mz_sg_fixed_programs (SM2 bytes)
 *     -> mz_sm2_decode -> mz_sm2_glsl (Vulkan GLSL)
 *     -> glslang -V --target-env vulkan1.0 -> SPIR-V 1.0
 *     -> mz_vk_offscreen -> RGBA8 pixels
 *
 * and checks the pixels against the expected texture corners.  Works on a
 * hardware GPU and on Mesa lavapipe (software Vulkan); no SDL, no window.
 *
 * r17 also checks the persistent-context contract: one instance/device for the
 * whole run, one pipeline per distinct (shader, layout, blend) key, one render
 * target per size, and a clean re-create after mz_vk_shutdown().
 *
 * Build (Linux):
 *   cc -std=c11 -O2 -Isrc test_vk_offscreen.c src/mz_vk.c src/mz_sm2dec.c \
 *      src/mz_sm2glsl.c src/mz_shadergen.c -ldl -o test_vk_offscreen
 * Build (Windows, mingw-w64):
 *   x86_64-w64-mingw32-gcc -std=c11 -O2 -Isrc test_vk_offscreen.c src/mz_vk.c \
 *      src/mz_sm2dec.c src/mz_sm2glsl.c src/mz_shadergen.c -o test_vk_offscreen.exe
 * Run:  test_vk_offscreen [path-to-glslang]   (or set MZ_GLSLANG)
 */
#include "mz_shadergen.h"
#include "mz_sm2dec.h"
#include "mz_sm2glsl.h"
#include "mz_vk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64u
#define H 64u
#define W2 32u
#define H2 24u

/* FVF 0x144 (XYZRHW|DIFFUSE|TEX1) vertex, 28-byte stride. */
typedef struct {
    float x, y, z, w;
    unsigned char r, g, b, a;
    float u, v;
} vtx_t;

static int fails = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); ++fails; } \
                           else { printf("ok:   %s\n", msg); } } while (0)

/* ---- minimal stored-zlib PNG writer (no libz needed) ---- */
static unsigned crc32_update(unsigned crc, const unsigned char *p, size_t n) {
    unsigned i, k;
    crc = ~crc;
    for (i = 0; i < n; ++i) {
        crc ^= p[i];
        for (k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320u & (unsigned)-(int)(crc & 1));
    }
    return ~crc;
}
static unsigned adler32_calc(const unsigned char *p, size_t n) {
    unsigned a = 1, b = 0;
    size_t i;
    for (i = 0; i < n; ++i) { a = (a + p[i]) % 65521u; b = (b + a) % 65521u; }
    return (b << 16) | a;
}
static void wr32(unsigned char *p, unsigned v) {
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);  p[3] = (unsigned char)v;
}
static int write_png(const char *path, const unsigned char *rgba, unsigned w, unsigned h) {
    size_t row = (size_t)w * 4 + 1;
    size_t rawlen = row * h, zlen = 2 + rawlen + (rawlen / 65535 + 1) * 5 + 4, off = 0;
    unsigned char *raw = (unsigned char *)malloc(rawlen);
    unsigned char *z = (unsigned char *)malloc(zlen + 16);
    unsigned char hdr[33];
    FILE *f;
    unsigned y;
    if (!raw || !z) { free(raw); free(z); return -1; }
    for (y = 0; y < h; ++y) {
        raw[y * row] = 0;
        memcpy(raw + y * row + 1, rgba + (size_t)y * w * 4, (size_t)w * 4);
    }
    z[off++] = 0x78; z[off++] = 0x01;
    {
        size_t left = rawlen, pos = 0;
        while (left > 0) {
            size_t chunk = left > 65535 ? 65535 : left;
            left -= chunk;
            z[off++] = (unsigned char)(left == 0 ? 1 : 0); /* BFINAL, BTYPE=00 store */
            z[off++] = (unsigned char)(chunk & 255);
            z[off++] = (unsigned char)(chunk >> 8);
            z[off++] = (unsigned char)(~chunk & 255);
            z[off++] = (unsigned char)((~chunk >> 8) & 255);
            memcpy(z + off, raw + pos, chunk);
            off += chunk;
            pos += chunk;
        }
    }
    wr32(z + off, adler32_calc(raw, rawlen)); off += 4;
    free(raw);

    f = fopen(path, "wb");
    if (!f) { free(z); return -1; }
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
#define CHUNK(type, data, len) do { \
        unsigned char _l[4], _c[4], *_tmp = (unsigned char *)malloc((size_t)(len) + 4); \
        wr32(_l, (unsigned)(len)); fwrite(_l, 1, 4, f); \
        fwrite((type), 1, 4, f); \
        memcpy(_tmp, (type), 4); \
        if ((len) > 0) { fwrite((data), 1, (size_t)(len), f); memcpy(_tmp + 4, (data), (size_t)(len)); } \
        wr32(_c, crc32_update(0, _tmp, (size_t)(len) + 4)); fwrite(_c, 1, 4, f); free(_tmp); \
    } while (0)
    memset(hdr, 0, sizeof hdr);
    hdr[0] = (unsigned char)(w >> 24); hdr[1] = (unsigned char)(w >> 16);
    hdr[2] = (unsigned char)(w >> 8);  hdr[3] = (unsigned char)w;
    hdr[4] = (unsigned char)(h >> 24); hdr[5] = (unsigned char)(h >> 16);
    hdr[6] = (unsigned char)(h >> 8);  hdr[7] = (unsigned char)h;
    hdr[8] = 8;   /* bit depth */
    hdr[9] = 6;   /* RGBA */
    CHUNK("IHDR", hdr, 13);
    CHUNK("IDAT", z, off);
    CHUNK("IEND", hdr, 0);
#undef CHUNK
    fclose(f);
    free(z);
    return 0;
}

static unsigned char *slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    long n;
    unsigned char *b;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    b = (unsigned char *)malloc((size_t)n);
    if (!b) { fclose(f); return NULL; }
    *len = fread(b, 1, (size_t)n, f);
    fclose(f);
    return b;
}

static int run_glslang(const char *exe, const char *src, const char *dst) {
    char cmd[2048];
    int rc;
    snprintf(cmd, sizeof cmd, "\"%s\" -V --target-env vulkan1.0 \"%s\" -o \"%s\" >/dev/null 2>&1",
             exe, src, dst);
#ifdef _WIN32
    /* The C runtime runs system() through the shell; when more than two
     * quotes are present the shell strips the first and last one, so wrap
     * the whole command in an extra pair of quotes. */
    snprintf(cmd, sizeof cmd, "\"\"%s\" -V --target-env vulkan1.0 \"%s\" -o \"%s\"\"",
             exe, src, dst);
#endif
    rc = system(cmd);
    return rc == 0 ? 0 : -1;
}

static void put_f32(unsigned char *p, float v) { memcpy(p, &v, 4); }

/* VP/PSP blocks: halfpix depends on the target size, the rest is constant. */
static void fill_params(unsigned char *vsp, unsigned char *psp, unsigned w, unsigned h) {
    int k, v8 = 8, v0 = 0;
    memset(vsp, 0, MZ_VK_VSP_SIZE);
    put_f32(vsp + 0, (63.0f / 64.0f) / (float)w);
    put_f32(vsp + 4, -(63.0f / 64.0f) / (float)h);
    for (k = 0; k < 16; ++k) {
        put_f32(vsp + 16 + k * 16 + 0, 1.0f);
        put_f32(vsp + 16 + k * 16 + 4, 1.0f);
        put_f32(vsp + 16 + k * 16 + 8, 1.0f);
        put_f32(vsp + 16 + k * 16 + 12, 1.0f);
    }
    memset(psp, 0, MZ_VK_PSP_SIZE);
    put_f32(psp + 0, 0.0f);                   /* alpha_ref */
    memcpy(psp + 4, &v8, 4);                  /* alpha_func = 8 (disabled) */
    memcpy(psp + 8, &v0, 4);                  /* fog_mode = 0 */
    put_f32(psp + 28, 1.0f);                  /* fog_color = (0,0,0,1) */
}

int main(int argc, char **argv) {
    mz_sg_layout_t L;
    mz_sg_state_t S;
    mz_sg_programs_t P;
    mz_sm2_program_t vp, pp;
    mz_sb_t vg, pg;
    const char *why = NULL, *glsl = NULL;
    const char *cands[5];
    int ncand = 0, k, ok = 0;
    size_t vslen = 0, pslen = 0;
    unsigned char *vsbin = NULL, *psbin = NULL;
    (void)argc; (void)argv;

    memset(&S, 0, sizeof S);
    S.viewport[0] = 0; S.viewport[1] = 0;
    S.viewport[2] = W; S.viewport[3] = H; S.viewport_set = 1;
    for (k = 0; k < 8; ++k) {
        S.tss[k][1] = k == 0 ? 4 : 1;
        S.tss[k][2] = 2; S.tss[k][3] = 1;
        S.tss[k][4] = k == 0 ? 2 : 1; S.tss[k][5] = 2; S.tss[k][6] = 1;
        S.tss[k][11] = (uint32_t)k;
    }
    S.sampler_tex[0] = 1; S.sampler_tex[1] = 1;

    if (!mz_sg_fvf_layout(0x144, &L, &why)) { printf("FVF: %s\n", why); return 1; }
    if (!mz_sg_fixed_programs(&L, &S, W, H, &P, &why)) { printf("FP: %s\n", why); return 1; }
    printf("shaders: VS %u bytes, PS %u bytes (SM2)\n", P.vs_len, P.ps_len);

    if (!mz_sm2_decode(P.vs, P.vs_len, &vp)) { printf("decode VS: %s\n", vp.why); return 1; }
    if (!mz_sm2_decode(P.ps, P.ps_len, &pp)) { printf("decode PS: %s\n", pp.why); return 1; }
    mz_sb_init(&vg); mz_sb_init(&pg);
    if (!mz_sm2_vertex_glsl(&vp, &vg, &why)) { printf("glsl VS: %s\n", why); return 1; }
    if (!mz_sm2_pixel_glsl(&pp, NULL, &pg, &why)) { printf("glsl PS: %s\n", why); return 1; }
    printf("glsl: VS %zu bytes, PS %zu bytes\n", vg.len, pg.len);

    /* glslang: argv[1] > MZ_GLSLANG > common names */
    if (argc > 1) glsl = argv[1];
    if (!glsl) glsl = getenv("MZ_GLSLANG");
    if (glsl && *glsl) cands[ncand++] = glsl;
    cands[ncand++] = "glslangValidator";
    cands[ncand++] = "glslang";
    {
        FILE *f = fopen("mz_vk_tmp_vs.vert", "wb");
        if (f) { fwrite(vg.data, 1, vg.len, f); fclose(f); }
        f = fopen("mz_vk_tmp_ps.frag", "wb");
        if (f) { fwrite(pg.data, 1, pg.len, f); fclose(f); }
    }
    for (k = 0; k < ncand; ++k) {
        size_t a = 0, b = 0;
        unsigned char *x, *y;
        if (run_glslang(cands[k], "mz_vk_tmp_vs.vert", "mz_vk_tmp_vs.spv") != 0) continue;
        if (run_glslang(cands[k], "mz_vk_tmp_ps.frag", "mz_vk_tmp_ps.spv") != 0) continue;
        x = slurp("mz_vk_tmp_vs.spv", &a);
        y = slurp("mz_vk_tmp_ps.spv", &b);
        if (!x || !y) { free(x); free(y); continue; }
        vsbin = x; vslen = a; psbin = y; pslen = b;
        printf("glslang: %s -> VS %zu B SPIR-V, PS %zu B SPIR-V\n", cands[k], vslen, pslen);
        ok = 1;
        break;
    }
    if (!ok) { printf("no working glslang found (pass path as argv[1] or set MZ_GLSLANG)\n"); return 1; }

    /* ---- texture: 2x2 corners red / green / blue / white ---- */
    {
        static const unsigned char tex[16] = {
            255,   0,   0, 255,    0, 255,   0, 255,
              0,   0, 255, 255,  255, 255, 255, 255
        };
        /* half-transparent white for the blend pass */
        static const unsigned char tex_half[4] = { 255, 255, 255, 128 };
        /* ---- vertex buffer: 28-byte stride, FVF 0x144 ---- */
        vtx_t v[6];
        unsigned char vbuf[6 * 28];
        unsigned char vsc[128], vsp[288], psc[32], psp[48];
        unsigned char *out;
        unsigned half = W / 2;
        mz_vk_stats_t st;
        int n, rc;
        char err[256] = "";
        mz_vk_draw_t d;
        mz_vk_pipe_t blend_pipe;

        memset(&v[0], 0, sizeof v[0]);
        /* full-screen quad: TL, TR, BL, BR */
        v[0].x = 0;    v[0].y = 0;    v[0].w = 1; v[0].r = v[0].g = v[0].b = v[0].a = 255; v[0].u = 0; v[0].v = 0;
        v[1].x = (float)W; v[1].y = 0; v[1].w = 1; v[1].r = v[1].g = v[1].b = v[1].a = 255; v[1].u = 1; v[1].v = 0;
        v[2].x = 0;    v[2].y = (float)H; v[2].w = 1; v[2].r = v[2].g = v[2].b = v[2].a = 255; v[2].u = 0; v[2].v = 1;
        v[3] = v[2];
        v[4] = v[1];
        v[5].x = (float)W; v[5].y = (float)H; v[5].w = 1; v[5].r = v[5].g = v[5].b = v[5].a = 255; v[5].u = 1; v[5].v = 1;
        v[1].z = v[2].z = v[3].z = v[4].z = v[5].z = 0;

        /* pack 6 vertices at 28-byte stride */
        memcpy(vbuf, v, sizeof v);

        memset(vsc, 0, sizeof vsc);
        for (k = 0; k < 6; ++k) put_f32(vsc + k * 16 + 0, P.vertex_constants[k][0]),
        put_f32(vsc + k * 16 + 4, P.vertex_constants[k][1]),
        put_f32(vsc + k * 16 + 8, P.vertex_constants[k][2]),
        put_f32(vsc + k * 16 + 12, P.vertex_constants[k][3]);

        fill_params(vsp, psp, W, H);

        memset(psc, 0, sizeof psc);
        for (k = 0; k < 2; ++k) put_f32(psc + k * 16 + 0, P.pixel_constants[k][0]),
        put_f32(psc + k * 16 + 4, P.pixel_constants[k][1]),
        put_f32(psc + k * 16 + 8, P.pixel_constants[k][2]),
        put_f32(psc + k * 16 + 12, P.pixel_constants[k][3]);

        out = (unsigned char *)malloc(W * H * 4);
        if (!out) return 1;
        memset(out, 0xEE, W * H * 4);

        /* ---- explicit context setup (the draw would do it lazily) ---- */
        rc = mz_vk_init(err, sizeof err);
        if (rc != 0) { printf("mz_vk_init failed: %s\n", err); return 1; }
        mz_vk_get_stats(&st);
        CHECK(st.ctx_inits == 1, "init builds exactly one instance+device");

        memset(&d, 0, sizeof d);
        d.width = W; d.height = H;
        d.vs_spv = vsbin; d.vs_spv_len = vslen;
        d.ps_spv = psbin; d.ps_spv_len = pslen;
        d.vs_const = vsc; d.vs_param = vsp;
        d.ps_const = psc; d.ps_param = psp;
        d.tex_rgba = tex; d.tex_w = 2; d.tex_h = 2;
        d.verts = vbuf; d.vert_count = 6; d.vert_stride = 28;
        d.layout = &L;
        d.clear = 0xFF0000FFu; /* RGBA bytes: r=0xFF g=0 b=0 a=FF */

        /* ---- pass 1: full-screen textured quad, opaque ---- */
        rc = mz_vk_offscreen(&d, out, err, sizeof err);
        if (rc != 0) { printf("mz_vk_offscreen failed: %s\n", err); return 1; }
        printf("device: %s | negative-viewport=%d\n", mz_vk_last_device(), mz_vk_last_flipped());
        mz_vk_get_stats(&st);
        CHECK(st.draws == 1, "stats: 1 draw");
        CHECK(st.pipelines_created == 1, "stats: first draw creates 1 pipeline");
        CHECK(st.shaders_created == 2, "stats: 2 shader modules (VS, PS)");
        CHECK(st.targets_created == 1, "stats: 1 render target");

        n = (int)((0u * W + 0u) * 4);
        CHECK(out[n + 0] == 255 && out[n + 1] == 0 && out[n + 2] == 0, "top-left = red (texel 0,0)");
        n = (int)((0u * W + (W - 1)) * 4);
        CHECK(out[n + 0] == 0 && out[n + 1] == 255 && out[n + 2] == 0, "top-right = green (texel 1,0)");
        n = (int)(((H - 1) * W + 0u) * 4);
        CHECK(out[n + 0] == 0 && out[n + 1] == 0 && out[n + 2] == 255, "bottom-left = blue (texel 0,1)");
        n = (int)(((H - 1) * W + (W - 1)) * 4);
        CHECK(out[n + 0] == 255 && out[n + 1] == 255 && out[n + 2] == 255, "bottom-right = white (texel 1,1)");
        CHECK(out[3] == 255, "alpha = 255");
        write_png("mz_vk_test.png", out, W, H);

        /* ---- pass 2: quad covers left half, rest must be the clear colour ---- */
        {
            vtx_t h[6];
            unsigned char hb[6 * 28];
            int i;
            for (i = 0; i < 6; ++i) h[i] = v[i];
            for (i = 0; i < 6; ++i) {
                if (h[i].x > half) h[i].x = (float)half;
                if (h[i].x >= (float)W) h[i].x = (float)half;
            }
            h[0].x = 0; h[1].x = (float)half; h[2].x = 0;
            h[3].x = 0; h[4].x = (float)half; h[5].x = (float)half;
            memcpy(hb, h, sizeof h);
            d.verts = hb;
            d.clear = 0x112233FFu;
            rc = mz_vk_offscreen(&d, out, err, sizeof err);
            if (rc != 0) {
                printf("mz_vk_offscreen (clear test) failed: %s\n", err);
                return 1;
            }
            n = (int)((0u * W + (W - 1)) * 4);
            CHECK(out[n + 0] == 0x11 && out[n + 1] == 0x22 && out[n + 2] == 0x33,
                  "right half = clear colour 0x112233");
            n = (int)((0u * W + 0u) * 4);
            CHECK(out[n + 0] == 255 && out[n + 1] == 0 && out[n + 2] == 0,
                  "left half still red");
            write_png("mz_vk_test_clear.png", out, W, H);

            mz_vk_get_stats(&st);
            CHECK(st.ctx_inits == 1, "stats: second draw reuses the device");
            CHECK(st.pipelines_created == 1, "stats: second draw hits the pipeline cache");
            CHECK(st.pipeline_hits >= 1, "stats: pipeline_hits > 0");
            CHECK(st.targets_created == 1, "stats: same size reuses the render target");
            CHECK(st.target_hits >= 1, "stats: target_hits > 0");
        }

        /* ---- pass 3: same shaders, alpha blending -> a second pipeline ---- */
        blend_pipe.blend_enable = 1;
        blend_pipe.src_blend = 6;   /* VK_BLEND_FACTOR_SRC_ALPHA */
        blend_pipe.dst_blend = 7;   /* VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA */
        blend_pipe.pad = 0;
        {
            mz_vk_stats_t before;
            mz_vk_get_stats(&before);
            d.verts = vbuf;
            d.tex_rgba = tex_half; d.tex_w = 1; d.tex_h = 1;
            d.clear = 0x000000FFu;
            d.pipe = &blend_pipe;
            rc = mz_vk_offscreen(&d, out, err, sizeof err);
            if (rc != 0) { printf("mz_vk_offscreen (blend) failed: %s\n", err); return 1; }
            mz_vk_get_stats(&st);
            CHECK(st.pipelines_created == before.pipelines_created + 1,
                  "stats: blend state creates a second pipeline");
            CHECK(st.shaders_created == 2, "stats: blend pipeline reuses both shader modules");
            CHECK(st.shader_hits >= 2, "stats: shader_hits counted for the reload");

            n = 0;
            CHECK(out[n + 0] > 124 && out[n + 0] < 133,
                  "blend: 50% white over black ~= 128");
            CHECK(out[n + 0] == out[n + 1] && out[n + 1] == out[n + 2],
                  "blend: keep neutral grey");
            write_png("mz_vk_test_blend.png", out, W, H);
        }

        /* ---- pass 4: different target size, same pipeline ---- */
        {
            mz_vk_stats_t before;
            unsigned char *small;
            mz_vk_get_stats(&before);
            small = (unsigned char *)malloc(W2 * H2 * 4);
            if (!small) return 1;
            fill_params(vsp, psp, W2, H2);
            d.width = W2; d.height = H2;
            d.clear = 0x000000FFu;
            rc = mz_vk_offscreen(&d, small, err, sizeof err);
            if (rc != 0) { printf("mz_vk_offscreen (small) failed: %s\n", err); return 1; }
            mz_vk_get_stats(&st);
            CHECK(st.targets_created == before.targets_created + 1,
                  "stats: new size creates a second render target");
            CHECK(st.pipelines_created == before.pipelines_created,
                  "stats: pipeline is size independent (dynamic viewport)");
            rc = small[0] > 124 && small[0] < 133;
            CHECK(rc, "small target: blend result 128 at 32x24");
            write_png("mz_vk_test_small.png", small, W2, H2);
            free(small);
            d.width = W; d.height = H;
            fill_params(vsp, psp, W, H);
            d.tex_rgba = tex; d.tex_w = 2; d.tex_h = 2;
            d.pipe = NULL;
        }

        /* ---- pass 5: shutdown then draw again -> fresh context ---- */
        mz_vk_shutdown();
        CHECK(!mz_vk_ready(), "shutdown clears the ready flag");
        mz_vk_get_stats(&st);
        CHECK(st.ctx_inits == 1, "shutdown keeps lifetime counters");
        rc = mz_vk_offscreen(&d, out, err, sizeof err);
        if (rc != 0) { printf("mz_vk_offscreen (after shutdown) failed: %s\n", err); return 1; }
        mz_vk_get_stats(&st);
        CHECK(st.ctx_inits == 2, "a draw after shutdown rebuilds the device once");
        CHECK(st.pipelines_created == 3 && st.shaders_created == 4,
              "caches were dropped with the device");
        n = 0;
        CHECK(out[n + 0] == 255 && out[n + 1] == 0 && out[n + 2] == 0,
              "redraw after shutdown still renders correctly");

        /* ---- pass 6: frame-batched draws accumulate without a re-clear ---- */
        {
            static const unsigned char white[4] = { 255, 255, 255, 255 };
            vtx_t lq[6], rq[6];
            unsigned char lb[6 * 28], rb[6 * 28];
            mz_vk_stats_t before;
            int i;

            for (i = 0; i < 6; ++i) {
                lq[i] = v[i];
                rq[i] = v[i];
                /* red diffuse on the left, green on the right; same UVs */
                lq[i].r = 255; lq[i].g = 0; lq[i].b = 0;
                rq[i].r = 0; rq[i].g = 255; rq[i].b = 0;
            }
            for (i = 0; i < 6; ++i) {
                if (lq[i].x > (float)half) lq[i].x = (float)half;
                if (rq[i].x < (float)half) rq[i].x = (float)half;
            }
            lq[1].x = (float)half; lq[4].x = (float)half; lq[5].x = (float)half;
            rq[0].x = (float)half; rq[2].x = (float)half; rq[3].x = (float)half;
            memcpy(lb, lq, sizeof lb);
            memcpy(rb, rq, sizeof rb);

            mz_vk_get_stats(&before);
            rc = mz_vk_frame_begin(W, H, 0x000000FFu, err, sizeof err);
            if (rc != 0) { printf("frame_begin failed: %s\n", err); return 1; }
            d.tex_rgba = white; d.tex_w = 1; d.tex_h = 1;
            d.clear = 0x000000FFu;             /* ignored by frame_draw */
            d.verts = lb;
            rc = mz_vk_frame_draw(&d, err, sizeof err);
            if (rc != 0) { printf("frame_draw (left) failed: %s\n", err); return 1; }
            d.verts = rb;
            rc = mz_vk_frame_draw(&d, err, sizeof err);
            if (rc != 0) { printf("frame_draw (right) failed: %s\n", err); return 1; }
            rc = mz_vk_frame_end(out, err, sizeof err);
            if (rc != 0) { printf("frame_end failed: %s\n", err); return 1; }

            mz_vk_get_stats(&st);
            CHECK(st.draws == before.draws + 2, "stats: frame API counted 2 draws");
            CHECK(st.pipelines_created == before.pipelines_created,
                  "stats: both frame draws share one cached pipeline");
            CHECK(st.targets_created == before.targets_created,
                  "stats: frame reuses the cached target");

            n = 0;
            CHECK(out[n + 0] > 250 && out[n + 1] < 5 && out[n + 2] < 5,
                  "frame: left half is red");
            n = (int)((0u * W + (W - 1)) * 4);
            CHECK(out[n + 0] < 5 && out[n + 1] > 250 && out[n + 2] < 5,
                  "frame: right half is green (not cleared away)");
            n = (int)(((H - 1) * W) * 4);
            CHECK(out[n + 0] > 250 && out[n + 1] < 5,
                  "frame: bottom-left still red");
            write_png("mz_vk_test_frame.png", out, W, H);
        }

        free(out);
    }

    free(vsbin); free(psbin);
    mz_sb_free(&vg); mz_sb_free(&pg);
    mz_vk_shutdown();
    printf("fails=%d\n", fails);
    return fails ? 1 : 0;
}
