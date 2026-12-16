/*
 * test_shadergen.c - standalone tests for the clean-room shader generator.
 *
 * The golden byte strings below were produced by compiling recomp-kit's ORIGINAL
 * d3d8_program.cpp / d3d8_fixed.cpp / d3d9_shader.cpp (clang++ -std=c++20) with
 * the synthetic state defined in _research/golden/gen_golden.cpp.  They are
 * reference data for a public, game-independent algorithm, not game assets.
 */
#include "mz_shadergen.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static const uint8_t GOLD_DECL[] = {
    0x00,0x00,0x00,0x00,0x03,0x00,0x00,0x00,
    0x00,0x00,0x10,0x00,0x04,0x00,0x0a,0x00,0x00,0x00,0x14,0x00,0x01,0x00,0x05,0x00,
    0xff,0x00,0x00,0x00,0x11,0x00,0x00,0x00
};

static int hexbytes(const char *s, uint8_t *out, uint32_t cap) {
    uint32_t n = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) return -1;
        if (n >= cap) return -1;
        out[n++] = (uint8_t)v;
        s += 2;
    }
    return (int)n;
}

static const char *GOLD_VS_HEX =
"00 02 fe ff 1f 00 00 02 00 00 00 80 00 00 0f 90 1f 00 00 02 0a 00 00 80 05 00 0f 90 "
"1f 00 00 02 05 00 00 80 07 00 0f 90 06 00 00 02 00 00 08 80 00 00 ff 90 04 00 00 04 "
"00 00 07 80 00 00 e4 90 04 00 e4 a0 05 00 e4 a0 05 00 00 03 00 00 07 c0 00 00 e4 80 "
"00 00 ff 80 01 00 00 02 00 00 08 c0 00 00 ff 80 51 00 00 05 06 00 0f a0 00 00 80 3f "
"00 00 80 3f 00 00 80 3f 00 00 80 3f 51 00 00 05 07 00 0f a0 00 00 00 00 00 00 00 00 "
"00 00 00 00 00 00 00 00 01 00 00 02 00 00 0f d0 05 00 e4 90 01 00 00 02 01 00 0f d0 "
"07 00 e4 a0 01 00 00 02 00 00 0f e0 07 00 e4 90 01 00 00 02 01 00 0f e0 07 00 e4 a0 "
"01 00 00 02 02 00 0f e0 07 00 e4 a0 01 00 00 02 03 00 0f e0 07 00 e4 a0 01 00 00 02 "
"04 00 0f e0 07 00 e4 a0 01 00 00 02 05 00 0f e0 07 00 e4 a0 01 00 00 02 06 00 0f e0 "
"07 00 e4 a0 01 00 00 02 07 00 0f e0 07 00 e4 a0 ff ff 00 00";

static const char *GOLD_PS_HEX =
"00 02 ff ff 1f 00 00 02 0a 00 00 80 00 00 0f 90 1f 00 00 02 0a 00 01 80 01 00 0f 90 "
"01 00 00 02 00 00 0f 80 00 00 e4 90 01 00 00 02 01 00 0f 80 01 00 00 a0 1f 00 00 02 "
"05 00 00 80 00 00 0f b0 1f 00 00 02 00 00 00 90 00 08 0f a0 42 00 00 03 02 00 0f 80 "
"00 00 e4 b0 00 08 e4 a0 01 00 00 02 03 00 0f 80 00 00 e4 80 01 00 00 02 04 00 0f 80 "
"02 00 e4 80 01 00 00 02 05 00 0f 80 00 00 e4 80 01 00 00 02 06 00 0f 80 00 00 e4 90 "
"05 00 00 03 03 00 07 80 04 00 e4 80 05 00 e4 80 01 00 00 02 04 00 0f 80 02 00 e4 80 "
"01 00 00 02 05 00 0f 80 00 00 e4 80 01 00 00 02 06 00 0f 80 00 00 e4 90 01 00 00 02 "
"03 00 08 80 04 00 e4 80 01 00 00 02 00 00 1f 80 03 00 e4 80 01 00 00 02 00 08 0f 80 "
"00 00 e4 80 ff ff 00 00";

int main(void) {
    /* --- FVF layout: DOMINANT Montezuma FVF XYZRHW|DIFFUSE|TEX1 = 0x144 --- */
    mz_sg_layout_t layout;
    const char *why = NULL;
    CHECK(mz_sg_fvf_layout(0x144, &layout, &why) == 1, "fvf 0x144 accepted");
    CHECK(layout.transformed == 1, "0x144 is transformed");
    CHECK(layout.attr_count == 3, "0x144 has 3 attributes (pos/diffuse/tex1)");
    CHECK(layout.stride[0] == 28, "0x144 stride = 16(FLOAT4)+4(COLOR)+8(FLOAT2 TEX1)=28");
    CHECK(layout.declaration_len == sizeof(GOLD_DECL), "decl length matches golden");
    CHECK(memcmp(layout.declaration, GOLD_DECL, sizeof(GOLD_DECL)) == 0,
          "vertex declaration bytes match golden");

    /* --- fixed programs with synthetic transformed state --- */
    mz_sg_state_t st;
    memset(&st, 0, sizeof st);
    st.viewport[0]=0; st.viewport[1]=0; st.viewport[2]=640; st.viewport[3]=480;
    st.viewport_set = 1;
    for (int i = 0; i < 8; ++i) {
        st.tss[i][1] = i==0 ? 4 : 1; /* COLOROP modulate / disable */
        st.tss[i][2] = 2; st.tss[i][3] = 1;
        st.tss[i][4] = i==0 ? 2 : 1; /* ALPHAOP */
        st.tss[i][5] = 2; st.tss[i][6] = 1;
        st.tss[i][11] = (uint32_t)i;
    }
    st.sampler_tex[0] = 1;

    mz_sg_programs_t fp;
    CHECK(mz_sg_fixed_programs(&layout, &st, 640, 480, &fp, &why) == 1,
          "fixed_programs generated");

    uint8_t gold[MZ_SG_MAX_CODE];
    int gn = hexbytes(GOLD_VS_HEX, gold, sizeof gold);
    CHECK(gn == (int)fp.vs_len, "VS length matches golden (%d vs %u)", gn, fp.vs_len);
    if (gn == (int)fp.vs_len)
        CHECK(memcmp(gold, fp.vs, fp.vs_len) == 0, "VS bytes match golden");

    gn = hexbytes(GOLD_PS_HEX, gold, sizeof gold);
    CHECK(gn == (int)fp.ps_len, "PS length matches golden (%d vs %u)", gn, fp.ps_len);
    if (gn == (int)fp.ps_len)
        CHECK(memcmp(gold, fp.ps, fp.ps_len) == 0, "PS bytes match golden");

    /* --- self-check decoder accepts what we emitted --- */
    CHECK(mz_sg_program_ok(fp.vs, fp.vs_len) == 1, "generated VS decodes");
    CHECK(mz_sg_program_ok(fp.ps, fp.ps_len) == 1, "generated PS decodes");
    CHECK(mz_sg_program_ok(fp.vs, fp.vs_len - 1) == 0, "truncated VS rejected");

    /* --- constants: viewport scale/bias and pixel factor table --- */
    CHECK(fp.vertex_constants[4][0] > 0, "viewport scale.x positive");
    CHECK(fp.vertex_constants[4][1] < 0, "viewport scale.y negative (top-left origin)");
    CHECK(fp.pixel_constants[1][1] == 0.5f, "pixel const half");
    CHECK(fp.pixel_constants[2][0] == 4.0f, "pixel const four");

    /* --- other FVF forms accepted / rejected --- */
    mz_sg_layout_t l2;
    CHECK(mz_sg_fvf_layout(0x244, &l2, &why) == 1, "XYZRHW|DIFFUSE|TEX2 accepted");
    CHECK(l2.attr_count == 4, "TEX2 has 4 attributes");
    CHECK(mz_sg_fvf_layout(0x344, &l2, &why) == 1, "TEX3 accepted");
    CHECK(mz_sg_fvf_layout(0x444, &l2, &why) == 1, "TEX4 accepted");
    CHECK(mz_sg_fvf_layout(0x44, &l2, &why) == 1, "XYZRHW|DIFFUSE (no tex) accepted");
    CHECK(mz_sg_fvf_layout(0x1d2, &l2, &why) == 1, "XYZ|NORMAL|SPEC|DIFFUSE|TEX1 accepted");
    CHECK(mz_sg_fvf_layout(0x144 | 0x10, &l2, &why) == 0, "XYZRHW with NORMAL rejected");
    CHECK(mz_sg_fvf_layout(0x0, &l2, &why) == 0, "no position rejected");

    /* --- texture op caps --- */
    CHECK(mz_sg_texture_operation_caps() == 0x39fffffu, "texture op caps");

    /* --- code key determinism --- */
    CHECK(mz_sg_code_key(fp.vs, fp.vs_len) == mz_sg_code_key(fp.vs, fp.vs_len),
          "code key deterministic");
    CHECK(mz_sg_code_key(fp.vs, fp.vs_len) != 0, "code key nonzero");

    if (!fails) printf("ALL SHADERGEN TESTS PASSED\n");
    else printf("%d SHADERGEN TEST(S) FAILED\n", fails);
    return fails ? 1 : 0;
}
