/*
 * mz_vtx_repack.h - bridge primitive: decoded vertex -> raw FVF bytes.
 *
 * Our r9/r10 abstraction stores *decoded* values (mz_draw_vertex_t), while
 * recomp-kit's HostD9Draw / HostD3DDrawSnapshot consume a pointer to the
 * *raw* D3D8 FVF vertex array (fvf + vertex_stride).  This module provides
 * the symmetric pack/unpack pair so a bridge can rebuild the raw array and
 * round-trip-test it against the trace digest before touching a GPU backend.
 *
 * Layout is the standard D3D8 FVF order, byte-for-byte symmetric with the
 * shim's read_vertex():
 *   XYZRHW(16) | XYZ(12) | NORMAL(12) | DIFFUSE(4) | SPECULAR(4) | TEXn(8*n)
 *
 * Known gaps (recorded, not silently lost here): NORMAL and SPECULAR bytes
 * are not captured by mz_draw_vertex_t, so pack() writes zero for them.
 * That is safe for Montezuma's transformed (XYZRHW) draws; for the rare XYZ
 * draws kit's fixed path has lighting disabled, so they are unused.
 *
 * Game-independent.  FVF constants are public D3D8 values.
 */
#ifndef MZ_VTX_REPACK_H
#define MZ_VTX_REPACK_H

#include <stdint.h>
#include "d3d8_render.h"

enum {
    MZ_FVF_XYZ            = 0x0002u,
    MZ_FVF_XYZRHW         = 0x0004u,
    MZ_FVF_NORMAL         = 0x0010u,
    MZ_FVF_DIFFUSE        = 0x0040u,
    MZ_FVF_SPECULAR       = 0x0080u,
    MZ_FVF_TEXCOUNT_MASK  = 0x0F00u,
    MZ_FVF_TEXCOUNT_SHIFT = 8u
};

#define MZ_VTX_MAX_STRIDE 128u

/* Bytes per vertex for this FVF (mirrors the shim's fvf_stride()). */
uint32_t mz_vtx_stride(uint32_t fvf);

/* Pack one decoded vertex into raw FVF bytes; returns bytes written. */
uint32_t mz_vtx_pack(uint8_t *dst, uint32_t fvf, const mz_draw_vertex_t *v);

/* Decode raw FVF bytes back (symmetric with the shim's read_vertex()). */
void mz_vtx_unpack(const uint8_t *src, uint32_t fvf, mz_draw_vertex_t *out);

/* Pack a contiguous array (for a whole DrawPrimitive vertex range). */
uint32_t mz_vtx_pack_array(uint8_t *dst, uint32_t fvf, uint32_t count,
                           const mz_draw_vertex_t *verts, uint32_t stride);

#endif /* MZ_VTX_REPACK_H */
