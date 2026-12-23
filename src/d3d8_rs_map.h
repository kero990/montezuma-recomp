/*
 * d3d8_rs_map.h - D3D8 render-state mapping table for the recomp-kit bridge.
 *
 * Maps our named mz_draw_state_t fields into the indexed arrays recomp-kit's
 * D9Pipeline consumes: render_state[256], tss[8][33], sampler_state[16][14].
 *
 * This file is game-independent.  It mirrors only the *shape* of kit's state
 * tables (numeric D3D8/D3D9 enum values, which are public API constants), not
 * any kit source code and certainly no game-derived data.  Values here were
 * cross-checked against Wine's d3d8types.h and kit's dx/d3d8.cpp.
 *
 * NOTE (audit finding 2026-12-13): recomp-kit's D3D8 device forwards draws
 * into its D3D9 pipeline.  SetTextureStageState splits into tss[][] (non-
 * sampler types) and sampler_state[][] (types 13..21, 25) via kit's
 * sampler_state8() migration table.  Our bridge must emit the D3D9-side
 * indices directly; kit will not do the migration for us.
 */
#ifndef D3D8_RS_MAP_H
#define D3D8_RS_MAP_H

#include <stdint.h>
#include "d3d8_render.h"

/* ---- D3DRENDERSTATETYPE (public D3D8/D3D9 values) ---- */
enum {
    MZ_RS_ZENABLE           = 7,
    MZ_RS_ZWRITEENABLE      = 14,
    MZ_RS_ALPHATESTENABLE   = 15,
    MZ_RS_SRCBLEND          = 19,
    MZ_RS_DESTBLEND         = 20,
    MZ_RS_CULLMODE          = 22,
    MZ_RS_ZFUNC             = 23,
    MZ_RS_ALPHAREF          = 24,
    MZ_RS_ALPHAFUNC         = 25,
    MZ_RS_ALPHABLENDENABLE  = 27,
    MZ_RS_FOGENABLE         = 28,
    MZ_RS_SPECULARENABLE    = 29,
    MZ_RS_TEXTUREFACTOR     = 60,
    MZ_RS_LIGHTING          = 137
};

/* ---- D3DTEXTURESTAGESTATETYPE (stage-state side) ---- */
enum {
    MZ_TSS_COLOROP          = 1,
    MZ_TSS_COLORARG1        = 2,
    MZ_TSS_COLORARG2        = 3,
    MZ_TSS_ALPHAOP          = 4,
    MZ_TSS_ALPHAARG1        = 5,
    MZ_TSS_ALPHAARG2        = 6,
    MZ_TSS_TEXCOORDINDEX    = 11,
    MZ_TSS_MAGFILTER        = 16,
    MZ_TSS_MINFILTER        = 17,
    MZ_TSS_MIPFILTER        = 18
};

/* ---- D3DSAMPLERSTATETYPE (kit's sampler_state[][] second index) ---- */
enum {
    MZ_SAMP_ADDRESSU        = 1,
    MZ_SAMP_ADDRESSV        = 2,
    MZ_SAMP_ADDRESSW        = 3,
    MZ_SAMP_BORDERCOLOR     = 4,
    MZ_SAMP_MAGFILTER       = 5,
    MZ_SAMP_MINFILTER       = 6,
    MZ_SAMP_MIPFILTER       = 7
};

/* ---- D3DTEXTUREADDRESS (public D3D9 values for sampler_state[][]) ---- */
enum {
    MZ_TEXA_WRAP    = 1,
    MZ_TEXA_MIRROR  = 2,
    MZ_TEXA_CLAMP   = 3,
    MZ_TEXA_BORDER  = 4
};

/* ---- D3DTEXTUREFILTERTYPE ---- */
enum { MZ_TEXF_POINT = 1, MZ_TEXF_LINEAR = 2 };

#define MZ_RS_MAX         256u
#define MZ_TSS_STAGES     8u
#define MZ_TSS_MAX        33u
#define MZ_SAMP_STAGES    16u
#define MZ_SAMP_MAX       14u

/*
 * Emit our state snapshot into kit-shaped tables.  Any pointer may be NULL
 * to skip that table.  `render_state_set` marks slots the game actually set,
 * which kit uses to distinguish "set to 0" from "never set".
 *
 * Lighting / fog / specular are explicitly emitted as 0: Montezuma uses
 * fixed-function FVF vertices with no lights, and kit's D8 fixed-program
 * generator inspects rs[137]/rs[28]/rs[29] to decide which shader to build.
 */
void mz_rs_emit(const mz_draw_state_t *st,
                uint32_t *render_state, uint8_t *render_state_set,
                uint32_t tss[MZ_TSS_STAGES][MZ_TSS_MAX],
                uint32_t sampler_state[MZ_SAMP_STAGES][MZ_SAMP_MAX]);

/* ---- Known gaps ----
 *
 *  RESOLVED 2026-12-14: texture address modes (d->texaddu/texaddrv) are now
 *  in mz_draw_state_t, hashed by the trace backend, and emitted into
 *  sampler_state[][ADDRESSU/ADDRESSV] by mz_rs_emit().  The shim stores the
 *  standard D3D8 D3DTEXTUREADDRESS enum (1=WRAP, 2=MIRROR, 3=CLAMP,
 *  4=BORDER, 5=MIRRORONCE), so BORDER/MIRRORONCE are folded into CLAMP;
 *  MIRROR and CLAMP are no longer swapped (that made the hover glow tile).
 *
 *  OPEN: `texture` is our guest COM-object VA of an IDirect3DTexture8;
 *  kit's HostD9Draw.sampler_texture[] wants a *resource id*.  A texture-
 *  handle translation table is required (shim-layer work).  See
 *  mz_tex_handle.h for the interface.
 */
#define MZ_ABBRIDGE_KNOWN_GAPS 1

#endif /* D3D8_RS_MAP_H */
