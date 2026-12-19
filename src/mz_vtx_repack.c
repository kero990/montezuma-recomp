/*
 * mz_vtx_repack.c - see mz_vtx_repack.h.
 *
 * Byte layout mirrors montezuma_d3d8.c:read_vertex() exactly so that
 *   unpack(pack(v)) == v   (for fields the decoded vertex carries)
 *   pack(unpack(raw)) == raw (for FVF layouts without NORMAL/SPECULAR)
 * holds.  This is what lets the trace digest be used as a parity oracle.
 */
#include "mz_vtx_repack.h"
#include <string.h>

static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wf(uint8_t *p, float v)     { memcpy(p, &v, 4); }
static uint32_t r32(const uint8_t *p)   { uint32_t v; memcpy(&v, p, 4); return v; }
static float rf(const uint8_t *p)       { float v; memcpy(&v, p, 4); return v; }

uint32_t mz_vtx_stride(uint32_t fvf) {
    uint32_t s = 0;
    if (fvf & MZ_FVF_XYZRHW) s += 16;
    else if (fvf & MZ_FVF_XYZ) s += 12;
    if (fvf & MZ_FVF_NORMAL)   s += 12;
    if (fvf & MZ_FVF_DIFFUSE)  s += 4;
    if (fvf & MZ_FVF_SPECULAR) s += 4;
    s += (uint32_t)(((fvf & MZ_FVF_TEXCOUNT_MASK) >> MZ_FVF_TEXCOUNT_SHIFT) * 8u);
    return s;
}

uint32_t mz_vtx_pack(uint8_t *dst, uint32_t fvf, const mz_draw_vertex_t *v) {
    uint8_t *p = dst;
    if (fvf & MZ_FVF_XYZRHW) {
        wf(p, v->x); wf(p + 4, v->y); wf(p + 8, v->z); wf(p + 12, v->rhw); p += 16;
    } else if (fvf & MZ_FVF_XYZ) {
        wf(p, v->x); wf(p + 4, v->y); wf(p + 8, v->z); p += 12;
    }
    if (fvf & MZ_FVF_NORMAL)   { memset(p, 0, 12); p += 12; } /* not captured */
    if (fvf & MZ_FVF_DIFFUSE)  { w32(p, v->diffuse); p += 4; }
    if (fvf & MZ_FVF_SPECULAR) { w32(p, 0); p += 4; }         /* not captured */
    {
        int ntex = (int)((fvf & MZ_FVF_TEXCOUNT_MASK) >> MZ_FVF_TEXCOUNT_SHIFT);
        if (ntex >= 1) { wf(p, v->u); wf(p + 4, v->v); p += 8; }
        if (ntex >= 2) { wf(p, v->u1); wf(p + 4, v->v1); p += 8; }
        /* TEX3..TEX4: our decoded vertex carries two UV pairs (the two
         * texture stages the shim evaluates); zero-fill the rest so stride
         * stays correct. */
        for (int t = 2; t < ntex; ++t) { memset(p, 0, 8); p += 8; }
    }
    return (uint32_t)(p - dst);
}

void mz_vtx_unpack(const uint8_t *src, uint32_t fvf, mz_draw_vertex_t *out) {
    const uint8_t *p = src;
    memset(out, 0, sizeof *out);
    out->diffuse = 0xFFFFFFFFu;
    out->iw      = 1.0f;
    if (fvf & MZ_FVF_XYZRHW) {
        out->x = rf(p); out->y = rf(p + 4); out->z = rf(p + 8); out->rhw = rf(p + 12); p += 16;
    } else if (fvf & MZ_FVF_XYZ) {
        out->x = rf(p); out->y = rf(p + 4); out->z = rf(p + 8); out->rhw = 1.0f; p += 12;
    }
    if (fvf & MZ_FVF_NORMAL)   p += 12;
    if (fvf & MZ_FVF_DIFFUSE)  { out->diffuse = r32(p); p += 4; }
    if (fvf & MZ_FVF_SPECULAR) p += 4;
    {
        int ntex = (int)((fvf & MZ_FVF_TEXCOUNT_MASK) >> MZ_FVF_TEXCOUNT_SHIFT);
        if (ntex >= 1) { out->u = rf(p); out->v = rf(p + 4); }
        if (ntex >= 2) { out->u1 = rf(p + 8); out->v1 = rf(p + 12); }
    }
}

uint32_t mz_vtx_pack_array(uint8_t *dst, uint32_t fvf, uint32_t count,
                           const mz_draw_vertex_t *verts, uint32_t stride) {
    if (!stride) stride = mz_vtx_stride(fvf);
    if (stride > MZ_VTX_MAX_STRIDE) return 0;
    for (uint32_t i = 0; i < count; ++i)
        mz_vtx_pack(dst + (size_t)i * stride, fvf, &verts[i]);
    return stride * count;
}
