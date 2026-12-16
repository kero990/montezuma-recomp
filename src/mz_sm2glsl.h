/* mz_sm2glsl.h - clean-room C11 SM2-bytecode -> Vulkan GLSL 4.50 generator.
 *
 * Consumes decoded programs from mz_sm2dec (the byte streams mz_shadergen
 * emits, byte-identical to recomp-kit) and writes GLSL source matching kit's
 * d3d9_glsl.h layout: descriptor set 0 with VSC/VSP/PSC/PSP uniforms and
 * combined image samplers from binding 4.  glslang compiles the result to
 * SPIR-V 1.0 (--target-env vulkan1.0), the Vulkan 1.0 baseline chosen for the
 * low-end platforms this old game targets.
 *
 * Pure C11, only <stdint.h>/<stddef.h> in the header; no guest pointers, no
 * x86.h, no SDL/Vulkan headers.  Dormant unless a GPU backend calls it.
 */
#ifndef MZ_SM2GLSL_H
#define MZ_SM2GLSL_H

#include "mz_sm2dec.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Per-pixel-shader sampling variants (cube/projected/depth textures).
 * Montezuma's fixed path uses plain 2D, so zeroed defaults are correct. */
typedef struct {
    uint16_t cube_mask;
    uint16_t projected_mask;
    uint16_t depth_mask;
    uint16_t alpha_mask;
} mz_sm2_pixel_variant_t;

/* Growable string buffer.  Caller supplies storage via mz_sb_init; the API
 * never allocates behind the caller's back beyond realloc on mz_sb_catf. */
typedef struct {
    char *data;
    size_t len, cap;
    int oom;
} mz_sb_t;

void mz_sb_init(mz_sb_t *sb);
void mz_sb_free(mz_sb_t *sb);
void mz_sb_cat(mz_sb_t *sb, const char *s);
void mz_sb_catf(mz_sb_t *sb, const char *fmt, ...);

/* Generate a vertex shader.  Returns 1 on success; on failure returns 0 and
 * sets *why to a static reason string.  `out` is NUL-terminated. */
int mz_sm2_vertex_glsl(const mz_sm2_program_t *p, mz_sb_t *out, const char **why);

/* Generate a pixel shader.  `v` may be NULL for plain 2D sampling. */
int mz_sm2_pixel_glsl(const mz_sm2_program_t *p, const mz_sm2_pixel_variant_t *v,
                      mz_sb_t *out, const char **why);

#ifdef __cplusplus
}
#endif
#endif /* MZ_SM2GLSL_H */
