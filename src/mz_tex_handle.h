/*
 * mz_tex_handle.h - guest texture VA -> stable resource-id translation.
 *
 * WHY: our D3D8 shim passes the guest COM-object VA of an IDirect3DTexture8
 * straight through as mz_draw_state_t.texture.  recomp-kit's HostD9Draw has
 * sampler_texture[16] holding a small integer *resource id*, not a guest
 * pointer.  A GPU backend therefore needs a table that maps:
 *
 *     guest texture VA  ->  (resource id, surface metadata, pixel bytes)
 *
 * so it can (a) fill sampler_texture[] with the id and (b) upload the texture
 * once per revision.  This file is that table.  It is game-independent: no
 * guest layout constants live here; the caller resolves the surface and hands
 * us plain metadata.
 *
 * The CPU raster and trace backend do NOT need this -- they read guest memory
 * directly.  It is a bridge-layer asset, dormant unless a GPU backend calls
 * into it, so current Linux behaviour is untouched.
 * Since r13 the shim feeds it at the real texture lifecycle points
 * (CreateTexture / UpdateTexture / UnlockRect / Release), gated by
 * MONTEZUMA_TEXTRACK; see textrack_* in montezuma_d3d8.c.
 *
 * Lifetime contract:
 *   - register() is called from the shim when a texture/surface becomes valid
 *     (CreateTexture / Lock-rect unlock / first bind). It is idempotent by
 *     (guest_va, pixel_va, w, h): re-registering unchanged data returns the
 *     same id and does NOT bump revision.
 *   - if the pixel buffer or dimensions change, register() assigns the same id
 *     but bumps revision, signalling the GPU backend to re-upload.
 *   - invalidate() drops the entry (Release of the guest object).
 *   - the table never frees guest memory; it only stores the VA and metadata.
 */
#ifndef MZ_TEX_HANDLE_H
#define MZ_TEX_HANDLE_H

#include <stdint.h>

/* One resolved texture surfaced to a GPU backend. */
typedef struct {
    uint32_t id;          /* stable resource id (1..N, 0 = none/invalid) */
    uint32_t guest_va;    /* guest IDirect3DTexture8 object VA */
    uint32_t pixel_va;    /* guest VA of the pixel bytes (SURF_PX) */
    uint32_t w, h;        /* surface dimensions */
    uint32_t pitch;       /* bytes per row */
    uint32_t bpp;         /* bytes per pixel */
    uint32_t fmt;         /* D3DFORMAT value (from SURF_FMT) */
    uint32_t revision;    /* increments when contents/dims change */
} mz_tex_entry_t;

#define MZ_TEX_TABLE_CAP 256u   /* power of two; Montezuma uses far fewer */

/* Reset the whole table.  Safe at startup or between levels. */
void mz_tex_table_reset(void);

/* Register / refresh a texture.  Returns its resource id (nonzero), or 0 on
 * failure (table full).  Same id is returned for the same guest_va. */
uint32_t mz_tex_register(uint32_t guest_va, uint32_t pixel_va,
                         uint32_t w, uint32_t h, uint32_t pitch,
                         uint32_t bpp, uint32_t fmt);

/* Pixel bytes were rewritten in place (LockRect/UnlockRect or
 * UpdateTexture) with no change to pixel_va or dimensions.  Bump the
 * entry's revision so a GPU backend knows to re-upload.  No-op for an
 * unknown VA. */
void mz_tex_touch(uint32_t guest_va);

/* Look up by guest texture VA.  Returns NULL when unknown.  The returned
 * pointer is owned by the table and stays valid until reset/invalidate. */
const mz_tex_entry_t *mz_tex_find(uint32_t guest_va);

/* Resolve a guest texture VA to its resource id for sampler_texture[].
 * Returns 0 when the VA is unknown or NULL (no texture bound). */
uint32_t mz_tex_resource_id(uint32_t guest_va);

/* Drop one entry.  The id is NOT reused (a stale id in an in-flight command
 * must never alias a different texture). */
void mz_tex_invalidate(uint32_t guest_va);

/* Table statistics, for diagnostics / verification. */
void mz_tex_stats(uint32_t *entries, uint32_t *max_id, uint32_t *collisions);

#endif /* MZ_TEX_HANDLE_H */
