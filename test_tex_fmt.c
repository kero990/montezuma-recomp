/*
 * test_tex_fmt.c - standalone tests for mz_tex_fmt (D3D8 -> RGBA8).
 *
 * Build (Linux/WSL):
 *   cc -std=c11 -O0 -Isrc test_tex_fmt.c src/mz_tex_fmt.c -o test_tex_fmt
 * Run:  ./test_tex_fmt
 *
 * Golden values are derived from the shim's CPU sampler (sample_tex), which
 * is the reference the GPU backend must match frame-for-frame.
 */
#include "mz_tex_fmt.h"
#include <stdio.h>
#include <string.h>

static int fails = 0, total = 0;
#define CHECK(c, ...) do { ++total; if (!(c)) { \
    printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); ++fails; } } while (0)

static void check_rgba(const char *name, const uint8_t *got,
                       const uint8_t *want, uint32_t n) {
    uint32_t i;
    int ok = 1;
    for (i = 0; i < n; ++i) if (got[i] != want[i]) { ok = 0; break; }
    CHECK(ok, "%s (byte %u: got %02x want %02x)", name,
          i, i < n ? got[i] : 0, i < n ? want[i] : 0);
}

static void test_bpp(void) {
    CHECK(mz_tex_fmt_bpp(MZ_FMT_A8R8G8B8) == 4, "bpp A8R8G8B8");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_X8R8G8B8) == 4, "bpp X8R8G8B8");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_R8G8B8) == 3, "bpp R8G8B8");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_R5G6B5) == 2, "bpp R5G6B5");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_X1R5G5B5) == 2, "bpp X1R5G5B5");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_A1R5G5B5) == 2, "bpp A1R5G5B5");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_A4R4G4B4) == 2, "bpp A4R4G4B4");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_L8) == 1, "bpp L8");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_A8) == 1, "bpp A8");
    CHECK(MZ_FMT_A8 == 28, "A8 enum is 28");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_A8L8) == 2, "bpp A8L8");
    CHECK(MZ_FMT_A8L8 == 51, "A8L8 enum is 51");
    CHECK(mz_tex_fmt_bpp(MZ_FMT_UNKNOWN) == 0, "bpp unknown");
    CHECK(mz_tex_fmt_bpp(999) == 0, "bpp bogus");
}

static void test_a8r8g8b8(void) {
    /* memory B,G,R,A = 0x30,0x20,0x10,0x40 -> RGBA 10,20,30,40 */
    const uint8_t src[8] = { 0x30,0x20,0x10,0x40, 0x01,0x02,0x03,0x04 };
    uint8_t dst[8] = {0};
    const uint8_t want[8] = { 0x10,0x20,0x30,0x40, 0x03,0x02,0x01,0x04 };
    CHECK(mz_tex_fmt_row(MZ_FMT_A8R8G8B8, src, dst, 2) == 1, "a8r8g8b8 rc");
    check_rgba("a8r8g8b8", dst, want, 8);
}

static void test_x8r8g8b8(void) {
    const uint8_t src[4] = { 0x30,0x20,0x10,0xAA };
    uint8_t dst[4] = {0};
    const uint8_t want[4] = { 0x10,0x20,0x30,0xFF };
    CHECK(mz_tex_fmt_row(MZ_FMT_X8R8G8B8, src, dst, 1) == 1, "x8r8g8b8 rc");
    check_rgba("x8r8g8b8", dst, want, 4);
}

static void test_r8g8b8(void) {
    const uint8_t src[3] = { 0x11,0x22,0x33 };
    uint8_t dst[4] = {0};
    const uint8_t want[4] = { 0x11,0x22,0x33,0xFF };
    CHECK(mz_tex_fmt_row(MZ_FMT_R8G8B8, src, dst, 1) == 1, "r8g8b8 rc");
    check_rgba("r8g8b8", dst, want, 4);
}

static void test_rgb565(void) {
    /* 0xF800 = pure red, 0x07E0 = pure green, 0x001F = pure blue */
    const uint8_t src[8] = { 0x00,0xF8, 0xE0,0x07, 0x1F,0x00, 0x00,0x00 };
    uint8_t dst[16] = {0};
    const uint8_t want[16] = {
        255,0,0,255,
        0,255,0,255,
        0,0,255,255,
        0,0,0,255
    };
    uint32_t f;
    const uint32_t formats[4] = {
        MZ_FMT_R5G6B5, MZ_FMT_X1R5G5B5, MZ_FMT_A1R5G5B5, MZ_FMT_A4R4G4B4
    };
    for (f = 0; f < 4; ++f) {
        memset(dst, 0, sizeof dst);
        CHECK(mz_tex_fmt_row(formats[f], src, dst, 4) == 1, "565 rc fmt=%u", formats[f]);
        check_rgba("rgb565", dst, want, 16);
    }
}

static void test_l8_a8(void) {
    const uint8_t src[4] = { 0x00, 0x40, 0x80, 0xFF };
    uint8_t dst[16] = {0};
    const uint8_t want_l[16] = {
        0,0,0,255, 0x40,0x40,0x40,255, 0x80,0x80,0x80,255, 255,255,255,255
    };
    const uint8_t want_a[16] = {
        255,255,255,0, 255,255,255,0x40, 255,255,255,0x80, 255,255,255,255
    };
    CHECK(mz_tex_fmt_row(MZ_FMT_L8, src, dst, 4) == 1, "l8 rc");
    check_rgba("l8", dst, want_l, 16);
    CHECK(mz_tex_fmt_row(MZ_FMT_A8, src, dst, 4) == 1, "a8 rc");
    check_rgba("a8", dst, want_a, 16);
}

static void test_a8l8(void) {
    /* A8L8: low byte luminance, high byte alpha. */
    const uint8_t src[8] = { 0xFF,0x00, 0x40,0x80, 0x10,0xFF, 0x00,0x40 };
    uint8_t dst[16] = {0};
    const uint8_t want[16] = {
        0xFF,0xFF,0xFF,0x00,
        0x40,0x40,0x40,0x80,
        0x10,0x10,0x10,0xFF,
        0x00,0x00,0x00,0x40
    };
    CHECK(mz_tex_fmt_row(MZ_FMT_A8L8, src, dst, 4) == 1, "a8l8 rc");
    check_rgba("a8l8", dst, want, 16);
}

static void test_surface(void) {
    /* 2x2 A8R8G8B8 with a pitch wider than w*4 (row padding). */
    const uint8_t src[20] = {
        0x30,0x20,0x10,0xFF, 0x60,0x50,0x40,0x80, 0xAA,0xBB,0xCC,0xDD,
        0x03,0x02,0x01,0x04, 0x33,0x22,0x11,0x55
    };
    uint8_t dst[16] = {0};
    const uint8_t want[16] = {
        0x10,0x20,0x30,0xFF, 0x40,0x50,0x60,0x80,
        0x01,0x02,0x03,0x04, 0x11,0x22,0x33,0x55
    };
    CHECK(mz_tex_fmt_surface(MZ_FMT_A8R8G8B8, src, 12, dst, 2, 2) == 1, "surface rc");
    check_rgba("surface pitch", dst, want, 16);
}

static void test_errors(void) {
    uint8_t dst[4] = {0};
    CHECK(mz_tex_fmt_row(MZ_FMT_UNKNOWN, dst, dst, 1) == 0, "unsupported row rc");
    CHECK(mz_tex_fmt_surface(999, dst, 4, dst, 1, 1) == 0, "unsupported surface rc");
    CHECK(mz_tex_fmt_row(MZ_FMT_A8R8G8B8, NULL, dst, 1) == 0, "null src rc");
    CHECK(mz_tex_fmt_row(MZ_FMT_A8R8G8B8, dst, NULL, 1) == 0, "null dst rc");
}

int main(void) {
    test_bpp();
    test_a8r8g8b8();
    test_x8r8g8b8();
    test_r8g8b8();
    test_rgb565();
    test_l8_a8();
    test_a8l8();
    test_surface();
    test_errors();
    printf("test_tex_fmt: %d/%d passed, %d failed\n", total - fails, total, fails);
    return fails ? 1 : 0;
}
