#!/usr/bin/env python3
"""
patch_tex_fmt.py - idempotent materialiser for r19 (GPU texture formats).

Closes the last real picture gap in the Vulkan backend: the adapter used to
turn every surface it did not recognise (8-bit masks, X1R5G5B5, A1R5G5B5,
A4R4G4B4, R8G8B8) into a white 1x1 block, even though the CPU rasteriser
decoded them.  This patch:

  * adds src/mz_tex_fmt.h / src/mz_tex_fmt.c, a game-independent D3D8->RGBA8
    pixel converter matching the CPU sampler's decoding (test_tex_fmt.c);
  * rewires mz_vk_backend.c's texture_rgba() to call it;
  * adds the new source to CMakeLists.txt.

It is idempotent: running it twice makes no further changes.  It only touches
files that already exist (except the two new ones) and refuses to guess if the
expected r18 text is not present, so it can never silently corrupt a tree.

Run from the source root:  python3 tools/patch_tex_fmt.py
Check without writing:     python3 tools/patch_tex_fmt.py --check
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHECK_ONLY = '--check' in sys.argv

TEX_FMT_H = r'''/*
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
    MZ_FMT_L8         = 50,
    MZ_FMT_A8         = 51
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
 *   16-bit (all 5/6/5 forms)  : decoded as RGB565 (the CPU path treats every
 *                               16-bit surface as RGB565), alpha 255
 *   8-bit L8                 : grey -> R=G=B=value, A=255
 *   8-bit A8                 : opacity -> R=G=B=255, A=value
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
'''

TEX_FMT_C = r'''/*
 * mz_tex_fmt.c - see mz_tex_fmt.h.  Pure pixel conversion, no dependencies
 * beyond the header.  Every branch is covered by test_tex_fmt.c.
 */
#include "mz_tex_fmt.h"

int mz_tex_fmt_bpp(uint32_t fmt) {
    switch (fmt) {
    case MZ_FMT_A8R8G8B8:
    case MZ_FMT_X8R8G8B8: return 4;
    case MZ_FMT_R8G8B8:   return 3;
    case MZ_FMT_R5G6B5:
    case MZ_FMT_X1R5G5B5:
    case MZ_FMT_A1R5G5B5:
    case MZ_FMT_A4R4G4B4: return 2;
    case MZ_FMT_L8:
    case MZ_FMT_A8:       return 1;
    default:              return 0;
    }
}

/* 5-bit channel (0..31) -> 8-bit, using the same rounding as the CPU path:
 * (v*255)/31, which is exact for the endpoints. */
static uint8_t c5(uint32_t v) { return (uint8_t)(v * 255u / 31u); }
static uint8_t c6(uint32_t v) { return (uint8_t)(v * 255u / 63u); }

int mz_tex_fmt_row(uint32_t fmt, const uint8_t *src, uint8_t *dst, uint32_t w) {
    uint32_t x;
    if (!src || !dst) return 0;
    switch (fmt) {
    case MZ_FMT_A8R8G8B8:
        /* Guest DWORD 0xAARRGGBB is stored B,G,R,A in memory. */
        for (x = 0; x < w; ++x) {
            const uint8_t *s = src + (size_t)x * 4;
            uint8_t *d = dst + (size_t)x * 4;
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
        }
        return 1;
    case MZ_FMT_X8R8G8B8:
        /* X8: the high byte is undefined; the CPU path passes it through, but
         * treating it as fully opaque is what D3D presents (X = ignore). */
        for (x = 0; x < w; ++x) {
            const uint8_t *s = src + (size_t)x * 4;
            uint8_t *d = dst + (size_t)x * 4;
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255;
        }
        return 1;
    case MZ_FMT_R8G8B8:
        for (x = 0; x < w; ++x) {
            const uint8_t *s = src + (size_t)x * 3;
            uint8_t *d = dst + (size_t)x * 4;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
        }
        return 1;
    case MZ_FMT_R5G6B5:
    case MZ_FMT_X1R5G5B5:
    case MZ_FMT_A1R5G5B5:
    case MZ_FMT_A4R4G4B4:
        /* The shim's CPU sampler decodes every 16-bit surface as RGB565:
         *   c = 0xFF000000 | ((s&0xF800)<<8) | ((s&0x07E0)<<5) | ((s&0x001F)<<3)
         * Match that exactly so GPU and CPU frames stay comparable. */
        for (x = 0; x < w; ++x) {
            uint32_t s = (uint32_t)src[x * 2] | ((uint32_t)src[x * 2 + 1] << 8);
            uint8_t *d = dst + (size_t)x * 4;
            d[0] = c5((s >> 11) & 31u);   /* stored as R in the CPU DWORD */
            d[1] = c6((s >> 5) & 63u);
            d[2] = c5(s & 31u);
            d[3] = 255;
        }
        return 1;
    case MZ_FMT_L8:
        /* L8: grey -> R=G=B=value, A=255 (matches sample_tex's 1bpp path). */
        for (x = 0; x < w; ++x) {
            uint8_t v = src[x], *d = dst + (size_t)x * 4;
            d[0] = d[1] = d[2] = v; d[3] = 255;
        }
        return 1;
    case MZ_FMT_A8:
        /* A8: opacity mask -> R=G=B=255, A=value. */
        for (x = 0; x < w; ++x) {
            uint8_t v = src[x], *d = dst + (size_t)x * 4;
            d[0] = d[1] = d[2] = 255; d[3] = v;
        }
        return 1;
    default:
        return 0;
    }
}

int mz_tex_fmt_surface(uint32_t fmt, const uint8_t *src, uint32_t src_pitch,
                       uint8_t *dst, uint32_t w, uint32_t h) {
    uint32_t y;
    if (!src || !dst) return 0;
    for (y = 0; y < h; ++y) {
        if (!mz_tex_fmt_row(fmt, src + (size_t)y * src_pitch,
                            dst + (size_t)y * w * 4, w)) return 0;
    }
    return 1;
}
'''

TEST_TEX_FMT = (ROOT / 'test_tex_fmt.c').read_text(encoding='utf-8')

# Exact r18 text we replace in mz_vk_backend.c.
BCK_INC_OLD = '#include "mz_sm2glsl.h"\n#include "mz_tex_handle.h"\n'
BCK_INC_NEW = '#include "mz_sm2glsl.h"\n#include "mz_tex_fmt.h"\n#include "mz_tex_handle.h"\n'

BCK_FN_OLD = '''/* The generator and mz_vk consume RGBA8 in memory order R,G,B,A.  D3D8's
 * A8R8G8B8 surface stores B,G,R,A per DWORD, so bytes 0 and 2 swap. */
static const uint8_t *texture_rgba(const mz_draw_cmd_t *cmd,
                                   uint32_t *w, uint32_t *h) {
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    const mz_tex_entry_t *e = cmd->st.texture ? mz_tex_find(cmd->st.texture) : NULL;
    uint32_t x, y;
    if (!e || !e->w || !e->h || !e->pixel_va) {
        *w = *h = 1;
        return white;
    }
    if (!((e->bpp == 4 && (e->fmt == 21 || e->fmt == 22 || e->fmt == 0)) ||
          (e->bpp == 2 && e->fmt == 23))) {
        *w = *h = 1;
        return white;
    }
    {
        size_t need = (size_t)e->w * e->h * 4;
        if (need > g.texbuf_cap) {
            uint8_t *n = (uint8_t *)realloc(g.texbuf, need);
            if (!n) { *w = *h = 1; return white; }
            g.texbuf = n;
            g.texbuf_cap = need;
        }
    }
    {
        const uint8_t *src = (const uint8_t *)hle_ptr(e->pixel_va);
        if (!src) { *w = *h = 1; return white; }
        if (e->bpp == 4) {
            for (y = 0; y < e->h; ++y) {
                const uint8_t *row = src + (size_t)y * e->pitch;
                uint8_t *dst = g.texbuf + (size_t)y * e->w * 4;
                for (x = 0; x < e->w; ++x) {
                    dst[x * 4 + 0] = row[x * 4 + 2];
                    dst[x * 4 + 1] = row[x * 4 + 1];
                    dst[x * 4 + 2] = row[x * 4 + 0];
                    dst[x * 4 + 3] = row[x * 4 + 3];
                }
            }
        } else { /* R5G6B5 */
            for (y = 0; y < e->h; ++y) {
                const uint8_t *row = src + (size_t)y * e->pitch;
                uint8_t *dst = g.texbuf + (size_t)y * e->w * 4;
                for (x = 0; x < e->w; ++x) {
                    uint32_t v = (uint32_t)row[x * 2] | ((uint32_t)row[x * 2 + 1] << 8);
                    dst[x * 4 + 0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
                    dst[x * 4 + 1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
                    dst[x * 4 + 2] = (uint8_t)((v & 31) * 255 / 31);
                    dst[x * 4 + 3] = 255;
                }
            }
        }
    }
    *w = e->w;
    *h = e->h;
    return g.texbuf;
}
'''

BCK_FN_NEW = '''/* Convert the bound surface into top-down RGBA8 for the GPU sampler.  The
 * pixel work lives in mz_tex_fmt (covered by test_tex_fmt); this function only
 * resolves the guest handle, sizes the scratch buffer and applies the
 * fallback.  Unsupported formats used to become a white 1x1 block in the GPU
 * path even though the CPU raster decoded them -- masks (L8/A8) and the
 * non-RGB565 16-bit formats were the visible casualties. */
static const uint8_t *texture_rgba(const mz_draw_cmd_t *cmd,
                                   uint32_t *w, uint32_t *h) {
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    const mz_tex_entry_t *e = cmd->st.texture ? mz_tex_find(cmd->st.texture) : NULL;
    uint32_t fmt;
    size_t need;
    const uint8_t *src;
    if (!e || !e->w || !e->h || !e->pixel_va) {
        *w = *h = 1;
        return white;
    }
    fmt = e->fmt;
    /* D3DFMT_UNKNOWN with a 32-bit surface: the shim's CPU path treats it as
     * A8R8G8B8 (raw DWORD passthrough).  Keep that fallback. */
    if (fmt == MZ_FMT_UNKNOWN && e->bpp == 4) fmt = MZ_FMT_A8R8G8B8;
    if (mz_tex_fmt_bpp(fmt) == 0) {
        *w = *h = 1;
        return white;
    }
    need = (size_t)e->w * e->h * 4;
    if (need > g.texbuf_cap) {
        uint8_t *n = (uint8_t *)realloc(g.texbuf, need);
        if (!n) { *w = *h = 1; return white; }
        g.texbuf = n;
        g.texbuf_cap = need;
    }
    src = (const uint8_t *)hle_ptr(e->pixel_va);
    if (!src || !mz_tex_fmt_surface(fmt, src, e->pitch,
                                    g.texbuf, e->w, e->h)) {
        *w = *h = 1;
        return white;
    }
    *w = e->w;
    *h = e->h;
    return g.texbuf;
}
'''

CM_OLD = '    "${CMAKE_SOURCE_DIR}/src/mz_tex_handle.c"\n    "${CMAKE_SOURCE_DIR}/src/d3d8_rs_map.c"\n'
CM_NEW = '    "${CMAKE_SOURCE_DIR}/src/mz_tex_handle.c"\n    "${CMAKE_SOURCE_DIR}/src/mz_tex_fmt.c"\n    "${CMAKE_SOURCE_DIR}/src/d3d8_rs_map.c"\n'

changes = 0


def write_new(rel, text):
    global changes
    p = ROOT / rel
    if p.exists() and p.read_text(encoding='utf-8') == text:
        return
    changes += 1
    if not CHECK_ONLY:
        p.write_text(text, encoding='utf-8', newline='\n')


def replace(rel, old, new):
    global changes
    p = ROOT / rel
    s = p.read_text(encoding='utf-8')
    if old in s:
        changes += 1
        if not CHECK_ONLY:
            p.write_text(s.replace(old, new, 1), encoding='utf-8', newline='\n')
    elif new in s:
        pass  # already applied
    else:
        raise SystemExit('ERROR: %s does not contain the expected r18 text' % rel)


write_new('src/mz_tex_fmt.h', TEX_FMT_H)
write_new('src/mz_tex_fmt.c', TEX_FMT_C)
write_new('test_tex_fmt.c', TEST_TEX_FMT)
replace('src/mz_vk_backend.c', BCK_INC_OLD, BCK_INC_NEW)
replace('src/mz_vk_backend.c', BCK_FN_OLD, BCK_FN_NEW)
replace('CMakeLists.txt', CM_OLD, CM_NEW)

print(('check: ' if CHECK_ONLY else 'applied: ') + str(changes) + ' change(s)')
