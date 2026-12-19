/*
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
    case MZ_FMT_A4R4G4B4:
    case MZ_FMT_A8L8:     return 2;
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
    case MZ_FMT_A8L8:
        /* D3DFMT_A8L8 = 16-bit luminance + alpha: low byte luminance, high
         * byte alpha (D3DFMT_A8 is 28, not 51: 51 is A8L8). */
        for (x = 0; x < w; ++x) {
            const uint8_t *s = src + (size_t)x * 2;
            uint8_t *d = dst + (size_t)x * 4;
            d[0] = s[0]; d[1] = s[0]; d[2] = s[0]; d[3] = s[1];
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
