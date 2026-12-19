/*
 * mz_tex_fmt.h - D3D8 surface -> RGBA8 conversion for the GPU backend.
 *
 * Clean-room, game-independent.  The Vulkan backend uploads RGBA8 textures;
 * the game surfaces are A8R8G8B8 / X8R8G8B8 / a 16-bit RGB format / L8 / A8.
 * This module converts one surface to top-down RGBA8 bytes so the GPU path
 * samples exactly what the CPU raster samples (see sample_tex() in the shim).
 *
 * D3DFORMAT numeric values are public D3D8 constants (Wine d3d8types.h).
 * No guest pointers, no Vulkan headers, no SDL: one row-at-a-time converter
 * that operates on caller-owned buffers.
 */
#ifndef MZ_TEX_FMT_H
#define MZ_TEX_FMT_H

#include <stdint.h>
#include <stddef.h>

/* Public D3DFORMAT values used by Montezuma's surfaces. */
enum {
    MZ_FMT_UNKNOWN    = 0,
    MZ_FMT_R8G8B8     = 20,
    MZ_FMT_A8R8G8B8   = 21,
    MZ_FMT_X8R8G8B8   = 22,
    MZ_FMT_R5G6B5     = 23,
    MZ_FMT_X1R5G5B5   = 24,
    MZ_FMT_A1R5G5B5   = 25,
    MZ_FMT_A4R4G4B4   = 26,
    MZ_FMT_A8         = 28,
    MZ_FMT_L8         = 50,
    MZ_FMT_A8L8       = 51
};

/* Bytes per pixel for a format; 0 when unsupported. */
int mz_tex_fmt_bpp(uint32_t fmt);

/* Convert `w` pixels of one surface row into `w*4` RGBA8 bytes (R,G,B,A in
 * memory order).  `fmt` is a D3DFORMAT value, `src` is the guest row at the
 * given bpp, `dst` has room for w*4 bytes.
 *
 * Conversion rules mirror the shim's CPU sampler byte for byte:
 *   32-bit A8R8G8B8/X8R8G8B8 : memory B,G,R,A -> R,G,B,A (X8 alpha forced 255)
 *   24-bit R8G8B8            : R,G,B -> R,G,B,255
 *   16-bit A8L8 (51)         : low byte luminance, high byte alpha
 *                              -> R=G=B=luminance, A=alpha
 *   16-bit (all 5/6/5 forms)  : decoded as RGB565 (the CPU path treats every
 *                               16-bit surface as RGB565), alpha 255
 *   8-bit L8                 : grey -> R=G=B=value, A=255
 *   8-bit A8 (28)            : opacity -> R=G=B=255, A=value
 *
 * Returns 1 on success, 0 on an unsupported format (dst is left untouched).
 * `src` and `dst` may overlap only if dst <= src; no other aliasing is
 * supported. */
int mz_tex_fmt_row(uint32_t fmt, const uint8_t *src, uint8_t *dst, uint32_t w);

/* Whole-surface helper: convert `w*h` pixels with row pitch `src_pitch` into
 * a packed top-down RGBA8 buffer of w*h*4 bytes.  Returns 1 on success. */
int mz_tex_fmt_surface(uint32_t fmt, const uint8_t *src, uint32_t src_pitch,
                       uint8_t *dst, uint32_t w, uint32_t h);

#endif /* MZ_TEX_FMT_H */
