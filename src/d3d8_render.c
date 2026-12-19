/*
 * d3d8_render.c - backend registry for the D3D8 presentation abstraction.
 *
 * The registry is deliberately tiny: one active backend plus one CPU fallback.
 * With no backend registered, every command goes to the CPU fallback, so the
 * default behaviour is the original software rasteriser and nothing else
 * changes in existing builds.
 */
#include "d3d8_render.h"
#include "mz_perf.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    const mz_render_backend_t *be;   /* NULL = CPU path */
    mz_render_draw_fn          cpu_draw;
    void                      *cpu_ctx;
    mz_render_fb_fn            fb;
    uint64_t                   n_submit;
    uint64_t                   n_cpu;
    uint64_t                   n_backend;
} render_reg_t;

static render_reg_t g_reg;

void mz_render_register(const mz_render_backend_t *be) {
    g_reg.be = be;
    if (be && be->name)
        fprintf(stderr, "[render] backend = %s\n", be->name);
    else
        fprintf(stderr, "[render] backend = cpu (software rasteriser, slow; "
                        "use run-game.sh or set MONTEZUMA_RENDER_BACKEND=vk)\n");
}

void mz_render_set_cpu_draw(mz_render_draw_fn fn, void *ctx) {
    g_reg.cpu_draw = fn;
    g_reg.cpu_ctx = ctx;
}

static uint32_t g_clear_argb = 0xFF000000u;   /* opaque black */
void mz_render_clear(uint32_t argb) { g_clear_argb = argb; }
uint32_t mz_render_clear_color(void) { return g_clear_argb; }

void mz_render_set_fb(mz_render_fb_fn fn) { g_reg.fb = fn; }

int mz_render_fb(uint8_t **px, uint32_t *w, uint32_t *h, uint32_t *pitch) {
    if (!g_reg.fb) return -1;
    return g_reg.fb(px, w, h, pitch);
}

const mz_render_backend_t *mz_render_active(void) { return g_reg.be; }

void mz_render_submit(const mz_draw_cmd_t *cmd) {
    if (!cmd) return;
    g_reg.n_submit++;
    if (mz_perf_enabled) mz_perf_count(MZ_PERF_DRAWS, 1);
    if (g_reg.be && g_reg.be->draw) {
        g_reg.n_backend++;
        if (mz_perf_enabled) {
            uint64_t t0 = mz_perf_now();
            g_reg.be->draw(g_reg.be->ctx, cmd);
            mz_perf_add(MZ_PERF_BACKEND, mz_perf_now() - t0);
        } else {
            g_reg.be->draw(g_reg.be->ctx, cmd);
        }
    } else {
        g_reg.n_cpu++;
        mz_render_cpu_draw(cmd);
    }
}

void mz_render_frame(uint32_t frame_no) {
    if (g_reg.be && g_reg.be->frame)
        g_reg.be->frame(g_reg.be->ctx, frame_no);
}

int mz_render_present(void) {
    if (g_reg.be && g_reg.be->present)
        return g_reg.be->present(g_reg.be->ctx);
    return 0;   /* CPU path: shim keeps the SDL_RenderCopy blit */
}

void mz_render_stats(uint64_t *submitted, uint64_t *cpu, uint64_t *backend) {
    if (submitted) *submitted = g_reg.n_submit;
    if (cpu)       *cpu       = g_reg.n_cpu;
    if (backend)   *backend   = g_reg.n_backend;
}

void mz_render_cpu_draw(const mz_draw_cmd_t *cmd) {
    if (!g_reg.cpu_draw) return;
    if (mz_perf_enabled) {
        uint64_t t0 = mz_perf_now();
        g_reg.cpu_draw(g_reg.cpu_ctx, cmd);
        mz_perf_add(MZ_PERF_CPU, mz_perf_now() - t0);
    } else {
        g_reg.cpu_draw(g_reg.cpu_ctx, cmd);
    }
}
