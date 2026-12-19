/*
 * d3d8_rs_map.c - see d3d8_rs_map.h.
 *
 * Pure data re-layout: no game logic, no kit source.  Every constant below is
 * a public D3D8/D3D9 enum value from Wine's d3d8types.h / d3d9types.h.
 */
#include "d3d8_rs_map.h"
#include <string.h>

static void put(uint32_t *rs, uint8_t *set, uint32_t slot, uint32_t v) {
    if (rs)  rs[slot]  = v;
    if (set) set[slot] = 1;
}

/* Convert the shim's raw address-mode value into the D3D9 sampler enum.
 *
 * The CPU raster's addr_coord() (montezuma_d3d8.c) interprets the value as:
 *   2 or 4 -> CLAMP,  3 -> MIRROR,  everything else -> WRAP.
 * That is the REVERSE of the standard D3D8 D3DTEXTUREADDRESS enum
 * (1=WRAP, 2=MIRROR, 3=CLAMP, 4=BORDER) for the 2/3 cases.  A GPU backend
 * must reproduce what the CPU raster actually does, not what the guest
 * nominally asked for, so mirror the shim's behaviour here byte-for-byte. */
static uint32_t shim_addr_to_sampler(uint32_t mode) {
    if (mode == 2 || mode == 4) return MZ_TEXA_CLAMP;
    if (mode == 3)              return MZ_TEXA_MIRROR;
    return MZ_TEXA_WRAP;                       /* 1 and anything else */
}

void mz_rs_emit(const mz_draw_state_t *st,
                uint32_t *render_state, uint8_t *render_state_set,
                uint32_t tss[MZ_TSS_STAGES][MZ_TSS_MAX],
                uint32_t sampler_state[MZ_SAMP_STAGES][MZ_SAMP_MAX]) {
    if (!st) return;

    /* Per-render-state (D3DRENDERSTATETYPE indexed). */
    put(render_state, render_state_set, MZ_RS_ZENABLE,          st->zenable);
    put(render_state, render_state_set, MZ_RS_ZWRITEENABLE,     st->zwrite);
    put(render_state, render_state_set, MZ_RS_ALPHATESTENABLE,  st->alphatest);
    put(render_state, render_state_set, MZ_RS_SRCBLEND,         st->srcblend);
    put(render_state, render_state_set, MZ_RS_DESTBLEND,        st->dstblend);
    put(render_state, render_state_set, MZ_RS_CULLMODE,         st->cull);
    put(render_state, render_state_set, MZ_RS_ZFUNC,            st->zfunc);
    put(render_state, render_state_set, MZ_RS_ALPHAREF,         st->alpharef);
    put(render_state, render_state_set, MZ_RS_ALPHAFUNC,        st->alphafunc);
    put(render_state, render_state_set, MZ_RS_ALPHABLENDENABLE, st->alphablend);
    put(render_state, render_state_set, MZ_RS_TEXTUREFACTOR,    st->texfactor);

    /* Fixed-function decisions in kit's D8 generator read these three slots.
     * Montezuma has no lights/fog/specular, so force them off. */
    put(render_state, render_state_set, MZ_RS_LIGHTING,         0);
    put(render_state, render_state_set, MZ_RS_FOGENABLE,        0);
    put(render_state, render_state_set, MZ_RS_SPECULARENABLE,   0);

    /* Per-texture-stage states: stages 0 and 1 from our snapshot; every later
     * stage is disabled (D3DTOP_DISABLE = 1).  Zeroed slots are NOT the same
     * thing: the shader generator reads op 0 as an unknown operation and
     * refuses to build the program, which made any draw whose stage 1 is
     * active fail generation and fall back to the CPU raster. */
    if (tss) {
        for (uint32_t s = 0; s < MZ_TSS_STAGES; ++s) {
            tss[s][MZ_TSS_COLOROP]       = 1;
            tss[s][MZ_TSS_ALPHAOP]       = 1;
            tss[s][MZ_TSS_TEXCOORDINDEX] = s;  /* stage s samples texcoord s */
        }
        for (uint32_t s = 0; s < 2; ++s) {
            tss[s][MZ_TSS_COLOROP]       = st->texop[s];
            tss[s][MZ_TSS_COLORARG1]     = st->texarg1[s];
            tss[s][MZ_TSS_COLORARG2]     = st->texarg2[s];
            tss[s][MZ_TSS_ALPHAOP]       = st->alphaop[s];
            tss[s][MZ_TSS_ALPHAARG1]     = st->alphaarg1[s];
            tss[s][MZ_TSS_ALPHAARG2]     = st->alphaarg2[s];
        }
    }

    /* Sampler filters.  Our texlin[s] is already a 0/1 "linear" flag; kit's
     * sampler_state[][] wants D3DTEXF_POINT(1)/LINEAR(2).  Emit into the
     * D3D9 sampler indices directly (kit does its D8->D9 migration only when
     * it processes guest SetTextureStageState, which our bridge bypasses). */
    if (sampler_state) {
        for (uint32_t s = 0; s < 2; ++s) {
            uint32_t f = st->texlin[s] ? MZ_TEXF_LINEAR : MZ_TEXF_POINT;
            sampler_state[s][MZ_SAMP_MAGFILTER] = f;
            sampler_state[s][MZ_SAMP_MINFILTER] = f;
            sampler_state[s][MZ_SAMP_MIPFILTER] = MZ_TEXF_POINT;
            sampler_state[s][MZ_SAMP_ADDRESSU] = shim_addr_to_sampler(st->texaddu[s]);
            sampler_state[s][MZ_SAMP_ADDRESSV] = shim_addr_to_sampler(st->texaddrv[s]);
            sampler_state[s][MZ_SAMP_ADDRESSW] = MZ_TEXA_WRAP;  /* 2D: never used */
        }
    }
}
