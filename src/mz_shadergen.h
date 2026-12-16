/*
 * mz_shadergen.h - fixed-function D3D8 -> shader-model-2 program generation.
 *
 * Clean-room C port of the game-independent algorithm in recomp-kit's
 * dx/d3d8_program.cpp, dx/d3d8_fixed.cpp and the opcode layer of
 * dx/d3d9_shader.{h,cpp}.  Only public D3D9 shader-model constants and the
 * documented fixed-function semantics are reproduced; no kit implementation
 * text, and certainly no game-derived data, lives here.
 *
 * Why this exists: the GPU path needs the vertex declaration and the two
 * unlit fixed-function programs that kit's D9Pipeline would normally build.
 * That generator is a pure function of (FVF layout, render/texture state,
 * viewport) -- it touches no guest memory and no x86 runtime -- so it can be
 * lifted verbatim in behaviour into a standalone C11 module.  The GPU backend
 * feeds it our mz_draw_state_t snapshot and gets shader bytes + constants.
 *
 * This module is deliberately free of SDL, Vulkan, x86.h and guest pointers.
 * It compiles on any host and is covered by standalone tests.
 */
#ifndef MZ_SHADERGEN_H
#define MZ_SHADERGEN_H

#include <stdint.h>
#include <stddef.h>

/* Opcode (MZ_OP_*) and register-type (MZ_R_*) numbers are defined once in
 * mz_sm2dec.h so the generator and the decoder can be included in the same
 * translation unit (the GPU backend uses both). */
#include "mz_sm2dec.h"

/* Vertex declaration attribute, mirroring kit's d8::Attribute. */
typedef struct {
    uint16_t stream;
    uint16_t offset;
    uint8_t  type;        /* D3DDECLTYPE */
    uint8_t  usage;       /* D3DDECLUSAGE */
    uint8_t  usage_index;
    uint8_t  reg;         /* vertex register the attribute is read from */
} mz_sg_attribute_t;

#define MZ_SG_MAX_ATTR   16u
#define MZ_SG_MAX_DECL   256u

typedef struct {
    mz_sg_attribute_t attr[MZ_SG_MAX_ATTR];
    uint32_t attr_count;
    uint8_t  declaration[MZ_SG_MAX_DECL]; /* D3DVERTEXELEMENT9 byte stream */
    uint32_t declaration_len;
    uint16_t stride[8];
    int      transformed;                 /* 1 when the FVF uses XYZRHW */
} mz_sg_layout_t;

/* The subset of D9Pipeline state fixed_programs() actually reads.  Field
 * sizes/indexing match kit so a state snapshot can be emitted directly. */
typedef struct {
    uint32_t rs[256];                 /* D3DRENDERSTATETYPE indexed */
    uint32_t tss[8][33];              /* texture stage states */
    uint32_t sampler_tex[16];         /* non-zero resource id => stage sampled */
    uint32_t viewport[4];             /* X, Y, Width, Height */
    int      viewport_set;
    float    transform[32][16];       /* only used by non-transformed path */
} mz_sg_state_t;

#define MZ_SG_MAX_CODE 1024u

typedef struct {
    uint8_t vs[MZ_SG_MAX_CODE];
    uint32_t vs_len;
    uint8_t ps[MZ_SG_MAX_CODE];
    uint32_t ps_len;
    float    vertex_constants[6][4];
    float    pixel_constants[3][4];
} mz_sg_programs_t;

/* Decode an FVF bit mask into a vertex layout + D3DVERTEXELEMENT9 bytes.
 * Returns 1 on success; on failure returns 0 and sets *why to a static msg. */
int mz_sg_fvf_layout(uint32_t fvf, mz_sg_layout_t *out, const char **why);

/* Generate the unlit fixed-function VS/PS pair.  `width`/`height` are the
 * render target size; transformed (XYZRHW) layouts use them for the RHW -> NDC
 * scale.  Returns 1 on success; 0 with *why on an unsupported configuration. */
int mz_sg_fixed_programs(const mz_sg_layout_t *layout, const mz_sg_state_t *state,
                         uint32_t width, uint32_t height,
                         mz_sg_programs_t *out, const char **why);

/* Bit mask of texture stage operations the generator can compile (ops 1..26
 * except 22/23). */
uint32_t mz_sg_texture_operation_caps(void);

/* Structural validation of a generated program: returns 1 when the byte
 * stream decodes to at least one instruction ending in OP_END.  This is the
 * equivalent of kit's program_for(code).ok self-check. */
int mz_sg_program_ok(const uint8_t *code, uint32_t len);

/* FNV-1a key of shader bytes (never zero), matching kit's code_key. */
uint64_t mz_sg_code_key(const uint8_t *code, uint32_t len);

/* Combined key of a generated VS/PS pair.  The Vulkan backend uses this to
 * look up precompiled SPIR-V and to decide when a state needs a new shader. */
uint64_t mz_sg_program_key(const uint8_t *vs, uint32_t vs_len,
                           const uint8_t *ps, uint32_t ps_len);

#endif /* MZ_SHADERGEN_H */
