/*
 * host_api_subset.h - local mirror of recomp-kit's GPU host ABI *shape*.
 *
 * COMPLIANCE NOTE
 * ---------------
 * This header mirrors only the layout of recomp-kit's public host interface
 * (struct field names/types/order and public D3D enum values) so our C bridge
 * can compile and lay out compatible structures without depending on kit's
 * C++ sources.  It contains:
 *   - NO recomp-kit implementation code (no .cpp, no algorithm, no shader gen)
 *   - NO game-derived data (no textures, no vertex arrays, no EXE content)
 * Field shapes and D3D enum numbers are facts of a public ABI, not creative
 * works; re-declaring them for interop is the standard "clean-room header"
 * practice.  If kit is ever built alongside us, prefer including kit's real
 * header and deleting this file.
 *
 * Mirrored from (audit 2026-12-12/13, recomp-kit main):
 *   dx/host_d9.h    - HostD9Draw (the path D3D8 actually routes to)
 *   dx/host_api.h   - HostD3DDrawSnapshot, HostD3DTexture (legacy DDraw path)
 *
 * Source of enum values: Wine d3d8types.h / d3d9types.h (public API).
 */
#ifndef HOST_API_SUBSET_H
#define HOST_API_SUBSET_H

#include <stdint.h>

/* ---- Constants (public D3D / kit ABI numbers) ---- */
#define HOST_D3D_RENDERSTATE_MAX 256u
#define HOST_D3D_LIGHTSTATE_MAX  32u
#define HOST_D3D_TRANSFORM_MAX   4u

#define HOST_D3D_TRANSFORM_WORLD      1u
#define HOST_D3D_TRANSFORM_VIEW       2u
#define HOST_D3D_TRANSFORM_PROJECTION 3u

#define HOST_DRAW_PRIMITIVE 0u
#define HOST_DRAW_CLEAR     1u

enum {
    HOST_D9_TEX_2D = 0,
    HOST_D9_TEX_CUBE = 1
};
enum {
    HOST_D9_USAGE_RENDERTARGET = 1,
    HOST_D9_USAGE_DEPTH = 2
};
#define HOST_D9_STREAM_INDEXED  0x40000000u
#define HOST_D9_STREAM_INSTANCE 0x80000000u
#define HOST_D9_STREAM_DIVIDER  0x3fffffffu

/* ---- D3D9 pipeline path (D3D8 draws are forwarded here by kit) ---- */
typedef struct {
    uint32_t id, kind;
    uint32_t width, height, levels;
    uint32_t format;            /* D3DFORMAT */
    uint32_t usage;             /* HOST_D9_USAGE_* */
    uint32_t samples;
} host_d9_texture_desc_t;

typedef struct {
    uint32_t id, face, level;
} host_d9_surface_t;

typedef struct {
    host_d9_surface_t color[4];
    host_d9_surface_t depth;
} host_d9_target_t;

typedef struct {
    uint32_t buffer, offset, stride;
    uint32_t frequency;
} host_d9_stream_t;

/*
 * The full HostD9Draw shape is reproduced verbatim in field order/types so
 * our bridge can #include this header, fill a struct, and hand &draw to a
 * function with the same signature as kit's host_d9_draw().  We deliberately
 * do NOT declare host_d9_draw itself here: linking against a real host is a
 * separate, explicit step (see docs).
 */
typedef struct {
    host_d9_target_t target;
    int32_t  viewport[4];        /* x, y, w, h */
    float    depth_range[2];
    int32_t  scissor[4];         /* left, top, right, bottom */
    const uint8_t *vs; uint32_t vs_size;
    const uint8_t *ps; uint32_t ps_size;
    uint64_t vs_key, ps_key;
    const float *vconst; uint32_t vconst_count;
    const float *pconst; uint32_t pconst_count;
    const uint8_t *decl; uint32_t decl_size; uint32_t decl_id;
    host_d9_stream_t stream[8];
    const uint8_t *inline_vertices; uint32_t inline_bytes;
    uint32_t index_buffer;
    const uint8_t *inline_indices; uint32_t inline_index_bytes;
    uint32_t index_size;         /* 2 or 4 */
    uint32_t primitive;          /* D3DPRIMITIVETYPE */
    uint32_t primitive_count;
    uint32_t start;
    int32_t  base_vertex;
    uint32_t instance_count;
    uint32_t sampler_texture[16];
    const uint32_t *sampler_state;   /* 16 x 14, [stage*14 + D3DSAMPLERSTATETYPE] */
    const uint32_t *render_state;    /* 256, D3DRENDERSTATETYPE */
    const uint8_t  *render_state_set;/* 256 flags */
    uint32_t projected_mask;
    uint64_t state_version;
    uint64_t vconst_serial, pconst_serial;
    const char *label;
} host_d9_draw_t;

/* ---- Legacy DDraw-path render state block (reference for host_api.h) ---- */
typedef struct {
    uint32_t handle;              /* guest's own handle, diagnostics only */
    uint32_t bytes;               /* size of the record data points at */
    const uint8_t *data;          /* arena-owned copy of the guest D3DLIGHT */
} host_d3d_light_value_t;

typedef struct {
    uint32_t render_state[HOST_D3D_RENDERSTATE_MAX];
    uint32_t light_state[HOST_D3D_LIGHTSTATE_MAX];
    float    transform[HOST_D3D_TRANSFORM_MAX][16]; /* column-major */
    uint8_t  transform_set[HOST_D3D_TRANSFORM_MAX];
    int32_t  viewport[4];
    float    viewport_minz, viewport_maxz;
    const uint8_t *material; uint32_t material_bytes;
    const host_d3d_light_value_t *lights; uint32_t light_count;
} host_d3d_render_state_t;

/* Montezuma has no lights (light_count always 0), so the bridge never
 * allocates the lights array; the type is still mirrored faithfully above. */
typedef struct {
    uint32_t seq;
    uint8_t  in_overlay_pass;
    uint8_t  kind;               /* HOST_DRAW_PRIMITIVE / HOST_DRAW_CLEAR */
    uint32_t primitive_type;
    const void *vertices;
    uint32_t vertex_count, vertex_stride, fvf;
    const uint16_t *indices;
    uint32_t index_count;
    uint32_t texture_handle, texture_revision;
    host_d3d_render_state_t state;
    int32_t screen_min_x, screen_min_y, screen_max_x, screen_max_y;
    uint32_t clear_flags, clear_rect_count;
    const int32_t *clear_rects;
    uint32_t clear_color;
    float clear_z;
} host_d3d_draw_snapshot_t;

#endif /* HOST_API_SUBSET_H */
